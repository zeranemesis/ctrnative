#pragma once

#include "memory.hpp"

#include <array>
#include <memory>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace host {

// Engine-level decoupled interpolation ("Ship of Harkinian" pattern):
// Game logic (procCalc_) stays fixed at native 30/60 Hz while the game's own render pass (procDraw_) runs at
// display refresh rate (e.g. 144 Hz), interpolating real engine objects (Camera, Models, Skeleton bones, Lights,
// GPU particles, 2D layouts) by their exact guest RAM pointers rather than guessing from GPU draw calls.
class EngineInterp {
public:
  struct Quat {
    float x, y, z, w;
  };
  struct Mtx34 {
    float m[3][4];
    Quat q;
    float s[3];
    float t[3];
    bool rigid = false;
    bool mirrored = false;
  };
  struct Mtx44 {
    float m[4][4];
  };
  struct Vec4 {
    float v[4];
  };

  explicit EngineInterp(Memory& memory);

  // Target display rate from CTRN_ENGINE_HZ / CTRN_FPS / F1 menu (0 = disabled / Original).
  double target_hz() const { return target_hz_.load(std::memory_order_relaxed); }
  double native_tick_hz() const { return native_tick_hz_; }
  uint32_t subframes() const { return subframes_.load(std::memory_order_relaxed); }
  void set_target_hz(double hz);
  bool enabled() const { return target_hz_.load(std::memory_order_relaxed) > 0.0; }
  void request_reset() { reset_requested_.store(true, std::memory_order_relaxed); } // a save state put back
  void mark_used_by_game() { used_by_game_.store(true, std::memory_order_relaxed); }
  bool used_by_game() const { return used_by_game_.load(std::memory_order_relaxed); }
  bool active() const { return enabled() && in_frame_; }
  bool cmdlist_mode() const { return enabled() && cmdlist_mode_; }
  bool pure_replay() const { return enabled() && pure_replay_; }
  bool palettes_only() const { return palettes_only_; }
  // What the game's step (procCalc_) writes into the command list itself (Mario Kart 7: its particles) is in the
  // step's first image only: kept as the game's own bytes (no host marks, calc_raw), and written again at the
  // head of each further image's list before the game draws it.
  bool calc_raw() const { return calc_raw_; }
  // The camera placed at the image's time only in what is sent to the GPU, the game's memory left as the step
  // made it (Mario Kart 7 multiplies camera and objects itself while drawing: with a camera moved in its memory,
  // each product was of a camera between two steps and an object at the last one, and the kart slid against
  // the camera on every image but the step's last). Every matrix it sends is then placed by its own address.
  void set_camera_at_send(bool on) { camera_at_send_ = on; }
  void set_exact(bool on) { exact_ = on; }
  // a step whose images the game draws itself: the lists are not paired by rank any more (left on by a replayed step
  // before it, the pairing placed the matrices of the images drawn a second time, one step late)
  void drawn_by_game() { cmdlist_mode_ = false, palettes_only_ = false, but_matrices_ = false, vectors_only_ = false, arrays_only_ = false; }
  // the game draws each image and the lists run go through the list pass for their bone palettes only (native 51, 8)
  void drawn_by_game_palettes() { cmdlist_mode_ = true, palettes_only_ = true, but_matrices_ = false, vectors_only_ = false, arrays_only_ = false, pure_replay_ = false; }
  // the game draws each image, every matrix and palette placed by the natives, and the list pass blends only what the
  // game writes once a step that no native sees: the 1-2 vec4 uniforms (fades), the panel blocks and the vertex arrays
  // (native 51, 11: Level-5's Yo-kai Watch, its fades a colour sent once a step)
  void drawn_by_game_vectors() { drawn_by_game_palettes(), but_matrices_ = true, vectors_only_ = true; }
  // native 51, 12: the vertex arrays alone (particles, trails), the game's values followed by their address
  void drawn_by_game_arrays() { drawn_by_game_vectors(), arrays_only_ = true; }
  // the same, the list pass blending all but the 3x4 and 4x4 matrices (native 51, 9): the vertex arrays, vectors and
  // panel blocks the game writes once a step (Mario Party The Top 100's ropes), and the matrices the game copies into
  // its list itself (a one-bone palette, its size a 3x4's); the ones the natives write are theirs to place
  void drawn_by_game_but_matrices() { drawn_by_game_palettes(), but_matrices_ = true; }
  // the places the natives wrote matrices at, kept for the whole step (native 51, 10): each image's list lies apart and
  // runs after all the step's draws (Pokemon Rumble World); forgotten at each image's start, the list pass blended a
  // second time what the natives had placed and each image showed the one before
  void set_placed_by_step(bool on) { placed_by_step_ = on; }
  // The images of a step the game draws and runs at once, at its draw (natives 51, 8 and 9): on the console, that
  // step's list runs at the next step's end and its picture is shown at the end of the one after, a step later than
  // these images reach the queue. The queue holds each of them that long (main.cpp's engine pacer), as the console.
  void set_hold_step(bool on) { hold_step_ = on; }
  double hold_seconds() const { return hold_step_ && native_tick_hz_ > 0.0 ? 1.0 / native_tick_hz_ : 0.0; }
  bool exact() const { return exact_; }
  // How often the queued images are to be shown: the display's rate when they are one per refresh (exact),
  // else the count of images per step times the game's rate.
  double pace_hz() const;
  // The rates as they really are, for an exact game's images (one per refresh of the display). The game's steps: its
  // rate is named 60 or 30 a second and is the host's refresh, 59.83 a second as the console's (or the display's own
  // when the host follows it). The display's: what the host measured (set_display_hz), 118.6 on a display called
  // 120, when it is the rate asked for. Counted on the names, a 60-step game made 143.6 images a second for a 144 Hz
  // display, one picture shown twice every 2.5 s.
  void set_display_hz(double hz) { display_hz_.store(hz, std::memory_order_relaxed); }
  double real_display_hz() const;
  double real_tick_hz() const;
  void camera_sent() { if (camera_at_send_) restore_ram(); }
  void calc_begin() {
    mark(1);
    work_from_ = Clock::now();
    work_from_set_ = true;
    calc_raw_ = enabled();
    step_busy_.store(exact_, std::memory_order_relaxed);
  }
  // exact: is the game between a step's update and its last image? The host's refresh waits a few milliseconds
  // for it then. Measured in Mario Kart 7: a step of three images ended 0.3 ms after the refresh and the game
  // waited the whole next one (a 33 ms step), though two steps together took well under two refreshes.
  // Games whose step holds several refreshes (30 steps a second) and those not in exact_: only at the step's last
  // refresh, within 8 ms of the step's end (Super Mario 3D Land on the Thor: 3 % of its steps ended a millisecond
  // or two late and lasted 50 ms).
  // the game's override says it goes to wait for the refresh (native 74): the refresh held back for the step's
  // end may come. Without it the step counted as ended at its last image shown, the refresh came while the game
  // still had its list to start, and the game, waiting for the next one, lost a whole refresh all the same.
  // the game's override draws the bottom screen at a step's last image only (native 75): the host shows the last
  // bottom picture made, not the one of the buffers the game swaps to
  // the game's step, as many refreshes long (native 81): its rate from the next step on, not measured
  void set_step_refreshes(uint32_t q) { told_q_ = q; }
  void set_bottom_kept() { bottom_kept_.store(true, std::memory_order_relaxed); }
  bool bottom_kept() const { return enabled() && bottom_kept_.load(std::memory_order_relaxed); }
  // the game's override puts each image back in the buffers the game will swap to a step later (native 54, r0 = 7):
  // the host shows the top screen's picture the last transfer made, not the one of the buffers the game swaps to
  void set_top_made() { top_made_.store(true, std::memory_order_relaxed); }
  bool top_made() const { return enabled() && top_made_.load(std::memory_order_relaxed); }
  void step_waiting(uint32_t counted = 0, uint32_t needed = 0) {
    told_counted_ = counted, told_needed_ = needed;
    step_told_ = true, step_busy_.store(false, std::memory_order_relaxed);
    told_ms_ = std::chrono::duration<float, std::milli>(Clock::now() - tick_time_).count();
    told_ns_.store(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count(), std::memory_order_relaxed);
  }
  // CTRN_ENGINE_SKIP_LOG: the host's refreshes, as ms into the step under way (the last two)
  void note_refresh() {
    const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
    refresh_ms_[0] = refresh_ms_[1].load(), refresh_ms_[1] = static_cast<float>((now - step_from_ns_.load()) / 1e6);
    last_refresh_ns_.store(now, std::memory_order_relaxed);
  }
  bool step_busy() const {
    if (!step_busy_.load(std::memory_order_relaxed)) return false;
    if (exact_) return true;
    const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
    const int64_t since = now - step_from_ns_.load(std::memory_order_relaxed), step = static_cast<int64_t>(1e9 / native_tick_hz_);
    return since > step - 8000000 && since < step + 8000000; // not for a step stuck or long over (a loading)
  }

