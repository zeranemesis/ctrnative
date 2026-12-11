#pragma once

// csnd:SND, the CSND sound unit, natively: 32 channels playing PCM8, PCM16 or IMA-ADPCM from physical memory, each at
// its own timer's rate, mixed at the DSP's 32728 Hz and added to the DSP's output (on a console both reach the codec).
// A client sends its commands as a list in a block it shares with the service (libctru's csnd), run by ExecuteCommands
#include "kernel.hpp"

#include <cstdint>
#include <memory>
#include <vector>

namespace host {

class Csnd {
public:
  explicit Csnd(Kernel& kernel) : kernel_(kernel) {}
  // a csnd:SND request (kernel lock held); false when a command is not handled
  bool handle(Thread& thread, uint32_t* command);
  // the unit's output added to one block of the DSP's interleaved stereo samples (kernel lock held); an empty block
  // (no DSP running) becomes 160 frames while a channel plays
  void mix(std::vector<int16_t>& samples);

private:
  struct Channel {
    // the unit's registers
    uint16_t cnt = 0, timer = 0;
    uint16_t volume[2] = {}, capture_volume[2] = {};
    uint32_t start = 0, size = 0, loop = 0, adpcm = 0, loop_adpcm = 0;
    // what it plays
    uint32_t block = 0, block_size = 0, position = 0, counter = 0;
    bool high_nibble = false, holding = false;
    int16_t previous = 0, current = 0, predictor = 0;
    uint8_t index = 0;
    // the service's volume, moved to its target in 40 steps
    uint16_t requested[2] = {}, target[2] = {};
    int32_t level[2] = {}, step[2] = {};
    bool started = false, fading = false, stop_pending = false, pause_pending = false;
  };

public:
  // save states (savestate.hpp): collect names its kernel objects, save and load its state
  void collect(class Writer& w);
  void save(class Writer& w);
  bool load(class Reader& r);
private:
  // the unit
  void set_cnt(int channel, uint16_t value);
  void begin(Channel& ch);
  void end(Channel& ch);
  void advance(Channel& ch);
  int16_t fetch(Channel& ch);
  int16_t sample(const Channel& ch) const;
  bool running(int channel) const;
  // the service
  void execute(const uint8_t* command);
  void silence(int channel);
  void play(int channel, bool on);
  void play_raw(int channel, bool on);
  void aim(int channel, uint16_t left, uint16_t right, bool start);
  void request(int channel, uint16_t left, uint16_t right, bool start);
  void show_volume(int channel);
  void start_fade();
  void fade(int step);
  void update_state();
  void put32(uint32_t offset, uint32_t value);
  void put8(uint32_t offset, uint8_t value);

  Kernel& kernel_;
  Channel channels_[32];
  uint32_t mask_register_ = 0;
  uint8_t capture_mask_register_ = 0;
  bool capture_used_[2] = {};
  // the client (shortcut: one at a time, as CTGP-7 and libctru's csndInit use it; upgrade when two sessions play)
  std::shared_ptr<Mutex> mutex_;
  std::shared_ptr<SharedMemory> block_;
  uint32_t master_offset_ = 0, channel_offset_ = 0, capture_offset_ = 0;
  uint32_t channel_mask_ = 0;
  uint8_t capture_mask_ = 0;
  // the fade clock: 4 steps 200 us apart, every 1.666 ms
  bool fade_scheduled_ = false;
  int fade_step_ = 0;
  double fade_wait_us_ = 0;
};

} // namespace host
