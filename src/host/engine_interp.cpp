#include "engine_interp.hpp"
#include "profiler.hpp"

#include <bit>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#if defined(__ANDROID__)
#include <dlfcn.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace host {

EngineInterp::EngineInterp(Memory& memory) : memory_(memory) {
#if defined(__ANDROID__)
  island_tour_ = std::getenv("CTRN_MPIT_DIRECT") != nullptr;
#endif
  if (const char* thz = std::getenv("CTRN_ENGINE_TICK_HZ")) {
    const double v = std::atof(thz);
    if (v >= 15.0 && v <= 120.0) native_tick_hz_ = v;
  }
  tick_period_s_ = 1.0 / native_tick_hz_;
  double initial_hz = 0.0;
  if (const char* hz = std::getenv("CTRN_ENGINE_HZ")) {
    initial_hz = std::clamp(std::atof(hz), 0.0, 360.0);
  } else if (const char* fps = std::getenv("CTRN_FPS")) {
    if (std::strcmp(fps, "original") != 0 && std::strcmp(fps, "Original") != 0)
      initial_hz = std::clamp(std::atof(fps), 0.0, 360.0);
  }
  set_target_hz(initial_hz);
  if (const char* sub = std::getenv("CTRN_ENGINE_SUBFRAMES")) {
    const int n = std::atoi(sub);
    if (n >= 1 && n <= 12) subframes_.store(static_cast<uint32_t>(n), std::memory_order_relaxed);
  }
  if (enabled()) {
    std::printf("[engine-interp] enabled: target %.1f Hz (native %.1f Hz -> %u sub-frames per game tick)\n",
                target_hz(), native_tick_hz_, subframes_.load(std::memory_order_relaxed));
    std::fflush(stdout);
  }
}

void EngineInterp::set_target_hz(double hz) {
  hz = std::clamp(hz, 0.0, 360.0);
  if (hz <= 0.0 || hz <= native_tick_hz_ + 1.0) {
    target_hz_.store(0.0, std::memory_order_relaxed);
    subframes_.store(1u, std::memory_order_relaxed);
    reset_requested_.store(true, std::memory_order_relaxed);
    return;
  }
  display_phase_ = 0.0;
  const uint32_t subs =
      static_cast<uint32_t>(std::clamp(static_cast<int>(std::ceil(hz / native_tick_hz_ - 0.05)), 2, 12));
  subframes_.store(subs, std::memory_order_relaxed);
  target_hz_.store(hz, std::memory_order_relaxed);
  reset_requested_.store(true, std::memory_order_relaxed);
}

bool EngineInterp::decompose(const float m[3][4], Quat& q, float scale[3], float trans[3], bool& mirrored) {
  float u[3][3];
  for (int i = 0; i < 3; ++i) {
    for (int k = 0; k < 4; ++k)
      if (!std::isfinite(m[i][k])) return false;
    const float len = std::sqrt(m[i][0] * m[i][0] + m[i][1] * m[i][1] + m[i][2] * m[i][2]);
    if (!(len > 1e-5f && len < 1e5f)) return false;
    scale[i] = len;
    trans[i] = m[i][3];
    const float inv = 1.0f / len;
    u[i][0] = m[i][0] * inv, u[i][1] = m[i][1] * inv, u[i][2] = m[i][2] * inv;
  }
  auto dot3 = [](const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
  if (std::fabs(dot3(u[0], u[1])) > 0.02f || std::fabs(dot3(u[0], u[2])) > 0.02f || std::fabs(dot3(u[1], u[2])) > 0.02f)
    return false;
  const float cx = u[1][1] * u[2][2] - u[1][2] * u[2][1];
  const float cy = u[1][2] * u[2][0] - u[1][0] * u[2][2];
  const float cz = u[1][0] * u[2][1] - u[1][1] * u[2][0];
  const float det = u[0][0] * cx + u[0][1] * cy + u[0][2] * cz;
  if (std::fabs(det) < 0.96f) return false;
  mirrored = det < 0.0f;
  if (mirrored) u[2][0] = -u[2][0], u[2][1] = -u[2][1], u[2][2] = -u[2][2];
  // Orthonormalize into SO(3)
  const float d01 = dot3(u[0], u[1]);
  for (int k = 0; k < 3; ++k) u[1][k] -= d01 * u[0][k];
  const float l1 = std::sqrt(dot3(u[1], u[1]));
  if (!(l1 > 1e-5f)) return false;
  for (int k = 0; k < 3; ++k) u[1][k] /= l1;
  u[2][0] = u[0][1] * u[1][2] - u[0][2] * u[1][1];
  u[2][1] = u[0][2] * u[1][0] - u[0][0] * u[1][2];
  u[2][2] = u[0][0] * u[1][1] - u[0][1] * u[1][0];
  const float trace = u[0][0] + u[1][1] + u[2][2];
  if (trace > 0.0f) {
    const float s = 2.0f * std::sqrt(trace + 1.0f);
    q = {(u[2][1] - u[1][2]) / s, (u[0][2] - u[2][0]) / s, (u[1][0] - u[0][1]) / s, 0.25f * s};
  } else if (u[0][0] > u[1][1] && u[0][0] > u[2][2]) {
    const float s = 2.0f * std::sqrt(std::max(1.0f + u[0][0] - u[1][1] - u[2][2], 1e-12f));
    q = {0.25f * s, (u[0][1] + u[1][0]) / s, (u[0][2] + u[2][0]) / s, (u[2][1] - u[1][2]) / s};
  } else if (u[1][1] > u[2][2]) {
    const float s = 2.0f * std::sqrt(std::max(1.0f + u[1][1] - u[0][0] - u[2][2], 1e-12f));
    q = {(u[0][1] + u[1][0]) / s, 0.25f * s, (u[1][2] + u[2][1]) / s, (u[0][2] - u[2][0]) / s};
  } else {
    const float s = 2.0f * std::sqrt(std::max(1.0f + u[2][2] - u[0][0] - u[1][1], 1e-12f));
    q = {(u[0][2] + u[2][0]) / s, (u[1][2] + u[2][1]) / s, 0.25f * s, (u[1][0] - u[0][1]) / s};
  }
  const float ql = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
  if (!(ql > 1e-6f)) return false;
  q.x /= ql, q.y /= ql, q.z /= ql, q.w /= ql;
  return true;
}

EngineInterp::Quat EngineInterp::slerp(const Quat& a, const Quat& b_in, float alpha) {
  Quat b = b_in;
  float d = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
  if (d < 0.0f) b = {-b.x, -b.y, -b.z, -b.w}, d = -d;
  d = std::clamp(d, -1.0f, 1.0f);
  Quat r;
  if (d > 0.9995f) {
    r = {a.x + (b.x - a.x) * alpha, a.y + (b.y - a.y) * alpha, a.z + (b.z - a.z) * alpha, a.w + (b.w - a.w) * alpha};
  } else {
    const float theta = std::acos(d);
    const float sin_t = std::sin(theta);
    const float wa = std::sin((1.0f - alpha) * theta) / sin_t;
    const float wb = std::sin(alpha * theta) / sin_t;
    r = {a.x * wa + b.x * wb, a.y * wa + b.y * wb, a.z * wa + b.z * wb, a.w * wa + b.w * wb};
  }
  const float rl = std::sqrt(r.x * r.x + r.y * r.y + r.z * r.z + r.w * r.w);
  if (rl > 1e-12f) r.x /= rl, r.y /= rl, r.z /= rl, r.w /= rl;
  return r;
}

void EngineInterp::compose(const Quat& q, const float scale[3], const float trans[3], bool mirrored, float out[3][4]) {
  const float xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z;
  const float xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z;
  const float wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
  const float s2 = mirrored ? -scale[2] : scale[2];
  out[0][0] = (1.0f - 2.0f * (yy + zz)) * scale[0];
  out[0][1] = 2.0f * (xy - wz) * scale[0];
  out[0][2] = 2.0f * (xz + wy) * scale[0];
  out[0][3] = trans[0];
  out[1][0] = 2.0f * (xy + wz) * scale[1];
  out[1][1] = (1.0f - 2.0f * (xx + zz)) * scale[1];
  out[1][2] = 2.0f * (yz - wx) * scale[1];
  out[1][3] = trans[1];
  out[2][0] = 2.0f * (xz - wy) * s2;
  out[2][1] = 2.0f * (yz + wx) * s2;
  out[2][2] = (1.0f - 2.0f * (xx + yy)) * s2;
  out[2][3] = trans[2];
}

EngineInterp::Mtx34 EngineInterp::make_mtx34(const float m[3][4]) {
  Mtx34 out{};
  std::memcpy(out.m, m, sizeof out.m);
  out.rigid = decompose(m, out.q, out.s, out.t, out.mirrored);
  return out;
}

// A block whose 3x3 rows lean together (over 60 degrees) and whose 3x3 columns too, taking the 3x3 at columns 0-2 and
// at columns 1-3 (some games send the translation first: 175, 0, 0, 1 / -105, 0, 1, 0 / -290, 1, 0, 0), is no
// transform (a turn, a scale, a shear or a projection) but a table sent as a matrix: drawn as it is, never blended.
// Mario Party: The Top 100's text sends its letters' places so (0.96, 32.25, 33, 14 / 1, 34.25, 35, 17 / ...);
// blended, the letters between showed for a picture (the best time under the crown read "7:", "5:3", "3:").
// CTRN_CMDLIST_DIFF=1 (a test): what became of the values that moved, at the first image of each step: kind << 8 | nvec4
// (1 a vec4 uniform, 2 a 4x4, 3 a TEV colour, 4 a uniform of no shape handled) -> {none earlier, left, placed}
static std::map<uint32_t, std::array<uint32_t, 3>> g_moved_dbg;
static const bool g_moved_dbg_on = std::getenv("CTRN_CMDLIST_DIFF") != nullptr;

static bool is_table(const float (*m)[4]) {
  auto leans = [&](bool rows, int c0) {
    for (int i = 0; i < 3; ++i)
      for (int j = i + 1; j < 3; ++j) {
        float d = 0.0f, ni = 0.0f, nj = 0.0f;
        for (int k = 0; k < 3; ++k) {
          const float x = rows ? m[i][c0 + k] : m[k][c0 + i], y = rows ? m[j][c0 + k] : m[k][c0 + j];
          d += x * y, ni += x * x, nj += y * y;
        }
        if (ni > 1e-12f && nj > 1e-12f && d * d > 0.25f * ni * nj) return true;
      }
    return false;
  };
  return leans(true, 0) && leans(false, 0) && leans(true, 1) && leans(false, 1);
}

void EngineInterp::interp_mtx34(const Mtx34& a, const Mtx34& b, float alpha, float out[3][4]) {
  if (std::memcmp(a.m, b.m, sizeof a.m) == 0) {
    std::memcpy(out, b.m, sizeof a.m);
    return;
  }
  // Reject teleports / scene cuts / reused heap allocations (huge jump in translation or > 110 deg rotation)
  const float dx = b.m[0][3] - a.m[0][3], dy = b.m[1][3] - a.m[1][3], dz = b.m[2][3] - a.m[2][3];
  const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
  const float mag = std::max({100.0f, std::fabs(a.m[0][3]), std::fabs(a.m[1][3]), std::fabs(a.m[2][3]),
                              std::fabs(b.m[0][3]), std::fabs(b.m[1][3]), std::fabs(b.m[2][3])});
  // a far jump of the translation alone is no teleport if the point the matrix keeps still (a view's eye: -M3^-1 t)
  // stayed, at the same scale: a camera far from the origin turning fast (Majora's Mask 3D's town) moves its view's
  // translation as much (an object grown 200 times over a step around the same point, Dream Team's white fade, is no camera)
  const auto pivot = [](const float (*m)[4], float e[3], float& det) {
    const float c00 = m[1][1] * m[2][2] - m[1][2] * m[2][1], c01 = m[1][2] * m[2][0] - m[1][0] * m[2][2],
                c02 = m[1][0] * m[2][1] - m[1][1] * m[2][0];
    det = m[0][0] * c00 + m[0][1] * c01 + m[0][2] * c02;
    if (!std::isfinite(det) || std::fabs(det) < 1e-12f) return false;
    const float inv[3][3] = {{c00, m[0][2] * m[2][1] - m[0][1] * m[2][2], m[0][1] * m[1][2] - m[0][2] * m[1][1]},
                             {c01, m[0][0] * m[2][2] - m[0][2] * m[2][0], m[0][2] * m[1][0] - m[0][0] * m[1][2]},
                             {c02, m[0][1] * m[2][0] - m[0][0] * m[2][1], m[0][0] * m[1][1] - m[0][1] * m[1][0]}};
    for (int i = 0; i < 3; ++i) e[i] = -(inv[i][0] * m[0][3] + inv[i][1] * m[1][3] + inv[i][2] * m[2][3]) / det;
    return true;
  };
  const auto too_far = [](float d, float mg) { return !std::isfinite(d) || d > std::max(500.0f, 0.35f * mg); };
  if (too_far(dist, mag)) {
    float ea[3], eb[3], da = 0, db = 0;
    bool still = pivot(a.m, ea, da) && pivot(b.m, eb, db) && std::fabs(da / db - 1.0f) < 0.25f;
    if (still) { // at the matrix's own scale: a picture 7.5 times its size gone 1200 units away (Sticker Star's title,
                 // a sticker from the left edge to the right) moved its point by 160, and crossed the screen
      const float scale = std::cbrt(std::fabs(db));
      for (int i = 0; i < 3; ++i) ea[i] *= scale, eb[i] *= scale;
      still = !too_far(std::sqrt((eb[0] - ea[0]) * (eb[0] - ea[0]) + (eb[1] - ea[1]) * (eb[1] - ea[1]) + (eb[2] - ea[2]) * (eb[2] - ea[2])),
                       std::max({100.0f, std::fabs(ea[0]), std::fabs(ea[1]), std::fabs(ea[2]), std::fabs(eb[0]), std::fabs(eb[1]), std::fabs(eb[2])}));
    }
    if (!still) {
      std::memcpy(out, b.m, sizeof a.m);
      return;
    }
  }
  // a 2D picture on whole pixels (no turn, its size and x, y whole numbers at both steps): on its way, on whole pixels
  // still (Mini-Land's hint text, 128 x 32, rising a pixel every third step: at 106.4 its letters showed grey;
  // a picture has its size as its scale: at 1 x 1 it is a model on whole units (Island Tour's minigame 3455, its blocks))
  const auto on_pixels = [](const float (*m)[4]) {
    for (int i = 0; i < 3; ++i)
      for (int k = 0; k < 4; ++k)
        if ((k < 3 && k != i && m[i][k] != 0.0f) || ((i < 2 || k < 3) && m[i][k] != std::floor(m[i][k]))) return false;
    return m[0][0] != 1.0f || m[1][1] != 1.0f;
  };
  if (on_pixels(a.m) && on_pixels(b.m) && a.m[0][0] == b.m[0][0] && a.m[1][1] == b.m[1][1] && a.m[2][2] == b.m[2][2]) {
    std::memcpy(out, b.m, sizeof a.m);
    for (int i = 0; i < 3; ++i) out[i][3] = a.m[i][3] + (b.m[i][3] - a.m[i][3]) * alpha;
    out[0][3] = std::round(out[0][3]), out[1][3] = std::round(out[1][3]); // its depth as it goes
    return;
  }
  if (a.rigid && b.rigid && a.mirrored != b.mirrored) { // turned over (a sprite facing the other way): at once, moving on;
    std::memcpy(out, b.m, sizeof a.m);                  // blended, it was a sliver halfway (Dream Team's Luigis)
    for (int i = 0; i < 3; ++i) out[i][3] = a.m[i][3] + (b.m[i][3] - a.m[i][3]) * alpha;
    return;
  }
  if (a.rigid && b.rigid && a.mirrored == b.mirrored) {
    float dotq = std::fabs(a.q.x * b.q.x + a.q.y * b.q.y + a.q.z * b.q.z + a.q.w * b.q.w);
    if (dotq < 0.50f) { // > 120 deg jump = camera cut or actor respawn -> snap cleanly
      std::memcpy(out, b.m, sizeof a.m);
      return;
    }
    // Reject sudden large scale pop (e.g. hidden <-> visible 0 -> 1)
    for (int i = 0; i < 3; ++i) {
      const float r = std::max(a.s[i], b.s[i]) / std::max(1e-5f, std::min(a.s[i], b.s[i]));
      if (r > 3.0f) {
        std::memcpy(out, b.m, sizeof a.m);
        return;
      }
    }
    const Quat q = slerp(a.q, b.q, alpha);
    const float sc[3] = {a.s[0] + (b.s[0] - a.s[0]) * alpha, a.s[1] + (b.s[1] - a.s[1]) * alpha,
                         a.s[2] + (b.s[2] - a.s[2]) * alpha};
    const float tr[3] = {a.t[0] + (b.t[0] - a.t[0]) * alpha, a.t[1] + (b.t[1] - a.t[1]) * alpha,
                         a.t[2] + (b.t[2] - a.t[2]) * alpha};
    compose(q, sc, tr, a.mirrored, out);
    return;
  }
  // Not a turn and a scale: blended number by number (a sheared one), unless it is a table (is_table).
  if (is_table(a.m) || is_table(b.m)) {
    std::memcpy(out, b.m, sizeof a.m);
    return;
  }
  for (int i = 0; i < 3; ++i)
    for (int k = 0; k < 4; ++k) out[i][k] = a.m[i][k] + (b.m[i][k] - a.m[i][k]) * alpha;
}

bool EngineInterp::is_heap_addr(uint32_t addr, uint32_t sp) {
  if (addr < 0x00400000u || addr >= 0x38000000u) return false;
  // Stack on 3DS lives around 0x0FFFFFFF; exclude anything within 128 KiB of current SP
  if (sp >= 0x00020000u && addr >= sp - 0x00020000u && addr <= sp + 0x00020000u) return false;
  return true;
}

void EngineInterp::patch_ram(uint32_t addr, const void* data, size_t size) {
  SavedBytes sb;
  sb.addr = addr;
  sb.bytes.resize(size);
  memory_.read(addr, sb.bytes.data(), static_cast<uint32_t>(size));
  saved_ram_.push_back(std::move(sb));
  memory_.write(addr, data, static_cast<uint32_t>(size));
  if (size == 48) {
    std::array<uint8_t, 48> b{};
    std::memcpy(b.data(), data, 48);
    patched_mtx34_[addr] = b;
  } else if (size == 64) {
    std::array<uint8_t, 64> b{};
    std::memcpy(b.data(), data, 64);
    patched_mtx44_[addr] = b;
  }
}

void EngineInterp::restore_ram() {
  for (auto it = saved_ram_.rbegin(); it != saved_ram_.rend(); ++it)
    memory_.write(it->addr, it->bytes.data(), static_cast<uint32_t>(it->bytes.size()));
  saved_ram_.clear();
  patched_mtx34_.clear();
  patched_mtx44_.clear();
}

uint32_t EngineInterp::tick_start() {
  if (!enabled()) return 1;
  if (!work_from_set_) work_from_ = Clock::now(), mark(1); // a game without kEngineCalc: its step starts here (CTRN_ENGINE_TIMES)
  work_from_set_ = false;
  step_from_ns_.store(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count(), std::memory_order_relaxed);
  step_busy_.store(true, std::memory_order_relaxed);
  placed_at_.clear();
  if (reset_requested_.exchange(false, std::memory_order_relaxed)) {
    prev_mtx34_.clear();
    curr_mtx34_.clear();
    prev_mtx44_.clear();
    curr_mtx44_.clear();
    image_mtx44_.clear();
    prev_lights_.clear();
    curr_lights_.clear();
    prev_cam_views_.clear();
    curr_cam_views_.clear();
    prev_lyt_.clear();
    curr_lyt_.clear();
    prev_vsh_mtx34_.clear();
    curr_vsh_mtx34_.clear();
    prev_vsh_mtx44_.clear();
    curr_vsh_mtx44_.clear();
    prev_vsh_pal_.clear();
    curr_vsh_pal_.clear();
    prev_values_.clear();
    curr_values_.clear();
    prev_effects_.clear();
    curr_effects_.clear();
    prev_cl_mtx34_.clear();
    curr_cl_mtx34_.clear();
    prev_cl_mtx44_.clear();
    curr_cl_mtx44_.clear();
    prev_cl_pal_.clear();
    curr_cl_pal_.clear();
    prev_cl_pal_pool_.clear();
    curr_cl_pal_pool_.clear();
    prev_cl_vtx_.clear();
    curr_cl_vtx_.clear();
    prev_cl_vtx_pool_.clear();
    curr_cl_vtx_pool_.clear();
    pass_cache_.clear();
    active_cmd_patches_.clear();
    active_pal_prev_.clear();
    active_pal_curr_.clear();
    active_vtx_patches_.clear();
    active_vtx_bytes_.clear();
    active_vtx_ents_.clear();
    active_baked_patches_.clear();
  }
  const auto now = Clock::now();
  // the game's own word on its step's length (native 81: 1 to 3 refreshes), taken at once, in fixed step too: Fire
  // Emblem Awakening's menus step 30 times a second, its map 60; measured, the change came 24 steps late, never in
  // fixed step, and on Android not at all to a slower rate than the one it started with
  if (told_q_ >= 1 && told_q_ <= 3 && static_cast<int>(60.0 / native_tick_hz_ + 0.5) != static_cast<int>(told_q_)) {
    native_tick_hz_ = 60.0 / told_q_;
    image_cap_ = 0, single_steps_ = 0, same_q_ = 0;
    set_target_hz(target_hz());
  }
  if (ticks_ > 0 && !fixed_step_) {
    const double dt = std::chrono::duration<double>(now - tick_time_).count();
    if (dt > 0.008 && dt < 0.050) tick_period_s_ = std::clamp(tick_period_s_ * 0.85 + dt * 0.15, 0.0120, 0.0360);
    // exact: the step's own length; measured, one late step lengthened it, the time allowed for images grew with
    // it, and the game stayed at half its rate
    // The game's own step, when it is not the one it was started with: a 60-step game plays some scenes at 30 (Kirby
    // Triple Deluxe's opening: three images a step made 90 a second) and a 30-step one some at 60 (Pokemon Alpha
    // Sapphire's title: images planned for a step twice as long, 136 gaps in 50 s). Told from the steps themselves:
    // as many refreshes long (1, 2 or 3), 24 times running. A longer step counts only when the game was idle at its
    // end (its last image done a refresh before): one the host was too slow for is no other rate.
    // CTRN_ENGINE_TICK_FIXED=1: the rate it was started with, always.
    static const bool tick_fixed = std::getenv("CTRN_ENGINE_TICK_FIXED") != nullptr;
    if (exact_ && !tick_fixed && !told_q_ && dt < 0.25) {
      const int64_t period_ns = refresh_period_ns_.load(std::memory_order_relaxed);
      const double refresh_s = period_ns > 0 ? static_cast<double>(period_ns) * 1e-9 : 1.0 / 59.834;
      const int q = static_cast<int>(dt / refresh_s + 0.5), now_q = static_cast<int>(60.0 / native_tick_hz_ + 0.5);
      // the step's work over: its last image shown, or sooner the game's word that it waits for the refresh (native 74:
      // the four main Pokemon games run their own image's list only after that refresh, shown 26 ms into a 33 ms step,
      // and stayed counted at 60 steps a second after their title, one image a step)
      const double last_ms = std::min(images_noted_ ? double(image_shown_[images_noted_ - 1]) : 0.0,
                                      told_ms_ >= 0.0f ? double(told_ms_) : 1e9);
      // The host's refreshes held on the display's (Android): a step that misses its refresh by a hair lasts one more,
      // as on the console, and looks idle at its end. Taken for a slower game, the images were planned for the longer
      // step and the game stayed there (Pokemon Alpha Sapphire on the AYN Thor: 20 steps a second for 30, the
      // processor half idle). There, no slower than the rate the game was started with.
#if defined(__ANDROID__)
      static const int started_q = now_q;
      // ... unless the step's last image was made two milliseconds and more before the refresh the game would have
      // gone on at: it then waited for a later one by itself (Kirby Triple Deluxe's opening, 30 steps a second in a
      // 60-step game: refused, its images filled 30 % of the refreshes)
      const bool slower_allowed = q <= started_q || last_ms < (q - 1) * refresh_s * 1000.0 - 2.0;
#else
      const bool slower_allowed = true;
#endif
      const bool counts = q >= 1 && q <= 3 && (q <= now_q || (slower_allowed && last_ms < (dt - 0.9 * refresh_s) * 1000.0));
      same_q_ = counts && q == last_q_ ? same_q_ + 1 : 0;
      last_q_ = q;
      if (same_q_ >= 24 && q != now_q) {
        native_tick_hz_ = 60.0 / q;
        image_cap_ = 0, single_steps_ = 0, same_q_ = 0;
        set_target_hz(target_hz());
        std::fprintf(stderr, "[engine-interp] the game steps %.0f times a second now: %u images a step at most%c", native_tick_hz_,
                     subframes_.load(std::memory_order_relaxed), 10);
      }
    }
    if (exact_) tick_period_s_ = 1.0 / native_tick_hz_;
    ++since_late_;
    if (dt < 0.25) ++ticks_timed_, ticks_seconds_ += dt, ticks_long_ += dt > 1.25 / native_tick_hz_;
    static const bool long_log = std::getenv("CTRN_ENGINE_SKIP_LOG") != nullptr;
    if (long_log && dt < 0.25 && dt > 1.25 / native_tick_hz_) {
      std::fprintf(stderr, "[engine-long] %.1f ms, said waiting at %.1f (%u refreshes counted of %u), refreshes at %.1f and %.1f:", dt * 1000, told_ms_,
                   told_counted_, told_needed_, refresh_ms_[0].load(), refresh_ms_[1].load());
      for (uint32_t k = 0; k < images_noted_; ++k) std::fprintf(stderr, " %.1f-%.1f", image_from_[k], image_shown_[k]);
      std::fprintf(stderr, "%c", 10);
    }
    if (dt > 0.05 && dt < 2) profiler::spike(dt); // CTRN_PROFILE: where a long step went
    // over three steps long: a loading, not a step with too many images. Nor is one whose images were all shown within
    // the step's own time: the game itself took long then (a short loading, a scene set up), and fewer images after it
    // only left gaps (a 30-step game showed 100 images a second for 4 s after each such step)
    const bool images_late = images_noted_ > 0 && image_shown_[images_noted_ - 1] > 1000.0 / native_tick_hz_;
    if (exact_ && images_late && dt > 1.4 / native_tick_hz_ && dt < 3.0 / native_tick_hz_) {
      // counted in the game's steps of a second (60 and 120 steps were 1 and 2 s of a 60-step game, twice that of a
      // 30-step one)
      const uint32_t second = std::max(1u, static_cast<uint32_t>(native_tick_hz_ + 0.5));
      if (since_late_ < second) {
        // fewer images a step for a while, counted from the step's own: two thirds of them, then a third (2 then 1
        // of a 60-step game's 3 at 144 Hz, 4 then 2 of a 30-step game's 5, and of a 60-step game's 2 at 120 Hz 2, that is all
        // of them, then 1: rounded down the first level was 1 of 2 at once, and the game stayed at 60 images a second: capped at 2 and 1 whatever the game, a
        // 30-step game fell to less than half its images)
        const uint32_t full = std::max(1u, static_cast<uint32_t>(std::ceil(target_hz() / native_tick_hz_ - 1e-3)));
        const uint32_t some = std::max(1u, (full * 2 + 2) / 3), few = std::max(1u, (full + 1) / 3); // some: rounded up
        // a first time after two seconds without a cap: a quarter second at the first level (a scene set up, a first
        // draw: 1 to 3 s of fewer images after each left gaps in bursts on a PC that kept up); late again within it or
        // soon after, the levels and their lengths as before
        if (single_steps_ == 0 && calm_steps_ > 2 * second) image_cap_ = some, single_steps_ = std::max(2u, second / 4);
        else image_cap_ = single_steps_ > 0 ? few : some, single_steps_ = image_cap_ == few ? second : 2 * second;
        calm_steps_ = 0;
      }
      since_late_ = 0;
      ++steps_late_;
    }
  }
  tick_time_ = now;
  told_ms_ = -1.0f; // a new step: not said waiting yet
  next_present_ = now;
  // The images' places in the step are counted from the refresh the step began at, not from here (the game's update
  // has run since: 3 to 4 ms). Counted from here, the last image began 25 ms after the update's end and ended past
  // the step's own end: measured on the AYN Thor, every step 34.2 ms long for 33.4, 2 % of the pictures shown twice.
  if (const int64_t refresh = last_refresh_ns_.load(std::memory_order_relaxed)) {
    const auto at = Clock::time_point(std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds(refresh)));
    if (at < now && now - at < std::chrono::milliseconds(12)) next_present_ = at;
  }
  ++ticks_;

  // Previous tick's committed state becomes prev_*; clear curr_* for this tick's final sub-frame
  prev_mtx34_.swap(curr_mtx34_);
  curr_mtx34_.clear();
  prev_mtx44_.swap(curr_mtx44_);
  curr_mtx44_.clear();
  prev_lights_.swap(curr_lights_);
  curr_lights_.clear();
  prev_cam_views_.swap(curr_cam_views_);
  curr_cam_views_.clear();
  prev_lyt_.swap(curr_lyt_);
  curr_lyt_.clear();
  // Commit CPU particles baked during procCalc_() into active patches for this tick's sub-frames
  prev_cpu_ptcl_.swap(building_cpu_ptcl_);
  building_cpu_ptcl_.clear();
  active_ptcl_patches_.swap(building_ptcl_patches_);
  building_ptcl_patches_.clear();
  pending_cpu_ptcl_.clear();
  prev_vsh_mtx34_.swap(curr_vsh_mtx34_);
  curr_vsh_mtx34_.clear();
  prev_vsh_mtx44_.swap(curr_vsh_mtx44_);
  curr_vsh_mtx44_.clear();
  prev_vsh_pal_.swap(curr_vsh_pal_);
  curr_vsh_pal_.clear();
  prev_values_.swap(curr_values_);
  curr_values_.clear();
  prev_effects_.swap(curr_effects_);
  curr_effects_.clear();
  prev_cl_mtx34_.swap(curr_cl_mtx34_);
  curr_cl_mtx34_.clear();
  prev_cl_mtx44_.swap(curr_cl_mtx44_);
  curr_cl_mtx44_.clear();
  prev_cl_pal_.swap(curr_cl_pal_);
  curr_cl_pal_.clear();
  prev_cl_pal_pool_.swap(curr_cl_pal_pool_);
  curr_cl_pal_pool_.clear();
  prev_cl_vtx_.swap(curr_cl_vtx_);
  curr_cl_vtx_.clear();
  prev_cl_vtx_pool_.swap(curr_cl_vtx_pool_);
  curr_cl_vtx_pool_.clear();
  pass_cache_.clear();
  active_cmd_patches_.clear();
  active_pal_prev_.clear();
  active_pal_curr_.clear();
  active_vtx_patches_.clear();
  active_vtx_bytes_.clear();
  active_vtx_ents_.clear();
  prev_baked_34_.swap(building_baked_34_);
  building_baked_34_.clear();
  prev_baked_44_.swap(building_baked_44_);
  building_baked_44_.clear();
  prev_baked_pal_.swap(building_baked_pal_);
  building_baked_pal_.clear();
  active_baked_patches_.swap(building_baked_patches_);
  building_baked_patches_.clear();
  baked_seq_.clear();

  in_frame_ = true;
  mtx34_uses_.clear();
  // On the very first tick we have no prev_* yet: render 1 full frame to populate prev_*
  // (not in exact_, where the game's state is noted on every image: a screen with nothing of these to follow, as
  // Mario Kart 7's loading screen, a logo and a wheel turning, stayed at one image a step, 60 a second)
  if (!exact_ && prev_mtx34_.empty() && prev_cam_views_.empty() && prev_vsh_mtx34_.empty() && prev_vsh_mtx44_.empty() &&
      prev_vsh_pal_.empty() && prev_cl_mtx34_.empty() && prev_cl_mtx44_.empty() && prev_cl_pal_.empty() &&
      active_baked_patches_.empty())
    return plan_tick(true);
  return plan_tick(false);
}

