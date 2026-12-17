#pragma once

// gsp::Gpu, natively: the GX command ring, the screens, the interrupts, with
// picanative drawing (its engine and its SDL3 window) and no emulator between.
#include "engine_interp.hpp"
#include "kernel.hpp"

#include <picanative/api.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

namespace host {

class Gsp {
public:
  // the engine reaches the game's physical memory directly
  Gsp(Kernel& kernel, pn_engine* engine);
  ~Gsp();
  void set_engine_interp(EngineInterp* interp) { engine_interp_ = interp; }
  // is the right eye's picture shown (anaglyph, side by side)? When not, a transfer into a framebuffer that is only
  // ever the top screen's right one is not made: Super Mario 3D Land fills both with the 3D off, and the second
  // transfer was a tenth of the rendering thread on the AYN Thor. CTRN_KEEP_RIGHT_EYE=1: made as before.
  void set_stereo(bool shown) { stereo_ = shown; }
  // A picture is made: its transfers are done (the bottom screen's is the last of an image). With show_pictures set
  // (a game's override asked: native 54, r0 = 4), called with the screens as those transfers leave them, from the
  // thread that ran them: the picture is shown at once, not when the game swaps its buffers an image later.
  std::function<void(const std::array<pn_screen, 2>&)> on_picture;
  // the bottom screen as the last transfer to it left it (EngineInterp::bottom_kept)
  void last_bottom(std::array<pn_screen, 2>& s) const {
    if (const uint32_t made = made_bottom_.load(std::memory_order_relaxed)) s[1].address = s[1].right = made;
  }
  // the top screen as the last transfers to it left it (EngineInterp::top_made), each eye its own
  // shortcut: an eye drawn into the left one's picture (no transfer of its own) stays the one the game swapped to, a step
  // behind with the 3D on; to pair by its place in the picture if a game does that
  void last_top(std::array<pn_screen, 2>& s) const {
    const uint32_t made = made_top_any_.load(std::memory_order_relaxed), right = made_top_right_.load(std::memory_order_relaxed);
    if (made) s[0].address = made, s[0].right = !stereo_ ? made : right ? right : s[0].right;
  }
  std::atomic<bool> show_pictures{false};

  // a request to the service (with the kernel's lock); false when not there yet
  bool handle(Thread& thread, uint32_t* command);

  // the screens refresh: the pictures set for them are taken, a ring held for
  // it runs, the vertical blank interrupts go out (with the kernel's lock)
  void vblank();
  // the game's own cache flush (the kernel's): as its FlushDataCache, in its place among the lists
  void cpu_flushed(uint32_t address, uint32_t size);
  // seconds spent in the GPU's requests and refreshes (picanative's work, with the kernel's lock)
  double engine_seconds = 0;
  // the longest of them and how many took over 8 ms, since the host last read them: what holds a picture back
  double engine_longest = 0;
  uint64_t engine_long = 0;
  // by kind (CTRN_SVC_STATS): command lists, FlushDataCache, InvalidateDataCache, transfers and fills, refreshes
  std::map<std::array<uint32_t, 3>, std::pair<uint64_t, double>> transfer_kinds; // count, seconds
  uint64_t refreshes_not_queued = 0; // a refresh's interrupt not queued: the one before it was still waiting
  double kind_seconds[7] = {}; // ..., 5 display transfers, 6 texture copies (3 fills only)
  // what the window shows (with the kernel's lock)
  std::array<pn_screen, 2> screens() const;
  void apply_framebuffer_updates();
  // an image is shown: the worker sleeps at once instead of looking for the next request (the next image's is
  // milliseconds away: 2.5 ms of a core looked away 120 times a second on the AYN Thor, the battery's)
  void image_over() { image_over_.store(true, std::memory_order_relaxed), left_made_.store(false, std::memory_order_relaxed); }
  void drain(); // with the kernel's lock: every request waiting is done and its interrupts are out
  // with the kernel's lock: a request of the queue (id, its 7 words) run now, none of its interrupts given to the game: an
  // image added between two steps, which the console never drew (native 80). id 0x100: the memory at d[0] (d[1] bytes)
  // kept aside, 0x101: put back, for what the added images draw over and the game's own run still reads
  void run_quiet(uint32_t id, const uint32_t* d);
  // save states (savestate.hpp): collect names its kernel objects, save and load its state
  void collect(class Writer& w);
  void save(class Writer& w);
  bool load(class Reader& r);

private:
  bool quiet_ = false; // run_quiet: the request's interrupts dropped
  std::vector<uint8_t> quiet_kept_; uint32_t quiet_kept_at_ = 0;
  enum Interrupt : uint8_t { kPsc0, kPsc1, kPdc0, kPdc1, kPpf, kP3d, kDma };
  void interrupt(Interrupt id);
  void run_ring();
  bool outdrawn();
  void write_register(uint32_t offset, uint32_t value);
  uint32_t physical(uint32_t address) const;
  uint32_t shared() const { return block_ ? block_->mapped_at : 0; }

