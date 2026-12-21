#include "gsp.hpp"
#include "savestate.hpp"
#include "profiler.hpp"
#include "trace.hpp"

#include <algorithm>
#if defined(__ANDROID__)
#include <dlfcn.h>
#include <unistd.h>
#endif
#include <cstdio>
#include <chrono>
#include <thread>

#include <cstdlib>
#include <cstring>

namespace host {

namespace {

constexpr uint32_t kSharedSize = 0x1000;
constexpr uint32_t kRing = 0x800, kRingStride = 0x200; // the GX command ring, per client
constexpr uint32_t kInterruptStride = 0x40;             // the interrupt queue, per client
constexpr uint32_t kFramebufferInfo = 0x200, kFramebufferClient = 0x80, kFramebufferScreen = 0x40;
// the LCD controllers' registers, as byte offsets from 0x1EF00000
constexpr uint32_t kLcd[2] = {0x400, 0x500};
constexpr uint32_t kALeft = 0x68, kARight = 0x6C, kFormat = 0x70, kSelect = 0x78, kStride = 0x90, kBLeft = 0x94,
                   kBRight = 0x98;

uint32_t header(uint32_t command, uint32_t normal, uint32_t translate) {
  return command << 16 | (normal & 0x3F) << 6 | (translate & 0x3F);
}

uint32_t fill_width(uint32_t control) {
  switch (control & 0x300) {
  case 0x000: return 2;
  case 0x100: return 3;
  default: return 4;
  }
}

} // namespace

Gsp::Gsp(Kernel& kernel, pn_engine* engine)
    : kernel_(kernel), engine_(engine),
      registers_(reinterpret_cast<uint32_t*>(kernel.memory().physical(Memory::kGpuIo, Memory::kGpuIoSize))) {}

// a virtual address a title hands GSP (VRAM, the linear heap) to the physical one the GPU takes
uint32_t Gsp::physical(uint32_t address) const {
  if (address >= 0x1F000000 && address < 0x1F600000) return Memory::kVram + (address - 0x1F000000);
  if (const uint32_t linear = kernel_.linear_base(); address - linear < Memory::fcram_size) return Memory::kFcram + (address - linear);
  // any other page of the process, through its page table (a plugin's own pictures in its heap at 0x06000000,
  // CTGP-7's)
  if (const uint32_t mapped = kernel_.memory().to_physical(address)) return mapped;
  return address;
}

void Gsp::interrupt(Interrupt id) {
  const uint32_t queue = shared();
  if (!queue) return;
  Memory& m = kernel_.memory();
  uint8_t state[2];
  m.read(queue, state, 2);
  const uint32_t index = state[0], count = state[1];
  // a refresh the title's interrupt thread has not taken yet is not queued twice. On the console that thread (a high
  // priority) takes each at once, so there is never more than one waiting; here the host can starve it (a busy
  // machine), and refreshes queued by the dozen filled the queue: a command list's or a transfer's end, dropped,
  // was never seen (Super Mario 3D Land lost its P3D and PSC1 so under CTRN_TEST_STALL)
  uint8_t entries[0x34];
  m.read(queue + 0xC, entries, sizeof entries);
  if (id == kPdc0 || id == kPdc1)
    for (uint32_t i = 0; i < count && i < 0x34; ++i)
      if (entries[(index + i) % 0x34] == id) {
        ++refreshes_not_queued;
        if (event_ && event_->kind == Object::Kind::Event) kernel_.signal(static_cast<Event&>(*event_));
        return;
      }
  if (count >= 0x34) { // full: the hardware sets the error byte and drops it
    const uint8_t one = 1;
    m.write(queue + 2, &one, 1);
    return;
  }
  const uint8_t value = id, next = static_cast<uint8_t>(count + 1);
  m.write(queue + 0xC + (index + count) % 0x34, &value, 1);
  m.write(queue + 1, &next, 1);
  if (event_ && event_->kind == Object::Kind::Event) kernel_.signal(static_cast<Event&>(*event_));
}

void Gsp::write_register(uint32_t offset, uint32_t value) {
  // GSP offsets are from 0x1EB00000; the GPU's registers start at 0x1EF00000
  if (offset < 0x400000) return;
  const uint32_t at = offset - 0x400000;
  // the fills, the transfer and the command list are done at once here: their busy bit (bit 0) never stays set (a
  // plugin waits on it, CTGP-7's)
  if (at == 0x1C || at == 0x2C || at == 0xC18 || at == 0x18F0) value &= ~1u;
  if (at / 4 < kRegisterWords) registers_[at / 4] = value;
}

std::array<pn_screen, 2> Gsp::screens() const {
  std::array<pn_screen, 2> out{};
  for (int s = 0; s < 2; ++s) {
    auto reg = [&](uint32_t r) { return registers_[(kLcd[s] + r) / 4]; };
    const bool b = reg(kSelect) & 1;
    out[s].address = force_black_ ? 0 : (b ? reg(kBLeft) : reg(kALeft));
    out[s].right = force_black_ ? 0 : (b ? reg(kBRight) : reg(kARight));
    out[s].format = reg(kFormat);
    out[s].stride = reg(kStride);
  }
  return out;
}

void Gsp::note_top(uint32_t left, uint32_t right) {
  if (left && std::find(top_left_.begin(), top_left_.end(), left) == top_left_.end()) top_left_.push_back(left);
  if (right && right != left && std::find(top_right_.begin(), top_right_.end(), right) == top_right_.end())
    top_right_.push_back(right);
  if (top_left_.size() > 16 || top_right_.size() > 16) top_left_.clear(), top_right_.clear(); // a game changing them: learnt again
}

bool Gsp::right_eye(uint32_t output) const {
  return std::find(top_right_.begin(), top_right_.end(), output) != top_right_.end() &&
         std::find(top_left_.begin(), top_left_.end(), output) == top_left_.end();
}

// the top screen's picture may be copied to it, no transfer, from some lines before what the screen shows (Luigi's Mansion 2)
void Gsp::note_copy(Job& job) const {
  const uint32_t output = physical(job.d[1]), width = job.d[4] & 0xFFFF, gap = job.d[4] >> 16;
  const uint64_t end = output + (width ? uint64_t(job.d[2]) * (width + gap) / width : job.d[2]);
  const auto in = [&](uint32_t picture) { return picture >= output && picture < end; };
  for (const uint32_t picture : top_right_) if (in(picture)) job.top = picture, job.right = true;
  for (const uint32_t picture : top_left_) if (in(picture)) job.top = picture, job.right = false;
}

bool Gsp::right_only(uint32_t output) const {
  static const bool keep = std::getenv("CTRN_KEEP_RIGHT_EYE") != nullptr;
  return !keep && !stereo_ && right_eye(output);
}

void Gsp::apply_framebuffer_updates() {
  const uint32_t base = shared();
  if (!base) return;
  Memory& m = kernel_.memory();
  for (uint32_t s = 0; s < 2; ++s) {
    const uint32_t record = base + kFramebufferInfo + s * kFramebufferScreen; // client 0
    const uint32_t head = m.read32(record), index = head & 0xFF;
    if (!((head >> 8) & 0xFF)) continue;
    const uint32_t entry = record + 4 + index * 0x1C;
    const uint32_t left = physical(m.read32(entry + 4)), right = physical(m.read32(entry + 8));
    if (s == 0) note_top(left, right);
    const uint32_t lcd = kLcd[s];
    registers_[(lcd + (index ? kBLeft : kALeft)) / 4] = left;
    registers_[(lcd + (index ? kBRight : kARight)) / 4] = right;
    registers_[(lcd + kStride) / 4] = m.read32(entry + 0xC);
    registers_[(lcd + kFormat) / 4] = m.read32(entry + 0x10);
    registers_[(lcd + kSelect) / 4] = index & 1;
    m.write32(record, index); // picked up: the flag clears, as the real GSP does
    // CTRN_LOG_SCREENS=1: each picture a screen is handed
    static const bool log = std::getenv("CTRN_LOG_SCREENS") != nullptr;
    if (log) std::printf("[gsp] screen %u: index %u, left %08x, format %x\n", s, index, left, m.read32(entry + 0x10));
  }
}

// a title drawing past what the screens can show (a picture over one still
// waiting) has its ring held until the next refresh, which paces it as the
// console's slower GPU would (as Zakuro)
bool Gsp::outdrawn() {
  static const bool unlocked_env = std::getenv("CTRN_UNLOCK_FPS") != nullptr;
  if (unlocked_env || (engine_interp_ && engine_interp_->enabled())) return false;
  const uint32_t base = shared();
  if (!base || held_) return held_;
  Memory& m = kernel_.memory();
  for (uint32_t s = 0; s < 2; ++s) {
    const uint32_t record = base + kFramebufferInfo + s * kFramebufferScreen;
    const uint32_t head = m.read32(record);
    if (!((head >> 8) & 0xFF)) continue;
    const uint32_t index = head & 0xFF, left = m.read32(record + 4 + index * 0x1C + 4);
    if (!has_waiting_[s]) has_waiting_[s] = true, waiting_[s] = {index, left};
    else if (waiting_[s] != std::make_pair(index, left)) held_ = true;
  }
  return held_;
}

namespace {
// adds the time from its making to its end to a counter
struct Timed {
  double& total;
  std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
  ~Timed() { total += std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(); }
};
struct TimedEngine {
  Gsp& gsp;
  uint32_t id = 0xFFFF; // the request, the screen refresh if none
  std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
  ~TimedEngine() {
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    if (id & 0x100) goto told; // a command of the queue, within a request: counted with it
    gsp.engine_seconds += seconds, gsp.engine_longest = std::max(gsp.engine_longest, seconds);
    gsp.engine_long += seconds > 0.008;
  told:
    // PN_LOG_SLOW=1: which request it was (the engine says where a command list's time went)
    static const bool log = std::getenv("PN_LOG_SLOW") != nullptr;
    if (log && seconds > 0.008) std::fprintf(stderr, "[host] slow GPU request %04x: %.0f ms\n", id, 1000 * seconds);
  }
};
} // namespace

// CTRN_GPU_THREAD_LOG: a request's way, in ns. trip_[0] asked to started, [1] ended (worker idle) to its interrupts
// given, [2] interrupts given to the next request asked (the game's own time between two)
static std::atomic<int64_t> trip_[3], trip_asked_, trip_idle_, trip_given_;
static int64_t trip_now() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

void Gsp::post(Interrupt id) {
  if (quiet_) return;
  if (std::this_thread::get_id() != worker_.get_id()) return interrupt(id);
  std::lock_guard<std::mutex> hold(jobs_mutex_);
  ended_.push_back(id);
  has_ended_ = true;
}

void Gsp::deliver() {
  if (!has_ended_.load(std::memory_order_relaxed)) return; // every pass asks
  std::vector<Interrupt> ended;
  {
    std::lock_guard<std::mutex> hold(jobs_mutex_);
    if (working_ || !jobs_.empty()) return;
    has_ended_.store(false, std::memory_order_relaxed);
    ended.swap(ended_);
  }
  if (const int64_t idle = trip_idle_.exchange(0)) trip_[1] += trip_now() - idle, trip_given_ = trip_now();
  for (Interrupt id : ended) interrupt(id);
}

// CTRN_TEST_GPU_DEFER=1, a test (fixed step, no worker): with CTRN_ENGINE_AHEAD an image's requests are kept until
// the game goes to wait for them, the latest the worker could run them: it has drawn its whole next image meanwhile
static bool deferring(const EngineInterp* interp) {
  static const bool asked = std::getenv("CTRN_TEST_GPU_DEFER") != nullptr;
  return asked && interp && interp->list_flying();
}

void Gsp::drain() {
  if (!threaded_) {
    while (!jobs_.empty()) {
      const Job job = jobs_.front();
      jobs_.pop_front(), --pending_;
      execute(job);
    }
    return;
  }
  {
    std::unique_lock<std::mutex> hold(jobs_mutex_);
    jobs_idle_.wait(hold, [&] { return jobs_.empty() && !working_; });
  }
  deliver();
}

void Gsp::work() {
  profiler::enroll("gpu"); // CTRN_PROFILE: the worker's own share (the command lists, picanative, the driver)
#if defined(__ANDROID__)
  // Android's performance hints (Android 12+, found by name: the APK starts on 9): this thread's work an image told to
  // the system against a target it does not meet, so the scheduler gives it a fast core at a high frequency. Measured
  // on the AYN Thor: the fastest core stayed idle at 1.8 GHz while this thread, the one everything waits for, ran on
  // slower ones whose frequency went up and down (pinning it there was refused).
  using Report = int (*)(void*, int64_t);
  Report hint_report = nullptr;
  void* hint_session = nullptr;
  if (void* lib = dlopen("libandroid.so", RTLD_NOW)) {
    const auto manager = reinterpret_cast<void* (*)()>(dlsym(lib, "APerformanceHint_getManager"));
    const auto create = reinterpret_cast<void* (*)(void*, const int32_t*, size_t, int64_t)>(dlsym(lib, "APerformanceHint_createSession"));
    hint_report = reinterpret_cast<Report>(dlsym(lib, "APerformanceHint_reportActualWorkDuration"));
    const int32_t tid = gettid();
    if (manager && create && hint_report)
      if (void* m = manager()) hint_session = create(m, &tid, 1, 4000000);
    std::fprintf(stderr, "[gsp-worker] performance hints: %s%c", hint_session ? "on" : "not there", 10);
  }
  int64_t hint_ns = 0;
  int hint_lists = 0;
  const bool per_image = std::getenv("CTRN_MPIT_DIRECT") != nullptr;
#endif
  for (;;) {
    Job job;
    {
      // the next request follows the last one's interrupt within a fraction of a millisecond: looked for a while
      // before sleeping (a sleeping thread's wake cost more than the wait)
      // CTRN_GPU_WORKER_LOOK_US=n: looked for n microseconds. 2500 on Android: a game's requests of one image come
      // 1 to 2 ms apart, and the worker, asleep at each, started 0.1 to 0.3 ms late seven times a step. Measured on
      // the AYN Thor, Mario Kart 7's title races, 60 s each: a step's work 12.1, 12.5 and 13.1 ms with 300 for 11.6 and
      // 10.9 with 2500, the images given up 5.3 to 5.9 % of the steps for 2.7 to 3.0; this thread 41 % of a core for 75.
#if defined(__ANDROID__)
      constexpr int usual_look_us = 2500;
#else
      constexpr int usual_look_us = 300;
#endif
      static const int look_us = std::getenv("CTRN_GPU_WORKER_LOOK_US") ? std::atoi(std::getenv("CTRN_GPU_WORKER_LOOK_US")) : usual_look_us;
      for (const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(look_us);
           pending_.load(std::memory_order_relaxed) == 0 && !image_over_.load(std::memory_order_relaxed) &&
           std::chrono::steady_clock::now() < until;)
        std::this_thread::yield();
      std::unique_lock<std::mutex> hold(jobs_mutex_);
      jobs_wake_.wait(hold, [&] { return !jobs_.empty() || leaving_.load(); });
      if (jobs_.empty()) return;
      job = jobs_.front();
      jobs_.pop_front();
      --pending_;
      working_ = true;
    }
    if (const int64_t asked = trip_asked_.exchange(0)) trip_[0] += trip_now() - asked;
    // CTRN_GPU_THREAD_LOG=1: every 480 command lists, the worker's time a list (with its fills and transfers) and
    // the share of the time it was at work (near 100 %: it is what holds the game back)
    static const bool log = std::getenv("CTRN_GPU_THREAD_LOG") != nullptr;
    static auto since = std::chrono::steady_clock::now();
    static double busy = 0;
    static int lists = 0;
#if defined(__ANDROID__)
    const auto hint_from = std::chrono::steady_clock::now();
#endif
    // CTRN_TEST_LIST_DELAY_US=n, a test: each list read n microseconds late (the game has gone on writing meanwhile)
    static const int delay_us = std::getenv("CTRN_TEST_LIST_DELAY_US") ? std::atoi(std::getenv("CTRN_TEST_LIST_DELAY_US")) : 0;
    if (delay_us > 0 && job.id == 0x01) std::this_thread::sleep_for(std::chrono::microseconds(delay_us));
    const auto began = log ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    static double waited = 0; // for the engine's lock (a game thread showing a picture holds it)
    if (log) {
      pn_lock(engine_);
      waited += std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    }
    execute(job);
    if (job.put_back) engine_interp_->cmdlist_restore(*job.put_back);
    if (log) pn_unlock(engine_);
#if defined(__ANDROID__)
    if (hint_session) {
      const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - hint_from).count();
      hint_ns += elapsed;
      const bool top = job.id == 3 && !job.skip && !job.right && job.d[3] == 0x019000F0u;
      if (job.id == 1) ++hint_lists;
      // Island Tour submits dozens of short lists per image. Count the work
      // between top transfers, with a bound for offscreen-only sequences.
      if (per_image ? (top || hint_lists >= 96) : hint_lists == 7) {
        hint_report(hint_session, std::max<int64_t>(hint_ns, 1));
        hint_ns = 0;
        hint_lists = 0;
      }
    }
#endif
    if (log) {
      const auto ended = std::chrono::steady_clock::now();
      busy += std::chrono::duration<double>(ended - began).count();
      if (job.id == 0x01 && ++lists == 480) {
        const double wall = std::chrono::duration<double>(ended - since).count();
        std::fprintf(stderr, "[gsp-worker] %.2f ms a list (of it %.2f waiting for the engine's lock), at work %.0f %% of the time, %.1f lists a second%c",
                     1000 * busy / lists, 1000 * waited / lists, 100 * busy / wall, lists / wall, 10);
        std::fprintf(stderr, "[gsp-worker] ms a list: asked to started %.3f, ended to interrupts given %.3f, given to the next asked %.3f%c",
                     trip_[0].exchange(0) / 1e6 / lists, trip_[1].exchange(0) / 1e6 / lists, trip_[2].exchange(0) / 1e6 / lists, 10);
        busy = 0, waited = 0, lists = 0, since = ended;
      }
    }
    bool idle = false;
    {
      std::lock_guard<std::mutex> hold(jobs_mutex_);
      working_ = false;
      idle = jobs_.empty();
    }
    if (idle) {
      trip_idle_ = trip_now();
      jobs_idle_.notify_all();
      // its interrupts go out at the kernel's next pass (on_pass), which wake() asks for. Trying for the kernel's lock
      // from here did not do: measured on the Thor, this thread spent 84 % of its time trying, the game waiting
      if (auto lock = kernel_.try_lock()) kernel_.nudge();
      else kernel_.wake();
    }
  }
}