double EngineInterp::real_display_hz() const {
  const double hz = target_hz(), measured = display_hz_.load(std::memory_order_relaxed);
  // only when it is the rate asked for, a little off: on a display of another rate the one asked is kept
  return hz > 0.0 && measured > hz * 0.97 && measured < hz * 1.03 ? measured : hz;
}

double EngineInterp::real_tick_hz() const {
  const int64_t period = refresh_period_ns_.load(std::memory_order_relaxed);
  if (period <= 0) return native_tick_hz_; // no host loop telling (a fixed-step run): the names
  const double host = 1e9 / static_cast<double>(period);
  return host > 57.0 && host < 63.0 ? native_tick_hz_ * host / 60.0 : native_tick_hz_; // CTRN_VBLANK_HZ: a rate of its own
}

double EngineInterp::pace_hz() const {
  const double hz = target_hz();
  if (exact_ && hz > 0.0) return real_display_hz();
  // Match the real host refresh / game production rate (e.g. 29.658 * 4 = 118.632 Hz on AYN Thor's 118.632 Hz
  // panel instead of nominal 120.0 Hz, which drained the queue faster than the game produced frames every 0.73 s!).
  const double real_prod = real_tick_hz() * static_cast<double>(std::max(1u, subframes()));
  if (hz > 0.0 && real_prod > 0.0 && std::abs(real_prod - hz) < hz * 0.05) return real_prod;
  return std::max({hz, real_prod, 60.0});
}

uint32_t EngineInterp::plan_tick(bool single) {
  tick_alphas_.clear();
  hidden_last_ = false;
  const double hz = target_hz();
  const uint32_t subs = std::max(1u, subframes_.load(std::memory_order_relaxed));
  if (single) {
    tick_alphas_.push_back(1.0f);
    return 1;
  }
  if (!exact_ || hz <= 0.0 || std::getenv("CTRN_ENGINE_SUBFRAMES")) {
    for (uint32_t k = 0; k < subs; ++k) tick_alphas_.push_back(static_cast<float>(k + 1) / static_cast<float>(subs));
    return subs;
  }
  const double refresh = real_tick_hz() / real_display_hz(); // a refresh of the display, of a step: both as they really are
  double at = display_phase_ > 0.0 ? display_phase_ : refresh;
  for (; at <= 1.0 + 1e-3 && tick_alphas_.size() < 12; at += refresh) tick_alphas_.push_back(static_cast<float>(std::min(at, 1.0)));
  display_phase_ = at - 1.0;
  if (single_steps_ == 0) ++calm_steps_;
  if (!gave_up_now_) slow_steps_ = 0; // the step before kept all its images
  gave_up_now_ = false;
  if (single_steps_ > 0) {
    if (--single_steps_ == 0) {
      // back up by one level whatever the step's work was (it counts the wait for the queue too: 7 ms a step on the
      // AYN Thor, and a game capped at 1 image of 2 stayed there 10 s and more, 60 images a second); if the images
      // come late again the cap comes back
      if (const uint32_t full = std::max(1u, static_cast<uint32_t>(std::ceil(hz / native_tick_hz_ - 1e-3)));
          image_cap_ < std::max(1u, (full * 2 + 2) / 3))
        image_cap_ = std::max(1u, (full * 2 + 2) / 3), single_steps_ = static_cast<uint32_t>(native_tick_hz_ + 0.5); // back up by one level
    }
    if (tick_alphas_.size() > image_cap_) {
#if defined(__ANDROID__)
      if (island_tour_ && image_cap_ > 1) {
        // Space the surviving poses across the step instead of keeping
        // only its tail (e.g. 1/2, 1 instead of 3/4, 1 at two images).
        tick_alphas_.resize(image_cap_);
        for (uint32_t k = 0; k < image_cap_; ++k)
          tick_alphas_[k] = static_cast<float>(k + 1) / image_cap_;
      } else
#endif
        tick_alphas_.erase(tick_alphas_.begin(), tick_alphas_.end() - image_cap_);
    }
  }
  if (tick_alphas_.empty()) tick_alphas_.push_back(1.0f);
  else if (tick_alphas_.back() >= 0.98f) tick_alphas_.back() = 1.0f;
  else if (single_steps_ == 0) // no refresh at the step's end: the last one an image between the two steps as the others, the
    // step's own drawn after it, not shown (shown at 0.83 of the step, Gates to Infinity's walk was a pixel ahead there
    // and still at the next step's first; while the images are capped, as before)
    tick_alphas_.push_back(1.0f), hidden_last_ = true;
  return static_cast<uint32_t>(tick_alphas_.size());
}

void EngineInterp::mark(int next) {
  static const bool on = std::getenv("CTRN_ENGINE_TIMES") != nullptr;
  if (!on) return;
  const auto now = Clock::now();
  phase_s_[phase_] += std::chrono::duration<double>(now - phase_at_).count();
  one_s_[phase_] += std::chrono::duration<double>(now - phase_at_).count();
  phase_at_ = now;
  phase_ = next;
  if (next == 3) ++phase_images_;
  if (next != 1) return;
  step_max_s_ = std::max(step_max_s_, std::chrono::duration<double>(now - step_at_).count());
  if (now - step_at_ > std::chrono::milliseconds(25) && now - step_at_ < std::chrono::milliseconds(100))
    std::fprintf(stderr, "[engine-late] %zu images: rest %.2f update %.2f draw %.2f ready %.2f show %.2f between %.2f, cap %u for %u, %u since late, work %.2f%c", tick_alphas_.size(),
                 one_s_[0] * 1000, one_s_[1] * 1000, one_s_[3] * 1000, one_s_[4] * 1000, one_s_[5] * 1000, one_s_[6] * 1000, image_cap_, single_steps_, since_late_, work_s_ * 1000, 10);
  for (double& p : one_s_) p = 0.0;
  step_at_ = now;
  if (++phase_steps_ < 60) return;
  std::fprintf(stderr, "[engine-times] ms a step: rest %.2f update %.2f before %.2f draw %.2f ready %.2f show %.2f between %.2f, longest step %.2f, %u images%c",
               phase_s_[0] * 1000 / 60, phase_s_[1] * 1000 / 60, phase_s_[2] * 1000 / 60, phase_s_[3] * 1000 / 60,
               phase_s_[4] * 1000 / 60, phase_s_[5] * 1000 / 60, phase_s_[6] * 1000 / 60, step_max_s_ * 1000, phase_images_, 10);
  for (double& p : phase_s_) p = 0.0;
  step_max_s_ = 0.0;
  phase_steps_ = phase_images_ = 0;
}

void EngineInterp::calc_end(uint32_t from, uint32_t to) {
  mark(2);
  calc_raw_ = false;
  calc_cmds_.clear();
  if (!enabled() || to <= from || to - from > (4u << 20) || (to - from) % 4u) return;
  calc_cmds_.resize(to - from);
  memory_.read(from, calc_cmds_.data(), to - from);
}

void EngineInterp::calc_replay(uint32_t cursor_addr) {
  if (!enabled() || calc_cmds_.empty()) return;
  const uint32_t at = memory_.read32(cursor_addr);
  memory_.write(at, calc_cmds_.data(), static_cast<uint32_t>(calc_cmds_.size()));
  memory_.write32(cursor_addr, at + static_cast<uint32_t>(calc_cmds_.size()));
}