  void calc_end(uint32_t from, uint32_t to);
  void calc_replay(uint32_t cursor_addr);
  uint32_t cur_sub_idx() const { return cur_sub_idx_; }
  bool in_intermediate() const { return active() && !is_last_; }
  float alpha() const { return alpha_; }
  bool is_last() const { return is_last_; }

  // Called by host main.cpp to present the newly rendered framebuffer immediately after each sub-frame.
  // mode: 0 = double-buffered, 1 = immediate Mailbox, 2 = queued metronomic GPU pacing ring.
  void set_present_callback(std::function<void(float alpha, bool is_last, int mode)> cb) { on_present_ = std::move(cb); }
  // Called by host main.cpp to toggle picanative's static-texture fast path during intermediate sub-frames.
  void set_subframe_mode_callback(std::function<void(bool active)> cb) { on_subframe_mode_ = std::move(cb); }
  // only on a change: the call waits for the renderer, which may be running the list before
  void set_subframe_mode(bool on) {
    if (on != subframe_mode_ && on_subframe_mode_) on_subframe_mode_(subframe_mode_ = on);
  }
  bool subframe_mode_ = false;
  void set_fixed_step(bool fixed) { fixed_step_ = fixed; }
  bool fixed_step() const { return fixed_step_; }
  // CTRN_ENGINE_AHEAD=1 (Super Mario 3D Land's override asks, native 79): the game draws an image while the one
  // before's list runs on Gsp's worker. The list sent last is then left alone by what this mode patches in memory
  // around a draw (the particles' places, found in past lists): the worker may be reading it.
  bool draw_ahead() const {
    static const bool on = std::getenv("CTRN_ENGINE_AHEAD") != nullptr;
    return on && enabled();
  }
  std::function<void()> on_wait_list; // the game goes to wait for that list (fixed step: it is run to its end first)
  std::function<void(uint32_t, const uint32_t*)> on_quiet_job; // native 80: Gsp::run_quiet
  bool waiting_list = false;          // from then to the image's present
  // an image that is not its step's last is drawn and the game has not said it waits for it: its list is sent in
  // that time and runs while the next image is drawn (CTRN_TEST_GPU_DEFER keeps it until the wait)
  bool list_flying() const { return draw_ahead() && in_frame_ && !is_last_ && drawn_ && !waiting_list; }