Gsp::~Gsp() {
  leaving_ = true;
  kernel_.on_pass = nullptr;
  jobs_wake_.notify_all();
  if (worker_.joinable()) worker_.join();
}

void Gsp::run_quiet(uint32_t id, const uint32_t* d) {
  drain();
  if (id == 0x100 || id == 0x101) {
    Memory& m = kernel_.memory();
    if (id == 0x100 && d[1] <= (8u << 20)) {
      quiet_kept_.resize(d[1]), quiet_kept_at_ = d[0];
      pn_sync_for_cpu(engine_, physical(d[0]), d[1]);
      m.read(d[0], quiet_kept_.data(), d[1]);
    } else if (id == 0x101 && quiet_kept_at_) {
      pn_cpu_wrote(engine_, physical(quiet_kept_at_), static_cast<uint32_t>(quiet_kept_.size())); // before the write, as for a DMA
      m.write(quiet_kept_at_, quiet_kept_.data(), static_cast<uint32_t>(quiet_kept_.size()));
      quiet_kept_at_ = 0;
    }
    return;
  }
  if (id == 0x00) { // RequestDma, as run_ring does, without its interrupt: the textures a step's list sends before its
    // draws, sent before its images drawn ahead of it (Super Pokemon Rumble entering an area)
    Memory& m = kernel_.memory();
    std::vector<uint8_t> bytes(d[2]);
    pn_sync_for_cpu(engine_, physical(d[0]), d[2]);
    pn_cpu_wrote(engine_, physical(d[1]), d[2]);
    m.read(d[0], bytes.data(), d[2]);
    m.write(d[1], bytes.data(), d[2]);
    return;
  }
  Job job{};
  job.id = id;
  std::copy(d, d + 7, job.d);
  // as run_ring does: the engine mode places the list's matrices for this image; the right eye's transfer left out
  const bool patched = id == 0x01 && engine_interp_ && engine_interp_->cmdlist_begin(physical(d[0] & ~7u), d[1] & ~3u);
  if (id == 0x03) {
    job.skip = right_only(physical(d[1]));
    job.right = (d[3] >> 16) == 0x0190u && right_eye(physical(d[1]));
  }
  if (id == 0x04) note_copy(job);
  quiet_ = true;
  execute(job);
  quiet_ = false;
  if (patched) engine_interp_->cmdlist_end();
}