void EngineInterp::subframe_begin(uint32_t sub, uint32_t count) {
  mark(3);
  if (!placed_by_step_) placed_at_.clear();
  drawn_ = false;
  image_tick_ = tick_time_;
  sub_start_ = Clock::now();
  cur_sub_idx_ = sub;
  cur_count_ = count;
  if (sub < 12) image_from_[sub] = std::chrono::duration<float, std::milli>(Clock::now() - tick_time_).count(), images_noted_ = sub + 1;
  is_last_ = (sub + 1 >= count);
  alpha_ = count == tick_alphas_.size() ? tick_alphas_[sub] : is_last_ ? 1.0f : static_cast<float>(sub + 1) / static_cast<float>(count);
  light_seq_ = 0;
  mtx34_uses_.clear();
  image_mtx44_.clear();
  cmdlist_pass_idx_ = 0;
  saved_cmdlist_spans_.clear();
  saved_cmdlist_blob_.clear();
  vsh_seq_.clear();
  effect_lists_.clear();
  placed_arrays_.clear();
  cl_seq_.clear();
  saved_vsh_.clear();
  saved_ram_.clear();
  saved_lyt_.clear();
  patched_mtx34_.clear();
  patched_mtx44_.clear();
  saved_emitters_.clear();
  has_saved_ptcl_time_ = false;
  saved_light_addr_ = 0;

  // CPU particles (sead::Ptcl): the game writes their commands once a step, in a buffer of their own that the image's
  // list jumps to when it runs. This image's place between the two steps is left there until the next image's (put
  // back after the draw, as the rest, the list read the step's own values on every image); the last image's is the
  // step's own, as the game wrote it
  for (const auto& p : active_ptcl_patches_) {
    float out[6];
    for (int k = 0; k < 6; ++k) out[k] = is_last_ ? p.curr[k] : p.prev[k] + (p.curr[k] - p.prev[k]) * alpha_;
    memory_.write(p.cmd_addr, out, sizeof out);
    cpu_ptcl_hits_ += !is_last_;
  }

  if (!is_last_) {
    // Pre-patch single-pass Cameras in guest RAM; multi-pass cameras (e.g. World Map) are matched & patched per-pass in note_camera()!
    for (uint32_t cam : known_cameras_) {
      if (camera_at_send_) break; // placed in note_camera, for the send alone
      const auto it = prev_cam_views_.find(cam);
      if (it == prev_cam_views_.end() || it->second.size() != 1u) continue;
      const CamSample& prev = it->second[0];
      const uint32_t view_addr = cam + 0x148u;
      {
        float cur[3][4];
        memory_.read(view_addr, cur, sizeof cur);
        float out[3][4];
        interp_mtx34(prev.view, make_mtx34(cur), alpha_, out);
        patch_ram(view_addr, out, sizeof out);
      }
      const uint32_t proj_addr = cam + 0x1A8u;
      {
        float cur[4][4];
        memory_.read(proj_addr, cur, sizeof cur);
        float out[4][4];
        bool ok = true;
        for (int i = 0; i < 4 && ok; ++i)
          for (int k = 0; k < 4; ++k) {
            if (!std::isfinite(cur[i][k]) || std::fabs(cur[i][k] - prev.proj.m[i][k]) > 5.0f) {
              ok = false;
              break;
            }
            out[i][k] = prev.proj.m[i][k] + (cur[i][k] - prev.proj.m[i][k]) * alpha_;
          }
        if (ok) patch_ram(proj_addr, out, sizeof out);
      }
    }

    // Patch pre-baked PICA VSH uniform matrices/palettes directly inside command buffer RAM (Grezzo OoT3D / MM3D)!
    // Layout written by f_00307C94: [cmd_dst+0x08] = row0.w; [cmd_dst+0x10..] = row0.z, row0.y, row0.x, row1.w, ...
    for (const auto& bp : active_baked_patches_) {
      auto patch_pica_rows = [&](const float* rows, uint32_t nvec4) {
        uint32_t w0;
        std::memcpy(&w0, &rows[3], 4);
        patch_ram(bp.cmd_dst + 0x08u, &w0, 4);
        std::vector<uint32_t> rest(nvec4 * 4u - 1u);
        std::memcpy(&rest[0], &rows[2], 4);
        std::memcpy(&rest[1], &rows[1], 4);
        std::memcpy(&rest[2], &rows[0], 4);
        for (uint32_t r = 1; r < nvec4; ++r) {
          for (uint32_t k = 0; k < 4; ++k) {
            std::memcpy(&rest[3u + (r - 1u) * 4u + k], &rows[r * 4u + (3u - k)], 4);
          }
        }
        patch_ram(bp.cmd_dst + 0x10u, rest.data(), rest.size() * 4u);
        ++vsh_baked_hits_;
      };
      if (bp.vec4_count == 3u) {
        float out[3][4];
        interp_mtx34(bp.prev34, bp.curr34, alpha_, out);
        if (std::memcmp(out, bp.curr34.m, sizeof out) != 0) patch_pica_rows(&out[0][0], 3u);
      } else if (bp.vec4_count == 4u) {
        float out[4][4];
        auto is_affine_row3 = [](const float r[4]) {
          return std::fabs(r[0]) < 1e-4f && std::fabs(r[1]) < 1e-4f && std::fabs(r[2]) < 1e-4f && std::fabs(r[3] - 1.0f) < 1e-4f;
        };
        bool ok = true;
        if (is_affine_row3(bp.prev44.m[3]) && is_affine_row3(bp.curr44.m[3])) {
          float a34[3][4], b34[3][4], o34[3][4];
          std::memcpy(a34, bp.prev44.m, sizeof a34);
          std::memcpy(b34, bp.curr44.m, sizeof b34);
          interp_mtx34(make_mtx34(a34), make_mtx34(b34), alpha_, o34);
          std::memcpy(out, o34, sizeof o34);
          std::memcpy(out[3], bp.curr44.m[3], 16);
        } else {
          for (int i = 0; i < 4 && ok; ++i) {
            for (int k = 0; k < 4; ++k) {
              const float a = bp.prev44.m[i][k], b = bp.curr44.m[i][k];
              if (!std::isfinite(a) || !std::isfinite(b)) { ok = false; break; }
              const float mag = std::max({5.0f, std::fabs(a), std::fabs(b)});
              if (std::fabs(b - a) > 0.40f * mag) { ok = false; break; }
              out[i][k] = a + (b - a) * alpha_;
            }
          }
        }
        if (ok && std::memcmp(out, bp.curr44.m, sizeof out) != 0) patch_pica_rows(&out[0][0], 4u);
      } else if (bp.vec4_count >= 6u && (bp.vec4_count % 3u) == 0u) {
        const uint32_t nbones = bp.vec4_count / 3u;
        std::vector<float> out_buf(bp.vec4_count * 4u);
        bool changed = false;
        for (uint32_t i = 0; i < nbones; ++i) {
          float out_m[3][4];
          interp_mtx34(bp.prev_pal[i], bp.curr_pal[i], alpha_, out_m);
          if (std::memcmp(out_m, bp.curr_pal[i].m, sizeof out_m) != 0) changed = true;
          std::memcpy(&out_buf[i * 12u], out_m, sizeof out_m);
        }
        if (changed) patch_pica_rows(out_buf.data(), bp.vec4_count);
      }
    }
  }
}

void EngineInterp::subframe_end() {
  mark(4);
  drawn_ = true;
  while (!saved_vsh_.empty()) vsh_uniform_end();
  lyt_layout_end();
  if (has_saved_ptcl_time_) {
    memory_.write(saved_ptcl_time_addr_, &saved_ptcl_time_val_, 4);
    has_saved_ptcl_time_ = false;
  }
  for (auto it = saved_emitters_.rbegin(); it != saved_emitters_.rend(); ++it)
    memory_.write(it->addr, it->bytes, sizeof it->bytes);
  saved_emitters_.clear();
  restore_ram();
  if (is_last_) in_frame_ = false;
}

void EngineInterp::subframe_present(int mode) {
  mark(5);
#if defined(__ANDROID__)
  // Android ADPF Performance Hint for the main game thread (running procCalc_ + procDraw_):
  // Without this, Snapdragon EAS drops the game thread's cores to ~1.65 GHz during svcSleepThread waits,
  // causing 34-68 ms late-frame spikes on heavy 3D levels even at ~45% CPU load.
  {
    using Report = int (*)(void*, int64_t);
    static bool hint_init = false;
    static void* hint_session = nullptr;
    static Report hint_report = nullptr;
    static int32_t hint_tid = 0;
    const int32_t cur_tid = static_cast<int32_t>(gettid());
    if (!hint_init || cur_tid != hint_tid) {
      hint_init = true;
      hint_tid = cur_tid;
      setpriority(PRIO_PROCESS, 0, -8);
      if (void* lib = dlopen("libandroid.so", RTLD_NOW)) {
        const auto manager = reinterpret_cast<void* (*)()>(dlsym(lib, "APerformanceHint_getManager"));
        const auto create = reinterpret_cast<void* (*)(void*, const int32_t*, size_t, int64_t)>(
            dlsym(lib, "APerformanceHint_createSession"));
        hint_report = reinterpret_cast<Report>(dlsym(lib, "APerformanceHint_reportActualWorkDuration"));
        if (manager && create && hint_report) {
          if (void* m = manager()) hint_session = create(m, &hint_tid, 1, 1500000);
        }
        std::fprintf(stderr, "[game-thread] performance hints: %s (tid %d)\n",
                     hint_session ? "on" : "not there", hint_tid);
      }
    }
    if (hint_session && hint_report) {
      const auto now = Clock::now();
      const auto from = (cur_sub_idx_ == 0u && work_from_set_) ? work_from_ : sub_start_;
      int64_t work_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now - from).count();
      if (work_ns < 500000) work_ns = 500000;
      if (work_ns > 30000000) work_ns = 30000000;
      hint_report(hint_session, work_ns);
    }
  }
#endif
  ahead_ = mode == 6;
  waiting_list = false;
  if (mode == 6) { // the image before the one just drawn (drawn while that one's list ran): shown as 5
    const uint32_t before = cur_sub_idx_ ? cur_sub_idx_ - 1 : 0;
    shown_tick_ = image_tick_;
    ++subframes_drawn_;
    if (on_present_) on_present_(before < tick_alphas_.size() ? tick_alphas_[before] : alpha_, false, 5);
    if (before < 12) image_shown_[before] = std::chrono::duration<float, std::milli>(Clock::now() - tick_time_).count();
    mark(6);
    return;
  }
  shown_tick_ = mode > 0 && mode != 3 ? image_tick_ : prev_image_tick_;
  ++subframes_drawn_;
  // the step's last image when no refresh of the display falls on it: drawn, never shown
  // shown all the same when the images just before it were given up (skipped to the last, or not drawn: London 2012's match,
  // 2 images of 5 fit): hidden, the screen kept the step's second image for three refreshes
  const bool hidden = is_last_ && hidden_last_ && shown_sub_ + 2 >= static_cast<int>(cur_count_);
  shown_sub_ = is_last_ ? -1 : static_cast<int>(cur_sub_idx_);
  if (mode > 0 && mode != 3) {
    if (on_present_ && !hidden) on_present_(alpha_, is_last_, mode);
  } else {
    // Double-buffered cmdlists: waitDrawDone_() + nngxSwapbuffers just published the PREVIOUS sub-frame!
    if (on_present_ && !(prev_is_last_ && prev_hidden_)) on_present_(prev_alpha_, prev_is_last_, mode);
  }
  prev_alpha_ = alpha_;
  prev_is_last_ = is_last_;
  prev_hidden_ = hidden;
  prev_image_tick_ = image_tick_;
  if (cur_sub_idx_ < 12) image_shown_[cur_sub_idx_] = std::chrono::duration<float, std::milli>(Clock::now() - tick_time_).count();
  if (is_last_ && !step_told_) step_busy_.store(false, std::memory_order_relaxed);
  if (is_last_) work_s_ = work_s_ * 0.8 + std::chrono::duration<double>(Clock::now() - work_from_).count() * 0.2;
  mark(is_last_ ? 0 : 6);
}

uint64_t EngineInterp::native_frame_pace() {
  ++ticks_;
  ++subframes_drawn_;
  in_frame_ = false;
  cmdlist_mode_ = false;
  if (on_present_) on_present_(1.0f, true, 1);
  if (fixed_step_) return 0;
  const double hz = target_hz_.load(std::memory_order_relaxed);
  if (hz <= 0.0) return 0;
  const auto period = std::chrono::nanoseconds(static_cast<int64_t>(1e9 / hz));
  const auto now = Clock::now();
  if (!native_pace_init_ || now - native_next_frame_ > std::chrono::milliseconds(50)) {
    native_next_frame_ = now + period;
    native_pace_init_ = true;
    return 0;
  }
  const auto target = native_next_frame_;
  native_next_frame_ += period;
  if (target <= now) return 0;
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(target - now).count());
}

uint64_t EngineInterp::subframe_pace(bool& skip_to_last, bool by_first_refresh) {
  skip_to_last = false;
  // ahead_: the image drawn (cur_sub_idx_) is not started yet, its place in the step is what is waited for: as after
  // the image before it in the usual order
  const uint32_t cur_sub_idx_ = this->cur_sub_idx_ - (ahead_ && this->cur_sub_idx_ ? 1 : 0);
  if ((is_last_ && !ahead_) || fixed_step_) return 0;
  const auto now = Clock::now();
  const double sub_dur = std::chrono::duration<double>(now - sub_start_).count();
  if (sub_dur > 0.0002 && sub_dur < 0.030) ema_sub_s_ = ema_sub_s_ * 0.75 + sub_dur * 0.25;
  // Adaptive time-budget guard: reserve enough time for the final sub-frame (is_last, alpha=1.0)
  // so game physics & audio ALWAYS stay locked at exact 30.0 Hz even in heavy 3D levels!
  const double elapsed_s = std::chrono::duration<double>(now - tick_time_).count();
  // CTRN_ENGINE_RESERVE_MS=n: n ms kept back for the step's last image at most, instead of 0.45 of the step
  static const double reserve_ms = std::getenv("CTRN_ENGINE_RESERVE_MS") ? std::atof(std::getenv("CTRN_ENGINE_RESERVE_MS")) : 0.0;
  const double max_reserve = reserve_ms > 0 ? reserve_ms / 1000 : std::min(0.014, tick_period_s_ * 0.45);
  const double reserve_s = std::clamp(ema_sub_s_ * 1.25 + 0.0012, 0.0020, max_reserve);
  // the images left, at the usual time each, would end the step over 2.5 ms late (the refresh waits 3 for a step
  // just ending): the ones between are given up now. Waiting to see cost the whole step: measured on the AYN
  // Thor, a fourth image ending late made the step 50 ms long, 3 % of the steps.
  const uint32_t left = cur_count_ > cur_sub_idx_ + 1 ? cur_count_ - 1 - cur_sub_idx_ : 0;
  // when the images left would end, each started at its place in the step at the earliest (as they are paced below)
  const double place_s = std::min(1.0 / std::max(1.0, target_hz_.load(std::memory_order_relaxed)),
                                  tick_period_s_ / std::max(1u, subframes_.load(std::memory_order_relaxed)));
  double ends_s = elapsed_s;
  for (uint32_t j = cur_sub_idx_ + 1; j < cur_count_; ++j) ends_s = std::max(ends_s, j * place_s) + ema_sub_s_;
  // by when: the host's refresh that ends this step (the first one due past 0.6 of the step: where it falls depends
  // on how long the game's update took before the step was counted from), which waits up to 8 ms for the game;
  // 7.5 of them counted on (on the PC at 144 the fifth image ends 5 to 6 ms past that refresh at every step, by design:
  // 4.8 images a step). Not known (no host loop telling): the step's length and 2.5 ms.
  double by_s = tick_period_s_ + 0.0025;
  if (const int64_t period = refresh_period_ns_.load(std::memory_order_relaxed); period > 0) {
    const int64_t from = step_from_ns_.load(std::memory_order_relaxed), past = from + static_cast<int64_t>(0.6e9 / native_tick_hz_);
    int64_t refresh = refresh_due_ns_.load(std::memory_order_relaxed);
    while (refresh < past) refresh += period;
    while (refresh - period >= past) refresh -= period;
    by_s = static_cast<double>(refresh - from) / 1e9 + 0.0075;
  }
  static const bool no_projection = std::getenv("CTRN_TEST_NO_PROJECTION") != nullptr; // a test's switch
  (void)ends_s, (void)by_s, (void)no_projection; // kept for the log: giving images up on this estimate dropped ones that fitted
  // Given up when the next image and the step's own would not end in time, not when all those left would not: the
  // ones that fit are made first (Animal Crossing walking, an image 6 ms instead of 4 for a moment: 7 ms into the step
  // with 5 left, all those between were given up where 3 fitted; 170 steps of 2 images in 263 s). CTRN_TOO_MANY_ALL=1: all.
  static const bool all_left = std::getenv("CTRN_TOO_MANY_ALL") != nullptr;
  const bool too_many = left >= 2 && elapsed_s + (all_left ? left : 2u) * ema_sub_s_ > tick_period_s_ + 0.0025;
  // CTRN_BUDGET_REFRESH_US=n: the images left given up when they would end later than n microseconds after the
  // refresh that ends the step (negative: before it). For a game whose update comes before its images and whose
  // images are long (each waits for the GPU): it starts counting late and the guard above lets them through. Set
  // to -3000 for the four main Pokemon games on the AYN Thor, where the host's refreshes are held on the display's
  // and a step that passes one lasts a whole refresh more (22 to 28 steps a second for 29.6; 28 to 29 with it).
  // Not by default: the usual time of an image counts its wait for its place too, and Kirby Triple Deluxe, whose
  // images fit, lost half of them (59 a second for 118.6).
  static const char* by_refresh = std::getenv("CTRN_BUDGET_REFRESH_US");
  const bool past_refresh = by_refresh && exact_ && left >= 1 && ends_s > by_s - 0.0075 + std::atof(by_refresh) * 1e-6;
  // The four main Pokemon games (by_first_refresh) draw their own image last and run its list at the step's first
  // refresh: drawn past it, it waits for the next one and the step lasts a refresh more (Pokemon X's battles: 5 % of the
  // steps 50 ms long, the game 3.5 % slow, 122 images a second). One more image added only when, at the usual time,
  // it ends 1.5 ms before that refresh (measured: the own image started 15.2 ms into the step made the refresh at 16.7,
  // started at 16.9 it did not).
  bool past_first = false;
  if (by_first_refresh && exact_ && left >= 1) {
    // from the game's last refresh (gsp's vblank; the host's refresh_due_ns_ fell 8 ms into the step, not at 16.7)
    const int64_t period = refresh_period_ns_.load(std::memory_order_relaxed);
    if (int64_t refresh = last_refresh_ns_.load(std::memory_order_relaxed); period > 0 && refresh > 0) {
      const int64_t from = step_from_ns_.load(std::memory_order_relaxed);
      while (refresh - period > from + period / 4) refresh -= period;
      while (refresh <= from + period / 4) refresh += period;
      past_first = elapsed_s + ema_sub_s_ + 0.0015 > static_cast<double>(refresh - from) / 1e9;
    }
  }
  if (past_first || past_refresh || too_many || elapsed_s + reserve_s >= tick_period_s_) {
    skip_to_last = true;
    ++subframes_skipped_;
    // images too long for all of the step's, three steps in a row: the next steps planned with as many as fit, the
    // latest of them (as the cap of the late steps), for a second. Without, every step gave up all the ones between:
    // Mario Golf World Tour, 8.2 ms an image on the course, showed 2 of its 5 (70 images a second at 144), where 4 fit
    if (too_many && exact_ && !past_first && !past_refresh && ema_sub_s_ > 0.0 && !gave_up_now_ && ++slow_steps_ >= 3) {
      const uint32_t fits = std::max(1u, static_cast<uint32_t>(tick_period_s_ / ema_sub_s_));
      if (fits >= 2 && fits < cur_count_ && (single_steps_ == 0 || fits < image_cap_))
        image_cap_ = fits, single_steps_ = std::max(1u, static_cast<uint32_t>(native_tick_hz_ + 0.5)), calm_steps_ = 0;
    }
    gave_up_now_ = true;
    // CTRN_ENGINE_SKIP_LOG=1: each image given up, where in the step and why
    static const bool log = std::getenv("CTRN_ENGINE_SKIP_LOG") != nullptr;
    if (log) std::fprintf(stderr, "[engine-skip] after image %u: %.1f ms into the step, this image %.1f ms, usual %.1f, kept back %.1f; %u images, the rest would end at %.1f, to be done by %.1f%c",
                         cur_sub_idx_, elapsed_s * 1000, sub_dur * 1000, ema_sub_s_ * 1000, reserve_s * 1000, cur_count_, ends_s * 1000, by_s * 1000, 10);
    return 0;
  }
  // Pace intermediate sub-frames evenly across the real tick period (e.g. 33.72 ms / 4 = 8.43 ms on AYN Thor)
  const double slot_s = 1.0 / std::max(1.0, pace_hz());
  const auto step = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(slot_s));
  next_present_ += step;
  if (next_present_ <= now) {
    if (now - next_present_ > step) next_present_ = now; // a whole place behind: counted from here; less: the places kept
    return 0;
  }
  const auto max_at = tick_time_ + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(std::max(0.0, tick_period_s_ - reserve_s)));
  const auto target = std::min(next_present_, max_at);
  if (target <= now) return 0;
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(target - now).count());
}

void EngineInterp::note_camera(uint32_t camera_ptr) {
  if (!enabled() || camera_ptr < 0x00400000u || camera_ptr >= 0x38000000u) return;
  known_cameras_.insert(camera_ptr);
  if (known_cameras_.size() > 16) known_cameras_.clear(), known_cameras_.insert(camera_ptr);
  const uint32_t view_addr = camera_ptr + 0x148u;
  const uint32_t proj_addr = camera_ptr + 0x1A8u;
  float cur_view[3][4], cur_proj[4][4];
  memory_.read(view_addr, cur_view, sizeof cur_view);
  memory_.read(proj_addr, cur_proj, sizeof cur_proj);

  if (noted()) {
    auto& vec = curr_cam_views_[camera_ptr];
    bool known = false;
    for (const auto& s : vec)
      known = known || (std::memcmp(cur_view, s.view.m, sizeof cur_view) == 0 &&
                        std::memcmp(cur_proj, s.proj.m, sizeof cur_proj) == 0);
    if (!known && vec.size() < 16u) {
      CamSample s{};
      s.view = make_mtx34(cur_view);
      std::memcpy(s.proj.m, cur_proj, sizeof cur_proj);
      vec.push_back(s);
    }
    if (!placed()) return;
  }
  if (!in_frame_) return;

  // Check if RAM still holds our patched matrix from this pass (redundant SetCamera call)
  const auto pit = patched_mtx34_.find(view_addr);
  if (pit != patched_mtx34_.end() && std::memcmp(cur_view, pit->second.data(), 48) == 0) return;

  // Match this camera pass against the closest previous-tick (view, proj) sample for this Camera*!
  // Immune to Camera::Update() rewrites and varying multi-pass call order (fixes World Map ghosting).
  const auto vit = prev_cam_views_.find(camera_ptr);
  // CTRN_ENGINE_CAM_LOG=1: each camera sent, and what it was placed from
  static const bool cam_log = std::getenv("CTRN_ENGINE_CAM_LOG") != nullptr;
  if (cam_log && (vit == prev_cam_views_.end() || vit->second.empty()))
    std::fprintf(stderr, "[engine-cam] %08x a %.2f: no sample of the step before (%zu cameras then, %zu now)%c", camera_ptr, alpha_, prev_cam_views_.size(), curr_cam_views_.size(), 10);
  if (vit == prev_cam_views_.end() || vit->second.empty()) return;

  const Mtx34 cur_m = make_mtx34(cur_view);
  const CamSample* best = nullptr;
  float best_score = 1e30f;
  for (const auto& cand : vit->second) {
    const float dx = cur_view[0][3] - cand.view.m[0][3];
    const float dy = cur_view[1][3] - cand.view.m[1][3];
    const float dz = cur_view[2][3] - cand.view.m[2][3];
    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (!std::isfinite(dist)) continue;
    float rot_pen = 0.0f;
    if (cur_m.rigid && cand.view.rigid) {
      const float dotq = std::fabs(cur_m.q.x * cand.view.q.x + cur_m.q.y * cand.view.q.y +
                                   cur_m.q.z * cand.view.q.z + cur_m.q.w * cand.view.q.w);
      if (dotq < 0.50f) continue;
      rot_pen = (1.0f - dotq) * 100.0f;
    }
    const float proj_pen = (std::fabs(cur_proj[0][0] - cand.proj.m[0][0]) +
                            std::fabs(cur_proj[1][1] - cand.proj.m[1][1])) * 50.0f;
    const float score = dist + rot_pen + proj_pen;
    if (score < best_score) {
      best_score = score;
      best = &cand;
    }
  }
  if (cam_log)
    std::fprintf(stderr, "[engine-cam] %08x a %.2f: %zu samples, best score %.3f, at %.2f %.2f %.2f%c", camera_ptr, alpha_, vit->second.size(), best ? best_score : -1.0f, cur_view[0][3], cur_view[1][3], cur_view[2][3], 10);
  if (!best) return;

  float out_view[3][4];
  interp_mtx34(best->view, cur_m, alpha_, out_view);
  patch_ram(view_addr, out_view, sizeof out_view);

  float out_proj[4][4];
  bool ok = true;
  for (int i = 0; i < 4 && ok; ++i)
    for (int k = 0; k < 4; ++k) {
      if (!std::isfinite(cur_proj[i][k]) || std::fabs(cur_proj[i][k] - best->proj.m[i][k]) > 5.0f) {
        ok = false;
        break;
      }
      out_proj[i][k] = best->proj.m[i][k] + (cur_proj[i][k] - best->proj.m[i][k]) * alpha_;
    }
  if (ok) patch_ram(proj_addr, out_proj, sizeof out_proj);
}