  // Called right after procCalc_() completes a logic tick. Returns number of sub-frames to render for this tick.
  uint32_t tick_start(bool cmdlist_mode = false);

  // Command-list level PICA200 VSH float32 matrix/palette interpolation (Grezzo / Game Freak / HAL / Good-Feel):
  // Called by Gsp::run_ring() right before/after pn_command_list() with the physical address.
  bool cmdlist_begin(uint32_t phys_addr, uint32_t size);
  void cmdlist_end();
  // the memory a patched list needs put back, taken to be put back after its run elsewhere (the GPU worker)
  struct Restore {
    std::vector<std::array<uint32_t, 3>> spans; // physical address, offset in blob, size
    std::vector<uint8_t> blob;
  };
  std::shared_ptr<Restore> cmdlist_take();
  void cmdlist_restore(const Restore& r);

  // Called right before procDraw_() for sub-frame `sub` of `count`.
  // Temporarily patches active Camera matrices in guest RAM when !is_last so lights, billboards, and culling
  // all see the exact interpolated camera.
  void subframe_begin(uint32_t sub, uint32_t count);

  // Called right after procDraw_() returns. Restores any temporarily patched guest RAM bytes.
  void subframe_end();

  // Called right after waitDrawDone_() + nngxSwapbuffers: presents the newly published sub-frame.
  // mode: 0 = double-buffered, 1 = immediate Mailbox, 2 = queued metronomic GPU pacing ring,
  // 3 = double-buffered (the image shown is the one drawn before) into the queued ring.
  void subframe_present(int mode = 0);

  // Generic PICA VSH float uniform matrix/palette interpolator (Grezzo OoT3D / MM3D, etc.).
  void vsh_uniform_begin(uint32_t reg_idx, uint32_t vec4_count, uint32_t src_va, uint32_t sp, uint32_t lr);
  void vsh_uniform_end();
  // `count` words the game is about to send from `address`, on their way between the two steps until vsh_uniform_end():
  // followed by that address, or by `name` when they are a copy on the stack. kind 1: RGBA8 words; 0: rows of 4 floats
  // of texture matrices (a water's scroll); 2: any floats (places, colours, times), those that jump left at the step's.
  void values_begin(uint32_t address, uint32_t count, uint32_t kind, uint32_t name);
  static bool jumps(float by, float before); // a value that moved by `by`, `before` at the step before
  // A piece of command list the game's step wrote (its effects), about to be drawn: each draw's values (its emitter's
  // time, place, colours) on their way between the two steps until the image's end, followed by the draw's vertex buffer.
  void effect_list(uint32_t address, uint32_t bytes);
  static std::vector<int> same_particles(const std::vector<uint32_t>& before, const std::vector<uint32_t>& now, uint32_t per);
  // Record PICA VSH float uniforms baked into command buffers during GameState::Update/Draw (before RenderFrame).
  void vsh_record_baked(uint32_t cmd_dst, uint32_t reg_idx, uint32_t vec4_count, uint32_t src_va, uint32_t sp, uint32_t lr);

