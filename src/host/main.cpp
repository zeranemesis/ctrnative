// The port's native host: the recompiled game on our own kernel and services,
// drawn by picanative in its SDL3 window, no emulator.
// usage: ctrnative <module> <rom.3ds>  (or <module> <code.bin> <exheader.bin>)
// CTRN_HEADLESS=1: no window; CTRN_FRAMES=n: stop after n frames.
#include "profiler.hpp"
#include "cheats.hpp"
#include "dsp.hpp"
#include "csnd.hpp"
#include "engine_interp.hpp"
#include "gfx_native.hpp"
#include "gsp.hpp"
#include "kernel.hpp"
#include "memory.hpp"
#include "module.hpp"
#include "native.hpp"
#include "rom.hpp"
#include "report.hpp"
#include "input.hpp"
#include "overlay.hpp"
#include "services.hpp"
#include "trace.hpp"
#include "savestate.hpp"
#include "state_ui.hpp"
#include "fetch.hpp"
#include "y2r.hpp"

#include <chrono>
#include <filesystem>
#include <future>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <thread>
#include <array>
#include <atomic>
#include <set>
#include <memory>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <vector>
#include <map>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <timeapi.h>
#pragma comment(lib, "winmm.lib")
#else
#include <csignal>
#include <sys/mman.h>
#include <sys/resource.h>
#endif
#include "../tr.hpp"

namespace {

class DeadlineTimer {
 public:
  DeadlineTimer() = default;
  DeadlineTimer(const DeadlineTimer&) = delete;
  DeadlineTimer& operator=(const DeadlineTimer&) = delete;

  ~DeadlineTimer() {
#if defined(_WIN32)
    if (timer_) CloseHandle(timer_);
#endif
  }

  void wait_until(std::chrono::steady_clock::time_point at) const {
#if defined(_WIN32)
    const auto remaining = at - std::chrono::steady_clock::now();
    if (remaining <= std::chrono::steady_clock::duration::zero()) return;
    if (timer_) {
      using TimerTicks = std::chrono::duration<long long, std::ratio<1, 10000000>>;
      LARGE_INTEGER due;
      due.QuadPart = -std::chrono::ceil<TimerTicks>(remaining).count();
      if (SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE) &&
          WaitForSingleObject(timer_, INFINITE) == WAIT_OBJECT_0) return;
    }
#endif
    std::this_thread::sleep_until(at);
  }

 private:
#if defined(_WIN32)
  HANDLE timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                        TIMER_MODIFY_STATE | SYNCHRONIZE);
#endif
};

std::vector<uint8_t> read_file(const char* path) {
  std::ifstream in(path, std::ios::binary);
  return std::vector<uint8_t>(std::istreambuf_iterator<char>(in), {});
}

uint32_t u32(const std::vector<uint8_t>& b, size_t at) {
  uint32_t v;
  std::memcpy(&v, b.data() + at, 4);
  return v;
}

// a screen w pixels wide (400 the top, 320 the bottom) as a PPM (CTRN_SHOT_EVERY): the framebuffer is stored a column at a
// time from the bottom, in the console's byte order (ABGR, BGR, then 16-bit formats)
void save_screen(pn_engine* engine, host::Memory& memory, const pn_screen& s, const std::string& path, uint32_t w) {
  static const uint32_t bpp[] = {4, 3, 2, 2, 2, 2, 2, 2};
  const uint32_t f = s.format & 7, px = bpp[f], stride = s.stride ? s.stride : 240 * px, h = 240;
  if (!s.address) return;
  // the first call starts the GPU's copy back, the second waits for it to land in memory
  pn_sync_for_cpu(engine, s.address, stride * w);
  pn_sync_for_cpu(engine, s.address, stride * w);
  const uint8_t* fb = memory.physical(s.address, stride * w);
  if (!fb) return;
  std::vector<uint8_t> rgb(w * h * 3);
  for (uint32_t x = 0; x < w; ++x)
    for (uint32_t y = 0; y < h; ++y) {
      const uint8_t* p = fb + x * stride + (h - 1 - y) * px;
      uint8_t* o = &rgb[(y * w + x) * 3];
      const uint16_t v = static_cast<uint16_t>(p[0] | p[1] << 8);
      if (f == 0) o[0] = p[3], o[1] = p[2], o[2] = p[1];
      else if (f == 1) o[0] = p[2], o[1] = p[1], o[2] = p[0];
      else if (f == 2) o[0] = (v >> 11) << 3, o[1] = ((v >> 5) & 63) << 2, o[2] = (v & 31) << 3;
      else if (f == 3) o[0] = (v >> 11) << 3, o[1] = ((v >> 6) & 31) << 3, o[2] = ((v >> 1) & 31) << 3;
      else o[0] = (v >> 12) << 4, o[1] = ((v >> 8) & 15) << 4, o[2] = ((v >> 4) & 15) << 4;
    }
  // the engine's draw count so far: a run that draws nothing is stuck, whatever the picture
  uint64_t st[3];
  pn_stats(engine, st);
  std::printf("[host] shot %s: draws %llu, pipelines %llu, shader errors %llu, framebuffer %08x format %u stride %u\n",
              path.c_str(), static_cast<unsigned long long>(st[0]), static_cast<unsigned long long>(st[1]),
              static_cast<unsigned long long>(st[2]), s.address, s.format, stride);
  std::ofstream out(path, std::ios::binary);
  out << "P6\n" << w << " " << h << "\n255\n";
  out.write(reinterpret_cast<const char*>(rgb.data()), static_cast<std::streamsize>(rgb.size()));
}

#if defined(_WIN32)
// a crash nothing else caught (a decompiled function run without the check):
// the faulting module and offset, for llvm-objdump on that DLL
const host::Module* g_crash_module = nullptr; // to name the guest function a crash is in
host::Kernel* g_crash_kernel = nullptr;        // to show the guest thread's registers and stack

// the guest calls that led to a fault: the translated functions' frames on the host's stack (each calls the next)
void print_guest_callers(const host::Module& module, CONTEXT walk, const char* tag) {
  std::fprintf(stderr, "%s called from the guest functions:", tag);
  for (int depth = 0; depth < 24 && walk.Rip; ++depth) {
    DWORD64 base = 0;
    PRUNTIME_FUNCTION entry = RtlLookupFunctionEntry(walk.Rip, &base, nullptr);
    if (!entry) break;
    void* data = nullptr;
    DWORD64 frame = 0;
    RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, walk.Rip, entry, &walk, &data, &frame, nullptr);
    if (const uint32_t guest = module.guest_function(reinterpret_cast<void*>(walk.Rip))) std::fprintf(stderr, " %08x", guest);
  }
  std::fprintf(stderr, "\n");
}

LONG WINAPI report_crash(EXCEPTION_POINTERS* e) {
  void* pc = e->ExceptionRecord->ExceptionAddress;
  if (g_crash_module)
    if (const uint32_t guest = g_crash_module->guest_function(pc))
      std::fprintf(stderr, "[host] crash in the guest function %08x\n", guest);
  if (g_crash_module) print_guest_callers(*g_crash_module, *e->ContextRecord, "[host]");
  // the guest thread's registers as its context holds them (the translated code may keep newer ones in its own),
  // and the top of its stack
  if (g_crash_kernel)
    if (auto t = g_crash_kernel->current()) {
      const uint32_t* r = t->ctx.r;
      for (int i = 0; i < 16; ++i)
        std::fprintf(stderr, "%sr%d=%08x%s", i % 8 ? " " : "[host] ", i, r[i], i % 8 == 7 ? "\n" : "");
      for (uint32_t n = 0; n < 0x700; n += 32) {
        uint32_t w[8] = {};
        g_crash_kernel->memory().read((r[13] & ~3u) + n, w, sizeof w);
        std::fprintf(stderr, "[host] stack +%03x: %08x %08x %08x %08x %08x %08x %08x %08x\n", n, w[0], w[1], w[2], w[3],
                     w[4], w[5], w[6], w[7]);
      }
      std::fflush(stderr);
      g_crash_kernel->print_threads(); // without the lock: a crash report, a torn line at worst
    }
  HMODULE module = nullptr;
  char name[MAX_PATH] = "?";
  if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         static_cast<LPCSTR>(pc), &module))
    GetModuleFileNameA(module, name, sizeof name);
  std::fprintf(stderr, "[host] crash: exception %08lx at %p = %s+0x%llx (access %llx)\n",
               e->ExceptionRecord->ExceptionCode, pc, name,
               static_cast<unsigned long long>(static_cast<char*>(pc) - reinterpret_cast<char*>(module)),
               e->ExceptionRecord->NumberParameters > 1 ? static_cast<unsigned long long>(e->ExceptionRecord->ExceptionInformation[1]) : 0ull);
  std::fflush(stderr);
  char why[96];
  const char* file = std::strrchr(name, '\\');
  std::snprintf(why, sizeof why, "exception %08lx dans %s", e->ExceptionRecord->ExceptionCode, file ? file + 1 : name);
  host::report::write(why);
  return EXCEPTION_CONTINUE_SEARCH;
}
#endif

// The console's GPU writes its pictures into memory as it draws; picanative keeps them on the host's GPU and
// writes them when the range is read. Where that is the linear heap, the game may meanwhile reuse the memory
// (a render target freed, its bytes given to other data) and the late write would wipe what it put there. So
// pages with a drawing pending are read-only in the game's view; its first write there has the drawing written
// first (pn_cpu_wrote), as on the console, then goes on. CTRN_NO_GUARD=1 turns it off.
struct Guard {
  host::Kernel* kernel = nullptr;
  host::Memory* memory = nullptr;
  pn_engine* engine = nullptr;
  std::vector<uint16_t> count; // pending ranges over each linear page
  std::vector<std::pair<uint32_t, uint32_t>> ranges;              // the pending ranges themselves (physical, size)
  uint64_t faults = 0;
  uint32_t linear() const { return kernel->linear_base(); } // asked each time: a save state brings its own
} g_guard;

void guard_protect(uint32_t page, bool guarded, uint32_t pages = 1) { // page: of the linear heap
  uint8_t* at = g_guard.memory->fastmem() + g_guard.linear() + (uint64_t{page} << 12);
#if defined(_WIN32)
  DWORD old;
  VirtualProtect(at, size_t{pages} << 12, guarded ? PAGE_READONLY : PAGE_READWRITE, &old);
#else
  mprotect(at, size_t{pages} << 12, guarded ? PROT_READ : PROT_READ | PROT_WRITE);
#endif
}

// the game wrote to a guarded page (at: in the game's view): the drawing pending there written first, the page
// the game's again; false when the page is not one of ours
bool guard_hit(uintptr_t at) {
  const uintptr_t linear = reinterpret_cast<uintptr_t>(g_guard.memory->fastmem()) + g_guard.linear();
  if (at < linear || at >= linear + host::Memory::fcram_size) return false;
  const uint32_t page = static_cast<uint32_t>((at - linear) >> 12);
  auto lock = g_guard.kernel->lock();
  // the counts are the engine's hook's, which a present may call without the kernel's lock: under the engine's
  struct Engine {
    Engine() { pn_lock(g_guard.engine); }
    ~Engine() { pn_unlock(g_guard.engine); }
  } engine_lock;
  if (!g_guard.count[page]) return false; // released meanwhile (the caller checks), or never guarded
  ++g_guard.faults;
  // a write past the end of every picture pending in the page, each begun in an earlier page, needs none of them
  // (Dream Team's top screen ends at 0x144D1D90, its command lists start at 0x144D1D98, rewritten at each image:
  // the whole picture was fetched from the GPU at each image). Any other write has the page's pictures written first
  // (Mario Kart 7 reuses a picture's memory: narrowed to the bytes written, its heap was wiped again on 3 courses)
  const uint32_t at_phys = host::Memory::kFcram + static_cast<uint32_t>(at - linear);
  const uint32_t page_phys = host::Memory::kFcram + (page << 12);
  // CTRN_GUARD_PAST=1 only (Dream Team's launcher): the page's guard is lifted with the picture still pending, and a later
  // write into the picture's own bytes there goes unseen; the picture, written back after it, wiped the game's data
  // (Super Mario 3D Land reuses that memory: PyramidSpikeStage, JumpFlipGeneratorStage and BattleShipRollerStage stopped
  // on a wild pointer, 2026-12-03)
  static const bool past_allowed = std::getenv("CTRN_GUARD_PAST") != nullptr;
  bool past = past_allowed;
  for (const auto& [a, n] : g_guard.ranges)
    if (a < page_phys + 0x1000 && page_phys < a + n) past = past && a < page_phys && a + n <= at_phys;
  if (!past) pn_cpu_wrote(g_guard.engine, page_phys, 0x1000);
  if (g_guard.count[page]) g_guard.count[page] = 0, guard_protect(page, false); // whatever is left: the game's now
  return true;
}

// picanative's pending ranges (physical), under the kernel's lock
void guard_pending(void*, uint32_t address, uint32_t size, int pending) {
  if (address < host::Memory::kFcram || address >= host::Memory::kFcram + host::Memory::fcram_size || !size) return;
  if (pending) g_guard.ranges.emplace_back(address, size);
  else if (const auto it = std::find(g_guard.ranges.begin(), g_guard.ranges.end(), std::make_pair(address, size)); it != g_guard.ranges.end())
    g_guard.ranges.erase(it);
  const uint32_t first = (address - host::Memory::kFcram) >> 12;
  const uint32_t last = std::min((address - host::Memory::kFcram + size - 1) >> 12, static_cast<uint32_t>(g_guard.count.size()) - 1);
  uint32_t run = 0, run_pages = 0; // consecutive pages to change, in one call (a 384 KiB picture: 96 pages)
  for (uint32_t p = first; p <= last; ++p) {
    bool change = false;
    // the game's linear mapping of that page (none: nothing of the game's code writes there)
    if (g_guard.memory->to_physical(g_guard.linear() + (p << 12)) == host::Memory::kFcram + (p << 12)) {
      uint16_t& n = g_guard.count[p];
      if (pending) change = n++ == 0;
      else if (n) change = --n == 0;
    }
    if (change && run_pages && run + run_pages == p) ++run_pages;
    else if (change) {
      if (run_pages) guard_protect(run, pending != 0, run_pages);
      run = p, run_pages = 1;
    }
  }
  if (run_pages) guard_protect(run, pending != 0, run_pages);
}

#if defined(_WIN32)
LONG WINAPI guard_writes(EXCEPTION_POINTERS* e) {
  const EXCEPTION_RECORD& r = *e->ExceptionRecord;
  if (r.ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r.NumberParameters < 2 || r.ExceptionInformation[0] != 1 ||
      !g_guard.memory)
    return EXCEPTION_CONTINUE_SEARCH;
  const uintptr_t at = r.ExceptionInformation[1];
  if (guard_hit(at)) return EXCEPTION_CONTINUE_EXECUTION;
  // released by another thread meanwhile: write again; never guarded: not ours
  MEMORY_BASIC_INFORMATION info{};
  VirtualQuery(reinterpret_cast<void*>(at), &info, sizeof info);
  return info.Protect == PAGE_READWRITE ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}
#else
// Android, Linux: the same, from SIGSEGV; any other fault goes on to the handler that was there (Memory's report)
struct sigaction g_guard_previous;
void guard_writes(int signal, siginfo_t* info, void* context) {
  if (info->si_code == SEGV_ACCERR && g_guard.memory && guard_hit(reinterpret_cast<uintptr_t>(info->si_addr))) return;
  if (g_guard.memory) { // released by another thread meanwhile: the page writable again, the write retried
    const uintptr_t linear = reinterpret_cast<uintptr_t>(g_guard.memory->fastmem()) + g_guard.linear();
    const uintptr_t at = reinterpret_cast<uintptr_t>(info->si_addr);
    if (info->si_code == SEGV_ACCERR && at - linear < host::Memory::fcram_size &&
        !g_guard.count[(at - linear) >> 12]) {
      guard_protect(static_cast<uint32_t>((at - linear) >> 12), false);
      return;
    }
  }
  if (g_guard_previous.sa_flags & SA_SIGINFO) g_guard_previous.sa_sigaction(signal, info, context);
  else if (g_guard_previous.sa_handler != SIG_DFL && g_guard_previous.sa_handler != SIG_IGN) g_guard_previous.sa_handler(signal);
  else sigaction(signal, &g_guard_previous, nullptr); // the access faults again, there: the default action
}
#endif

