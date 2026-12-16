#include "state_ui.hpp"

#include "picanative/api.h"

#if defined(__ANDROID__)
#include <SDL3/SDL.h>
#include <android/bitmap.h>
#include <jni.h>
#endif
#include "../tr.hpp" // windows.h on Windows

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <vector>

namespace host {
namespace {

using Clock = std::chrono::steady_clock;

struct Picture { // R G B A, not premultiplied
  int w = 0, h = 0;
  std::vector<uint8_t> px;
  Picture() = default;
  Picture(int w, int h, uint32_t rgb = 0, uint8_t a = 0) : w(w), h(h), px(size_t(w) * size_t(h) * 4) {
    for (size_t i = 0; i < px.size(); i += 4) px[i] = uint8_t(rgb >> 16), px[i + 1] = uint8_t(rgb >> 8), px[i + 2] = uint8_t(rgb), px[i + 3] = a;
  }
  uint8_t* at(int x, int y) { return &px[(size_t(y) * size_t(w) + size_t(x)) * 4]; }
  const uint8_t* at(int x, int y) const { return &px[(size_t(y) * size_t(w) + size_t(x)) * 4]; }
  // a color laid over a pixel
  void lay(int x, int y, uint32_t rgb, float a) {
    if (x < 0 || y < 0 || x >= w || y >= h || a <= 0) return;
    uint8_t* o = at(x, y);
    const float da = o[3] / 255.0f, out = a + da * (1 - a);
    for (int c = 0; c < 3; ++c) o[c] = uint8_t((float(rgb >> (16 - 8 * c) & 255) * a + o[c] * da * (1 - a)) / out + 0.5f);
    o[3] = uint8_t(out * 255 + 0.5f);
  }
};

// pn_window_shot's .bmp (24 bits, bottom up); empty when it is missing or another kind
Picture read_bmp(const std::filesystem::path& file) {
  std::ifstream in(file, std::ios::binary);
  uint8_t head[54];
  if (!in.read(reinterpret_cast<char*>(head), sizeof head) || head[0] != 'B' || head[1] != 'M') return {};
  const auto u32 = [&](int at) { return uint32_t(head[at] | head[at + 1] << 8 | head[at + 2] << 16) | uint32_t(head[at + 3]) << 24; };
  const uint32_t w = u32(18), h = u32(22);
  if (!w || !h || w > 4096 || h > 4096 || head[28] != 24 || u32(30) != 0 || u32(10) != 54) return {};
  Picture p(int(w), int(h), 0, 255);
  std::vector<uint8_t> line((w * 3 + 3) & ~3u);
  for (int y = int(h); y-- > 0;) {
    if (!in.read(reinterpret_cast<char*>(line.data()), std::streamsize(line.size()))) return {};
    for (int x = 0; x < int(w); ++x) {
      uint8_t* o = p.at(x, y);
      o[0] = line[size_t(x) * 3 + 2], o[1] = line[size_t(x) * 3 + 1], o[2] = line[size_t(x) * 3];
    }
  }
  return p;
}

// a part of a picture at another size, each pixel the average of what it covers
Picture resized(const Picture& from, int y0, int part_h, int w, int h) {
  Picture p(w, h, 0, 255);
  for (int y = 0; y < h; ++y)
    for (int x = 0; x < w; ++x) {
      const int ax = x * from.w / w, bx = std::max(ax + 1, (x + 1) * from.w / w);
      const int ay = y0 + y * part_h / h, by = std::max(ay + 1, y0 + (y + 1) * part_h / h);
      uint32_t sum[3] = {};
      for (int v = ay; v < by; ++v)
        for (int u = ax; u < bx; ++u)
          for (int c = 0; c < 3; ++c) sum[c] += from.at(u, v)[c];
      const uint32_t n = uint32_t((bx - ax) * (by - ay));
      for (int c = 0; c < 3; ++c) p.at(x, y)[c] = uint8_t(sum[c] / n);
    }
  return p;
}

// a line of text as the system draws it: how much of each pixel it covers
struct Ink {
  int w = 0, h = 0;
  std::vector<uint8_t> cover;
};
Ink write(const std::wstring& text, int size, bool bold) {
  Ink ink;
  if (text.empty() || size < 4) return ink;
#if defined(_WIN32)
  const HDC dc = CreateCompatibleDC(nullptr);
  const HFONT font = CreateFontW(-size, 0, 0, 0, bold ? FW_SEMIBOLD : FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                 CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
  const HGDIOBJ old_font = SelectObject(dc, font);
  RECT r{};
  DrawTextW(dc, text.c_str(), -1, &r, DT_SINGLELINE | DT_NOPREFIX | DT_CALCRECT);
  ink.w = r.right + 2, ink.h = r.bottom;
  BITMAPINFO info{};
  info.bmiHeader.biSize = sizeof info.bmiHeader, info.bmiHeader.biWidth = ink.w, info.bmiHeader.biHeight = -ink.h;
  info.bmiHeader.biPlanes = 1, info.bmiHeader.biBitCount = 32;
  void* bits = nullptr;
  if (const HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0)) { // black
    const HGDIOBJ old = SelectObject(dc, bitmap);
    SetBkMode(dc, TRANSPARENT), SetTextColor(dc, RGB(255, 255, 255));
    DrawTextW(dc, text.c_str(), -1, &r, DT_SINGLELINE | DT_NOPREFIX | DT_NOCLIP);
    GdiFlush();
    ink.cover.resize(size_t(ink.w) * size_t(ink.h));
    for (size_t i = 0; i < ink.cover.size(); ++i) ink.cover[i] = static_cast<const uint8_t*>(bits)[i * 4 + 1];
    SelectObject(dc, old), DeleteObject(bitmap);
  }
  SelectObject(dc, old_font), DeleteObject(font), DeleteDC(dc);
#elif defined(__ANDROID__)
  // a Paint on a Canvas over a Bitmap, as the in-game menu draws its texts (overlay.cpp)
  JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
  if (!env || env->PushLocalFrame(32) != 0) return ink;
  const jclass paint_class = env->FindClass("android/graphics/Paint"), canvas_class = env->FindClass("android/graphics/Canvas");
  const jclass bitmap_class = env->FindClass("android/graphics/Bitmap"), config_class = env->FindClass("android/graphics/Bitmap$Config");
  const jobject paint = env->NewObject(paint_class, env->GetMethodID(paint_class, "<init>", "(I)V"), jint(1)); // ANTI_ALIAS_FLAG
  env->CallVoidMethod(paint, env->GetMethodID(paint_class, "setColor", "(I)V"), jint(-1));
  env->CallVoidMethod(paint, env->GetMethodID(paint_class, "setTextSize", "(F)V"), jfloat(size));
  env->CallVoidMethod(paint, env->GetMethodID(paint_class, "setFakeBoldText", "(Z)V"), jboolean(bold));
  const std::u16string s(text.begin(), text.end());
  const jstring j = env->NewString(reinterpret_cast<const jchar*>(s.data()), jsize(s.size()));
  ink.w = int(env->CallFloatMethod(paint, env->GetMethodID(paint_class, "measureText", "(Ljava/lang/String;)F"), j)) + 2;
  ink.h = size * 4 / 3;
  const jobject config = env->GetStaticObjectField(config_class, env->GetStaticFieldID(config_class, "ARGB_8888", "Landroid/graphics/Bitmap$Config;"));
  const jobject bitmap = env->CallStaticObjectMethod(bitmap_class, env->GetStaticMethodID(bitmap_class, "createBitmap", "(IILandroid/graphics/Bitmap$Config;)Landroid/graphics/Bitmap;"), jint(ink.w), jint(ink.h), config);
  if (bitmap && !env->ExceptionCheck()) {
    const jobject canvas = env->NewObject(canvas_class, env->GetMethodID(canvas_class, "<init>", "(Landroid/graphics/Bitmap;)V"), bitmap);
    env->CallVoidMethod(canvas, env->GetMethodID(canvas_class, "drawText", "(Ljava/lang/String;FFLandroid/graphics/Paint;)V"), j, jfloat(0), jfloat(size), paint);
    AndroidBitmapInfo info{};
    void* bits = nullptr;
    if (AndroidBitmap_getInfo(env, bitmap, &info) == 0 && AndroidBitmap_lockPixels(env, bitmap, &bits) == 0) {
      ink.cover.resize(size_t(ink.w) * size_t(ink.h));
      for (int y = 0; y < ink.h; ++y)
        for (int x = 0; x < ink.w; ++x)
          ink.cover[size_t(y) * size_t(ink.w) + size_t(x)] = static_cast<const uint8_t*>(bits)[size_t(y) * info.stride + size_t(x) * 4 + 3];
      AndroidBitmap_unlockPixels(env, bitmap);
    }
  }
  if (env->ExceptionCheck()) env->ExceptionClear();
  env->PopLocalFrame(nullptr);
#endif
  if (ink.cover.empty()) ink = {};
  return ink;
}
void lay_ink(Picture& p, const Ink& ink, int x, int y, uint32_t rgb) {
  for (int v = 0; v < ink.h; ++v)
    for (int u = 0; u < ink.w; ++u) p.lay(x + u, y + v, rgb, ink.cover[size_t(v) * size_t(ink.w) + size_t(u)] / 255.0f);
}

// how far (pixels, negative inside) a pixel is from a box with round corners
float from_box(float x, float y, float x0, float y0, float x1, float y1, float r) {
  const float qx = std::abs(x - (x0 + x1) / 2) - ((x1 - x0) / 2 - r), qy = std::abs(y - (y0 + y1) / 2) - ((y1 - y0) / 2 - r);
  return std::hypot(std::max(qx, 0.0f), std::max(qy, 0.0f)) + std::min(std::max(qx, qy), 0.0f) - r;
}
float inside(float distance) { return std::clamp(0.5f - distance, 0.0f, 1.0f); }

// a dark plate with round corners and its shadow, `m` pixels of which go round it
Picture plate(int w, int h, int m, float r) {
  Picture p(w + 2 * m, h + 2 * m);
  for (int y = 0; y < p.h; ++y)
    for (int x = 0; x < p.w; ++x) {
      const float d = from_box(x + 0.5f, y + 0.5f, float(m), float(m), float(m + w), float(m + h), r);
      const float s = std::clamp(1 - std::max(d, 0.0f) / float(m), 0.0f, 1.0f);
      p.lay(x, y, 0x000000, 0.45f * s * s);
      p.lay(x, y, 0x1D2228, inside(d));
    }
  return p;
}

// a state's card: its picture, below it a line at the left and one at the right. `inner` is the picture's place in it
struct Card {
  Picture picture;
  float inner[4] = {}; // x, y, width, height, of the card's own size
};
Card card(int w, const Picture& state, const std::wstring& left, const std::wstring& right, const std::wstring& without) {
  Card c;
  const int m = std::max(4, w / 14), edge = std::max(2, w / 45), pw = w - 2 * edge, ph = pw * 3 / 5, line = std::max(10, w / 8);
  c.picture = plate(w, edge + ph + line, m, w / 22.0f);
  const float r = w / 22.0f - float(edge) / 2;
  const Picture top = state.w ? resized(state, 0, state.h / 2, pw, ph) : Picture(pw, ph, 0x10141A, 255);
  for (int y = 0; y < ph; ++y)
    for (int x = 0; x < pw; ++x) {
      const uint8_t* s = top.at(x, y);
      c.picture.lay(m + edge + x, m + edge + y, uint32_t(s[0] << 16 | s[1] << 8 | s[2]),
                    inside(from_box(x + 0.5f, y + 0.5f, 0, 0, float(pw), float(ph), r)));
    }
  if (!state.w) {
    const Ink none = write(without, line * 11 / 20, false);
    lay_ink(c.picture, none, m + edge + (pw - none.w) / 2, m + edge + (ph - none.h) / 2, 0x8C96A0);
  }
  const Ink a = write(left, line * 13 / 20, true), b = write(right, line / 2, false);
  const int y = m + edge + ph;
  lay_ink(c.picture, a, m + 2 * edge, y + (line - a.h) / 2, 0xF0F3F6);
  if (a.w + b.w + 5 * edge < w) lay_ink(c.picture, b, m + w - 2 * edge - b.w, y + (line - b.h) / 2, 0xAAB4BE);
  const float cw = float(c.picture.w), ch = float(c.picture.h);
  c.inner[0] = float(m + edge) / cw, c.inner[1] = float(m + edge) / ch, c.inner[2] = float(pw) / cw, c.inner[3] = float(ph) / ch;
  return c;
}

std::wstring when(const std::filesystem::path& file) {
  std::error_code error;
  const auto at = std::filesystem::last_write_time(file, error);
  if (error) return {};
  const auto since = std::chrono::duration_cast<std::chrono::seconds>(std::filesystem::file_time_type::clock::now() - at);
  const std::time_t t = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now() - since);
  wchar_t text[32];
  std::wcsftime(text, 32, L"%d/%m/%y  %H:%M", std::localtime(&t));
  return text;
}

std::wstring numbered(const wchar_t* text, int n) { // "... %d ..."
  wchar_t out[96];
  std::swprintf(out, 96, tr(text), n);
  return out;
}

float ease_out(float t) { t = std::clamp(t, 0.0f, 1.0f), t = 1 - t; return 1 - t * t * t; }
float ease(float t) { t = std::clamp(t, 0.0f, 1.0f); return t * t * (3 - 2 * t); }
float mix(float a, float b, float t) { return a + (b - a) * t; }

} // namespace

