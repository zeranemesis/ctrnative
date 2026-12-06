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

#else
namespace host::pc_mic {
// shortcut: no microphone on Android yet (silence), until AAudio records
void run(bool) {}
void take(int16_t* out, uint32_t count, double) { std::memset(out, 0, count * sizeof *out); }
} // namespace host::pc_mic
#endif