#if defined(_WIN32)

// CTRN_WATCH_WRITE=address: every write to the 4 bytes of guest memory there, by the game's code, the host or the
// GPU engine, with the writer (module and offset), the guest function last entered and the value: the pages
// holding them, in the game's view of its memory (fastmem, its code's writes) and the host's (the services' and
// the engine's), are made read-only, each write faults, runs one step and the page is protected again
struct {
  uintptr_t at[2] = {};
  void* page[2] = {};
  int hit = -1; // the view the step under way writes through
  const host::Kernel* kernel = nullptr;
  const host::Module* module = nullptr;
  uint32_t guest = 0, before = 0;
  bool ours = false;
} g_watch;

LONG WINAPI watch_writes(EXCEPTION_POINTERS* e) {
  const EXCEPTION_RECORD& r = *e->ExceptionRecord;
  if (!g_watch.page[0]) return EXCEPTION_CONTINUE_SEARCH;
  DWORD old;
  int view = -1;
  if (r.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r.NumberParameters > 1 && r.ExceptionInformation[0] == 1)
    for (int v = 0; v < 2; ++v)
      if (r.ExceptionInformation[1] - reinterpret_cast<uintptr_t>(g_watch.page[v]) < 0x1000) view = v;
  if (view >= 0) {
    const uintptr_t a = r.ExceptionInformation[1];
    g_watch.hit = view;
    g_watch.ours = a + 8 > g_watch.at[view] && a < g_watch.at[view] + 4;
    if (g_watch.ours) {
      std::memcpy(&g_watch.before, reinterpret_cast<void*>(g_watch.at[view]), 4);
      HMODULE module = nullptr;
      char name[MAX_PATH] = "?";
      if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                             static_cast<LPCSTR>(r.ExceptionAddress), &module))
        GetModuleFileNameA(module, name, sizeof name);
      const char* base = std::strrchr(name, '\\');
      std::fprintf(stderr, "[watch] %08x written by %s+0x%llx (guest function %08x), guest code last entered %08x",
                   g_watch.guest, base ? base + 1 : name,
                   static_cast<unsigned long long>(static_cast<char*>(r.ExceptionAddress) - reinterpret_cast<char*>(module)),
                   g_watch.module ? g_watch.module->guest_function(r.ExceptionAddress) : 0,
                   g_watch.kernel ? g_watch.kernel->running_pc() : 0);
    }
    VirtualProtect(g_watch.page[view], 0x1000, PAGE_READWRITE, &old);
    e->ContextRecord->EFlags |= 0x100; // one instruction, then protected again
    return EXCEPTION_CONTINUE_EXECUTION;
  }
  if (r.ExceptionCode == EXCEPTION_SINGLE_STEP && g_watch.hit >= 0) {
    if (g_watch.ours) {
      uint32_t now;
      std::memcpy(&now, reinterpret_cast<void*>(g_watch.at[g_watch.hit]), 4);
      std::fprintf(stderr, ": %08x -> %08x (%s)\n", g_watch.before, now, g_watch.hit ? "host's view" : "game's view");
      if (g_watch.module && !g_watch.hit) print_guest_callers(*g_watch.module, *e->ContextRecord, "[watch]");
      g_watch.ours = false;
    }
    VirtualProtect(g_watch.page[g_watch.hit], 0x1000, PAGE_READONLY, &old);
    g_watch.hit = -1;
    return EXCEPTION_CONTINUE_EXECUTION;
  }
  return EXCEPTION_CONTINUE_SEARCH;
}
#endif

} // namespace

#if defined(__ANDROID__)
void ctrn_android_game_over(const std::string& why); // android.cpp
#endif