void EngineInterp::lyt_pane_begin(uint32_t pane, uint32_t mtx_addr, uint32_t alpha_addr) {
  saved_lyt_.clear();
  if (active() && pane >= 0x00400000u && pane < 0x38000000u) lyt_pane(pane, mtx_addr, alpha_addr);
}

void EngineInterp::lyt_pane(uint32_t pane, uint32_t mtx_addr, uint32_t alpha_addr) {
  float cur_m[3][4];
  uint8_t cur_a = 255;
  memory_.read(mtx_addr, cur_m, sizeof cur_m);
  memory_.read(alpha_addr, &cur_a, 1);

  // noted on the step's last image, placed on the others; in exact_ noted on every image and placed on each that
  // is not at the step's end (noted(), placed())
  if (noted()) curr_lyt_[pane] = {make_mtx34(cur_m), cur_a};
  if (placed()) {
    if (const auto it = prev_lyt_.find(pane); it != prev_lyt_.end()) {
      if (std::memcmp(it->second.mtx.m, cur_m, sizeof cur_m) != 0) {
        const float dx = cur_m[0][3] - it->second.mtx.m[0][3];
        const float dy = cur_m[1][3] - it->second.mtx.m[1][3];
        const float dz = cur_m[2][3] - it->second.mtx.m[2][3];
        const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (std::isfinite(dist) && dist <= 160.0f) {
          float out_m[3][4];
          interp_mtx34(it->second.mtx, make_mtx34(cur_m), alpha_, out_m);
          if (std::memcmp(out_m, cur_m, sizeof cur_m) != 0) {
            SavedBytes sb;
            sb.addr = mtx_addr;
            sb.bytes.resize(sizeof cur_m);
            std::memcpy(sb.bytes.data(), cur_m, sizeof cur_m);
            saved_lyt_.push_back(std::move(sb));
            memory_.write(mtx_addr, out_m, sizeof out_m);
            ++lyt_hits_;
          }
        }
      }
      if (it->second.alpha != cur_a) {
        const int da = static_cast<int>(cur_a) - static_cast<int>(it->second.alpha);
        if (std::abs(da) < 180) {
          const uint8_t out_a = static_cast<uint8_t>(std::clamp<int>(
              static_cast<int>(std::lround(static_cast<float>(it->second.alpha) + static_cast<float>(da) * alpha_)), 0, 255));
          if (out_a != cur_a) {
            SavedBytes sb;
            sb.addr = alpha_addr;
            sb.bytes = {cur_a};
            saved_lyt_.push_back(std::move(sb));
            memory_.write(alpha_addr, &out_a, 1);
            ++lyt_hits_;
          }
        }
      }
    }
  }
}

void EngineInterp::lyt_layout_begin(uint32_t layout_ptr, bool root_pane) {
  saved_lyt_.clear();
  if (!active() || layout_ptr < 0x00400000u || layout_ptr >= 0x38000000u) return;
  const uint32_t root = root_pane ? layout_ptr : memory_.read32(layout_ptr + 0x10u);
  if (root < 0x00400000u || root >= 0x38000000u) return;

  uint32_t stack[256];
  int sp = 0;
  stack[sp++] = root;
  int visited = 0;

  while (sp > 0 && visited < 512) {
    const uint32_t pane = stack[--sp];
    ++visited;
    uint8_t flag = 0;
    memory_.read(pane + 0xB7u, &flag, 1);
    if ((flag & 1u) == 0u) continue; // invisible pane (matches Pane::Draw 0x0033CC40)

    lyt_pane(pane, pane + 0x80u, pane + 0xB5u);

    // Push children from intrusive LinkList at pane + 0x14 (sentinel = pane + 0x14, child = node - 4)
    const uint32_t sentinel = pane + 0x14u;
    uint32_t node = memory_.read32(sentinel);
    for (int g = 0; node != sentinel && node >= 0x00400000u && node < 0x38000000u && g < 128; ++g) {
      const uint32_t child = node - 4u;
      if (sp < 256) stack[sp++] = child;
      node = memory_.read32(node);
    }
  }
}

void EngineInterp::lyt_layout_end() {
  for (auto it = saved_lyt_.rbegin(); it != saved_lyt_.rend(); ++it)
    memory_.write(it->addr, it->bytes.data(), static_cast<uint32_t>(it->bytes.size()));
  saved_lyt_.clear();
}

void EngineInterp::cpu_ptcl_begin(uint32_t emitter_ptr, uint32_t cmd_start, bool is_child) {
  if (!enabled() || emitter_ptr < 0x00400000u || emitter_ptr >= 0x38000000u) return;
  PendingCpuPtclCall call{};
  call.cmd_start = cmd_start;
  uint32_t p = memory_.read32(emitter_ptr + (is_child ? 0xB0u : 0xACu));
  for (int guard = 0; p >= 0x00400000u && p < 0x38000000u && guard < 512; ++guard) {
    const int32_t age = static_cast<int32_t>(memory_.read32(p + 0xF0u));
    const int32_t life = static_cast<int32_t>(memory_.read32(p + 0xF4u));
    if (age < life) {
      float pos[6];
      memory_.read(p, pos, sizeof pos); // +0x00..+0x08 (local) and +0x0C..+0x14 (world)
      call.items.push_back({p, age, pos[3], pos[4], pos[5], pos[0], pos[1], pos[2]});
    }
    p = memory_.read32(p + 0x11Cu);
  }
  pending_cpu_ptcl_.push_back(std::move(call));
}

void EngineInterp::cpu_ptcl_end(uint32_t cmd_end) {
  if (!enabled() || pending_cpu_ptcl_.empty()) return;
  PendingCpuPtclCall call = std::move(pending_cpu_ptcl_.back());
  pending_cpu_ptcl_.pop_back();
  if (call.items.empty() || cmd_end <= call.cmd_start || cmd_end - call.cmd_start > 262144u) return;
  // the world place as drawn: the draw's emitter callback places the particles first (Mario Kart 7's exhaust follows
  // the kart), what was read before it was the previous draw's
  for (auto& it : call.items) {
    float w[3];
    memory_.read(it.ptr + 0x0Cu, w, sizeof w);
    it.px = w[0], it.py = w[1], it.pz = w[2];
  }

  const uint32_t nbytes = cmd_end - call.cmd_start;
  std::vector<uint32_t> words(nbytes / 4u);
  memory_.read(call.cmd_start, words.data(), static_cast<uint32_t>(words.size() * 4u));

  size_t item_idx = 0;
  for (size_t i = 0; i + 10 < words.size() && item_idx < call.items.size(); ++i) {
    // Match exact sead::Ptcl per-particle uniform header: [0x80000008 + 9*k, 0x000F02C0]
    if (words[i + 1] != 0x000F02C0u) continue;
    const uint32_t w0 = words[i];
    if ((w0 & 0xFFFFFF00u) != 0x80000000u) continue;
    const uint32_t reg = w0 & 0xFFu;
    if (reg < 8u || reg > 71u || ((reg - 8u) % 9u) != 0u) continue;
    // Verify 0x02C1 vector burst header at +0x0C (words[i + 3])
    if ((words[i + 3] & 0xFFFFu) != 0x02C1u) continue;

    float v[6];
    std::memcpy(v, &words[i + 4], sizeof v); // z, y, x, sy, sx, alpha
    bool finite = true;
    for (float f : v)
      if (!std::isfinite(f)) finite = false;
    if (!finite) continue;

    // Match against collected particle items (verifying position match so we never mispair!)
    const auto& it = call.items[item_idx];
    const bool match_world = std::fabs(v[0] - it.pz) < 0.05f && std::fabs(v[1] - it.py) < 0.05f && std::fabs(v[2] - it.px) < 0.05f;
    const bool match_local = std::fabs(v[0] - it.p0z) < 0.05f && std::fabs(v[1] - it.p0y) < 0.05f && std::fabs(v[2] - it.p0x) < 0.05f;
    if (!match_world && !match_local) continue;

    ++item_idx;
    CpuPtclState st{};
    st.age = it.age;
    std::memcpy(st.v, v, sizeof v);
    building_cpu_ptcl_[it.ptr] = st;

    if (const auto pit = prev_cpu_ptcl_.find(it.ptr); pit != prev_cpu_ptcl_.end() && pit->second.age + 1 == it.age) {
      const float dz = v[0] - pit->second.v[0], dy = v[1] - pit->second.v[1], dx = v[2] - pit->second.v[2];
      if (dx * dx + dy * dy + dz * dz < 250.0f * 250.0f) {
        CpuPtclPatch patch{};
        patch.cmd_addr = call.cmd_start + static_cast<uint32_t>((i + 4) * 4u);
        std::memcpy(patch.prev, pit->second.v, sizeof v);
        std::memcpy(patch.curr, v, sizeof v);
        building_ptcl_patches_.push_back(patch);
      }
    }
    i += 14; // advance past this particle's uniform payload
  }
}

void EngineInterp::light_mul_begin(uint32_t caller_lr, uint32_t vec4_addr) {
  saved_light_addr_ = 0;
  if (!active()) return;
  const uint64_t key = (uint64_t{caller_lr} << 32) | uint64_t{light_seq_++};
  float cur[4];
  memory_.read(vec4_addr, cur, sizeof cur);
  if (is_last_) {
    Vec4 v{};
    std::memcpy(v.v, cur, sizeof cur);
    curr_lights_[key] = v;
    return;
  }
  const auto it = prev_lights_.find(key);
  if (it == prev_lights_.end()) return;
  const float* a = it->second.v;
  if (std::memcmp(a, cur, sizeof cur) == 0) return;
  // Directional light (w == 0): normalized vector interpolation; Point light (w == 1): position LERP
  float out[4];
  const float dist = std::sqrt((cur[0] - a[0]) * (cur[0] - a[0]) + (cur[1] - a[1]) * (cur[1] - a[1]) +
                               (cur[2] - a[2]) * (cur[2] - a[2]));
  if (std::fabs(a[3] - cur[3]) > 0.1f || !std::isfinite(dist) || dist > 500.0f) return;
  for (int k = 0; k < 4; ++k) out[k] = a[k] + (cur[k] - a[k]) * alpha_;
  if (std::fabs(cur[3]) < 0.01f) {
    const float len = std::sqrt(out[0] * out[0] + out[1] * out[1] + out[2] * out[2]);
    if (len > 1e-5f) out[0] /= len, out[1] /= len, out[2] /= len;
  }
  saved_light_addr_ = vec4_addr;
  std::memcpy(saved_light_vec_, cur, sizeof cur);
  memory_.write(vec4_addr, out, sizeof out);
  ++light_hits_;
}

void EngineInterp::light_mul_end() {
  // All 4 callers of 0x254208 in SM3DL pass r0 == r2 (in-place transform on a stack temp buffer).
  // Never restore saved_light_vec_ here, as that would overwrite the transformed view-space output!
  saved_light_addr_ = 0;
}

void EngineInterp::ptcl_emitter_begin(uint32_t emitter_ptr) {
  if (!in_intermediate() || emitter_ptr < 0x00400000u) return;
  SavedEmitter se{};
  se.addr = emitter_ptr;
  memory_.read(emitter_ptr, se.bytes, sizeof se.bytes);
  saved_emitters_.push_back(se);
}

void EngineInterp::ptcl_emitter_end(uint32_t emitter_ptr) {
  if (!in_intermediate() || saved_emitters_.empty()) return;
  const SavedEmitter se = saved_emitters_.back();
  saved_emitters_.pop_back();
  if (se.addr == emitter_ptr) memory_.write(se.addr, se.bytes, sizeof se.bytes);
}

void EngineInterp::ptcl_time_begin(uint32_t time_vec_addr) {
  has_saved_ptcl_time_ = false;
  if (!in_intermediate() || time_vec_addr < 0x00400000u) return;
  float t = 0.0f;
  memory_.read(time_vec_addr, &t, 4);
  if (!std::isfinite(t) || t < 0.0f || t > 1e6f) return;
  saved_ptcl_time_addr_ = time_vec_addr;
  saved_ptcl_time_val_ = t;
  has_saved_ptcl_time_ = true;
  // GpuParticleShader evaluates trajectories continuously in float frame time `t`:
  // during sub-frames between tick N-1 and tick N, step smoothly from (t - 1.0) to t!
  const float sub_t = std::max(0.0f, t - (1.0f - alpha_));
  memory_.write(time_vec_addr, &sub_t, 4);
  ++ptcl_adjusted_;
}

void EngineInterp::ptcl_time_end(uint32_t time_vec_addr) {
  if (has_saved_ptcl_time_ && saved_ptcl_time_addr_ == time_vec_addr) {
    memory_.write(saved_ptcl_time_addr_, &saved_ptcl_time_val_, 4);
    has_saved_ptcl_time_ = false;
  }
}

static void write_pica_mtx34_cmd(Memory& m, uint32_t dst, uint32_t header, const float mat[3][4]) {
  uint32_t w[13];
  std::memcpy(&w[0], &mat[0][3], 4);
  w[1] = header;
  std::memcpy(&w[2], &mat[0][2], 4);
  std::memcpy(&w[3], &mat[0][1], 4);
  std::memcpy(&w[4], &mat[0][0], 4);
  std::memcpy(&w[5], &mat[1][3], 4);
  std::memcpy(&w[6], &mat[1][2], 4);
  std::memcpy(&w[7], &mat[1][1], 4);
  std::memcpy(&w[8], &mat[1][0], 4);
  std::memcpy(&w[9], &mat[2][3], 4);
  std::memcpy(&w[10], &mat[2][2], 4);
  std::memcpy(&w[11], &mat[2][1], 4);
  std::memcpy(&w[12], &mat[2][0], 4);
  m.write(dst, w, sizeof w);
}

static void write_pica_mtx34_data(Memory& m, uint32_t dst, const float mat[3][4]) {
  uint32_t w[12];
  for (int i = 0; i < 3; ++i)
    for (int k = 0; k < 4; ++k) std::memcpy(&w[i * 4 + k], &mat[i][3 - k], 4);
  m.write(dst, w, sizeof w);
}

static void write_pica_mtx44_cmd(Memory& m, uint32_t dst, uint32_t header, const float mat[4][4]) {
  uint32_t w[17];
  std::memcpy(&w[0], &mat[0][3], 4);
  w[1] = header;
  std::memcpy(&w[2], &mat[0][2], 4);
  std::memcpy(&w[3], &mat[0][1], 4);
  std::memcpy(&w[4], &mat[0][0], 4);
  for (int i = 1; i < 4; ++i)
    for (int k = 0; k < 4; ++k) std::memcpy(&w[1 + i * 4 + k], &mat[i][3 - k], 4);
  m.write(dst, w, sizeof w);
}

// A view sent once a mesh (Dragon Quest VIII) is sent more times when more meshes are seen: those had no step before, and
// the scene stayed at the step's end while the rest was on its way
const EngineInterp::Mtx34* EngineInterp::before34(uint64_t at, const float cur[3][4]) const {
  if (const auto it = prev_mtx34_.find(at); it != prev_mtx34_.end()) return &it->second;
  for (uint64_t n = at; n >> 32;) {
    n -= uint64_t{1} << 32;
    const auto now = curr_mtx34_.find(n);
    if (now == curr_mtx34_.end() || std::memcmp(now->second.m, cur, 48) != 0) return nullptr;
    if (const auto it = prev_mtx34_.find(n); it != prev_mtx34_.end()) return &it->second;
  }
  return nullptr;
}

bool EngineInterp::write_mtx34_cmd(uint32_t dst, uint32_t src, uint32_t header, uint32_t sp, uint32_t lr, uint32_t key) {
  if (!active()) return false;
  if (but_matrices_) placed_at_.insert(memory_.to_physical(dst));
  float cur[3][4];
  memory_.read(src, cur, sizeof cur);
#if defined(__ANDROID__)
  // Island Tour EUR: the material routine at 0x207038 sends a texture
  // transform. A change of atlas row (e.g. 7/8 -> 0) is discrete. Blending
  // across rows made the spectators and the characters' faces jump.
  if (island_tour_ && lr == 0x002075F4u) {
    write_pica_mtx34_cmd(memory_, dst, header, cur);
    return true;
  }
#endif
  const bool heap = key || is_heap_addr(src, sp);
  if (key) src = key; // followed by the name given, not by where its copy lies
  const uint64_t at = heap ? mtx34_key(src) : 0;
  if (heap && noted()) curr_mtx34_[at] = make_mtx34(cur);
  if (!placed()) {
    write_pica_mtx34_cmd(memory_, dst, header, cur);
    return true;
  }
  const auto pit = patched_mtx34_.find(src);
  bool already_patched = pit != patched_mtx34_.end() && std::memcmp(cur, pit->second.data(), 48) == 0;
  // a copy the game made, while drawing, of a matrix already placed at this image's time (Mario Kart 7 sends the
  // camera's view from each node's own copy): placing it again would put it behind
  for (auto it2 = patched_mtx34_.begin(); !already_patched && it2 != patched_mtx34_.end(); ++it2)
    already_patched = std::memcmp(cur, it2->second.data(), 48) == 0;
  if (heap && !already_patched) {
    if (const Mtx34* before = before34(at, cur)) {
      float out[3][4];
      interp_mtx34(*before, make_mtx34(cur), alpha_, out);
      write_pica_mtx34_cmd(memory_, dst, header, out);
      ++mtx34_hits_;
      return true;
    }
    ++mtx34_misses_;
  } else if (!heap) {
    ++mtx34_stack_;
    if (lr) ++stack_callers_[lr];
  } else {
    ++mtx34_patched_;
  }
  write_pica_mtx34_cmd(memory_, dst, header, cur);
  return true;
}

bool EngineInterp::write_mtx34_data(uint32_t dst, uint32_t src, uint32_t sp, uint32_t lr, uint32_t key) {
  if (!active()) return false;
  float cur[3][4];
  memory_.read(src, cur, sizeof cur);
  const bool heap = key || is_heap_addr(src, sp);
  if (key) src = key; // as in write_mtx34_cmd
  const uint64_t at = heap ? mtx34_key(src) : 0;
  if (heap && noted()) curr_mtx34_[at] = make_mtx34(cur);
  if (!placed()) {
    write_pica_mtx34_data(memory_, dst, cur);
    return true;
  }
  const auto pit = patched_mtx34_.find(src);
  bool already_patched = pit != patched_mtx34_.end() && std::memcmp(cur, pit->second.data(), 48) == 0;
  // a copy the game made, while drawing, of a matrix already placed at this image's time (Mario Kart 7 sends the
  // camera's view from each node's own copy): placing it again would put it behind
  for (auto it2 = patched_mtx34_.begin(); !already_patched && it2 != patched_mtx34_.end(); ++it2)
    already_patched = std::memcmp(cur, it2->second.data(), 48) == 0;
  if (heap && !already_patched) {
    if (const Mtx34* before = before34(at, cur)) {
      float out[3][4];
      interp_mtx34(*before, make_mtx34(cur), alpha_, out);
      write_pica_mtx34_data(memory_, dst, out);
      ++mtx34_hits_;
      return true;
    }
    ++mtx34_misses_;
  } else if (!heap) {
    ++mtx34_stack_;
    if (lr) ++stack_callers_[lr];
  } else {
    ++mtx34_patched_;
  }
  write_pica_mtx34_data(memory_, dst, cur);
  return true;
}

