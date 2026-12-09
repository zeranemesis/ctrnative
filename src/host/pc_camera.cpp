#include "pc_camera.hpp"

#include <atomic>
#include <cstdlib>
#include <cstdio>
#include <mutex>
#include <thread>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "ole32.lib")

namespace host::pc_camera {
namespace {
std::mutex mu;
std::vector<uint8_t> picture;
int pw = 0, ph = 0;
std::atomic<bool> wanted{false}, running{false};
std::thread reader_thread;

template <class T> void release(T*& p) {
  if (p) p->Release(), p = nullptr;
}

// reads pictures while wanted; the device closed at the end (its light off)
void read_loop() {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  MFStartup(MF_VERSION, MFSTARTUP_LITE);
  IMFAttributes *find = nullptr, *settings = nullptr;
  IMFActivate** devices = nullptr;
  UINT32 count = 0;
  IMFMediaSource* source = nullptr;
  IMFSourceReader* reader = nullptr;
  IMFMediaType *rgb = nullptr, *got = nullptr;
  UINT32 width = 0, height = 0;
  LONG stride = 0;
  bool ok = SUCCEEDED(MFCreateAttributes(&find, 1)) &&
            SUCCEEDED(find->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID)) &&
            SUCCEEDED(MFEnumDeviceSources(find, &devices, &count)) && count > 0 &&
            SUCCEEDED(devices[0]->ActivateObject(IID_PPV_ARGS(&source)));
  // the reader converts whatever the camera gives (YUY2, NV12, MJPEG...) to 32-bit RGB
  ok = ok && SUCCEEDED(MFCreateAttributes(&settings, 1)) &&
       SUCCEEDED(settings->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE)) &&
       SUCCEEDED(MFCreateSourceReaderFromMediaSource(source, settings, &reader)) && SUCCEEDED(MFCreateMediaType(&rgb)) &&
       SUCCEEDED(rgb->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)) && SUCCEEDED(rgb->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32)) &&
       SUCCEEDED(reader->SetCurrentMediaType(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, rgb)) &&
       SUCCEEDED(reader->GetCurrentMediaType(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &got)) &&
       SUCCEEDED(MFGetAttributeSize(got, MF_MT_FRAME_SIZE, &width, &height)) && width && height;
  if (ok && FAILED(got->GetUINT32(MF_MT_DEFAULT_STRIDE, reinterpret_cast<UINT32*>(&stride)))) stride = LONG(width * 4);
  std::printf("[camera] %s%c", ok ? "the PC's camera on" : "no camera on this PC: black pictures", 10);
  if (ok) std::printf("[camera] %u x %u%c", width, height, 10);
  std::fflush(stdout);
  std::vector<uint8_t> frame;
  while (ok && wanted.load()) {
    DWORD stream = 0, flags = 0;
    LONGLONG at = 0;
    IMFSample* sample = nullptr;
    if (FAILED(reader->ReadSample(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, &stream, &flags, &at, &sample))) break;
    if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
    if (!sample) continue;
    IMFMediaBuffer* buffer = nullptr;
    BYTE* data = nullptr;
    DWORD length = 0;
    if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buffer)) && SUCCEEDED(buffer->Lock(&data, nullptr, &length))) {
      const LONG pitch = stride < 0 ? -stride : stride;
      if (length >= DWORD(pitch) * height) {
        frame.resize(size_t(width) * height * 3);
        for (UINT32 y = 0; y < height; ++y) {
          // a negative stride: the lines bottom up
          const BYTE* line = data + size_t(stride < 0 ? height - 1 - y : y) * pitch;
          uint8_t* out = frame.data() + size_t(y) * width * 3;
          for (UINT32 x = 0; x < width; ++x) out[x * 3] = line[x * 4 + 2], out[x * 3 + 1] = line[x * 4 + 1], out[x * 3 + 2] = line[x * 4];
        }
        std::lock_guard lock(mu);
        picture.swap(frame), pw = int(width), ph = int(height);
      }
      buffer->Unlock();
    }
    release(buffer);
    release(sample);
  }
  release(got), release(rgb), release(reader), release(settings), release(find);
  if (source) source->Shutdown();
  release(source);
  for (UINT32 i = 0; i < count; ++i) devices[i]->Release();
  CoTaskMemFree(devices);
  MFShutdown();
  CoUninitialize();
  {
    std::lock_guard lock(mu);
    picture.clear(), pw = ph = 0;
  }
  running = false;
}
#elif defined(__ANDROID__)
#include <SDL3/SDL.h>
#include <cstring>