// what is on the screen: never changed once given to picanative, whose presenting thread places it
struct StateUi::Scene {
  enum Kind { SAVED, LOADING, LOADED, CHOOSE, SAY } kind;
  StateUi* ui;
  Scene(Kind kind, StateUi* ui) : kind(kind), ui(ui) {}
  Clock::time_point start = Clock::now();
  float from = 0;  // CHOOSE: the place the slots slide from
  int slot = 0;
  bool opened = false; // CHOOSE: the slots were not on the screen before
  struct Part { float u0 = 0, v0 = 0, u1 = 0, v1 = 0, w = 0, h = 0; };
  std::vector<Part> parts;
  float inner[4] = {}; // the card's picture in it
  Picture sheet{2048, 0};

  // a picture put on the sheet: rows from the top, each as high as its highest
  int x = 0, row = 0;
  // stretched: shown larger than it is, so taken half a pixel inside its edges (what is beside it stays out)
  void add(const Picture& p, bool stretched = false) {
    if (x + p.w > sheet.w) x = 0, row = sheet.h;
    if (row + p.h + 2 > sheet.h) sheet.h = row + p.h + 2, sheet.px.resize(size_t(sheet.w) * size_t(sheet.h) * 4);
    for (int y = 0; y < p.h; ++y) std::memcpy(sheet.at(x, row + y), p.at(0, y), size_t(p.w) * 4);
    Part a;
    const float in = stretched ? 0.5f : 0;
    a.u0 = float(x) + in, a.v0 = float(row) + in, a.w = float(p.w) - 2 * in, a.h = float(p.h) - 2 * in;
    parts.push_back(a);
    x += p.w + 2;
  }
  void done() { // the sheet's size is known
    for (Part& a : parts) {
      a.u1 = (a.u0 + a.w) / float(sheet.w), a.v1 = (a.v0 + a.h) / float(sheet.h);
      a.u0 /= float(sheet.w), a.v0 /= float(sheet.h);
    }
  }

