#include "profiler.hpp"

#include "module.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>
#include <timeapi.h>
#pragma comment(lib, "winmm.lib")
#endif

namespace host::profiler {

#if defined(_WIN32)
namespace {

struct Enrolled {
  HANDLE thread;
  std::string role;
};

struct State {
  std::mutex mutex;
  std::vector<Enrolled> threads;
  const Module* module = nullptr;
  HMODULE game = nullptr; // the recompiled code's DLL
  // the samples: the game's by guest function, the rest by address (named at the report)
  std::unordered_map<uint32_t, uint64_t> guest;
  std::unordered_map<uint64_t, uint64_t> native;
  // CTRN_PROFILE_STACKS=role: that thread's samples also by every function on its stack (callers included)
  std::unordered_map<uint64_t, uint64_t> inclusive;
  uint64_t inclusive_samples = 0;
  std::unordered_map<uint64_t, uint64_t> system_from; // where the system's own code (the heap, a copy) was called from
  std::map<std::string, uint64_t> by_role;
  uint64_t samples = 0;
  // the last samples, in order, for spike(): when, which thread, where
  struct Recent {
    double ms;
    size_t thread;
    uint64_t rip;
  };
  std::vector<Recent> recent = std::vector<Recent>(1 << 14);
  size_t recent_next = 0;
};

double now_ms() {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

State& state() {
  static State s;
  return s;
}

const char* setting() { return std::getenv("CTRN_PROFILE"); }

HMODULE module_of(uint64_t address) {
  HMODULE m = nullptr;
  GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     reinterpret_cast<LPCSTR>(address), &m);
  return m;
}

std::string file_name(HMODULE m) {
  char path[MAX_PATH] = "?";
  if (m) GetModuleFileNameA(m, path, sizeof path);
  const char* slash = std::strrchr(path, '\\');
  return slash ? slash + 1 : path;
}

void sampler() {
  State& s = state();
  timeBeginPeriod(1);
  std::vector<std::pair<uint64_t, size_t>> taken;
  static const char* stacks_of = std::getenv("CTRN_PROFILE_STACKS");
  constexpr int kDepth = 48;
  uint64_t frames[kDepth];
  int depth = 0;
  for (;;) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    taken.clear();
    {
      std::lock_guard lock(s.mutex);
      // nothing allocated while a thread is stopped (it may hold the heap's lock)
      for (size_t i = 0; i < s.threads.size(); ++i) {
        CONTEXT context{};
        const bool stack = stacks_of && s.threads[i].role == stacks_of;
        context.ContextFlags = stack ? CONTEXT_FULL : CONTEXT_CONTROL;
        if (SuspendThread(s.threads[i].thread) == static_cast<DWORD>(-1)) continue;
        const bool got = GetThreadContext(s.threads[i].thread, &context);
        if (got) taken.emplace_back(context.Rip, i);
        if (got && stack) { // unwound while stopped, nothing allocated (shortcut: a function table added meanwhile can be missed)
          depth = 0;
          for (CONTEXT c = context; depth < kDepth && c.Rip;) {
            frames[depth++] = c.Rip;
            DWORD64 base = 0;
            const PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(c.Rip, &base, nullptr);
            if (!f) { // a leaf: its return address on top of the stack
              c.Rip = *reinterpret_cast<DWORD64*>(c.Rsp), c.Rsp += 8;
              continue;
            }
            void* data = nullptr;
            DWORD64 frame = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, f, &c, &data, &frame, nullptr);
          }
        }
        ResumeThread(s.threads[i].thread);
      }
      if (depth) {
        ++s.inclusive_samples;
        for (int k = 0; k < depth; ++k)
          if (std::find(frames, frames + k, frames[k]) == frames + k) ++s.inclusive[frames[k]];
        static const HMODULE ours[2] = {GetModuleHandleA("picanative_engine.dll"), GetModuleHandleA(nullptr)};
        const HMODULE leaf = module_of(frames[0]);
        if (leaf != ours[0] && leaf != ours[1])
          for (int k = 1; k < depth; ++k)
            if (const HMODULE m = module_of(frames[k]); m == ours[0] || m == ours[1]) {
              ++s.system_from[frames[k]];
              break;
            }
        depth = 0;
      }
      const double at = now_ms();
      for (const auto& [rip, i] : taken) {
        s.recent[s.recent_next++ % s.recent.size()] = {at, i, rip};
        ++s.samples;
        ++s.by_role[s.threads[i].role];
        // shortcut: the module's table of functions is read while ldr:ro may add one; a rare wrong name at worst
        if (s.game && module_of(rip) == s.game) {
          if (const uint32_t g = s.module->guest_function(reinterpret_cast<const void*>(rip))) {
            ++s.guest[g];
            continue;
          }
        }
        ++s.native[rip];
      }
    }
  }
}