void Gsp::execute(const Job& job) {
  const uint32_t* d = job.d;
  switch (job.id) {
  case 0x01: // ProcessCommandList(address, size)
    {
      static const bool log_slow = std::getenv("PN_LOG_SLOW") != nullptr;
      const auto t0 = std::chrono::steady_clock::now();
      { Timed t{kind_seconds[0]}; pn_command_list(engine_, physical(d[0] & ~7u), d[1] & ~3u); }
      const auto t1 = std::chrono::steady_clock::now();
      post(kP3d);
      if (log_slow && std::chrono::steady_clock::now() - t0 > std::chrono::milliseconds(8))
        std::fprintf(stderr, "[host] slow list: the renderer %.1f ms, its interrupt %.1f ms%c",
                     std::chrono::duration<double, std::milli>(t1 - t0).count(),
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count(), 10);
    }
    break;
  case 0x02: // MemoryFill(start0, value0, end0, start1, value1, end1, controls)
    for (int bank = 0; bank < 2; ++bank) {
      const uint32_t start = d[bank * 3], value = d[bank * 3 + 1], end = d[bank * 3 + 2];
      if (!start || end <= start) continue;
      const uint32_t p = physical(start);
      Timed t{kind_seconds[3]};
      pn_memory_fill(engine_, p, p + (end - start), value, fill_width(d[6] >> (bank * 16)));
      // two buffers filled by one request (colour and depth) end with one interrupt, PSC0: nngx counts one a request, and
      // two made it take its list for finished, the requests added last never sent (Super Smash Bros.' top screen)
      if (bank == 0 || !(d[0] && d[2] > d[0])) post(bank ? kPsc1 : kPsc0);
    }
    break;
  case 0x03: // DisplayTransfer(input, output, input dims, output dims, flags)
    if (!job.skip) {
      const auto start = std::chrono::steady_clock::now();
      pn_display_transfer(engine_, physical(d[0]), physical(d[1]), d[2], d[3], d[4]);
      const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
      kind_seconds[5] += took;
      // CTRN_SVC_STATS: the time each kind of transfer (dimensions, flags) takes
      static const bool stats = std::getenv("CTRN_SVC_STATS") != nullptr;
      if (stats) {
        auto& [count, total] = transfer_kinds[{d[2], d[3], d[4]}];
        ++count, total += took;
      }
    }
    // the bottom screen's picture: 320 lines of 240 pixels, or of 256 (Mario Kart 7)
    if (!job.skip && (d[3] == 0x014000F0u || d[3] == 0x01400100u)) made_bottom_.store(physical(d[1]), std::memory_order_relaxed);
    // the top screen's: 400 lines (240 wide, or 480 with both eyes as Mario Golf makes it)
    // not a light's blur, as high but 256 wide and never shown (Metroid Prime: Federation Force)
    if (!job.skip && (d[3] >> 16) == 0x0190u &&
        ((d[3] & 0xFFFFu) != 0x0100u || job.right || std::find(top_left_.begin(), top_left_.end(), physical(d[1])) != top_left_.end())) {
      // nor the right eye's that a game goes on making with the 3D off and never names (Miitopia): after the left's, unknown
      const bool left = std::find(top_left_.begin(), top_left_.end(), physical(d[1])) != top_left_.end();
      if (job.right) made_top_right_.store(physical(d[1]), std::memory_order_relaxed);
      else if (left || !left_made_) made_top_any_.store(physical(d[1]), std::memory_order_relaxed);
      left_made_ = left_made_ || left;
    }
    if (!job.skip && show_pictures.load(std::memory_order_relaxed) && on_picture) {
      if (d[3] == 0x019000F0u || d[3] == 0x032000F0u) made_top_ = physical(d[1]);
      if (d[3] == 0x014000F0u && made_top_) { // the bottom screen's: the image is whole
        std::array<pn_screen, 2> made = screens();
        made[0].address = made[0].right = made_top_;
        made[1].address = made[1].right = physical(d[1]);
        on_picture(made);
      }
    }
    post(kPpf);
    break;
  case 0x04: // TextureCopy(input, output, size, input gap, output gap)
    { Timed t{kind_seconds[6]}; pn_texture_copy(engine_, physical(d[0]), physical(d[1]), d[2], d[3], d[4]); }
    if (job.top) (job.right ? made_top_right_ : made_top_any_).store(job.top, std::memory_order_relaxed);
    post(kPpf);
    break;
  case 0x108: // FlushDataCache(address, size), from handle()
    { Timed t{kind_seconds[1]}; pn_cpu_flushed(engine_, d[0], d[1]); }
    break;
  default: break;
  }
}