  int run(int width, const float top[4], const float bottom[4], pn_sprite* out, int room) const {
    const float t = std::chrono::duration<float>(Clock::now() - start).count();
    const float* scr = top[2] > 0 ? top : bottom; // the top screen hidden by the layout: over the bottom one
    int n = 0;
    const auto put = [&](const Part& a, float px, float py, float w, float h, float alpha) {
      if (n < room && alpha > 0 && w > 0) out[n++] = {px, py, w, h, a.u0, a.v0, a.u1, a.v1, std::min(alpha, 1.0f)};
    };
    // a card or a plate come to the top right corner of the screen, then gone to the right
    const auto corner = [&](const Part& a, float leave, float& px, float& py) {
      px = scr[0] + scr[2] - a.w + (float(width) - (scr[0] + scr[2] - a.w)) * ease((t - leave) / 0.35f);
      py = scr[1];
    };
    switch (kind) {
    case SAVED: {
      if (t > 2.9f) return -1;
      // the shutter, then the picture goes from the screen it was taken on into its card
      const Part &white = parts[0], &both = parts[1], &c = parts[2];
      float px, py;
      corner(c, 2.5f, px, py);
      const float k = ease((t - 0.06f) / 0.5f);
      const float w0 = scr[2] / inner[2], h0 = scr[3] / inner[3]; // the card so large that its picture is the screen's
      const float w = mix(w0, c.w, k), h = mix(h0, c.h, k);
      const float cx = mix(scr[0] - inner[0] * w0, px, k), cy = mix(scr[1] - inner[1] * h0, py, k);
      put(c, cx, cy, w, h, (k - 0.2f) * 3); // not at once: its line of text would be as large as a screen
      Part half = both;
      half.v1 = (both.v0 + both.v1) / 2;
      put(half, cx + inner[0] * w, cy + inner[1] * h, inner[2] * w, inner[3] * h, (1 - k) * 3);
      const float flash = 0.6f * (1 - ease(t / 0.35f));
      put(white, top[0], top[1], top[2], top[3], flash), put(white, bottom[0], bottom[1], bottom[2], bottom[3], flash);
      return n;
    }
    case LOADING:
    case LOADED: {
      if (kind == LOADED && t > 2.0f) return -1;
      // the state's picture over the screens, then the game under it
      const float in = kind == LOADING ? ease_out(t / 0.15f) : 1, alpha = kind == LOADING ? in : 1 - ease(t / 0.45f);
      if (!parts.empty() && parts[0].w > 0) {
        Part a = parts[0];
        const float middle = (a.v0 + a.v1) / 2, whole = a.u1 - a.u0;
        a.v1 = middle;
        put(a, top[0], top[1], top[2], top[3], alpha);
        a.v0 = middle, a.v1 = parts[0].v1, a.u0 += whole / 10, a.u1 -= whole / 10; // 320 of 400 wide
        put(a, bottom[0], bottom[1], bottom[2], bottom[3], alpha);
      }
      if (kind == LOADED) {
        float px, py;
        corner(parts[1], 1.6f, px, py);
        put(parts[1], px, py - (1 - ease_out(t / 0.25f)) * parts[1].h, parts[1].w, parts[1].h, ease_out(t / 0.25f));
      }
      return n;
    }
    case SAY: {
      if (t > 2.6f) return -1;
      float px, py;
      corner(parts[0], 2.2f, px, py);
      put(parts[0], px, py - (1 - ease_out(t / 0.25f)) * parts[0].h, parts[0].w, parts[0].h, ease_out(t / 0.25f));
      return n;
    }
    case CHOOSE: {
      if (t > 3.0f) return -1;
      const float seen = (opened ? ease_out(t / 0.18f) : 1) * (1 - ease((t - 2.75f) / 0.25f));
      const float at = mix(from, float(slot), ease_out(t / 0.25f));
      put(parts[0], scr[0], scr[1] + scr[3] * 0.3f, scr[2], scr[3] * 0.7f, seen); // the shade
      const float cx = scr[0] + scr[2] / 2, cy = scr[1] + scr[3] * 0.66f + (1 - seen) * scr[3] * 0.08f;
      for (const float nth : {2.0f, 1.0f, 0.0f}) // the nearest last, over the others
        for (int s = 1; s <= kStateSlots; ++s) {
          float d = std::fmod(float(s) - at, float(kStateSlots));
          if (d > kStateSlots / 2.0f) d -= kStateSlots;
          if (d < -kStateSlots / 2.0f) d += kStateSlots;
          const float away = std::abs(d);
          if (away >= 2.5f || std::min(std::floor(away + 0.5f), 2.0f) != nth) continue;
          const Part& c = parts[size_t(s) + 2];
          const float size = mix(1, 0.66f, std::min(away, 1.0f)), w = c.w * size, h = c.h * size;
          const float x0 = cx + d * c.w * (away < 1 ? 0.88f : mix(0.88f, 0.79f, away - 1)) - w / 2, y0 = cy - h / 2;
          const float alpha = seen * std::clamp((2.5f - away) * 2, 0.0f, 1.0f) * mix(1, 0.72f, std::min(away, 1.0f));
          if (away < 1) put(parts[1], x0, y0, w, h, seen * (1 - away)); // the ring of the chosen one, round it
          put(c, x0, y0, w, h, alpha);
        }
      put(parts[2], cx - parts[2].w / 2, scr[1] + scr[3] - parts[2].h * 1.25f, parts[2].w, parts[2].h, seen);
      return n;
    }
    }
    return -1;
  }
};