  // Called right after nngxStartCmdlist (GPU execution done) + unlockGfx: computes exact sleep duration to hit
  // the next 144 Hz slot without double-counting GPU render time, and sets skip_to_last if budget is nearly spent.
  // by_first_refresh: the game's own image must be drawn before the step's first refresh (native 63, r0 'RF1')
  uint64_t subframe_pace(bool& skip_to_last, bool by_first_refresh = false);

  // True native-Hz frame pacing (ZERO interpolation): presents the freshly drawn native frame immediately
  // and returns exact metronomic sleep_ns to hit target_hz_.
  uint64_t native_frame_pace();

  // Camera registration from nw::gfx setCamera(ctx, camera, force).
  void note_camera(uint32_t camera_ptr);

  // Interpolate light world-space vec4 before view-matrix multiply (0x254208).
  void light_mul_begin(uint32_t caller_lr, uint32_t vec4_addr);
  void light_mul_end();

  // Save/restore GPU particle emitter state across intermediate sub-frames (0x2eeb6c).
  void ptcl_emitter_begin(uint32_t emitter_ptr);
  void ptcl_emitter_end(uint32_t emitter_ptr);

  // Adjust continuous GPU particle uTime float in 0x2efc44 on intermediate sub-frames.
  void ptcl_time_begin(uint32_t time_vec_addr);
  void ptcl_time_end(uint32_t time_vec_addr);

  // Interpolate 2D HUD (nw::lyt::Layout::Draw, 0x002B8038) Pane trees (mGlbMtx + mGlbAlpha) at 144 Hz.
  // layout_ptr: a nw::lyt::Layout, or with `root_pane` its root pane itself (Mario Kart 7's draw is given the pane)
  void lyt_layout_begin(uint32_t layout_ptr, bool root_pane = false);
  // one pane about to be drawn by itself, its 3x4 matrix and its opacity there (a later nw::lyt); until lyt_layout_end()
  void lyt_pane_begin(uint32_t pane, uint32_t mtx_addr, uint32_t alpha_addr);
  void lyt_layout_end();

  // Track CPU particles (sead::Ptcl, 0x002ED470 parent / 0x002EC5DC child) baked into command buffers during procCalc_.
  void cpu_ptcl_begin(uint32_t emitter_ptr, uint32_t cmd_start, bool is_child);
  void cpu_ptcl_end(uint32_t cmd_end);

  // Intercept nw::gfx / sead::Ptcl / nw::lyt matrix command writers directly by exact guest RAM source pointer.
  // key: the name the game's override gives a matrix sent from a copy on the stack (its address there tells nothing)
  bool write_mtx34_cmd(uint32_t dst, uint32_t src, uint32_t header, uint32_t sp, uint32_t lr = 0, uint32_t key = 0);
  bool write_mtx34_data(uint32_t dst, uint32_t src, uint32_t sp, uint32_t lr = 0, uint32_t key = 0);
  bool write_mtx44_cmd(uint32_t dst, uint32_t src, uint32_t header, uint32_t sp);

  void report() const;

private:
  struct SavedBytes {
    uint32_t addr;
    std::vector<uint8_t> bytes;
  };
  struct SavedEmitter {
    uint32_t addr;
    uint8_t bytes[0xA0];
  };
  struct CpuPtclState {
    int32_t age;
    float v[6]; // z, y, x, sy, sx, alpha
  };
  struct CpuPtclPatch {
    uint32_t cmd_addr;
    float prev[6];
    float curr[6];
  };
  struct PendingCpuPtclCall {
    uint32_t cmd_start;
    struct Item {
      uint32_t ptr;
      int32_t age;
      float px, py, pz;
      float p0x, p0y, p0z;
    };
    std::vector<Item> items;
  };

  static bool decompose(const float m[3][4], Quat& q, float s[3], float t[3], bool& mirrored);
  static Quat slerp(const Quat& a, const Quat& b, float alpha);
  static void compose(const Quat& q, const float s[3], const float t[3], bool mirrored, float out[3][4]);
  static Mtx34 make_mtx34(const float m[3][4]);
  static void interp_mtx34(const Mtx34& a, const Mtx34& b, float alpha, float out[3][4]);
  static bool is_heap_addr(uint32_t addr, uint32_t sp);

  void lyt_pane(uint32_t pane, uint32_t mtx_addr, uint32_t alpha_addr);
  void patch_ram(uint32_t addr, const void* data, size_t size);
  void restore_ram();