bool EngineInterp::write_mtx44_cmd(uint32_t dst, uint32_t src, uint32_t header, uint32_t sp) {
  if (!active()) return false;
  if (but_matrices_) placed_at_.insert(memory_.to_physical(dst));
  float cur[4][4];
  memory_.read(src, cur, sizeof cur);
  const bool heap = is_heap_addr(src, sp);
  const auto find_in = [&](const std::vector<Mtx44>& all) {
    return static_cast<size_t>(std::find_if(all.begin(), all.end(), [&](const Mtx44& m) { return std::memcmp(m.m, cur, sizeof cur) == 0; }) - all.begin());
  };
  size_t rank = 0;
  if (heap) {
    auto& sent = image_mtx44_[src];
    if ((rank = find_in(sent)) == sent.size()) {
      Mtx44 m{};
      std::memcpy(m.m, cur, sizeof cur);
      sent.push_back(m);
      if (noted()) curr_mtx44_[src] = sent; // each image in exact_: the last one drawn
    }
  }
  if (!placed()) {
    write_pica_mtx44_cmd(memory_, dst, header, cur);
    return true;
  }
  const auto pit = patched_mtx44_.find(src);
  const bool already_patched = pit != patched_mtx44_.end() && std::memcmp(cur, pit->second.data(), 64) == 0;
  if (heap && !already_patched) {
    // one the step before had too stayed still, whatever came in before it
    if (const auto it = prev_mtx44_.find(src); it != prev_mtx44_.end() && rank < it->second.size() && find_in(it->second) == it->second.size()) {
      const Mtx44& prev = it->second[rank];
      float out[4][4];
      bool ok = true;
      for (int i = 0; i < 4 && ok; ++i)
        for (int k = 0; k < 4; ++k) {
          if (!std::isfinite(cur[i][k]) || std::fabs(cur[i][k] - prev.m[i][k]) > 5.0f) {
            ok = false;
            break;
          }
          out[i][k] = prev.m[i][k] + (cur[i][k] - prev.m[i][k]) * alpha_;
        }
      if (ok) {
        write_pica_mtx44_cmd(memory_, dst, header, out);
        return true;
      }
    }
  }
  write_pica_mtx44_cmd(memory_, dst, header, cur);
  return true;
}

void EngineInterp::vsh_uniform_begin(uint32_t reg_idx, uint32_t vec4_count, uint32_t src_va, uint32_t sp, uint32_t lr) {
  saved_vsh_.emplace_back(); // always one, for the vsh_uniform_end() that follows: nothing to put back when nothing moved
  SavedBytes& sb = saved_vsh_.back();
  if (!active() || src_va < 0x00100000u || src_va >= 0x38000000u) return;
  const bool is_m34 = (vec4_count == 3u);
  const bool is_m44 = (vec4_count == 4u);
  const bool is_pal = (vec4_count >= 6u && vec4_count <= 96u && (vec4_count % 3u) == 0u);
  if (!is_m34 && !is_m44 && !is_pal) return;

  const bool heap = is_heap_addr(src_va, sp);
  const uint32_t tag = heap ? src_va : (lr | 1u);
  const uint64_t base_key = (uint64_t{tag} << 32) | (uint64_t{reg_idx & 0xFFFFu} << 16) | uint64_t{vec4_count & 0xFFFFu};
  const uint32_t ord = vsh_seq_[base_key]++;
  const uint64_t key = base_key ^ (uint64_t{ord} * 0x9E3779B97F4A7C15ull);

  if (is_m34) {
    float cur[3][4];
    memory_.read(src_va, cur, sizeof cur);
    if (noted()) curr_vsh_mtx34_[key] = make_mtx34(cur);
    if (!placed()) return;
    const auto it = prev_vsh_mtx34_.find(key);
    if (it == prev_vsh_mtx34_.end()) {
      ++vsh_misses_;
      return;
    }
    ++vsh_hits_;
    if (std::memcmp(it->second.m, cur, sizeof cur) == 0) return;
    float out[3][4];
    interp_mtx34(it->second, make_mtx34(cur), alpha_, out);
    if (std::memcmp(out, cur, sizeof cur) == 0) return;
    sb.addr = src_va;
    sb.bytes.resize(sizeof cur);
    std::memcpy(sb.bytes.data(), cur, sizeof cur);
    memory_.write(src_va, out, sizeof out);
    return;
  }

  if (is_m44) {
    float cur[4][4];
    memory_.read(src_va, cur, sizeof cur);
    if (noted()) {
      Mtx44 m{};
      std::memcpy(m.m, cur, sizeof cur);
      curr_vsh_mtx44_[key] = m;
    }
    if (!placed()) return;
    const auto it = prev_vsh_mtx44_.find(key);
    if (it == prev_vsh_mtx44_.end()) {
      ++vsh_misses_;
      return;
    }
    ++vsh_hits_;
    const float (*a)[4] = it->second.m;
    if (std::memcmp(a, cur, sizeof cur) == 0) return;
    float out[4][4];
    auto is_affine_row3 = [](const float r[4]) {
      return std::fabs(r[0]) < 1e-4f && std::fabs(r[1]) < 1e-4f && std::fabs(r[2]) < 1e-4f && std::fabs(r[3] - 1.0f) < 1e-4f;
    };
    bool ok = true;
    if (is_affine_row3(a[3]) && is_affine_row3(cur[3])) {
      float a34[3][4], b34[3][4], o34[3][4];
      std::memcpy(a34, a, sizeof a34);
      std::memcpy(b34, cur, sizeof b34);
      interp_mtx34(make_mtx34(a34), make_mtx34(b34), alpha_, o34);
      std::memcpy(out, o34, sizeof o34);
      std::memcpy(out[3], cur[3], 16);
    } else {
      for (int i = 0; i < 4 && ok; ++i) {
        for (int k = 0; k < 4; ++k) {
          if (!std::isfinite(cur[i][k]) || !std::isfinite(a[i][k])) {
            ok = false;
            break;
          }
          const float mag = std::max({5.0f, std::fabs(cur[i][k]), std::fabs(a[i][k])});
          if (std::fabs(cur[i][k] - a[i][k]) > 0.40f * mag) {
            ok = false;
            break;
          }
          out[i][k] = a[i][k] + (cur[i][k] - a[i][k]) * alpha_;
        }
      }
    }
    if (!ok) return;
    if (std::memcmp(out, cur, sizeof cur) == 0) return;
    sb.addr = src_va;
    sb.bytes.resize(sizeof cur);
    std::memcpy(sb.bytes.data(), cur, sizeof cur);
    memory_.write(src_va, out, sizeof out);
    return;
  }

  // Bone matrix palette: N separate 3x4 matrices
  const uint32_t nbones = vec4_count / 3u;
  const uint32_t nbytes = vec4_count * 16u;
  std::vector<float> cur_buf(vec4_count * 4u);
  memory_.read(src_va, cur_buf.data(), nbytes);
  if (noted()) {
    std::vector<Mtx34> bones(nbones);
    for (uint32_t i = 0; i < nbones; ++i) {
      float m[3][4];
      std::memcpy(m, &cur_buf[i * 12u], sizeof m);
      bones[i] = make_mtx34(m);
    }
    curr_vsh_pal_[key] = std::move(bones);
  }
  if (!placed()) return;
  const auto it = prev_vsh_pal_.find(key);
  if (it == prev_vsh_pal_.end() || it->second.size() != nbones) {
    ++vsh_misses_;
    return;
  }
  ++vsh_hits_;
  std::vector<float> out_buf(vec4_count * 4u);
  bool changed = false;
  for (uint32_t i = 0; i < nbones; ++i) {
    float cur_m[3][4], out_m[3][4];
    std::memcpy(cur_m, &cur_buf[i * 12u], sizeof cur_m);
    interp_mtx34(it->second[i], make_mtx34(cur_m), alpha_, out_m);
    if (std::memcmp(out_m, cur_m, sizeof cur_m) != 0) changed = true;
    std::memcpy(&out_buf[i * 12u], out_m, sizeof out_m);
  }
  if (!changed) return;
  sb.addr = src_va;
  sb.bytes.resize(nbytes);
  std::memcpy(sb.bytes.data(), cur_buf.data(), nbytes);
  memory_.write(src_va, out_buf.data(), nbytes);
}

// not one that went on: an emitter started again elsewhere, a scroll going round
bool EngineInterp::jumps(float by, float before) {
  return !(std::fabs(by) <= 4.0f * std::fabs(before) + (by * before < 0.0f ? 0.0f : 0.5f));
}

void EngineInterp::values_begin(uint32_t address, uint32_t count, uint32_t kind, uint32_t name) {
  const bool colours = kind == 1u;
  if (!active()) return;
  if (kind == 3u) {
    if (const uint32_t at = memory_.to_physical(address)) placed_arrays_.push_back({at, at + count * 4u});
    return;
  }
  SavedBytes saved{}; // always one, for the vsh_uniform_end() that follows: nothing to put back when nothing moved
  saved.addr = address;
  if (count && count <= 64u && address >= 0x00100000u && address < 0x38000000u) {
    uint64_t key = uint64_t{name ? name : address} << 32 | count;
    if (name) key ^= (uint64_t{vsh_seq_[key]++} + 1u) * 0x9E3779B97F4A7C15ull; // a name's n-th in this image
    std::vector<uint32_t> now(count);
    memory_.read(address, now.data(), count * 4u);
    const auto it = prev_values_.find(key);
    const Values* before = it == prev_values_.end() ? nullptr : &it->second;
    Values& kept = curr_values_[key];
    const bool note = kept.words.empty() || noted();
    if (note) kept.words = now, kept.moved.assign(count, 0.0f);
    if (before) {
      std::vector<uint32_t> out = now;
      for (uint32_t i = 0; i < count; ++i) {
        if (before->words[i] == now[i]) continue;
        if (colours) {
          uint32_t c = 0;
          bool jumps = false;
          for (uint32_t k = 0; k < 32u; k += 8u) {
            const int a = before->words[i] >> k & 0xFF, b = now[i] >> k & 0xFF;
            jumps |= std::abs(b - a) > 100;
            c |= static_cast<uint32_t>(std::lround(a + (b - a) * alpha_)) << k;
          }
          if (!jumps) out[i] = c;
          continue;
        }
        float a, b;
        std::memcpy(&a, &before->words[i], 4), std::memcpy(&b, &now[i], 4);
        float d = b - a;
        if (kind == 2u && (!(std::isnormal(a) || a == 0.0f) || !(std::isnormal(b) || b == 0.0f))) continue;
        if (kind == 0u && i % 4u == 3u) d -= std::round(d); // a scroll starts again from the other side of its texture
        if (note) kept.moved[i] = d;
        // on its way only when it went on as the step before: a texture animated by jumps from one of its pictures to
        // the next would slide across them
        if (kind == 2u ? jumps(d, before->moved[i]) : !(std::fabs(d) <= 0.125f) || std::fabs(d - before->moved[i]) > 0.5f * std::fabs(d)) continue;
        const float v = b - d * (1.0f - alpha_);
        std::memcpy(&out[i], &v, 4);
      }
      if (placed() && out != now) {
        saved.bytes.resize(count * 4u);
        std::memcpy(saved.bytes.data(), now.data(), count * 4u);
        memory_.write(address, out.data(), count * 4u);
        ++vsh_hits_;
      }
    }
  }
  saved_vsh_.push_back(std::move(saved));
}

// a list's particles (per words each: nn::eft's are 10 vec4) -> which of the step before's each one is, -1: none (just born). By what they
// hold, not by their rank: new ones come in at the head and push the others along (A Link Between Worlds' snow, three a
// step, each flake was blended with the one three places before). Each value counts by how far it is of its spread
std::vector<int> EngineInterp::same_particles(const std::vector<uint32_t>& before, const std::vector<uint32_t>& now, uint32_t per) {
  const int nb = static_cast<int>(before.size() / per), nn = static_cast<int>(now.size() / per);
  std::vector<int> of(nn, -1);
  if (per != 40u || nb < 4 || nn < 4) { // a ribbon's points, whose place along it is their rank; too few to tell apart
    for (int k = 0; k < std::min(nb, nn); ++k) of[k] = k;
    return of;
  }
  const auto value = [per](const std::vector<uint32_t>& v, int k, uint32_t w) { return std::bit_cast<float>(v[k * per + w]); };
  std::vector<float> scale(per), shared(per); // shared: by how much what they have in common (the camera, their emitter) moved
  for (uint32_t w = 0; w < per; ++w) {
    float spread = 0.0f; // among the particles of a step: what all of them share (their emitter's) tells none apart
    bool known = true;   // some words are never written: whatever the memory held
    for (const auto* v : {&before, &now}) {
      float lo = INFINITY, hi = -INFINITY;
      for (int k = 0; k < static_cast<int>(v->size() / per); ++k) {
        const float f = value(*v, k, w);
        known = known && std::fabs(f) < 1e6f, lo = std::min(lo, f), hi = std::max(hi, f);
      }
      spread = std::max(spread, hi - lo);
    }
    scale[w] = known && spread > 1e-6f ? 1.0f / spread : 0.0f;
    const auto middle = [&](const std::vector<uint32_t>& v) {
      std::vector<float> all;
      for (int k = 0; k < static_cast<int>(v.size() / per); ++k) all.push_back(value(v, k, w));
      std::nth_element(all.begin(), all.begin() + all.size() / 2, all.end());
      return all[all.size() / 2];
    };
    if (scale[w] > 0.0f) shared[w] = middle(now) - middle(before);
  }
  constexpr int reach = 32; // shortcut: up to 32 born or gone before it in a step, more are left at the step's place
  constexpr float none = 1e9f;
  std::vector<float> cost(size_t(nn) * (2 * reach + 1), none);
  for (int k = 0; k < nn; ++k)
    for (int b = std::max(0, k - reach); b <= std::min(nb - 1, k + reach); ++b) {
      float c = 0.0f;
      for (uint32_t w = 0; w < per; ++w) if (scale[w] > 0.0f) {
        const float d = value(now, k, w) - value(before, b, w);
        c += std::min(std::fabs(d), std::fabs(d - shared[w])) * scale[w];
      }
      cost[size_t(k) * (2 * reach + 1) + (b - k + reach)] = c;
    }
  int usual = 2 * reach + 1; // the second time, by how many places most of them moved counts too
  for (int pass = 0; pass < 2; ++pass) {
    const auto at = [&](int k, int b) {
      return cost[size_t(k) * (2 * reach + 1) + (b - k + reach)] - (b - k + reach == usual ? 0.2f : 0.0f);
    };
    std::vector<int> back(nb, -1);
    std::fill(of.begin(), of.end(), -1);
    for (int k = 0; k < nn; ++k)
      for (int b = std::max(0, k - reach); b <= std::min(nb - 1, k + reach); ++b) {
        if (of[k] < 0 || at(k, b) < at(k, of[k])) of[k] = b;
        if (back[b] < 0 || at(k, b) < at(back[b], b)) back[b] = k;
      }
    int moved[2 * reach + 1] = {};
    for (int k = 0; k < nn; ++k) {
      if (of[k] >= 0 && (back[of[k]] != k || at(k, of[k]) > 1.0f)) { // far, unwritten words among them: kept when all the others are much farther
        const int b = of[k];
        bool alone = back[b] == k && at(k, b) <= 4.0f;
        for (int o = std::max(0, k - reach); alone && o <= std::min(nb - 1, k + reach); ++o) alone = o == b || at(k, o) >= 2.5f * at(k, b);
        for (int o = std::max(0, b - reach); alone && o <= std::min(nn - 1, b + reach); ++o) alone = o == k || at(o, b) >= 2.5f * at(k, b);
        if (!alone) of[k] = -1;
      }
      if (of[k] >= 0) ++moved[of[k] - k + reach];
    }
    usual = static_cast<int>(std::max_element(moved, moved + 2 * reach + 1) - moved);
  }
  return of;
}

void EngineInterp::effect_list(uint32_t address, uint32_t bytes) {
  if (!active() || !in_frame_ || bytes < 8u || bytes > 0x40000u || address < 0x00100000u || address >= 0x38000000u) return;
  if (!effect_lists_.insert(address).second) return; // drawn twice in an image: placed already
  const uint32_t n = bytes / 4u;
  std::vector<uint32_t> ws(n);
  memory_.read(address, ws.data(), n * 4u);
  struct Sent { std::vector<uint32_t> at, now; }; // float32 uniforms: where in the list, and their words
  std::vector<Sent> sent; // since the last draw, one an upload
  std::map<std::pair<uint64_t, uint32_t>, Sent> all; // by what draws them (its vertices, its indices) and words each
  uint32_t vr[0x30] = {};
  bool f32 = false, moved_any = false;
  for (uint32_t i = 0; i + 2u <= n;) {
    const uint32_t hdr = ws[i + 1u], reg = hdr & 0xFFFFu, extra = hdr >> 20 & 0xFFu;
    if (reg >= 0x300u || i + 2u + extra > n) break;
    for (uint32_t k = 0; k <= extra; ++k) {
      const uint32_t r = hdr >> 31 ? reg + k : reg, where = k ? i + 1u + k : i, v = ws[where];
      if (r == 0x2C0u) {
        f32 = v >> 31;
        if (f32) sent.emplace_back();
      } else if (r >= 0x2C1u && r <= 0x2C8u && f32 && !sent.empty()) sent.back().at.push_back(where), sent.back().now.push_back(v);
      else if (r >= 0x200u && r < 0x22Eu && (hdr >> 16 & 0xFu)) vr[r - 0x200u] = v;
      else if (r == 0x22Eu || r == 0x22Fu) {
        const uint64_t drawn = (uint64_t{vr[0x00]} << 32 | vr[0x03]) * 0x9E3779B97F4A7C15ull ^ vr[r == 0x22Fu ? 0x27 : 0x2A];
        for (Sent& one : sent) {
          if (one.now.empty()) continue;
          Sent& to = all[{drawn, static_cast<uint32_t>(one.now.size())}];
          to.at.insert(to.at.end(), one.at.begin(), one.at.end());
          to.now.insert(to.now.end(), one.now.begin(), one.now.end());
        }
        sent.clear();
      }
    }
    i += 2u + extra;
    i += i & 1u;
  }
  std::vector<uint32_t> out = ws;
  for (const auto& [by, those] : all) {
    const uint32_t per = by.second;
    uint64_t key = by.first ^ uint64_t{per} * 0xC2B2AE3D27D4EB4Full;
    key ^= (uint64_t{vsh_seq_[key]++} + 1u) * 0xD6E8FEB86659FD93ull;
    const auto it = prev_effects_.find(key);
    const Values* before = it != prev_effects_.end() ? &it->second : nullptr;
    Values& kept = curr_effects_[key];
    if (kept.words != those.now) { // once a step: its images draw the same list
      kept.words = those.now, kept.moved.assign(those.now.size(), 0.0f);
      kept.of = before ? same_particles(before->words, those.now, per) : std::vector<int>(those.now.size() / per, -1);
    }
    // an emitter's settings (how its texture is cut among them) or a ribbon's point, known by rank alone: one word that
    // jumped and it is another's, an emitter born or gone before it; blended, their textures slid from cut to cut
    std::vector<bool> other(those.now.size() / per);
    for (size_t w = 0; before && per != 40u && w < those.now.size() / per * per; ++w) {
      if (kept.of[w / per] < 0) continue;
      const size_t was = size_t(kept.of[w / per]) * per + w % per;
      const float a = std::bit_cast<float>(before->words[was]), b = std::bit_cast<float>(those.now[w]);
      if (std::isfinite(a) && std::isfinite(b) && (jumps(b - a, before->moved[was]) || (before->moved[was] == 0.0f && std::fabs(b - a) > 0.125f))) other[w / per] = true;
    }
    for (size_t w = 0; before && w < those.now.size(); ++w) {
      const int from = kept.of[w / per];
      if (from < 0) continue;
      const size_t was = size_t(from) * per + w % per;
      const float a = std::bit_cast<float>(before->words[was]), b = std::bit_cast<float>(those.now[w]);
      if (before->words[was] == those.now[w] || !(std::isnormal(a) || a == 0.0f) || !(std::isnormal(b) || b == 0.0f)) continue;
      const float d = b - a;
      kept.moved[w] = d;
      if (other[w / per] || jumps(d, before->moved[was])) continue;
      // a particle's place in its texture's pictures: from one to the next at once, as in values_begin()
      if (per == 40u && (w % per == 10u || w % per == 11u) && (std::fabs(d) > 0.125f || std::fabs(d - before->moved[was]) > 0.5f * std::fabs(d))) continue;
      out[those.at[w]] = std::bit_cast<uint32_t>(b - d * (1.0f - alpha_));
      moved_any = true;
    }
  }
  if (placed() && moved_any) patch_ram(address, out.data(), n * 4u), ++cpu_ptcl_hits_;
}

void EngineInterp::vsh_uniform_end() {
  if (saved_vsh_.empty()) return;
  const SavedBytes& sb = saved_vsh_.back();
  if (!sb.bytes.empty()) memory_.write(sb.addr, sb.bytes.data(), static_cast<uint32_t>(sb.bytes.size()));
  saved_vsh_.pop_back();
}

