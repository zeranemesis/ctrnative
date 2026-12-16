#include "csnd.hpp"
#include "savestate.hpp"

#include <algorithm>
#include <bit>
#include <cstring>

namespace host {

namespace {

uint32_t header(uint32_t command, uint32_t normal, uint32_t translate) {
  return command << 16 | (normal & 0x3F) << 6 | (translate & 0x3F);
}

void reply(uint32_t* c, uint32_t command, std::initializer_list<uint32_t> values = {}) {
  c[0] = header(command, static_cast<uint32_t>(values.size()) + 1, 0);
  c[1] = kOk;
  uint32_t i = 2;
  for (uint32_t v : values) c[i++] = v;
}

// a channel's CNT register
constexpr uint16_t kInterpolate = 1 << 6, kHold = 1 << 7, kRun = 1 << 14, kEnable = 1 << 15;
constexpr int kLoopShift = 10, kFormatShift = 12;
enum { kPcm8, kPcm16, kAdpcm, kPsg };                     // formats
enum { kManual, kRepeat, kOneShot, kRepeatLatched };      // loop modes: kRepeat takes the size again at the loop
constexpr uint32_t kLoopAdpcmReload = 1u << 31;          // the loop ADPCM state register: reload it at the loop
// the timers count at 67027964 Hz, an output sample every 2048 of their ticks (32728 Hz); a shorter period hangs it
constexpr uint32_t kTicksPerSample = 2048, kShortestPeriod = 0x42;
constexpr double kSampleUs = 2048.0 * 1e6 / 67027964.0;
constexpr int32_t kFullVolume = 0x8000;
constexpr int kFadeSteps = 40;
constexpr uint32_t kListEnd = 0xFFFF;
constexpr uint32_t kClientChannels = 0xFFFFFF00; // 0-7 are the system's (direct sound)
constexpr uint32_t kInvalidState = 0xC8A0B7FF, kAlreadyInitialized = 0xE0A0183B, kInvalidPointer = 0xE0E3FFF6;

constexpr int16_t kImaSteps[89] = {
    7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,    23,    25,    28,
    31,    34,    37,    41,    45,    50,    55,    60,    66,    73,    80,    88,    97,    107,   118,
    130,   143,   157,   173,   190,   209,   230,   253,   279,   307,   337,   371,   408,   449,   494,
    544,   598,   658,   724,   796,   876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
    2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,
    9493,  10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
constexpr int8_t kImaIndex[8] = {-1, -1, -1, -1, 2, 4, 6, 8};

int format(uint16_t cnt) { return cnt >> kFormatShift & 3; }
int loop_mode(uint16_t cnt) { return cnt >> kLoopShift & 3; }
uint32_t period(const uint16_t timer) { return std::max<uint32_t>(0x10000u - timer, kShortestPeriod); }

} // namespace

// --- the unit ---

void Csnd::set_cnt(int channel, uint16_t value) {
  Channel& ch = channels_[channel];
  const bool was = ch.cnt & kEnable;
  ch.cnt = value;
  if (!was && (value & kEnable)) begin(ch);
  else if (was && !(value & kEnable)) end(ch), ch.holding = false;
  if (!(value & kHold)) ch.holding = false;
}

void Csnd::begin(Channel& ch) {
  ch.block = ch.start, ch.block_size = ch.size, ch.position = 0, ch.counter = 0;
  ch.high_nibble = ch.holding = false;
  ch.previous = ch.current = 0;
  ch.predictor = static_cast<int16_t>(ch.adpcm & 0xFFFF);
  ch.index = static_cast<uint8_t>(std::min<uint32_t>(ch.adpcm >> 16 & 0x7F, 88));
}

void Csnd::end(Channel& ch) { // the decoder's state stays readable in the register
  ch.adpcm = static_cast<uint16_t>(ch.predictor) | uint32_t{ch.index} << 16;
  ch.cnt &= ~kEnable;
}

bool Csnd::running(int channel) const { return (channels_[channel].cnt & (kEnable | kRun)) == (kEnable | kRun); }

void Csnd::advance(Channel& ch) {
  const int mode = loop_mode(ch.cnt);
  if (format(ch.cnt) != kPsg && mode != kManual && ch.position >= ch.block_size) {
    if (mode == kOneShot) {
      end(ch);
      ch.holding = ch.cnt & kHold;
      return;
    }
    ch.block = ch.loop, ch.position = 0, ch.high_nibble = false;
    if (mode == kRepeat) ch.block_size = ch.size;
    if (ch.loop_adpcm & kLoopAdpcmReload) {
      ch.predictor = static_cast<int16_t>(ch.loop_adpcm & 0xFFFF);
      ch.index = static_cast<uint8_t>(std::min<uint32_t>(ch.loop_adpcm >> 16 & 0x7F, 88));
    }
    if (ch.block_size == 0) return end(ch); // an empty loop would never move on
  }
  ch.previous = ch.current;
  ch.current = fetch(ch);
}

int16_t Csnd::fetch(Channel& ch) {
  Memory& m = kernel_.memory();
  const uint32_t at = ch.block + ch.position;
  switch (format(ch.cnt)) {
  case kPcm8: {
    const uint8_t* p = m.physical(at, 1);
    ch.position += 1;
    return p ? static_cast<int16_t>(static_cast<int8_t>(*p) * 256) : 0;
  }
  case kPcm16: {
    const uint8_t* p = m.physical(at, 2);
    ch.position += 2;
    return p ? static_cast<int16_t>(p[0] | p[1] << 8) : 0;
  }
  case kAdpcm: {
    const uint8_t* p = m.physical(at, 1);
    const uint8_t nibble = ((p ? *p : 0) >> (ch.high_nibble ? 4 : 0)) & 0xF;
    if (ch.high_nibble) ++ch.position;
    ch.high_nibble = !ch.high_nibble;
    const int32_t step = kImaSteps[ch.index];
    int32_t diff = step >> 3;
    if (nibble & 1) diff += step >> 2;
    if (nibble & 2) diff += step >> 1;
    if (nibble & 4) diff += step;
    ch.predictor = static_cast<int16_t>(nibble & 8 ? std::max(ch.predictor - diff, -0x7FFF) : std::min(ch.predictor + diff, 0x7FFF));
    ch.index = static_cast<uint8_t>(std::clamp(ch.index + kImaIndex[nibble & 7], 0, 88));
    return ch.predictor;
  }
  default: return 0; // shortcut: PSG square waves (8-13) and noise (14-15) silent, upgrade when a title plays them
  }
}

int16_t Csnd::sample(const Channel& ch) const {
  if (!(ch.cnt & kInterpolate)) return ch.current;
  return static_cast<int16_t>(ch.previous + (ch.current - ch.previous) * static_cast<int32_t>(ch.counter) /
                                                static_cast<int32_t>(period(ch.timer)));
}

void Csnd::mix(std::vector<int16_t>& samples) {
  bool busy = false;
  for (const Channel& ch : channels_) busy |= (ch.cnt & kEnable) || ch.holding;
  if (!busy && !fade_scheduled_) return;
  if (samples.empty()) samples.assign(160 * 2, 0);
  for (size_t i = 0; i + 1 < samples.size(); i += 2) {
    if (fade_scheduled_) { // the service's fade clock, on the samples' time
      fade_wait_us_ -= kSampleUs;
      while (fade_scheduled_ && fade_wait_us_ <= 0) fade(fade_step_);
    }
    int32_t left = 0, right = 0;
    for (Channel& ch : channels_) {
      if ((ch.cnt & kEnable) && (ch.cnt & kRun)) {
        const uint32_t p = period(ch.timer);
        for (ch.counter += kTicksPerSample; ch.counter >= p && (ch.cnt & kEnable);) ch.counter -= p, advance(ch);
      }
      if (!(ch.cnt & kEnable) && !ch.holding) continue;
      const int32_t s = (ch.cnt & kEnable) ? sample(ch) : ch.current; // held: the one-shot's last sample
      left += s * ch.volume[0] >> 15, right += s * ch.volume[1] >> 15;
    }
    samples[i] = static_cast<int16_t>(std::clamp(samples[i] + left, -0x8000, 0x7FFF));
    samples[i + 1] = static_cast<int16_t>(std::clamp(samples[i + 1] + right, -0x8000, 0x7FFF));
  }
}

// --- the service ---

void Csnd::put32(uint32_t offset, uint32_t value) {
  if (!block_ || offset > block_->size || block_->size - offset < 4) return;
  if (uint8_t* p = kernel_.memory().physical(block_->physical + offset, 4)) std::memcpy(p, &value, 4);
}

void Csnd::put8(uint32_t offset, uint8_t value) {
  if (!block_ || offset >= block_->size) return;
  if (uint8_t* p = kernel_.memory().physical(block_->physical + offset, 1)) *p = value;
}

void Csnd::show_volume(int channel) {
  Channel& ch = channels_[channel];
  for (int side = 0; side < 2; ++side) ch.volume[side] = static_cast<uint16_t>(std::min(ch.level[side], kFullVolume));
}

void Csnd::silence(int channel) { // the service stops a channel (a console plays a short silent one-shot instead)
  set_cnt(channel, channels_[channel].cnt & ~(kEnable | kRun | kInterpolate | kHold));
}

void Csnd::aim(int channel, uint16_t left, uint16_t right, bool start) {
  Channel& ch = channels_[channel];
  const uint16_t to[2] = {left, right};
  for (int side = 0; side < 2; ++side) {
    ch.step[side] = (to[side] - ch.level[side]) / kFadeSteps;
    ch.target[side] = to[side];
    if (ch.step[side] == 0) ch.level[side] = to[side];
  }
  ch.fading = true;
  if (start) start_fade();
}

void Csnd::request(int channel, uint16_t left, uint16_t right, bool start) {
  channels_[channel].requested[0] = left, channels_[channel].requested[1] = right;
  aim(channel, left, right, start);
}

void Csnd::start_fade() { // the service's timer has no first delay: its first step now
  if (fade_scheduled_) return;
  fade_scheduled_ = true, fade_step_ = 0, fade_wait_us_ = 0;
  while (fade_scheduled_ && fade_wait_us_ <= 0) fade(fade_step_);
}

void Csnd::fade(int step) {
  auto has_work = [&](const Channel& ch) { return ch.started && (ch.fading || ch.stop_pending || ch.pause_pending); };
  bool work = false, moving[32] = {};
  for (int i = 0; i < 32; ++i) work |= has_work(channels_[i]), moving[i] = channels_[i].started && channels_[i].fading;
  if (!work) {
    fade_scheduled_ = false;
    return;
  }
  for (int i = 0; i < 32; ++i)
    for (int side = 0; moving[i] && side < 2; ++side) {
      Channel& ch = channels_[i];
      if (ch.level[side] != ch.target[side]) ch.level[side] = std::clamp(ch.level[side] + ch.step[side], 0, kFullVolume);
    }
  if (step == 3) { // the tick's last step: the fades that got there end, and what waited on them happens
    for (int i = 0; i < 32; ++i) {
      Channel& ch = channels_[i];
      if (!has_work(ch)) continue;
      bool there = true;
      for (int side = 0; side < 2; ++side) {
        if (ch.step[side] > 0 ? ch.level[side] >= ch.target[side] : ch.level[side] <= ch.target[side]) ch.level[side] = ch.target[side];
        else there = false;
      }
      if (!there) continue;
      ch.fading = false;
      if (ch.stop_pending) silence(i), ch.stop_pending = ch.started = false;
      if (ch.pause_pending) set_cnt(i, ch.cnt & ~kRun), ch.pause_pending = ch.started = false;
    }
  }
  for (int i = 0; i < 32; ++i)
    if (moving[i]) show_volume(i);
  work = false;
  for (const Channel& ch : channels_) work |= has_work(ch);
  if (!work) {
    fade_scheduled_ = false;
    return;
  }
  if (step < 3) fade_step_ = step + 1, fade_wait_us_ += 200;
  else fade_step_ = 0, fade_wait_us_ += 1666 - 600;
}

void Csnd::play(int channel, bool on) {
  Channel& ch = channels_[channel];
  if (on) {
    ch.started = true;
    ch.level[0] = ch.requested[0], ch.level[1] = ch.requested[1];
    show_volume(channel);
    set_cnt(channel, ch.cnt | kEnable | kRun);
  } else if (running(channel)) { // paused once faded out
    ch.pause_pending = true;
    aim(channel, 0, 0, true);
  } else {
    set_cnt(channel, ch.cnt & ~kRun);
    ch.level[0] = ch.level[1] = 0;
    ch.started = false;
  }
}

void Csnd::play_raw(int channel, bool on) {
  Channel& ch = channels_[channel];
  if (on) set_cnt(channel, ch.cnt | kEnable);
  else if (running(channel)) { // stopped once faded out
    ch.stop_pending = true;
    aim(channel, 0, 0, true);
  } else {
    silence(channel);
    ch.level[0] = ch.level[1] = 0;
    ch.started = false;
  }
}

void Csnd::update_state() {
  put32(master_offset_, mask_register_ & channel_mask_);
  put32(master_offset_ + 4, capture_mask_register_ & capture_mask_);
  uint32_t at = channel_offset_;
  for (int i = 0; i < 32; ++i) {
    if (!(channel_mask_ >> i & 1)) continue;
    const Channel& ch = channels_[i];
    const uint32_t adpcm = (ch.cnt & kEnable) ? static_cast<uint16_t>(ch.predictor) | uint32_t{ch.index} << 16 : ch.adpcm;
    put8(at, running(i));
    put32(at + 4, (adpcm & 0xFFFF) | (adpcm >> 16 & 0x7F) << 16);
    put32(at + 8, 0);
    at += 12;
  }
  for (int unit = 0; unit < 2; ++unit) // shortcut: capture not done, a unit never runs; upgrade when a title records
    if (capture_mask_ >> unit & 1) put8(capture_offset_ + unit * 8, 0), put32(capture_offset_ + unit * 8 + 4, 0);
}

// one 0x20-byte command: next offset (u16), id (u16), finished (u8), then 6 words
void Csnd::execute(const uint8_t* command) {
  uint16_t id;
  uint32_t p[6];
  std::memcpy(&id, command + 2, 2);
  std::memcpy(p, command + 8, sizeof p);
  const int channel = p[0] & 0x1F;
  const uint32_t value = p[1];
  if (id < 0x100 && !(channel_mask_ >> channel & 1)) return; // only the channels the client has
  if (id >= 0x100 && id < 0x200 && channel >= 2) return;
  Channel& ch = channels_[channel];
  const bool busy = ch.cnt & kEnable;
  auto clear_channel_state = [&] {
    const uint32_t index = std::popcount(channel_mask_ & ((1u << channel) - 1));
    put32(channel_offset_ + index * 12 + 8, 0);
  };
  auto bits = [&](uint16_t mask, uint32_t to) { set_cnt(channel, static_cast<uint16_t>((ch.cnt & ~mask) | to)); };
  switch (id) {
  case 0x000: play_raw(channel, value != 0); break;
  case 0x001: play(channel, value != 0); break;
  case 0x002: if (!busy) bits(3 << kFormatShift, (value & 0xFF) << kFormatShift); break; // unmasked, as the unit
  case 0x003: ch.loop = value, ch.size = p[2] & 0x7FFFFFF; break;
  case 0x004: if (!busy) bits(3 << kLoopShift, (value & 0xFF) << kLoopShift); break;
  case 0x005: bits(kHold, value ? kHold : 0); break;
  case 0x006: if (!busy) bits(kInterpolate, value ? kInterpolate : 0); break;
  case 0x008: ch.timer = static_cast<uint16_t>(0x10000 - value); break;
  case 0x009:
    request(channel, value & 0xFFFF, value >> 16, true);
    ch.capture_volume[0] = std::min<uint16_t>(p[2] & 0xFFFF, kFullVolume), ch.capture_volume[1] = std::min<uint16_t>(p[2] >> 16, kFullVolume);
    break;
  case 0x00A: ch.start = value, ch.size = p[2] & 0x7FFFFFF, clear_channel_state(); break;
  case 0x00B: ch.adpcm = (value & 0xFFFF) | (p[2] & 0xFF) << 16, ch.loop_adpcm = 0; break;
  case 0x00C: ch.loop_adpcm = (value & 0xFFFF) | (p[2] & 0xFF) << 16 | kLoopAdpcmReload; break;
  case 0x00D: ch.loop_adpcm = (ch.loop_adpcm & ~kLoopAdpcmReload) | (value ? kLoopAdpcmReload : 0); break;
  case 0x00E: { // the whole channel: p[0] channel, interpolation (6), loop mode (10-11), format (12-13), play (14), timer (16-31)
    const uint32_t f = p[0];
    set_cnt(channel, 0);
    ch.timer = static_cast<uint16_t>(0x10000 - (f >> 16));
    ch.volume[0] = ch.volume[1] = 0;
    ch.capture_volume[0] = std::min<uint16_t>(p[2] & 0xFFFF, kFullVolume), ch.capture_volume[1] = std::min<uint16_t>(p[2] >> 16, kFullVolume);
    ch.loop = p[4], ch.size = p[5] & 0x7FFFFFF, ch.start = p[3];
    if ((f >> kFormatShift & 3) != kAdpcm) ch.adpcm = ch.loop_adpcm = 0;
    set_cnt(channel, static_cast<uint16_t>((f & (3 << kFormatShift)) | (f & (3 << kLoopShift)) | (f & kInterpolate)));
    request(channel, value & 0xFFFF, value >> 16, false);
    play(channel, f >> 14 & 1);
    clear_channel_state();
    break;
  }
  case 0x105: case 0x106: put32(capture_offset_ + channel * 8 + 4, 0); break; // the capture buffer: its state cleared
  case 0x200: mask_register_ = channel_mask_, capture_mask_register_ = capture_mask_; break;
  case 0x300: update_state(); break;
  default: break; // 0x007, 0x00F, 0x010: PSG and noise (see fetch); 0x100-0x104: capture (see update_state)
  }
}

bool Csnd::handle(Thread&, uint32_t* c) {
  const uint32_t id = c[0] >> 16;
  switch (id) {
  case 0x0001: { // Initialize(size, master, channel, capture, direct sound offsets) -> mutex, shared block
    if (mutex_) {
      c[0] = header(id, 1, 0), c[1] = kAlreadyInitialized;
      return true;
    }
    const uint32_t size = (std::max<uint32_t>(c[1], 1) + 0xFFF) & ~0xFFFu;
    auto block = std::make_shared<SharedMemory>();
    block->size = size;
    block->physical = kernel_.allocate(Kernel::kBase, size, false);
    if (!block->physical) return false;
    std::memset(kernel_.memory().physical(block->physical, size), 0, size);
    block_ = block, mutex_ = std::make_shared<Mutex>();
    master_offset_ = c[2], channel_offset_ = c[3], capture_offset_ = c[4];
    c[0] = header(id, 1, 3), c[1] = kOk, c[2] = 0x04000000, c[3] = kernel_.add_handle(mutex_), c[4] = kernel_.add_handle(block_);
    return true;
  }
  case 0x0002: mutex_.reset(), block_.reset(), reply(c, id); return true; // Shutdown: the channels play on
  case 0x0003: { // ExecuteCommands(offset): the list from there; the first command marked finished
    // shortcut: run at the call, the unit's time moving by blocks of 160 samples; upgrade if a title times notes
    // closer than 4.9 ms
    if (!block_) {
      c[0] = header(id, 1, 0), c[1] = kInvalidState;
      return true;
    }
    const uint32_t first = c[1];
    const uint8_t* base = kernel_.memory().physical(block_->physical, block_->size);
    uint32_t count = 0;
    for (uint32_t at = first; at != kListEnd && base;) {
      if (at + 0x20 > block_->size || count++ >= block_->size / 0x20) break; // a broken list
      execute(base + at);
      uint16_t next;
      std::memcpy(&next, base + at, 2);
      at = next;
    }
    if (first + 0x20 <= block_->size) put8(first + 4, 1);
    reply(c, id);
    return true;
  }
  case 0x0005: channel_mask_ = kClientChannels, reply(c, id, {channel_mask_}); return true; // AcquireSoundChannels
  case 0x0006: channel_mask_ = 0, reply(c, id); return true;                              // ReleaseSoundChannels
  case 0x0007: { // AcquireCapUnit -> unit
    const int unit = !capture_used_[0] ? 0 : !capture_used_[1] ? 1 : -1;
    if (unit < 0) {
      c[0] = header(id, 2, 0), c[1] = kInvalidState, c[2] = 0xFFFFFFFF;
      return true;
    }
    capture_used_[unit] = true, capture_mask_ |= 1 << unit;
    put8(capture_offset_ + unit * 8, 0), put32(capture_offset_ + unit * 8 + 4, 0);
    reply(c, id, {static_cast<uint32_t>(unit)});
    return true;
  }
  case 0x0008: { // ReleaseCapUnit(unit)
    const uint32_t unit = c[1];
    if (unit >= 2 || !(capture_mask_ >> unit & 1)) {
      c[0] = header(id, 1, 0), c[1] = kInvalidState;
      return true;
    }
    capture_mask_ &= ~(1 << unit), capture_used_[unit] = false;
    reply(c, id);
    return true;
  }
  case 0x0009: case 0x000A: case 0x000B: { // Flush, Store, InvalidateDataCache(address, size, process): no cache here
    const uint32_t from = c[1], to = c[1] + c[2];
    auto in = [&](uint32_t low, uint32_t high) { return low <= from && from <= high && low <= to && to <= high; };
    c[0] = header(id, 1, 0), c[1] = in(0x14000000, 0x1C000000) || in(0x30000000, 0x40000000) ? kOk : kInvalidPointer;
    return true;
  }
  case 0x000C: // Reset: every channel stopped at once, no fade
    for (int i = 0; i < 32; ++i) {
      silence(i);
      Channel& ch = channels_[i];
      ch.level[0] = ch.level[1] = 0, show_volume(i);
      ch.started = ch.fading = ch.stop_pending = ch.pause_pending = false;
    }
    reply(c, id);
    return true;
  default: return false; // 0x0004 PlaySoundDirectly
  }
}

// ---- save states ----

void Csnd::collect(Writer& w) { w.id(mutex_), w.id(block_); }

void Csnd::save(Writer& w) {
  const auto at = w.begin("CSND");
  w.put(w.id_of(mutex_.get())), w.put(w.id_of(block_.get()));
  w.put(channels_), w.put(mask_register_), w.put(capture_mask_register_), w.raw(capture_used_, sizeof capture_used_);
  w.put(master_offset_), w.put(channel_offset_), w.put(capture_offset_), w.put(channel_mask_), w.put(capture_mask_);
  w.put(uint8_t(fade_scheduled_)), w.put(fade_step_), w.put(fade_wait_us_);
  w.end(at);
}

bool Csnd::load(Reader& r) {
  if (!r.section("CSND")) return false;
  mutex_ = r.object_as<Mutex>(r.get<uint32_t>()), block_ = r.object_as<SharedMemory>(r.get<uint32_t>());
  r.raw(channels_, sizeof channels_), r.get(mask_register_), r.get(capture_mask_register_), r.raw(capture_used_, sizeof capture_used_);
  r.get(master_offset_), r.get(channel_offset_), r.get(capture_offset_), r.get(channel_mask_), r.get(capture_mask_);
  fade_scheduled_ = r.get<uint8_t>();
  r.get(fade_step_), r.get(fade_wait_us_);
  return r.section_done("CSND");
}

} // namespace host
