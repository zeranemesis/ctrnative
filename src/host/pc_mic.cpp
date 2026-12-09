#include "pc_mic.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <mmsystem.h>
#pragma comment(lib, "winmm.lib")

namespace host::pc_mic {
namespace {
constexpr uint32_t kRate = 32000, kBlock = 640; // 20 ms a block
std::mutex mu, running_mu;
std::deque<int16_t> recorded; // at kRate
double position = 0;          // in recorded, the next sample to hand over (a fraction: resampling)
std::atomic<bool> stop{false};
std::thread recorder;

// the device's blocks as they fill, kept and handed back (waveIn's own calls stay off its callback, as asked there)
void record(HWAVEIN device, HANDLE filled) {
  WAVEHDR headers[4];
  static int16_t blocks[4][kBlock];
  for (int i = 0; i < 4; ++i) {
    headers[i] = WAVEHDR{};
    headers[i].lpData = reinterpret_cast<LPSTR>(blocks[i]), headers[i].dwBufferLength = sizeof blocks[i];
    waveInPrepareHeader(device, &headers[i], sizeof headers[i]);
    waveInAddBuffer(device, &headers[i], sizeof headers[i]);
  }
  waveInStart(device);
  while (!stop.load()) {
    WaitForSingleObject(filled, 100);
    for (auto& h : headers) {
      if (!(h.dwFlags & WHDR_DONE)) continue;
      {
        std::lock_guard lock(mu);
        const int16_t* s = reinterpret_cast<const int16_t*>(h.lpData);
        recorded.insert(recorded.end(), s, s + h.dwBytesRecorded / 2);
        // at most a quarter second waiting: the game hears what is said now, not long ago
        if (recorded.size() > kRate / 4) {
          const size_t drop = recorded.size() - kRate / 4;
          recorded.erase(recorded.begin(), recorded.begin() + drop), position = std::max(0.0, position - double(drop));
        }
      }
      h.dwFlags &= ~WHDR_DONE;
      waveInAddBuffer(device, &h, sizeof h);
    }
  }
  waveInReset(device);
  for (auto& h : headers) waveInUnprepareHeader(device, &h, sizeof h);
  waveInClose(device);
  CloseHandle(filled);
  std::lock_guard lock(mu);
  recorded.clear(), position = 0;
}
} // namespace

void run(bool on) {
  static const int stopped_at_exit = (std::atexit([] { run(false); }), 0); // a running thread may not outlive main
  (void)stopped_at_exit;
  std::lock_guard lock(running_mu);
  if (on == recorder.joinable()) return;
  if (!on) {
    stop = true;
    recorder.join();
    return;
  }
  WAVEFORMATEX format{};
  format.wFormatTag = WAVE_FORMAT_PCM, format.nChannels = 1, format.nSamplesPerSec = kRate, format.wBitsPerSample = 16;
  format.nBlockAlign = 2, format.nAvgBytesPerSec = kRate * 2;
  HANDLE filled = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  HWAVEIN device = nullptr;
  if (!filled || waveInOpen(&device, WAVE_MAPPER, &format, DWORD_PTR(filled), 0, CALLBACK_EVENT) != MMSYSERR_NOERROR) {
    if (filled) CloseHandle(filled);
    std::printf("[mic] no microphone on this PC: silence%c", 10);
    return;
  }
  std::printf("[mic] the PC's microphone on%c", 10);
  stop = false;
  recorder = std::thread(record, device, filled);
}

void take(int16_t* out, uint32_t count, double rate) {
  std::lock_guard lock(mu);
  const double step = kRate / rate;
  uint32_t i = 0;
  for (; i < count && position + 1 < double(recorded.size()); ++i, position += step) {
    const size_t at = size_t(position);
    const double f = position - double(at);
    out[i] = int16_t(recorded[at] * (1 - f) + recorded[at + 1] * f);
  }
  for (; i < count; ++i) out[i] = 0;
  const size_t used = std::min(size_t(position), recorded.size());
  recorded.erase(recorded.begin(), recorded.begin() + used);
  position -= double(used);
}

} // namespace host::pc_mic

#elif defined(__ANDROID__)
#include <SDL3/SDL.h>

namespace host::pc_mic {
namespace {
constexpr int kRate = 32000;
std::mutex mu;
std::atomic<SDL_AudioStream*> opened{nullptr}; // the device's recording, handed out at the rate the game last asked
double out_rate = 0;
bool wanted = false;
std::thread opener;
} // namespace

// Android: the device's microphone through SDL, which asks the player's permission the first time (RECORD_AUDIO in
// the manifest); refused or none: silence. Opened and closed on a thread of its own: SDL asks through Java, and a
// game's thread (run on a stack of the host's making) cannot be attached to it (the app was ended: 2026-12-07)
void run(bool on) {
  std::lock_guard lock(mu);
  if (on == wanted) return;
  wanted = on;
  if (opener.joinable()) opener.join();
  opener = std::thread([on] {
    if (!on) {
      SDL_DestroyAudioStream(opened.exchange(nullptr));
      return;
    }
    const SDL_AudioSpec spec{SDL_AUDIO_S16, 1, kRate};
    SDL_AudioStream* made = SDL_InitSubSystem(SDL_INIT_AUDIO) ? SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_RECORDING, &spec, nullptr, nullptr) : nullptr;
    if (made) SDL_ResumeAudioStreamDevice(made);
    std::printf("[mic] %s%c", made ? "the device's microphone on" : "no microphone (or not allowed): silence", 10);
    opened = made;
  });
  if (on) out_rate = kRate;
  else opener.join(); // off: closed before the game goes on (take reads it under this lock)
}

void take(int16_t* out, uint32_t count, double rate) {
  std::lock_guard lock(mu);
  int got = 0;
  if (SDL_AudioStream* stream = opened.load()) {
    if (rate != out_rate && rate >= 1000) { // SDL resamples to the game's rate
      const SDL_AudioSpec to{SDL_AUDIO_S16, 1, static_cast<int>(rate)};
      SDL_SetAudioStreamFormat(stream, nullptr, &to);
      out_rate = rate;
    }
    // at most a quarter second waiting: the game hears what is said now, not long ago
    static int16_t old[4096];
    for (int waiting = SDL_GetAudioStreamAvailable(stream) / 2; waiting > static_cast<int>(out_rate / 4) + static_cast<int>(count);) {
      const int dropped = SDL_GetAudioStreamData(stream, old, std::min(waiting - static_cast<int>(out_rate / 4), 4096) * 2) / 2;
      if (dropped <= 0) break;
      waiting -= dropped;
    }
    got = std::max(0, SDL_GetAudioStreamData(stream, out, static_cast<int>(count) * 2) / 2);
  }
  std::memset(out + got, 0, (count - static_cast<uint32_t>(got)) * sizeof *out);
}
} // namespace host::pc_mic

#else
namespace host::pc_mic {
// shortcut: no microphone elsewhere (silence)
void run(bool) {}
void take(int16_t* out, uint32_t count, double) { std::memset(out, 0, count * sizeof *out); }
} // namespace host::pc_mic
#endif