int main(int argc, char** argv) {
#if defined(_WIN32)
  SetUnhandledExceptionFilter(report_crash);
#endif
  const auto started = std::chrono::steady_clock::now();
  if (argc != 3 && argc != 4) {
    std::fprintf(stderr, "usage: ctrnative <module> <rom.3ds>\n       ctrnative <module> <code.bin> <exheader.bin>  (with CTRN_ROM for the RomFS)\n");
    return 2;
  }
  host::report::start(argv[2], argv[1]);
  // the game: a decrypted ROM, or its code and exheader already extracted
  host::Rom rom;
  std::string rom_error;
  if (argc == 3) {
    if (!rom.load(argv[2], rom_error)) {
      std::fprintf(stderr, "%s: %s\n", argv[2], rom_error.c_str());
      return 2;
    }
#if defined(_WIN32)
    _putenv_s("CTRN_ROM", argv[2]); // the services read the RomFS from it
#else
    setenv("CTRN_ROM", argv[2], 1);
#endif
  } else {
    rom.code = read_file(argv[2]), rom.exheader = read_file(argv[3]);
    if (rom.exheader.size() >= 8)
      rom.title.assign(reinterpret_cast<const char*>(rom.exheader.data()), strnlen(reinterpret_cast<const char*>(rom.exheader.data()), 8));
  }
  // The ROM's bytes into the system's file cache, in the background, from the start. Read only where the game asks
  // for them, from a hard disk never read before, each read made the whole game wait (the services read with the
  // kernel's lock held): Majora's Mask 3D stopped 0.2 s, once to three times a zone, at a shop's first words (the
  // ROMs on a 4 TB hard disk). Not headless (the test runs), nor on Android (flash, and little memory to spare).
  // CTRN_NO_ROM_WARM=1: not.
#if !defined(__ANDROID__)
  if (const char* rom_file = std::getenv("CTRN_ROM"); rom_file && !std::getenv("CTRN_HEADLESS") && !std::getenv("CTRN_NO_ROM_WARM"))
    std::thread([path = std::string(rom_file)] {
      std::ifstream in(path, std::ios::binary);
      std::vector<char> block(4u << 20);
      while (in.read(block.data(), static_cast<std::streamsize>(block.size()))) {}
    }).detach();
#endif
  const std::vector<uint8_t>& code = rom.code;
  const std::vector<uint8_t>& exheader = rom.exheader;
  if (code.empty() || exheader.size() < 0x400) {
    std::fprintf(stderr, "cannot read the code or the exheader\n");
    return 2;
  }
  {
    uint64_t hash = 14695981039346656037ull; // FNV-1a: which code this is, to compare runs
    for (uint8_t b : code) hash = (hash ^ b) * 1099511628211ull;
    std::printf("[host] %s: code %zu bytes, fnv %016llx\n", rom.title.c_str(), code.size(), static_cast<unsigned long long>(hash));
  }
  // the exheader's code set: .text, .rodata, .data (address, pages, size), stack, bss
  host::Kernel::Image image{};
  image.code = code.data();
  image.code_size = static_cast<uint32_t>(code.size());
  image.text_address = u32(exheader, 0x10), image.text_pages = u32(exheader, 0x14);
  image.stack_size = u32(exheader, 0x1C);
  image.ro_address = u32(exheader, 0x20), image.ro_pages = u32(exheader, 0x24);
  image.data_address = u32(exheader, 0x30), image.data_pages = u32(exheader, 0x34), image.data_size = u32(exheader, 0x38);
  image.bss_size = u32(exheader, 0x3C);
  image.priority = exheader[0x20F];
  std::memcpy(image.name, exheader.data(), 8);
  std::memcpy(&image.program_id, exheader.data() + 0x200, 8);
  for (uint32_t at = 0x370; at < 0x3E0; at += 4) // the kernel's descriptors: 1111110 and the version the game is made for
    if (const uint32_t d = u32(exheader, at); d >> 25 == 0x7E) image.kernel_version = d & 0xFFFF;
  // the application's memory by the old 3DS's system mode, flag 0's high nibble: 0 prod 64 MiB, 2 dev1 96 MiB,
  // 3 dev2 80 MiB, 4 dev3 72 MiB, 5 dev4 32 MiB
  // CTRN_MEMORY_MODE: the loader's override (Luma's, as a plugin loader sets it for the title it starts)
  const char* memory_mode = std::getenv("CTRN_MEMORY_MODE");
  switch (memory_mode ? std::atoi(memory_mode) : exheader[0x20E] >> 4) {
  case 2: image.app_memory = 96u << 20; break;
  case 3: image.app_memory = 80u << 20; break;
  case 4: image.app_memory = 72u << 20; break;
  case 5: image.app_memory = 32u << 20; break;
  default: image.app_memory = 64u << 20; break;
  }
  // CTRN_APP_MEMORY_MB=n: another size, to tell a game short of memory from one that is broken (diagnosis only)
  // a game for the New 3DS alone (title IDs 000400000F7xxxxx: Xenoblade Chronicles 3D, Fire Emblem Warriors): that
  // console's memory. One that runs on both stays on the old 3DS, the one every game here is known to run on
  image.new_3ds = exheader[0x20D] & 15 && (u32(exheader, 0x200) >> 24) == 0x0F;
  if (image.new_3ds) host::Memory::fcram_size = 0x10000000, image.app_memory = ((exheader[0x20D] & 15) == 2 ? 178u : 124u) << 20;
  g_guard.count.resize(host::Memory::fcram_size >> 12);
  if (const char* mb = std::getenv("CTRN_APP_MEMORY_MB")) image.app_memory = static_cast<uint32_t>(std::atoi(mb)) << 20;
  const std::string& title = rom.title;
  const uint64_t program_id = uint64_t{u32(exheader, 0x200)} | uint64_t{u32(exheader, 0x204)} << 32;
  const bool mario_tennis = program_id == 0x000400000007C800ull;

  host::Memory memory;
  host::Module module;
  std::string error;
  // a game a plugin hooks: its module translated from the code with branches to the hooks' relays
  // (CTRN_TRANSLATED_CODE, tools/plugin_hooks.py); the game's memory keeps its own
  std::vector<uint8_t> hooked_code;
  if (const char* translated = std::getenv("CTRN_TRANSLATED_CODE")) {
    std::ifstream in(translated, std::ios::binary);
    hooked_code.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    if (hooked_code.size() != code.size()) hooked_code.clear();
  }
  if (!module.load(argv[1], hooked_code.empty() ? code.data() : hooked_code.data(), image.text_address,
                   image.code_size, error)) {
    std::fprintf(stderr, "%s\n", error.c_str());
    return 2;
  }
  // the relays themselves (CTRN_PLUGIN_HOOKS: <modules>/<base>-<hash>, its .bin and its translation)
  // shortcut: Module::add opens CTRN_MODULE_FILE on Android, upgrade when a plugin runs there
  if (const char* hooks = std::getenv("CTRN_PLUGIN_HOOKS")) {
    std::ifstream in(std::string(hooks) + ".bin", std::ios::binary);
    const std::vector<uint8_t> relays{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    const uint32_t base = static_cast<uint32_t>(std::strtoul(std::filesystem::path(hooks).filename().string().c_str(), nullptr, 16));
#if defined(_WIN32)
    const std::string library = std::string(hooks) + ".dll";
#else
    const std::string library = std::string(hooks) + ".so";
#endif
    if (relays.empty() || !module.add(library, relays.data(), base, static_cast<uint32_t>(relays.size()), error)) {
      std::fprintf(stderr, "the relays of the plugin's hooks: %s\n", relays.empty() ? "none" : error.c_str());
      return 2;
    }
  }
#if defined(_WIN32)
  g_crash_module = &module;
#endif

  // the engine draws from the game's physical memory, and owns the window
  char message[512] = {};
  // the console's motion from the window: the tilt keys (F2 upright, F3/F4 turning at 90 degrees a second), then a
  // gamepad's own sensors and the mouse (pn_input's gyro and accel)
  const auto motion_of = [](const pn_input& in, host::Services::Input& to) {
    if (in.tilt_vertical) to.accel[1] = 0.0f, to.accel[2] = -1.0f;
    if (in.accel_on) std::copy(in.accel, in.accel + 3, to.accel);
    to.gyro[in.tilt_vertical ? 2 : 1] = -90.0f * in.tilt_yaw; // to the right: clockwise
    if (in.gyro_on)
      for (int i = 0; i < 3; ++i) to.gyro[i] += in.gyro[i];
  };
  pn_engine* engine = pn_create_ex(
      [](void* user, uint32_t address, uint32_t size) { return static_cast<host::Memory*>(user)->physical(address, size); },
      // CTRN_UNCACHED=1: no surfaces kept on the GPU, every one read back (4 times slower; captures
      // work either way, each copies its screen back from the GPU first)
      &memory,
      // CTRN_TRUST_FLUSHES=1 (a game's game.env): decoded textures kept until the game flushes its cache over them (GSP's
      // FlushDataCache, the kernel's Store/FlushProcessDataCache), as the console's GPU sees only what was flushed;
      // otherwise forgotten at each command list and hashed again (Animal Crossing: Welcome amiibo, 0.25 ms an image)
      (std::getenv("CTRN_UNCACHED") ? 0 : PN_CACHE_SURFACES) | (std::getenv("CTRN_FIXED_STEP") ? 0 : PN_ASYNC_PIPELINES) |
          (std::getenv("CTRN_TRUST_FLUSHES") && !std::getenv("CTRN_UNCACHED") ? PN_TRUST_CPU_WRITES : 0),
      message, sizeof message);
  if (!engine) {
    std::fprintf(stderr, "picanative: %s\n", message);
    return 2;
  }
  // the game's GPU programs, translated when its module was built (tools/ctrn.py), beside the module
  const std::string translated = (std::filesystem::path(argv[1]).parent_path() / "shaders.pnvs").string();
  if (!pn_load_shaders(engine, translated.c_str(), message, sizeof message))
    std::printf("[host] no shaders translated ahead (%s: %s)\n", translated.c_str(), message);
  // Warm pipelines before starting the game. Synchronous compilation can
  // exceed its budget, so in play the renderer only compiles on demand.
  // CTRN_NO_WARM=1: none ahead, none kept.
  if (!std::getenv("CTRN_NO_WARM")) {
    const std::string recipes = (std::filesystem::path(argv[1]).parent_path() / "pipelines.pnpl").string();
    std::printf("[host] %u GPU pipelines of earlier runs made again ahead\n", pn_warm_pipelines(engine, recipes.c_str()));
    // Fixed step waits for the pipelines it actually draws with.
    // All of them before the game starts: one compiled during the game is a stop of 9 to 81 ms. A PC had 10 s, and
    // left the rest once three in a row took over 20 ms, as on an integrated GPU: objects missing at every launch
#if defined(__ANDROID__)
    const bool warm = true;
#else
    const bool warm = !std::getenv("CTRN_WARM_ONLY"); // that one makes them below, telling how many are left
#endif
    if (warm && !std::getenv("CTRN_FIXED_STEP")) pn_warm_some(engine, UINT32_MAX);
  }
  // CTRN_WARM_ONLY=1 (tools/ctrn.py, once the game is built): the pipelines made, kept in the GPU's disk cache, and
  // nothing run. The game's first launch then finds them there instead of compiling them (minutes for the games of
  // 500 programs) before its first picture
  if (std::getenv("CTRN_WARM_ONLY")) {
    // the earlier runs' too; how many are left, for the menu's bar (tools/ctrn.py sums the hosts')
    for (uint32_t left = pn_warm_some(engine, 1000000), told = ~0u; left > 0; left = pn_warm_some(engine, 1000000)) {
      if (left != told) std::fprintf(stderr, "[host] earlier pipelines left %u\n", told = left);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::fprintf(stderr, "[host] earlier pipelines left 0\n");
    std::printf("[host] GPU pipelines made ahead and kept, the game not run (CTRN_WARM_ONLY)\n");
    std::fflush(stdout);
    return 0;
  }
  // the internal resolution: CTRN_SCALE times the console's (1 by default, the console's pixels: an improvement is an option)
  const char* scale_env = std::getenv("CTRN_SCALE");
  // CTRN_SSAA=2: drawn at twice that, shown at that (the window's filter averages each 2x2): 3D edges smoothed
  const int ssaa = std::getenv("CTRN_SSAA") && std::atoi(std::getenv("CTRN_SSAA")) >= 2 ? 2 : 1;
  pn_set_resolution_scale(engine, static_cast<uint32_t>((scale_env ? std::atoi(scale_env) : 1) * ssaa));
  const bool headless = std::getenv("CTRN_HEADLESS") != nullptr;
  pn_window* window = headless ? nullptr : pn_window_open(engine, title.c_str(), 2, message, sizeof message);
  if (!headless && !window) {
    std::fprintf(stderr, "window: %s\n", message);
    return 2;
  }
  if (window) pn_window_set_vsync(window, 0); // the loop below paces the frames
  // CTRN_WINDOW_SHOT=scale: with each screenshot, what a window at that scale shows (w<frame>.ppm), with no window
  pn_window* look = nullptr;
  if (const char* shot_scale = std::getenv("CTRN_WINDOW_SHOT"))
    look = pn_offscreen_open(engine, static_cast<uint32_t>(std::max(1, std::atoi(shot_scale))));
  // improvements to how the screens are shown, off by default: CTRN_FILTER bilinear (the default), nearest or
  // sharp; CTRN_EFFECTS a list of fxaa, sharpen, lcd (the 3DS screen's colors), scanlines
  // PN_ANISOTROPY and PN_MIPMAPS (picanative reads them; F1 changes them during the game, as the others)
  host::Look settings_look;
  {
    const std::string filter = std::getenv("CTRN_FILTER") ? std::getenv("CTRN_FILTER") : "";
    const std::string effects = std::getenv("CTRN_EFFECTS") ? std::getenv("CTRN_EFFECTS") : "";
    const std::string stereo = std::getenv("CTRN_STEREO") ? std::getenv("CTRN_STEREO") : "";
    settings_look.filter = filter == "nearest" ? 1 : filter == "sharp" ? 2 : 0;
    if (effects.find("fxaa") != std::string::npos) settings_look.effects |= PN_EFFECT_FXAA;
    if (effects.find("sharpen") != std::string::npos) settings_look.effects |= PN_EFFECT_SHARPEN;
    if (effects.find("lcd") != std::string::npos) settings_look.effects |= PN_EFFECT_LCD_COLORS;
    if (effects.find("scanlines") != std::string::npos) settings_look.effects |= PN_EFFECT_SCANLINES;
    settings_look.stereo = stereo == "anaglyph" ? 1 : stereo == "sbs" ? 2 : 0;
    const int anisotropy = std::getenv("PN_ANISOTROPY") ? std::atoi(std::getenv("PN_ANISOTROPY")) : 0;
    for (int n : {2, 4, 8, 16}) // the menu's steps
      if (anisotropy >= n) settings_look.anisotropy = n;
    settings_look.mipmaps = std::getenv("PN_MIPMAPS") != nullptr;
    settings_look.scale = std::clamp(scale_env ? std::atoi(scale_env) : 1, 1, 8);
    settings_look.ssaa = ssaa;
    const int upscale = std::getenv("PN_TEXTURE_UPSCALE") ? std::atoi(std::getenv("PN_TEXTURE_UPSCALE")) : 1;
    settings_look.upscale = upscale >= 4 ? 4 : upscale >= 2 ? 2 : 1; // the menu's steps
    if (window) settings_look.interp_mode = pn_window_interp_mode(window);
    auto snap_fps = [](double hz) {
      return hz >= 135.0 ? 144 : hz >= 105.0 ? 120 : hz >= 75.0 ? 90 : hz >= 45.0 ? 60 : 0;
    };
    if (const char* fps_env = std::getenv("CTRN_FPS")) {
      if (std::strcmp(fps_env, "original") == 0 || std::strcmp(fps_env, "Original") == 0) settings_look.target_fps = 0;
      else settings_look.target_fps = snap_fps(std::atof(fps_env));
    } else if (const char* ehz = std::getenv("CTRN_ENGINE_HZ")) {
      settings_look.target_fps = snap_fps(std::atof(ehz));
    } else if (const char* pi = std::getenv("PN_INTERP"); pi && std::atoi(pi) >= 2) {
      settings_look.target_fps = snap_fps(window ? pn_window_present_hz(window) : std::atoi(pi) * 30.0);
    } else if (mario_tennis && !std::getenv("CTRN_FIXED_STEP")) {
      // A 144 Hz screen gives a 30 Hz source uneven refresh slots. Replay the
      // intermediate poses while leaving the guest's native frame rate alone.
      const double refresh = pn_window_display_hz(window);
      if (std::lround(refresh) == 144) settings_look.target_fps = 144;
    }
  }
  std::function<void(int)> on_fps_change;
  const auto apply_look = [&](const host::Look& l) {
    for (pn_window* target : {window, look})
      if (target) pn_window_set_filter(target, static_cast<uint32_t>(l.filter), static_cast<uint32_t>(l.effects)),
                  pn_window_set_stereo(target, l.stereo),
                  pn_window_set_interp_mode(target, l.interp_mode);
    pn_set_texture_options(engine, l.anisotropy, l.mipmaps);
    pn_set_texture_upscale(engine, l.upscale);
    pn_set_resolution_scale(engine, static_cast<uint32_t>(l.scale * l.ssaa)); // during a game: a short reload
    // the window at that scale too: a 3x picture shrunk into the 2x window it opened as looked like no change
    static int sized = 0;
    if (window && l.scale != sized) pn_window_set_size_scale(window, static_cast<uint32_t>(sized = l.scale));
    if (on_fps_change) on_fps_change(l.target_fps);
  };
  // how the screens share the window: CTRN_LAYOUT auto (the default: stacked or side, by the window's shape), stacked
  // (the console's), side, large or top (F10 cycles them)
  if (const char* layout = std::getenv("CTRN_LAYOUT"); (window || look) && layout) {
    pn_window* const shown = window ? window : look; // (no window: what CTRN_WINDOW_SHOT's would show)
    const std::string name = layout;
    // custom: the player's own (the menu's), CTRN_LAYOUT_TOP and CTRN_LAYOUT_BOTTOM each "x,y,width,height" in the
    // console's pixels (a width of 0 hides the screen)
    float top[4] = {0, 0, 400, 240}, bottom[4] = {40, 240, 320, 240};
    const char* top_at = std::getenv("CTRN_LAYOUT_TOP");
    const char* bottom_at = std::getenv("CTRN_LAYOUT_BOTTOM");
    if (name == "custom" && top_at && bottom_at && std::sscanf(top_at, "%f,%f,%f,%f", &top[0], &top[1], &top[2], &top[3]) == 4 &&
        std::sscanf(bottom_at, "%f,%f,%f,%f", &bottom[0], &bottom[1], &bottom[2], &bottom[3]) == 4)
      pn_window_set_custom_layout(shown, top, bottom);
    else
    pn_window_set_layout(shown, name == "side" ? PN_LAYOUT_SIDE_BY_SIDE : name == "large" ? PN_LAYOUT_LARGE_TOP
                                 : name == "top"  ? PN_LAYOUT_TOP_ONLY : name == "auto" ? PN_LAYOUT_AUTO : PN_LAYOUT_STACKED);
  }
  apply_look(settings_look);

  host::Kernel kernel(memory, module);
#if defined(_WIN32)
  g_crash_kernel = &kernel;
  if (!std::getenv("CTRN_UNCACHED") && !std::getenv("CTRN_NO_GUARD")) {
    g_guard.kernel = &kernel, g_guard.memory = &memory, g_guard.engine = engine;
    AddVectoredExceptionHandler(1, guard_writes);
    pn_set_pending_hook(engine, guard_pending, nullptr);
  }
#else
  if (!std::getenv("CTRN_UNCACHED") && !std::getenv("CTRN_NO_GUARD")) {
    g_guard.kernel = &kernel, g_guard.memory = &memory, g_guard.engine = engine;
    struct sigaction action = {};
    action.sa_sigaction = guard_writes;
    action.sa_flags = SA_SIGINFO | SA_NODEFER | SA_ONSTACK; // on the game threads' 1 MB signal stack (kernel.cpp)
    sigaction(SIGSEGV, &action, &g_guard_previous);
    pn_set_pending_hook(engine, guard_pending, nullptr);
  }
#endif
  if (host::trace::on()) host::trace::start(module);
  host::GfxNatives gfx_natives(kernel, engine);
  kernel.set_natives([&](host::Thread& thread, uint32_t which) { return gfx_natives.call(thread, which); });
  host::Services services;
  services.module = &module;
  services.program_id = program_id;
  services.language = console_language(rom.regions); // the player's language, as a console of the game's region has it
  services.region = console_region(rom.regions);
  host::Gsp gsp(kernel, engine);
  if (std::getenv("CTRN_TRUST_FLUSHES")) kernel.on_cache_flushed = [&gsp](uint32_t address, uint32_t size) { gsp.cpu_flushed(address, size); };
  host::EngineInterp engine_interp(memory);
  gfx_natives.set_engine_interp(&engine_interp);
  gsp.set_engine_interp(&engine_interp);
  gsp.set_stereo(settings_look.stereo != 0);
  host::Dsp dsp(kernel);
  host::Csnd csnd(kernel);
  host::Y2r y2r;
  host::native = {&kernel, &gsp, &dsp, &services}; // the native API the platform layer calls
  kernel.set_services([&](host::Kernel& k, host::Thread& t, const std::string& name, uint32_t* command) {
    if (name == "gsp::Gpu") return gsp.handle(t, command);
    if (name == "dsp::DSP") return dsp.handle(t, command);
    if (name == "csnd:SND") return csnd.handle(t, command);
    if (name == "y2r:u") return y2r.handle(k, command);
    return services.handle(k, t, name, command) || services.answer_neutrally(name, command);
  });
  kernel.load(image);
  services.read_jump(kernel);
  services.load_plugin(kernel);
  std::printf("[host] %u recompiled entries; running natively (no emulator, no interpreter)\n", module.entry_count());
  std::fflush(stdout);
#if defined(_WIN32)
  timeBeginPeriod(1); // waits to the millisecond: audio frames are 4.9 ms
  {
    // Windows 11 lets a process with no window in view (minimised, covered, CTRN_HEADLESS) wait to 15.6 ms
    // whatever it asked: the audio frames came three at a time, the game between them none. DKCR 3D's sound
    // thread then saw three frames at once, started a voice whose buffers were still queued and froze. Kept
    // to the millisecond in view or not
#if !defined(PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION)
#define PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION 0x4
#endif
    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    state.StateMask = 0; // not ignored
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof state);
  }
#endif
  // CTRN_FIXED_STEP=1: the game's time is virtual, moved frame by frame and audio block by audio block: a run
  // replays the same (same inputs, same pictures), to compare two builds picture by picture
  const bool fixed_step = std::getenv("CTRN_FIXED_STEP") != nullptr;
  // the PC's camera as the console's once a game captures, in real time with a window; a test's picture
  // (CTRN_CAMERA_TEST_PPM) everywhere. CTRN_NO_CAMERA=1: black pictures, as without one
  // a run its inputs come from (a test, a measure: no one at the PC) gets none of them: answered at once, black, silence
  const bool scripted = std::getenv("CTRN_INPUT_SCRIPT") != nullptr || std::getenv("CTRN_PRESS_A") != nullptr;
  services.camera_on = std::getenv("CTRN_NO_CAMERA") == nullptr &&
                       ((window && !fixed_step && !scripted) || std::getenv("CTRN_CAMERA_TEST_PPM") != nullptr);
  // the PC's microphone as the console's while a game samples, in real time with a window. CTRN_NO_MIC=1: silence
  services.mic_on = window && !fixed_step && !scripted && std::getenv("CTRN_NO_MIC") == nullptr;
  // CTRN_AMIIBO=<dump.bin>: that amiibo on the reader from the start (F1 lifts it or puts another)
  if (const char* amiibo = std::getenv("CTRN_AMIIBO")) {
    auto lock = kernel.lock();
    services.amiibo_place(kernel, amiibo);
    settings_look.amiibo = services.amiibo_file().wstring();
  }
  // Mario Tennis Open (EUR) underruns its streaming voices when audio and guest scheduling run independently.
  // Advance through each DSP deadline in guest time while pacing the window by the host clock.
  const bool guest_deadlines = fixed_step || mario_tennis;
  engine_interp.set_fixed_step(fixed_step);
  std::atomic<bool> engine_presented{false};
  std::atomic<uint64_t> engine_frame_counter{0};
  // Universal FPS control (Original / 60 / 120 / 144 FPS):
  // - Games with an Option 2 engine override (detected via SVC 50 -> engine_interp.used_by_game()) run native
  //   decoupled sub-frames directly from the game engine.
  // - All other 3DS games seamlessly use picanative's universal GPU frame interpolation via the presenter thread.
  std::atomic<double> active_present_hz{0.0};
  host::StateUi state_ui(window); // what a save state shows over the game
  std::mutex shown_mutex;
  std::array<pn_screen, 2> shown_now{};
  double shown_at = 0; // the console's refresh they are of
  std::atomic<bool> presenter_stop{false};
  std::thread presenter;
  std::atomic<bool> engine_pacer_stop{false};
  // each image of the queue's notes, by the tag it carries in the queue: when it was put there, and when the game read
  // the buttons for it (CTRN_ENGINE_PRESENT_LOG, CTRN_PRESENT_NS_LOG). Kept in lists beside the queue, a list cleared
  // when nothing was shown (while the image being queued had its notes already) left each wait counted against a later
  // image: the shortest wait read 2 ms with one image more waiting (Mario Golf World Tour, 39 ms from the buttons in
  // one run, 25 in the next)
  struct QueueNote {
    std::chrono::steady_clock::time_point made, tick;
  };
  std::mutex age_mu;
  std::map<uint64_t, QueueNote> queue_notes;
  uint64_t queue_tags = 0;
  // An exact game's images wait in the queue for however long the first present happened to leave them: 5 ms of age
  // for nothing on the PC at 144 (the presents cannot be drawn sooner: each takes its time). The host's refresh is
  // moved instead, by what the queue's thread asks here (ns, later when positive): the game's steps, and the images
  // with them, come that much later, until the shortest wait of half a second of presents is 2 ms.
  std::atomic<int64_t> refresh_shift_ns{0};
  std::thread engine_pacer;
  std::mutex engine_pacer_mu;
  std::condition_variable engine_pacer_cv;
  uint64_t engine_queued = 0; // images put in the queue so far (under engine_pacer_mu)
  const auto stop_engine_pacer = [&] {
    if (engine_pacer.joinable()) {
      engine_pacer_stop.store(true, std::memory_order_relaxed);
      engine_pacer_cv.notify_all();
      engine_pacer.join();
    }
    engine_pacer_stop.store(false, std::memory_order_relaxed);
    if (window) pn_window_clear_queue(window);
  };
  const auto ensure_engine_pacer = [&] {
    if (engine_pacer.joinable() || !window || fixed_step) return;
    engine_pacer_stop.store(false, std::memory_order_relaxed);
    engine_pacer = std::thread([&] {
#if defined(__ANDROID__)
      setpriority(PRIO_PROCESS, 0, -10);
#endif
      auto next_at = std::chrono::steady_clock::now();
      std::chrono::steady_clock::time_point shown_last{}; // when an image of the queue was last handed over
      std::chrono::steady_clock::time_point held_last{};  // when the system last held a hand-over (its queue full)
      while (!engine_pacer_stop.load(std::memory_order_relaxed)) {
        bool display_paced = false;
        // Android: the next picture at CTRN_PRESENT_OFFSET_US (3000 by default) after one of the display's own
        // refreshes, each at the same place in it. Handed over whenever they were made, the four images of a step
        // fell at four places: some reached the display 14 ms later, others 26.
        {
          static const int64_t offset = (std::getenv("CTRN_PRESENT_OFFSET_US") ? std::atoll(std::getenv("CTRN_PRESENT_OFFSET_US")) : 3000) * 1000;
          static const bool pacing = std::getenv("CTRN_PRESENT_PACED") != nullptr;
          int64_t at = 0, lasts = 0;
          if (pacing && pn_display_refresh(&at, &lasts)) {
            const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            int64_t slot = at + offset;
            slot += ((now_ns + 500000 - slot) / lasts + 1) * lasts; // the first one over half a millisecond away
            next_at = std::chrono::steady_clock::time_point(std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::nanoseconds(slot)));
            std::this_thread::sleep_until(next_at);
            display_paced = true;
            // the newest picture only: one made while another waited replaces it (not an exact game's: each of its
            // images is one refresh's, and those of a step are made together)
            if (!engine_interp.exact()) pn_window_queue_keep(window, 1);
          }
        }
        // the images drawn a step ahead of the console's (EngineInterp::hold_seconds): the oldest one shown once it
        // has waited that long, the display left as it is until then; the queue keeps that many more
        const double hold_s = engine_interp.exact() ? engine_interp.hold_seconds() : 0.0;
        const int hold_images = hold_s > 0.0 ? std::min(5, static_cast<int>(hold_s * engine_interp.pace_hz() + 0.5)) : 0;
        if (hold_s > 0.0) {
          std::optional<std::chrono::steady_clock::time_point> made;
          {
            std::lock_guard<std::mutex> lk(age_mu);
            if (!queue_notes.empty()) made = queue_notes.begin()->second.made;
          }
          const auto due_at = made ? *made + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(hold_s)) : next_at;
          if (made && due_at > next_at + std::chrono::milliseconds(1)) {
            next_at += std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(1.0 / std::max(1.0, engine_interp.pace_hz())));
            const auto now = std::chrono::steady_clock::now();
            if (next_at < now - std::chrono::milliseconds(50)) next_at = now;
            std::this_thread::sleep_until(next_at);
            continue;
          }
        }
        const auto present_from = std::chrono::steady_clock::now();
        double waited_ms = -1.0; // this image in the queue (CTRN_ENGINE_PRESENT_LOG)
        uint64_t queued_before;
        {
          std::lock_guard lk(engine_pacer_mu);
          queued_before = engine_queued;
        }
        uint64_t tag = 0;
        const int rem = pn_window_present_queued_tagged(window, &tag);
        std::optional<QueueNote> note; // the shown image's (the older ones' were given up with them)
        {
          std::lock_guard<std::mutex> lk(age_mu);
          if (const auto it = queue_notes.find(tag); tag && it != queue_notes.end()) note = it->second, queue_notes.erase(queue_notes.begin(), std::next(it));
        }
        {
          const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - present_from).count();
          if (ms > 2.0 && std::getenv("CTRN_ENGINE_PRESENT_LOG")) std::fprintf(stderr, "[engine-slow-show] %.2f ms%c", ms, 10);
          if (rem >= 0 && ms > 4.0) held_last = std::chrono::steady_clock::now();
        }
        if (rem < 0) {
          // No image at its time: awaited CTRN_PRESENT_GRACE_US (2000 by default) past it and shown as it comes, still
          // in its refresh of the display; the clock is kept. Not there by then, its refresh is lost and it is shown
          // at the next time. Waited for 8 ms whatever came and the clock started again from there, an image a
          // fraction of a millisecond late lost its refresh, and the ones after it were shown at any place in theirs
          // until the clock was back at its own (Super Mario 3D Land on the AYN Thor: a refresh lost every 0.85 s).
          static const auto grace = std::chrono::microseconds(std::getenv("CTRN_PRESENT_GRACE_US") ? std::atoll(std::getenv("CTRN_PRESENT_GRACE_US")) : 2000);
          const auto now = std::chrono::steady_clock::now();
          if (next_at < now - std::chrono::milliseconds(50)) next_at = now; // none for a while (a loading): from here
          std::unique_lock lk(engine_pacer_mu);
          const bool came = engine_pacer_cv.wait_until(lk, next_at + grace, [&] {
            return engine_queued != queued_before || engine_pacer_stop.load(std::memory_order_relaxed);
          });
          lk.unlock();
          if (came) continue;
          const bool animated = state_ui.active(); // a save state's, over a game that waits
          if (animated) pn_window_present_again(window);
#if defined(__ANDROID__)
          // No image for this refresh: the last one handed over again. With a picture every other refresh only (a
          // step's images but one given up), Android held each hand-over 11 to 13 ms, the renderer kept meanwhile:
          // the game's requests waited behind it, its next step was late again and the images stayed given up
          // (Mario Kart 7 on the AYN Thor: 60 images a second for 3 to 14 s after its start, or a whole race, with
          // one in ten shown 25 to 33 ms; 244 hand-overs held in 30 s). Not through a loading (none for 0.1 s).
          // CTRN_NO_PRESENT_AGAIN=1: not done.
          static const bool again = std::getenv("CTRN_NO_PRESENT_AGAIN") == nullptr;
          // Nor for CTRN_PRESENT_AGAIN_REST_MS (250 by default) after a hand-over the system held over 4 ms: its queue
          // is full, one more keeps it so, and each hand-over after it is held a refresh with the renderer kept (Mario
          // Kart 7 on the AYN Thor: 16 of a game's 46 steps over 36 ms, the game's requests waiting up to 93 ms).
          static const auto rest = std::chrono::milliseconds(std::getenv("CTRN_PRESENT_AGAIN_REST_MS") ? std::atoll(std::getenv("CTRN_PRESENT_AGAIN_REST_MS")) : 250);
          const auto now_again = std::chrono::steady_clock::now();
          if (!animated && again && engine_interp.exact() && now_again - shown_last < std::chrono::milliseconds(100) && now_again - held_last >= rest)
            pn_window_present_again(window);
#endif
          next_at += std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(1.0 / std::max(1.0, engine_interp.pace_hz())));
          std::this_thread::sleep_until(next_at);
          continue;
        }
        shown_last = std::chrono::steady_clock::now();
        {
          static double least_wait = 1e9;
          static int waits = 0;
          if (note) {
            waited_ms = std::chrono::duration<double, std::milli>(present_from - note->made).count();
            least_wait = std::min(least_wait, waited_ms);
          }
          if (++waits >= static_cast<int>(engine_interp.pace_hz() * 0.5)) {
            static const bool shifting = std::getenv("CTRN_NO_REFRESH_SHIFT") == nullptr;
            if (shifting && engine_interp.exact() && pn_display_refresh_hz() <= 0.0 && least_wait < 1e8) {
              const double shift_ms = std::clamp((least_wait - 1000.0 * hold_s - 2.0) * 0.5, -0.5, 0.5);
              refresh_shift_ns.fetch_add(static_cast<int64_t>(shift_ms * 1e6), std::memory_order_relaxed);
              if (std::getenv("CTRN_ENGINE_PRESENT_LOG"))
                std::fprintf(stderr, "[engine-queue] shortest wait %.2f ms: the refresh moved %.2f ms%c", least_wait, shift_ms, 10);
            }
            waits = 0, least_wait = 1e9;
          }
        }
        if (std::getenv("CTRN_ENGINE_PRESENT_LOG")) { // when the queue showed an image, and how many wait in it
          static auto shown = std::chrono::steady_clock::now();
          const auto at = std::chrono::steady_clock::now();
          const double age = note ? std::chrono::duration<double, std::milli>(at - note->tick).count() : -1.0; // since the game read the buttons for this image
          double place = -1.0; // where in the display's refresh the present was asked (ms after its start)
          if (int64_t d_at = 0, d_lasts = 0; pn_display_refresh(&d_at, &d_lasts) && d_lasts > 0) {
            int64_t off = (std::chrono::duration_cast<std::chrono::nanoseconds>(present_from.time_since_epoch()).count() - d_at) % d_lasts;
            if (off < 0) off += d_lasts;
            place = static_cast<double>(off) / 1e6;
          }
          std::fprintf(stderr, "[engine-shown] %.2f ms, %d waiting, age %.2f ms, in the queue %.2f ms, at %.2f ms of the refresh%c", std::chrono::duration<double, std::milli>(at - shown).count(), rem, age, waited_ms, place, 10);
          shown = at;
        }
        {
          static const bool ns_log = std::getenv("CTRN_PRESENT_NS_LOG") != nullptr;
          if (ns_log) {
            const long long tick = note ? std::chrono::duration_cast<std::chrono::nanoseconds>(note->tick.time_since_epoch()).count() : 0;
            if (tick) std::fprintf(stderr, "[present-ns] %lld %lld%c", tick,
                                   static_cast<long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()), 10);
          }
        }
        const uint32_t k_sub = std::max(1u, engine_interp.subframes());
        // A display whose rate is measured as it runs (Android) is known to 1 in 3 000 at best over a few seconds:
        // the queue is shown 1 in 2 000 faster than that, so that it empties now and then rather than fills. Shown
        // that little slower than the images were made (118.59 a second read for 118.63), one more waited every
        // 25 s: 53 to 61 ms from the buttons to the display on the AYN Thor for 44.6.
        const double nominal_hz = engine_interp.pace_hz() * (engine_interp.exact() && pn_display_refresh_hz() > 0.0 ? 1.0005 : 1.0);
        // An exact game makes as many images as the display shows, so the queue no longer empties by itself (it did
        // every 2.5 s when the game made 143.6 for 144, a picture shown twice each time). A present held back once
        // (the renderer busy) then leaves one more image waiting for good: 7 ms of age for nothing. Over a second and
        // a half with two images or more left waiting after every present: all but one of those are given up, once.
        // One is left: with none (given up as soon as the queue was seldom empty) the next late image left the
        // display without a picture, and on the AYN Thor one was given up every 4 s and a refresh missed as often.
        // Shown faster instead, the presents could not be: each takes its time.
        static int presents = 0, lowest = 1 << 20;
        lowest = std::min(lowest, rem - hold_images);
        if (++presents >= static_cast<int>(nominal_hz * 1.5)) {
          if (engine_interp.exact() && lowest >= 2 && lowest < (1 << 20)) {
            const int dropped = pn_window_queue_keep(window, rem - (lowest - 1));
            if (std::getenv("CTRN_ENGINE_PRESENT_LOG"))
              std::fprintf(stderr, "[engine-queue] %d or more waiting for 1.5 s: %d given up%c", lowest, dropped, 10);
          }
          presents = 0, lowest = 1 << 20;
        }
        // Gently trim cadence if queue exceeds 1 logic tick so latency stays low with zero drops.
        const double pace_hz = rem - hold_images > static_cast<int>(k_sub) ? nominal_hz * 1.12 : nominal_hz;
        const auto step = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(1.0 / pace_hz));
        next_at += step;
        // An exact game's images, one per refresh of the display at the console's own speed, are handed over by this
        // clock: at any place in a refresh, another at each run (45 to 54 ms from the buttons to the display on the
        // AYN Thor, Android keeping one more picture waiting or not). The clock is drawn towards one place in the
        // display's refresh (CTRN_PRESENT_OFFSET_US after it), 0.1 ms a present at most: waited for strictly at each
        // refresh instead, a present that took long missed its refresh and the queue filled (75 ms).
        static const bool free_refresh = std::getenv("CTRN_REFRESH_FREE") != nullptr; // followed, the host's own refresh is placed already
        // CTRN_PRESENT_PULL=1 (=0: not): followed too. On the AYN Thor (Mario Kart 7, 2 to 4 runs each) 45.6 to 52.6 ms
        // from the buttons at 4000, 54 at 3000, 44 to 46 at 5000 with 6 % of the refreshes missed once, 45.6 to 51
        // without: a whole refresh more or less from one run to the next either way.