  Memory& memory_;
  std::atomic<double> target_hz_{0.0};
  std::atomic<double> display_hz_{0.0}; // measured by the host, 0 when not
  double native_tick_hz_ = 30.0;
  std::atomic<uint32_t> subframes_{1};
  std::atomic<bool> used_by_game_{false};
  std::atomic<bool> reset_requested_{false};
  bool fixed_step_ = false;
  bool ahead_ = false; // the image shown last was the one before the one drawn (present 6)
  bool drawn_ = false; // between an image's draw (subframe_end) and the next one's
  bool in_frame_ = false;
  bool is_last_ = true;
  // exact_ (asked by the game's override, Mario Kart 7): the images of a step are one per refresh of the display
  // that falls in it, each at that refresh's place in the step's time (1 = the game's own state, always the
  // last): 2 or 3 at 144 Hz for a game at 60, never 3 every time (180 a second, of which the display dropped 36,
  // unevenly). When no refresh falls at the step's end, the last one is drawn for the engine's own bookkeeping
  // and not shown (hidden_last_).
  bool exact_ = false;
  // exact: steps left with one image each after a step that took too long (the game's own rate comes first:
  // drawing several images a step in a scene too heavy for it slowed the race itself)
  uint32_t single_steps_ = 0;
  uint32_t calm_steps_ = 1000; // steps since a cap on the images ended
  int last_q_ = 0, same_q_ = 0; // the last step's length in refreshes, and how many steps running were as long (tick_start)
  // how many images those steps keep: 2 first (measured in Mario Kart 7's start of race, three images overran
  // the step by under a millisecond and two fit), 1 if a step is late again while at 2
  uint32_t image_cap_ = 2;
  uint32_t slow_steps_ = 0;  // steps in a row whose images between were given up, too long (subframe_pace)
  bool gave_up_now_ = false; // this step's were
  // One late step alone is a hiccup (a texture loaded) and changes nothing; a second within a second lowers the
  // cap. The cap is raised again only when the step's measured work (update to last image shown, without the wait
  // for the display) says one more image fits: trying blindly cost a 33 ms step every half second.
  uint32_t since_late_ = 1000;
  std::atomic<bool> step_busy_{false};
  std::atomic<int64_t> step_from_ns_{0};
  bool step_told_ = false; // this game's override calls step_waiting()
  std::atomic<bool> bottom_kept_{false}, top_made_{false};
  float told_ms_ = 0;
  uint32_t told_q_ = 0;
  uint32_t told_counted_ = 0, told_needed_ = 0; // the game's own count of refreshes since its last step, and a step's
  std::atomic<int64_t> told_ns_{0};
  std::atomic<int64_t> refresh_due_ns_{0}, refresh_period_ns_{0};
 public:
  // when the game last said it goes to wait (steady clock, ns): the refresh comes 1.5 ms after it at the earliest
  int64_t told_ns() const { return told_ns_.load(std::memory_order_relaxed); }
  // the host's next refresh (steady clock, ns) and their period: subframe_pace finds the refresh that ends the step
  void note_refresh_due(int64_t due_ns, int64_t period_ns) {
    refresh_due_ns_.store(due_ns, std::memory_order_relaxed), refresh_period_ns_.store(period_ns, std::memory_order_relaxed);
  }
 private:
  std::atomic<float> refresh_ms_[2] = {};
  std::atomic<int64_t> last_refresh_ns_{0};
  uint32_t cur_count_ = 1; // the step's images, as subframe_begin was told
  // CTRN_ENGINE_SKIP_LOG: when each image of the step began and was shown, ms since the step's start
  float image_from_[12] = {}, image_shown_[12] = {};
  uint32_t images_noted_ = 0;
  double work_s_ = 0.0;
  bool work_from_set_ = false; // by calc_begin; else the step's work is counted from tick_start
  std::chrono::steady_clock::time_point work_from_{};
  uint64_t steps_late_ = 0;
  uint64_t ticks_long_ = 0, ticks_timed_ = 0; // steps over 1.25 times the game's own length, of those timed
  double ticks_seconds_ = 0;
  // Is this image placed between two steps? Not the step's last one, except in exact_, where the last one too is
  // at a refresh's place unless that place is the step's end. In exact_ the game's own state is noted on every
  // image (each matrix is read from the game before it is placed): no image is drawn only to note it.
  bool placed() const { return !is_last_ || (exact_ && alpha_ < 0.999f); }
  bool noted() const { return is_last_ || exact_; }
  std::vector<float> tick_alphas_;
  bool hidden_last_ = false, prev_hidden_ = false;
  int shown_sub_ = -1; // the step's last image shown, -1 at the step's start
  double display_phase_ = 0.0; // where the display's next refresh falls in the next step (of a step); 0: not yet
  uint32_t plan_tick(bool single);
  bool cmdlist_mode_ = false;
  bool palettes_only_ = false; // the list pass blends the bone palettes only, the rest placed by the game's draw
  bool but_matrices_ = false;  // with palettes_only_: the list pass blends all but the matrices the natives placed
  bool arrays_only_ = false;   // with vectors_only_: no uniform either, the vertex arrays alone (native 51, 12)
  bool vectors_only_ = false;  // with but_matrices_: no matrix nor palette blended by the list pass (native 51, 11)
  std::atomic<bool> hold_step_{false}; // set_hold_step (read by the pacer's thread)
  std::unordered_set<uint32_t> placed_at_; // but_matrices_: where in the list (physical) the natives put this image's matrices
  bool placed_by_step_ = false;            // set_placed_by_step: placed_at_ holds the whole step's
  bool pure_replay_ = false;
  bool calc_raw_ = false;
  bool camera_at_send_ = false;
  std::vector<uint8_t> calc_cmds_;
  // Open-addressed flat hash map for zero-allocation O(1) cmdlist_mode lookups across ticks.
  template <typename V>
  class FlatMap {
  public:
    void clear() {
      for (uint32_t idx : occupied_) slots_[idx].used = false;
      occupied_.clear();
    }
    bool empty() const { return occupied_.empty(); }
    size_t size() const { return occupied_.size(); }
    void swap(FlatMap& o) noexcept {
      slots_.swap(o.slots_);
      occupied_.swap(o.occupied_);
    }
    const V* find(uint64_t key) const {
      if (slots_.empty()) return nullptr;
      const uint32_t mask = static_cast<uint32_t>(slots_.size() - 1);
      uint32_t idx = static_cast<uint32_t>(hash64(key)) & mask;
      for (;;) {
        const auto& s = slots_[idx];
        if (!s.used) return nullptr;
        if (s.key == key) return &s.val;
        idx = (idx + 1u) & mask;
      }
    }
    V& emplace_or_assign(uint64_t key, const V& val) {
      if ((occupied_.size() + 1u) * 10u >= slots_.size() * 6u) rehash(std::max<size_t>(256u, slots_.size() * 2u));
      const uint32_t mask = static_cast<uint32_t>(slots_.size() - 1);
      uint32_t idx = static_cast<uint32_t>(hash64(key)) & mask;
      for (;;) {
        auto& s = slots_[idx];
        if (!s.used) {
          s.key = key;
          s.val = val;
          s.used = true;
          occupied_.push_back(idx);
          return s.val;
        }
        if (s.key == key) {
          s.val = val;
          return s.val;
        }
        idx = (idx + 1u) & mask;
      }
    }
    uint32_t next_seq(uint64_t key) {
      if ((occupied_.size() + 1u) * 10u >= slots_.size() * 6u) rehash(std::max<size_t>(256u, slots_.size() * 2u));
      const uint32_t mask = static_cast<uint32_t>(slots_.size() - 1);
      uint32_t idx = static_cast<uint32_t>(hash64(key)) & mask;
      for (;;) {
        auto& s = slots_[idx];
        if (!s.used) {
          s.key = key;
          s.val = V{1};
          s.used = true;
          occupied_.push_back(idx);
          return 0u;
        }
        if (s.key == key) {
          const uint32_t cur = static_cast<uint32_t>(s.val);
          s.val = static_cast<V>(cur + 1u);
          return cur;
        }
        idx = (idx + 1u) & mask;
      }
    }