struct Named {
  std::string kind, name;
};

Named name_of(uint64_t address) {
  const HMODULE m = module_of(address);
  const std::string file = file_name(m);
  alignas(SYMBOL_INFO) char buffer[sizeof(SYMBOL_INFO) + 256] = {};
  auto* symbol = reinterpret_cast<SYMBOL_INFO*>(buffer);
  symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
  symbol->MaxNameLen = 255;
  DWORD64 displacement = 0;
  std::string name = file;
  if (SymFromAddr(GetCurrentProcess(), address, &displacement, symbol)) name += "!" + std::string(symbol->Name);
  else if (m) {
    char offset[32];
    std::snprintf(offset, sizeof offset, "+0x%llx", static_cast<unsigned long long>(address - reinterpret_cast<uint64_t>(m)));
    name += offset;
  }
  std::string kind;
  std::string lower = file;
  for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  if (lower == "picanative_engine.dll") kind = "picanative";
  else if (lower == "ctrnative.exe") kind = "host";
  else if ((lower == "ntdll.dll" || lower == "kernelbase.dll" || lower == "kernel32.dll") &&
           (name.find("Wait") != std::string::npos || name.find("Delay") != std::string::npos ||
            name.find("Sleep") != std::string::npos || name.find("Alert") != std::string::npos))
    kind = "waiting";
  else if (lower == "ntdll.dll" || lower == "kernelbase.dll" || lower == "kernel32.dll" || lower == "ucrtbase.dll" ||
           lower.rfind("vcruntime", 0) == 0 || lower.rfind("msvcp", 0) == 0)
    kind = "system";
  else if (lower == "webgpu_dawn.dll" || lower.find("d3d") != std::string::npos || lower.find("dxgi") != std::string::npos ||
           lower.find("nv") == 0 || lower.find("amd") == 0 || lower.find("ig") == 0)
    kind = "gpu driver";
  else kind = "other";
  return {kind, name};
}

} // namespace

bool on() { return setting() != nullptr; }

void enroll(const char* role) {
  if (!on()) return;
  HANDLE thread = nullptr;
  DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &thread,
                  THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0);
  if (!thread) return;
  State& s = state();
  std::lock_guard lock(s.mutex);
  s.threads.push_back({thread, role});
}

void start(const Module& module) {
  if (!on()) return;
  State& s = state();
  s.module = &module;
  module.guest_function(nullptr); // its table made here, not under a stopped thread
  // the recompiled code's DLL: the one holding the guest functions' native code
  {
    std::lock_guard lock(s.mutex);
    s.game = GetModuleHandleA("module.dll");
  }
  SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
  SymInitialize(GetCurrentProcess(), nullptr, TRUE);
  std::thread(sampler).detach();
}