void EngineInterp::vsh_record_baked(uint32_t cmd_dst, uint32_t reg_idx, uint32_t vec4_count, uint32_t src_va, uint32_t sp, uint32_t lr) {
  if (!enabled() || in_frame_ || cmd_dst < 0x14000000u || src_va < 0x00100000u || src_va >= 0x38000000u) return;
  const bool is_m34 = (vec4_count == 3u);
  const bool is_m44 = (vec4_count == 4u);
  const bool is_pal = (vec4_count >= 6u && vec4_count <= 96u && (vec4_count % 3u) == 0u);
  if (!is_m34 && !is_m44 && !is_pal) return;

  const bool heap = is_heap_addr(src_va, sp);
  const uint32_t tag = heap ? src_va : (lr | 1u);
  const uint64_t base_key = (uint64_t{tag} << 32) | (uint64_t{reg_idx & 0xFFFFu} << 16) | uint64_t{vec4_count & 0xFFFFu};
  const uint32_t ord = baked_seq_[base_key]++;
  const uint64_t key = base_key ^ (uint64_t{ord} * 0x9E3779B97F4A7C15ull);

  if (is_m34) {
    float cur[3][4];
    memory_.read(src_va, cur, sizeof cur);
    Mtx34 cm = make_mtx34(cur);
    building_baked_34_[key] = cm;
    if (const auto it = prev_baked_34_.find(key); it != prev_baked_34_.end() && std::memcmp(it->second.m, cur, sizeof cur) != 0) {
      BakedVshPatch bp{};
      bp.cmd_dst = cmd_dst;
      bp.vec4_count = 3u;
      bp.prev34 = it->second;
      bp.curr34 = cm;
      building_baked_patches_.push_back(std::move(bp));
    }
    return;
  }
  if (is_m44) {
    float cur[4][4];
    memory_.read(src_va, cur, sizeof cur);
    Mtx44 cm{};
    std::memcpy(cm.m, cur, sizeof cur);
    building_baked_44_[key] = cm;
    if (const auto it = prev_baked_44_.find(key); it != prev_baked_44_.end() && std::memcmp(it->second.m, cur, sizeof cur) != 0) {
      BakedVshPatch bp{};
      bp.cmd_dst = cmd_dst;
      bp.vec4_count = 4u;
      bp.prev44 = it->second;
      bp.curr44 = cm;
      building_baked_patches_.push_back(std::move(bp));
    }
    return;
  }
  const uint32_t nbones = vec4_count / 3u;
  const uint32_t nbytes = vec4_count * 16u;
  std::vector<float> cur_buf(vec4_count * 4u);
  memory_.read(src_va, cur_buf.data(), nbytes);
  std::vector<Mtx34> bones(nbones);
  for (uint32_t i = 0; i < nbones; ++i) {
    float m[3][4];
    std::memcpy(m, &cur_buf[i * 12u], sizeof m);
    bones[i] = make_mtx34(m);
  }
  if (const auto it = prev_baked_pal_.find(key); it != prev_baked_pal_.end() && it->second.size() == nbones) {
    bool diff = false;
    for (uint32_t i = 0; i < nbones; ++i)
      if (std::memcmp(it->second[i].m, bones[i].m, sizeof bones[i].m) != 0) { diff = true; break; }
    if (diff) {
      BakedVshPatch bp{};
      bp.cmd_dst = cmd_dst;
      bp.vec4_count = vec4_count;
      bp.prev_pal = it->second;
      bp.curr_pal = bones;
      building_baked_patches_.push_back(std::move(bp));
    }
  }
  building_baked_pal_[key] = std::move(bones);
}

// CTRN_STUCK=n (a test): what the lists send that moves from one step to the next but never between two images of a
// step, every n steps: register (uniforms: cXX, and how many words), how many draws of it, and one of them (its place in
// the list, the values before and after)
void EngineInterp::stuck_values(uint32_t phys, uint32_t size) const {
  static const int every = std::atoi(std::getenv("CTRN_STUCK"));
  struct Seen { std::vector<uint32_t> words, before; uint64_t image = 0, tick = 0; uint32_t within = 0, across = 0, at = 0; };
  static std::unordered_map<uint64_t, Seen> seen;
  static std::unordered_map<uint64_t, uint32_t> rank;
  static uint64_t image = 0, told = 0;
  if (cmdlist_pass_idx_ == 0) {
    rank.clear(), ++image;
    if (ticks_ >= told + every) {
      struct Sum { uint32_t stuck = 0, moving = 0; const Seen* one = nullptr; };
      std::map<std::pair<uint32_t, uint32_t>, Sum> sums;
      for (const auto& [k, v] : seen) {
        Sum& t = sums[{static_cast<uint32_t>(k >> 44), static_cast<uint32_t>(v.words.size())}];
        if (v.across >= 3 && !v.within) { if (!t.stuck++ || v.across > t.one->across) t.one = &v; }
        else t.moving += v.within != 0;
      }
      std::printf("[stuck] steps %llu to %llu\n", static_cast<unsigned long long>(told), static_cast<unsigned long long>(ticks_));
      for (const auto& [k, t] : sums) {
        if (!t.stuck) continue;
        std::printf("[stuck]   %s%03x %3u words: %u stuck, %u moving; %08x x%u:", k.first & 0x1000u ? "c" : " ", k.first & 0xFFFu, k.second, t.stuck, t.moving, t.one->at, t.one->across);
        for (size_t w = 0, n = 0; w < t.one->words.size() && n < 6; ++w) {
          if (t.one->words[w] == t.one->before[w]) continue;
          float a, b;
          std::memcpy(&a, &t.one->before[w], 4), std::memcpy(&b, &t.one->words[w], 4), ++n;
          if (k.first & 0x1000u) std::printf(" [%zu] %.4g>%.4g", w, a, b);
          else std::printf(" [%zu] %08x>%08x", w, t.one->before[w], t.one->words[w]);
        }
        std::printf("\n");
      }
      std::fflush(stdout);
      seen.clear(), told = ticks_;
    }
  }
  uint32_t tex = 0, uniform = 0, cb_size[2] = {}, cb_addr[2] = {};
  for (uint32_t jumps = 0; jumps < 4096u && size >= 8u && size <= 0x400000u; ++jumps) {
    const uint32_t n = size / 4u;
    const uint8_t* raw = memory_.physical(phys, n * 4u);
    if (!raw) return;
    const auto word = [&](uint32_t i) { uint32_t v; std::memcpy(&v, raw + i * 4u, 4); return v; };
    uint32_t next = 0, next_size = 0;
    for (uint32_t i = 0; i + 2u <= n && !next_size;) {
      const uint32_t hdr = word(i + 1u), reg = hdr & 0xFFFFu, extra = hdr >> 20 & 0xFFu;
      if (reg >= 0x300u || i + 2u + extra > n) return;
      std::vector<uint32_t> values(extra + 1u);
      for (uint32_t k = 0; k <= extra; ++k) {
        const uint32_t r = hdr >> 31 ? reg + k : reg, v = values[k] = k ? word(i + 1u + k) : word(i);
        if (r == 0x085u) tex = v;
        else if (r == 0x2C0u) uniform = v & 0xFFu;
        else if (r == 0x238u || r == 0x239u) cb_size[r - 0x238u] = (v & 0x1FFFFFu) * 8u;
        else if (r == 0x23Au || r == 0x23Bu) cb_addr[r - 0x23Au] = (v & 0x1FFFFFFFu) * 8u;
        else if (r == 0x23Cu || r == 0x23Du) next = cb_addr[r - 0x23Cu], next_size = cb_size[r - 0x23Cu];
      }
      if ((reg < 0x200u || reg == 0x232u || reg == 0x233u || reg == 0x2C1u || (reg == 0x2C0u && extra)) && reg != 0x085u && reg != 0x095u && reg != 0x09Du) {
        const uint32_t name = reg >= 0x2C0u ? 0x1000u | uniform : reg;
        const uint64_t kind = uint64_t{name} << 44 | (uint64_t{tex} & 0xFFFFFFFu) << 12;
        Seen& s = seen[kind | std::min(rank[kind]++, 4095u)];
        if (s.image + 1u == image && s.words.size() == values.size() && s.words != values) {
          ++(s.tick == ticks_ ? s.within : s.across);
          if (s.tick != ticks_) s.before = s.words, s.at = phys + i * 4u;
        }
        s.words = std::move(values), s.image = image, s.tick = ticks_;
      }
      i += 2u + extra;
      i += i & 1u;
    }
    if (!next_size) return;
    phys = next, size = next_size;
  }
}