  private:
    struct Slot {
      uint64_t key = 0;
      V val{};
      bool used = false;
    };
    static inline uint64_t hash64(uint64_t k) {
      k ^= k >> 30;
      k *= 0xBF58476D1CE4E5B9ull;
      k ^= k >> 27;
      k *= 0x94D049BB133111EBull;
      return k ^ (k >> 31);
    }
    void rehash(size_t new_cap) {
      std::vector<Slot> next(new_cap);
      const uint32_t mask = static_cast<uint32_t>(new_cap - 1);
      std::vector<uint32_t> next_occ;
      next_occ.reserve(occupied_.size());
      for (uint32_t old_idx : occupied_) {
        const auto& src = slots_[old_idx];
        uint32_t idx = static_cast<uint32_t>(hash64(src.key)) & mask;
        while (next[idx].used) idx = (idx + 1u) & mask;
        next[idx] = src;
        next_occ.push_back(idx);
      }
      slots_.swap(next);
      occupied_.swap(next_occ);
    }
    std::vector<Slot> slots_;
    std::vector<uint32_t> occupied_;
  };

  struct PalSlice {
    uint32_t offset = 0;
    uint32_t count = 0;
  };
  struct SavedPhysSpan {
    uint32_t phys = 0;
    uint32_t offset = 0;
    uint32_t size = 0;
  };
  struct CmdPatch {
    uint32_t phys_w0 = 0;
    uint32_t phys_rest = 0;
    uint16_t nvec4 = 0;
    uint16_t flags = 0; // bit 0: affine44
    uint32_t pal_off = 0;
    Mtx34 prev34{}, curr34{};
    Mtx44 prev44{}, curr44{};
  };
  void stuck_values(uint32_t phys, uint32_t size) const; // CTRN_STUCK (a test)
  struct PassCache {
    uint32_t phys_addr = 0;
    uint32_t size = 0;
    uint32_t patch_start = 0;
    uint32_t patch_count = 0;
    uint32_t hits_in_pass = 0;
    bool valid = false;
  };