struct StateUi::Kept {
  struct One {
    std::wstring key;
    Card card;
  } slots[kStateSlots];
};
StateUi::StateUi(::pn_window* window) : window_(window), kept_(new Kept) {}

StateUi::~StateUi() {
  if (window_) pn_window_set_overlay(window_, nullptr, 0, 0, nullptr, nullptr);
  delete scene_;
}

void StateUi::show(Scene* s) {
  s->done();
  active_.store(true, std::memory_order_relaxed);
  s->start = Clock::now();
  pn_window_set_overlay(window_, s->sheet.px.data(), uint32_t(s->sheet.w), uint32_t(s->sheet.h),
                        [](void* user, int width, int, const float top[4], const float bottom[4], pn_sprite* out, int room) {
                          const auto* scene = static_cast<const Scene*>(user);
                          const int n = scene->run(width, top, bottom, out, room);
                          if (n < 0) scene->ui->active_.store(false, std::memory_order_relaxed);
                          return n;
                        },
                        s);
  delete scene_; // no longer picanative's
  scene_ = s;
}

namespace {
// the width of the screen the cards go on, in the window's pixels
float screen_width(::pn_window* window) {
  int w = 0, h = 0;
  float top[4] = {};
  pn_window_size(window, &w, &h, top);
  return top[2] > 0 ? top[2] : std::min(float(w), float(h) * 4 / 3);
}
Picture note(const std::wstring& text, float screen) {
  const int size = std::max(11, int(screen / 26));
  const Ink ink = write(text, size, true);
  const int w = ink.w + size * 2, h = ink.h + size, m = std::max(4, size / 2);
  Picture p = plate(w, h, m, size / 2.0f);
  lay_ink(p, ink, m + size, m + size / 2, 0xF0F3F6);
  return p;
}
} // namespace