void report() {
  if (!on()) return;
  State& s = state();
  std::unordered_map<uint32_t, uint64_t> guest;
  std::unordered_map<uint64_t, uint64_t> native;
  std::map<std::string, uint64_t> by_role;
  uint64_t samples;
  {
    std::lock_guard lock(s.mutex);
    guest = s.guest, native = s.native, by_role = s.by_role, samples = s.samples;
  }
  if (!samples) return;
  // by function name, and by kind
  std::map<std::string, std::pair<std::string, uint64_t>> functions; // name -> kind, samples
  std::map<std::string, uint64_t> kinds;
  for (const auto& [g, n] : guest) {
    char name[32];
    std::snprintf(name, sizeof name, "game %08x", g);
    functions[name] = {"game", n};
    kinds["game"] += n;
  }
  for (const auto& [address, n] : native) {
    const Named named = name_of(address);
    auto& f = functions[named.name];
    f.first = named.kind, f.second += n;
    kinds[named.kind] += n;
  }
  std::vector<std::pair<uint64_t, std::string>> order;
  for (const auto& [name, f] : functions) order.emplace_back(f.second, name);
  std::sort(order.rbegin(), order.rend());
  std::printf("[profile] %llu samples:", static_cast<unsigned long long>(samples));
  for (const auto& [kind, n] : kinds) std::printf(" %s %.1f %%", kind.c_str(), 100.0 * n / samples);
  std::printf("\n[profile] by thread:");
  for (const auto& [role, n] : by_role) std::printf(" %s %.1f %%", role.c_str(), 100.0 * n / samples);
  std::printf("\n");
  for (size_t i = 0; i < order.size() && i < 40; ++i)
    std::printf("[profile] %5.1f %%  %-12s %s\n", 100.0 * order[i].first / samples,
                functions[order[i].second].first.c_str(), order[i].second.c_str());
  if (s.inclusive_samples) { // by name: each function's share of the thread's samples, with what it called
    std::unordered_map<uint64_t, uint64_t> inclusive;
    uint64_t n = 0;
    {
      std::lock_guard lock(s.mutex);
      inclusive = s.inclusive, n = s.inclusive_samples;
    }
    std::unordered_map<uint64_t, uint64_t> from;
    {
      std::lock_guard lock(s.mutex);
      from = s.system_from;
    }
    for (const auto* table : {&inclusive, &from}) {
      std::map<std::string, uint64_t> by_name; // shortcut: a function at two places of one stack counted twice
      for (const auto& [address, k] : *table) by_name[name_of(address - 1).name] += k;
      std::vector<std::pair<uint64_t, std::string>> top;
      for (const auto& [name, k] : by_name) top.emplace_back(k, name);
      std::sort(top.rbegin(), top.rend());
      for (size_t i = 0; i < top.size() && i < 70; ++i)
        std::printf("[profile-%s] %5.1f %%  %s\n", table == &inclusive ? "stack" : "outside-from", 100.0 * top[i].first / n,
                    top[i].second.c_str());
    }
  }
  const char* path = setting();
  if (path && std::strcmp(path, "1") != 0)
    if (std::FILE* f = std::fopen(path, "w")) {
      std::fprintf(f, "kind,function,samples,share\n");
      for (const auto& [n, name] : order)
        std::fprintf(f, "%s,\"%s\",%llu,%.4f\n", functions[name].first.c_str(), name.c_str(),
                     static_cast<unsigned long long>(n), static_cast<double>(n) / samples);
      std::fclose(f);
    }
  std::fflush(stdout);
}

void spike(double seconds) {
  if (!on()) return;
  State& s = state();
  std::vector<State::Recent> taken;
  std::vector<std::string> roles;
  {
    std::lock_guard lock(s.mutex);
    const double from = now_ms() - seconds * 1000;
    const size_t n = std::min(s.recent_next, s.recent.size());
    for (size_t k = 0; k < n; ++k) {
      const auto& r = s.recent[(s.recent_next - 1 - k) % s.recent.size()];
      if (r.ms < from) break;
      taken.push_back(r);
    }
    for (const auto& e : s.threads) roles.push_back(e.role);
  }
  // by thread, the places with the most samples (named outside the lock: the game's own, or a native function)
  std::map<std::pair<std::string, std::string>, unsigned> count;
  for (const auto& r : taken) {
    std::string name;
    const uint32_t g = s.game && module_of(r.rip) == s.game ? s.module->guest_function(reinterpret_cast<const void*>(r.rip)) : 0;
    if (g) {
      char b[32];
      std::snprintf(b, sizeof b, "game %08x", g);
      name = b;
    } else name = name_of(r.rip).name;
    ++count[{roles[r.thread], name}];
  }
  std::vector<std::pair<unsigned, std::pair<std::string, std::string>>> order;
  for (const auto& [k, n] : count) order.emplace_back(n, k);
  std::sort(order.rbegin(), order.rend());
  std::fprintf(stderr, "[profile-spike] last %.0f ms, %zu samples:", seconds * 1000, taken.size());
  for (size_t i = 0; i < order.size() && i < 8; ++i)
    std::fprintf(stderr, " | %s %u %s", order[i].second.first.c_str(), order[i].first, order[i].second.second.c_str());
  std::fprintf(stderr, "%c", 10);
}

#else
bool on() { return false; }
void enroll(const char*) {}
void start(const Module&) {}
void report() {}
void spike(double) {}
#endif

} // namespace host::profiler
