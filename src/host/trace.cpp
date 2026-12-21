#include "trace.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace host::trace {

namespace {

constexpr uint32_t kHost = 0xFFFFFFFF;    // written by the host or the GPU engine, not by the game's code
constexpr uint32_t kUnknown = 0xFFFFFFFE; // written before its page was watched (a buffer's first use)

// the game function that wrote a word, and the ones that called it, nearest first (0: none)
constexpr int kDepth = 6;
struct Writer {
  uint32_t fn[kDepth] = {kUnknown};
  bool operator<(const Writer& o) const { return std::lexicographical_compare(fn, fn + kDepth, o.fn, o.fn + kDepth); }
};

const Module* g_module = nullptr;
std::mutex g_mutex;
std::unordered_set<uintptr_t> g_watched;           // host pages made read-only
std::unordered_map<uintptr_t, Writer> g_writers;   // host address of a word -> who wrote it last
std::map<Writer, uint64_t> g_counts;               // words sent to the GPU, by writer
uint64_t g_words = 0;
long g_lists = 0;
std::map<std::pair<uint32_t, Writer>, uint64_t> g_uniforms; // register << 8 | vec4s, who wrote the data: times
// CTRN_TRACE_WATCH=address:size,...: more places to watch, the lists a game prepares and copies into the ones it
// sends (NSMB2's nngx lists); the words written there are counted by writer too
std::unordered_set<uintptr_t> g_source_pages;
std::map<Writer, uint64_t> g_source_counts;
uint64_t g_source_words = 0;
bool g_sources_armed = false;

#if defined(_WIN32)
thread_local std::vector<void*> t_reprotect;
thread_local std::vector<std::pair<uintptr_t, std::vector<uint8_t>>> t_before; // pages as they were, to diff
thread_local Writer t_writer;

bool in_module(DWORD64 rip) {
  HMODULE m = nullptr;
  return GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCSTR>(rip), &m) &&
         m == static_cast<HMODULE>(g_module->library());
}

// the writer, from the faulting context: its function, then up the native stack (each translated function is a
// C function, a guest call a native one) to the next two distinct game functions
Writer who(const CONTEXT* faulting) {
  Writer w;
  CONTEXT c = *faulting;
  if (!in_module(c.Rip)) return w.fn[0] = kHost, w;
  int found = 0;
  for (int frame = 0; frame < 32 && found < kDepth && c.Rip; ++frame) {
    if (in_module(c.Rip)) {
      const uint32_t fn = g_module->guest_function(reinterpret_cast<const void*>(c.Rip));
      if (fn && (found == 0 || w.fn[found - 1] != fn)) w.fn[found++] = fn;
    }
    DWORD64 image = 0;
    PRUNTIME_FUNCTION entry = RtlLookupFunctionEntry(c.Rip, &image, nullptr);
    if (!entry) break; // a leaf without unwind data: what was found will do
    void* handler_data = nullptr;
    DWORD64 establisher = 0;
    RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, c.Rip, entry, &c, &handler_data, &establisher, nullptr);
  }
  for (int i = found; i < kDepth; ++i) w.fn[i] = 0;
  return w;
}

LONG WINAPI fault(EXCEPTION_POINTERS* e) {
  const EXCEPTION_RECORD& r = *e->ExceptionRecord;
  DWORD old;
  if (r.ExceptionCode == EXCEPTION_SINGLE_STEP) {
    if (t_reprotect.empty()) return EXCEPTION_CONTINUE_SEARCH;
    {
      // the words of the page the step changed are this writer's
      std::lock_guard<std::mutex> lock(g_mutex);
      for (const auto& [page, bytes] : t_before) {
        const bool source = g_source_pages.count(page) != 0;
        for (uint32_t i = 0; i < 0x1000; i += 4)
          if (std::memcmp(reinterpret_cast<const void*>(page + i), bytes.data() + i, 4)) {
            g_writers[page + i] = t_writer;
            if (source) ++g_source_counts[t_writer], ++g_source_words;
          }
      }
    }
    for (void* page : t_reprotect) VirtualProtect(page, 0x1000, PAGE_READONLY, &old);
    t_reprotect.clear(), t_before.clear();
    return EXCEPTION_CONTINUE_EXECUTION;
  }
  if (r.ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r.NumberParameters < 2 || r.ExceptionInformation[0] != 1)
    return EXCEPTION_CONTINUE_SEARCH;
  const uintptr_t page = r.ExceptionInformation[1] & ~uintptr_t{0xFFF};
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_watched.count(page)) return EXCEPTION_CONTINUE_SEARCH;
  }
  if (t_reprotect.empty()) t_writer = who(e->ContextRecord); // a write spanning two pages faults twice
  t_before.emplace_back(page, std::vector<uint8_t>(reinterpret_cast<const uint8_t*>(page),
                                                   reinterpret_cast<const uint8_t*>(page) + 0x1000));
  VirtualProtect(reinterpret_cast<void*>(page), 0x1000, PAGE_READWRITE, &old);
  t_reprotect.push_back(reinterpret_cast<void*>(page));
  e->ContextRecord->EFlags |= 0x100; // one instruction, then the page is watched again
  return EXCEPTION_CONTINUE_EXECUTION;
}
#endif