void Gsp::run_ring() {
  const uint32_t base = shared();
  if (!base) return;
  // CTRN_TEST_GPU_THREAD_FIXED=1, a test: the worker in fixed step too (a game that says when it waits for a list, native 79)
  static const bool asked = std::getenv("CTRN_GPU_THREAD") != nullptr &&
                            (std::getenv("CTRN_FIXED_STEP") == nullptr || std::getenv("CTRN_TEST_GPU_THREAD_FIXED") != nullptr);
  if (asked && !threaded_) {
    threaded_ = true;
    kernel_.on_pass = [this] { deliver(); };
    worker_ = std::thread([this] { work(); });
  }
  Memory& m = kernel_.memory();
  const uint32_t ring = base + kRing; // client 0
  for (;;) {
    const uint32_t control = m.read32(ring), index = control & 0xFF, count = (control >> 8) & 0xFF;
    if (!count) break;
    const uint32_t entry = ring + 0x20 + (index % 15) * 0x20;
    Job job{};
    job.id = m.read32(entry) & 0xFF;
    uint32_t* d = job.d;
    m.read(entry + 4, d, sizeof job.d);
    m.write32(ring, (index + 1) % 15 | (count - 1) << 8); // taken before it runs
    TimedEngine each{*this, 0x100 | job.id}; // PN_LOG_SLOW: the queue's command (0 DMA, 1 list, 2 fill, 3 transfer, 4 copy)
    bool patched = false, at_once = !threaded_ && !deferring(engine_interp_);
    switch (job.id) {
    case 0x00: { // RequestDma(source, destination, size)
      drain();
      std::vector<uint8_t> bytes(d[2]);
      pn_sync_for_cpu(engine_, physical(d[0]), d[2]);
      pn_cpu_wrote(engine_, physical(d[1]), d[2]);
      m.read(d[0], bytes.data(), d[2]);
      m.write(d[1], bytes.data(), d[2]);
      interrupt(kDma);
      continue;
    }
    case 0x01: { // ProcessCommandList(address, size)
      const uint32_t cva = d[0] & ~7u, csz = d[1] & ~3u;
      if (trace::on()) trace::submitted(m, cva, csz);
      // a list the engine mode patches in the game's memory around its run: the worker idle first (none of its lists
      // read while this one is patched), then run by the worker, which puts the memory back after it and before the
      // list's interrupt, as the console's GPU reads a list while the game goes on (the game's thread did all its
      // lists itself before: half its time in Mario Party: The Top 100 on the AYN Thor, the worker idle meanwhile).
      // CTRN_LIST_AT_ONCE=1: on the game's thread as before.
      static const bool lists_at_once = std::getenv("CTRN_LIST_AT_ONCE") != nullptr;
      if (engine_interp_ && engine_interp_->cmdlist_mode()) drain(), at_once = at_once || lists_at_once;
      patched = engine_interp_ && engine_interp_->cmdlist_begin(physical(cva), csz);
      if (patched && !at_once) job.put_back = engine_interp_->cmdlist_take();
      break;
    }
    case 0x03: { // DisplayTransfer(input, output, input dims, output dims, flags)
      const bool is_bottom_fb = (d[3] == 0x014000F0u);
      const bool is_top_fb = (d[3] == 0x019000F0u || d[3] == 0x032000F0u);
      job.skip = is_top_fb && right_only(physical(d[1]));
      job.right = (d[3] >> 16) == 0x0190u && right_eye(physical(d[1]));
      break;
    }
    case 0x04: note_copy(job); break;
    case 0x02: break;
    default: continue; // 0x05 CacheFlush: memory is coherent
    }
    if (at_once) {
      // PN_LOG_SLOW=1: a request over 4 ms, split between its run and the engine mode putting the list back
      static const bool log_slow = std::getenv("PN_LOG_SLOW") != nullptr;
      const auto run_at = std::chrono::steady_clock::now();
      execute(job);
      const auto ran_at = std::chrono::steady_clock::now();
      if (patched) engine_interp_->cmdlist_end();
      if (log_slow && std::chrono::steady_clock::now() - each.start > std::chrono::milliseconds(4))
        std::fprintf(stderr, "[host] slow request %x: before its run %.1f ms, run %.1f ms, the list put back %.1f ms%c", job.id,
                     std::chrono::duration<double, std::milli>(run_at - each.start).count(),
                     std::chrono::duration<double, std::milli>(ran_at - run_at).count(),
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ran_at).count(), 10);
    } else {
      {
        std::lock_guard<std::mutex> hold(jobs_mutex_);
        jobs_.push_back(job), ++pending_, image_over_.store(false, std::memory_order_relaxed);
      }
      if (!trip_asked_.load()) trip_asked_ = trip_now();
      if (const int64_t given = trip_given_.exchange(0)) trip_[2] += trip_now() - given;
      jobs_wake_.notify_one();
    }
  }
}