#if defined(__ANDROID__)
        // Android takes a picture for the next refresh until about 0.4 ms before the Choreographer's next time, which
        // wanders against the display's real refreshes from one run to the next (3.6 ms seen): followed by default on
        // Android, 5.5 ms after it. On the Thor (Mario Kart 7, 3 runs each): 45.4 to 45.6 ms from the buttons, every
        // refresh filled; 50 to 54 at 6.5 ms (too near Android's limit), 47 to 54 not followed
        static const bool pulled = free_refresh || !std::getenv("CTRN_PRESENT_PULL") || std::atoi(std::getenv("CTRN_PRESENT_PULL")) != 0;
        static const int64_t offset_default = 5500;
#else
        static const bool pulled = free_refresh || (std::getenv("CTRN_PRESENT_PULL") && std::atoi(std::getenv("CTRN_PRESENT_PULL")) != 0);
        static const int64_t offset_default = 3000;
#endif
        if (engine_interp.exact() && pulled) {
          static const int64_t offset = (std::getenv("CTRN_PRESENT_OFFSET_US") ? std::atoll(std::getenv("CTRN_PRESENT_OFFSET_US")) : offset_default) * 1000;
          int64_t at = 0, lasts = 0;
          if (pn_display_refresh(&at, &lasts)) {
            const int64_t due = std::chrono::duration_cast<std::chrono::nanoseconds>(next_at.time_since_epoch()).count();
            int64_t off = (due - (at + offset)) % lasts; // how far past the place, of a refresh
            if (off < 0) off += lasts;
            if (off > lasts / 2) off -= lasts; // or how far before it
            next_at -= std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::nanoseconds(std::clamp<int64_t>(off, -100000, 100000)));
          }
        }
        const auto now = std::chrono::steady_clock::now();
        if (next_at < now - step * 4) next_at = now;
        if (next_at > now) std::this_thread::sleep_until(next_at);
      }
    });
  };
  const auto stop_presenter = [&] {
    stop_engine_pacer();
    if (presenter.joinable()) {
      presenter_stop.store(true, std::memory_order_relaxed);
      presenter.join();
    }
    presenter_stop.store(false, std::memory_order_relaxed);
  };
  const auto start_presenter = [&] {
    if (presenter.joinable() || !window || fixed_step) return;
    const double init_hz = active_present_hz.load(std::memory_order_relaxed);
    if (init_hz <= 0.0) return;
    presenter_stop.store(false, std::memory_order_relaxed);
    // On PC/Windows, default to non-blocking Mailbox (PN_VSYNC=0) since the presenter thread already paces at
    // display Hz; blocking FIFO holds engine->mutex in GetCurrentTexture() and starves the game thread.
    // Set PN_VSYNC=1 to force FIFO VSync.
#if defined(__ANDROID__)
    const int use_vsync = (std::getenv("PN_VSYNC") && std::atoi(std::getenv("PN_VSYNC")) == 0) ? 0 : 1;
#else
    const int use_vsync = (std::getenv("PN_VSYNC") && std::atoi(std::getenv("PN_VSYNC")) == 1) ? 1 : 0;
#endif
    pn_window_set_vsync(window, use_vsync);
    presenter = std::thread([&] {
      const DeadlineTimer timer;
      double hz = active_present_hz.load(std::memory_order_relaxed);
      if (hz <= 0.0) hz = 60.0;
      auto step = std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(1.0 / (hz * 1.002)));
      std::printf("[host] presenting %.1f times a second (universal GPU interpolation)\n", hz);
      std::fflush(stdout);
      for (auto at = std::chrono::steady_clock::now(); !presenter_stop.load(std::memory_order_relaxed); at += step) {
        const double wanted = active_present_hz.load(std::memory_order_relaxed);
        if (wanted <= 0.0) break;
        if (std::fabs(wanted - hz) > 0.5) {
          hz = wanted;
          step = std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(1.0 / (hz * 1.002)));
          std::printf("[host] presenting %.1f times a second now\n", hz);
          std::fflush(stdout);
        }
        timer.wait_until(at);
        if (presenter_stop.load(std::memory_order_relaxed)) break;
        if (const auto now = std::chrono::steady_clock::now(); now - at >= step) at = now;
        std::array<pn_screen, 2> screens;
        double picture_at;
        {
          std::lock_guard lock(shown_mutex);
          screens = shown_now;
          picture_at = shown_at;
        }
        // The renderer can wait on the GPU. Publishing a newer picture only needs the snapshot lock.
        pn_window_picture_time(window, picture_at);
        pn_window_present_time(window, std::chrono::duration<double>(at.time_since_epoch()).count());
        pn_window_present(window, screens.data());
        // A late render drops expired presentation slots instead of replaying them in a burst.
        if (const auto now = std::chrono::steady_clock::now(); now - at >= step) at = now;
      }
    });
  };
  bool synced_engine_override = false;
  const bool expect_engine_override = std::getenv("CTRN_ENGINE_TICK_HZ") != nullptr;
  const auto sync_fps_mode = [&](int fps, bool allow_gpu_fallback) {
    engine_interp.set_target_hz(static_cast<double>(fps));
#if !defined(__ANDROID__)
    // the display's own rate as the system gives it (143.98 for one called 144); Android's is measured as it runs
    if (window && !fixed_step) engine_interp.set_display_hz(pn_window_display_hz(window));
#endif
    if (engine_interp.used_by_game() || (expect_engine_override && !allow_gpu_fallback)) {
      active_present_hz.store(0.0, std::memory_order_relaxed);
      stop_presenter();
      if (window) pn_window_set_interp_fps(window, 0);
      if (!engine_interp.enabled()) engine_presented.store(false, std::memory_order_relaxed);
      return;
    }
    if (window) pn_window_set_interp_fps(window, fps);
    const double hz = (window && !fixed_step && fps > 0) ? pn_window_present_hz(window) : 0.0;
    active_present_hz.store(hz, std::memory_order_relaxed);
    if (hz <= 0.0) stop_presenter();
    else if (allow_gpu_fallback && !presenter.joinable()) start_presenter();
  };
  on_fps_change = [&](int fps) { sync_fps_mode(fps, true); };
  sync_fps_mode(settings_look.target_fps, false);
  kernel.set_virtual_time(guest_deadlines);
  kernel.start();

  // the DSP's clock: a frame of 160 samples at 32728 Hz, every 4.889 ms of real
  // time; frames late are run one by one, so their count follows the clock
  // CTRN_AUDIO_WAV=file: what the DSP puts out, stereo 16-bit at its 32728 Hz, and at the end how loud it was and
  // its longest silence (a test that the sound is there, without a player)
  std::ofstream wav;
  uint64_t wav_samples = 0, wav_silent = 0, wav_longest_silence = 0;
  int wav_peak = 0;
  if (const char* path = std::getenv("CTRN_AUDIO_WAV")) {
    wav.open(path, std::ios::binary);
    wav.write(std::string(44, '\0').data(), 44); // the header once the size is known
  }
  // one audio block: the DSP's frame, its samples to the window and the file
  auto audio_block = [&] {
        std::vector<int16_t> samples;
        {
          auto lock = kernel.lock();
          dsp.audio_frame();
          samples = dsp.take_output();
          csnd.mix(samples); // the CSND unit's channels, on the same codec
          kernel.wake();
        }
        if (window && !samples.empty())
          pn_window_audio(window, samples.data(), static_cast<uint32_t>(samples.size() / 2));
        if (wav.is_open() && !samples.empty()) {
          wav.write(reinterpret_cast<const char*>(samples.data()), static_cast<std::streamsize>(samples.size() * 2));
          for (size_t i = 0; i + 1 < samples.size(); i += 2) {
            const int level = std::max(std::abs(int{samples[i]}), std::abs(int{samples[i + 1]}));
            wav_peak = std::max(wav_peak, level);
            wav_silent = level < 64 ? wav_silent + 1 : 0; // under -54 dBFS: silence
            wav_longest_silence = std::max(wav_longest_silence, wav_silent);
          }
          wav_samples += samples.size() / 2;
        }
  };
  const uint64_t audio_ns = 160ull * 1000000000ull / 32728;
  host::profiler::enroll("main");
  host::profiler::start(module);
  std::thread audio([&] {
    host::profiler::enroll("audio");
    if (guest_deadlines) return; // the main loop runs the blocks at their guest deadlines
    const auto audio_period = std::chrono::nanoseconds(audio_ns);
    auto due = std::chrono::steady_clock::now() + audio_period;
    while (!kernel.stopped()) {
      std::this_thread::sleep_until(due);
      host::test_stall();
      for (int late = 0; std::chrono::steady_clock::now() >= due && late < 8 && !kernel.stopped(); ++late) {
        audio_block();
        due += audio_period;
      }
      if (std::chrono::steady_clock::now() > due + audio_period * 8) due = std::chrono::steady_clock::now(); // far behind
    }
  });
  uint64_t audio_at = 0; // fixed step: the virtual time of the last audio block

  // the console's refresh, 59.83 Hz by default; CTRN_VBLANK_HZ=n overrides it (for 60/120+ FPS patched/delta-time games)
  // while the DSP audio clock (32728 Hz) and system clock stay at real time
  const double vblank_hz = std::getenv("CTRN_VBLANK_HZ") ? std::clamp(std::atof(std::getenv("CTRN_VBLANK_HZ")), 30.0, 360.0) : 0.0;
  const auto period = vblank_hz > 0.0
                          ? std::chrono::nanoseconds(static_cast<int64_t>(1e9 / vblank_hz + 0.5))
                          : std::chrono::nanoseconds(16713668);
  if (vblank_hz > 0.0) std::printf("[host] custom VBlank rate: %.1f Hz (audio & system clock stay 1x)\n", vblank_hz);
  const DeadlineTimer vblank_timer;
  auto next = std::chrono::steady_clock::now();
  uint64_t frames = 0;
  const char* frames_env = std::getenv("CTRN_FRAMES");
  const uint64_t limit = frames_env ? std::strtoull(frames_env, nullptr, 10) : 0;
  uint32_t last_top = 0, pictures = 0;
  double longest_gap = 0, usual_gap = 0;
  uint64_t late_pictures = 0;
  // save states (savestate.hpp): F5 saves the game as it is into the slot, F8 puts it back, F6 and F7 choose the slot
  // (1 to 10); files in CTRN_USER_DIR/savestates/<title ID>/, each with its picture (.bmp: both screens at twice the
  // console's size), shown by StateUi. Between two frames, with every game thread stopped
  // where none is inside hand-written code (Kernel::freeze). CTRN_SAVESTATE_AT=<frame>s or <frame>l (comma separated):
  // a save or a load of the slot at that frame, for tests
  kernel.set_hand_code(module.hand_code().first, module.hand_code().second);
  int state_slot = 1;
  constexpr char kStateMagic[8] = {'C', 'T', 'R', 'N', 'S', 'T', 'A', 'T'};
  constexpr uint32_t kStateVersion = 1;
  const auto state_file = [&](int slot) {
    const char* user = std::getenv("CTRN_USER_DIR");
    char id[17];
    std::snprintf(id, sizeof id, "%016llX", static_cast<unsigned long long>(program_id));
    return std::filesystem::path(user ? user : ".") / "savestates" / id / ("etat" + std::to_string(slot) + ".ctrs");
  };
  const auto state_say = [&](const std::string& text) {
    std::fprintf(stderr, "[savestate] %s\n", text.c_str());
  };
  const auto state_fails = [&](const std::string& text, const wchar_t* shown) { state_say(text), state_ui.say(tr(shown)); };
  const auto state_slots = [&](int from, int slot) {
    std::array<std::filesystem::path, host::kStateSlots> files;
    for (int i = 0; i < host::kStateSlots; ++i) files[size_t(i)] = state_file(i + 1);
    state_ui.choose(from, slot, files);
  };