void StateUi::saved(int slot, const std::filesystem::path& picture) {
  if (!window_) return;
  const Picture state = read_bmp(picture);
  auto* s = new Scene(Scene::SAVED, this);
  const Card c = card(std::max(80, int(screen_width(window_) * 0.34f)), state, numbered(L"État %d sauvegardé", slot), L"", tr(L"Sans image"));
  s->add(Picture(4, 4, 0xFFFFFF, 255), true);
  s->add(state.w ? state : Picture(4, 4));
  s->add(c.picture);
  std::copy(c.inner, c.inner + 4, s->inner);
  show(s);
}

void StateUi::loading(int slot, const std::filesystem::path& picture) {
  if (!window_) return;
  auto* s = new Scene(Scene::LOADING, this);
  s->slot = slot;
  if (const Picture state = read_bmp(picture); state.w) s->add(state);
  else s->add(Picture(2, 2)); // nothing seen
  show(s);
}

void StateUi::loaded(int slot) {
  if (!window_) return;
  auto* s = new Scene(Scene::LOADED, this);
  s->slot = slot;
  if (scene_ && scene_->kind == Scene::LOADING) { // the picture it showed, at the same place on the sheet
    s->sheet = scene_->sheet;
    Scene::Part a = scene_->parts[0];
    a.u0 = 0, a.v0 = 0;
    s->parts.push_back(a), s->x = int(a.w) + 2;
  } else s->add(Picture(2, 2));
  s->add(note(numbered(L"État %d chargé", slot), screen_width(window_)));
  show(s);
}