void Gsp::cpu_flushed(uint32_t address, uint32_t size) {
  if (threaded_ || deferring(engine_interp_)) {
    Job job{};
    job.id = 0x108, job.d[0] = physical(address), job.d[1] = size;
    { std::lock_guard<std::mutex> hold(jobs_mutex_); jobs_.push_back(job), ++pending_, image_over_.store(false, std::memory_order_relaxed); }
    jobs_wake_.notify_one();
  } else {
    Timed t{kind_seconds[1]};
    pn_cpu_flushed(engine_, physical(address), size);
  }
}


void Gsp::vblank() {
  TimedEngine timed{*this};
  Timed refresh{kind_seconds[4]};
  apply_framebuffer_updates();
  has_waiting_ = {};
  if (held_) {
    held_ = false;
    run_ring();
  }
  interrupt(kPdc0);
  interrupt(kPdc1);
  kernel_.wake();
}

bool Gsp::handle(Thread& thread, uint32_t* c) {
  (void)thread;
  TimedEngine timed{*this};
  Memory& m = kernel_.memory();
  const uint32_t id = c[0] >> 16;
  timed.id = id;
  auto reply = [&](uint32_t words = 0, uint32_t value = 0) {
    c[0] = header(id, 1 + words, 0), c[1] = kOk;
    if (words) c[2] = value;
  };
  switch (id) {
  case 0x0001: // WriteHWRegs(offset, size, <buffer>)
  case 0x0002: // WriteHWRegsWithMask(offset, size, <buffer>, <mask buffer>)
    if (c[1] < 0x420000 && c[2] <= 0x80)
      for (uint32_t i = 0; i < c[2] / 4; ++i) {
        uint32_t value = m.read32(c[4] + i * 4);
        if (id == 0x0002) {
          const uint32_t mask = m.read32(c[6] + i * 4), at = c[1] + i * 4;
          const uint32_t old = at >= 0x400000 && (at - 0x400000) / 4 < kRegisterWords ? registers_[(at - 0x400000) / 4] : 0;
          value = (old & ~mask) | (value & mask);
        }
        write_register(c[1] + i * 4, value);
      }
    reply();
    return true;
  case 0x0003: // WriteHWRegRepeat(offset, size, <buffer>)
    for (uint32_t i = 0; i < c[2] / 4; ++i) write_register(c[1], m.read32(c[4] + i * 4));
    reply();
    return true;
  case 0x0004: { // ReadHWRegs(offset, size) into a static buffer
    for (uint32_t i = 0; i < c[2] / 4; ++i) {
      const uint32_t at = c[1] + i * 4;
      const uint32_t value = at >= 0x400000 && (at - 0x400000) / 4 < kRegisterWords ? registers_[(at - 0x400000) / 4] : 0;
      m.write32(c[4] + i * 4, value);
    }
    reply();
    return true;
  }
  case 0x0005: { // SetBufferSwap(screen, active, left, right, stride, format)
    const uint32_t screen = c[1], active = c[2];
    if (screen < 2) {
      if (screen == 0) note_top(physical(c[3]), physical(c[4]));
      const uint32_t lcd = kLcd[screen];
      registers_[(lcd + (active ? kBLeft : kALeft)) / 4] = physical(c[3]);
      registers_[(lcd + (active ? kBRight : kARight)) / 4] = physical(c[4]);
      registers_[(lcd + kStride) / 4] = c[5];
      registers_[(lcd + kFormat) / 4] = c[6];
      registers_[(lcd + kSelect) / 4] = active & 1;
    }
    reply();
    return true;
  }
  case 0x0006: // SetCommandList(address, size)
    drain();
    pn_command_list(engine_, physical(c[1] & ~7u), c[2] & ~3u);
    interrupt(kP3d);
    reply();
    return true;
  case 0x0008: // FlushDataCache(address, size): the CPU wrote what the GPU will read
    if (threaded_ || deferring(engine_interp_)) { // in its place among the lists: asked for here, it waited for the list the worker was running
      Job job{};
      job.id = 0x108, job.d[0] = physical(c[1]), job.d[1] = c[2];
      { std::lock_guard<std::mutex> hold(jobs_mutex_); jobs_.push_back(job), ++pending_, image_over_.store(false, std::memory_order_relaxed); }
      jobs_wake_.notify_one();
    } else {
      Timed t{kind_seconds[1]};
      const auto at = std::chrono::steady_clock::now();
      pn_cpu_flushed(engine_, physical(c[1]), c[2]);
      static const bool log = std::getenv("PN_LOG_SLOW") != nullptr;
      const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - at).count();
      if (log && ms > 8) std::fprintf(stderr, "[host] slow flush %08x +%x: %.0f ms%c", c[1], c[2], ms, 10);
    }
    reply();
    return true;
  case 0x0009: // InvalidateDataCache(address, size): the CPU will read what the GPU wrote
    drain(); // what the GPU wrote: all of it
    { Timed t{kind_seconds[2]}; pn_sync_for_cpu(engine_, physical(c[1]), c[2]); }
    reply();
    return true;
  case 0x001F: // StoreDataCache
  case 0x000A: // RegisterInterruptEvents
  case 0x0010: case 0x0011: case 0x0019: case 0x001A: case 0x001B: case 0x001C: case 0x001E:
    reply();
    return true;
  case 0x000B: // SetLcdForceBlack(u8)
    force_black_ = (c[1] & 0xFF) != 0;
    reply();
    return true;
  case 0x000C: // TriggerCmdReqQueue
    if (!outdrawn()) run_ring();
    reply();
    return true;
  case 0x0012: reply(1, 0); return true; // GetPerfLog
  case 0x0013: { // RegisterInterruptRelayQueue(flags, _, event) -> thread index, shared memory
    event_ = kernel_.resolve(c[3]);
    if (!block_) {
      block_ = std::make_shared<SharedMemory>();
      block_->size = kSharedSize;
      block_->physical = kernel_.allocate(Kernel::kBase, kSharedSize, false);
      std::memset(m.physical(block_->physical, kSharedSize), 0, kSharedSize);
    }
    block_handle_ = kernel_.add_handle(block_); // a new handle each time: a game may have closed the last one
    // 0x2A07 with success: the GPU was already set up (as Zakuro, the title skips its own setup)
    c[0] = header(id, 2, 2), c[1] = 0x2A07, c[2] = 0, c[3] = 0, c[4] = block_handle_;
    return true;
  }
  case 0x0014: event_.reset(), reply(); return true; // UnregisterInterruptRelayQueue
  case 0x0015:                                         // TryAcquireRight
  case 0x0016:                                         // AcquireRight
  case 0x0017: reply(); return true;                   // ReleaseRight
  case 0x0018: { // ImportDisplayCaptureInfo -> per screen: left and right framebuffers, format, stride
    // the screens' registers hold physical addresses; the game wants its own: VRAM at 0x1F000000,
    // FCRAM at the linear heap's
    auto virtual_of = [linear = kernel_.linear_base()](uint32_t p) {
      if (p >= 0x18000000 && p < 0x18600000) return p - 0x18000000 + 0x1F000000;
      if (p >= 0x20000000 && p < 0x28000000) return p - 0x20000000 + linear;
      return p;
    };
    const auto s = screens();
    c[0] = header(id, 9, 0), c[1] = kOk;
    for (int i = 0; i < 2; ++i) {
      const uint32_t address = virtual_of(s[i].address);
      c[2 + 4 * i] = address, c[3 + 4 * i] = address; // no 3D: the right eye's is the left's
      c[4 + 4 * i] = s[i].format, c[5 + 4 * i] = s[i].stride;
    }
    return true;
  }
  default: return false;
  }
}

