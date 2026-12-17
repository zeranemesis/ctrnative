#include "profiler.hpp"
#include "kernel.hpp"
#include "savestate.hpp"
#include "rom.hpp"

#include <filesystem>
#include <fstream>

#include <algorithm>
#include <array>
#include <chrono>
#include <ctime>
#include <cstdio>
#include <cstring>
#include <map>
#include <thread>
#include <utility>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <process.h>
#else
#include <csignal>
#include <cstdlib>
#include <pthread.h>
#include <sys/mman.h>
#endif

#if defined(__aarch64__) && !defined(_WIN32)
// arm64 (Android): what Windows' fibers are there. ctrn_fiber_switch leaves the registers a call keeps (x19-x30,
// d8-d15) and the floating-point control word on the stack it is called on, that stack's pointer in *from, and comes
// back on the stack `to` as the call that left it there did. A new stack's first return is into ctrn_fiber_enter,
// which calls x20(x19).
#define CTRN_ARM64_FIBERS 1
extern "C" void ctrn_fiber_switch(void** from, void* to);
extern "C" void ctrn_fiber_enter();
__asm__(R"(
        .text
        .p2align 2
        .hidden ctrn_fiber_switch
        .global ctrn_fiber_switch
        .type ctrn_fiber_switch, %function
ctrn_fiber_switch:
        sub sp, sp, #176
        stp x19, x20, [sp, #0]
        stp x21, x22, [sp, #16]
        stp x23, x24, [sp, #32]
        stp x25, x26, [sp, #48]
        stp x27, x28, [sp, #64]
        stp x29, x30, [sp, #80]
        stp d8, d9, [sp, #96]
        stp d10, d11, [sp, #112]
        stp d12, d13, [sp, #128]
        stp d14, d15, [sp, #144]
        mrs x9, fpcr
        str x9, [sp, #160]
        mov x9, sp
        str x9, [x0]
        mov sp, x1
        ldp x19, x20, [sp, #0]
        ldp x21, x22, [sp, #16]
        ldp x23, x24, [sp, #32]
        ldp x25, x26, [sp, #48]
        ldp x27, x28, [sp, #64]
        ldp x29, x30, [sp, #80]
        ldp d8, d9, [sp, #96]
        ldp d10, d11, [sp, #112]
        ldp d12, d13, [sp, #128]
        ldp d14, d15, [sp, #144]
        ldr x9, [sp, #160]
        msr fpcr, x9
        add sp, sp, #176
        ret
        .size ctrn_fiber_switch, .-ctrn_fiber_switch

        .p2align 2
        .hidden ctrn_fiber_enter
        .global ctrn_fiber_enter
        .type ctrn_fiber_enter, %function
ctrn_fiber_enter:
        mov x0, x19
        mov x29, #0
        blr x20
        brk #1
        .size ctrn_fiber_enter, .-ctrn_fiber_enter
)");
#endif

namespace host {

namespace {

constexpr uint32_t kExitMagic = 0xFFFFFFF0; // lr of a new thread: returning there ends it
constexpr uint32_t kFirstMagic = 0xFFFFFFD0; // lr of run_first's function: returning there starts the game
constexpr uint32_t kBackdoorMagic = 0xFFFFFFE0; // lr of a function CustomBackdoor runs: its return
// the kernel as code run in kernel mode sees it (Luma's CustomBackdoor, make_kernel_view): where Luma after 10.1.2
// leaves it (0x40000000 before), the SVC exception's entry, the svc table (one word a svc, its handler) and the
// current process
constexpr uint32_t kKernelCode = 0x70000000, kSvcTable = kKernelCode + 0x800, kSvcHandlers = kKernelCode + 0xC00;
constexpr uint32_t kKernelProcess = kKernelCode + 0x1000, kCoreContext = 0xFFFF9000;
constexpr uint32_t kSvcCount = 0xB4; // the console's svcs and Luma's own (0x80 to 0xB3), as Luma's table has them
constexpr uint32_t kTlsBase = 0x1FF82000, kTlsStride = 0x200;
constexpr int32_t kBudget = 1 << 20;        // instructions between looks at the scheduler
// fixed step: what a slice of kBudget instructions costs the game's time. kSvcNanoseconds (1 us, about 268 cycles)
// counts the console's time in cycles of its 268 MHz ARM11; at that scale an instruction costs one cycle at least
// (the ARM11 issues one per cycle): kBudget cycles, 3.9 ms, the least the console would have spent on them
constexpr uint64_t kSliceNanoseconds = (uint64_t{kBudget} * 1000000000ull + kTicksPerSecond / 2) / kTicksPerSecond;
// a slice of that many instructions, in the game's time
uint64_t cycles_ns(int32_t cycles) { return (uint64_t(cycles) * 1000000000ull + kTicksPerSecond / 2) / kTicksPerSecond; }
// Zakuro's: Sleep(0) with others ready waits this long (lower priorities run),
// and so does each service request; a thread running this long without
// blocking lets the others of its priority or lower run every other pass
constexpr auto kYield = std::chrono::nanoseconds(74595);   // 20000 ticks
constexpr auto kRequest = std::chrono::nanoseconds(39000); // 10456 ticks
constexpr auto kStarving = std::chrono::milliseconds(67);  // 4 frames

// a host thread with a stack as deep as the recompiled code may go
void start_host_thread(void (*body)(void*), void* argument) {
  constexpr size_t kStack = 16u << 20;
#if defined(_WIN32)
  struct Start {
    void (*body)(void*);
    void* argument;
  };
  auto* start = new Start{body, argument};
  const uintptr_t handle = _beginthreadex(
      nullptr, kStack,
      [](void* p) -> unsigned {
        auto* s = static_cast<Start*>(p);
        profiler::enroll("game");
        s->body(s->argument);
        delete s;
        return 0;
      },
      start, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
  if (handle) CloseHandle(reinterpret_cast<HANDLE>(handle));
#else
  pthread_attr_t attributes;
  pthread_attr_init(&attributes);
  pthread_attr_setstacksize(&attributes, kStack);
  pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
  pthread_t thread;
  struct Start {
    void (*body)(void*);
    void* argument;
  };
  auto* start = new Start{body, argument};
  pthread_create(
      &thread, &attributes,
      [](void* p) -> void* {
        auto* s = static_cast<Start*>(p);
        // the signal stack the guard of pending drawings runs on (main.cpp, guard_writes): it has the GPU write
        // them, Dawn and the driver deep in it; the system's own (a few KB on Android) overflowed in Adreno's memset
        constexpr size_t kSignalStack = 1u << 20;
        stack_t alternate{};
        alternate.ss_sp = std::malloc(kSignalStack);
        alternate.ss_size = kSignalStack;
        if (alternate.ss_sp) sigaltstack(&alternate, nullptr);
        s->body(s->argument);
        delete s;
        stack_t off{};
        off.ss_flags = SS_DISABLE;
        sigaltstack(&off, nullptr);
        std::free(alternate.ss_sp);
        return nullptr;
      },
      start);
  pthread_attr_destroy(&attributes);
#endif
}

#if defined(CTRN_ARM64_FIBERS)
struct Fiber {
  void* sp = nullptr;    // where ctrn_fiber_switch left its registers, while it does not run
  void* stack = nullptr; // its own stack; none: the timekeeper thread's
};
constexpr size_t kFiberStack = 16u << 20; // as deep as a host thread's (start_host_thread); used pages only are real
constexpr size_t kFiberFrame = 176;       // what ctrn_fiber_switch leaves on a stack
Fiber* current_fiber = nullptr;           // the one running: every switch is the timekeeper thread's, with the lock

Fiber* new_fiber(void (*body)(void*), void* argument) {
  void* stack = mmap(nullptr, kFiberStack, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (stack == MAP_FAILED) {
    std::fprintf(stderr, "[kernel] no memory for a game thread's stack\n");
    std::abort();
  }
  mprotect(stack, 4096, PROT_NONE); // too deep faults, rather than writing over what is mapped below
  auto* frame = reinterpret_cast<uint64_t*>(static_cast<uint8_t*>(stack) + kFiberStack - kFiberFrame);
  std::memset(frame, 0, kFiberFrame);
  frame[0] = reinterpret_cast<uint64_t>(argument);           // x19
  frame[1] = reinterpret_cast<uint64_t>(body);               // x20
  frame[11] = reinterpret_cast<uint64_t>(&ctrn_fiber_enter); // x30
  uint64_t fpcr;
  __asm__("mrs %0, fpcr" : "=r"(fpcr));
  frame[20] = fpcr;
  return new Fiber{frame, stack};
}

void delete_fiber(Fiber* fiber) {
  if (fiber->stack) munmap(fiber->stack, kFiberStack);
  delete fiber;
}

void switch_fiber(Fiber* to) {
  Fiber* from = current_fiber;
  if (to == from) return;
  current_fiber = to;
  ctrn_fiber_switch(&from->sp, to->sp);
}

// the frame a new stack starts with is the one ctrn_fiber_switch reads: x19 first, x30 twelfth, fpcr twenty-first
static_assert(kFiberFrame == 22 * sizeof(uint64_t) && kFiberFrame % 16 == 0);
#endif

} // namespace

// CTRN_TEST_STALL=period_ms,stall_ms[,from_s,until_s]: for tests of a starved host, each host thread that calls this
// (the game's, the refresh loop, the audio clock) stops stall_ms of real time every period_ms of its own (from_s to
// until_s after the start), without the kernel's lock, as when a busy machine gives it no CPU while the others go on
void test_stall() {
  static const auto setting = [] {
    double v[4] = {0, 0, 0, 1e9};
    if (const char* e = std::getenv("CTRN_TEST_STALL")) std::sscanf(e, "%lf,%lf,%lf,%lf", &v[0], &v[1], &v[2], &v[3]);
    return std::array<double, 4>{v[0], v[1], v[2], v[3]};
  }();
  if (setting[1] <= 0) return;
  static const auto start = std::chrono::steady_clock::now();
  thread_local auto next = start; // each host thread starved on its own
  const auto now = std::chrono::steady_clock::now();
  const double at = std::chrono::duration<double>(now - start).count();
  if (now < next || at < setting[2] || at > setting[3]) return;
  next = now + std::chrono::microseconds(static_cast<int64_t>(setting[0] * 1000));
  std::this_thread::sleep_for(std::chrono::microseconds(static_cast<int64_t>(setting[1] * 1000)));
}

namespace {

Clock::time_point after_ns(Clock::time_point now, uint64_t ns) {
  if (ns > uint64_t(365) * 24 * 3600 * 1000000000ull) return Clock::time_point::max();
  return now + std::chrono::nanoseconds(ns);
}

} // namespace

// the recompiled code's view of the host: code lookup, svcs (memory is Memory::fastmem)
struct Callbacks {
  static Kernel& kernel(Context* ctx);
  static void interpret(Context* ctx, uint32_t address, uint32_t opcode) {
    const uint32_t source = opcode & 0xFu;
    if (!ctx->thumb && source != 15 && (opcode >> 28) != 0xFu && (opcode & 0x0FF0FFF0u) == 0x0120F000u) {
      // ARM MSR CPSR, Rm in application code. The privileged control fields
      // are ignored in User mode, including when a coroutine restores them.
      const uint32_t value = ctx->r[source], fields = (opcode >> 16) & 0xFu;
      if (fields & 8u) {
        ctx->n = value >> 31;
        ctx->z = (value >> 30) & 1u;
        ctx->c = (value >> 29) & 1u;
        ctx->v = (value >> 28) & 1u;
        ctx->q = (value >> 27) & 1u;
      }
      if (fields & 4u) ctx->ge = (value >> 16) & 0xFu;
      return;
    }
    char why[96];
    std::snprintf(why, sizeof why, "instruction %08x at %08x is not recompiled (no interpreter)", opcode, address);
    kernel(ctx).stop(why);
    ctx->exit = EXIT_UNWIND;
  }
  static Code lookup(Context* ctx, uint32_t address) { return kernel(ctx).module_.lookup(address); }
  static void svc(Context* ctx, uint32_t number) { kernel(ctx).svc(*static_cast<Thread*>(ctx->user), number); }
};

namespace {
Kernel* the_kernel = nullptr; // one process
}
Kernel& Callbacks::kernel(Context*) { return *the_kernel; }

Kernel::Kernel(Memory& memory, const Module& module) : memory_(memory), module_(module) {
  the_kernel = this;
#if defined(_WIN32) || defined(CTRN_ARM64_FIBERS)
  fibers_ = std::getenv("CTRN_NO_FIBERS") == nullptr;
#endif
  host_ = Host{Callbacks::interpret, Callbacks::lookup, Callbacks::svc};
}

Clock::time_point Kernel::now() const {
  return virtual_ ? start_ + std::chrono::nanoseconds(vt_ns_) : Clock::now();
}

uint64_t Kernel::ticks() const {
  const uint64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now() - start_).count();
  return ns / 1000000000ull * kTicksPerSecond + ns % 1000000000ull * kTicksPerSecond / 1000000000ull;
}

uint32_t Kernel::allocate(int index, uint32_t size, bool top) {
  Region& region = regions_[index];
  const uint32_t pages = (size + 0xFFF) / 0x1000, total = static_cast<uint32_t>(region.used.size());
  if (pages == 0) return Memory::kFcram;
  if (pages > total) return 0;
  // the console's allocators want physically contiguous runs
  for (uint32_t i = 0; i + pages <= total; ++i) {
    const uint32_t first = top ? total - pages - i : i;
    bool free = true;
    for (uint32_t p = 0; p < pages && free; ++p) free = !region.used[first + p];
    if (!free) continue;
    for (uint32_t p = 0; p < pages; ++p) region.used[first + p] = true;
    return region.base + first * 0x1000;
  }
  return 0;
}

void Kernel::release(uint32_t physical, uint32_t size) {
  for (auto& region : regions_)
    for (uint32_t a = physical; a < physical + size; a += 0x1000)
      if (a >= region.base && a < region.base + region.size) region.used[(a - region.base) / 0x1000] = false;
}

uint32_t Kernel::work_area(uint32_t size) {
  const Region& region = regions_[kBase];
  size = (size + 0xFFF) & ~0xFFFu;
  if (!size || size > region.size) return 0;
  const uint32_t physical = region.base + region.size - size, address = linear_base_ + (physical - Memory::kFcram);
  if (memory_.to_physical(address) == physical) return address;
  const uint32_t got = allocate(kBase, size, true);
  if (got != physical) {
    if (got) release(got, size);
    return 0;
  }
  memory_.map(address, physical, size, true);
  return address;
}

void Kernel::load(const Image& image) {
  text_ = image.text_address, text_end_ = text_ + image.text_pages * 0x1000;
  // past the VRAM's 0x1F000000: a game that tells them apart by their order lost its heap (Mario Sports Superstars)
  if (image.kernel_version >= 0x22C) linear_base_ = kLinearNew;
  std::memcpy(name_, image.name, 8);
  image_ = image;
  // FCRAM: the application's, the system's (up to 32 MiB), the base region
  const uint32_t app = image.app_memory, system = image.new_3ds ? Memory::fcram_size - app - (32u << 20) : std::min(Memory::fcram_size - app, 32u << 20);
  regions_[kApplication] = {Memory::kFcram, app, std::vector<bool>(app / 0x1000)};
  regions_[kSystem] = {Memory::kFcram + app, system, std::vector<bool>(system / 0x1000)};
  const uint32_t base = Memory::fcram_size - app - system;
  regions_[kBase] = {Memory::kFcram + app + system, base, std::vector<bool>(base / 0x1000)};

  // the code, each segment from the top of the application's region, .text highest
  uint32_t offset = 0;
  auto segment = [&](uint32_t address, uint32_t pages, bool writable) {
    const uint32_t bytes = pages * 0x1000, physical = allocate(kApplication, bytes, true);
    uint8_t* to = memory_.physical(physical, bytes);
    std::memset(to, 0, bytes);
    std::memcpy(to, image.code + offset, std::min(bytes, image.code_size - std::min(offset, image.code_size)));
    memory_.map(address, physical, bytes, writable);
    offset += bytes;
  };
  segment(image.text_address, image.text_pages, false);
  segment(image.ro_address, image.ro_pages, false);
  segment(image.data_address, image.data_pages, true);
  const uint32_t bss_start = image.data_address + image.data_pages * 0x1000;
  const uint32_t bss_end = image.data_address + image.data_size + image.bss_size;
  if (bss_end > bss_start) {
    const uint32_t bytes = (bss_end - bss_start + 0xFFF) & ~0xFFFu, physical = allocate(kApplication, bytes, true);
    std::memset(memory_.physical(physical, bytes), 0, bytes);
    memory_.map(bss_start, physical, bytes, true);
  }
  // the code's extent, as QueryMemory tells it
  code_ = {image.text_address, image.text_address + image.text_pages * 0x1000, image.ro_address + image.ro_pages * 0x1000,
           std::max(bss_start, (bss_end + 0xFFF) & ~0xFFFu)};
  // the main thread's stack, ending at 0x10000000
  const uint32_t stack =(std::max(image.stack_size, 0x4000u) + 0xFFF) & ~0xFFFu;
  const uint32_t stack_physical = allocate(kApplication, stack, true);
  std::memset(memory_.physical(stack_physical, stack), 0, stack);
  memory_.map(0x10000000 - stack, stack_physical, stack, true);

  // the GPU's and the DSP's memory, the configuration and shared pages
  memory_.map(0x1F000000, Memory::kVram, Memory::kVramSize, true);
  memory_.map(0x1FF00000, Memory::kDspRam, Memory::kDspRamSize, true);
  memory_.map(0x1FF80000, Memory::kAxi, 0x1000, false);
  memory_.map(0x1FF81000, Memory::kAxi + 0x1000, 0x1000, false);
  uint8_t* config = memory_.physical(Memory::kAxi, 0x2000);
  std::memset(config, 0, 0x2000);
  auto put32 = [&](uint32_t at, uint32_t value) { std::memcpy(config + at, &value, 4); };
  auto put64 = [&](uint32_t at, uint64_t value) { std::memcpy(config + at, &value, 8); };
  // the kernel's version, 2.52.0: revision, minor, major at 1, 2, 3 (libctru's SYSTEM_VERSION, major << 24)
  config[0x02] = 0x34, config[0x03] = 0x02;
  put64(0x08, 0x0004013000008002); // NS, the title that launched the application
  put32(0x10, 2);
  config[0x14] = 1, config[0x15] = 1; // retail unit
  put32(0x18, 0xF297);
  if (image.new_3ds) put32(0x30, app == 178u << 20 ? 7 : 6); // the memory layout's number
  put32(0x40, app), put32(0x44, system), put32(0x48, base);
  config[0x62] = 0x34, config[0x63] = 0x02; // the FIRM's version, laid out as the kernel's
  put32(0x64, 2), put32(0x68, 0xF297);
  uint8_t* shared = config + 0x1000;
  shared[0x04] = 1, shared[0x05] = 1; // running hardware, old 3DS
  const uint8_t mac[6] = {0x40, 0xF4, 0x07, 0x00, 0x00, 0x01};
  std::memcpy(shared + 0x60, mac, 6);
  shared[0x66] = 3, shared[0x67] = 2;
  shared[0x85] = 0x15; // battery
  // bit 0: the system has filled this page in. The SDK's running-hardware query (Luigi's Mansion 2's 0x10b08c)
  // sleeps until it is set before reading 0x04; on the console it always is by the time an application runs
  shared[0x86] = 1;
  // the HOME Menu's title (the system's region is Europe, cfg's SecureInfoGetRegion), as the one running
  put64(0x10A0, 0x0004003000009802), put64(0x10A8, 0x0004003000009802);
  // CTRN_STEREO (anaglyph or sbs): the 3D slider all the way up, so games draw the right eye (0x84 stays 0: set,
  // NSMB2 takes a constant instead of the slider)
  if (const char* stereo = std::getenv("CTRN_STEREO"); stereo && *stereo) {
    const float up = 1.0f;
    std::memcpy(shared + 0x80, &up, 4);
  }
  // the date and time (slot 0 at 0x20, the selector at 0 says which): the host's local time in ms since 1900 at tick 0,
  // the kernel's start, which games move on by GetSystemTick. A fixed-step run takes 2000-01-01 00:00 (the RTC's
  // epoch), to replay alike; never 0: a console's clock is never set before 2000, nor its tick rate 0
  const uint64_t fixed[4] = {36524ull * 86400 * 1000, 0, kTicksPerSecond, 0};
  std::memcpy(shared + 0x20, fixed, sizeof fixed);
  if (!std::getenv("CTRN_FIXED_STEP")) {
    const std::time_t now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now() -
                                                                  std::chrono::duration_cast<std::chrono::system_clock::duration>(Clock::now() - start_));
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &now);
    const int64_t seconds = _mkgmtime(&local); // the local time read as UTC: local seconds since 1970
#else
    localtime_r(&now, &local);
    const int64_t seconds = timegm(&local);
#endif
    const uint64_t slot[4] = {static_cast<uint64_t>(seconds + 2208988800ll) * 1000, 0, kTicksPerSecond, 0};
    std::memcpy(shared + 0x20, slot, sizeof slot);
  }

  create_thread(image.text_address, 0x10000000, 0, image.priority); // the main thread: no handle, as Zakuro
}

void Kernel::run_first(uint32_t function) {
  Context& c = threads_.front()->ctx;
  first_ = c;
  // Luma's hook (rosalina's gamePatchFunc, from the user's boot.firm): the two words it overwrote at the game's entry
  // kept in its g_savedGameInstr, which it runs from at its physical address | 0x80000000 (where Luma's kernel maps
  // the physical memory, as load_plugin does); pushes the game's r0-r12, its CPSR, then that address, in r0 too
  uint32_t saved = 0;
  if (SystemModule* m = system_module(0x21)) {
    uint8_t* image = memory_.physical(m->physical, m->span);
    auto word = [&](uint32_t at) { uint32_t v; std::memcpy(&v, image + at, 4); return v; };
    for (uint32_t at = 0; at + 16 <= m->span && !saved; at += 4) {
      // push {r0-r12}; mrs r0, cpsr; push {r0}; adr r0, g_savedGameInstr
      if (word(at) != 0xE92D1FFF || word(at + 4) != 0xE10F0000 || word(at + 8) != 0xE92D0001 ||
          (word(at + 12) & 0xFFFFFF00) != 0xE28F0000)
        continue;
      const uint32_t offset = at + 12 + 8 + (word(at + 12) & 0xFF);
      if (offset + 8 > m->span) break;
      const uint32_t game[2] = {memory_.read32(0x00100000), memory_.read32(0x00100004)};
      std::memcpy(image + offset, game, sizeof game);
      saved = (m->physical + offset) | 0x80000000u;
    }
  }
  const uint32_t sp = c.r[13] - 15 * 4;
  for (int i = 0; i < 13; ++i) memory_.write32(sp + 8 + i * 4, c.r[i]);
  memory_.write32(sp + 4, (c.n ? 1u << 31 : 0) | (c.z ? 1u << 30 : 0) | (c.c ? 1u << 29 : 0) | (c.v ? 1u << 28 : 0) | 0x10);
  memory_.write32(sp, saved);
  c.r[0] = saved, c.r[1] = 0x00100000, c.r[2] = memory_.read32(0x00100004), c.r[5] = function, c.r[13] = sp;
  c.r[14] = kFirstMagic, c.r[15] = function & ~1u, c.thumb = function & 1; // the flags the game's, as the hook sets none
}

bool Kernel::call(uint32_t function, uint32_t r0, uint32_t r1, uint32_t r2, uint32_t& result) {
  Context c = threads_.front()->ctx; // the game's memory and the host's callbacks; its stack, not yet used
  c.r[0] = r0, c.r[1] = r1, c.r[2] = r2, c.r[14] = kExitMagic, c.r[15] = function & ~1u, c.thumb = function & 1;
  while (c.r[15] != kExitMagic) {
    Code code = module_.lookup(c.r[15] | (c.thumb ? 1u : 0u));
    if (!code) return false;
    c.exit = EXIT_NONE, c.budget = 1 << 30;
    code(&c);
    if (c.exit == EXIT_SVC) return false;
  }
  result = c.r[0];
  return true;
}

std::shared_ptr<Thread> Kernel::create_thread(uint32_t entry, uint32_t stack, uint32_t argument, int priority) {
  auto thread = std::make_shared<Thread>();
  thread->priority = std::clamp(priority, 0, 0x3F);
  thread->id = next_thread_id_++;
  thread->index = static_cast<uint32_t>(threads_.size());
  Context& c = thread->ctx;
  c.r[0] = argument;
  c.r[13] = stack;
  c.r[14] = kExitMagic;
  c.r[15] = entry & ~1u;
  c.thumb = entry & 1;
  c.vfp = thread->vfp;
  c.fpscr = &thread->fpscr;
  c.host = &host_;
  c.user = thread.get();
  c.fastmem = memory_.fastmem();
  map_tls(*thread);
  threads_.push_back(thread);
#if defined(_WIN32)
  if (fibers_) {
    thread->fiber = CreateFiberEx(64u << 10, 16u << 20, FIBER_FLAG_FLOAT_SWITCH, [](void* p) {
      the_kernel->thread_main(static_cast<Thread*>(p));
      the_kernel->leave_fiber(*static_cast<Thread*>(p)); // a fiber's body never returns (it would end the thread)
    }, thread.get());
    return thread;
  }
#elif defined(CTRN_ARM64_FIBERS)
  if (fibers_) {
    thread->fiber = new_fiber([](void* p) {
      the_kernel->thread_main(static_cast<Thread*>(p));
      the_kernel->leave_fiber(*static_cast<Thread*>(p)); // a fiber's body never returns (nowhere to return to)
    }, thread.get());
    return thread;
  }
#endif
  start_host_thread([](void* p) { the_kernel->thread_main(static_cast<Thread*>(p)); }, thread.get());
  return thread;
}

Kernel::SystemModule* Kernel::system_module(uint32_t pid) {
  if (pid != 0x21 && pid != 1) return nullptr; // Luma's own modules in its boot.firm: rosalina, loader
  if (!rosalina_read_) {
    rosalina_read_ = true;
    const char* user = std::getenv("CTRN_USER_DIR");
    std::ifstream in(std::filesystem::path(user ? user : "user") / "sdmc" / "boot.firm", std::ios::binary);
    const std::vector<uint8_t> firm{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    // its version, as its configuration menu's title says it ("Luma3DS v13.5 configuration")
    const std::string text(firm.begin(), firm.end());
    unsigned major, minor, build = 0;
    for (size_t at = text.find("Luma3DS v"); at != std::string::npos; at = text.find("Luma3DS v", at + 1)) {
      char tail[16] = {};
      if (std::sscanf(text.c_str() + at, "Luma3DS v%u.%u.%u %15s", &major, &minor, &build, tail) == 4 ||
          (build = 0, std::sscanf(text.c_str() + at, "Luma3DS v%u.%u %15s", &major, &minor, tail) == 3)) {
        if (std::strcmp(tail, "configuration") == 0) {
          luma_version_ = major << 24 | minor << 16 | build << 8;
          break;
        }
      }
    }
    // its commit hash: its arm9 (the FIRM section loaded at 0x08000000) fills the kernel's CfwInfo from two words side
    // by side, the hash then the version packed (major, minor, build, release flag); shortcut: found by that pattern,
    // a build laid out otherwise answers 0
    size_t arm9 = 0, arm9_end = 0;
    for (int s = 0; s < 4 && firm.size() >= 0x100; ++s) {
      uint32_t h[3];
      std::memcpy(h, firm.data() + 0x40 + s * 0x30, sizeof h); // offset, load address, size
      if (h[1] >> 20 == 0x080 && h[0] < firm.size() && h[2] <= firm.size() - h[0]) arm9 = h[0], arm9_end = h[0] + h[2];
    }
    for (const uint32_t release : {1u, 0u}) { // a release build first
      const uint32_t packed = (luma_version_ >> 24) | (luma_version_ >> 16 & 0xFF) << 8 | (luma_version_ >> 8 & 0xFF) << 16 | release << 24;
      for (size_t at = arm9 + 4; at + 4 <= arm9_end && !luma_commit_; at += 4) {
        uint32_t word;
        std::memcpy(&word, firm.data() + at, 4);
        if (word == packed) {
          std::memcpy(&luma_commit_, firm.data() + at - 4, 4);
          break;
        }
      }
    }
    for (const char* which : {"rosalina", "loader"}) {
    Rom rom;
    if (firm_module(firm, which, rom)) {
      auto u = [&](size_t at) { uint32_t v; std::memcpy(&v, rom.exheader.data() + at, 4); return v; };
      auto m = std::make_unique<SystemModule>();
      Image& image = m->image;
      image.text_address = u(0x10), image.text_pages = u(0x14), image.ro_address = u(0x20), image.ro_pages = u(0x24);
      image.data_address = u(0x30), image.data_pages = u(0x34), image.data_size = u(0x38), image.bss_size = u(0x3C);
      std::memcpy(image.name, rom.exheader.data(), 8);
      std::memcpy(&image.program_id, rom.exheader.data() + 0x200, 8);
      const uint32_t end = (image.data_address + image.data_size + image.bss_size + 0xFFF) & ~0xFFFu;
      if (image.ro_address >= image.text_address && image.data_address >= image.ro_address && end > image.data_address) {
        m->span = end - image.text_address;
        m->physical = allocate(kBase, m->span, false);
        uint8_t* to = memory_.physical(m->physical, m->span);
        std::memset(to, 0, m->span);
        // a FIRM's module keeps its sections packed, byte sizes end to end (not page by page as a game's .code), each
        // put on its pages with the rest of the page zero (CTGP-7's launcher checksums rosalina's .text, its size)
        uint32_t offset = 0;
        for (const auto [address, size] : {std::pair{image.text_address, u(0x18)}, std::pair{image.ro_address, u(0x28)},
                                           std::pair{image.data_address, u(0x38)}}) {
          const uint32_t bytes = std::min<uint32_t>(size, static_cast<uint32_t>(rom.code.size()) - std::min<uint32_t>(offset, static_cast<uint32_t>(rom.code.size())));
          if (address - image.text_address + bytes <= m->span) std::memcpy(to + (address - image.text_address), rom.code.data() + offset, bytes);
          offset += size;
        }
        if (which[0] == 'l') { // its code read by CTGP-7's plugin
          loader_ = std::move(m);
          continue;
        }
        rosalina_ = std::move(m);
        std::printf("[host] Luma3DS %u.%u.%u (commit %08x) from the SD card's boot.firm: rosalina's code set (%u KiB)\n",
                    luma_version_ >> 24, luma_version_ >> 16 & 0xFF, luma_version_ >> 8 & 0xFF, luma_commit_, rosalina_->span / 1024);
      }
    }
    }
  }
  return pid == 1 ? loader_.get() : rosalina_.get();
}

uint8_t* Kernel::rosalina_slot(int which) {
  SystemModule* m = system_module(0x21);
  if (!m || which < 0 || which > 2) return nullptr;
  static uint32_t found = ~0u; // the offset of the first slot in .text, looked for once
  uint8_t* text = memory_.physical(m->physical, m->span);
  const uint32_t size = std::min(m->span, m->image.text_pages * 0x1000u);
  if (found == ~0u) {
    found = 0;
    auto word = [&](uint32_t at) { uint32_t v; std::memcpy(&v, text + at, 4); return v; };
    for (uint32_t at = 0; at + 3 * 128 <= size && !found; at += 4) {
      bool slots = true;
      for (uint32_t i = 0; i < 96 && slots; ++i) slots = word(at + i * 4) == (i % 32 ? 0xE320F000u : 0xE12FFF1Eu);
      if (slots) found = at + 1; // + 1: 0 stays "none"
    }
  }
  return found ? text + found - 1 + which * 128 : nullptr;
}

uint32_t Kernel::rosalina_slot_address(int which) {
  const uint8_t* slot = rosalina_slot(which);
  if (!slot) return 0;
  return rosalina_->image.text_address + static_cast<uint32_t>(slot - memory_.physical(rosalina_->physical, rosalina_->span));
}

void Kernel::make_kernel_view() {
  if (svc_table_) return;
  for (const uint32_t at : {kKernelCode, kKernelProcess, kCoreContext}) {
    const uint32_t physical = allocate(kBase, 0x1000, false);
    std::memset(memory_.physical(physical, 0x1000), 0, 0x1000);
    memory_.map(at, physical, 0x1000, true);
  }
  // the SVC exception's entry: the ARM exception prologue, then the svc table's address loaded into r8
  const uint32_t entry[5] = {0xF96D0513,  // srsdb sp!, #0x13
                             0xE94D6F00,  // stmdb sp, {r8-lr}^
                             0xE24DD018,  // sub sp, sp, #0x18
                             0xE14F9000,  // mrs r9, spsr
                             0xE59F8020}; // ldr r8, [pc, #0x20]: the word at +0x38
  for (uint32_t i = 0; i < 5; ++i) memory_.write32(kKernelCode + i * 4, entry[i]);
  memory_.write32(kKernelCode + 0x38, kSvcTable);
  for (uint32_t i = 0; i < kSvcCount; ++i) memory_.write32(kSvcTable + i * 4, kSvcHandlers + i * 4);
  // the core's context: the current process (a KProcess with no debugger attached, its fields zero)
  memory_.write32(kCoreContext + 4, kKernelProcess);
  svc_table_ = kSvcTable;
}

void Kernel::map_tls(Thread& thread) {
  // the lowest block a dead thread left, or the next one
  if (!free_tls_.empty()) {
    std::sort(free_tls_.begin(), free_tls_.end());
    thread.tls_slot = free_tls_.front();
    free_tls_.erase(free_tls_.begin());
  } else {
    thread.tls_slot = next_tls_++;
  }
  const uint32_t address = kTlsBase + thread.tls_slot * kTlsStride;
  if (!memory_.host(address & ~0xFFFu)) {
    const uint32_t physical = allocate(kBase, 0x1000, false);
    std::memset(memory_.physical(physical, 0x1000), 0, 0x1000);
    memory_.map(address & ~0xFFFu, physical, 0x1000, true);
  }
  std::memset(memory_.host(address), 0, kTlsStride);
  thread.ctx.tls = address;
}

uint32_t Kernel::add_handle(std::shared_ptr<Object> object) {
  const uint32_t handle = next_handle_++;
  handles_[handle] = std::move(object);
  return handle;
}

std::shared_ptr<Object> Kernel::resolve(uint32_t handle) {
  if (handle == 0xFFFF8000) return running_ ? threads_[running_->index] : nullptr;
  if (handle == 0xFFFF8001) return process_;
  const auto found = handles_.find(handle);
  return found == handles_.end() ? nullptr : found->second;
}

void Kernel::print_threads(bool calls) {
  static const char* states[] = {"ready", "running", "sleeping", "waiting", "arbiter", "dead"};
  static const char* kinds[] = {"thread", "event", "mutex", "semaphore", "timer", "arbiter", "shared", "session", "port", "process", "limit"};
  const auto at = now();
  for (const auto& t : threads_) {
    if (t->state == Thread::State::Dead) continue;
    std::printf("[threads] id %u prio %d %s pc %08x lr %08x sp %08x", t->id, t->priority, states[static_cast<int>(t->state)],
                t->ctx.r[15], t->ctx.r[14], t->ctx.r[13]);
    if (t->wake_at != Clock::time_point::max())
      std::printf(" wakes in %.3f ms", std::chrono::duration<double, std::milli>(t->wake_at - at).count());
    for (const auto& o : t->waiting) {
      std::printf(" %s%s", t->wait_all ? "&" : "|", kinds[static_cast<int>(o->kind)]);
      if (o->kind == Object::Kind::Session || o->kind == Object::Kind::Port) std::printf(":%s", static_cast<const Session&>(*o).name.c_str());
      if (o->kind == Object::Kind::Event) std::printf("(%s)", static_cast<const Event&>(*o).signaled ? "set" : "unset");
      if (o->kind == Object::Kind::Mutex) std::printf("(owner %u)", static_cast<const Mutex&>(*o).owner ? static_cast<const Mutex&>(*o).owner->id : 0);
      if (o->kind == Object::Kind::Arbiter) std::printf("(%08x)", t->arbiter_address);
    }
    if (calls) {
      std::printf(" calls");
      for (uint32_t at = t->ctx.r[13] & ~3u, found = 0, end = at + 0x800; at < end && found < 16 && memory_.to_physical(at); at += 4)
        if (const uint32_t word = memory_.read32(at); word > text_ && word < text_end_) std::printf(" %08x", word), ++found;
    }
    std::printf("\n");
  }
  std::fflush(stdout);
}

void Kernel::stop(const std::string& why) {
  // with or without the lock: only flags here
  if (!stopped_.exchange(true)) why_ = why;
  finished_.notify_all();
  reached_.notify_all();
  wake_timekeeper_.notify_all();
}

void Kernel::native_call(Thread& self, const std::function<void()>& work) {
  auto lock = this->lock();
  work();
  after_request(self, lock);
}

// the time the console's service took (delay_reply) the client sleeps out, its other threads running; without
// one, as Zakuro, a request lets the others run a little while
void Kernel::after_request(Thread& self, std::unique_lock<std::mutex>& lock) {
  const uint64_t delay = std::exchange(reply_delay_ns_, 0);
  // an image added between two steps (set_time_still): the console made no such request; slept out, the keeper moved
  // the game's time on (Pokémon Y's GSP thread, its lock held, slept 39 µs a request: up to 1.5 ms an image, the
  // camera's moves then went their own way)
  if (still_for(self)) return;
  if (!delay && std::none_of(threads_.begin(), threads_.end(),
                             [&](auto& t) { return t.get() != &self && t->state == Thread::State::Ready; }))
    return;
  self.wake_at = now() + (delay ? std::chrono::nanoseconds(delay) : kRequest);
  self.state = Thread::State::Sleeping;
  block(self, lock);
}

void Kernel::report() const {
  std::vector<std::pair<uint64_t, std::string>> lines;
  for (auto& [site, count] : svc_sites_) {
    char line[64];
    std::snprintf(line, sizeof line, "svc %02x from %08x", site.first, site.second);
    lines.emplace_back(count, line);
  }
  for (auto& [key, count] : requests_) lines.emplace_back(count, "request " + key);
  std::sort(lines.rbegin(), lines.rend());
  uint64_t svcs = 0, requests = 0;
  for (auto& [site, count] : svc_sites_) svcs += count;
  for (auto& [key, count] : requests_) requests += count;
  std::printf("[host] the game called the 3DS system %llu times (of which %llu service requests):\n",
              (unsigned long long)svcs, (unsigned long long)requests);
  for (auto& [count, line] : lines) std::printf("  %10llu  %s\n", (unsigned long long)count, line.c_str());
  // who waits on what at the end: a run that stops drawing is usually a thread waiting forever
  static const char* states[] = {"ready", "running", "sleeping", "wait-sync", "wait-arbiter", "dead"};
  for (const auto& t : threads_) {
    if (t->state == Thread::State::Dead) continue;
    std::printf("[host] thread %u prio %d %s, last dispatch %08x lr %08x", t->id, t->priority,
                states[static_cast<int>(t->state)], t->last_pc, t->ctx.r[14]);
    for (const auto& o : t->waiting) {
      if (o->kind == Object::Kind::Session || o->kind == Object::Kind::Port)
        std::printf(" [%s]", static_cast<const Session&>(*o).name.c_str());
      else
        for (const auto& [handle, object] : handles_)
          if (object == o) std::printf(" [handle %x kind %d]", handle, static_cast<int>(o->kind));
    }
    std::printf("\n");
  }
}

// ---- scheduling

bool Kernel::signaled(const Object& object, const Thread& waiter) const {
  switch (object.kind) {
  case Object::Kind::Event:
  case Object::Kind::Timer: return static_cast<const Event&>(object).signaled;
  case Object::Kind::Mutex: {
    const auto& m = static_cast<const Mutex&>(object);
    return !m.owner || m.owner == &waiter;
  }
  case Object::Kind::Semaphore: return static_cast<const Semaphore&>(object).count > 0;
  case Object::Kind::Thread: return static_cast<const Thread&>(object).state == Thread::State::Dead;
  default: return true; // sessions, ports, shared memory, the process, limits: as Zakuro has them
  }
}

void Kernel::acquire(Object& object, Thread& waiter) {
  switch (object.kind) {
  case Object::Kind::Event:
  case Object::Kind::Timer: {
    auto& e = static_cast<Event&>(object);
    if (e.reset == 0) e.signaled = false; // one-shot: the first waiter takes it
    break;
  }
  case Object::Kind::Mutex: {
    auto& m = static_cast<Mutex&>(object);
    m.owner = &waiter;
    ++m.count;
    break;
  }
  case Object::Kind::Semaphore: --static_cast<Semaphore&>(object).count; break;
  default: break;
  }
}

void Kernel::pass() {
  if (on_pass) on_pass();
#if defined(_WIN32)
  for (void* f : dead_fibers_) DeleteFiber(f); // left for good (leave_fiber): never the one running this
  dead_fibers_.clear();
#elif defined(CTRN_ARM64_FIBERS)
  for (void* f : dead_fibers_) delete_fiber(static_cast<Fiber*>(f)); // as above
  dead_fibers_.clear();
#endif
  const auto now = this->now();
  // the timers whose time came: signaled, then set again by their interval (one firing for all the passed ones)
  timers_.erase(std::remove_if(timers_.begin(), timers_.end(), [&](auto& w) {
                  auto t = w.lock();
                  if (!t || t->at == Clock::time_point::max()) return true;
                  if (now < t->at) return false;
                  signal(*t, true);
                  if (t->interval.count() <= 0) return t->at = Clock::time_point::max(), true;
                  t->at = now + t->interval - (now - t->at) % t->interval;
                  return false;
                }),
                timers_.end());
  // in thread-table order, as Zakuro: it decides who gets a contended object
  for (auto& t : threads_) {
    switch (t->state) {
    case Thread::State::Sleeping:
      if (now >= t->wake_at) t->state = Thread::State::Ready, t->result0 = kOk;
      break;
    case Thread::State::WaitSync: {
      bool done = false;
      if (t->wait_all) {
        done = std::all_of(t->waiting.begin(), t->waiting.end(), [&](auto& o) { return signaled(*o, *t); });
        if (done) {
          for (auto& o : t->waiting) acquire(*o, *t);
          t->result1 = 0;
        }
      } else {
        for (size_t i = 0; i < t->waiting.size() && !done; ++i)
          if (signaled(*t->waiting[i], *t)) {
            acquire(*t->waiting[i], *t);
            t->result1 = static_cast<uint32_t>(i);
            done = true;
          }
      }
      if (done) t->result0 = kOk;
      else if (now >= t->wake_at) done = true, t->result0 = kTimeout;
      if (done) {
        t->waiting.clear();
        t->state = Thread::State::Ready;
      }
      break;
    }
    case Thread::State::WaitArbiter:
      if (now >= t->wake_at) {
        t->state = Thread::State::Ready, t->result0 = kTimeout;
        if (!t->waiting.empty()) { // its place in the arbiter's line goes with it
          auto& line = static_cast<Arbiter&>(*t->waiting[0]).waiting;
          line.erase(std::remove_if(line.begin(), line.end(), [&](auto& w) { return w.first == t.get(); }), line.end());
          t->waiting.clear();
        }
      }
      break;
    default: break;
    }
  }
  for (Event* e : pulsed_) e->signaled = false;
  pulsed_.clear();
}

// whether a thread of that core could run now
bool Kernel::core_busy(int core) const {
  return std::any_of(threads_.begin(), threads_.end(), [&](auto& t) {
    return t->core == core && (t->state == Thread::State::Ready || t->state == Thread::State::Running);
  });
}

Thread* Kernel::pick() {
  if (freeze_ && freeze_ready()) return nullptr; // a save state's: none runs
  // a core's slice (share_cores): its threads only, while it has one that can run
  int only = slice_core_;
  if (only >= 0 && !core_busy(only)) only = slice_core_ = -1;
  const auto runnable = [&](const Thread& t) {
    return (only < 0 || t.core == only) && (t.state == Thread::State::Ready || t.state == Thread::State::Running);
  };
  int best = 0x40;
  for (auto& t : threads_)
    if (runnable(*t)) best = std::min(best, t->priority);
  if (best == 0x40) return nullptr;
  // the running thread keeps the core against equals; only higher priority preempts
  if (running_ && runnable(*running_) && running_->state == Thread::State::Running && running_->priority <= best)
    return running_;
  const size_t n = threads_.size(), start = running_ ? running_->index + 1 : 0;
  for (size_t i = 0; i < n; ++i) {
    Thread* t = threads_[(start + i) % n].get();
    if (runnable(*t) && t->priority == best) return t;
  }
  return nullptr;
}

// a whole slice spent without waiting (with the lock), while the other core has a thread that could run. The two
// cores run side by side on the console; here one thread runs at a time, the most urgent of both, which keeps the
// other core's waiting only while a thread loops. The system core's threads may have its share of the time
// (SetAppCpuTimeLimit): what they spent in whole slices is counted against it; past it, a loop on that core leaves
// the application core's threads the next slices until the share has grown back, and a loop on the application
// core gives the system core's ready threads a slice whenever the share allows one.
// shortcut: the share builds up over 100 ms at most, and only whole slices count; a title that set no share
// (OoT3D, whose exheader grants no CPU time either) keeps priority alone across both cores, as before; upgrade
// if a game needs the console's own accounting period or its answer to such a title
void Kernel::share_cores(Thread& self) {
  if (!core1_limit || !core_busy(1 - self.core)) return;
  const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now() - start_).count();
  const int64_t limit = std::min<uint32_t>(core1_limit, 100), cap = limit * 1000000; // its share of 100 ms
  // real time: a whole slice here was, on the console, that long of the system core's time too (both cores run at
  // once), though the host ran it faster. Grown by real time alone, a core-1 worker DKCR 3D's main thread hands its
  // jobs to and spins for (0x1156EC, 0x21AC40) got a slice after 13 ms of spinning: 11 game images a second
  // In fixed step the game's time grows it, not the images drawn between two steps (set_time_still): the console
  // has none, its core-1 threads run no more for them. CTRN_CORE1_DRAWS=1 (Donkey Kong Country Returns 3D, whose draw
  // hands work to its core-1 worker and spins for it): that draw's slices count, or the worker never ran
  static const bool core1_draws = std::getenv("CTRN_CORE1_DRAWS") != nullptr;
  const int64_t spent = (!virtual_ || (core1_draws && still_for(self))) && self.core != 1 ? int64_t(cycles_ns(self.grant)) : 0;
  core1_share_ns_ = std::min(cap, core1_share_ns_ + std::max(now_ns - core1_share_at_, spent) * limit / 100);
  core1_share_at_ = now_ns;
  if (self.core == 1) {
    core1_share_ns_ -= int64_t(cycles_ns(self.grant));
    slice_core_ = core1_share_ns_ < 0 ? 0 : -1;
  } else if (core1_share_ns_ >= int64_t{kSliceNanoseconds}) {
    slice_core_ = 1; // the system core's threads were kept waiting by a loop here: a slice of their share
  } else if (slice_core_ == 0 && core1_share_ns_ >= 0) {
    slice_core_ = -1;
  }
  if (slice_core_ >= 0) preempt_ = true;
}

void Kernel::hand_to(Thread* next) {
  running_ = next;
  preempt_ = false;
  // the time no game thread can run: the game waits for the console, not for the host's CPU
  if (!next && idle_since_ == Clock::time_point{}) idle_since_ = Clock::now();
  if (next && idle_since_ != Clock::time_point{}) idle_ += Clock::now() - idle_since_, idle_since_ = {};
  if (next) {
    next->state = Thread::State::Running;
    next->core_given.store(true, std::memory_order_release);
    next->baton.notify_one();
  } else {
    wake_timekeeper_.notify_one(); // nobody can run: time will wake someone
    if (freeze_) frozen_.notify_all();
  }
}

void Kernel::reschedule(Thread& self, std::unique_lock<std::mutex>& lock) {
  pass();
  Thread* next = pick();
  if (next == &self) {
    self.state = Thread::State::Running;
    return;
  }
  if (self.state == Thread::State::Running) self.state = Thread::State::Ready;
  if (hand_end_) { // where it stops, for a save state (unwound only while one waits)
    note_stop(self);
    if (freeze_) self.on_hand_code = hand_code_on_stack(self);
  }
  hand_to(next);
  if (self.state == Thread::State::Dead) return;
  wait_for_core(self, lock);
  self.ctx.exclusive = 0; // another thread ran: the exclusive monitor is lost
  self.running_since = Clock::now();
}

// the core handed to another (hand_to): back when it is this thread's again
void Kernel::wait_for_core(Thread& self, std::unique_lock<std::mutex>& lock) {
  if (!fibers_) {
    const auto from = Clock::now();
    if (self.waits_short && !virtual_ && running_ != &self) {
      self.core_given.store(false, std::memory_order_release);
      lock.unlock();
      for (const auto until = from + std::chrono::microseconds(250);
           !self.core_given.load(std::memory_order_acquire) && !stopped_ && Clock::now() < until;)
        std::this_thread::yield();
      lock.lock();
    }
    self.baton.wait(lock, [&] { return running_ == &self || stopped_; });
    self.waits_short = Clock::now() - from < std::chrono::microseconds(1500);
    return;
  }
  run_fiber(stopped_ ? nullptr : running_);
  look_ahead();
}

// with the lock: the stack of that thread, or the timekeeper's (nobody can run, or the run stopped)
void Kernel::run_fiber(Thread* next) {
#if defined(_WIN32)
  SwitchToFiber(next ? next->fiber : keeper_fiber_);
#elif defined(CTRN_ARM64_FIBERS)
  switch_fiber(static_cast<Fiber*>(next ? next->fiber : keeper_fiber_));
#else
  (void)next;
#endif
}

// a fiber's end (its thread ended, or the run stopped): its stack left for good, for the timekeeper to free
void Kernel::leave_fiber(Thread& self) {
  mutex_.lock();
  if (self.state == Thread::State::Dead) dead_fibers_.push_back(self.fiber);
  for (;;) run_fiber(stopped_ || running_ == &self ? nullptr : running_);
}

// real time, with the lock: when the running fiber next looks whether a more urgent thread woke (a wait's
// deadline; 2 ms at most, as the timekeeper's own period was). Nobody else watches the clock while it runs
void Kernel::look_ahead() {
  check_at_ = Clock::now() + std::chrono::milliseconds(2);
  for (auto& t : threads_)
    if (t->state == Thread::State::Sleeping || t->state == Thread::State::WaitSync ||
        t->state == Thread::State::WaitArbiter)
      check_at_ = std::min(check_at_, t->wake_at);
  check_at_ = std::min(check_at_, timer_due());
}

Clock::time_point Kernel::timer_due() const {
  auto due = Clock::time_point::max();
  for (auto& w : timers_)
    if (auto t = w.lock()) due = std::min(due, t->at);
  return due;
}

void Kernel::block(Thread& self, std::unique_lock<std::mutex>& lock) {
  // a new deadline: the real-time timekeeper told only if it would wake later; the fixed step's looks at deadlines
  // only once no thread can run, which hand_to tells it (a futex wake and a thread switch saved at each wait)
  if (!virtual_ && self.wake_at < keeper_until_) wake_timekeeper_.notify_one();
  if (!virtual_) return reschedule(self, lock);
  // fixed step: the slice's instructions run so far are charged now, and the thread back with the core starts a slice
  // fitted to where time is then. Left as it was, the slice begun long before ran out later and was charged whole, up
  // to 3.9 ms past the host's next audio block: two DSP frames went by without the sound thread, Pokémon Y's stream
  // lost a buffer's end and added that buffer again while still queued (a list closed on itself, 0x0018F634)
  const int32_t left = std::clamp<int32_t>(self.ctx.budget, 0, self.grant);
  if (!still_for(self)) vt_ns_ += cycles_ns(self.grant - left);
  self.stopped_in = 1;
  reschedule(self, lock);
  self.stopped_in = 0;
  if (self.state == Thread::State::Dead) return;
  fit_slice(self);
  self.ctx.budget = self.grant;
}

void Kernel::advance_to(uint64_t ns, std::unique_lock<std::mutex>& lock) {
  target_ns_ = ns;
  host_turn_ = false;
  wake_timekeeper_.notify_all(); // the timekeeper, and a thread holding the core for the host (spend_slice)
  const auto host_turn = [&] {
    if (stopped_) return true;
    if (running_) return holding_ && vt_ns_ >= target_ns_; // a thread that spent its slice up to here: the host's turn
    pass();
    return !pick() && vt_ns_ >= target_ns_;
  };
  // the game's time stands still 20 s of the host's: a thread stuck in the host, say where rather than hang. Time that
  // moves, however slowly (a slow disk under a run of save writes, Pokémon X's first boot), is no stall
  bool reached = false;
  for (uint64_t seen = ~0ull; !(reached = reached_.wait_for(lock, std::chrono::seconds(20), host_turn)) && vt_ns_ != seen;)
    seen = vt_ns_;
  if (!reached) {
    std::fprintf(stderr, "[kernel] fixed step: game time still for 20 s, thread %u at %08x lr %08x still running%s\n",
                 running_ ? running_->id : 0u, running_pc(), running_ ? running_->ctx.r[14] : 0u,
                 time_still_ ? " (its time held for an image drawn between two steps)" : "");
    stop("fixed step stalled");
  }
  // until the next advance_to: the host's signals (refresh, GSP, HID, audio) all land before a game thread runs.
  // A thread the keeper woke meanwhile ran alongside them, in an order of real time: under load, another run
  host_turn_ = true;
}

void Kernel::virtual_keeper(std::unique_lock<std::mutex>& lock) {
  // CTRN_FIXED_STEP: time is the game's own. It moves only when no game thread can run: to the next deadline, or
  // to where the host waits (its next audio block or frame), never by the host's clock; the same run, the same game
  while (!stopped_) {
    pass();
    if (!running_ && !host_turn_) {
      if (Thread* next = pick()) {
        hand_to(next);
        if (fibers_) {
          run_fiber(next); // back when no thread can run
          continue;
        }
      } else {
        auto earliest = Clock::time_point::max();
        for (auto& t : threads_)
          if (t->state == Thread::State::Sleeping || t->state == Thread::State::WaitSync ||
              t->state == Thread::State::WaitArbiter)
            earliest = std::min(earliest, t->wake_at);
        earliest = std::min(earliest, timer_due());
        const auto target = start_ + std::chrono::nanoseconds(target_ns_);
        if (earliest <= target) {
          if (earliest > now())
            vt_ns_ = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(earliest - start_).count());
          continue;
        }
        vt_ns_ = std::max(vt_ns_, target_ns_);
        reached_.notify_all();
      }
    }
    wake_timekeeper_.wait(lock);
  }
  reached_.notify_all();
}

void Kernel::timekeeper() {
#if defined(_WIN32)
  if (fibers_) keeper_fiber_ = ConvertThreadToFiberEx(nullptr, FIBER_FLAG_FLOAT_SWITCH), profiler::enroll("game");
#elif defined(CTRN_ARM64_FIBERS)
  if (fibers_) {
    keeper_fiber_ = current_fiber = new Fiber{};
    // the signal stack of the guard of pending drawings, as each game thread's own has (start_host_thread): the
    // game's threads all run on this one
    stack_t alternate{};
    alternate.ss_size = 1u << 20;
    alternate.ss_sp = std::malloc(alternate.ss_size);
    if (alternate.ss_sp) sigaltstack(&alternate, nullptr);
  }
#endif
  auto lock = this->lock();
  if (virtual_) return virtual_keeper(lock);
  while (!stopped_) {
    pass();
    if (!running_) {
      Thread* next = pick();
      hand_to(next);
      if (fibers_ && next) {
        run_fiber(next); // back when no thread can run
        continue;
      }
    } else {
      // a higher priority woke (a timeout, a host signal): the running thread
      // gives way at its next budget check; so does one starving the others
      Thread* next = pick();
      // the console never takes the core from a thread for one of lower priority: code may count on it, and
      // Pokémon Y corrupted a list of its own when this did. CTRN_STARVING_RELIEF=1 does, for diagnosis only
      static const bool relief = std::getenv("CTRN_STARVING_RELIEF") != nullptr;
      const bool starving = relief && next == running_ && Clock::now() - running_->running_since > kStarving &&
                            std::any_of(threads_.begin(), threads_.end(), [&](auto& t) {
                              return t.get() != running_ && t->state == Thread::State::Ready;
                            });
      if (next != running_ || starving) preempt_ = true;
    }
    auto deadline = Clock::now() + std::chrono::milliseconds(2); // the starvation check's period
    bool timed = false; // a game thread's own deadline, not the check's
    for (auto& t : threads_)
      if ((t->state == Thread::State::Sleeping || t->state == Thread::State::WaitSync ||
           t->state == Thread::State::WaitArbiter) && t->wake_at <= deadline)
        deadline = t->wake_at, timed = true;
    if (timer_due() <= deadline) deadline = timer_due(), timed = true;
    // the host's waits wake a millisecond late or more (Windows' timer): a game's short sleeps and the
    // pauses after its requests (tens of microseconds) would take that long each, its loading crawl;
    // so the last millisecond before a game's deadline is waited by spinning, the lock let go. Linux and
    // Android wait to tens of microseconds: no spinning there (it kept a core of the Thor reading the clock)
#if defined(_WIN32)
    constexpr auto kSpin = std::chrono::milliseconds(1);
#else
    constexpr auto kSpin = std::chrono::milliseconds(0);
#endif
    if (timed && kSpin.count() && deadline - Clock::now() <= kSpin) {
      lock.unlock();
      while (Clock::now() < deadline && !stopped_) std::this_thread::yield();
      lock.lock();
    } else {
      keeper_until_ = timed ? deadline - kSpin : deadline;
      wake_timekeeper_.wait_until(lock, keeper_until_);
      keeper_until_ = Clock::time_point{}; // awake: every new deadline is seen at its next pass
    }
  }
}

void Kernel::thread_main(Thread* self) {
  if (fibers_) { // switched to with the lock held, as every fiber is
    if (self->stopped_in) { // made again from a save state: what the host did when the thread got the core back
      if (virtual_) fit_slice(*self);
      self->stopped_in = 0;
    }
    look_ahead();
    self->running_since = Clock::now();
    mutex_.unlock();
  } else {
    auto lock = this->lock();
    self->baton.wait(lock, [&] { return running_ == self || stopped_; });
    self->running_since = Clock::now();
  }
  Context& c = self->ctx;
  if (self->results_owed) { // made again from a save state while waiting: what its wait returns, as svc() puts it
    self->results_owed = false;
    if (self->last_svc == 0x22 || self->last_svc == 0x24 || self->last_svc == 0x25) c.r[0] = self->result0;
    if (self->last_svc == 0x25 && self->result0 == kOk) c.r[1] = self->result1;
  }
  while (!stopped_ && self->state != Thread::State::Dead) {
    const uint32_t pc = c.r[15] | (c.thumb ? 1u : 0u);
    if (c.r[15] == kExitMagic) { // returned from its entry: as ExitThread
      auto lock = this->lock();
      end_thread(*self);
      break;
    }
    if (c.r[15] == kFirstMagic) { // run_first's function returned: r0-r13 and the flags back, lr and pc the entry
      std::memcpy(c.r, first_.r, sizeof c.r);
      c.n = first_.n, c.z = first_.z, c.c = first_.c, c.v = first_.v, c.q = first_.q, c.thumb = first_.thumb;
      c.ge = first_.ge;
      c.r[14] = c.r[15];
      continue;
    }
    Code code = module_.lookup(pc);
    if (!code && on_missing_code && on_missing_code(pc)) code = module_.lookup(pc);
    if (!code) {
      // where it came from: the last dispatch of this thread, the registers, code-like words on its stack
      fprintf(stderr, "[kernel] bad pc %08x, last dispatch %08x, lr %08x sp %08x r0-r3 %08x %08x %08x %08x prio %d, stack:",
              pc, self->last_pc, c.r[14], c.r[13], c.r[0], c.r[1], c.r[2], c.r[3], self->priority);
      for (uint32_t a = c.r[13], n = 0; n < 16 && a < c.r[13] + 0x400; a += 4) {
        uint8_t* page = memory_.read_pages()[a >> 12];
        if (!page) break;
        uint32_t w;
        memcpy(&w, page + (a & 0xFFF), 4);
        if (w >= 0x100000 && w < 0x3E0000) fprintf(stderr, " %08x", w), n++;
      }
      fprintf(stderr, "\n");
      // a virtual call through a null entry: r0 the object, its first word the table
      const uint32_t table = memory_.read32(c.r[0]);
      fprintf(stderr, "[kernel] r0 points at %08x %08x %08x %08x; table %08x: %08x %08x %08x %08x\n",
              memory_.read32(c.r[0]), memory_.read32(c.r[0] + 4), memory_.read32(c.r[0] + 8), memory_.read32(c.r[0] + 12),
              table, memory_.read32(table), memory_.read32(table + 4), memory_.read32(table + 8), memory_.read32(table + 12));
      char why[64];
      std::snprintf(why, sizeof why, "no recompiled code at %08x", pc);
      stop(why);
      break;
    }
    c.exit = EXIT_NONE;
    c.budget = self->grant;
    self->last_pc = pc;
    code(&c);
    test_stall();
    const bool sharing = core1_threads_ && core1_limit; // both cores' threads, a share to keep (share_cores)
    if (c.exit == EXIT_BUDGET &&
        (preempt_ || virtual_ || sharing || (fibers_ && (poked_ || self->spins >= 15 || Clock::now() >= check_at_)))) {
      auto lock = this->lock();
      give_way(*self, lock);
    }
  }
}

// a budget exit the timekeeper asked for (preempt_): also reached from inside
// decompiled code, through svc 0xFF (Port/bridge/bridge.cpp), as each game thread has its own stack
void Kernel::give_way(Thread& self, std::unique_lock<std::mutex>& lock) {
  if (freeze_) { // a save state waits: this thread stops here if every thread is where one may be taken
    if (hand_end_) note_stop(self), self.on_hand_code = hand_code_on_stack(self);
    if (freeze_ready()) return reschedule(self, lock);
  }
  if (core1_threads_) share_cores(self);
  if (virtual_) return spend_slice(self, lock);
  // The console's idle priority (63: it has the core only while every other thread waits) turning in a loop with no
  // call, a delay counted down (Mario Golf: World Tour's 0x10DAF0, 65 % of the game's host thread on a PC and a whole
  // core of the AYN Thor, its battery's): after each slice it rests four times as long as it ran, until the next
  // deadline or host signal at most. Whoever wakes takes the core as before; what the loop counts (the processor's
  // free time) goes on in proportion. CTRN_IDLE_SPINS=1: no rest.
  // shortcut: a thread doing real work at priority 63 in 64 bytes of code with no call would run five times slower;
  // upgrade to a check that the loop writes no memory if a game does that.
  if (fibers_ && self.priority == 0x3F) {
    static const bool rests = std::getenv("CTRN_IDLE_SPINS") == nullptr;
    const uint32_t pc = self.ctx.r[15];
    self.spins = pc - self.spin_pc + 32 < 64 ? self.spins + 1 : 0, self.spin_pc = pc;
    if (rests && self.spins >= 16 && !poked_ && pick() == &self) { // (preempt_ is no sign: share_cores raises it)
      const auto from = Clock::now();
      wake_timekeeper_.wait_until(lock, std::min(check_at_, from + 4 * (from - self.spun_since)),
                                  [&] { return poked_.load() || stopped_.load(); });
      idle_ += Clock::now() - from; // no game code ran: the load reported says so
    }
    self.spun_since = Clock::now();
  }
  // fibers, real time: the timekeeper cannot look while this fiber has its thread; it looks itself
  if (fibers_ && !virtual_ && (poked_.exchange(false) || Clock::now() >= check_at_)) {
    pass();
    look_ahead();
    if (pick() != &self) preempt_ = true;
  }
  if (!preempt_) return;
  Thread* next = pick();
  if (next != &self) return reschedule(self, lock);
  // still the most urgent (the one that asked went back to waiting, or the flag was raised while this thread was
  // between two states): it keeps the core, as on the console. Handing it to an equal or lower one here cut SM3DL
  // in the middle of adding to a list of its own on the Thor (the list closed on itself: a frozen game, 0x1FB11C).
  // Starvation relief, CTRN_STARVING_RELIEF=1, for diagnosis only, as in the timekeeper
  static const bool relief = std::getenv("CTRN_STARVING_RELIEF") != nullptr;
  if (!relief) {
    preempt_ = false;
    return;
  }
  Thread* other = nullptr;
  for (auto& t : threads_)
    if (t.get() != &self && t->state == Thread::State::Ready && (!other || t->priority < other->priority))
      other = t.get();
  if (!other) {
    preempt_ = false;
    return;
  }
  self.state = Thread::State::Ready;
  hand_to(other);
  wait_for_core(self, lock);
  self.ctx.exclusive = 0;
  self.running_since = Clock::now();
}

// fixed step: a thread ran a whole slice without blocking (a loop polling memory: ALBW's 0x504fc8, Pokémon X's
// module at 0x6a5000). On the console time went on meanwhile, deadlines passed and interrupts came: the slice's
// time is charged; once it reaches where the host waits (its next audio block or frame), the thread keeps the core
// and waits while the host takes its turn, as an interrupt would; then a higher priority that woke takes the core.
// Every decision falls on a count of instructions: the same run, the same game. Lower priorities still never run
void Kernel::spend_slice(Thread& self, std::unique_lock<std::mutex>& lock) {
  if (!still_for(self)) vt_ns_ += cycles_ns(self.grant);
  // a save state's freeze (freeze_ready): the thread lets the core go, as when the host's target moves on
  while (vt_ns_ >= target_ns_ && !stopped_ && !(freeze_ && freeze_ready())) {
    holding_ = true;
    reached_.notify_all();
    wake_timekeeper_.wait(lock); // advance_to moves target_ns_ on
  }
  holding_ = false;
  self.stopped_in = 2;
  reschedule(self, lock);
  self.stopped_in = 0;
  fit_slice(self);
}

// fixed step, with the core: the thread's next slice ends no later than the console would have interrupted it: when
// the host takes its turn (the refresh, an audio block) or a thread of higher priority wakes by its deadline. Whole
// slices held them up to 3.9 ms late each time: Mario Tennis Open's prio-63 delay loop (0x10713C) let it draw 12
// pictures in 60 frames
void Kernel::fit_slice(Thread& self) {
  uint64_t until = target_ns_;
  for (auto& t : threads_)
    if (t->priority < self.priority && t->wake_at != Clock::time_point::max() &&
        (t->state == Thread::State::Sleeping || t->state == Thread::State::WaitSync || t->state == Thread::State::WaitArbiter))
      until = std::min(until, static_cast<uint64_t>(std::max<int64_t>(
                                  0, std::chrono::duration_cast<std::chrono::nanoseconds>(t->wake_at - start_).count())));
  if (timer_due() != Clock::time_point::max()) // a timer may wake a more urgent thread
    until = std::min(until, static_cast<uint64_t>(std::max<int64_t>(
                                0, std::chrono::duration_cast<std::chrono::nanoseconds>(timer_due() - start_).count())));
  const uint64_t cycles = until > vt_ns_ ? (until - vt_ns_) * kTicksPerSecond / 1000000000ull : 0;
  self.grant = static_cast<int32_t>(std::clamp<uint64_t>(cycles, kBudget / 256, kBudget));
}

void Kernel::set_time_still(const Thread* drawing, Thread& self) {
  if (virtual_ && drawing != time_still_) {
    const int32_t left = std::clamp<int32_t>(self.ctx.budget, 0, self.grant);
    if (!still_for(self)) vt_ns_ += cycles_ns(self.grant - left);
    self.grant = left; // the slice ends where it did: what is left of it is charged from here
  }
  time_still_ = drawing, still_sleeps_ = 0;
}

void Kernel::end_thread(Thread& thread) {
  thread.state = Thread::State::Dead;
  thread.waiting.clear();
  if (thread.core == 1) --core1_threads_;
  free_tls_.push_back(thread.tls_slot);
  // what it held goes free (Zakuro force-releases its mutexes)
  for (auto& [handle, object] : handles_)
    if (object->kind == Object::Kind::Mutex) {
      auto& m = static_cast<Mutex&>(*object);
      if (m.owner == &thread) m.owner = nullptr, m.count = 0;
    }
  if (running_ == &thread) {
    pass();
    hand_to(pick());
  }
  if (std::all_of(threads_.begin(), threads_.end(), [](auto& t) { return t->state == Thread::State::Dead; }))
    stop("every thread has ended");
}

void Kernel::signal(Event& event, bool by_game) {
  if (event.reset == 2) { // pulse: only those waiting now see it
    const bool waited = std::any_of(threads_.begin(), threads_.end(), [&](auto& t) {
      return t->state == Thread::State::WaitSync &&
             std::any_of(t->waiting.begin(), t->waiting.end(), [&](auto& o) { return o.get() == &event; });
    });
    if (!waited) return;
    pulsed_.push_back(&event);
  }
  event.signaled = true;
  // by a game thread: its reschedule hands the core over; with a game thread running in fixed step, the
  // timekeeper has nothing to do until none can
  if (!by_game) poked_ = true;
  if (!by_game && !(virtual_ && running_)) wake_timekeeper_.notify_one();
}

// CTRN_WAIT_STATS=seconds: each millisecond, every game thread's state and what it waits for (the objects, the call
// site), a share of the time per thread each period: where a game that draws slowly while the host idles waits
void Kernel::sample_waits(double period) {
  static const char* kinds[] = {"thread", "event", "mutex", "semaphore", "timer", "arbiter", "shared", "session", "port", "process", "limit"};
  std::map<std::string, uint64_t> counts;
  uint64_t samples = 0;
  auto report_at = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(period));
  while (!stopped_) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    {
      auto lock = this->lock();
      for (const auto& t : threads_) {
        if (t->state == Thread::State::Dead) continue;
        char head[64];
        std::snprintf(head, sizeof head, "thread %2u prio %2d ", t->id, t->priority);
        std::string key = head;
        switch (t->state) {
        case Thread::State::Running: {
          char at[24];
          std::snprintf(at, sizeof at, "running at %08x", t->last_pc); // the last dispatch: where a loop that never waits is
          key += at;
          break;
        }
        case Thread::State::Ready: key += "ready (waits for the core)"; break;
        case Thread::State::Sleeping: key += "sleeping"; break;
        case Thread::State::WaitArbiter: key += "arbiter"; break;
        case Thread::State::WaitSync:
          key += "waits";
          for (const auto& o : t->waiting) {
            key += std::string(" ") + (t->wait_all ? "&" : "|") + kinds[static_cast<int>(o->kind)];
            if (o->kind == Object::Kind::Session || o->kind == Object::Kind::Port)
              key += ":" + static_cast<const Session&>(*o).name;
          }
          break;
        default: break;
        }
        if (t->state != Thread::State::Running && t->state != Thread::State::Ready) {
          char site[24];
          std::snprintf(site, sizeof site, " from %08x", t->ctx.r[14]);
          key += site;
        }
        ++counts[key];
      }
      ++samples;
    }
    if (Clock::now() < report_at) continue;
    std::vector<std::pair<uint64_t, std::string>> lines;
    for (auto& [k, n] : counts) lines.emplace_back(n, k);
    std::sort(lines.begin(), lines.end(), [](auto& a, auto& b) { return a.second < b.second || (a.second == b.second && a.first > b.first); });
    std::printf("[waits] %llu samples:\n", static_cast<unsigned long long>(samples));
    for (auto& [n, k] : lines)
      if (n * 100 >= samples) std::printf("[waits]   %5.1f %%  %s\n", 100.0 * n / samples, k.c_str());
    std::fflush(stdout);
    counts.clear(), samples = 0;
    report_at = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(period));
  }
}

void Kernel::start() {
  if (const char* e = std::getenv("CTRN_WAIT_STATS"))
    std::thread([this, period = std::max(0.05, std::atof(e))] { sample_waits(period); }).detach();
  keeper_ = std::thread([this] { timekeeper(); });
  if (fibers_) return; // the timekeeper's first look hands the core over
  auto lock = this->lock();
  pass();
  hand_to(pick());
}

void Kernel::nudge() {
  if (fibers_ || virtual_) return wake(); // the timekeeper's thread runs the fibers; fixed step: its own order
  pass();
  if (!running_) hand_to(pick());
  else if (pick() != running_) preempt_ = true;
}

void Kernel::wake() {
  poked_ = true;
  wake_timekeeper_.notify_one();
}

std::string Kernel::wait() {
  {
    auto lock = this->lock();
    finished_.wait(lock, [&] { return stopped_.load(); });
    for (auto& t : threads_) t->baton.notify_all(); // let the game threads see the stop
  }
  wake_timekeeper_.notify_all();
  if (keeper_.joinable()) keeper_.join();
  return why_;
}

// ---- the system calls

void Kernel::svc(Thread& self, uint32_t number) {
  if (number < 0xF0) self.spins = 0; // a call of the game's: no loop turning by itself (give_way's rest)
  Context& c = self.ctx;
  uint32_t* r = c.r;
  // the svc under way, until it returns: a thread saved inside a wait (0x22, 0x24, 0x25) is owed its results
  self.last_svc = number;
  struct Done {
    Thread& t;
    ~Done() { t.last_svc = 0; }
  } done{self};
  if (number == 0xF0) { // the launcher's natives: the host's own work, no kernel state (they lock their own)
    // the engine mode's question (50), which an override of the game's frame asks first, its r15 its own entry and
    // nothing of the game's changed yet: while a save state waits, the thread stops here, a place it can start again
    // from (the override run anew from its entry); the frame of hand-written code under it does not count
    if (r[12] == 50 && freeze_.load(std::memory_order_relaxed) == 2 && hand_end_) {
      auto lock = this->lock();
      self.restartable = true;
      note_stop(self);
      self.on_hand_code = hand_code_on_stack(self);
      if (freeze_ready()) reschedule(self, lock);
      self.restartable = false;
    }
    const bool taken = natives_ && natives_(self, r[12]);
    if (!taken) r[12] = 0;
    return;
  }
  if (number == 0xF2) { // CTRN_FORCE_ARGS (ctrn.py): r12 the game's value, made CTRN_FORCE_<function>'s (hex) when
    // set, and when CTRN_FORCE_<function>_BELOW is unset or above the game's (its levels, not its menus)
    char name[48];
    std::snprintf(name, sizeof name, "CTRN_FORCE_%08X", r[15]);
    if (const char* value = std::getenv(name)) {
      std::strcat(name, "_BELOW");
      const char* below = std::getenv(name);
      if (!below || r[12] < std::strtoul(below, nullptr, 16)) r[12] = static_cast<uint32_t>(std::strtoul(value, nullptr, 16));
    }
    return;
  }
  if (number == 0xF1) { // CTRN_TRACE_FUNCS (ctrn.py): a traced function returned; r15 is it, r3 its result, r4 its caller
    static const bool all = std::getenv("CTRN_TRACE_ALL") != nullptr;
    if (all || r[3] == 0)
      std::printf("[trace] %08x(%08x, %08x, %08x) -> %08x, from %08x\n", r[15], r[0], r[1], r[2], r[3], r[4]),
          std::fflush(stdout); // a crash may follow
    return;
  }
  if (number == 0xFE) { // not a console svc: an override's nested call came back past frames a slice's end took away.
    // The run loop gives such a return a new slice, uncharged (the code comes back to it); so does the nested call
    // now. Charged instead, Mario Kart 7's race loading took 0.5 s longer at 144 than with the mode off
    c.budget = self.grant;
    return;
  }
  test_stall();
  auto lock = this->lock();
  // counted for CTRN_SVC_STATS's report only: a map lookup at each call is the host's own cost, millions a second
  // under a thread that yields in a loop (Paper Mario: Sticker Star's idle thread)
  static const bool stats = std::getenv("CTRN_SVC_STATS") != nullptr;
  if (stats) ++svc_sites_[{number, r[14]}];
  // the game's time moves on as it works; the host's natives (0xF0) cost it nothing: with or without them, the same run
  // (0xFF, a slice's end in an override's nested call, is the run loop's give_way: no svc either)
  if (virtual_ && number != 0xF0 && number != 0xFF && !still_for(self)) vt_ns_ += kSvcNanoseconds;
  auto signed64 = [](uint32_t low, uint32_t high) { return static_cast<int64_t>(uint64_t{high} << 32 | low); };
  // a state change: whoever should run now runs (only higher priority preempts)
  auto yield = [&] { reschedule(self, lock); };
  // the svc table as kernel code left it: a svc whose word holds another's handler runs that one (CTGP-7's launcher
  // points its debug svcs at GetCurrentProcessorNumber's)
  if (svc_table_ && number < kSvcCount) {
    const uint32_t handler = memory_.read32(svc_table_ + number * 4), index = (handler - kSvcHandlers) / 4;
    if (handler != kSvcHandlers + number * 4 && handler >= kSvcHandlers && index < kSvcCount && !(handler & 3)) number = index;
  }

  switch (number) {
  case 0x01: { // ControlMemory(op, addr0, addr1, size, perm) -> address
    const uint32_t op = r[0] & 0xFF, addr0 = r[1], addr1 = r[2], size = r[3];
    const bool linear = r[0] & 0x10000;
    // CTRN_LOG_MEMORY=1: each request, to see a game's heaps take shape
    static const bool log_memory = std::getenv("CTRN_LOG_MEMORY") != nullptr;
    if (log_memory)
      std::printf("[kernel] ControlMemory op %x%s %08x %08x size %x (from %08x)\n", op, linear ? " linear" : "", addr0, addr1,
                  size, r[14]);
    if (size & 0xFFF) {
      r[0] = kMisalignedSize;
      break;
    }
    if (op == 3 && linear) {
      const uint32_t physical = allocate(kApplication, size, false);
      if (!physical) {
        std::printf("[kernel] ControlMemory: no %x contiguous bytes left for the linear heap\n", size);
        r[0] = kOutOfMemory;
        break;
      }
      const uint32_t address = linear_base_ + (physical - Memory::kFcram);
      memory_.map(address, physical, size, true);
      // an older game: the same pages where the kernel 8.0 on maps them, too
      if (linear_base_ != kLinearNew) memory_.map(kLinearNew + (physical - Memory::kFcram), physical, size, true);
      r[0] = kOk, r[1] = address;
    } else if (op == 3) {
      // the heap: physically contiguous from the top, not zeroed (as Zakuro)
      const uint32_t base = addr0 ? addr0 : heap_top_, physical = allocate(kApplication, size, true);
      if (!physical) {
        std::printf("[kernel] ControlMemory: no %x bytes left for the heap\n", size); // the game may go on without
        r[0] = kOutOfMemory;
        break;
      }
      memory_.map(base, physical, size, true);
      heap_top_ = std::max(heap_top_, base + size);
      r[0] = kOk, r[1] = base;
    } else if (op == 1) { // free
      for (uint32_t a = addr0; a < addr0 + size; a += 0x1000) {
        const uint32_t physical = memory_.to_physical(a);
        for (auto& region : regions_)
          if (physical >= region.base && physical < region.base + region.size)
            region.used[(physical - region.base) / 0x1000] = false;
      }
      memory_.unmap(addr0, size);
      if (linear_base_ != kLinearNew && addr0 >= linear_base_ && addr0 - linear_base_ < Memory::fcram_size) memory_.unmap(kLinearNew + (addr0 - linear_base_), size);
      r[0] = kOk, r[1] = addr0;
    } else if (op == 4) { // map: alias addr1 at addr0
      const uint32_t physical = memory_.to_physical(addr1);
      if (!physical) {
        r[0] = kInvalidAddress;
        break;
      }
      memory_.map(addr0, physical, size, true);
      r[0] = kOk, r[1] = addr0;
    } else if (op == 5) {
      memory_.unmap(addr0, size);
      r[0] = kOk, r[1] = addr0;
    } else if (op == 6 || op == 2) {
      r[0] = kOk;
    } else {
      r[0] = kInvalidEnum;
    }
    break;
  }
  case 0x7D: // QueryProcessMemory(_, _, process, address): the game's process is the one here (CTGP-7's plugin)
    r[2] = r[3];
    [[fallthrough]];
  case 0x02: { // QueryMemory(_, _, address) -> base, size, permission, state, page flags
    // what the console says of the block of pages around address that share a kind: the game's code
    // (text RX, read-only data R, data and bss RW, all "Code"), the linear heap ("Continuous", 7), the
    // main stack ("Locked", 11), other mapped memory ("Private", 5), nothing mapped ("Free", 0)
    auto kind = [&](uint32_t page) -> uint32_t { // permission | state << 8
      const uint32_t a = page << 12;
      if (!memory_.read_pages()[page]) return 0;
      if (a >= code_.text && a < code_.end) return (a < code_.text_end ? 5 : a < code_.ro_end ? 1 : 3) | 4 << 8;
      const uint32_t permission = memory_.write_pages()[page] ? 3 : 1;
      if (a >= linear_base_ && a < linear_base_ + Memory::fcram_size) return permission | 7 << 8;
      if (a >= 0x0E000000 && a < 0x10000000) return permission | 11 << 8;
      return permission | 5 << 8;
    };
    const uint32_t page = r[2] >> 12, at = kind(page);
    uint32_t first = page, last = page;
    while (first > 0 && kind(first - 1) == at) --first;
    while (last < 0xFFFFF && kind(last + 1) == at) ++last;
    r[0] = kOk, r[1] = first << 12, r[2] = (last - first + 1) << 12, r[3] = at & 0xFF, r[4] = at >> 8, r[5] = 0;
    break;
  }
  case 0x03: stop(exit_note.empty() ? "the game exited" : exit_note); break;
  case 0x08: { // CreateThread(priority, entry, argument, stack, processor) -> handle
    // the system core (1) as asked; the default (-2) is the application's; shortcut: any core (-1) and the New 3DS's
    // cores (2, 3) on the application's, upgrade when a game counts on them
    if (std::getenv("CTRN_LOG_THREADS"))
      fprintf(stderr, "[kernel] thread entry %08x prio %d arg %08x stack top %08x core %d, created from %08x by a prio %d thread\n",
              r[1], int(r[0]), r[2], r[3], int(r[4]), r[14], self.priority);
    auto thread = create_thread(r[1], r[3], r[2], static_cast<int>(r[0]));
    if (r[4] == 1) thread->core = 1, ++core1_threads_;
    r[0] = kOk, r[1] = add_handle(thread);
    yield();
    break;
  }
  case 0x09: // ExitThread
    end_thread(self);
    c.exit = EXIT_UNWIND;
    return;
  case 0x0A: { // SleepThread(ns as s64): none or less than none, a yield (a deadline the game computed, passed)
    const int64_t ns = signed64(r[0], r[1]);
    r[0] = kOk;
    // an image added between two steps (set_time_still): the console never slept it. Pokémon Y's title (DllTitle
    // 0x6B6680) sleeps 0.5 ms each image drawn for its loading thread: time and that thread's work moved on. Only the
    // drawing thread: a more urgent one sleeping out its period (the sound thread) would go round again at once
    // In real time, 64 at most an image: past that the thread waits for another one's work (Fire Emblem: Awakening's
    // 0x221174 sleeps in a loop for its prio 49 thread at the title; never slept, the game stopped there for good, 1 run
    // in 3), slept. In fixed step too, time moving again for the rest of the image: standing still, the sleep never ended
    // (DKCR 3D), and left out, the other thread never ran (Fire Emblem Fates' 0x10C33C, a file read waited for in a draw)
    if (time_still_ == &self) {
      if (++still_sleeps_ <= 64) break;
      if (virtual_) set_time_still(nullptr, self);
    }
    if (ns <= 0) {
      // real time: a yield is where a thread woken meanwhile (its deadline passed, the host signaled) takes the core,
      // as on the console. Without this look, a thread yielding in a loop with nobody else ready (Paper Mario: Sticker
      // Star's prio 63 idle thread, millions of times a second) kept the core up to its budget's end, ~10 ms of calls
      if (!virtual_) pass();
      const bool others = std::any_of(threads_.begin(), threads_.end(), [&](auto& t) {
        return t.get() != &self && (t->state == Thread::State::Ready || t->state == Thread::State::Running);
      });
      // fixed step: nothing else moves time or the host's frame while a thread runs; a yield polling
      // for them (OoT3D's 0x31ba84) would spin forever, so it waits its yield as when others are ready
      if (!others && !virtual_) {
        // the idle priority yielding in a loop with nobody else ready (Sticker Star's): every 64 yields it rests four
        // times as long as they took, as give_way's loop with no call does (CTRN_IDLE_SPINS=1: no rest)
        static const bool rests = std::getenv("CTRN_IDLE_SPINS") == nullptr;
        if (rests && fibers_ && self.priority == 0x3F && ++self.yields % 64 == 0 && !poked_) {
          look_ahead();
          const auto from = Clock::now();
          wake_timekeeper_.wait_until(lock, std::min(check_at_, from + 4 * (from - self.spun_since)),
                                      [&] { return poked_.load() || stopped_.load(); });
          idle_ += Clock::now() - from;
          self.spun_since = Clock::now();
        }
        break;
      }
      self.yields = 0, self.spun_since = Clock::now();
      self.wake_at = now() + kYield;
      static const bool yields = std::getenv("CTRN_LOG_SLEEPS") != nullptr; // a yield that lasted over 1 ms
      if (yields) {
        const auto asked = std::chrono::steady_clock::now();
        self.state = Thread::State::Sleeping;
        block(self, lock);
        const double lasted = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - asked).count();
        if (lasted > 1) std::fprintf(stderr, "[yield] thread %u from %08x, lasted %.3f ms%c", self.id, self.ctx.r[14], lasted, 10);
        break;
      }
    } else {
      self.wake_at = after_ns(now(), static_cast<uint64_t>(ns));
      // CTRN_LOG_SLEEPS: a game's own pauses of 20 ms or more; =<microseconds>: those of that length or more, and
      // how long each really lasted (the host's timer against the console's)
      static const char* sleeps = std::getenv("CTRN_LOG_SLEEPS");
      static const int64_t from_ns = sleeps ? (std::atoll(sleeps) > 1 ? std::atoll(sleeps) * 1000 : 20000000) : -1;
      if (from_ns >= 0 && ns >= from_ns) {
        const auto asked = std::chrono::steady_clock::now();
        self.state = Thread::State::Sleeping;
        block(self, lock);
        const double lasted = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - asked).count();
        std::fprintf(stderr, "[sleep] thread %u %.3f ms from %08x, lasted %.3f ms%c", self.id, ns / 1e6, self.ctx.r[14], lasted, 10);
        break;
      }
    }
    self.state = Thread::State::Sleeping;
    block(self, lock);
    break;
  }
  case 0x0B: { // GetThreadPriority(_, handle)
    auto o = resolve(r[1]);
    if (!o || o->kind != Object::Kind::Thread) {
      r[0] = kInvalidHandle;
      break;
    }
    r[0] = kOk, r[1] = static_cast<uint32_t>(static_cast<Thread&>(*o).priority);
    break;
  }
  case 0x0C: { // SetThreadPriority(handle, priority)
    auto o = resolve(r[0]);
    if (!o || o->kind != Object::Kind::Thread) {
      r[0] = kInvalidHandle;
      break;
    }
    static_cast<Thread&>(*o).priority = std::clamp(static_cast<int>(r[1]), 0, 0x3F);
    r[0] = kOk;
    yield();
    break;
  }
  case 0x13: { // CreateMutex(_, locked) -> handle
    auto m = std::make_shared<Mutex>();
    if (r[1]) m->owner = &self, m->count = 1;
    r[0] = kOk, r[1] = add_handle(m);
    break;
  }
  case 0x14: { // ReleaseMutex(handle); no owner check, as Zakuro
    auto o = resolve(r[0]);
    if (!o || o->kind != Object::Kind::Mutex) {
      r[0] = kInvalidHandle;
      break;
    }
    auto& m = static_cast<Mutex&>(*o);
    if (m.count) --m.count;
    if (!m.count) m.owner = nullptr;
    r[0] = kOk;
    yield();
    break;
  }
  case 0x15: { // CreateSemaphore(_, initial, max) -> handle
    auto s = std::make_shared<Semaphore>();
    s->count = static_cast<int32_t>(r[1]), s->max = static_cast<int32_t>(r[2]);
    r[0] = kOk, r[1] = add_handle(s);
    break;
  }
  case 0x16: { // ReleaseSemaphore(_, handle, count) -> previous
    auto o = resolve(r[1]);
    if (!o || o->kind != Object::Kind::Semaphore) {
      r[0] = kInvalidHandle;
      break;
    }
    auto& s = static_cast<Semaphore&>(*o);
    const int32_t previous = s.count;
    s.count = std::min(s.max, s.count + static_cast<int32_t>(r[2]));
    r[0] = kOk, r[1] = static_cast<uint32_t>(previous);
    yield();
    break;
  }
  case 0x17: { // CreateEvent(_, reset) -> handle
    auto e = std::make_shared<Event>();
    e->reset = r[1] == 1 ? 1 : r[1] == 2 ? 2 : 0;
    r[0] = kOk, r[1] = add_handle(e);
    break;
  }
  case 0x18: { // SignalEvent(handle)
    auto o = resolve(r[0]);
    if (!o) {
      r[0] = kInvalidHandle;
      break;
    }
    if (o->kind == Object::Kind::Event) signal(static_cast<Event&>(*o), true);
    r[0] = kOk;
    yield();
    break;
  }
  case 0x19: { // ClearEvent(handle)
    auto o = resolve(r[0]);
    if (!o) {
      r[0] = kInvalidHandle;
      break;
    }
    if (o->kind == Object::Kind::Event) static_cast<Event&>(*o).signaled = false;
    r[0] = kOk;
    break;
  }
  case 0x1A: { // CreateTimer(_, reset) -> handle
    auto t = std::make_shared<Timer>();
    t->reset = r[1] == 1 ? 1 : r[1] == 2 ? 2 : 0;
    r[0] = kOk, r[1] = add_handle(t);
    break;
  }
  case 0x1B:   // SetTimer(handle, interval low, initial low, initial high; r4 interval high), in ns
  case 0x1C:   // CancelTimer(handle)
  case 0x1D: { // ClearTimer(handle)
    auto o = resolve(r[0]);
    if (!o || o->kind != Object::Kind::Timer) {
      r[0] = kInvalidHandle;
      break;
    }
    auto t = std::static_pointer_cast<Timer>(o);
    if (number == 0x1B) {
      const int64_t initial = static_cast<int64_t>(r[2] | uint64_t(r[3]) << 32);
      const int64_t interval = static_cast<int64_t>(r[1] | uint64_t(r[4]) << 32);
      t->at = after_ns(now(), static_cast<uint64_t>(std::max<int64_t>(initial, 0)));
      t->interval = std::chrono::nanoseconds(std::max<int64_t>(interval, 0));
      if (std::none_of(timers_.begin(), timers_.end(), [&](auto& w) { return w.lock() == t; })) timers_.push_back(t);
      check_at_ = std::min(check_at_, t->at);
      if (!virtual_ && t->at < keeper_until_) wake_timekeeper_.notify_one();
    } else if (number == 0x1C) {
      t->at = Clock::time_point::max();
    } else {
      t->signaled = false;
    }
    r[0] = kOk;
    break;
  }
  case 0x1E: { // CreateMemoryBlock(other perm, addr, size, own perm) -> handle
    auto block = std::make_shared<SharedMemory>();
    block->size = r[2];
    if (r[1] == 0) {
      block->physical = allocate(kBase, r[2], false);
      if (!block->physical) {
        r[0] = kOutOfMemory;
        break;
      }
      std::memset(memory_.physical(block->physical, r[2]), 0, r[2]);
    } else {
      block->physical = memory_.to_physical(r[1]);
      block->own_address = r[1];
      if (!block->physical) {
        r[0] = kInvalidAddress;
        break;
      }
    }
    r[0] = kOk, r[1] = add_handle(block);
    break;
  }
  case 0x1F: { // MapMemoryBlock(handle, addr, perm)
    auto o = resolve(r[0]);
    if (!o || o->kind != Object::Kind::SharedMemory) {
      r[0] = kInvalidHandle;
      break;
    }
    auto& block = static_cast<SharedMemory&>(*o);
    uint32_t address = r[1] ? r[1] : block.own_address;
    if (!address) // the first free fit from 0x10000000
      for (uint32_t a = 0x10000000; a < 0x14000000 && !address; a += 0x1000) {
        bool free = true;
        for (uint32_t p = 0; p < block.size && free; p += 0x1000) free = !memory_.host(a + p);
        if (free) address = a;
      }
    memory_.map(address, block.physical, (block.size + 0xFFF) & ~0xFFFu, true);
    block.mapped_at = address;
    r[0] = kOk;
    break;
  }
  case 0x20: { // UnmapMemoryBlock(handle, addr): always succeeds, as Zakuro
    auto o = resolve(r[0]);
    if (o && o->kind == Object::Kind::SharedMemory)
      memory_.unmap(r[1], (static_cast<SharedMemory&>(*o).size + 0xFFF) & ~0xFFFu);
    r[0] = kOk;
    break;
  }
  case 0x21: // CreateAddressArbiter -> handle
    r[0] = kOk, r[1] = add_handle(std::make_shared<Arbiter>());
    break;
  case 0x22: { // ArbitrateAddress(handle, address, type, value, timeout low, timeout high)
    const uint32_t address = r[1], type = r[2];
    const int32_t value = static_cast<int32_t>(r[3]);
    const int64_t timeout = signed64(r[4], r[5]);
    if (type > 4) {
      r[0] = kInvalidEnum;
      break;
    }
    auto o = resolve(r[0]);
    if (!o) {
      r[0] = kInvalidHandle;
      break;
    }
    auto* arbiter = o->kind == Object::Kind::Arbiter ? static_cast<Arbiter*>(o.get()) : nullptr;
    if (type == 0) { // signal: up to value waiters (all when negative), first come first woken
      int woken = 0;
      if (arbiter)
        for (auto it = arbiter->waiting.begin(); it != arbiter->waiting.end() && (value < 0 || woken < value);) {
          Thread* t = it->first;
          // a thread waits here while its own wait is on this arbiter and address: a stale place (its wait timed out,
          // it waits elsewhere now) woken in place of the waiter here left that one asleep for good
          const bool here = t->state == Thread::State::WaitArbiter && !t->waiting.empty() &&
                            t->waiting[0].get() == arbiter && t->arbiter_address == it->second;
          if (here && it->second == address) {
            t->state = Thread::State::Ready, t->result0 = kOk;
            t->waiting.clear();
            ++woken;
          }
          if (it->second == address || !here) it = arbiter->waiting.erase(it);
          else ++it;
        }
      r[0] = kOk;
      yield();
      break;
    }
    const int32_t current = static_cast<int32_t>(memory_.read32(address));
    if (current >= value) {
      r[0] = kOk;
      break;
    }
    if (type == 2 || type == 4) memory_.write32(address, static_cast<uint32_t>(current - 1));
    if (arbiter) arbiter->waiting.emplace_back(&self, address), self.waiting = {o};
    self.arbiter_address = address;
    self.wake_at = (type == 3 || type == 4) && timeout >= 0 ? after_ns(now(), static_cast<uint64_t>(timeout))
                                                             : Clock::time_point::max();
    self.state = Thread::State::WaitArbiter;
    block(self, lock);
    r[0] = self.result0;
    break;
  }
  case 0x23: // CloseHandle: always succeeds, as Zakuro
    handles_.erase(r[0]);
    r[0] = kOk;
    break;
  case 0x24: // WaitSynchronization1(handle, _, timeout low, timeout high)
  case 0x25: { // WaitSynchronizationN(timeout low, handles, count, all, timeout high) -> index
    std::vector<std::shared_ptr<Object>> objects;
    int64_t timeout;
    bool all = false;
    if (number == 0x24) {
      auto o = resolve(r[0]);
      if (!o) {
        r[0] = kInvalidHandle;
        break;
      }
      objects.push_back(o);
      timeout = signed64(r[2], r[3]);
    } else {
      for (uint32_t i = 0; i < r[2]; ++i) {
        auto o = resolve(memory_.read32(r[1] + i * 4));
        if (!o) break;
        objects.push_back(o);
      }
      if (objects.size() != r[2]) {
        r[0] = kInvalidHandle;
        break;
      }
      all = r[3] != 0;
      timeout = signed64(r[0], r[4]);
    }
    // already satisfied: no wait
    if (all ? std::all_of(objects.begin(), objects.end(), [&](auto& o) { return signaled(*o, self); }) : false) {
      for (auto& o : objects) acquire(*o, self);
      r[0] = kOk, r[1] = 0;
      break;
    }
    if (!all) {
      bool done = false;
      for (size_t i = 0; i < objects.size() && !done; ++i)
        if (signaled(*objects[i], self)) {
          acquire(*objects[i], self);
          r[0] = kOk, r[1] = static_cast<uint32_t>(i);
          done = true;
        }
      if (done) break;
    }
    if (timeout == 0) {
      r[0] = kTimeout;
      break;
    }
    self.waiting = std::move(objects);
    self.wait_all = all;
    self.wake_at = timeout < 0 ? Clock::time_point::max() : after_ns(now(), static_cast<uint64_t>(timeout));
    self.state = Thread::State::WaitSync;
    block(self, lock);
    r[0] = self.result0;
    if (number == 0x25 && self.result0 == kOk) r[1] = self.result1;
    break;
  }
  case 0x27: { // DuplicateHandle(_, handle) -> handle
    auto o = resolve(r[1]);
    if (!o) {
      r[0] = kInvalidHandle;
      break;
    }
    r[0] = kOk, r[1] = add_handle(o);
    break;
  }
  case 0x28: { // GetSystemTick -> ticks
    const uint64_t t = ticks();
    r[0] = static_cast<uint32_t>(t), r[1] = static_cast<uint32_t>(t >> 32);
    // a game waiting by reading the clock in a loop (Pokémon Super Mystery Dungeon: 17 ms a step) is where a more
    // urgent thread takes the core on the console; with fibers nobody else looks while this one runs, and the loop
    // did not reach a budget exit: the refresh was not counted during it, a step in three one refresh short
    static const bool tick_yield = std::getenv("CTRN_NO_TICK_YIELD") == nullptr; // CTRN_NO_TICK_YIELD=1: not, for diagnosis
    if (tick_yield && fibers_ && !virtual_ && (poked_ || Clock::now() >= check_at_)) give_way(self, lock);
    // fixed step: the same once the loop's time (its calls' cost) reaches the host's turn: the slice's instructions so far
    // charged, the refresh comes and its thread runs. Without it Gates to Infinity's 17 ms spin saw no refresh, its
    // present thought itself late one step in two: 40 steps a second instead of the console's 30
    if (tick_yield && virtual_ && !still_for(self)) {
      const int32_t left = std::clamp<int32_t>(c.budget, 0, self.grant);
      if (vt_ns_ + cycles_ns(self.grant - left) >= target_ns_) {
        self.grant -= left; // spend_slice charges what ran
        spend_slice(self, lock);
        c.budget = self.grant;
      }
    }
    break;
  }
  case 0x2D: { // ConnectToPort(_, name) -> handle
    char name[13] = {};
    memory_.read(r[1], name, 12);
    r[0] = kOk, r[1] = add_handle(std::make_shared<Session>(Object::Kind::Port, name));
    break;
  }
  case 0x32: { // SendSyncRequest(handle): the command buffer at TLS + 0x80
    auto o = resolve(r[0]);
    if (!o || (o->kind != Object::Kind::Session && o->kind != Object::Kind::Port)) {
      r[0] = kInvalidHandle;
      break;
    }
    uint32_t* command = reinterpret_cast<uint32_t*>(memory_.host(c.tls + 0x80));
    const std::string& service = static_cast<Session&>(*o).name;
    {
      char key[64];
      std::snprintf(key, sizeof key, "%s %04x from %08x", service.c_str(), command[0] >> 16, r[14]);
      if (stats) ++requests_[key];
      // CTRN_LOG_IPC=1: every request as it goes (what a game that stops was asking last)
      // (CTRN_LOG_IPC=all: GPU, DSP and file requests too)
      static const char* log_ipc = std::getenv("CTRN_LOG_IPC");
      if (log_ipc && (std::strcmp(log_ipc, "all") == 0 ||
                      (service != "gsp::Gpu" && service != "dsp::DSP" && service.rfind("FS", 0) != 0)))
        std::printf("[ipc] %s %08x %08x %08x %08x %08x (thread %u, lr %08x)\n", service.c_str(), command[0], command[1],
                    command[2], command[3], command[4], self.id, r[14]);
    }
    // the service reads the session's handle in r0 (a file session finds its file by it)
    if (!services_ || !services_(*this, self, service, command)) {
      char why[160];
      std::snprintf(why, sizeof why, "service %s: command %08x (%08x %08x %08x %08x) is not native yet", service.c_str(),
                    command[0], command[1], command[2], command[3], command[4]);
      stop(why);
      c.exit = EXIT_UNWIND;
      return;
    }
    r[0] = kOk;
    after_request(self, lock);
    break;
  }
  case 0x29: { // GetHandleInfo(_, handle, type) -> s64: 0 the process's creation (in ticks), 1 its references
    uint64_t value = 0;
    if (r[2] == 0) value = 0;        // the console counts from the process's start: this one started at tick 0
    else if (r[2] == 1) value = 1;   // the references to it, less the one asking
    else { r[0] = 0xD8E007EDu; break; } // a type not known: the console's "invalid enum value"
    r[0] = kOk, r[1] = static_cast<uint32_t>(value), r[2] = static_cast<uint32_t>(value >> 32);
    break;
  }
  case 0x2A: { // GetSystemInfo(_, type, param) -> s64
    uint64_t value = 0;
    if (r[1] == 0) { // the memory used in a region (param 0: all, 1 the application's, 2 the system's, 3 the base)
      for (int k = kApplication; k <= kBase; ++k)
        if (r[2] == 0 || r[2] == static_cast<uint32_t>(k + 1))
          for (bool used : regions_[k].used) value += used * 0x1000ull;
    } else if (r[1] == 0x10001) { // Luma's New 3DS information (clock rates, L2C): an old 3DS has none, its enum error
      r[0] = 0xF8C007F4, r[1] = 0, r[2] = 0;
      break;
    } else if (r[1] == 0x20000) { // Citra's own type (are we in Citra?): Luma's kernel answers 0 with result 1
      // CTRN_EMULATOR_ID=2: answered as Azahar does (its id for param 0, success), for what ships an emulator build
      // of its own (CTGP-7's dataCitra: its console build checks Luma's kernel and rosalina's code, which are not here)
      static const char* emulator = std::getenv("CTRN_EMULATOR_ID");
      if (!emulator) {
        r[0] = 1, r[1] = 0, r[2] = 0;
        break;
      }
      value = r[2] == 0 ? std::strtoul(emulator, nullptr, 0) : 0; // shortcut: its tick, speed and build names 0
    } else if (r[1] == 0x10000 && r[2] >= 0x400 && r[2] < 0x500) {
      // Luma3DS's launchedPath: the FIRM it booted from as UTF-16 (u16[81]), 8 bytes from offset param - 0x400; booted by
      // boot9strap from the SD card, "sdmc:/boot.firm"
      static const char path[] = "sdmc:/boot.firm";
      uint8_t launched[162] = {};
      for (size_t i = 0; i + 1 < sizeof path; ++i) launched[i * 2] = static_cast<uint8_t>(path[i]);
      const uint32_t offset = r[2] - 0x400;
      if (offset < sizeof launched) std::memcpy(&value, launched + offset, std::min<uint32_t>(8, sizeof launched - offset));
    } else if (r[1] == 0x10000 && (r[2] <= 1 || r[2] == 0x101 || (r[2] >= 0x200 && r[2] <= 0x203))) {
      // Luma3DS's own (CTGP-7 and its plugin loader need it): v13.3.2, a release build, on an old 3DS from the SD
      switch (r[2]) {
      case 0: system_module(0x21), value = luma_version_; break; // SYSTEM_VERSION(major, minor, build)
      case 0x101: value = 0x284; break;                      // rosalinaMenuCombo: Luma's own, L + Down + Select
      case 0x200: value = 1; break;                          // isRelease
      case 0x203: value = 1; break;                          // isSdMode
      case 1: system_module(0x21), value = luma_commit_; break;
      default: value = 0; break;                             // 0x201 isN3DS, 0x202 needToInitSd
      }
    } else {
      char why[80];
      std::snprintf(why, sizeof why, "svc 2a (GetSystemInfo) type %x param %x is not native yet", r[1], r[2]);
      stop(why);
      c.exit = EXIT_UNWIND;
      return;
    }
    r[0] = kOk, r[1] = static_cast<uint32_t>(value), r[2] = static_cast<uint32_t>(value >> 32);
    break;
  }
  case 0x2B: { // GetProcessInfo(_, process, type) -> s64
    uint64_t value;
    if (r[2] == 0x10000) { // Luma3DS's: the process's name, 8 bytes; a console's system modules on Luma 13 (rosalina last)
      static const char* const modules[0x22] = {"fs", "loader", "pm", "sm", "pxi", "ns", "ptm", "cfg", "gpio", "i2c",
          "mcu", "pdn", "spi", "ps", "ErrDisp", "hid", "codec", "dsp", "gsp", "am", "camera", "csnd", "friends", "http",
          "ir", "mic", "ndm", "news", "nim", "nwm", "ssl", "act", "menu", "rosalina"};
      auto o = resolve(r[1]);
      if (!o || o->kind != Object::Kind::Process) {
        r[0] = kInvalidHandle;
        break;
      }
      const uint32_t pid = static_cast<Simple&>(*o).pid;
      char name[8] = {};
      if (pid == 0x22) std::memcpy(name, name_, 8);
      else std::strncpy(name, modules[pid], 8);
      std::memcpy(&value, name, 8);
      r[0] = kOk, r[1] = static_cast<uint32_t>(value), r[2] = static_cast<uint32_t>(value >> 32);
      break;
    }
    // Luma3DS's, of the game's code set: title id, .text/.rodata/.data+.bss sizes, their addresses
    if (r[2] >= 0x10001 && r[2] <= 0x10007) {
      auto o = resolve(r[1]);
      if (!o || o->kind != Object::Kind::Process) {
        r[0] = 0xD8E007F7; // invalid handle
        break;
      }
      const uint32_t pid = static_cast<Simple&>(*o).pid;
      const SystemModule* module = system_module(pid);
      if (pid == 0x22 || module) {
        const Image& im = module ? module->image : image_;
        const uint32_t rw_pages = im.data_pages + ((im.bss_size + 0xFFF) >> 12);
        const uint64_t values[7] = {im.program_id, im.text_pages * 0x1000ull, im.ro_pages * 0x1000ull,
                                    rw_pages * 0x1000ull, im.text_address, im.ro_address, im.data_address};
        value = values[r[2] - 0x10001];
        r[0] = kOk, r[1] = static_cast<uint32_t>(value), r[2] = static_cast<uint32_t>(value >> 32);
        break;
      }
    }
    switch (r[2]) {
    case 0: case 2: { // the memory the process uses (2: its private memory, which is all of it here)
      uint64_t pages = 0;
      for (bool used : regions_[kApplication].used) pages += used;
      value = pages * 0x1000;
      break;
    }
    case 20: value = Memory::kFcram - linear_base_; break; // from a linear address to its physical one, as an offset
    case 21: value = linear_base_; break;                  // the linear heap's start
    case 22: value = linear_base_ + regions_[kApplication].size; break; // its end
    default: {
      char why[96];
      auto o = resolve(r[1]);
      std::snprintf(why, sizeof why, "svc 2b (GetProcessInfo) type %x of process %d is not native yet", r[2],
                    o && o->kind == Object::Kind::Process ? static_cast<int>(static_cast<Simple&>(*o).pid) : -1);
      stop(why);
      c.exit = EXIT_UNWIND;
      return;
    }
    }
    r[0] = kOk, r[1] = static_cast<uint32_t>(value), r[2] = static_cast<uint32_t>(value >> 32);
    break;
  }
  case 0xF0: { // not the console's: a native the launcher's overrides hand a library function to (r12: which one)
    // r12 back to 0: not taken (yet), the override runs the game's own function
    const bool taken = natives_ && natives_(self, r[12]);
    if (!taken) r[12] = 0;
    break;
  }
  case 0x65: { // GetProcessList(_, ids, max) -> count: a console's, its system modules (0 to 0x21) then the game (0x22)
    const uint32_t count = std::min<uint32_t>(0x23, r[2]);
    for (uint32_t i = 0; i < count; ++i) memory_.write32(r[1] + i * 4, i);
    r[0] = kOk, r[1] = count;
    break;
  }
  case 0x33: { // OpenProcess(_, pid) -> handle: the game's own, or a system module's of GetProcessList
    if (r[1] > 0x22) {
      r[0] = 0xD9001818; // not found
      break;
    }
    std::shared_ptr<Object> process = process_;
    if (r[1] != 0x22) {
      auto other = std::make_shared<Simple>(Object::Kind::Process);
      other->pid = r[1];
      process = other;
    }
    r[0] = kOk, r[1] = add_handle(process);
    break;
  }
  case 0xA0: { // Luma3DS's MapProcessMemoryEx(dst process, dst address, src process, src address, size)
    auto pid_of = [&](uint32_t h) -> int {
      auto o = resolve(h);
      return o && o->kind == Object::Kind::Process ? static_cast<int>(static_cast<Simple&>(*o).pid) : -1;
    };
    // Luma 13's call: r0 0xFFFFFFF2, the dst process in r6 (its flags in r5); older ones: the dst process in r0
    const uint32_t dst = r[0] == 0xFFFFFFF2u ? r[6] : r[0];
    if (pid_of(dst) < 0 || pid_of(r[2]) < 0) {
      r[0] = 0xD8E007F7; // not a process handle
      break;
    }
    // a system module's memory: none runs here, as on a console nothing is mapped where the launcher of CTGP-7 looks
    // (NTR CFW's place in the HOME Menu): the kernel's invalid address state
    if (pid_of(r[2]) != 0x22) {
      // a module whose code set is here (rosalina): its pages mapped at the address asked, writable (Luma's
      // MapProcessMemoryEx maps whole pages, the size cut down to them); anywhere else nothing is mapped
      const SystemModule* module = system_module(pid_of(r[2]));
      const uint32_t size = r[4] & ~0xFFFu, from = r[3] - (module ? module->image.text_address : 0);
      if (pid_of(dst) == 0x22 && module && !(r[3] & 0xFFF) && !(r[1] & 0xFFF) && size && from < module->span &&
          size <= module->span - from && !memory_.host(r[1])) {
        memory_.map(r[1], module->physical + from, size, true);
        r[0] = kOk;
        break;
      }
      r[0] = 0xE0A01BF5;
      break;
    }
    if (pid_of(dst) == 0x22) { // the game's own pages at a second address (CTGP-7's plugin), each where it is
      const uint32_t size = r[4] & ~0xFFFu;
      bool free = size && !(r[1] & 0xFFF) && !(r[3] & 0xFFF);
      for (uint32_t p = 0; p < size && free; p += 0x1000) free = memory_.to_physical(r[3] + p) && !memory_.host(r[1] + p);
      if (!free) {
        r[0] = 0xE0A01BF5;
        break;
      }
      for (uint32_t p = 0; p < size; p += 0x1000) memory_.map(r[1] + p, memory_.to_physical(r[3] + p), 0x1000, true);
      r[0] = kOk;
      break;
    }
    char why[160];
    std::snprintf(why, sizeof why, "svc a0 (MapProcessMemoryEx) dst pid %d at %08x, src pid %d at %08x, size %x: not native yet",
                  pid_of(dst), r[1], pid_of(r[2]), r[3], r[4]);
    stop(why);
    c.exit = EXIT_UNWIND;
    return;
  }
  case 0x52: case 0x53: case 0x54: // Invalidate, Store, FlushProcessDataCache: no caches between the code and memory here
    // Store and Flush (process, address, size): what the CPU wrote handed to the GPU, as GSP's FlushDataCache
    if (number != 0x52 && on_cache_flushed && r[2]) on_cache_flushed(r[1], r[2]);
    r[0] = kOk;
    break;
  case 0x2E: // SendSyncRequest1: a stub of the console's kernel, Luma leaves it (old Luma's GetCFWInfo, which CTGP-7's
    r[0] = 0xF8C007F4; // launcher still tries): not implemented
    break;
  case 0x80: { // Luma3DS's CustomBackdoor(function, a, b, c): function(a, b, c) in kernel mode, its result back
    // the host answering as an emulator (CTRN_EMULATOR_ID): as that one, which has none (Azahar: nothing done, the
    // registers as they were); a plugin's emulator build counts on it (CTGP-7's, its KProcess edits)
    if (static const bool emulator = std::getenv("CTRN_EMULATOR_ID") != nullptr; emulator) break;
    make_kernel_view();
    const Context saved = c;
    const uint32_t function = r[0];
    r[0] = saved.r[1], r[1] = saved.r[2], r[2] = saved.r[3];
    r[14] = kBackdoorMagic, r[15] = function & ~1u, c.thumb = function & 1;
    uint32_t last = function;
    while (!stopped_ && r[15] != kBackdoorMagic) {
      // a handler of the svc table called by that code (as CTGP-7's plugin does, through entries it copied): that
      // svc, its registers in and out, then back to lr
      if (r[15] - kSvcHandlers < kSvcCount * 4) {
        lock.unlock(); // svc takes it
        svc(self, (r[15] - kSvcHandlers) / 4);
        lock.lock();
        r[15] = r[14] & ~1u, c.thumb = r[14] & 1;
        continue;
      }
      Code code = module_.lookup(r[15] | (c.thumb ? 1u : 0u));
      if (!code && on_missing_code && on_missing_code(r[15] | (c.thumb ? 1u : 0u))) code = module_.lookup(r[15] | (c.thumb ? 1u : 0u));
      if (!code) {
        std::fprintf(stderr, "[kernel] kernel-mode code (CustomBackdoor of %08x) went to %08x from %08x, lr %08x\n",
                     function, r[15], last, r[14]);
        std::fprintf(stderr, "[kernel] r0-r12 %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x sp %08x\n",
                     r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11], r[12], r[13]);
        for (uint32_t i = 0; i < kSvcCount; ++i)
          if (memory_.read32(kSvcTable + i * 4) != kSvcHandlers + i * 4)
            std::fprintf(stderr, "[kernel] svc table %02x: %08x\n", i, memory_.read32(kSvcTable + i * 4));
        char why[64];
        std::snprintf(why, sizeof why, "no recompiled code at %08x", r[15]);
        stop(why);
        c.exit = EXIT_UNWIND;
        return;
      }
      c.exit = EXIT_NONE, c.budget = 1 << 30; // kernel code runs to its end, no thread switch
      last = r[15];
      code(&c);
    }
    const uint32_t result = r[0];
    c = saved;
    r[0] = result;
    break;
  }
  case 0xA1: // Luma3DS's UnmapProcessMemoryEx(process, address, size): what MapProcessMemoryEx mapped there
    memory_.unmap(r[1], r[2] & ~0xFFFu);
    r[0] = kOk;
    break;
  case 0xB3: // Luma3DS's ControlProcess(process, op, a, b): 5 stops or starts a process's threads, which the host runs
    if (r[1] == 5) { // the game's own (none of the console's modules run here)
      r[0] = kOk;
      break;
    }
    if (r[1] == 2) { // GET_ON_MEMORY_CHANGE_EVENT -> *a: a new handle to the process's one-shot event, signaled at the
      // return of a svc that mapped memory (the process is the game's, the only one here)
      if (!layout_event_) layout_event_ = std::make_shared<Event>(), layout_maps_ = memory_.maps();
      memory_.write32(r[2], add_handle(layout_event_));
      r[0] = kOk;
      break;
    }
    if (r[1] > 5) { // not one of Luma's (13.x has ops 0-5): its default, nothing done
      r[0] = 0xF8C007F4;
      break;
    }
    {
      char why[64];
      std::snprintf(why, sizeof why, "svc b3 (ControlProcess) op %u is not native yet", r[1]);
      stop(why);
      c.exit = EXIT_UNWIND;
      return;
    }
  case 0x7C: // KernelSetState(type, a, b, c)
    if (r[0] == 0x10080) { // Luma3DS's: Rosalina's thread redirection off or on; no Rosalina thread runs here
      r[0] = kOk;
      break;
    }
    // Azahar's own, the host answering as it (CTRN_EMULATOR_ID): its speed in percent (a, 0xFFFF the player's)
    // shortcut: the game's pace kept, upgrade when a game's request for another speed shows
    if (r[0] == 0x20000 && std::getenv("CTRN_EMULATOR_ID")) {
      std::printf("[host] the game asks the emulator for a speed of %u%% (kept as it is)\n", r[1] & 0xFFFF);
      r[0] = kOk;
      break;
    }
    {
      char why[64];
      std::snprintf(why, sizeof why, "svc 7c (KernelSetState) type %x is not native yet", r[0]);
      stop(why);
      c.exit = EXIT_UNWIND;
      return;
    }
  case 0x90: // Luma3DS's convertVAToPA(address, writeCheck): the physical address behind it (0 if none)
    r[0] = memory_.to_physical(r[0]);
    break;
  case 0x93: case 0x94: // Luma's instruction cache invalidations (range, all): code written runs from now on
    if (on_code_written) number == 0x93 ? on_code_written(r[0], r[1]) : on_code_written(0, 0xFFFFFFFF);
    r[0] = kOk;
    break;
  case 0x91: case 0x92: // Luma's data cache flushes: nothing to do natively
    r[0] = kOk;
    break;
  case 0x11: // GetCurrentProcessorNumber -> the core the thread runs on
    r[0] = static_cast<uint32_t>(self.core);
    break;
  case 0x35: // GetProcessId -> 0x22
    r[0] = kOk, r[1] = 0x22;
    break;
  case 0x34: { // OpenThread(_, process, id) -> handle: a thread of the game's process (the only one here), by its id
    // (CTGP-7's plugin)
    const auto found = std::find_if(threads_.begin(), threads_.end(), [&](const auto& t) {
      return t->id == r[2] && t->state != Thread::State::Dead;
    });
    if (found == threads_.end()) {
      r[0] = 0xD9001BF7; // shortcut: not found told apart from the console's exact result, upgrade when a game checks it
      break;
    }
    r[0] = kOk, r[1] = add_handle(*found);
    break;
  }
  case 0x37: { // GetThreadId(_, handle) -> id
    auto o = resolve(r[1]);
    if (!o || o->kind != Object::Kind::Thread) {
      r[0] = kInvalidHandle;
      break;
    }
    r[0] = kOk, r[1] = static_cast<Thread&>(*o).id;
    break;
  }
  case 0x38: // GetResourceLimit -> handle
    r[0] = kOk, r[1] = add_handle(std::make_shared<Simple>(Object::Kind::ResourceLimit));
    break;
  case 0x39:   // GetResourceLimitLimitValues(values, handle, names, count)
  case 0x3A: { // GetResourceLimitCurrentValues
    for (uint32_t i = 0; i < r[3]; ++i) {
      const uint32_t name = memory_.read32(r[2] + i * 4);
      int64_t value = 0;
      if (number == 0x39) {
        static const int64_t limits[10] = {0x18, 0, 128, 128, 64, 32, 16, 32, 8, 0};
        value = name == 1 ? regions_[kApplication].size : name < 10 ? limits[name] : 0;
      } else if (name == 0) {
        value = 0x18;
      } else if (name == 1) {
        value = std::count(regions_[kApplication].used.begin(), regions_[kApplication].used.end(), true) * 0x1000ll;
      } else if (name == 2) {
        value = std::count_if(threads_.begin(), threads_.end(), [](auto& t) { return t->state != Thread::State::Dead; });
      }
      memory_.write(r[0] + i * 8, &value, 8);
    }
    r[0] = kOk;
    break;
  }
  case 0x3C: { // Break
    // who broke: the game's abort, an unhandled exception's terminate, a failed assertion each call it from their own place
    std::fprintf(stderr, "[kernel] svcBreak(%u) from lr %08x (last dispatch %08x), r1-r3 %08x %08x %08x\n", r[0], r[14],
                 self.last_pc, r[1], r[2], r[3]);
    char why[64];
    std::snprintf(why, sizeof why, "the game broke (svcBreak %u)", r[0]);
    stop(why);
    c.exit = EXIT_UNWIND;
    return;
  }
  case 0x3D: // OutputDebugString(text, length): nothing on a retail console (no debugger to read it)
    static const bool shown = std::getenv("CTRN_DEBUG_STRINGS") != nullptr;
    if (shown && r[1] && r[1] < 4096) { // to read what a game says before it breaks
      std::string text(r[1], '\0');
      memory_.read(r[0], text.data(), r[1]);
      std::fprintf(stderr, "[game] %s\n", text.c_str());
    }
    break;
  case 0xFF: // not a console svc: the bridge's time slice ran out inside decompiled code
    give_way(self, lock);
    // a new slice, as the run loop gives one: an override's nested call into the game goes on with it. With a fixed
    // small budget of its own (65536) each exit was charged a whole slice: Bowser's Inside Story's loading ran 2-3 times
    // slower at 144 (its draw, prio 26, took the loading threads' time)
    c.budget = self.grant;
    break;
  default: {
    char why[64];
    std::snprintf(why, sizeof why, "svc %02x is not native yet", number);
    stop(why);
    c.exit = EXIT_UNWIND;
    return;
  }
  }
  if (layout_event_ && memory_.maps() != layout_maps_) { // Luma's signalSvcReturn: the layout changed during it
    layout_maps_ = memory_.maps();
    signal(*layout_event_, true);
    yield();
  }
  if (stopped_) c.exit = EXIT_UNWIND;
}

// ---- save states (savestate.hpp) ----

#if defined(_WIN32)
static_assert(sizeof(CONTEXT) <= sizeof(Thread::stop_context) && alignof(CONTEXT) <= 16);
#endif

void Kernel::note_stop(Thread& self) {
#if defined(_WIN32)
  RtlCaptureContext(reinterpret_cast<CONTEXT*>(self.stop_context));
#endif
  self.stop_captured = true; // arm64: its registers are those ctrn_fiber_switch leaves (hand_code_on_stack)
}

// the thread's host stack unwound frame by frame from where it stopped (note_stop): a frame in the hand-written code is
// one still under way. Only while a save state waits, so a switch costs only its registers noted
bool Kernel::hand_code_on_stack(const Thread& thread) const {
  if (!thread.stop_captured) return false; // never ran: at its entry
#if defined(_WIN32)
  CONTEXT c;
  std::memcpy(&c, thread.stop_context, sizeof c);
  MEMORY_BASIC_INFORMATION region{};
  if (!VirtualQuery(reinterpret_cast<void*>(c.Rsp), &region, sizeof region)) return true;
  const uintptr_t top = reinterpret_cast<uintptr_t>(region.BaseAddress) + region.RegionSize;
  bool skip = thread.restartable; // stopped at a place it can start again from: the innermost such frame is that one
  for (int frame = 0; frame < 100000; ++frame) {
    if (c.Rip >= hand_begin_ && c.Rip < hand_end_ && !std::exchange(skip, false))
      return const_cast<Thread&>(thread).hand_frame = c.Rip - hand_begin_, true;
    if (!c.Rip || c.Rsp >= top) return false; // the stack's bottom: the fiber's start
    DWORD64 image = 0;
    if (PRUNTIME_FUNCTION entry = RtlLookupFunctionEntry(c.Rip, &image, nullptr)) {
      void* data = nullptr;
      DWORD64 establisher = 0;
      RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, c.Rip, entry, &c, &data, &establisher, nullptr);
    } else { // a leaf function: its return address on top of the stack
      c.Rip = *reinterpret_cast<const DWORD64*>(c.Rsp);
      c.Rsp += 8;
    }
  }
  return true; // deeper than looked at: not known to be out of it
#elif defined(CTRN_ARM64_FIBERS)
  // arm64 (Android): every function that calls keeps a frame record {caller's x29, return address} that x29 points at
  // (Android's default, the module's code as the host's), a chain to the fiber's start, whose x29 is 0 (new_fiber). The
  // running thread from here; a stopped one from the registers ctrn_fiber_switch left on its stack (x29, x30)
  const auto* fiber = static_cast<const Fiber*>(thread.fiber);
  if (!fiber || !fiber->stack) return true;
  const uintptr_t low = reinterpret_cast<uintptr_t>(fiber->stack), high = low + kFiberStack;
  uintptr_t fp, pc;
  if (fiber == current_fiber) {
    fp = reinterpret_cast<uintptr_t>(__builtin_frame_address(0)), pc = 0;
  } else {
    const auto* regs = static_cast<const uint64_t*>(fiber->sp);
    fp = regs[10], pc = regs[11];
  }
  bool skip = thread.restartable;
  for (int frame = 0; frame < 100000; ++frame) {
    pc &= 0x0000FFFFFFFFFFFFull; // no pointer authentication bits
    if (pc >= hand_begin_ && pc < hand_end_ && !std::exchange(skip, false))
      return const_cast<Thread&>(thread).hand_frame = pc - hand_begin_, true;
    if (fp == 0) return false; // the fiber's start: every frame looked at
    if (fp < low || fp + 16 > high || fp % 8) return true; // not a frame record: not known to be out of it
    const auto* record = reinterpret_cast<const uint64_t*>(fp);
    if (record[0] && record[0] <= fp) return true; // each record above the one it was called from
    fp = record[0], pc = record[1];
  }
  return true; // deeper than looked at: not known to be out of it
#else
  return true; // no fibers: no save states (save_states is false)
#endif
}

bool Kernel::freeze_ready() const {
  if (freeze_ == 1) return true;
  return std::none_of(threads_.begin(), threads_.end(),
                      [](auto& t) { return t->state != Thread::State::Dead && t->on_hand_code; });
}

bool Kernel::freeze(std::unique_lock<std::mutex>& lock, bool safe, std::chrono::milliseconds limit, bool keep) {
  freeze_ = safe ? 2 : 1;
  if (safe && hand_end_) // the threads stopped now: where; the one running looks at its next stop
    for (auto& t : threads_)
      if (t.get() != running_ && t->state != Thread::State::Dead) t->on_hand_code = hand_code_on_stack(*t);
  preempt_ = true, poked_ = true;
  wake_timekeeper_.notify_all();
  const bool done = frozen_.wait_for(lock, limit, [&] { return stopped_ || (!running_ && freeze_ready()); });
  if (stopped_ || (!done && !keep)) thaw();
  return done && !stopped_;
}

void Kernel::say_unsafe() const {
  for (auto& t : threads_)
    if (t->state != Thread::State::Dead && t->on_hand_code)
      std::fprintf(stderr, "[savestate] thread %u (prio %d, pc %08x, svc %x) in hand-written code at ovtext+%llx\n", t->id,
                   t->priority, t->ctx.r[15], t->last_svc, static_cast<unsigned long long>(t->hand_frame));
}

void Kernel::thaw() {
  freeze_ = 0;
  poked_ = true;
  wake_timekeeper_.notify_all();
}

namespace {
// a time as the file keeps it: nanoseconds from the kernel's start, or -1 for never
int64_t rel(Clock::time_point at, Clock::time_point start) {
  return at == Clock::time_point::max() ? -1 : std::chrono::duration_cast<std::chrono::nanoseconds>(at - start).count();
}
Clock::time_point abs_at(int64_t ns, Clock::time_point start) {
  return ns < 0 ? Clock::time_point::max() : start + std::chrono::nanoseconds(ns);
}
// a thread's registers, without the host's pointers
struct SavedContext {
  uint32_t r[16];
  uint8_t n, z, c, v, q, thumb, ge, exclusive;
  int32_t budget;
  uint32_t exclusive_address, tls;
};
} // namespace

void Kernel::collect(Writer& w) {
  for (auto& t : threads_) w.id(t); // the threads first, in their order (their index)
  w.id(process_);
  for (auto& [handle, object] : handles_) w.id(object);
  if (layout_event_) w.id(layout_event_);
  for (auto& weak : timers_)
    if (auto t = weak.lock()) w.id(t);
}

void Kernel::save(Writer& w) {
  const auto at = w.begin("KERN");
  const Clock::time_point start = start_;
  w.put(rel(now(), start));
  // fixed step: the game's clock and where the host lets it run to; the slices' sharing between the cores
  w.put(vt_ns_), w.put(target_ns_), w.put(int32_t(slice_core_)), w.put(core1_share_ns_), w.put(core1_share_at_);
  // the objects every part named: each one's kind and its own values, then what refers to others
  w.put(uint32_t(w.objects.size()));
  for (auto& o : w.objects) {
    w.put(uint8_t(o->kind));
    switch (o->kind) {
    case Object::Kind::Thread: {
      auto& t = static_cast<Thread&>(*o);
      SavedContext c{};
      std::memcpy(c.r, t.ctx.r, sizeof c.r);
      c.n = t.ctx.n, c.z = t.ctx.z, c.c = t.ctx.c, c.v = t.ctx.v, c.q = t.ctx.q, c.thumb = t.ctx.thumb, c.ge = t.ctx.ge;
      c.exclusive = t.ctx.exclusive, c.budget = t.ctx.budget, c.exclusive_address = t.ctx.exclusive_address, c.tls = t.ctx.tls;
      w.put(c), w.raw(t.vfp, sizeof t.vfp), w.put(t.fpscr);
      w.put(uint8_t(t.state == Thread::State::Running ? Thread::State::Ready : t.state));
      w.put(int32_t(t.priority)), w.put(int32_t(t.core)), w.put(t.id), w.put(t.index), w.put(t.tls_slot);
      w.put(uint8_t(t.wait_all)), w.put(t.arbiter_address), w.put(t.grant), w.put(rel(t.wake_at, start));
      w.put(t.result0), w.put(t.result1), w.put(t.last_svc), w.put(t.last_pc), w.put(t.stopped_in);
      break;
    }
    case Object::Kind::Event: {
      auto& e = static_cast<Event&>(*o);
      w.put(int32_t(e.reset)), w.put(uint8_t(e.signaled));
      break;
    }
    case Object::Kind::Timer: {
      auto& e = static_cast<Timer&>(*o);
      w.put(int32_t(e.reset)), w.put(uint8_t(e.signaled)), w.put(rel(e.at, start));
      w.put(int64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(e.interval).count()));
      break;
    }
    case Object::Kind::Mutex: w.put(static_cast<Mutex&>(*o).count); break;
    case Object::Kind::Semaphore: {
      auto& m = static_cast<Semaphore&>(*o);
      w.put(m.count), w.put(m.max);
      break;
    }
    case Object::Kind::Arbiter: break;
    case Object::Kind::SharedMemory: {
      auto& m = static_cast<SharedMemory&>(*o);
      w.put(m.physical), w.put(m.size), w.put(m.own_address), w.put(m.mapped_at);
      break;
    }
    case Object::Kind::Session:
    case Object::Kind::Port: {
      auto& m = static_cast<Session&>(*o);
      w.str(m.name), w.put(m.sub);
      break;
    }
    case Object::Kind::Process:
    case Object::Kind::ResourceLimit: w.put(static_cast<Simple&>(*o).pid); break;
    }
  }
  for (auto& o : w.objects) { // the references, each object's in the same order
    if (o->kind == Object::Kind::Thread) {
      auto& t = static_cast<Thread&>(*o);
      w.put(uint32_t(t.waiting.size()));
      for (auto& x : t.waiting) w.put(w.id_of(x.get()));
    } else if (o->kind == Object::Kind::Mutex) {
      w.put(w.id_of(static_cast<Mutex&>(*o).owner));
    } else if (o->kind == Object::Kind::Arbiter) {
      auto& a = static_cast<Arbiter&>(*o);
      w.put(uint32_t(a.waiting.size()));
      for (auto& [t, address] : a.waiting) w.put(w.id_of(t)), w.put(address);
    }
  }
  // the kernel's own
  w.put(uint32_t(threads_.size()));
  for (auto& t : threads_) w.put(w.id_of(t.get()));
  w.put(w.id_of(process_.get()));
  w.put(uint32_t(handles_.size()));
  for (auto& [handle, object] : handles_) w.put(handle), w.put(w.id_of(object.get()));
  w.put(next_handle_), w.put(next_thread_id_), w.vec(free_tls_), w.put(next_tls_);
  w.put(uint32_t(pulsed_.size()));
  for (Event* e : pulsed_) w.put(w.id_of(e));
  uint32_t timers = 0;
  for (auto& weak : timers_) timers += weak.lock() != nullptr;
  w.put(timers);
  for (auto& weak : timers_)
    if (auto t = weak.lock()) w.put(w.id_of(t.get()));
  for (auto& region : regions_) {
    w.put(region.base), w.put(region.size), w.put(uint32_t(region.used.size()));
    std::vector<uint8_t> used(region.used.begin(), region.used.end());
    w.raw(used.data(), used.size());
  }
  w.put(heap_top_), w.put(linear_base_), w.put(core1_limit), w.put(w.id_of(layout_event_.get())), w.put(layout_maps_);
  w.end(at);
}

bool Kernel::load(Reader& r) {
  if (!r.section("KERN")) return false;
  const int64_t elapsed = r.get<int64_t>();
  const auto vt = r.get<uint64_t>(), target = r.get<uint64_t>();
  const auto slice_core = r.get<int32_t>();
  const auto share_ns = r.get<int64_t>(), share_at = r.get<int64_t>();
  // the game's time goes on from the saved one: real time, the start moved so that now is that far from it; fixed
  // step, the game's own clock set back to it (main puts its frames back with it)
  if (virtual_) vt_ns_ = vt, target_ns_ = target;
  else start_ = Clock::now() - std::chrono::nanoseconds(elapsed);
  const Clock::time_point base = start_;
  // the threads running now are left as they are (their stacks never run again), every one replaced
  for (auto& t : threads_) {
    if (t->fiber && t->state != Thread::State::Dead) dead_fibers_.push_back(t->fiber);
    t->state = Thread::State::Dead;
  }
  std::vector<std::shared_ptr<Thread>> old_threads = std::move(threads_);
  threads_.clear();
  const uint32_t count = r.get<uint32_t>();
  if (!r.ok || count > 1000000) return r.fail("objects"), false;
  r.objects.assign(count, nullptr);
  std::vector<std::shared_ptr<Thread>> made;
  for (uint32_t i = 0; i < count && r.ok; ++i) {
    const auto kind = static_cast<Object::Kind>(r.get<uint8_t>());
    switch (kind) {
    case Object::Kind::Thread: {
      auto t = std::make_shared<Thread>();
      const auto c = r.get<SavedContext>();
      std::memcpy(t->ctx.r, c.r, sizeof c.r);
      t->ctx.n = c.n, t->ctx.z = c.z, t->ctx.c = c.c, t->ctx.v = c.v, t->ctx.q = c.q, t->ctx.thumb = c.thumb, t->ctx.ge = c.ge;
      t->ctx.exclusive = 0, t->ctx.budget = c.budget, t->ctx.exclusive_address = c.exclusive_address, t->ctx.tls = c.tls;
      r.raw(t->vfp, sizeof t->vfp), r.get(t->fpscr);
      t->state = static_cast<Thread::State>(r.get<uint8_t>());
      t->priority = r.get<int32_t>(), t->core = r.get<int32_t>();
      r.get(t->id), r.get(t->index), r.get(t->tls_slot);
      t->wait_all = r.get<uint8_t>() != 0;
      r.get(t->arbiter_address), r.get(t->grant);
      t->wake_at = abs_at(r.get<int64_t>(), base);
      r.get(t->result0), r.get(t->result1), r.get(t->last_svc), r.get(t->last_pc), r.get(t->stopped_in);
      t->results_owed = t->last_svc == 0x22 || t->last_svc == 0x24 || t->last_svc == 0x25;
      t->ctx.vfp = t->vfp, t->ctx.fpscr = &t->fpscr, t->ctx.host = &host_, t->ctx.user = t.get();
      t->ctx.fastmem = memory_.fastmem();
      r.objects[i] = t;
      made.push_back(t);
      break;
    }
    case Object::Kind::Event: {
      auto e = std::make_shared<Event>();
      e->reset = r.get<int32_t>(), e->signaled = r.get<uint8_t>() != 0;
      r.objects[i] = e;
      break;
    }
    case Object::Kind::Timer: {
      auto e = std::make_shared<Timer>();
      e->reset = r.get<int32_t>(), e->signaled = r.get<uint8_t>() != 0;
      e->at = abs_at(r.get<int64_t>(), base);
      e->interval = std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds(r.get<int64_t>()));
      r.objects[i] = e;
      break;
    }
    case Object::Kind::Mutex: {
      auto m = std::make_shared<Mutex>();
      r.get(m->count);
      r.objects[i] = m;
      break;
    }
    case Object::Kind::Semaphore: {
      auto m = std::make_shared<Semaphore>();
      r.get(m->count), r.get(m->max);
      r.objects[i] = m;
      break;
    }
    case Object::Kind::Arbiter: r.objects[i] = std::make_shared<Arbiter>(); break;
    case Object::Kind::SharedMemory: {
      auto m = std::make_shared<SharedMemory>();
      r.get(m->physical), r.get(m->size), r.get(m->own_address), r.get(m->mapped_at);
      r.objects[i] = m;
      break;
    }
    case Object::Kind::Session:
    case Object::Kind::Port: {
      std::string name = r.str();
      auto m = std::make_shared<Session>(kind, name);
      r.get(m->sub);
      r.objects[i] = m;
      break;
    }
    case Object::Kind::Process:
    case Object::Kind::ResourceLimit: {
      auto m = std::make_shared<Simple>(kind);
      r.get(m->pid);
      r.objects[i] = m;
      break;
    }
    default: r.fail("an object of a kind this host does not know");
    }
  }
  for (uint32_t i = 0; i < count && r.ok; ++i) {
    auto& o = r.objects[i];
    if (o->kind == Object::Kind::Thread) {
      auto& t = static_cast<Thread&>(*o);
      const uint32_t n = r.get<uint32_t>();
      for (uint32_t k = 0; k < n && r.ok; ++k) t.waiting.push_back(r.object(r.get<uint32_t>()));
    } else if (o->kind == Object::Kind::Mutex) {
      static_cast<Mutex&>(*o).owner = static_cast<Thread*>(r.object_as<Thread>(r.get<uint32_t>()).get());
    } else if (o->kind == Object::Kind::Arbiter) {
      auto& a = static_cast<Arbiter&>(*o);
      const uint32_t n = r.get<uint32_t>();
      for (uint32_t k = 0; k < n && r.ok; ++k) {
        auto t = r.object_as<Thread>(r.get<uint32_t>());
        a.waiting.emplace_back(t.get(), r.get<uint32_t>());
      }
    }
  }
  const uint32_t nthreads = r.get<uint32_t>();
  for (uint32_t k = 0; k < nthreads && r.ok; ++k) threads_.push_back(r.object_as<Thread>(r.get<uint32_t>()));
  if (auto p = r.object(r.get<uint32_t>())) process_ = p;
  handles_.clear();
  const uint32_t nhandles = r.get<uint32_t>();
  for (uint32_t k = 0; k < nhandles && r.ok; ++k) {
    const uint32_t handle = r.get<uint32_t>();
    handles_[handle] = r.object(r.get<uint32_t>());
  }
  r.get(next_handle_), r.get(next_thread_id_), r.vec(free_tls_), r.get(next_tls_);
  pulsed_.clear();
  const uint32_t npulsed = r.get<uint32_t>();
  for (uint32_t k = 0; k < npulsed && r.ok; ++k) pulsed_.push_back(static_cast<Event*>(r.object_as<Event>(r.get<uint32_t>()).get()));
  timers_.clear();
  const uint32_t ntimers = r.get<uint32_t>();
  for (uint32_t k = 0; k < ntimers && r.ok; ++k) timers_.push_back(r.object_as<Timer>(r.get<uint32_t>()));
  for (auto& region : regions_) {
    r.get(region.base), r.get(region.size);
    const uint32_t n = r.get<uint32_t>();
    std::vector<uint8_t> used(n);
    if (n) r.raw(used.data(), n);
    region.used.assign(used.begin(), used.end());
  }
  r.get(heap_top_), r.get(linear_base_), r.get(core1_limit);
  layout_event_ = r.object_as<Event>(r.get<uint32_t>());
  r.get(layout_maps_);
  if (!r.section_done("KERN")) return false;
  // the threads made again: each a stack of its own starting at its registers (thread_main), none running
  running_ = nullptr;
  slice_core_ = slice_core, core1_share_ns_ = share_ns, core1_share_at_ = share_at, time_still_ = nullptr, holding_ = false;
  core1_threads_ = 0;
  for (auto& t : threads_) {
    if (!t) return r.fail("a thread missing"), false;
    if (t->state == Thread::State::Running) t->state = Thread::State::Ready;
    if (t->state == Thread::State::Dead) continue;
    if (t->core == 1) ++core1_threads_;
#if defined(_WIN32)
    t->fiber = CreateFiberEx(64u << 10, 16u << 20, FIBER_FLAG_FLOAT_SWITCH, [](void* p) {
      the_kernel->thread_main(static_cast<Thread*>(p));
      the_kernel->leave_fiber(*static_cast<Thread*>(p));
    }, t.get());
#elif defined(CTRN_ARM64_FIBERS)
    t->fiber = new_fiber([](void* p) {
      the_kernel->thread_main(static_cast<Thread*>(p));
      the_kernel->leave_fiber(*static_cast<Thread*>(p));
    }, t.get());
#else
    t->fiber = nullptr; // no fibers: no save states (save_states is false)
#endif
    if (!t->fiber) return r.fail("no fiber for a thread made again"), false;
  }
  (void)old_threads; // kept alive here only; their fibers are freed as dead ones
  return true;
}

} // namespace host