void StateUi::say(const std::wstring& text) {
  if (!window_) return;
  auto* s = new Scene(Scene::SAY, this);
  s->add(note(text, screen_width(window_)));
  show(s);
}

void StateUi::choose(int from, int slot, const std::array<std::filesystem::path, kStateSlots>& states) {
  if (!window_) return;
  const float screen = screen_width(window_);
  auto* s = new Scene(Scene::CHOOSE, this);
  s->slot = slot;
  s->opened = !(active() && scene_ && scene_->kind == Scene::CHOOSE);
  s->from = float(from);
  if (from - slot > kStateSlots / 2) s->from -= kStateSlots; // 10 to 1: the short way
  if (slot - from > kStateSlots / 2) s->from += kStateSlots;
  Picture shade(4, 64, 0x000000, 0);
  for (int y = 0; y < shade.h; ++y)
    for (int x = 0; x < shade.w; ++x) shade.at(x, y)[3] = uint8_t(215 * ease(float(y) / 40));
  s->add(shade, true);
  const int w = std::max(80, int(screen * 0.36f));
  for (int i = 1; i <= kStateSlots; ++i) {
    std::error_code error;
    const auto& file = states[size_t(i - 1)];
    const bool there = std::filesystem::exists(file, error);
    const long long written = there ? (long long)std::filesystem::last_write_time(file, error).time_since_epoch().count() : 0;
    const std::wstring key = file.wstring() + L'|' + std::to_wstring(written) + L'|' + std::to_wstring(w);
    if (auto& one = kept_->slots[i - 1]; one.key != key)
      one = {key, card(w, there ? read_bmp(picture_of(file)) : Picture(), std::to_wstring(i), there ? when(file) : L"",
                       tr(there ? L"Sans image" : L"Vide"))};
  }
  // the ring of the chosen one, as large as a card
  Picture ring(kept_->slots[0].card.picture.w, kept_->slots[0].card.picture.h);
  const float m = float(std::max(4, w / 14)), wide = std::max(2.0f, w / 70.0f);
  for (int y = 0; y < ring.h; ++y)
    for (int x = 0; x < ring.w; ++x)
      ring.lay(x, y, 0x3FA0F5, inside(from_box(x + 0.5f, y + 0.5f, m - wide, m - wide, float(ring.w) - m + wide, float(ring.h) - m + wide, w / 22.0f + wide)));
  s->add(ring);
#if defined(__ANDROID__)
  const wchar_t* const keys = L"← → : emplacement";
#else
  const wchar_t* const keys = L"F5 sauvegarder    F6 / F7 choisir    F8 charger";
#endif
  const Ink hint = write(tr(keys), std::max(10, int(screen / 34)), false);
  Picture line(std::max(1, hint.w), std::max(1, hint.h), 0xC8CFD6, 0);
  lay_ink(line, hint, 0, 0, 0xC8CFD6);
  s->add(line);
  for (const auto& one : kept_->slots) s->add(one.card.picture);
  show(s);
}

} // namespace host