// ---- save states ----
// with the kernel's lock and the worker drained (drain): its queue empty, every interrupt out

void Gsp::collect(Writer& w) { w.id(block_), w.id(event_); }

void Gsp::save(Writer& w) {
  const auto at = w.begin("GSP ");
  w.put(w.id_of(block_.get())), w.put(w.id_of(event_.get())), w.put(block_handle_);
  w.put(uint8_t(held_)), w.put(uint8_t(force_black_)), w.put(uint8_t(1)) /* a flag gone, its byte kept for the saves made before */, w.put(made_top_);
  w.put(made_bottom_.load()), w.put(made_top_any_.load()), w.put(made_top_right_.load());
  w.vec(top_left_), w.vec(top_right_), w.raw(&waiting_, sizeof waiting_), w.put(has_waiting_);
  w.end(at);
}

bool Gsp::load(Reader& r) {
  if (!r.section("GSP ")) return false;
  block_ = r.object_as<SharedMemory>(r.get<uint32_t>()), event_ = r.object(r.get<uint32_t>());
  r.get(block_handle_);
  held_ = r.get<uint8_t>(), force_black_ = r.get<uint8_t>(), r.get<uint8_t>();
  r.get(made_top_);
  made_bottom_ = r.get<uint32_t>(), made_top_any_ = r.get<uint32_t>(), made_top_right_ = r.get<uint32_t>();
  r.vec(top_left_), r.vec(top_right_), r.raw(&waiting_, sizeof waiting_), r.get(has_waiting_);
  return r.section_done("GSP ");
}

} // namespace host