// where the game sees a physical place: its linear heap (at 0x14000000 or 0x30000000), the video memory; 0: nowhere
uint32_t seen_by_game(const Memory& memory, uint32_t physical) {
  for (const uint32_t to : {physical - 0x0C000000u, physical + 0x10000000u, physical + 0x07000000u})
    if (memory.to_physical(to) == physical) return to;
  return 0;
}

std::string name(uint32_t fn) {
  char s[16];
  if (fn == kHost) return "host";
  if (fn == kUnknown) return "unknown";
  if (!fn) return "";
  std::snprintf(s, sizeof s, "%08x", fn);
  return s;
}

} // namespace

bool on() {
  static const bool enabled = std::getenv("CTRN_TRACE_CMDS") != nullptr;
  return enabled;
}

void start(const Module& module) {
  g_module = &module;
#if defined(_WIN32)
  AddVectoredExceptionHandler(1, fault);
  std::printf("[trace] the GPU command lists' writers go to %s\n", std::getenv("CTRN_TRACE_CMDS"));
#else
  std::printf("[trace] CTRN_TRACE_CMDS: Windows only for now\n");
#endif
}

void submitted(Memory& memory, uint32_t address, uint32_t size) {
#if defined(_WIN32)
  // CTRN_TRACE_FROM=n: the first n lists left alone (each write watched costs a fault: minutes to reach a place)
  static const long from = std::getenv("CTRN_TRACE_FROM") ? std::atol(std::getenv("CTRN_TRACE_FROM")) : 0;
  if (++g_lists <= from) return;
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_sources_armed) { // once the game sends lists, the places it prepares them in are mapped
    g_sources_armed = true;
    for (const char* p = std::getenv("CTRN_TRACE_WATCH"); p && *p;) {
      char* end;
      const uint32_t start = static_cast<uint32_t>(std::strtoul(p, &end, 16));
      const uint32_t bytes = *end == ':' ? static_cast<uint32_t>(std::strtoul(end + 1, &end, 16)) : 0;
      for (uint32_t a = start & ~0xFFFu; a < start + bytes; a += 0x1000) {
        if (!memory.host(a)) continue;
        const uintptr_t page = reinterpret_cast<uintptr_t>(memory.fastmem() + a);
        g_source_pages.insert(page);
        if (!g_watched.insert(page).second) continue;
        DWORD old;
        VirtualProtect(reinterpret_cast<void*>(page), 0x1000, PAGE_READONLY, &old);
      }
      std::printf("[trace] watching %08x, %x bytes\n", start, bytes);
      p = *end == ',' ? end + 1 : end;
      if (end == p && *p) break;
    }
  }
  // the list, then the pieces it jumps to (0x23C, 0x23D: the places at 0x23A, 0x23B, their sizes at 0x238, 0x239)
  std::vector<uintptr_t> pages;
  std::set<uint32_t> seen;
  uint32_t uniform = 0, jump[4] = {};
  for (uint32_t pieces = 0; size && pieces < 65536; ++pieces) {
    const bool first_time = seen.insert(address).second; // a piece run several times counts once
    for (uint32_t i = 0; first_time && i + 4 <= size; i += 4) {
      // the game's own view of its memory (fastmem): where its code writes, so where a protection traps it; the
      // host writes through the section instead, which these pages do not watch (its words count as unknown)
      if (!memory.host(address + i)) continue;
      const uint8_t* word = memory.fastmem() + address + i;
      const auto found = g_writers.find(reinterpret_cast<uintptr_t>(word));
      ++g_counts[found != g_writers.end() ? found->second : Writer{}];
      ++g_words;
      const uintptr_t page = reinterpret_cast<uintptr_t>(word) & ~uintptr_t{0xFFF};
      if (pages.empty() || pages.back() != page) pages.push_back(page);
    }
    // the vertex shader's float uniforms (0x2C1-0x2C8), by register and length: who wrote each one's last changed word
    uint32_t next = 0, next_size = 0;
    for (uint32_t i = 0; i + 8 <= size;) {
      if (!memory.host(address + i) || !memory.host(address + i + 4)) break;
      const uint32_t first = memory.read32(address + i), header = memory.read32(address + i + 4);
      const uint32_t reg = header & 0x3FFu, extra = header >> 20 & 0x7FFu;
      if (i + 8 + extra * 4 > size) break;
      const bool with_data = reg == 0x2C0u && header >> 31 && extra >= 3u;
      if (reg == 0x2C0u) uniform = first;
      if (with_data || (reg >= 0x2C1u && reg <= 0x2C8u)) {
        const uint32_t words = with_data ? extra : extra + 1u, vec4s = words / (uniform >> 31 ? 4u : 3u);
        for (uint32_t k = extra; k > 0; --k) {
          const auto found = g_writers.find(reinterpret_cast<uintptr_t>(memory.fastmem() + address + i + 4 + k * 4));
          if (found == g_writers.end() && k > 1) continue;
          ++g_uniforms[{(uniform & 0xFFu) << 8 | (vec4s & 0xFFu), found == g_writers.end() ? Writer{} : found->second}];
          break;
        }
      }
      for (uint32_t k = 0; k <= extra; ++k) {
        const uint32_t r = header >> 31 ? reg + k : reg;
        if (r < 0x238u || r > 0x23Du) continue;
        if (r < 0x23Cu) jump[r - 0x238u] = k ? memory.read32(address + i + 4 + k * 4) : first;
        else next = seen_by_game(memory, jump[r - 0x23Cu + 2u] * 8u), next_size = jump[r - 0x23Cu] * 8u;
      }
      i += 8 + extra * 4;
      i = (i + 7u) & ~7u;
      if (next) break;
    }
    address = next, size = next ? next_size : 0;
  }
  // the next lists written there are watched
  for (uintptr_t page : pages) {
    if (!g_watched.insert(page).second) continue;
    DWORD old;
    VirtualProtect(reinterpret_cast<void*>(page), 0x1000, PAGE_READONLY, &old);
  }