namespace host::pc_camera {
namespace {
std::mutex mu;
std::vector<uint8_t> picture;
int pw = 0, ph = 0;
std::atomic<bool> wanted{false}, running{false};
std::thread reader_thread;

// Android: a camera of the device through SDL, which asks the player's permission the first time (CAMERA in the
// manifest): the one on the back (the console's outer cameras look away from the player), else the first. Read
// while wanted, closed at the end
void read_loop() {
  int count = 0;
  SDL_CameraID* ids = SDL_InitSubSystem(SDL_INIT_CAMERA) ? SDL_GetCameras(&count) : nullptr;
  SDL_CameraID chosen = ids && count > 0 ? ids[0] : 0;
  for (int i = 0; i < count; ++i)
    if (SDL_GetCameraPosition(ids[i]) == SDL_CAMERA_POSITION_BACK_FACING) {
      chosen = ids[i];
      break;
    }
  SDL_Camera* camera = chosen ? SDL_OpenCamera(chosen, nullptr) : nullptr;
  SDL_free(ids);
  std::printf("[camera] %s%c", camera ? "the device's camera on" : "no camera on this device: black pictures", 10);
  std::fflush(stdout);
  std::vector<uint8_t> frame;
  while (camera && wanted.load() && SDL_GetCameraPermissionState(camera) >= 0) {
    SDL_Surface* got = SDL_AcquireCameraFrame(camera, nullptr); // none yet (or the permission still asked): waited for
    if (!got) {
      SDL_Delay(5);
      continue;
    }
    if (SDL_Surface* rgb = SDL_ConvertSurface(got, SDL_PIXELFORMAT_RGB24)) {
      frame.resize(size_t(rgb->w) * rgb->h * 3);
      for (int y = 0; y < rgb->h; ++y)
        std::memcpy(frame.data() + size_t(y) * rgb->w * 3, static_cast<const uint8_t*>(rgb->pixels) + size_t(y) * rgb->pitch, size_t(rgb->w) * 3);
      {
        std::lock_guard lock(mu);
        picture.swap(frame), pw = rgb->w, ph = rgb->h;
      }
      SDL_DestroySurface(rgb);
    }
    SDL_ReleaseCameraFrame(camera, got);
  }
  if (camera) SDL_CloseCamera(camera);
  {
    std::lock_guard lock(mu);
    picture.clear(), pw = ph = 0;
  }
  running = false;
}
#endif
#if defined(_WIN32) || defined(__ANDROID__)
} // namespace

void run(bool on) {
  wanted = on;
  if (on && !running.exchange(true)) {
    if (reader_thread.joinable()) reader_thread.join();
    reader_thread = std::thread(read_loop);
    reader_thread.detach(); // ends by itself once not wanted (at the next picture)
  }
}

bool latest(std::vector<uint8_t>& rgb, int& width, int& height) {
  // CTRN_CAMERA_TEST_PPM=<file>: a test's picture (binary PPM) in place of a camera, to check what the game is handed
  static std::vector<uint8_t> test;
  static int tw = 0, th = 0;
  static const bool tested = [] {
    const char* path = std::getenv("CTRN_CAMERA_TEST_PPM");
    std::FILE* f = path ? std::fopen(path, "rb") : nullptr;
    if (!f) return false;
    int most = 0;
    const bool read = std::fscanf(f, "P6 %d %d %d", &tw, &th, &most) == 3 && most == 255 && tw > 0 && th > 0 && std::fgetc(f) != EOF;
    if (read) test.resize(size_t(tw) * th * 3), test.resize(std::fread(test.data(), 1, test.size(), f));
    std::fclose(f);
    return read && test.size() == size_t(tw) * th * 3;
  }();
  if (tested) return rgb = test, width = tw, height = th, true;
  std::lock_guard lock(mu);
  if (picture.empty()) return false;
  rgb = picture, width = pw, height = ph;
  return true;
}

} // namespace host::pc_camera


#else
namespace host::pc_camera {
// shortcut: no camera elsewhere (black pictures)
void run(bool) {}
bool latest(std::vector<uint8_t>&, int&, int&) { return false; }
} // namespace host::pc_camera
#endif