#if defined(__ANDROID__)
  host::overlay_slots = state_slots;
#endif
  // a window of no screen, for the states' pictures: the two screens as they are, no filter nor effect. Made at the first
  pn_window* state_camera = nullptr;
  std::atomic<bool> state_write_failed{false}; // said by the main loop
  std::future<void> state_writing; // the last state saved on its way to its file (waited for before another, and at the end)
  // false: no safe moment yet (a thread inside hand-written code), to try again at the next frame
  const auto save_state = [&](int slot, bool last_try) {
    if (!kernel.save_states())
      return state_fails("sauvegarde d'etat impossible ici (module sans section ovtext, ou sans fibres)", L"Sauvegarde impossible ici"), true;
    if (state_writing.valid()) state_writing.get();
    const auto file = state_file(slot), picture = host::StateUi::picture_of(file);
    const auto new_picture = std::filesystem::path(file).concat(".tmp.bmp");
    std::error_code error;
    std::filesystem::create_directories(file.parent_path(), error);
    bool pictured = false;
    host::Writer w;
    {
      auto lock = kernel.lock();
      // fixed step: between two frames no game thread runs, so there is nothing to wait for
      if (!kernel.freeze(lock, true, std::chrono::milliseconds(guest_deadlines ? 0 : 20), guest_deadlines && !last_try)) {
        if (last_try) kernel.say_unsafe(), state_fails("pas de moment sur pour sauvegarder (code ecrit a la main en cours)", L"Sauvegarde impossible pour l'instant");
        return last_try;
      }
      gsp.drain();
      pn_sync_for_cpu(engine, host::Memory::kFcram, host::Memory::fcram_size);
      pn_sync_for_cpu(engine, host::Memory::kVram, host::Memory::kVramSize);
      w.raw(kStateMagic, 8), w.put(kStateVersion), w.put(program_id), w.put(module.entry_count());
      kernel.collect(w), services.collect(w), gsp.collect(w), dsp.collect(w), csnd.collect(w), y2r.collect(w);
      kernel.save(w), memory.save(w), module.save(w), services.save(w), gsp.save(w), dsp.save(w), csnd.save(w), y2r.save(w);
      const auto main_at = w.begin("MAIN"); // the refreshes and sound blocks so far (fixed step: the game's clock)
      w.put(frames), w.put(audio_at);
      w.end(main_at);
      const auto at = w.begin("GPU ");
      std::vector<uint8_t> gpu(pn_state_size());
      pn_save_state(engine, gpu.data());
      w.vec(gpu);
      w.end(at);
      if (!state_camera) state_camera = pn_offscreen_open(engine, 2);
      pictured = state_camera && pn_window_shot(state_camera, gsp.screens().data(), new_picture.string().c_str());
      kernel.thaw();
    }
    state_ui.saved(slot, pictured ? new_picture : std::filesystem::path());
    // the file written beside the game, which goes on (100 to 200 MB). The old state and its picture stay until then
    state_writing = std::async(std::launch::async, [&, slot, file, picture, new_picture, pictured, bytes = std::move(w.bytes)] {
      const auto temporary = std::filesystem::path(file).concat(".tmp");
      std::ofstream out(temporary, std::ios::binary);
      out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
      out.close();
      std::error_code error;
      if (!out || (std::filesystem::rename(temporary, file, error), error)) {
        std::filesystem::remove(temporary, error), std::filesystem::remove(new_picture, error);
        state_write_failed.store(true);
        return state_say("etat " + std::to_string(slot) + " non ecrit: " + file.string());
      }
      if (pictured) std::filesystem::rename(new_picture, picture, error);
      else std::filesystem::remove(picture, error); // not the state before's
      state_say("etat " + std::to_string(slot) + " sauvegarde (" + std::to_string(bytes.size() >> 20) + " Mo)");
    });
    return true;
  };
  int save_tries = 0; // a save asked and not taken yet: tried again at each frame, up to 5 s of them
  int save_slot = 1;  // the slot it was asked for
  const auto load_state = [&](int slot) {
    if (!kernel.save_states()) return state_fails("chargement d'etat impossible ici", L"Chargement impossible ici");
    if (state_writing.valid()) state_writing.get();
    const auto file = state_file(slot);
    std::ifstream in(file, std::ios::binary);
    if (!in) return state_fails("etat " + std::to_string(slot) + " vide", L"Emplacement vide");
    state_ui.loading(slot, host::StateUi::picture_of(file));
    const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    host::Reader r(bytes.data(), bytes.size());
    char magic[8];
    r.raw(magic, 8);
    const auto version = r.get<uint32_t>();
    const auto id = r.get<uint64_t>();
    const auto entries = r.get<uint32_t>();
    if (!r.ok || std::memcmp(magic, kStateMagic, 8) != 0 || version != kStateVersion)
      return state_fails("etat " + std::to_string(slot) + ": pas un etat de cette version de l'hote", L"État d'une autre version");
    if (id != program_id || entries != module.entry_count())
      return state_fails("etat " + std::to_string(slot) + ": d'un autre jeu ou d'un autre module", L"État d'une autre version");
    {
      auto lock = kernel.lock();
      if (!kernel.freeze(lock, false, std::chrono::milliseconds(3000))) return state_fails("le jeu ne s'arrete pas", L"Chargement impossible pour l'instant");
      gsp.drain();
      // from here the game as it was is gone: a file that fails now stops the run (the old state is not kept)
      pn_cpu_wrote(engine, host::Memory::kFcram, host::Memory::fcram_size);
      pn_cpu_wrote(engine, host::Memory::kVram, host::Memory::kVramSize);
      bool loaded = kernel.load(r) && memory.load(r) && module.load(r) && services.load(r, kernel) && gsp.load(r) &&
                          dsp.load(r) && csnd.load(r) && y2r.load(r) && r.section("MAIN");
      uint64_t saved_frames = 0, saved_audio = 0;
      if (loaded) r.get(saved_frames), r.get(saved_audio);
      loaded = loaded && r.section_done("MAIN") && r.section("GPU ");
      std::vector<uint8_t> gpu;
      if (loaded) r.vec(gpu);
      pn_cpu_flushed(engine, host::Memory::kFcram, host::Memory::fcram_size);
      pn_cpu_flushed(engine, host::Memory::kVram, host::Memory::kVramSize);
      if (!loaded || !r.section_done("GPU ") || !pn_load_state(engine, gpu.data(), uint32_t(gpu.size()))) {
        state_say("etat " + std::to_string(slot) + " illisible: " + (r.error.empty() ? "GPU" : r.error));
        kernel.stop("a save state could not be put back");
        return;
      }
      engine_interp.request_reset();
      if (guest_deadlines) frames = saved_frames, audio_at = saved_audio; // the game's clock went back or forward
#if defined(_WIN32)
      if (g_watch.page[0]) { // CTRN_WATCH_WRITE: the memory put back is new pages, armed again on them
        DWORD old;
        for (void*& page : g_watch.page) VirtualProtect(page, 0x1000, PAGE_READWRITE, &old), page = nullptr;
      }
#endif
      kernel.thaw();
    }
    state_ui.loaded(slot);
    state_say("etat " + std::to_string(slot) + " charge");
  };
  std::vector<std::pair<uint64_t, char>> state_tests;
  if (const char* at = std::getenv("CTRN_SAVESTATE_AT"))
    for (const char* p = at; *p;) {
      char* end;
      const uint64_t frame = std::strtoull(p, &end, 10);
      if (end == p || !*end) break;
      state_tests.emplace_back(frame, *end);
      p = end + 1;
      if (*p == ',') ++p;
    }
  auto picture_at = std::chrono::steady_clock::now();
  bool shown = false; // the first picture, for the start time
  // CTRN_SHOT_EVERY=n: the top screen every n frames into CTRN_SHOT_DIR (default .), f<frame>.ppm
  const char* shot_env = std::getenv("CTRN_SHOT_EVERY");
  const uint64_t shot_every = shot_env ? std::strtoull(shot_env, nullptr, 10) : 0;
  const uint64_t shot_start = std::getenv("CTRN_SHOT_START") ? std::strtoull(std::getenv("CTRN_SHOT_START"), nullptr, 10) : 0;
  const std::string shot_dir = std::getenv("CTRN_SHOT_DIR") ? std::getenv("CTRN_SHOT_DIR") : ".";
  const bool engine_shots = std::getenv("CTRN_ENGINE_SHOTS") != nullptr;
  const auto gsp_show_pictures = [&] {
    if (gsp.show_pictures.exchange(true)) return;
    gsp.on_picture = [&](const std::array<pn_screen, 2>& made) {
      if (!window || fixed_step) return;
      pn_window_present(window, made.data());
      // CTRN_PRESENT_NS_LOG=1: when the game read the buttons for this image and when it was handed over (steady clock,
      // ns: the clock of Android's own display times, to pair with them)
      static const bool ns_log = std::getenv("CTRN_PRESENT_NS_LOG") != nullptr;
      if (ns_log)
        std::fprintf(stderr, "[present-ns] %lld %lld%c",
                     static_cast<long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(engine_interp.image_tick().time_since_epoch()).count()),
                     static_cast<long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()), 10);
      static const bool log = std::getenv("CTRN_ENGINE_PRESENT_LOG") != nullptr;
      if (!log) return;
      static double sum = 0, worst = 0;
      static int count = 0;
      static auto since = std::chrono::steady_clock::now();
      const auto at = std::chrono::steady_clock::now();
      const double age = std::chrono::duration<double, std::milli>(at - engine_interp.image_tick()).count();
      if (age < 1000) sum += age, worst = std::max(worst, age), ++count;
      if (at - since >= std::chrono::seconds(1)) {
        std::fprintf(stderr, "[engine-age] %d images, age mean %.1f ms, max %.1f ms%c", count, count ? sum / count : 0.0, worst, 10);
        sum = worst = 0, count = 0, since = at;
      }
    };
  };
  // fixed step: the list the game goes to wait for is run to its end first, its interrupt out (the same run each time)
  engine_interp.on_wait_list = [&] {
    if (!fixed_step) return;
    auto lock = kernel.lock();
    gsp.drain();
  };
  engine_interp.on_quiet_job = [&](uint32_t id, const uint32_t* d) {
    auto lock = kernel.lock();
    gsp.run_quiet(id, d);
  };
  engine_interp.set_present_callback([&](float alpha, bool is_last, int mode) {
    std::array<pn_screen, 2> screens{};
    // CTRN_ENGINE_TIMES: of an image's showing, the wait for the kernel's lock and the window's part, every 480
    static const bool times = std::getenv("CTRN_ENGINE_TIMES") != nullptr;
    static double kernel_s = 0, window_s = 0;
    static int timed = 0;
    const auto show_from = std::chrono::steady_clock::now();
    struct Shown {
      std::chrono::steady_clock::time_point from, locked;
      ~Shown() {
        if (!times) return;
        const auto end = std::chrono::steady_clock::now();
        kernel_s += std::chrono::duration<double>(locked - from).count();
        window_s += std::chrono::duration<double>(end - locked).count();
        if (++timed < 480) return;
        std::fprintf(stderr, "[engine-show] ms an image: the kernel's lock and the screens %.2f, the window %.2f%c", kernel_s * 1000 / timed, window_s * 1000 / timed, 10);
        kernel_s = window_s = 0, timed = 0;
      }
    } shown{show_from, show_from};
    {
      auto lock = kernel.lock();
      if (mode != 4) gsp.drain();
      gsp.image_over();
      gsp.apply_framebuffer_updates();
      screens = gsp.screens();
      if (engine_interp.bottom_kept()) gsp.last_bottom(screens);
      if (engine_interp.top_made()) gsp.last_top(screens);
    }
    shown.locked = std::chrono::steady_clock::now();
    engine_presented.store(true, std::memory_order_relaxed);
    // CTRN_ENGINE_PRESENT_LOG=1: when each image of the engine mode is shown (ms since the one before) and its place
    static const bool present_log = std::getenv("CTRN_ENGINE_PRESENT_LOG") != nullptr;
    if (present_log) {
      static auto last = std::chrono::steady_clock::now();
      const auto now = std::chrono::steady_clock::now();
      if (mode >= 2) std::fprintf(stderr, "[engine-present] %.2f ms a %.3f%c", std::chrono::duration<double, std::milli>(now - last).count(), alpha, 10);
      last = now;
    }
    if (mode == 4) gsp_show_pictures(); // Gsp shows them, each at the end of its transfers
    int64_t display_at = 0, display_lasts = 0;
    // CTRN_PRESENT_PACED=1, an experiment kept off: a game showing each image itself (mode 1) has it shown by the
    // queue's thread at one place in the display's refresh instead. Measured on the AYN Thor: no sooner on the
    // display (37 ms from the buttons either way) and pictures lost when two fell in one refresh.
    static const bool pacing = std::getenv("CTRN_PRESENT_PACED") != nullptr;
    const bool paced = mode == 1 && pacing && pn_display_refresh(&display_at, &display_lasts);
    if (window && !fixed_step && mode != 4) {
      if (mode >= 2 || paced) {
        uint64_t tag;
        {
          std::lock_guard<std::mutex> lk(age_mu);
          tag = ++queue_tags;
          queue_notes[tag] = {std::chrono::steady_clock::now(), engine_interp.shown_tick()};
          while (queue_notes.size() > 16) queue_notes.erase(queue_notes.begin()); // the queue holds 8
        }
        pn_window_enqueue_frame_tagged(window, screens.data(), tag);
        ensure_engine_pacer();
        {
          std::lock_guard lk(engine_pacer_mu);
          ++engine_queued;
        }
        engine_pacer_cv.notify_one();
      } else {
        // CTRN_TEST_PRESENT_DELAY_US=n, a test: the hand-over n microseconds later (where in the display's refresh it falls)
        static const int delay_us = std::getenv("CTRN_TEST_PRESENT_DELAY_US") ? std::atoi(std::getenv("CTRN_TEST_PRESENT_DELAY_US")) : 0;
        if (delay_us > 0) std::this_thread::sleep_for(std::chrono::microseconds(delay_us));
        pn_window_present(window, screens.data());
        static const bool ns_log = std::getenv("CTRN_PRESENT_NS_LOG") != nullptr;
        if (ns_log)
          std::fprintf(stderr, "[present-ns] %lld %lld%c",
                       static_cast<long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(engine_interp.shown_tick().time_since_epoch()).count()),
                       static_cast<long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()), 10);
        if (present_log) { // shown from here, no queue: its age (since the game read the buttons for it) and each second's summary
          static double sum = 0, worst = 0;
          static int count = 0;
          static auto since = std::chrono::steady_clock::now();
          const auto at = std::chrono::steady_clock::now();
          const double age = std::chrono::duration<double, std::milli>(at - engine_interp.shown_tick()).count();
          if (age < 1000) sum += age, worst = std::max(worst, age), ++count;
          if (at - since >= std::chrono::seconds(1)) {
            std::fprintf(stderr, "[engine-age] %d images, age mean %.1f ms, max %.1f ms%c", count, count ? sum / count : 0.0, worst, 10);
            sum = worst = 0, count = 0, since = at;
          }
        }
      }
    }
    if (engine_shots && look && shot_every) {
      // the step's own image named by its step's frame, as the images before it: shown after the frame count moved on
      // (Animal Crossing: Welcome amiibo's, after its refresh wait), it sorted before them, a step behind
      static uint64_t step_f = 0;
      const uint64_t now_f = engine_frame_counter.load(std::memory_order_relaxed);
      const uint64_t cur_f = is_last && step_f ? step_f : now_f;
      step_f = is_last ? 0 : now_f;
      // CTRN_SHOT_BURST=n: the images of n frames in a row from each shot frame (bench-ref\saccades.py)
      static const uint64_t burst = std::getenv("CTRN_SHOT_BURST") ? std::strtoull(std::getenv("CTRN_SHOT_BURST"), nullptr, 10) : 0;
      if (cur_f >= shot_start && cur_f > 0 &&
          (burst ? (cur_f - shot_start) % shot_every < burst : cur_f % shot_every == 0 || (cur_f + 1) % shot_every == 0)) {
        char name[64];
        std::snprintf(name, sizeof name, "/e%06llu-a%03d.ppm", static_cast<unsigned long long>(cur_f),
                      static_cast<int>(alpha * 100.0f + 0.5f));
        pn_window_shot(look, screens.data(), (shot_dir + name).c_str());
      }
    }
  });
  auto rate_since = std::chrono::steady_clock::now();
  double idle_at = 0, engine_at = 0;
  const host::TestInput test_input;
  const host::Cheats cheats; // CTRN_CHEATS, CTRN_CHEATS_ON: none on by default