bool EngineInterp::cmdlist_begin(uint32_t phys_addr, uint32_t size) {
  saved_cmdlist_spans_.clear();
  saved_cmdlist_blob_.clear();
  static const bool dbg = std::getenv("CTRN_CMDLIST_DEBUG") != nullptr;
  static uint64_t dbg_calls = 0;
  if (dbg && ++dbg_calls >= 50 && dbg_calls < 75) {
    std::printf("[cmdlist-dbg] #%llu phys=%08x sz=%u active=%d in_frame=%d cmdmode=%d is_last=%d\n",
                static_cast<unsigned long long>(dbg_calls), phys_addr, size, active() ? 1 : 0,
                in_frame_ ? 1 : 0, cmdlist_mode_ ? 1 : 0, is_last_ ? 1 : 0);
    std::fflush(stdout);
  }
  if (!active() || !cmdlist_mode_ || size < 8u || size > 4u * 1024u * 1024u) return false;

  static const bool stuck = std::getenv("CTRN_STUCK") != nullptr;
  if (stuck) stuck_values(phys_addr, size);
  const uint32_t pass = cmdlist_pass_idx_++;
  // CTRN_INTERP_VEC: what of it is blended, a mask (default 5): 1 the 1-2 vec4 uniforms, 2 the combiner and blend colours
  // (off: paired by place they took another object's, A Link Between Worlds' castle darker between two steps than at
  // both), 4 the layout blocks' corner colours;
  // 0 none of them (left at the step's value)
  static const int vec_mask = std::getenv("CTRN_INTERP_VEC") ? std::atoi(std::getenv("CTRN_INTERP_VEC")) : 5;
  bool any_patched = false;

  auto save_and_write_phys = [&](uint32_t paddr, const void* data, uint32_t nbytes) {
    uint8_t* ptr = memory_.physical(paddr, nbytes);
    if (!ptr) return;
    const uint32_t off = static_cast<uint32_t>(saved_cmdlist_blob_.size());
    saved_cmdlist_blob_.resize(off + nbytes);
    std::memcpy(saved_cmdlist_blob_.data() + off, ptr, nbytes);
    saved_cmdlist_spans_.push_back({paddr, off, nbytes});
    std::memcpy(ptr, data, nbytes);
    any_patched = true;
  };

  auto decode_f24 = [](uint32_t raw) -> float {
    raw &= 0xFFFFFFu;
    if (raw == 0u) return 0.0f;
    const uint32_t sign = (raw >> 23) & 1u, exp = (raw >> 16) & 0x7Fu, mant = raw & 0xFFFFu;
    if (exp == 0u) return sign ? -0.0f : 0.0f;
    uint32_t bits = (exp == 0x7Fu) ? ((sign << 31) | 0x7F800000u)
                                   : ((sign << 31) | ((exp + 64u) << 23) | (mant << 7));
    float f = 0.0f;
    std::memcpy(&f, &bits, 4);
    return f;
  };
  auto encode_f24 = [](float v) -> uint32_t {
    uint32_t u = 0u;
    std::memcpy(&u, &v, 4);
    const uint32_t sign = (u >> 31) & 1u;
    const int exp = static_cast<int>((u >> 23) & 0xFFu) - 64;
    if (exp <= 0) return sign << 23;
    if (exp >= 0x7F) return (sign << 23) | 0x7F0000u;
    const uint32_t mant = (u >> 7) & 0xFFFFu;
    return (sign << 23) | (static_cast<uint32_t>(exp) << 16) | mant;
  };

  auto patch_rows_at = [&](uint32_t phys_w0, uint32_t phys_rest, uint32_t nvec4, const float* rows, bool is_f24) {
    if (is_f24) {
      uint32_t packed[96 * 3];
      for (uint32_t r = 0; r < nvec4; ++r) {
        const uint32_t fx = encode_f24(rows[r * 4u + 0u]);
        const uint32_t fy = encode_f24(rows[r * 4u + 1u]);
        const uint32_t fz = encode_f24(rows[r * 4u + 2u]);
        const uint32_t fw = encode_f24(rows[r * 4u + 3u]);
        packed[r * 3u + 0u] = (fw << 8) | (fz >> 16);
        packed[r * 3u + 1u] = ((fz & 0xFFFFu) << 16) | (fy >> 8);
        packed[r * 3u + 2u] = ((fy & 0xFFu) << 24) | fx;
      }
      save_and_write_phys(phys_w0, &packed[0], 4u);
      save_and_write_phys(phys_rest, &packed[1], (nvec4 * 3u - 1u) * 4u);
      ++cmdlist_patched_;
      return;
    }
    const uint32_t nwords = nvec4 * 4u;
    uint32_t w0 = 0;
    std::memcpy(&w0, &rows[3], 4);
    save_and_write_phys(phys_w0, &w0, 4u);
    uint32_t rest[96 * 4];
    std::memcpy(&rest[0], &rows[2], 4);
    std::memcpy(&rest[1], &rows[1], 4);
    std::memcpy(&rest[2], &rows[0], 4);
    for (uint32_t r = 1; r < nvec4; ++r)
      for (uint32_t k = 0; k < 4u; ++k)
        std::memcpy(&rest[3u + (r - 1u) * 4u + k], &rows[r * 4u + (3u - k)], 4);
    save_and_write_phys(phys_rest, rest, (nwords - 1u) * 4u);
    ++cmdlist_patched_;
  };
  // rows of a float32 uniform block past its first word: 4 words a row, w first, at phys on
  auto patch_tail_rows = [&](uint32_t phys, uint32_t nrows, const float* rows) {
    uint32_t words[16];
    for (uint32_t r = 0; r < nrows; ++r)
      for (uint32_t k = 0; k < 4u; ++k) std::memcpy(&words[r * 4u + k], &rows[r * 4u + (3u - k)], 4);
    save_and_write_phys(phys, words, nrows * 16u);
    ++cmdlist_patched_;
  };
  // a vertex array between the steps: the step's bytes, its moving floats on their way
  static thread_local std::vector<uint8_t> vtx_tmp;
  auto apply_vtx = [&](const VtxPatch& v) {
    vtx_tmp.assign(active_vtx_bytes_.begin() + v.bytes_off, active_vtx_bytes_.begin() + v.bytes_off + v.nbytes);
    for (uint32_t e = v.ent_off; e < v.ent_off + v.ent_n; ++e) {
      const VtxEnt& t = active_vtx_ents_[e];
      const float f = t.a + (t.b - t.a) * alpha_;
      std::memcpy(vtx_tmp.data() + t.at, &f, 4);
    }
    save_and_write_phys(v.phys, vtx_tmp.data(), v.nbytes);
    ++cmdlist_patched_;
  };

  // FAST PATH: native 51's mode 10, for the images before the step's own when the game drew each at the same place
  // (Super Pokemon Rumble: each put there before it runs): the same list but the matrices the natives placed, the
  // first image's scan done again at each cost 0.4 ms (the step's own, elsewhere, is scanned in full as before)
  if (placed_by_step_ && !is_last_ && cur_sub_idx_ > 0u && pass < pass_cache_.size()) {
    const PassCache& pc = pass_cache_[pass];
    if (pc.valid && pc.phys_addr == phys_addr && pc.size == size) {
      if (!placed()) return false; // curr_cl_* already recorded on sub == 0, alpha == 1.0 needs no patch
      cmdlist_hits_ += pc.hits_in_pass;
      cmdlist_fast_hits_ += pc.patch_count;
      const uint32_t end = pc.patch_start + pc.patch_count;
      for (uint32_t idx = pc.patch_start; idx < end; ++idx) {
        const CmdPatch& p = active_cmd_patches_[idx];
        const bool is_f24 = (p.flags & 2u) != 0u;
        if (p.flags & 32u) { // a vertex array the game wrote this step
          apply_vtx(active_vtx_patches_[p.pal_off]);
        } else if (p.flags & 8u) { // a combiner/blend colour (RGBA8)
          uint32_t out = 0;
          for (int c = 0; c < 4; ++c)
            out |= static_cast<uint32_t>(std::lround(p.prev44.m[0][c] + (p.curr44.m[0][c] - p.prev44.m[0][c]) * alpha_)) << (8 * c);
          save_and_write_phys(p.phys_w0, &out, 4u);
        } else if (p.flags & (4u | 16u)) { // 1-4 vec4 values (colours, fades, scrolls, a block's piece) on their way
          float out[4][4];
          for (uint32_t r = 0; r < p.nvec4; ++r)
            for (int c = 0; c < 4; ++c) out[r][c] = p.prev44.m[r][c] + (p.curr44.m[r][c] - p.prev44.m[r][c]) * alpha_;
          if (p.flags & 16u) patch_tail_rows(p.phys_w0, p.nvec4, &out[0][0]);
          else patch_rows_at(p.phys_w0, p.phys_rest, p.nvec4, &out[0][0], is_f24);
        } else if (p.nvec4 == 3u) {
          float out[3][4];
          interp_mtx34(p.prev34, p.curr34, alpha_, out);
          patch_rows_at(p.phys_w0, p.phys_rest, 3u, &out[0][0], is_f24);
        } else if (p.nvec4 == 4u) {
          float out[4][4];
          if (p.flags & 1u) {
            float o34[3][4];
            interp_mtx34(p.prev34, p.curr34, alpha_, o34);
            std::memcpy(out, o34, sizeof o34);
            std::memcpy(out[3], p.curr44.m[3], 16);
          } else {
            for (int r = 0; r < 4; ++r)
              for (int c = 0; c < 4; ++c)
                out[r][c] = p.prev44.m[r][c] + (p.curr44.m[r][c] - p.prev44.m[r][c]) * alpha_;
          }
          patch_rows_at(p.phys_w0, p.phys_rest, 4u, &out[0][0], is_f24);
        } else {
          const uint32_t nbones = p.nvec4 / 3u;
          float out_buf[96 * 4];
          for (uint32_t b = 0; b < nbones; ++b) {
            float out_m[3][4];
            interp_mtx34(active_pal_prev_[p.pal_off + b], active_pal_curr_[p.pal_off + b], alpha_, out_m);
            std::memcpy(&out_buf[b * 12u], out_m, sizeof out_m);
          }
          patch_rows_at(p.phys_w0, p.phys_rest, p.nvec4, out_buf, is_f24);
        }
      }
      return any_patched;
    }
  }

  // FULL SCAN PATH:
  // - Runs on every image and records curr_cl_* ONLY on is_last_.
  // - With mode 10 (placed_by_step_): on the first image before the step's own, for the images after it at the same
  //   place; the step's values recorded from the step's own list only (is_last_), as before.
  const bool build_cache = placed_by_step_ && !is_last_ && cur_sub_idx_ == 0u;
  const bool record_curr = is_last_;
  const uint32_t patch_start = static_cast<uint32_t>(active_cmd_patches_.size());
  uint32_t hits_in_pass = 0;

  bool cur_f32 = false;
  uint32_t cur_reg = 0;
  uint32_t draw_idx = 0;
  // PICA texture units 0–2 store their texture addresses in these registers.
  constexpr std::array<uint32_t, 3> texture_address_regs = {0x085u, 0x095u, 0x09Du};
  std::array<uint32_t, texture_address_regs.size()> texture_addresses{};
  uint32_t cb_size[2] = {}, cb_addr[2] = {};

  uint32_t cur_phys = phys_addr;
  uint32_t cur_size = size;
  uint32_t jumps = 0;

  // The 3x4 matrices that moved since the previous tick, kept until the list is read: which earlier matrix is the
  // same object's is decided with the whole group (the objects of one texture) known.
  struct MovedM34 {
    uint64_t base, key;
    uint32_t ord, phys_w0, phys_rest;
    bool is_f24;
    float cur[3][4];
  };
  static thread_local std::vector<MovedM34> moved_m34;
  moved_m34.clear();
  // the earlier ones found again as they were (a matrix that did not move): no other's to take (below)
  static thread_local std::vector<uint64_t> kept_m34;
  kept_m34.clear();

  auto is_affine_row3 = [](const float r[4]) {
    return std::fabs(r[0]) < 1e-4f && std::fabs(r[1]) < 1e-4f && std::fabs(r[2]) < 1e-4f &&
           std::fabs(r[3] - 1.0f) < 1e-4f;
  };

  // CTRN_INTERP_VTX=0: the vertex arrays the game writes each step left at the step's (particles, sword trails)
  static const bool vtx_on = !(std::getenv("CTRN_INTERP_VTX") && std::atoi(std::getenv("CTRN_INTERP_VTX")) == 0);
  uint32_t vr[0x30] = {}; // the vertex registers 0x200-0x22F as the list sets them
  auto vtx_draw = [&](bool indexed) {
    const uint32_t base = (vr[0x00] & 0x0FFFFFFFu) << 3, count = vr[0x28];
    if (!count || count > 16384u) return;
    const uint64_t formats = vr[0x01] | uint64_t{vr[0x02]} << 32;
    uint64_t base_key = (uint64_t{pass} << 48) | 0x22E0000ull;
    for (uint32_t address : texture_addresses) base_key = (base_key ^ (address & 0x0FFFFFFFu)) * 0x9E3779B97F4A7C15ull;
    const uint64_t draw_key = base_key ^ (uint64_t{cl_seq_.next_seq(base_key)} * 0x9E3779B97F4A7C15ull);
    bool ranged = false;
    uint32_t low = 0, high = 0;
    uint64_t draw_hash = 0xCBF29CE484222325ull;
    for (uint32_t l = 0; l < 12u; ++l) {
      const uint32_t cfg_lo = vr[0x04 + l * 3u], cfg_hi = vr[0x05 + l * 3u], ncomp = cfg_hi >> 28;
      const uint32_t stride = cfg_hi >> 16 & 0xFFu;
      if (!ncomp || !stride) continue;
      // the array's fields as the GPU reads them (picanative's vertex::decode): which bytes are floats
      uint32_t floats[16], nfloats = 0, size = 0;
      uint64_t sig = stride;
      const uint64_t comps = cfg_lo | uint64_t{cfg_hi & 0xFFFFu} << 32;
      for (uint32_t slot = 0; slot < std::min(ncomp, 12u); ++slot) {
        const uint32_t id = comps >> (slot * 4u) & 0xFu;
        if (id >= 12u) { size = (size + 3u) / 4u * 4u + (id - 11u) * 4u; continue; }
        const uint32_t nib = formats >> (id * 4u) & 0xFu, type = nib & 3u, n = (nib >> 2) + 1u;
        const uint32_t csize = type <= 1u ? 1u : type == 2u ? 2u : 4u;
        size = (size + csize - 1u) / csize * csize;
        for (uint32_t c = 0; c < n && type == 3u && nfloats < 16u; ++c) floats[nfloats++] = size + c * 4u;
        size += csize * n;
        sig = (sig ^ (uint64_t{nib} << 8 | slot)) * 0x100000001B3ull;
      }
      if (!nfloats || size > stride) continue;
      const uint32_t phys = base + (vr[0x03 + l * 3u] & 0x0FFFFFFFu);
      // placed by the game's override already (native 82, kind 3): blended again, its pictures moved by the square of the time
      if (std::any_of(placed_arrays_.begin(), placed_arrays_.end(), [&](const auto& a) { return phys < a.second && phys + stride * (indexed ? 1u : vr[0x2A] + 1u) > a.first; })) continue;
      const uint64_t key = draw_key ^ (uint64_t{l + 1u} * 0xD6E8FEB86659FD93ull);
      const VtxSnap* prev = prev_cl_vtx_.find(key);
      if (!prev || prev->sig != sig) {
        if (record_curr) curr_cl_vtx_.emplace_or_assign(key, VtxSnap{sig, phys, 0, 0, 0, 0});
        continue;
      }
      if (!ranged) { // the vertices the draw names: lowest to highest
        ranged = true;
        if (!indexed) {
          low = vr[0x2A], high = low + count - 1u;
          draw_hash = (uint64_t{low} << 32 | count) * 0x9E3779B97F4A7C15ull;
        } else {
          const bool wide = vr[0x27] >> 31;
          const uint8_t* ib = memory_.physical(base + (vr[0x27] & 0x0FFFFFFFu), count * (wide ? 2u : 1u));
          if (!ib) return;
          low = UINT32_MAX, high = 0;
          for (uint32_t k = 0; k < count; ++k) {
            const uint32_t v = wide ? (ib[k * 2u] | ib[k * 2u + 1u] << 8) : ib[k];
            low = std::min(low, v), high = std::max(high, v);
            draw_hash = (draw_hash ^ v) * 0x100000001B3ull;
          }
        }
      }
      const uint32_t nverts = high - low + 1u, start = phys + low * stride;
      const uint32_t nbytes = (nverts - 1u) * stride + size;
      if (nverts > 16384u || nbytes > 256u * 1024u) continue;
      const uint8_t* cur = memory_.physical(start, nbytes);
      if (!cur) continue;
      // kept and blended only once the array changed two steps running: moved (the game's buffers of a step) or
      // written where it stays (a sword's trail). One that changed once may be another model's, taking this place
      // among the draws (culling); one that stays as it was is a model's own
      uint64_t h = 0xCBF29CE484222325ull;
      const uint32_t samples = std::min(nverts, 32u);
      for (uint32_t s = 0; s < samples; ++s) {
        const uint8_t* p = cur + uint64_t{s} * nverts / samples * stride;
        uint32_t b = 0; // by words (a quarter of the multiplies): only ever compared with itself a step later
        for (uint32_t w; b + 4u <= size; b += 4u) std::memcpy(&w, p + b, 4), h = (h ^ w) * 0x100000001B3ull;
        for (; b < size; ++b) h = (h ^ p[b]) * 0x100000001B3ull;
      }
      const bool moved = prev->phys != phys || (prev->hash && prev->hash != h);
      if (g_moved_dbg_on && record_curr) ++g_moved_dbg[6u << 8 | (prev->phys != phys ? 2u : moved ? 1u : 0u)][0];
      if (!moved) {
        if (record_curr) curr_cl_vtx_.emplace_or_assign(key, VtxSnap{sig, phys, 0, 0, 0, h, draw_hash});
        continue;
      }
      if (record_curr && curr_cl_vtx_pool_.size() + nbytes <= 8u * 1024u * 1024u) {
        const uint32_t off = static_cast<uint32_t>(curr_cl_vtx_pool_.size());
        curr_cl_vtx_pool_.insert(curr_cl_vtx_pool_.end(), cur, cur + nbytes);
        curr_cl_vtx_.emplace_or_assign(key, VtxSnap{sig, phys, off, nbytes, nverts, h, draw_hash});
      }
      // as many vertices as the step before, drawn the same way: a line growing or shrinking (Kirby's yarn drawn in),
      // or other vertices of the array drawn, puts other points in the same slots, blended they stretched across the
      // screen
      if (is_last_ || !prev->nbytes || prev->nverts != nverts || prev->draw != draw_hash) continue;
      // slot for slot, the whole array or none of it: blended when each of its values moved all of a piece, or by less
      // than half the array's spread of it at both steps (and 48 at most). Left at the step's: another particle in the
      // slot, a shape that became another (Mario Golf's aiming arrow at the top, a thin line at the bottom the step
      // after, blended into a long spike)
      const uint8_t* pb = prev_cl_vtx_pool_.data() + prev->off;
      const uint32_t nv = nverts, ent_off = static_cast<uint32_t>(active_vtx_ents_.size());
      float alo[16], ahi[16], lo[16], hi[16], dlo[16], dhi[16];
      for (uint32_t f = 0; f < nfloats; ++f) alo[f] = lo[f] = dlo[f] = INFINITY, ahi[f] = hi[f] = dhi[f] = -INFINITY;
      bool ok = true;
      for (uint32_t v = 0; v < nv && ok; ++v)
        for (uint32_t f = 0; f < nfloats; ++f) {
          float a, b;
          std::memcpy(&a, pb + v * stride + floats[f], 4), std::memcpy(&b, cur + v * stride + floats[f], 4);
          if (!std::isfinite(a) || !std::isfinite(b) || std::fabs(b - a) > 48.0f) { ok = false; break; }
          alo[f] = std::min(alo[f], a), ahi[f] = std::max(ahi[f], a);
          lo[f] = std::min(lo[f], b), hi[f] = std::max(hi[f], b);
          dlo[f] = std::min(dlo[f], b - a), dhi[f] = std::max(dhi[f], b - a);
        }
      // each value (x, a colour channel...): moved all of a piece, or by less than half its spread at both steps
      for (uint32_t f = 0; f < nfloats && ok; ++f) {
        const float d = std::max(std::fabs(dlo[f]), std::fabs(dhi[f]));
        const bool rigid = dhi[f] - dlo[f] <= 1e-3f * std::max(1.0f, d);
        // all of a piece by about a whole number: a scrolling texture wrapping round (Mario Golf's dotted aim line,
        // +0.05 a step then -0.95, its arrow slid down the line); left at the step's
        if (rigid && d >= 0.5f && std::fabs(d - std::round(d)) < 0.1f) { ok = false; break; }
        ok = rigid || d <= 0.5f * std::min(hi[f] - lo[f], ahi[f] - alo[f]);
      }
      if (g_moved_dbg_on && record_curr) ++g_moved_dbg[7u << 8 | 1u][ok ? 1 : 0];
      for (uint32_t v = 0; v < nv && ok; ++v)
        for (uint32_t f = 0; f < nfloats; ++f) {
          float a, b;
          std::memcpy(&a, pb + v * stride + floats[f], 4), std::memcpy(&b, cur + v * stride + floats[f], 4);
          if (a != b) active_vtx_ents_.push_back({v * stride + floats[f], a, b});
        }
      const uint32_t ent_n = static_cast<uint32_t>(active_vtx_ents_.size()) - ent_off;
      if (g_moved_dbg_on && record_curr) ++g_moved_dbg[7u << 8][ent_n ? 2 : 1], g_moved_dbg[7u << 8][0] += nv;
      if (!ent_n) continue;
      const uint32_t bytes_off = static_cast<uint32_t>(active_vtx_bytes_.size());
      active_vtx_bytes_.insert(active_vtx_bytes_.end(), cur, cur + nbytes);
      active_vtx_patches_.push_back({start, nbytes, bytes_off, ent_off, ent_n});
      apply_vtx(active_vtx_patches_.back());
      ++cmdlist_hits_;
      ++hits_in_pass;
      if (build_cache) {
        CmdPatch cp{};
        cp.flags = 32u;
        cp.pal_off = static_cast<uint32_t>(active_vtx_patches_.size() - 1u);
        active_cmd_patches_.push_back(cp);
      }
    }
  };

  for (;;) {
    if (cur_size < 8u || cur_size > 4u * 1024u * 1024u) break;
    const uint32_t n_u32 = cur_size / 4u;
    const uint8_t* raw = memory_.physical(cur_phys, n_u32 * 4u);
    if (!raw) break;
    scratch_ws_.resize(n_u32);
    std::memcpy(scratch_ws_.data(), raw, n_u32 * 4u);
    const uint32_t* ws = scratch_ws_.data();

    bool jumped = false;
    uint32_t next_phys = 0, next_size = 0;

    for (size_t i = 0; i + 2 <= n_u32;) {
      const uint32_t first = ws[i], hdr = ws[i + 1];
      const uint32_t reg = hdr & 0xFFFFu, extra = (hdr >> 20) & 0xFFu;
      const bool consec = (hdr >> 31) != 0;
      if (reg >= 0x300u) break;
      if (i + 2u + extra > n_u32) break;

      const uint32_t last_reg = reg + (consec ? extra : 0u);
      if (reg <= texture_address_regs.back() && last_reg >= texture_address_regs.front()) {
        const uint32_t mask = (hdr >> 16) & 0xFu;
        const uint32_t bits = ((mask & 1u) ? 0xFFu : 0u) | ((mask & 2u) ? 0xFF00u : 0u) |
                              ((mask & 4u) ? 0xFF0000u : 0u) | ((mask & 8u) ? 0xFF000000u : 0u);
        for (size_t unit = 0; unit < texture_address_regs.size(); ++unit) {
          const uint32_t target = texture_address_regs[unit];
          if (target < reg || target > last_reg) continue;
          const uint32_t offset = consec ? target - reg : extra;
          const uint32_t value = offset ? ws[i + 1u + offset] : first;
          texture_addresses[unit] = (texture_addresses[unit] & ~bits) | (value & bits);
        }
      }
      // CTRN_CMDLIST_DIFF=1 (a test): at each step's last image, the registers whose values differ from the step
      // before's at the same place of the same pass, counted, printed every 30 steps
      static const bool diff_dbg = std::getenv("CTRN_CMDLIST_DIFF") != nullptr;
      if (diff_dbg && record_curr) {
        static std::vector<std::vector<uint32_t>> before(64), now(64);
        static std::map<uint32_t, uint32_t> changed_regs;
        static uint32_t steps = 0;
        if (pass == 0 && i == 0 && cur_phys == phys_addr) {
          before.swap(now);
          for (auto& w : now) w.clear();
          if (++steps % 30 == 0) {
            std::printf("[cmdlist-diff]");
            for (const auto& [r, n] : changed_regs) std::printf(" %03x:%u", r, n);
            for (const auto& [k, v] : g_moved_dbg) std::printf(" [%u/%u %u,%u,%u]", k >> 8, k & 0xFFu, v[0], v[1], v[2]);
            g_moved_dbg.clear();
            std::printf("\n");
            std::fflush(stdout);
            changed_regs.clear();
          }
        }
        if (pass < 64) {
          auto& cur_words = now[pass];
          for (uint32_t k = 0; k <= extra; ++k) {
            const uint32_t r = consec ? reg + k : reg;
            const uint32_t v = k ? ws[i + 1u + k] : first;
            const size_t at = cur_words.size();
            cur_words.push_back(r), cur_words.push_back(v);
            if (at + 1 < before[pass].size() && before[pass][at] == r && before[pass][at + 1] != v) ++changed_regs[r];
          }
        }
      }
      // the texture combiner stages' constant colours and the blend colour (fades, flashes, tints: RGBA8), each on its
      // way between the steps as the 1-2 vec4 uniforms below; a channel that jumps leaves the colour at the step's.
      // Off by default (CTRN_INTERP_VEC).
      if ((vec_mask & 2) && !arrays_only_ && (!palettes_only_ || but_matrices_) && ((hdr >> 16) & 0xFu) == 0xFu && reg <= 0x103u && last_reg >= 0x0C3u) {
        for (uint32_t k = 0; k <= extra; ++k) {
          const uint32_t r = consec ? reg + k : reg;
          if (r != 0x0C3u && r != 0x0CBu && r != 0x0D3u && r != 0x0DBu && r != 0x0F3u && r != 0x0FBu && r != 0x103u) continue;
          const uint32_t v = k ? ws[i + 1u + k] : first;
          const uint32_t phys = cur_phys + static_cast<uint32_t>((k ? i + 1u + k : i) * 4u);
          uint64_t base_key = (uint64_t{pass} << 48) | (uint64_t{0x1000u | r} << 16);
          for (uint32_t address : texture_addresses) base_key = (base_key ^ (address & 0x0FFFFFFFu)) * 0x9E3779B97F4A7C15ull;
          const uint64_t key = base_key ^ (uint64_t{cl_seq_.next_seq(base_key)} * 0x9E3779B97F4A7C15ull);
          Mtx44 cur{};
          for (int c = 0; c < 4; ++c) cur.m[0][c] = static_cast<float>(v >> (8 * c) & 0xFFu);
          if (record_curr) curr_cl_mtx44_.emplace_or_assign(key, cur);
          if (is_last_) continue;
          const Mtx44* prev = prev_cl_mtx44_.find(key);
          if (!prev) {
            if (g_moved_dbg_on && build_cache) ++g_moved_dbg[3u << 8][0];
            continue;
          }
          bool ok = true, changed = false;
          uint32_t out = 0;
          for (int c = 0; c < 4; ++c) {
            const float a = prev->m[0][c], b = cur.m[0][c];
            changed |= a != b;
            ok &= std::fabs(b - a) <= 100.0f;
            out |= static_cast<uint32_t>(std::lround(a + (b - a) * alpha_)) << (8 * c);
          }
          if (g_moved_dbg_on && build_cache && changed) ++g_moved_dbg[3u << 8][ok ? 2 : 1];
          if (!ok || !changed) continue;
          ++cmdlist_hits_;
          save_and_write_phys(phys, &out, 4u);
          if (build_cache) {
            CmdPatch cp{};
            cp.phys_w0 = phys;
            cp.flags = 8u;
            cp.prev44 = *prev;
            cp.curr44 = cur;
            active_cmd_patches_.push_back(cp);
          }
        }
      }
      if (vtx_on && (!palettes_only_ || but_matrices_) && reg <= 0x22Fu && last_reg >= 0x200u) {
        const uint32_t mask = (hdr >> 16) & 0xFu;
        const uint32_t bits = ((mask & 1u) ? 0xFFu : 0u) | ((mask & 2u) ? 0xFF00u : 0u) |
                              ((mask & 4u) ? 0xFF0000u : 0u) | ((mask & 8u) ? 0xFF000000u : 0u);
        for (uint32_t k = 0; k <= extra; ++k) {
          const uint32_t r = consec ? reg + k : reg;
          if (r < 0x200u || r > 0x22Fu) continue;
          if (r == 0x22Eu || r == 0x22Fu) vtx_draw(r == 0x22Fu);
          else vr[r - 0x200u] = (vr[r - 0x200u] & ~bits) | ((k ? ws[i + 1u + k] : first) & bits);
        }
      }
      // a command writing 0x2C0 on to 0x2C1.. (consecutive): the index, then the data (Donkey Kong Country Returns 3D's
      // [index, 0x804F02C0, a vec4] for each row of its matrices): the data as a write of 0x2C1
      const bool lead = reg == 0x2C0u && consec && extra >= 3u && extra <= 8u;
      if (reg == 0x2C0u && !lead) {
        cur_f32 = (first >> 31) != 0;
        cur_reg = first & 0xFFu;
      } else if (reg == 0x22Eu || reg == 0x22Fu) {
        ++draw_idx;
      } else if (reg >= 0x238u && reg <= 0x23Du) {
        for (uint32_t k = 0; k <= extra; ++k) {
          const uint32_t r = consec ? (reg + k) : reg;
          const uint32_t v = (k == 0u) ? first : ws[i + 1u + k];
          if (r == 0x238u || r == 0x239u) cb_size[r - 0x238u] = (v & 0x1FFFFFu) * 8u;
          else if (r == 0x23Au || r == 0x23Bu) cb_addr[r - 0x23Au] = (v & 0x1FFFFFFFu) * 8u;
          else if (r == 0x23Cu || r == 0x23Du) {
            const uint32_t ch = r - 0x23Cu;
            next_phys = cb_addr[ch];
            next_size = cb_size[ch];
            jumped = true;
          }
        }
        if (jumped) break;
      } else if (lead || (reg >= 0x2C1u && reg <= 0x2C8u && (!consec || (reg + extra <= 0x2C8u)))) {
        if (lead) cur_f32 = (first >> 31) != 0, cur_reg = first & 0xFFu;
        const uint32_t nwords = lead ? extra : extra + 1u;
        const uint32_t dfirst = lead ? ws[i + 2u] : first; // the data's first word; word k after it at ws[dbase + k]
        const uint32_t dbase = lead ? i + 2u : i + 1u;
        const bool is_f24 = !cur_f32;
        const uint32_t wpr = is_f24 ? 3u : 4u;
        const uint32_t nvec4 = (nwords % wpr == 0u) ? (nwords / wpr) : 0u;
        const bool mtx_ours = !palettes_only_ || (but_matrices_ && !vectors_only_ && !placed_at_.count(cur_phys + static_cast<uint32_t>(i * 4u)));
        const bool is_m34 = mtx_ours && (nvec4 == 3u);
        const bool is_m44 = mtx_ours && (nvec4 == 4u);
        const bool is_pal = !vectors_only_ && (nvec4 >= 6u && nvec4 <= 96u && (nvec4 % 3u) == 0u);
        const bool is_vec = !arrays_only_ && (!palettes_only_ || but_matrices_) && (vec_mask & 1) && (nvec4 == 1u || nvec4 == 2u);
        const bool is_blk = !arrays_only_ && (!palettes_only_ || but_matrices_) && (vec_mask & 4) && !is_f24 && nvec4 >= 5u && nvec4 <= 32u && !is_pal;
        if (g_moved_dbg_on && build_cache && !(is_m34 || is_m44 || is_pal || is_vec || is_blk)) ++g_moved_dbg[4u << 8 | (nwords & 0xFFu)][1];
        if (is_m34 || is_m44 || is_pal || is_vec || is_blk) {
          // Key by (pass, cur_reg, nvec4, texture_addresses, per-texture ordinal) — NOT draw_idx!
          // Frustum culling & dynamic particles shift draw_idx every frame in 3D games (MK7, OoT3D, etc.),
          // which caused scenery & characters to miss prev_cl_* and judder whenever any unrelated object culled.
          uint64_t base_key = (uint64_t{pass} << 48) | (uint64_t{cur_reg & 0xFFu} << 16) | uint64_t{nvec4 & 0xFFFFu};
          for (uint32_t address : texture_addresses)
            base_key = (base_key ^ (address & 0x0FFFFFFFu)) * 0x9E3779B97F4A7C15ull;
          const uint32_t ord = cl_seq_.next_seq(base_key);
          const uint64_t key = base_key ^ (uint64_t{ord} * 0x9E3779B97F4A7C15ull);
          const uint32_t phys_w0 = cur_phys + static_cast<uint32_t>((lead ? dbase : dbase - 1u) * 4u);
          const uint32_t phys_rest = cur_phys + static_cast<uint32_t>((dbase + 1u) * 4u);

          auto decode_rows = [&](float* out_rows) {
            if (is_f24) {
              for (uint32_t r = 0; r < nvec4; ++r) {
                const uint32_t s0 = (r == 0u) ? dfirst : ws[dbase + r * 3u];
                const uint32_t s1 = ws[dbase + r * 3u + 1u];
                const uint32_t s2 = ws[dbase + r * 3u + 2u];
                out_rows[r * 4u + 0u] = decode_f24(s2 & 0xFFFFFFu);
                out_rows[r * 4u + 1u] = decode_f24(((s1 & 0xFFFFu) << 8) | (s2 >> 24));
                out_rows[r * 4u + 2u] = decode_f24(((s0 & 0xFFu) << 16) | (s1 >> 16));
                out_rows[r * 4u + 3u] = decode_f24(s0 >> 8);
              }
              return;
            }
            for (uint32_t r = 0; r < nvec4; ++r) {
              for (uint32_t c = 0; c < 4u; ++c) {
                const uint32_t widx = r * 4u + (3u - c);
                const uint32_t w = (widx == 0u) ? dfirst : ws[dbase + widx];
                std::memcpy(&out_rows[r * 4u + c], &w, 4);
              }
            }
          };

          if (is_m34) {
            float cur[3][4];
            decode_rows(&cur[0][0]);
            const Mtx34* prev = !is_last_ ? prev_cl_mtx34_.find(key) : nullptr;
            if (prev && std::memcmp(prev->m, cur, sizeof cur) == 0) {
              // Static matrix: copy already-decomposed Mtx34 directly into curr_cl_mtx34_ (0 decompose!)
              kept_m34.push_back(key);
              ++cmdlist_hits_;
              ++hits_in_pass;
              if (record_curr) curr_cl_mtx34_.emplace_or_assign(key, *prev);
            } else if (is_last_) {
              if (record_curr) curr_cl_mtx34_.emplace_or_assign(key, make_mtx34(cur));
            } else {
              // one that moved: matched to its earlier self once the whole list is read (match_moved below)
              MovedM34 moved{base_key, key, ord, phys_w0, phys_rest, is_f24, {}};
              std::memcpy(moved.cur, cur, sizeof cur);
              moved_m34.push_back(moved);
            }
          } else if (is_vec) {
            Mtx44 cur{};
            decode_rows(&cur.m[0][0]);
            if (record_curr) curr_cl_mtx44_.emplace_or_assign(key, cur);
            if (!is_last_) {
              if (const Mtx44* prev = prev_cl_mtx44_.find(key)) {
                ++cmdlist_hits_;
                ++hits_in_pass;
                // a value that jumps (a scroll wrapping round, another object's after one culled) or goes from a whole
                // number to another (a switch) is left at the step's
                float out[2][4];
                bool ok = true, changed = false;
                for (uint32_t r = 0; r < nvec4 && ok; ++r)
                  for (int c = 0; c < 4; ++c) {
                    const float a = prev->m[r][c], b = cur.m[r][c];
                    if (!std::isfinite(a) || !std::isfinite(b)) { ok = false; break; }
                    if (a != b) {
                      changed = true;
                      if (std::fabs(b - a) > 0.4f * std::max({1.0f, std::fabs(a), std::fabs(b)}) ||
                          (a == std::floor(a) && b == std::floor(b))) { ok = false; break; }
                    }
                    out[r][c] = a + (b - a) * alpha_;
                  }
                if (g_moved_dbg_on && build_cache && changed) ++g_moved_dbg[1u << 8 | nvec4][ok ? 2 : 1];
                if (ok && changed) {
                  const Mtx44 prev_v = *prev;
                  patch_rows_at(phys_w0, phys_rest, nvec4, &out[0][0], is_f24);
                  if (build_cache) {
                    CmdPatch cp{};
                    cp.phys_w0 = phys_w0;
                    cp.phys_rest = phys_rest;
                    cp.nvec4 = static_cast<uint16_t>(nvec4);
                    cp.flags = static_cast<uint16_t>(4u | (is_f24 ? 2u : 0u));
                    cp.prev44 = prev_v;
                    cp.curr44 = cur;
                    active_cmd_patches_.push_back(cp);
                  }
                }
              } else {
                ++cmdlist_misses_;
                if (g_moved_dbg_on && build_cache) ++g_moved_dbg[1u << 8 | nvec4][0];
              }
            }
          } else if (is_blk) {
            // A block of 5-32 vec4 (Nd Cube's layout panes: the pane's matrix and values, then its four corners'
            // colours as the last 4): those colours on their way between the steps (fades), when all of them are in
            // 0-1. Left at the step's: a value that jumps, or goes from a whole number to another (as for 1-2 vec4).
            // The rest of the block too: the panes' matrices, blended, took the pieces of a panel sliding in apart
            // (Island Tour's players' panels: bar, names and frame each on its own way, paired with others' when a
            // panel appeared).
            float rows[32][4];
            decode_rows(&rows[0][0]);
            const uint32_t r0 = nvec4 - 4u;
            const uint64_t pkey = key ^ 0xC2B2AE3D27D4EB4Full;
            Mtx44 cur{};
            std::memcpy(cur.m, rows[r0], sizeof cur.m);
            if (record_curr) curr_cl_mtx44_.emplace_or_assign(pkey, cur);
            const Mtx44* prev = !is_last_ ? prev_cl_mtx44_.find(pkey) : nullptr;
            bool unit = prev && std::memcmp(prev->m, cur.m, sizeof cur.m) != 0;
            for (int r = 0; r < 4 && unit; ++r)
              for (int c = 0; c < 4; ++c)
                unit &= prev->m[r][c] >= 0.0f && prev->m[r][c] <= 1.0f && cur.m[r][c] >= 0.0f && cur.m[r][c] <= 1.0f;
            Mtx44 from = cur; // a value left at the step's: blended from itself
            bool moves = false;
            for (int r = 0; r < 4 && unit; ++r)
              for (int c = 0; c < 4; ++c) {
                const float a = prev->m[r][c], b = cur.m[r][c];
                if (a == b || std::fabs(b - a) > 0.4f || (a == std::floor(a) && b == std::floor(b))) continue;
                from.m[r][c] = a;
                moves = true;
              }
            if (g_moved_dbg_on && build_cache && prev) ++g_moved_dbg[5u << 8 | nvec4][moves ? 2 : 1];
            if (moves) {
              ++cmdlist_hits_;
              ++hits_in_pass;
              float out[4][4];
              for (int r = 0; r < 4; ++r)
                for (int c = 0; c < 4; ++c) out[r][c] = from.m[r][c] + (cur.m[r][c] - from.m[r][c]) * alpha_;
              // rows r0.. of the block: the first word is the command's own, the others follow its header
              const uint32_t at = phys_rest + (r0 * 4u - 1u) * 4u;
              patch_tail_rows(at, 4u, &out[0][0]);
              if (build_cache) {
                CmdPatch cp{};
                cp.phys_w0 = at;
                cp.nvec4 = 4u;
                cp.flags = 16u;
                cp.prev44 = from;
                cp.curr44 = cur;
                active_cmd_patches_.push_back(cp);
              }
            }
          } else if (is_m44) {
            float cur[4][4];
            decode_rows(&cur[0][0]);
            Mtx44 cur44{};
            std::memcpy(cur44.m, cur, sizeof cur);
            if (record_curr) curr_cl_mtx44_.emplace_or_assign(key, cur44);
            if (!is_last_) {
              if (const Mtx44* prev = prev_cl_mtx44_.find(key)) {
                ++cmdlist_hits_;
                ++hits_in_pass;
                const float (*a)[4] = prev->m;
                if (std::memcmp(a, cur, sizeof cur) != 0) {
                  float out[4][4];
                  bool ok = true;
                  const bool affine = is_affine_row3(a[3]) && is_affine_row3(cur[3]);
                  Mtx34 p34{}, c34{};
                  if (affine) {
                    float a34[3][4], b34[3][4], o34[3][4];
                    std::memcpy(a34, a, sizeof a34);
                    std::memcpy(b34, cur, sizeof b34);
                    p34 = make_mtx34(a34);
                    c34 = make_mtx34(b34);
                    interp_mtx34(p34, c34, alpha_, o34);
                    std::memcpy(out, o34, sizeof o34);
                    std::memcpy(out[3], cur[3], 16);
                  } else {
                    ok = !(is_table(a) || is_table(cur));
                    for (int r = 0; r < 4 && ok; ++r) {
                      for (int c = 0; c < 4; ++c) {
                        if (!std::isfinite(cur[r][c]) || !std::isfinite(a[r][c])) { ok = false; break; }
                        const float mag = std::max({5.0f, std::fabs(cur[r][c]), std::fabs(a[r][c])});
                        if (std::fabs(cur[r][c] - a[r][c]) > 0.40f * mag) { ok = false; break; }
                        out[r][c] = a[r][c] + (cur[r][c] - a[r][c]) * alpha_;
                      }
                    }
                  }
                  if (g_moved_dbg_on && build_cache) ++g_moved_dbg[2u << 8 | 4u][ok ? 2 : 1];
                  if (ok && std::memcmp(out, cur, sizeof cur) != 0) {
                    patch_rows_at(phys_w0, phys_rest, 4u, &out[0][0], is_f24);
                    if (build_cache) {
                      CmdPatch cp{};
                      cp.phys_w0 = phys_w0;
                      cp.phys_rest = phys_rest;
                      cp.nvec4 = 4u;
                      cp.flags = static_cast<uint16_t>((affine ? 1u : 0u) | (is_f24 ? 2u : 0u));
                      cp.prev34 = p34;
                      cp.curr34 = c34;
                      cp.prev44 = *prev;
                      cp.curr44 = cur44;
                      active_cmd_patches_.push_back(cp);
                    }
                  }
                }
              } else {
                ++cmdlist_misses_;
              }
            }
          } else {
            const uint32_t nbones = nvec4 / 3u;
            float cur_buf[96 * 4];
            decode_rows(cur_buf);
            const uint32_t curr_off = static_cast<uint32_t>(curr_cl_pal_pool_.size());
            const PalSlice* prev_sl = !is_last_ ? prev_cl_pal_.find(key) : nullptr;
            if (prev_sl && prev_sl->count == nbones) {
              ++cmdlist_hits_;
              ++hits_in_pass;
              float out_buf[96 * 4];
              bool changed = false;
              const Mtx34* prev_bones = prev_cl_pal_pool_.data() + prev_sl->offset;
              if (record_curr) curr_cl_pal_pool_.resize(curr_off + nbones);
              Mtx34 tmp_curr[32];
              for (uint32_t b = 0; b < nbones; ++b) {
                float cur_m[3][4], out_m[3][4];
                std::memcpy(cur_m, &cur_buf[b * 12u], sizeof cur_m);
                Mtx34 cm;
                if (std::memcmp(prev_bones[b].m, cur_m, sizeof cur_m) == 0) {
                  cm = prev_bones[b];
                  std::memcpy(out_m, cur_m, sizeof cur_m);
                } else {
                  cm = make_mtx34(cur_m);
                  interp_mtx34(prev_bones[b], cm, alpha_, out_m);
                  if (std::memcmp(out_m, cur_m, sizeof cur_m) != 0) changed = true;
                }
                if (record_curr) curr_cl_pal_pool_[curr_off + b] = cm;
                tmp_curr[b] = cm;
                std::memcpy(&out_buf[b * 12u], out_m, sizeof out_m);
              }
              if (record_curr) curr_cl_pal_.emplace_or_assign(key, {curr_off, nbones});
              if (changed) {
                patch_rows_at(phys_w0, phys_rest, nvec4, out_buf, is_f24);
                if (build_cache) {
                  const uint32_t poff = static_cast<uint32_t>(active_pal_prev_.size());
                  active_pal_prev_.insert(active_pal_prev_.end(), prev_bones, prev_bones + nbones);
                  active_pal_curr_.insert(active_pal_curr_.end(), tmp_curr, tmp_curr + nbones);
                  CmdPatch cp{};
                  cp.phys_w0 = phys_w0;
                  cp.phys_rest = phys_rest;
                  cp.nvec4 = static_cast<uint16_t>(nvec4);
                  cp.flags = is_f24 ? 2u : 0u;
                  cp.pal_off = poff;
                  active_cmd_patches_.push_back(cp);
                }
              }
            } else {
              if (!is_last_) ++cmdlist_misses_;
              if (record_curr) {
                curr_cl_pal_pool_.resize(curr_off + nbones);
                for (uint32_t b = 0; b < nbones; ++b) {
                  float m[3][4];
                  std::memcpy(m, &cur_buf[b * 12u], sizeof m);
                  curr_cl_pal_pool_[curr_off + b] = make_mtx34(m);
                }
                curr_cl_pal_.emplace_or_assign(key, {curr_off, nbones});
              }
            }
          }
        }
      }

      i += 2u + extra;
      i += i & 1u;
    }

    if (!jumped || ++jumps > 4096u) break;
    cur_phys = next_phys;
    cur_size = next_size;
  }

  // Objects sharing a texture (particles, clouds, a map's level spots) are told apart by their order alone. One
  // appearing or leaving shifted the others' order, and one going round (a cloud from an edge to the other) kept
  // its own: each was drawn halfway to another's place for one picture (dust and spots flickering where they are
  // not). So, per group:
  //  - as many as at the previous tick: each with the one of its order, unless it moved unlike the group (its
  //    move, less the group's median one, over half the way to the nearest other of the group): drawn where it is;
  //  - a different number: each with the nearest earlier one within 8 places, if no other that moved is nearer to
  //    that one and it is within half the way to that one's nearest other; otherwise drawn where it is.
  if (!moved_m34.empty()) {
    constexpr uint64_t kOrd = 0x9E3779B97F4A7C15ull;
    static thread_local std::vector<uint32_t> order;
    static thread_local std::vector<float> axis;
    order.resize(moved_m34.size());
    for (uint32_t n = 0; n < order.size(); ++n) order[n] = n;
    std::stable_sort(order.begin(), order.end(), [&](uint32_t x, uint32_t y) { return moved_m34[x].base < moved_m34[y].base; });
    auto earlier = [&](uint64_t base, int ord) -> const Mtx34* {
      return ord < 0 ? nullptr : prev_cl_mtx34_.find(base ^ (uint64_t(static_cast<uint32_t>(ord)) * kOrd));
    };
    std::sort(kept_m34.begin(), kept_m34.end());
    // one of another order: not one still there as it was (an object appearing next to one that stayed: Gates to
    // Infinity's dungeon, a new one drawn sliding from the next square, a dark streak)
    auto earlier_free = [&](uint64_t base, int ord) -> const Mtx34* {
      return ord < 0 || std::binary_search(kept_m34.begin(), kept_m34.end(), base ^ (uint64_t(static_cast<uint32_t>(ord)) * kOrd))
                 ? nullptr
                 : earlier(base, ord);
    };
    auto apart = [](const float a[3][4], const float b[3][4], const float* less = nullptr) {
      const float dx = a[0][3] - b[0][3] - (less ? less[0] : 0.0f), dy = a[1][3] - b[1][3] - (less ? less[1] : 0.0f),
                  dz = a[2][3] - b[2][3] - (less ? less[2] : 0.0f);
      return dx * dx + dy * dy + dz * dz;
    };
    // the square of the way from an earlier one to the nearest other of its group, those at its very place (the
    // parts of one model) left out
    auto room = [&](uint64_t base, int ord, const Mtx34& of) {
      float least = INFINITY;
      for (int k = -8; k <= 8; ++k)
        if (const Mtx34* other = k ? earlier(base, ord + k) : nullptr)
          if (const float d = apart(other->m, of.m); d > 1e-6f) least = std::min(least, d);
      return least;
    };
    for (size_t from = 0; from < order.size();) {
      size_t to = from;
      const uint64_t base = moved_m34[order[from]].base;
      while (to < order.size() && moved_m34[order[to]].base == base) ++to;
      const uint32_t* counted = cl_seq_.find(base);
      const int count = counted ? static_cast<int>(*counted) : 0;
      const bool same_count = count > 0 && earlier(base, count - 1) && !earlier(base, count);
      float group_move[3] = {0, 0, 0};
      if (same_count && 2 * (to - from) > static_cast<size_t>(count)) // most of the group moved: its median move
        for (int c = 0; c < 3; ++c) {
          axis.clear();
          for (size_t n = from; n < to; ++n)
            if (const Mtx34* p = earlier(base, static_cast<int>(moved_m34[order[n]].ord)))
              axis.push_back(moved_m34[order[n]].cur[c][3] - p->m[c][3]);
          if (axis.empty()) continue;
          std::nth_element(axis.begin(), axis.begin() + axis.size() / 2, axis.end());
          group_move[c] = axis[axis.size() / 2];
        }
      for (size_t n = from; n < to; ++n) {
        const MovedM34& m = moved_m34[order[n]];
        const Mtx34* prev = nullptr;
        static const bool by_order = std::getenv("CTRN_INTERP_BY_ORDER") != nullptr; // as before, to compare
        if (by_order) {
          prev = earlier(base, static_cast<int>(m.ord));
        } else if (same_count) {
          prev = earlier(base, static_cast<int>(m.ord));
          if (prev && apart(m.cur, prev->m, group_move) > 0.25f * room(base, static_cast<int>(m.ord), *prev)) prev = nullptr;
        } else {
          float best = INFINITY;
          int best_ord = 0;
          for (int k = -8; k <= 8; ++k)
            if (const Mtx34* other = earlier_free(base, static_cast<int>(m.ord) + k))
              if (const float d = apart(m.cur, other->m); d < best) prev = other, best = d, best_ord = static_cast<int>(m.ord) + k;
          if (prev && best > 0.25f * room(base, best_ord, *prev)) prev = nullptr;
          for (size_t o = n > from + 16 ? n - 16 : from; prev && o < to && o <= n + 16; ++o) // another that moved (of the places around) is nearer to it: theirs
            if (o != n && apart(moved_m34[order[o]].cur, prev->m) < best) prev = nullptr;
        }
        if (!prev) {
          ++cmdlist_misses_;
          if (record_curr) curr_cl_mtx34_.emplace_or_assign(m.key, make_mtx34(m.cur));
          continue;
        }
        ++cmdlist_hits_;
        ++hits_in_pass;
        const Mtx34 cur_m = make_mtx34(m.cur);
        const Mtx34 prev_m = *prev; // (the map may move its entries when the current one is added)
        if (record_curr) curr_cl_mtx34_.emplace_or_assign(m.key, cur_m);
        float out[3][4];
        interp_mtx34(prev_m, cur_m, alpha_, out);
        if (std::memcmp(out, m.cur, sizeof m.cur) != 0) {
          patch_rows_at(m.phys_w0, m.phys_rest, 3u, &out[0][0], m.is_f24);
          if (build_cache) {
            CmdPatch cp{};
            cp.phys_w0 = m.phys_w0;
            cp.phys_rest = m.phys_rest;
            cp.nvec4 = 3u;
            cp.flags = m.is_f24 ? 2u : 0u;
            cp.prev34 = prev_m;
            cp.curr34 = cur_m;
            active_cmd_patches_.push_back(cp);
          }
        }
      }
      from = to;
    }
  }

  if (build_cache) {
    if (pass >= pass_cache_.size()) pass_cache_.resize(pass + 1u);
    pass_cache_[pass] = {phys_addr, size, patch_start,
                         static_cast<uint32_t>(active_cmd_patches_.size()) - patch_start, hits_in_pass, true};
  }
  return any_patched;
}