  uint32_t cmdlist_pass_idx_ = 0;
  uint32_t cur_sub_idx_ = 0;
  std::vector<uint32_t> scratch_ws_;
  std::vector<SavedPhysSpan> saved_cmdlist_spans_;
  std::vector<uint8_t> saved_cmdlist_blob_;
  FlatMap<Mtx34> prev_cl_mtx34_, curr_cl_mtx34_;
  FlatMap<Mtx44> prev_cl_mtx44_, curr_cl_mtx44_;
  FlatMap<PalSlice> prev_cl_pal_, curr_cl_pal_;
  std::vector<Mtx34> prev_cl_pal_pool_, curr_cl_pal_pool_;
  FlatMap<uint32_t> cl_seq_;
  std::vector<PassCache> pass_cache_;
  std::vector<CmdPatch> active_cmd_patches_;
  std::vector<Mtx34> active_pal_prev_, active_pal_curr_;
  // vertex arrays the game writes each step (particles, sword trails): a draw's array as the step left it, by draw
  // (pass, textures, place among the draws of those textures) and array; bytes kept only once it moved (a new place
  // each step: the game's dynamic buffers), so a still model costs nothing
  struct VtxSnap {
    uint64_t sig = 0;    // the array's layout (stride, size, float fields)
    uint32_t phys = 0;   // where it starts (base + array offset)
    uint32_t off = 0, nbytes = 0, nverts = 0; // its bytes in the pool (nbytes 0: not kept)
    uint64_t hash = 0;   // some of its vertices, to see it written where it stays (0: not looked at)
    uint64_t draw = 0;   // the draw's own vertices (its indices, or its first one and count)
  };
  FlatMap<VtxSnap> prev_cl_vtx_, curr_cl_vtx_;
  std::vector<uint8_t> prev_cl_vtx_pool_, curr_cl_vtx_pool_;
  struct VtxEnt { uint32_t at; float a, b; }; // a float of the array (byte offset) on its way from a to b
  struct VtxPatch { uint32_t phys, nbytes, bytes_off, ent_off, ent_n; };
  std::vector<VtxPatch> active_vtx_patches_;
  std::vector<uint8_t> active_vtx_bytes_; // the step's own bytes of each patched array
  std::vector<VtxEnt> active_vtx_ents_;
  uint64_t cmdlist_hits_ = 0, cmdlist_misses_ = 0, cmdlist_patched_ = 0, cmdlist_fast_hits_ = 0;
  float alpha_ = 1.0f;
  float prev_alpha_ = 1.0f;
  bool prev_is_last_ = true;

  // Timing for smooth real-time sub-frame pacing
  using Clock = std::chrono::steady_clock;
  Clock::time_point tick_time_{};
  Clock::time_point sub_start_{};
  // CTRN_ENGINE_TIMES=1: where a step's time goes, every 60 steps (0 the rest of the game's loop, 1 its update,
  // 2 before the first image, 3 its draw, 4 until the image is ready to show, 5 showing it, 6 the loop's rest
  // after an image that is not the step's last), and each step over 25 ms on its own
  void mark(int next);
  double phase_s_[7] = {}, one_s_[7] = {};
  double step_max_s_ = 0.0;
  int phase_ = 0;
  uint32_t phase_steps_ = 0, phase_images_ = 0;
  Clock::time_point phase_at_{}, step_at_{};
  // when the game read the buttons for the image being shown (an image's age when it reaches the display)
  Clock::time_point image_tick_{}, prev_image_tick_{}, shown_tick_{};
 public:
  Clock::time_point shown_tick() const { return shown_tick_; }
  Clock::time_point image_tick() const { return image_tick_; } // of the image being drawn
 private:
  Clock::time_point next_present_{};
  double tick_period_s_ = 1.0 / 30.0;
  double ema_sub_s_ = 0.004;
#if defined(__ANDROID__)
  bool island_tour_ = false;
#endif
  uint64_t ticks_ = 0;
  uint64_t subframes_drawn_ = 0;
  uint64_t subframes_skipped_ = 0;
  uint64_t mtx34_hits_ = 0, mtx34_misses_ = 0, mtx34_stack_ = 0, mtx34_patched_ = 0;
  uint64_t light_hits_ = 0, ptcl_adjusted_ = 0, lyt_hits_ = 0, cpu_ptcl_hits_ = 0;
  uint64_t vsh_hits_ = 0, vsh_misses_ = 0, vsh_baked_hits_ = 0;