#else
  (void)memory, (void)address, (void)size;
#endif
}

void report() {
  std::lock_guard<std::mutex> lock(g_mutex);
  std::vector<std::pair<uint64_t, Writer>> rows;
  std::map<uint32_t, uint64_t> by_function;
  for (const auto& [w, n] : g_counts) rows.emplace_back(n, w), by_function[w.fn[0]] += n;
  std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
  if (const char* path = std::getenv("CTRN_TRACE_CMDS")) {
    std::ofstream out(path);
    out << "words,writer,caller,caller2,caller3,caller4,caller5\n";
    for (const auto& [n, w] : rows) {
      out << n;
      for (uint32_t fn : w.fn) out << ',' << name(fn);
      out << '\n';
    }
  }
  if (const char* path = std::getenv("CTRN_TRACE_CMDS")) {
    std::ofstream out(std::string(path) + ".uniforms.csv");
    out << "times,register,vec4s,writer,caller,caller2,caller3,caller4,caller5\n";
    for (const auto& [key, n] : g_uniforms) {
      out << n << ',' << (key.first >> 8) << ',' << (key.first & 0xFFu);
      for (uint32_t fn : key.second.fn) out << ',' << name(fn);
      out << '\n';
    }
  }
  std::vector<std::pair<uint64_t, uint32_t>> top;
  for (const auto& [fn, n] : by_function) top.emplace_back(n, fn);
  std::sort(top.rbegin(), top.rend());
  std::printf("[trace] %ld lists sent\n", g_lists);
  std::printf("[trace] %llu command words sent; by the function that wrote them:\n", static_cast<unsigned long long>(g_words));
  for (size_t i = 0; i < top.size() && i < 20; ++i)
    std::printf("[trace]   %5.1f %%  %s\n", g_words ? 100.0 * top[i].first / g_words : 0.0, name(top[i].second).c_str());
  if (g_source_pages.empty()) return;
  // the watched places (CTRN_TRACE_WATCH): next to the table, <file>.sources.csv
  std::vector<std::pair<uint64_t, Writer>> sources;
  for (const auto& [w, n] : g_source_counts) sources.emplace_back(n, w);
  std::sort(sources.begin(), sources.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
  if (const char* path = std::getenv("CTRN_TRACE_CMDS")) {
    std::ofstream out(std::string(path) + ".sources.csv");
    out << "words,writer,caller,caller2,caller3,caller4,caller5\n";
    for (const auto& [n, w] : sources) {
      out << n;
      for (uint32_t fn : w.fn) out << ',' << name(fn);
      out << '\n';
    }
  }
  std::printf("[trace] %llu words written in the watched places\n", static_cast<unsigned long long>(g_source_words));
}

} // namespace host::trace