void EngineInterp::cmdlist_end() {
  for (auto it = saved_cmdlist_spans_.rbegin(); it != saved_cmdlist_spans_.rend(); ++it) {
    if (uint8_t* ptr = memory_.physical(it->phys, it->size))
      std::memcpy(ptr, saved_cmdlist_blob_.data() + it->offset, it->size);
  }
  saved_cmdlist_spans_.clear();
  saved_cmdlist_blob_.clear();
}

std::shared_ptr<EngineInterp::Restore> EngineInterp::cmdlist_take() {
  auto r = std::make_shared<Restore>();
  r->spans.reserve(saved_cmdlist_spans_.size());
  for (const auto& s : saved_cmdlist_spans_) r->spans.push_back({s.phys, s.offset, s.size});
  r->blob.swap(saved_cmdlist_blob_);
  saved_cmdlist_spans_.clear();
  return r;
}

void EngineInterp::cmdlist_restore(const Restore& r) {
  for (auto it = r.spans.rbegin(); it != r.spans.rend(); ++it)
    if (uint8_t* ptr = memory_.physical((*it)[0], (*it)[2])) std::memcpy(ptr, r.blob.data() + (*it)[1], (*it)[2]);
}

void EngineInterp::report() const {
  if (!enabled()) return;
  std::printf("[engine-interp] steps: %llu timed, %.2f ms each on average, %llu over 1.25 times the game's own%c",
              static_cast<unsigned long long>(ticks_timed_), ticks_timed_ ? 1000 * ticks_seconds_ / ticks_timed_ : 0.0,
              static_cast<unsigned long long>(ticks_long_), 10);
  if (exact_) std::printf("[engine-interp] steps that took too long: %llu (fewer images a step for a while after one)%c", static_cast<unsigned long long>(steps_late_), 10);
  std::printf("[engine-interp] %llu ticks, %llu sub-frames drawn (%.2fx, %llu budget-skips); mtx34 hits %llu / misses %llu / stack %llu / patched %llu, vsh hits %llu / misses %llu / baked %llu, cmdlist hits %llu / misses %llu / patched %llu (fast %llu), lights %llu, hud %llu, cpu-ptcl %llu, gpu-ptcl %llu, cameras %zu\n",
              static_cast<unsigned long long>(ticks_), static_cast<unsigned long long>(subframes_drawn_),
              ticks_ ? static_cast<double>(subframes_drawn_) / static_cast<double>(ticks_) : 0.0,
              static_cast<unsigned long long>(subframes_skipped_),
              static_cast<unsigned long long>(mtx34_hits_), static_cast<unsigned long long>(mtx34_misses_),
              static_cast<unsigned long long>(mtx34_stack_), static_cast<unsigned long long>(mtx34_patched_),
              static_cast<unsigned long long>(vsh_hits_), static_cast<unsigned long long>(vsh_misses_),
              static_cast<unsigned long long>(vsh_baked_hits_),
              static_cast<unsigned long long>(cmdlist_hits_), static_cast<unsigned long long>(cmdlist_misses_),
              static_cast<unsigned long long>(cmdlist_patched_), static_cast<unsigned long long>(cmdlist_fast_hits_),
              static_cast<unsigned long long>(light_hits_), static_cast<unsigned long long>(lyt_hits_),
              static_cast<unsigned long long>(cpu_ptcl_hits_), static_cast<unsigned long long>(ptcl_adjusted_),
              known_cameras_.size());
  if (!stack_callers_.empty()) {
    std::vector<std::pair<uint64_t, uint32_t>> top;
    for (auto& [lr, cnt] : stack_callers_) top.emplace_back(cnt, lr);
    std::sort(top.rbegin(), top.rend());
    std::printf("[engine-interp] top stack mtx34 callers:");
    for (size_t i = 0; i < std::min<size_t>(10, top.size()); ++i)
      std::printf(" %08x(%llu)", top[i].second, static_cast<unsigned long long>(top[i].first));
    std::printf("\n");
  }
}

} // namespace host