  // CTRN_GPU_THREAD=1: the ring's command lists, fills, transfers and copies run on a thread of their own, as the
  // console's GPU runs beside its CPU: the game goes on with its next image meanwhile and is told of each end by
  // the same interrupts. Measured on the AYN Thor: one thread did 95 % of the work, 57 % of it these requests.
  // Not in fixed step (the order of things would depend on the machine), not for a list the engine mode patches
  // in memory around its run (those run at once, after the ones waiting).
  struct Job {
    uint32_t id;
    uint32_t d[7];
    bool skip;
    bool right; // a transfer to the right eye's picture only
    uint32_t top; // a copy (0x04) to the top screen's picture: which
    std::shared_ptr<EngineInterp::Restore> put_back; // a list the engine mode patched: its memory, put back after its run
  };
  void execute(const Job& job);  // a request's work and its interrupts (post)
  void post(Interrupt id);       // at once, or kept for the kernel's lock when on the worker
  void work();                   // the worker
  void deliver();                // with the kernel's lock: the interrupts the worker kept
  bool threaded_ = false;
  std::thread worker_;
  std::mutex jobs_mutex_;
  std::condition_variable jobs_wake_, jobs_idle_;
  std::deque<Job> jobs_;
  std::vector<Interrupt> ended_;
  bool working_ = false;
  std::atomic<bool> leaving_{false}, has_ended_{false};
  std::atomic<int> pending_{0}; // jobs_'s size, read without its lock
  std::atomic<bool> left_made_{false}; // this image's top picture went to a framebuffer the game named
  std::atomic<bool> image_over_{false}; // an image was just shown: no request follows for milliseconds (image_over)

  Kernel& kernel_;
  pn_engine* engine_;
  EngineInterp* engine_interp_ = nullptr;
  std::shared_ptr<SharedMemory> block_;
  uint32_t block_handle_ = 0;
  std::shared_ptr<Object> event_;
  // 0x1EF00000.., the LCD and transfer engines: the physical registers' page (Memory::kGpuIo)
  static constexpr uint32_t kRegisterWords = Memory::kGpuIoSize / 4;
  uint32_t* registers_;
  bool held_ = false, force_black_ = false;
  bool stereo_ = false;
  uint32_t made_top_ = 0; // the top screen's picture the last transfer made (physical)
  std::atomic<uint32_t> made_bottom_{0}, made_top_any_{0}, made_top_right_{0}; // the last pictures made, without show_pictures too
  std::vector<uint32_t> top_left_, top_right_; // the top screen's framebuffers the game named, physical
  void note_top(uint32_t left, uint32_t right);
  bool right_only(uint32_t output) const;
  bool right_eye(uint32_t output) const;
  void note_copy(Job& job) const;
  std::array<std::pair<uint32_t, uint32_t>, 2> waiting_{};
  std::array<bool, 2> has_waiting_{};
};

} // namespace host