#if defined(__ANDROID__)
  // Android: a picture (320x240, bytes R G B A) in the bottom screen's framebuffer (stored a column at a time from the
  // bottom, as save_screen reads it), for the in-game menu and the keyboard; the game's own bytes are kept the first
  // time and put back by a null picture
  const auto bottom_picture = [&](const pn_screen& s, std::vector<uint8_t>& kept, const uint8_t* rgba) {
    static const uint32_t bpp[] = {4, 3, 2, 2, 2, 2, 2, 2};
    const uint32_t f = s.format & 7, px = bpp[f], stride = s.stride ? s.stride : 240 * px, size = stride * 320;
    if (!s.address) return;
    if (kept.empty()) pn_sync_for_cpu(engine, s.address, size), pn_sync_for_cpu(engine, s.address, size);
    uint8_t* fb = memory.physical(s.address, size);
    if (!fb) return;
    if (kept.empty()) kept.assign(fb, fb + size);
    pn_cpu_wrote(engine, s.address, size); // before the write: what the GPU still owes memory there comes first
    if (!rgba) std::memcpy(fb, kept.data(), size);
    else
      for (uint32_t x = 0; x < 320; ++x)
        for (uint32_t y = 0; y < 240; ++y) {
          const uint8_t* c = rgba + (y * 320 + x) * 4;
          uint8_t* p = fb + x * stride + (239 - y) * px;
          const uint16_t v = f == 2 ? uint16_t((c[0] >> 3) << 11 | (c[1] >> 2) << 5 | c[2] >> 3)
                           : f == 3 ? uint16_t((c[0] >> 3) << 11 | (c[1] >> 3) << 6 | (c[2] >> 3) << 1 | 1)
                                    : uint16_t((c[0] >> 4) << 12 | (c[1] >> 4) << 8 | (c[2] >> 4) << 4 | 15);
          if (f == 0) p[0] = 0xFF, p[1] = c[2], p[2] = c[1], p[3] = c[0];
          else if (f == 1) p[0] = c[2], p[1] = c[1], p[2] = c[0];
          else p[0] = uint8_t(v), p[1] = uint8_t(v >> 8);
        }
    pn_cpu_flushed(engine, s.address, size); // the screen's picture made from these bytes is forgotten: made again
  };
#endif
#if defined(_WIN32)
  static const char* watch_env = std::getenv("CTRN_WATCH_WRITE");
  if (watch_env) AddVectoredExceptionHandler(1, watch_writes), g_watch.kernel = &kernel, g_watch.module = &module;
