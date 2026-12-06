#include "input.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>

namespace host {

// one script line "from to BUTTON... [x=..] ..." into s; false: not a step (empty, a comment)
bool TestInput::parse(const std::string& text, Step& s) {
  static const struct { const char* name; uint32_t bit; } names[] = {
      {"A", 1u << 0}, {"B", 1u << 1}, {"SELECT", 1u << 2}, {"START", 1u << 3}, {"RIGHT", 1u << 4}, {"LEFT", 1u << 5},
      {"UP", 1u << 6}, {"DOWN", 1u << 7}, {"R", 1u << 8}, {"L", 1u << 9}, {"X", 1u << 10}, {"Y", 1u << 11},
      {"ZL", 1u << 14}, {"ZR", 1u << 15},
  };
  const std::string line = text.substr(0, text.find('#'));
  std::istringstream words(line);
  if (!(words >> s.from >> s.to)) return false;
  for (std::string w; words >> w;) {
    if (w.rfind("x=", 0) == 0) { s.x = std::strtof(w.c_str() + 2, nullptr); continue; }
    if (w.rfind("y=", 0) == 0) { s.y = std::strtof(w.c_str() + 2, nullptr); continue; }
    if (w.size() > 3 && w[0] == 'g' && w[1] >= 'x' && w[1] <= 'z' && w[2] == '=') {
      s.gyro[w[1] - 'x'] = std::strtof(w.c_str() + 3, nullptr);
      continue;
    }
    if (w.rfind("accel=", 0) == 0) {
      s.accel = std::sscanf(w.c_str() + 6, "%f,%f,%f", &s.accel_g[0], &s.accel_g[1], &s.accel_g[2]) == 3;
      if (!s.accel) std::fprintf(stderr, "[input] an acceleration without x,y,z: %s\n", w.c_str());
      continue;
    }
    if (w.rfind("touch=", 0) == 0) {
      unsigned tx = 0, ty = 0;
      s.touch = std::sscanf(w.c_str() + 6, "%u,%u", &tx, &ty) == 2 && tx < 320 && ty < 240;
      if (!s.touch) std::fprintf(stderr, "[input] a touch off the bottom screen: %s\n", w.c_str());
      s.touch_x = static_cast<uint16_t>(tx), s.touch_y = static_cast<uint16_t>(ty);
      continue;
    }
    if (w.rfind("w32=", 0) == 0 || w.rfind("w8=", 0) == 0) {
      Step::Write wr;
      wr.size = w[1] == '8' ? 1 : 4;
      const char* p = w.c_str() + w.find('=') + 1;
      char* end;
      if ((wr.indirect = *p == '*')) {
        wr.pointer = static_cast<uint32_t>(std::strtoul(p + 1, &end, 16));
        p = *end == '+' ? end + 1 : end;
      }
      wr.address = static_cast<uint32_t>(std::strtoul(p, &end, 16));
      if (*end != ':') {
        std::fprintf(stderr, "[input] a write without :VALUE: %s\n", w.c_str());
        continue;
      }
      wr.value = static_cast<uint32_t>(std::strtoul(end + 1, nullptr, 16));
      s.writes.push_back(wr);
      continue;
    }
    bool known = false;
    for (const auto& n : names)
      if (w == n.name) s.buttons |= n.bit, known = true;
    if (!known) std::fprintf(stderr, "[input] unknown button in the script: %s\n", w.c_str());
  }
  return true;
}

TestInput::TestInput() {
  const char* a = std::getenv("CTRN_PRESS_A");
  press_a_ = a && std::strcmp(a, "1") == 0;
  if (const char* at = std::getenv("CTRN_TAP_AT")) {
    unsigned x = 0, y = 0;
    tap_ = std::sscanf(at, "%u,%u", &x, &y) == 2 && x < 320 && y < 240;
    tap_x_ = static_cast<uint16_t>(x), tap_y_ = static_cast<uint16_t>(y);
  }
  if (const char* dir = std::getenv("CTRN_PILOTE")) {
    pilot_dir_ = dir;
    if (const char* e = std::getenv("CTRN_PILOTE_PAS")) pilot_every_ = std::max<uint64_t>(1, std::strtoull(e, nullptr, 10));
    const char* d = std::getenv("CTRN_PILOTE_DEBUT");
    pilot_next_ = (d ? std::strtoull(d, nullptr, 10) : 0) + 1; // the frame after the first shot
    std::fprintf(stderr, "[input] piloted from %s, every %llu frames from frame %llu\n", dir,
                 static_cast<unsigned long long>(pilot_every_), static_cast<unsigned long long>(pilot_next_ - 1));
  }
  const char* path = std::getenv("CTRN_INPUT_SCRIPT");
  if (!path) return;
  std::ifstream in(path);
  if (!in) {
    std::fprintf(stderr, "[input] no script at %s\n", path);
    return;
  }
  for (std::string line; std::getline(in, line);) {
    Step s;
    if (parse(line, s)) script_.push_back(s);
  }
  std::fprintf(stderr, "[input] script: %zu ranges (%s)\n", script_.size(), path);
}

// at the frame after a shot: waits for the player's answer to it (the game's time does not move meanwhile: fixed step)
void TestInput::pilot(uint64_t frame) const {
  if (!pilot_next_ || frame < pilot_next_) return;
  const uint64_t shot = pilot_next_ - 1;
  pilot_next_ += pilot_every_;
  piloted_.erase(std::remove_if(piloted_.begin(), piloted_.end(), [&](const Step& s) { return s.to <= frame; }),
                 piloted_.end());
  const std::string path = pilot_dir_ + "/a" + std::to_string(shot) + ".txt";
  const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(120);
  std::ifstream in;
  while (!(in.open(path), in.is_open())) {
    if (std::chrono::steady_clock::now() > give_up) {
      std::fprintf(stderr, "[input] no answer from the player for frame %llu: not piloted any more\n",
                   static_cast<unsigned long long>(shot));
      pilot_next_ = 0;
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  std::ofstream rec(pilot_dir_ + "/enregistrement.txt", std::ios::app);
  for (std::string line; std::getline(in, line);) {
    Step s;
    if (parse(line, s)) piloted_.push_back(s), rec << line << '\n';
  }
  in.close();
  std::remove(path.c_str());
}

void TestInput::apply(uint64_t frame, Services::Input& input) const {
  pilot(frame);
  const bool beat = frame % 60 < 6;
  if (press_a_ && beat) input.buttons |= 1u;
  if (tap_ && beat && !input.touching) input.touching = true, input.touch_x = tap_x_, input.touch_y = tap_y_;
  for (const std::vector<Step>* steps : {&script_, static_cast<const std::vector<Step>*>(&piloted_)})
    for (const Step& s : *steps)
      if (frame >= s.from && frame < s.to) {
        input.buttons |= s.buttons, input.circle_x += s.x, input.circle_y += s.y;
        if (s.touch) input.touching = true, input.touch_x = s.touch_x, input.touch_y = s.touch_y;
        for (int i = 0; i < 3; ++i) input.gyro[i] += s.gyro[i];
        if (s.accel) std::copy(s.accel_g, s.accel_g + 3, input.accel);
      }
}

void TestInput::write(uint64_t frame, Memory& memory) const {
  for (const Step& s : script_)
    if (frame >= s.from && frame < s.to)
      for (const Step::Write& w : s.writes) {
        uint32_t address = w.address;
        if (w.indirect) {
          const uint32_t base = memory.read32(w.pointer);
          if (!base) continue; // not made yet
          address += base;
        }
        memory.write(address, &w.value, w.size); // little-endian host: the low byte for w8
      }
}

} // namespace host