  // Generic VSH float uniform matrix/palette state (Grezzo OoT3D / MM3D)
  std::unordered_map<uint64_t, Mtx34> prev_vsh_mtx34_, curr_vsh_mtx34_;
  std::unordered_map<uint64_t, Mtx44> prev_vsh_mtx44_, curr_vsh_mtx44_;
  struct Values { std::vector<uint32_t> words; std::vector<float> moved; std::vector<int> of; }; // moved: by how much each went the step before; of: same_particles()
  std::unordered_map<uint64_t, Values> prev_values_, curr_values_; // by address and count (values_begin)
  std::unordered_map<uint64_t, Values> prev_effects_, curr_effects_; // by vertex buffer (effect_list)
  std::unordered_set<uint32_t> effect_lists_; // those placed in this image already
  std::unordered_map<uint64_t, std::vector<Mtx34>> prev_vsh_pal_, curr_vsh_pal_;
  std::unordered_map<uint64_t, uint32_t> vsh_seq_;
  std::vector<SavedBytes> saved_vsh_;

  struct BakedVshPatch {
    uint32_t cmd_dst;
    uint32_t vec4_count;
    // type: 3 = mtx34, 4 = mtx44, >=6 = palette of mtx34
    Mtx34 prev34{}, curr34{};
    Mtx44 prev44{}, curr44{};
    std::vector<Mtx34> prev_pal, curr_pal;
  };
  std::unordered_map<uint64_t, Mtx34> prev_baked_34_, building_baked_34_;
  std::unordered_map<uint64_t, Mtx44> prev_baked_44_, building_baked_44_;
  std::unordered_map<uint64_t, std::vector<Mtx34>> prev_baked_pal_, building_baked_pal_;
  std::unordered_map<uint64_t, uint32_t> baked_seq_;
  std::vector<BakedVshPatch> active_baked_patches_, building_baked_patches_;

  // Exact guest-pointer keyed state tables: previous tick vs current tick
  // keyed by the source's address and its use in the image (the n-th matrix sent from it): one address the game
  // fills again for each of its passes (the starters' choice in Pokemon Omega Ruby) is each pass's own matrix, not
  // the last pass's, met in the step before
  std::unordered_map<uint64_t, Mtx34> prev_mtx34_, curr_mtx34_;
  std::unordered_map<uint32_t, uint32_t> mtx34_uses_; // in the image being drawn
  uint64_t mtx34_key(uint32_t src) { return uint64_t{mtx34_uses_[src]++} << 32 | src; }
  std::unordered_map<uint32_t, Mtx44> prev_mtx44_, curr_mtx44_;
  std::unordered_map<uint64_t, Vec4> prev_lights_, curr_lights_;
  struct CamSample {
    Mtx34 view;
    Mtx44 proj;
  };
  // Multi-pass camera tables keyed by camera_ptr, storing unique (view, proj) samples per tick
  std::unordered_map<uint32_t, std::vector<CamSample>> prev_cam_views_, curr_cam_views_;
  std::unordered_set<uint32_t> known_cameras_;
  std::unordered_map<uint32_t, std::array<uint8_t, 48>> patched_mtx34_;
  std::unordered_map<uint32_t, std::array<uint8_t, 64>> patched_mtx44_;
  std::vector<SavedBytes> saved_ram_;

  struct LytPaneState {
    Mtx34 mtx;
    uint8_t alpha;
  };
  // 2D HUD (nw::lyt::Pane) state keyed by exact guest Pane* pointer & per-call restore buffer
  std::unordered_map<uint32_t, LytPaneState> prev_lyt_, curr_lyt_;
  std::vector<SavedBytes> saved_lyt_;

  // CPU particles (sead::Ptcl) state across 30 Hz ticks
  std::unordered_map<uint32_t, CpuPtclState> prev_cpu_ptcl_, building_cpu_ptcl_;
  std::vector<CpuPtclPatch> active_ptcl_patches_, building_ptcl_patches_;
  std::vector<PendingCpuPtclCall> pending_cpu_ptcl_;

  // Per-subframe light call counter and temp restore
  uint32_t light_seq_ = 0;
  uint32_t saved_light_addr_ = 0;
  float saved_light_vec_[4] = {};

  // Particle emitter save/restore stack
  std::vector<SavedEmitter> saved_emitters_;
  uint32_t saved_ptcl_time_addr_ = 0;
  float saved_ptcl_time_val_ = 0.0f;
  bool has_saved_ptcl_time_ = false;

  std::unordered_map<uint32_t, uint64_t> stack_callers_;
  std::function<void(float, bool, int)> on_present_;
  std::function<void(bool)> on_subframe_mode_;
  Clock::time_point native_next_frame_{};
  bool native_pace_init_ = false;
};

} // namespace host