#endif
  while (!kernel.stopped()) {
#if defined(_WIN32)
    if (watch_env && !g_watch.page[0]) { // armed once the game has mapped the address
      const uint32_t guest = static_cast<uint32_t>(std::strtoul(watch_env, nullptr, 16));
      if (uint8_t* host_byte = memory.host(guest)) {
        g_watch.guest = guest;
        g_watch.at[0] = reinterpret_cast<uintptr_t>(memory.fastmem() + guest), g_watch.at[1] = reinterpret_cast<uintptr_t>(host_byte);
        for (int v = 1; v >= 0; --v) { // the game's view last: page[0] set arms the handler
          void* page = reinterpret_cast<void*>(g_watch.at[v] & ~uintptr_t{0xFFF});
          DWORD old;
          VirtualProtect(page, 0x1000, PAGE_READONLY, &old);
          g_watch.page[v] = page;
        }
        std::fprintf(stderr, "[watch] %08x armed\n", guest);
      }
    }
#endif
    pn_input input{};
    if (window && !pn_window_poll(window, &input)) {
      kernel.stop("the window was closed");
      break;
    }
    // the layout the player chose in the window (F9, F10), kept for the next games: CTRN_LAYOUT_SAVE, a file the menu
    // takes back into its settings (the layout's name, then each screen's x,y,width,height for "custom").
    // shortcut: getenv/fopen, the path in the system's code page; _wgetenv/_wfopen if a profile's folder name needs more
    if (static const char* keep = std::getenv("CTRN_LAYOUT_SAVE"); window && keep) {
      int chosen = 0;
      float t[4], b[4];
      if (pn_window_layout_chosen(window, &chosen, t, b))
        if (FILE* f = std::fopen(keep, "w")) {
          static const char* const names[] = {"stacked", "side", "large", "top", "custom", "auto"};
          std::fprintf(f, "%s\n%g,%g,%g,%g\n%g,%g,%g,%g\n", names[std::clamp(chosen, 0, 5)], t[0], t[1], t[2], t[3], b[0], b[1], b[2], b[3]);
          std::fclose(f);
        }
    }
    for (size_t i = 0; i < state_tests.size(); ++i) // once each: a load takes the frames back
      if (state_tests[i].first == frames) {
        const char what = state_tests[i].second;
        state_tests.erase(state_tests.begin() + std::ptrdiff_t(i));
        if (what == 'l') load_state(state_slot);
        else save_tries = 1, save_slot = state_slot;
        break;
      }
    if (save_tries && save_state(save_slot, save_tries >= 300)) save_tries = 0;
    else if (save_tries && ++save_tries == 20) state_ui.say(tr(L"Sauvegarde en attente…")); // a third of a second already
    if (state_write_failed.exchange(false)) state_ui.say(tr(L"Sauvegarde non écrite : disque plein ?"));
    if (window && services.amiibo_did.load()) { // the amiibo put on the reader, read by the game...
      using S = host::Services;
      std::wstring name;
      std::filesystem::path picture;
      std::string picture_name;
      bool card;
      {
        auto lock = kernel.lock();
        name = services.amiibo_label(), card = services.amiibo_card(), picture = services.amiibo_picture();
        picture_name = services.amiibo_picture_name();
      }
      // its picture, when the player has none yet: the one amiibo's, from AmiiboAPI's, kept in the amiibo folder for
      // the next times. Waited for 3 s, the animation starting then without it. CTRN_NO_AMIIBO_PICTURES=1: never
      static const bool pictures = std::getenv("CTRN_NO_AMIIBO_PICTURES") == nullptr;
      static std::set<std::string> asked; // once a run
      static std::shared_ptr<std::atomic<bool>> fetched;
      static std::chrono::steady_clock::time_point until;
      if (pictures && picture.empty() && !picture_name.empty() && asked.insert(picture_name).second) {
#if defined(__ANDROID__)
        const char* dir = std::getenv("CTRN_AMIIBO_DIR"); // the app's, for every game
        const std::filesystem::path folder = dir ? dir : "";
#else
        const char* user = std::getenv("CTRN_USER_DIR"); // not among the player's dumps, wherever they are
        const std::filesystem::path folder = user ? std::filesystem::path(user).parent_path() / "amiibo" : std::filesystem::path();
#endif
        if (!folder.empty()) {
          fetched = std::make_shared<std::atomic<bool>>(false);
          until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
          std::thread([done = fetched, picture_name, to = folder / "images" / picture_name] {
            const bool ok = host::fetch("raw.githubusercontent.com", "/N3evin/AmiiboAPI/master/images/" + picture_name, to, 8u << 20);
            std::printf("[host] amiibo: its picture %s %s\n", picture_name.c_str(), ok ? "fetched" : "not found, or no network");
            *done = true;
          }).detach();
        }
      }
      const bool waiting = fetched && !*fetched && picture.empty() && std::chrono::steady_clock::now() < until;
      const int did = waiting ? 0 : services.amiibo_did.exchange(0);
      if (did & S::kAmiiboWrong) state_ui.say(tr(L"Ce fichier n'est pas un amiibo"));
      if (did & S::kAmiiboLifted) state_ui.amiibo(host::StateUi::LIFTED, name, card, picture);
      if (did & S::kAmiiboPlaced) state_ui.amiibo(host::StateUi::PLACED, name, card, picture);
      if (did & S::kAmiiboRead) state_ui.amiibo(host::StateUi::READ, name, card, picture);
      if (did & S::kAmiiboWritten) state_ui.amiibo(host::StateUi::WRITTEN, name, card, picture);
    }
    if (int key = window ? host::state_key() : 0) {
      if (key / 100) state_slot = key / 100; // Android's menu: the slot chosen there with what it asks
      switch (key % 100) {
      case 5: save_tries = 1, save_slot = state_slot; break;
      case 8: load_state(state_slot); break;
      case 6:
      case 7: {
        const int from = state_slot;
        state_slot = key % 100 == 7 ? state_slot % host::kStateSlots + 1 : state_slot == 1 ? host::kStateSlots : state_slot - 1;
        state_slots(from, state_slot);
        break;
      }
      default: break;
      }
    }
    // F1: the settings over the game, the game paused (its threads wait for the kernel's lock, the sound too)
    if (window && host::overlay_asked(input.buttons)) {
      stop_presenter();
      bool open = true;
      {
        auto lock = kernel.lock();
        const auto screens = gsp.screens();
        // the 3D slider follows (all the way up with 3D on, as CTRN_STEREO sets it at the start): the game draws
        // the right eye, or stops
        const auto apply_in_game = [&](const host::Look& l) {
          apply_look(l);
          // the amiibo put on the reader or lifted; one that is no amiibo's dump is not put there
          if (std::filesystem::path(l.amiibo) != services.amiibo_file()) {
            services.amiibo_place(kernel, l.amiibo);
            settings_look.amiibo = services.amiibo_file().wstring();
          }
          gsp.set_stereo(l.stereo != 0);
          const float slider = l.stereo ? 1.0f : 0.0f;
          memory.write_any(0x1FF81080, &slider, 4);
        };
#if defined(__ANDROID__)
        // the menu's picture in the bottom screen's framebuffer, the game's own bytes kept and put back at the end
        std::vector<uint8_t> kept;
        host::overlay_show = [&](const uint8_t* rgba) { bottom_picture(screens[1], kept, rgba); };
        host::overlay_window = window;
#endif
        const bool stay = host::overlay_run(settings_look, apply_in_game, [&](unsigned& buttons) {
          pn_input now{};
          open = pn_window_poll(window, &now) != 0;
          buttons = now.buttons;
          if (open) pn_window_present(window, screens.data());
          return open;
        });
        open = open && stay; // its last row on Android: the game left as when its window is closed
      }
      if (active_present_hz.load(std::memory_order_relaxed) > 0.0 && !presenter.joinable()) start_presenter();
      next = std::chrono::steady_clock::now();
      if (!open) {
        kernel.stop("the window was closed");
        break;
      }
      continue;
    }
    // the software keyboard a game opened: shown over its window, the game paused as the console pauses it, until the
    // player confirms. CTRN_KEYBOARD_AUTO=1: answered at once as without a window (a name typed and confirmed)
    if (window && !fixed_step) {
      static const bool keyboard = [&] {
        // CTRN_KEYBOARD_SHOW=1: shown in a scripted run too (a test of the keyboard itself)
        const bool on = std::getenv("CTRN_KEYBOARD_AUTO") == nullptr &&
                        (!scripted || std::getenv("CTRN_KEYBOARD_SHOW") != nullptr) && host::keyboard_available();
        auto lock = kernel.lock();
        services.keyboard_on = on;
        return on;
      }();
      if (keyboard && services.keyboard_waiting()) { // read without the lock: keyboard_answer looks again under it
        stop_presenter();
        bool open = true;
        {
          auto lock = kernel.lock();
          const auto screens = gsp.screens();
#if defined(__ANDROID__)
          // the keyboard's picture on the bottom screen, as the in-game menu's; its keys are touched there
          std::vector<uint8_t> kept;
          host::overlay_show = [&](const uint8_t* rgba) { bottom_picture(screens[1], kept, rgba); };
#endif
          open = services.keyboard_answer(kernel, [&](host::KeyboardAsk& ask, std::u16string& text, int& button) {
            return host::keyboard_run(ask, text, button, [&](unsigned& buttons) {
              pn_input now{};
              const bool still = pn_window_poll(window, &now) != 0;
              buttons = now.buttons;
#if defined(__ANDROID__)
              host::overlay_touch = {now.touching != 0, now.touch_x, now.touch_y};
#endif
              if (still) pn_window_present(window, screens.data());
              return still;
            });
          });
        }
        if (active_present_hz.load(std::memory_order_relaxed) > 0.0 && !presenter.joinable()) start_presenter();
        next = std::chrono::steady_clock::now();
        if (!open) {
          kernel.stop("the window was closed");
          break;
        }
        continue;
      }
    }
    if (!fixed_step) host::test_stall();
    host::Services::Input frame_input{input.buttons, input.circle_x, input.circle_y, input.touch_x, input.touch_y,
                                      input.touching != 0};
    motion_of(input, frame_input);
    test_input.apply(frames, frame_input);
    // real time: the window presents after the kernel's lock is let go (the game's code runs meanwhile; the engine
    // has its own lock). Fixed step: under it, each picture what the game had made at that refresh exactly
    std::array<pn_screen, 2> shown_screens{};
    bool new_picture = false;
    auto picture_before = picture_at;
    {
      auto lock = kernel.lock();
      test_input.write(frames, memory);
      if (cheats.any()) cheats.run(memory, frame_input.buttons);
      // CTRN_DUMP=frame:file[;frame:file...]: the game's mapped memory at those frames, as (address, 4 KiB)
      // records, to diff runs
      static const std::vector<std::pair<uint64_t, std::string>> dumps = [] {
        std::vector<std::pair<uint64_t, std::string>> out;
        const char* e = std::getenv("CTRN_DUMP");
        for (std::string rest = e ? e : ""; !rest.empty();) {
          const size_t end = rest.find(';'), colon = rest.find(':');
          const std::string item = rest.substr(0, end);
          if (colon != std::string::npos && colon < item.size())
            out.emplace_back(std::strtoull(item.c_str(), nullptr, 10), item.substr(colon + 1));
          rest = end == std::string::npos ? "" : rest.substr(end + 1);
        }
        return out;
      }();
      for (const auto& [at, path] : dumps)
        if (at == frames)
          if (std::FILE* f = std::fopen(path.c_str(), "wb")) {
            for (uint64_t page = 0; page < 0x40000000; page += 0x1000)
              if (const uint8_t* bytes = memory.host(static_cast<uint32_t>(page))) {
                const uint32_t address = static_cast<uint32_t>(page);
                std::fwrite(&address, 4, 1, f), std::fwrite(bytes, 1, 0x1000, f);
              }
            std::fclose(f);
          }
      // CTRN_TRACE=first:last:address:bytes:file: that range of guest memory appended at every frame in [first, last]
      // (to follow one object's fields frame by frame)
      if (const char* e = std::getenv("CTRN_TRACE")) {
        static unsigned long long first = 0, last = 0, address = 0, bytes = 0;
        static std::FILE* f = nullptr;
        static bool parsed = false;
        if (!parsed) {
          parsed = true;
          char path[512] = {};
          if (std::sscanf(e, "%llu:%llu:%llx:%llx:%511[^\n]", &first, &last, &address, &bytes, path) == 5)
            f = std::fopen(path, "wb");
        }
        if (f && frames >= first && frames <= last) {
          const unsigned long long n = frames;
          std::fwrite(&n, 8, 1, f);
          for (unsigned long long a = address; a < address + bytes; a += 4) {
            const uint8_t* p = memory.host(static_cast<uint32_t>(a & ~0xFFFull));
            uint32_t w = 0;
            if (p) std::memcpy(&w, p + (a & 0xFFF), 4);
            std::fwrite(&w, 4, 1, f);
          }
          if (frames == last) std::fclose(f), f = nullptr;
        }
      }
      if (fixed_step) gsp.drain(); // CTRN_TEST_GPU_THREAD_FIXED: the screens read below are whole
      gsp.vblank();
      engine_interp.note_refresh();
      services.vblank(kernel, frame_input);
      const auto screens = gsp.screens();
      shown_screens = screens;
      // CTRN_PRESENT_HZ=n (fixed step): the presents a display of that rate would get in real time, each told its
      // time in the game's: the same pictures between as there, to capture (PN_PRESENT_SHOTS)
      static const double test_hz = std::getenv("CTRN_PRESENT_HZ") ? std::atof(std::getenv("CTRN_PRESENT_HZ")) : 0;
      if (window && fixed_step && test_hz > 0) {
        static uint64_t presents = 0;
        const double end = (frames + 1) * 16713668e-9;
        for (double at; (at = 1.0 + presents / test_hz) < 1.0 + end; ++presents)
          pn_window_picture_time(window, 1.0 + frames * 16713668e-9), pn_window_present_time(window, at), pn_window_present(window, screens.data());
      } else if (window && fixed_step) pn_window_present(window, screens.data());
      else if (!window && look) pn_window_present(look, screens.data()); // no surface: only PN_INTERP's frames told apart
      // the game's frame rate: a new top-screen picture is a frame it finished
      if (screens[0].address != last_top && !shown)
        shown = true, std::printf("[host] first picture after %.2f s (frame %llu)\n",
                                  std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count(),
                                  static_cast<unsigned long long>(frames));
      pictures += screens[0].address != last_top;
      // the longest wait between two pictures: a stutter the rate does not show (a pipeline compiled in the game)
      if (const auto at = std::chrono::steady_clock::now(); screens[0].address != last_top) {
        new_picture = true, picture_before = picture_at;
        const double gap = std::chrono::duration<double, std::milli>(at - picture_at).count();
        if (usual_gap > 0) longest_gap = std::max(longest_gap, gap), late_pictures += gap > 1.5 * usual_gap;
        usual_gap = usual_gap > 0 ? usual_gap * 0.9 + std::min(gap, 2 * usual_gap) * 0.1 : gap;
        picture_at = at;
      }
      // no new picture for 10 s, the window alive: what each game thread does, three times a second apart (a loop shows
      // by its changing pc), for a bug report. A long loading says so too: five times a run at most
      static uint32_t still = 0, reports = 0;
      still = screens[0].address != last_top ? 0 : still + 1;
      if (shown && still >= 600 && still <= 720 && still % 60 == 0 && reports < 15) {
        ++reports;
        std::printf("[host] no new picture for %u refreshes (frame %llu)\n", still, static_cast<unsigned long long>(frames));
        kernel.print_threads(true);
      }
      last_top = screens[0].address;
      // a plugin's writes into the game's .text (its hooks, CTRPF's: a branch to it, written before the game runs):
      // the translation is of the code before them. Once a second, the words that differ from the code loaded; some
      // not among the writes this translation has (CTRN_PLUGIN_CODE, "address word" lines) and the same two checks
      // in a row: all written, saved there with the others for ctrn.py to translate the code with them. The game's
      // memory keeps the code as loaded: a hook copies the instructions it replaces from there. No plugin this time:
      // none saved, the code translated without them again
      // shortcut: a hook the plugin takes out again still runs translated, upgrade when a plugin turns hooks off
      if (static const char* plugin_code = std::getenv("CTRN_PLUGIN_CODE"); plugin_code && frames % 60 == 0) {
        static const std::map<uint32_t, uint32_t> translated = [] {
          std::map<uint32_t, uint32_t> writes;
          std::ifstream in(plugin_code);
          for (uint32_t address, word; in >> std::hex >> address >> word;) writes[address] = word;
          return writes;
        }();
        const auto save = [&](const std::map<uint32_t, uint32_t>& writes) {
          if (std::FILE* f = std::fopen(plugin_code, "w")) {
            for (const auto& [address, word] : writes) std::fprintf(f, "%08X %08X\n", address, word);
            std::fclose(f);
            std::printf("[host] the plugin's writes into the game's code: %zu words\n", writes.size());
            kernel.stop("the plugin's writes into the code saved for translation");
          }
        };
        if (!services.plugin_loaded() && !translated.empty()) save({});
        // no plugin: writes into the code are the game's own (Animal Crossing Welcome amiibo stores pointers in its
        // .text), not hooks to translate; looked at, they made it translate with them and without them by turns
        static std::vector<std::pair<uint32_t, uint32_t>> before;
        std::vector<std::pair<uint32_t, uint32_t>> now;
        bool fresh = false;
        const uint32_t size = std::min<uint32_t>(image.text_pages * 0x1000u, static_cast<uint32_t>(code.size())) & ~3u;
        for (uint32_t page = 0; page < size; page += 0x1000) {
          const uint32_t length = std::min(0x1000u, size - page);
          const uint8_t* at = memory.host(image.text_address + page);
          if (!at || !std::memcmp(at, code.data() + page, length)) continue;
          for (uint32_t o = 0; o < length; o += 4) {
            uint32_t was, is;
            std::memcpy(&was, code.data() + page + o, 4), std::memcpy(&is, at + o, 4);
            if (is == was) continue;
            now.emplace_back(image.text_address + page + o, is);
            const auto known = translated.find(now.back().first);
            fresh |= known == translated.end() || known->second != is;
          }
        }
        if (fresh && now == before && services.plugin_loaded()) {
          std::map<uint32_t, uint32_t> writes = translated;
          for (const auto& [address, word] : now) writes[address] = word;
          save(writes);
        }
        before = std::move(now);
      }
      if (shot_every && frames >= shot_start && frames % shot_every == 0) {
        char name[32];
        std::snprintf(name, sizeof name, "/f%06llu.ppm", static_cast<unsigned long long>(frames));
        save_screen(engine, memory, screens[0], shot_dir + name, 400);
        std::snprintf(name, sizeof name, "/b%06llu.ppm", static_cast<unsigned long long>(frames));
        save_screen(engine, memory, screens[1], shot_dir + name, 320); // the bottom screen
        // with CTRN_PEEK, three floats at each address beside each picture (a position, to find the way in a test)
        for (const char* p = std::getenv("CTRN_PEEK"); p && *p;) {
          char* end;
          const uint32_t address = static_cast<uint32_t>(std::strtoul(p, &end, 16));
          if (end == p) break;
          float v[3] = {};
          memory.read(address, v, sizeof v);
          uint32_t w;
          std::memcpy(&w, v, 4);
          std::printf("[host] frame %llu peek %08x: %.1f %.1f %.1f (%08x)\n", static_cast<unsigned long long>(frames), address, v[0], v[1], v[2], w);
          p = *end == ',' ? end + 1 : end;
        }
        if (look) {
          std::snprintf(name, sizeof name, "/w%06llu.ppm", static_cast<unsigned long long>(frames));
          pn_window_shot(look, screens.data(), (shot_dir + name).c_str());
        }
      }
    }
    // CTRN_RATE_FRAMES=n: the measure every n frames instead of every 10 s, with the game's own rate (pictures per
    // 60 frames: what the console shows) apart from the host's (pictures per second of the host's time, fixed step:
    // how fast it could go)
    static const uint64_t rate_frames = std::getenv("CTRN_RATE_FRAMES") ? std::strtoull(std::getenv("CTRN_RATE_FRAMES"), nullptr, 10) : 0;
    static uint64_t rate_frame = 0;
    if (const auto now = std::chrono::steady_clock::now();
        rate_frames ? frames - rate_frame >= rate_frames : now - rate_since >= std::chrono::seconds(10)) {
      const double seconds = std::chrono::duration<double>(now - rate_since).count();
      if (rate_frames)
        std::printf("[host] frames %llu-%llu: %.1f images per 60 frames, host %.1f images/s\n",
                    static_cast<unsigned long long>(rate_frame), static_cast<unsigned long long>(frames),
                    60.0 * pictures / static_cast<double>(frames - rate_frame), pictures / seconds);
      if (!fixed_step)
        std::printf("[host] longest wait between two pictures %.0f ms (usual %.0f), %llu late ones\n", longest_gap,
                    usual_gap, static_cast<unsigned long long>(late_pictures));
      longest_gap = 0, late_pictures = 0;
      rate_frame = frames;
      double idle, engine;
      {
        auto lock = kernel.lock();
        idle = kernel.idle_seconds(), engine = gsp.engine_seconds;
        std::printf("[host] longest GPU request %.0f ms, %llu over 8 ms\n", 1000 * gsp.engine_longest,
                    static_cast<unsigned long long>(gsp.engine_long));
        gsp.engine_longest = 0, gsp.engine_long = 0;
      }
      // busy near 100 %: the host's CPU is what limits the game; lower, the game waits on the console's pace.
      // of it, the GPU's share (picanative, inside the game's requests) and the rest, the game's own code
      const double busy = 1.0 - (idle - idle_at) / seconds, gpu = (engine - engine_at) / seconds;
      std::printf("[host] %.1f images/s (top screen, last 10 s), busy %.0f %% (GPU %.0f %%, game code %.0f %%), frame %llu\n",
                  pictures / seconds, 100 * busy, 100 * gpu, 100 * (busy - gpu), static_cast<unsigned long long>(frames));
      if (engine_interp.enabled()) // the rates an exact game's images are counted on
        std::printf("[host] the display %.3f refreshes a second, the game %.3f steps a second%c", engine_interp.real_display_hz(),
                    engine_interp.real_tick_hz(), 10);
      // CTRN_PEEK=address[,address...]: 16 bytes of the game's memory at each, for diagnosis
      for (const char* p = std::getenv("CTRN_PEEK"); p && *p;) {
        char* end;
        const uint32_t address = static_cast<uint32_t>(std::strtoul(p, &end, 16));
        if (end == p) break;
        uint8_t bytes[16] = {};
        {
          auto lock = kernel.lock();
          memory.read(address, bytes, sizeof bytes);
        }
        std::printf("[host] peek %08x:", address);
        for (uint8_t b : bytes) std::printf(" %02x", b);
        std::printf("\n");
        p = *end == ',' ? end + 1 : end;
      }
      std::fflush(stdout);
      pictures = 0, rate_since = now, idle_at = idle, engine_at = engine;
    }
    // CTRN_TEST_FPS_AT=<frame>:<fps>: the settings' rate changed at that frame, as from the menu (a test's hook)
    if (static const char* at = std::getenv("CTRN_TEST_FPS_AT"); at && frames == std::strtoull(at, nullptr, 10) && std::strchr(at, ':'))
      settings_look.target_fps = std::atoi(std::strchr(at, ':') + 1), on_fps_change(settings_look.target_fps);
    if (!synced_engine_override && engine_interp.used_by_game()) {
      synced_engine_override = true;
      sync_fps_mode(settings_look.target_fps, false);
    }
    if (active_present_hz.load(std::memory_order_relaxed) > 0.0) {
      {
        std::lock_guard lock(shown_mutex);
        if (shown_now[0].address != shown_screens[0].address || !shown_at)
          shown_at = std::chrono::duration<double>(next.time_since_epoch()).count();
        shown_now = shown_screens;
      }
      if (!presenter.joinable()) start_presenter();
    // the engine mode off again (the settings' rate back to Original): this loop shows the pictures, whatever the
    // flag says. The game ended the step it was in after the change and set the flag again: nothing was shown any more.
    } else if (window && !fixed_step && (!engine_presented.load(std::memory_order_relaxed) || !engine_interp.enabled())) {
      pn_window_present(window, shown_screens.data());
      // CTRN_ENGINE_PRESENT_LOG=1 in the game's own mode too, as the engine mode writes it: each new picture's age.
      // The game's step began at the refresh that showed the picture before, reading the buttons that refresh wrote:
      // from there to this hand-over (an estimate: a game reading them later in its step is younger by that much)
      static const bool origin_log = std::getenv("CTRN_ENGINE_PRESENT_LOG") != nullptr;
      if (origin_log && new_picture) {
        static auto shown = std::chrono::steady_clock::now();
        const auto at = std::chrono::steady_clock::now();
        std::fprintf(stderr, "[engine-shown] %.2f ms, 0 waiting, age %.2f ms%c", std::chrono::duration<double, std::milli>(at - shown).count(),
                     std::chrono::duration<double, std::milli>(at - picture_before).count(), 10);
        shown = at;
      }
    }
    gfx_natives.frame();
    engine_frame_counter.store(frames + 1, std::memory_order_relaxed);
    ++frames;
    if (limit && frames >= limit) kernel.stop("frame limit reached");
    // CTRN_TEST_CRASH=n: a crash at frame n, to try the crash report
    static const uint64_t test_crash = std::getenv("CTRN_TEST_CRASH") ? std::strtoull(std::getenv("CTRN_TEST_CRASH"), nullptr, 10) : 0;
    if (test_crash && frames == test_crash) *static_cast<volatile int*>(nullptr) = 0;
    if (guest_deadlines) { // Advance through each audio interrupt before the next refresh.
      const uint64_t frame_at = frames * static_cast<uint64_t>(period.count());
      while (!kernel.stopped() && audio_at + audio_ns <= frame_at) {
        {
          auto lock = kernel.lock();
          kernel.advance_to(audio_at + audio_ns, lock);        }
        audio_at += audio_ns;
        audio_block();
      }
      auto lock = kernel.lock();
      kernel.advance_to(frame_at, lock);
      if (fixed_step) continue;
    }
    next += period;
    next += std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::nanoseconds(refresh_shift_ns.exchange(0, std::memory_order_relaxed))); // (made_at)
    const auto now = std::chrono::steady_clock::now();
    if (next < now - period * 4) next = now; // far behind: no catching up in a burst
    // The host's refresh on the display's own (Android, the engine mode on): each at the same place in one of the
    // display's refreshes (CTRN_REFRESH_OFFSET_US after it, 6000 by default), so the game's images are handed over at
    // the same place in each. Free of it, the game making exactly as many images as the display shows had Android
    // keep one more waiting (26 ms from the hand-over to the display on the AYN Thor, 14 when the game made fewer).
    // The game's 59.83 refreshes a second become the display's 60: 0.3 % faster.
    int64_t refresh_period = std::chrono::duration_cast<std::chrono::nanoseconds>(period).count();
    if (!fixed_step && engine_interp.enabled()) {
      // 6 ms: of 0, 2, 4 and 6 tried on the Thor, the one with every picture a refresh apart (36.9 ms from the buttons)
      static const int64_t offset = (std::getenv("CTRN_REFRESH_OFFSET_US") ? std::atoll(std::getenv("CTRN_REFRESH_OFFSET_US")) : 6000) * 1000;
      // Followed, the AYN Thor's display (118.63 refreshes a second, called 120) makes the game 0.8 % slower than the
      // console (59.33 steps a second for 59.83). CTRN_REFRESH_FREE=1: not followed, the console's own speed; an
      // exact game then still has one image per refresh (counted on both real rates), measured on the Thor with
      // Mario Kart 7: every refresh its picture in most runs, but 45 to 58 ms from the buttons to the display from
      // one run to the next (44.6 followed) and the image cap met more often. Followed until that is as good.
      static const bool freely = std::getenv("CTRN_REFRESH_FREE") != nullptr;
      int64_t at = 0, lasts = 0;
      const bool display_known = pn_display_refresh(&at, &lasts) != 0;
      // the display's refreshes as measured (118.6 a second on the AYN Thor's, called 120): an exact game's images are
      // counted on them
      // one period for both counts (the display's refreshes and, when the host follows them, the game's steps): over
      // several seconds once known. The step counted on the smoothed one and the display on the long one, a
      // 60-step game was planned 2.007 images a step for a display showing 2: the queue filled (48 to 61 ms).
      double display_period = static_cast<double>(lasts);
      if (display_known) {
        if (const double measured = pn_display_refresh_hz(); measured > 0.0) display_period = 1e9 / measured;
        engine_interp.set_display_hz(1e9 / display_period);
      }
      if (!freely && display_known) {
        // the host's refresh is then a whole number of the display's: the period the engine counts the game's steps on
        refresh_period = static_cast<int64_t>(static_cast<double>(std::max<int64_t>(1, (period.count() + lasts / 2) / lasts)) * display_period + 0.5);
        const int64_t due = std::chrono::duration_cast<std::chrono::nanoseconds>(next.time_since_epoch()).count();
        const int64_t from = at + offset;
        const int64_t whole = (due - from + (due >= from ? lasts / 2 : -lasts / 2)) / lasts; // the nearest of the display's
        next = std::chrono::steady_clock::time_point(std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::nanoseconds(from + whole * lasts)));
      }
    }
    // the pad read every 4 ms until the refresh, as the console's HID module does (CTRN_HID_60=1: at refreshes only)
    engine_interp.note_refresh_due(std::chrono::duration_cast<std::chrono::nanoseconds>(next.time_since_epoch()).count(),
                                   refresh_period);
    static const bool hid_60 = std::getenv("CTRN_HID_60") != nullptr;
    while (window && !fixed_step && !hid_60 && !kernel.stopped() &&
           next - std::chrono::steady_clock::now() > std::chrono::milliseconds(5)) {
      vblank_timer.wait_until(std::chrono::steady_clock::now() + std::chrono::milliseconds(4));
      pn_input between{};
      if (!pn_window_poll(window, &between)) {
        kernel.stop("the window was closed");
        break;
      }
      host::Services::Input pad{between.buttons, between.circle_x, between.circle_y, between.touch_x, between.touch_y,
                                between.touching != 0};
      motion_of(between, pad);
      test_input.apply(frames, pad);
      auto lock = kernel.lock();
      services.hid(kernel, pad);
    }
    vblank_timer.wait_until(next);
    // the refresh waits up to 3 ms for a step that is just ending (engine_interp.step_busy); the next ones stay
    // on their own times, so the game's rate does not change
    const auto grace = [&] { // the game said it goes to wait under 0.4 ms ago: the time for it to be waiting (it says so right before)
      const auto told = std::chrono::steady_clock::time_point(std::chrono::nanoseconds(engine_interp.told_ns()));
      const auto now = std::chrono::steady_clock::now();
      if (now >= told && now < told + std::chrono::microseconds(400)) vblank_timer.wait_until(told + std::chrono::microseconds(400));
    };
    if (!engine_interp.step_busy()) grace();
    if (engine_interp.step_busy()) {
      // 8 ms at most (the PC at 144 ends its fifth image 7 to 7.5 ms past the refresh at every step; 3 were not enough for a game showing each image as soon as it is done: measured on the AYN
      // Thor, the refresh fell 28 ms into a 33 ms step whose last image ended at 31 to 33)
      while (engine_interp.step_busy() && std::chrono::steady_clock::now() < next + std::chrono::milliseconds(8))
        vblank_timer.wait_until(std::chrono::steady_clock::now() + std::chrono::microseconds(200));
      // the game said it goes to wait: the time for it to be waiting. Super Mario 3D Land's wait (0x001CEE50)
      // first swaps the screens (a request to GSP, most of a millisecond), then waits for the refresh: one
      // sent 0.1 ms after it said so was missed
      grace();
    }
  }
  stop_engine_pacer();
  presenter_stop = true;
  if (presenter.joinable()) presenter.join();
  const std::string why = kernel.wait();
  std::printf("[host] refresh interrupts not queued (the one before still waiting): %llu%c", static_cast<unsigned long long>(gsp.refreshes_not_queued), 10);
  if (host::trace::on()) host::trace::report();
  gfx_natives.report();
  engine_interp.report();
  pn_print_register_stats(engine);
  audio.join();
  if (wav.is_open()) {
    const uint32_t rate = 32728, bytes = static_cast<uint32_t>(wav_samples * 4);
    auto u32 = [&](uint32_t v) { wav.write(reinterpret_cast<const char*>(&v), 4); };
    auto u16 = [&](uint16_t v) { wav.write(reinterpret_cast<const char*>(&v), 2); };
    wav.seekp(0);
    wav.write("RIFF", 4), u32(36 + bytes), wav.write("WAVEfmt ", 8), u32(16), u16(1), u16(2), u32(rate), u32(rate * 4),
        u16(4), u16(16), wav.write("data", 4), u32(bytes);
    wav.close();
    std::printf("[host] audio: %.1f s recorded, peak %d (%.1f dBFS), longest silence %.2f s\n", wav_samples / double(rate),
                wav_peak, wav_peak ? 20 * std::log10(wav_peak / 32768.0) : -999.0, wav_longest_silence / double(rate));
  }
  if (std::getenv("CTRN_SVC_STATS")) {
    kernel.report();
    const double* k = gsp.kind_seconds;
    std::printf("[host] GPU time: command lists %.1f s, FlushDataCache %.1f s, InvalidateDataCache %.1f s, "
                "fills %.1f s, display transfers %.1f s, texture copies %.1f s, refreshes %.1f s\n", k[0], k[1], k[2],
                k[3], k[5], k[6], k[4]);
    for (const auto& [kind, use] : gsp.transfer_kinds)
      std::printf("[host]   display transfer %08x -> %08x flags %08x: %llu times, %.2f s\n", kind[0], kind[1], kind[2],
                  static_cast<unsigned long long>(use.first), use.second);
  }
  uint64_t programs[3];
  double times[7];
  pn_shader_stats(engine, programs);
  pn_times(engine, times);
  host::profiler::report();
  cheats.report();
  pn_print_stats(engine);
  if (std::getenv("CTRN_LOG_THREADS")) {
    auto lock = kernel.lock();
    kernel.print_threads();
  }
  if (g_guard.faults) std::printf("[host] the game wrote over %llu pending drawings: written first\n", static_cast<unsigned long long>(g_guard.faults));
  std::printf("[host] engine: recording draws %.1f s (textures %.1f s, pipelines %.1f s), encoding %.1f s, waiting for "
              "the GPU %.1f s (storing to memory %.1f s), loading from memory %.1f s\n",
              times[0], times[1], times[2], times[3], times[4], times[5], times[6]);
  {
    double t[4];
    uint64_t calls[4] = {};
    pn_texture_times(engine, t, calls);
    std::printf("[host] textures: %llu lookups, %llu decoded; write-backs %.1f s, known %.1f s, hashing and decoding "
                "%.1f s (of it decoding %.1f s)\n", static_cast<unsigned long long>(calls[0]),
                static_cast<unsigned long long>(calls[1]), t[0], t[1], t[2], t[3]);
    std::printf("[host] engine: %llu submits, %llu render passes\n", static_cast<unsigned long long>(calls[2]),
                static_cast<unsigned long long>(calls[3]));
  }
  std::printf("[host] vertex programs: %llu translated ahead, %llu translated during the game (%.1f ms); "
              "pipelines %.1f s\n", static_cast<unsigned long long>(programs[0]),
              static_cast<unsigned long long>(programs[1]), programs[2] / 1000.0, times[2]);
  std::printf("[host] stopped after %llu frames: %s\n", static_cast<unsigned long long>(frames), why.c_str());
  std::fflush(stdout);
  // a report for a stop that is not the player's nor a tool's (a function not translated yet is the launcher's to learn)
  if (why != "frame limit reached" && why != "the window was closed" && why != "the game exited" && why.rfind("the game jumped", 0) != 0 &&
      why.find("no recompiled code") == std::string::npos && why.find("saved for translation") == std::string::npos)
    host::report::write(why);
  module.finish();
#if defined(__ANDROID__)
  ctrn_android_game_over(why); // android.cpp: the menu again when the game was chosen there, or to learn
#endif
  if (state_writing.valid()) state_writing.get(); // the state just saved, all of it in its file
  host::report::finish(); // the output's pipe emptied first: _Exit used to kill its reader before the last lines were out
  std::_Exit(0); // game threads may still be parked: no unwinding them
}
