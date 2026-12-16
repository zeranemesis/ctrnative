#include "overlay.hpp"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commdlg.h>
#include <cstdlib>
#include <filesystem>
#pragma comment(lib, "comdlg32")
#endif
#if defined(_WIN32) || defined(__ANDROID__)
#include <algorithm>
#include <cstring>
#include <string>
#include "../tr.hpp"

// the menu's rows (in French: tr() gives them in the player's language): the same on Windows and Android
namespace host {
namespace {

enum Field { SHARPEN, LCD, SCANLINES, ANISOTROPY, STEREO, SCALE, UPSCALE, SSAA, FPS };
struct Row {
  Field field;
  const wchar_t* label;
  int count;
  const wchar_t* values[8];
  const wchar_t* about;
};
const Row kRows[] = {
  {SHARPEN, L"Accentuation", 2, {L"Désactivé", L"Activé"}, L"Rend l'image plus nette après l'agrandissement."},
  {LCD, L"Couleurs de l'écran 3DS", 2, {L"Désactivé", L"Activé"}, L"Imite les couleurs plus ternes de l'écran de la console."},
  {SCANLINES, L"Lignes de balayage", 2, {L"Désactivé", L"Activé"}, L"Assombrit une ligne sur deux, façon écran cathodique."},
  {ANISOTROPY, L"Filtrage anisotrope", 5, {L"Désactivé", L"2×", L"4×", L"8×", L"16×"},
   L"Textures plus nettes vues de biais. Appliqué à la reprise : les textures sont rechargées."},
  {STEREO, L"3D", 3, {L"Désactivé", L"Anaglyphe", L"Côte à côte"},
   L"L'écran du haut en relief, quand le jeu dessine les deux yeux : lunettes rouge et cyan, ou télévision 3D."},
  {SCALE, L"Échelle de rendu", 8, {L"1×", L"2×", L"3×", L"4×", L"5×", L"6×", L"7×", L"8×"},
   L"La résolution interne du rendu (1× : les pixels de la console). Appliquée à la reprise, après un court rechargement."},
  {UPSCALE, L"Agrandir les textures", 3, {L"Désactivé", L"2×", L"4×"},
   L"Textures et interface agrandies en suivant leurs contours au lieu d'être étirées. Appliqué à la reprise."},
  {SSAA, L"Suréchantillonnage", 2, {L"Désactivé", L"2×"},
   L"Le rendu fait deux fois plus fin puis réduit : bords des objets 3D lissés. Coûteux pour la carte graphique."},
  {FPS, L"Fréquence (FPS)", 5, {L"Original", L"60 FPS", L"90 FPS", L"120 FPS", L"144 FPS"},
   L"Cadence d'affichage : Original (30/60 Hz natif du jeu) ou rendu fluide à 60, 90, 120 ou 144 FPS."},
};
constexpr int kCount = sizeof kRows / sizeof kRows[0];
constexpr int kAniso[5] = {0, 2, 4, 8, 16};
constexpr int kFps[5] = {0, 60, 90, 120, 144};

// the effects' bits (PN_EFFECT_FXAA, SHARPEN, LCD_COLORS, SCANLINES: 0-3) of the rows that show one
int bit(Field f) { return f == SHARPEN ? 1 : f == LCD ? 2 : 3; }
int get(const Look& l, int row) {
  switch (const Field f = kRows[row].field) {
  case SHARPEN: case LCD: case SCANLINES: return l.effects >> bit(f) & 1;
  case ANISOTROPY: return int(std::find(kAniso, kAniso + 5, l.anisotropy) - kAniso) % 5;
  case STEREO: return l.stereo;
  case UPSCALE: return l.upscale >= 4 ? 2 : l.upscale >= 2 ? 1 : 0;
  case SSAA: return l.ssaa - 1;
  case FPS: return l.target_fps >= 135 ? 4 : l.target_fps >= 105 ? 3 : l.target_fps >= 75 ? 2 : l.target_fps >= 45 ? 1 : 0;
  default: return l.scale - 1;
  }
}
void set(Look& l, int row, int v) {
  switch (const Field f = kRows[row].field) {
  case SHARPEN: case LCD: case SCANLINES: l.effects = (l.effects & ~(1 << bit(f))) | v << bit(f); break;
  case ANISOTROPY: l.anisotropy = kAniso[v]; break;
  case STEREO: l.stereo = v; break;
  case UPSCALE: l.upscale = v == 2 ? 4 : v + 1; break;
  case SSAA: l.ssaa = v + 1; break;
  case FPS: l.target_fps = kFps[std::clamp(v, 0, 4)]; break;
  default: l.scale = v + 1;
  }
}

} // namespace
} // namespace host
#endif

#if defined(_WIN32)
namespace host {
namespace {

struct State {
  Look* look = nullptr;
  const std::function<void(const Look&)>* apply = nullptr;
  int selected = 0;
  bool closed = false;
  float row_top = 0, row_h = 1; // in client pixels, for the mouse
} g;
bool g_f1 = false;     // F1 pressed over the game's window (its messages, seen by a hook as SDL takes them)
int g_state_key = 0;   // F5 to F8 pressed there (save states), 0 none
HWND g_overlay = nullptr;
LRESULT CALLBACK on_message(int code, WPARAM wp, LPARAM lp) {
  const MSG* m = reinterpret_cast<const MSG*>(lp);
  if (code == HC_ACTION && wp == PM_REMOVE && m->message == WM_KEYDOWN && m->wParam >= VK_F5 && m->wParam <= VK_F8 &&
      !(m->lParam & (1 << 30)) && m->hwnd != g_overlay)
    g_state_key = int(m->wParam - VK_F5) + 5;
  if (code == HC_ACTION && wp == PM_REMOVE && m->message == WM_KEYDOWN && m->wParam == VK_F1 && !(m->lParam & (1 << 30)) &&
      m->hwnd != g_overlay)
    g_f1 = true;
  return CallNextHookEx(nullptr, code, wp, lp);
}
constexpr COLORREF kKey = RGB(255, 0, 255); // outside the panel: the game, seen as it is

// after the look's rows, the amiibo on the console's reader (Windows): a dump chosen in Windows' file dialog
constexpr int kAmiibo = kCount, kShown = kCount + 1;
std::wstring label(int i) { return i == kAmiibo ? L"amiibo" : tr(kRows[i].label); }
std::wstring value(int i) {
  if (i != kAmiibo) return tr(kRows[i].values[get(*g.look, i)]);
  return g.look->amiibo.empty() ? tr(L"Aucun") : std::filesystem::path(g.look->amiibo).stem().wstring();
}
bool chosen(int i) { return i == kAmiibo ? !g.look->amiibo.empty() : get(*g.look, i) != 0; }

// Windows' dialog: the folder of the one on the reader, else the menu's amiibo folder (CTRN_AMIIBO_DIR), else
// <cache>/amiibo (beside the user's folder)
bool choose_amiibo(std::wstring& file) {
  wchar_t path[MAX_PATH] = {};
  std::wstring folder;
  if (!file.empty()) wcsncpy_s(path, file.c_str(), _TRUNCATE);
  else if (const wchar_t* dir = _wgetenv(L"CTRN_AMIIBO_DIR"); dir && *dir) folder = dir;
  else if (const char* user = std::getenv("CTRN_USER_DIR")) folder = (std::filesystem::path(user).parent_path() / "amiibo").wstring();
  const std::wstring title = tr(L"Poser un amiibo (fichier .bin)");
  OPENFILENAMEW o{};
  o.lStructSize = sizeof o;
  o.hwndOwner = g_overlay;
  o.lpstrFilter = L"amiibo (*.bin)\0*.bin\0*.*\0*.*\0";
  o.lpstrFile = path;
  o.nMaxFile = MAX_PATH;
  o.lpstrInitialDir = folder.empty() || !std::filesystem::is_directory(folder) ? nullptr : folder.c_str();
  o.lpstrTitle = title.c_str();
  o.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
  if (!GetOpenFileNameW(&o)) return false;
  file = path;
  return true;
}

void change(int step) {
  if (g.selected == kAmiibo) {
    if (step < 0) g.look->amiibo.clear(); // lifted
    else if (!choose_amiibo(g.look->amiibo)) return;
  } else {
    const int n = kRows[g.selected].count;
    set(*g.look, g.selected, (get(*g.look, g.selected) + step + n) % n);
  }
  (*g.apply)(*g.look);
}

void paint(HWND w, HDC out) {
  RECT r;
  GetClientRect(w, &r);
  const int cw = r.right, ch = r.bottom;
  HDC dc = CreateCompatibleDC(out);
  HBITMAP bitmap = CreateCompatibleBitmap(out, cw, ch);
  HGDIOBJ old_bitmap = SelectObject(dc, bitmap);
  HBRUSH key = CreateSolidBrush(kKey);
  FillRect(dc, &r, key);
  DeleteObject(key);
  // the panel over the bottom half (the console's bottom screen, in the default layout): the top screen stays seen
  const float u = std::min(cw / 400.0f, ch / 480.0f);
  const int px = int(cw / 2 - 170 * u), pw = int(340 * u), py = int(ch / 2 + 2 * u), ph = int(236 * u);
  auto box = [&](int x, int y, int bw, int bh, COLORREF c) {
    RECT b{x, y, x + bw, y + bh};
    HBRUSH brush = CreateSolidBrush(c);
    FillRect(dc, &b, brush);
    DeleteObject(brush);
  };
  box(px, py, pw, ph, RGB(29, 34, 40));
  SetBkMode(dc, TRANSPARENT);
  auto font = [&](float size, bool bold) {
    return CreateFontW(-int(size * u + 0.5f), 0, 0, 0, bold ? FW_SEMIBOLD : FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
  };
  HFONT title = font(14, true), normal = font(11, false), bold = font(11, true), small = font(10, false);
  auto say = [&](HFONT f, COLORREF c, int x, int y, int x2, int y2, const std::wstring& s, UINT flags) {
    SelectObject(dc, f);
    SetTextColor(dc, c);
    RECT t{x, y, x2, y2};
    DrawTextW(dc, s.c_str(), -1, &t, flags | DT_NOPREFIX);
  };
  const int m = int(10 * u);
  say(title, RGB(240, 243, 246), px + m, py + int(4 * u), px + pw - m, py + int(22 * u), tr(L"Réglages  ·  jeu en pause"),
      DT_SINGLELINE | DT_VCENTER);
  g.row_top = py + 23 * u, g.row_h = 11.8f * u;
  for (int i = 0; i < kShown; ++i) {
    const int y = int(g.row_top + i * g.row_h), h = int(g.row_h) - 1;
    const bool on = i == g.selected;
    if (on) box(px + m / 2, y, pw - m, h, RGB(30, 136, 229));
    say(on ? bold : normal, RGB(230, 234, 238), px + m, y, px + pw / 2 + m, y + h, label(i), DT_SINGLELINE | DT_VCENTER);
    say(on ? bold : normal, chosen(i) ? (on ? RGB(255, 255, 255) : RGB(110, 180, 245)) : RGB(170, 180, 190), px + pw / 2, y,
        px + pw - m, y + h, (on ? L"‹  " : L"") + value(i) + (on ? L"  ›" : L""),
        DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_END_ELLIPSIS);
  }
  const int about_y = int(g.row_top + kShown * g.row_h + 4 * u);
  say(small, RGB(200, 207, 214), px + m, about_y, px + pw - m, py + ph - int(18 * u),
      tr(g.selected == kAmiibo ? L"Pose un amiibo sur le lecteur de la console : Entrée choisit son fichier (.bin), ← le retire."
                               : kRows[g.selected].about), DT_WORDBREAK);
  say(small, RGB(140, 150, 160), px + m, py + ph - int(17 * u), px + pw - m, py + ph - int(3 * u),
      tr(L"↑ ↓ choisir    ← → / Entrée changer    F1 / Échap reprendre"), DT_SINGLELINE | DT_CENTER | DT_VCENTER);
  BitBlt(out, 0, 0, cw, ch, dc, 0, 0, SRCCOPY);
  for (HFONT f : {title, normal, bold, small}) DeleteObject(f);
  SelectObject(dc, old_bitmap);
  DeleteObject(bitmap);
  DeleteDC(dc);
}

LRESULT CALLBACK proc(HWND w, UINT message, WPARAM wp, LPARAM lp) {
  switch (message) {
  case WM_KEYDOWN:
    if (wp == VK_UP) g.selected = (g.selected + kShown - 1) % kShown;
    if (wp == VK_DOWN) g.selected = (g.selected + 1) % kShown;
    if (wp == VK_LEFT) change(-1);
    if (wp == VK_RIGHT || wp == VK_RETURN || wp == VK_SPACE) change(1);
    if (wp == VK_ESCAPE || wp == VK_F1) g.closed = true;
    InvalidateRect(w, nullptr, FALSE);
    return 0;
  case WM_LBUTTONDOWN: {
    const int i = int((short(HIWORD(lp)) - g.row_top) / g.row_h);
    if (short(HIWORD(lp)) >= g.row_top && i < kShown) {
      if (i == g.selected) change(1);
      g.selected = i;
      InvalidateRect(w, nullptr, FALSE);
    }
    return 0;
  }
  case WM_ERASEBKGND: return 1;
  case WM_PAINT: {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(w, &ps);
    paint(w, dc);
    EndPaint(w, &ps);
    return 0;
  }
  }
  return DefWindowProcW(w, message, wp, lp);
}

// the game's window: the largest visible one of this process
HWND game_window() {
  struct Search { HWND best = nullptr; long area = 0; } s;
  EnumWindows([](HWND w, LPARAM p) -> BOOL {
    auto* s = reinterpret_cast<Search*>(p);
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    RECT r;
    if (pid == GetCurrentProcessId() && IsWindowVisible(w) && GetClientRect(w, &r) && r.right * r.bottom > s->area)
      s->best = w, s->area = r.right * r.bottom;
    return TRUE;
  }, reinterpret_cast<LPARAM>(&s));
  return s.best;
}

} // namespace

bool overlay_asked(unsigned) {
  static const HHOOK hook = SetWindowsHookExW(WH_GETMESSAGE, on_message, nullptr, GetCurrentThreadId());
  (void)hook;
  const bool asked = g_f1;
  g_f1 = false;
  return asked;
}

int state_key() {
  const int key = g_state_key;
  g_state_key = 0;
  return key;
}

bool overlay_run(Look& look, const std::function<void(const Look&)>& apply, const std::function<bool(unsigned&)>& frame) {
  HWND game = game_window();
  if (!game) return true;
  static const bool registered = [] {
    WNDCLASSW c{};
    c.lpfnWndProc = proc;
    c.hInstance = GetModuleHandleW(nullptr);
    c.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)) /* IDC_ARROW */;
    c.lpszClassName = L"ctrnative_settings";
    return RegisterClassW(&c) != 0;
  }();
  if (!registered) return true;
  g = State{};
  g.look = &look, g.apply = &apply;
  auto place = [&](RECT& r) {
    GetClientRect(game, &r);
    MapWindowPoints(game, nullptr, reinterpret_cast<POINT*>(&r), 2);
  };
  RECT at;
  place(at);
  HWND w = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW, L"ctrnative_settings", tr(L"Réglages"), WS_POPUP, at.left, at.top,
                           at.right - at.left, at.bottom - at.top, game, nullptr, GetModuleHandleW(nullptr), nullptr);
  if (!w) return true;
  g_overlay = w;
  SetLayeredWindowAttributes(w, kKey, 240, LWA_COLORKEY | LWA_ALPHA);
  ShowWindow(w, SW_SHOW);
  SetForegroundWindow(w);
  unsigned before = ~0u; // buttons held when the menu opened do nothing until let go
  while (!g.closed) {
    unsigned buttons = 0;
    if (!frame(buttons)) break; // the game's window closed (its messages and ours are pumped there)
    // a gamepad: the console's buttons as picanative reads them (A 0, B 1, right 4, left 5, up 6, down 7)
    const unsigned now = buttons & ~before;
    before = buttons;
    if (now & (1u << 6)) g.selected = (g.selected + kShown - 1) % kShown;
    if (now & (1u << 7)) g.selected = (g.selected + 1) % kShown;
    if (now & (1u << 5)) change(-1);
    if (now & (1u << 4 | 1u << 0)) change(1);
    if (now & (1u << 1)) g.closed = true;
    if (now) InvalidateRect(w, nullptr, FALSE);
    RECT r;
    place(r);
    if (std::memcmp(&r, &at, sizeof r)) // the game's window moved or was resized
      at = r, SetWindowPos(w, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
    Sleep(15);
  }
  DestroyWindow(w);
  SetForegroundWindow(game);
  g_overlay = nullptr, g_f1 = false; // the F1 that closed it does not open it again
  return true;
}

namespace {
// the software keyboard: a panel over the bottom screen, the game paused, an edit box typed on the PC's keyboard
struct Keyboard {
  const KeyboardAsk* ask = nullptr;
  HWND edit = nullptr;
  int pressed = -1;
  WNDPROC edit_proc = nullptr;
  HFONT font = nullptr, title = nullptr;
} kb;

std::u16string edit_text() {
  std::wstring s(size_t(GetWindowTextLengthW(kb.edit)) + 1, L'\0');
  s.resize(size_t(GetWindowTextW(kb.edit, s.data(), int(s.size()))));
  return std::u16string(s.begin(), s.end());
}
// what the right button accepts (SwkbdValidInput); the others take anything
bool accepted(const std::u16string& t) {
  const bool blank = std::all_of(t.begin(), t.end(), [](char16_t c) { return c == u' ' || c == 0x3000 || c == u'\n'; });
  switch (kb.ask->valid) {
  case 1: return !t.empty();
  case 2: return !t.empty() && !blank;
  case 3: return t.empty() || !blank;
  case 4: return kb.ask->max_length == 0 || t.size() == kb.ask->max_length;
  default: return true;
  }
}
// shortcut: the check is on the right button only (the console's is per button, button_submits_text): the games
// seen give it to the confirm button
void press(int i) {
  if (i == int(kb.ask->labels.size()) - 1 && !accepted(edit_text())) return MessageBeep(MB_ICONWARNING), void();
  kb.pressed = i;
}

LRESULT CALLBACK keyboard_edit(HWND w, UINT message, WPARAM wp, LPARAM lp) {
  const int last = int(kb.ask->labels.size()) - 1;
  // Enter confirms; Shift+Enter makes a new line where several are allowed (Zelda A Link Between Worlds asks for
  // that on a name, its flag at 0x113 set)
  const bool new_line = kb.ask->multiline && GetKeyState(VK_SHIFT) < 0;
  if (message == WM_KEYDOWN && wp == VK_RETURN && !new_line) return press(last), 0;
  if (message == WM_KEYDOWN && wp == VK_ESCAPE && last > 0) return press(0), 0;
  if (message == WM_CHAR && ((wp == L'\r' && !new_line) || wp == 27)) return 0; // no beep
  return CallWindowProcW(kb.edit_proc, w, message, wp, lp);
}

LRESULT CALLBACK keyboard_proc(HWND w, UINT message, WPARAM wp, LPARAM lp) {
  switch (message) {
  case WM_COMMAND:
    if (LOWORD(wp) >= 100 && LOWORD(wp) < 103 && HIWORD(wp) == BN_CLICKED) press(LOWORD(wp) - 100), SetFocus(kb.edit);
    return 0;
  case WM_CTLCOLOREDIT:
    SetTextColor(HDC(wp), RGB(20, 20, 20)), SetBkColor(HDC(wp), RGB(250, 250, 250));
    return LRESULT(GetStockObject(WHITE_BRUSH));
  case WM_ERASEBKGND: return 1;
  case WM_PAINT: {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(w, &ps);
    RECT r;
    GetClientRect(w, &r);
    HBRUSH back = CreateSolidBrush(RGB(29, 34, 40));
    FillRect(dc, &r, back);
    DeleteObject(back);
    SetBkMode(dc, TRANSPARENT);
    SelectObject(dc, kb.title);
    SetTextColor(dc, RGB(240, 243, 246));
    const std::u16string& hint = kb.ask->hint;
    std::wstring head = hint.empty() ? tr(L"Clavier") : std::wstring(hint.begin(), hint.end());
    wchar_t most[64];
    std::swprintf(most, 64, tr(L"(%d caractères au plus)"), int(kb.ask->max_length));
    if (kb.ask->max_length) head += std::wstring(L"   ") + most;
    RECT t{12, 6, r.right - 12, 30};
    DrawTextW(dc, head.c_str(), -1, &t, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
    EndPaint(w, &ps);
    return 0;
  }
  }
  return DefWindowProcW(w, message, wp, lp);
}
} // namespace

bool keyboard_available() { return game_window() != nullptr; }

bool keyboard_run(const KeyboardAsk& ask, std::u16string& text, int& button, const std::function<bool(unsigned&)>& frame) {
  text = ask.text, button = int(ask.labels.size()) - 1;
  HWND game = game_window();
  static const bool registered = [] {
    WNDCLASSW c{};
    c.lpfnWndProc = keyboard_proc;
    c.hInstance = GetModuleHandleW(nullptr);
    c.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)) /* IDC_ARROW */;
    c.lpszClassName = L"ctrnative_keyboard";
    return RegisterClassW(&c) != 0;
  }();
  if (!game || !registered || ask.labels.empty()) return true;
  kb = Keyboard{};
  kb.ask = &ask;
  // over the bottom screen of the default layout, as the console shows its keyboard there
  RECT at;
  GetClientRect(game, &at);
  MapWindowPoints(game, nullptr, reinterpret_cast<POINT*>(&at), 2);
  const float u = std::max(1.0f, std::min((at.right - at.left) / 400.0f, (at.bottom - at.top) / 480.0f) * 0.75f);
  const int w = int(300 * u), line = int(18 * u), edit_h = ask.multiline ? line * 4 : line, button_h = int(20 * u);
  const int h = 34 + edit_h + 14 + button_h + 12;
  const int x = (at.left + at.right) / 2 - w / 2, y = at.top + (at.bottom - at.top) * 3 / 4 - h / 2;
  HWND panel = CreateWindowExW(WS_EX_TOOLWINDOW, L"ctrnative_keyboard", tr(L"Clavier"), WS_POPUP | WS_BORDER, x, y, w, h, game,
                               nullptr, GetModuleHandleW(nullptr), nullptr);
  if (!panel) return true;
  auto font = [&](float size, bool bold) {
    return CreateFontW(-int(size * u + 0.5f), 0, 0, 0, bold ? FW_SEMIBOLD : FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
  };
  kb.font = font(11, false), kb.title = font(11, true);
  DWORD style = WS_CHILD | WS_VISIBLE | WS_BORDER | (ask.multiline ? ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN : ES_AUTOHSCROLL);
  if (ask.numbers) style |= ES_NUMBER;
  if (ask.password) style |= ES_PASSWORD;
  kb.edit = CreateWindowExW(0, L"EDIT", L"", style, 12, 34, w - 24, edit_h, panel, HMENU(INT_PTR(99)), GetModuleHandleW(nullptr), nullptr);
  SendMessageW(kb.edit, WM_SETFONT, WPARAM(kb.font), TRUE);
  if (ask.max_length) SendMessageW(kb.edit, EM_SETLIMITTEXT, ask.max_length, 0);
  SetWindowTextW(kb.edit, std::wstring(ask.text.begin(), ask.text.end()).c_str());
  SendMessageW(kb.edit, EM_SETSEL, 0, -1);
  kb.edit_proc = WNDPROC(SetWindowLongPtrW(kb.edit, GWLP_WNDPROC, LONG_PTR(keyboard_edit)));
  const int n = int(ask.labels.size()), gap = 8, bw = (w - 24 - gap * (n - 1)) / n;
  for (int i = 0; i < n; ++i) {
    HWND b = CreateWindowExW(0, L"BUTTON", std::wstring(ask.labels[i].begin(), ask.labels[i].end()).c_str(),
                             WS_CHILD | WS_VISIBLE | (i == n - 1 ? BS_DEFPUSHBUTTON : BS_PUSHBUTTON), 12 + i * (bw + gap),
                             34 + edit_h + 14, bw, button_h, panel, HMENU(INT_PTR(100 + i)), GetModuleHandleW(nullptr), nullptr);
    SendMessageW(b, WM_SETFONT, WPARAM(kb.font), TRUE);
  }
  ShowWindow(panel, SW_SHOW);
  SetForegroundWindow(panel);
  SetFocus(kb.edit);
  bool open = true;
  unsigned before = ~0u; // buttons held when it opened do nothing until let go
  while (kb.pressed < 0) {
    unsigned buttons = 0;
    if (!(open = frame(buttons))) break; // the game's window closed (its messages and ours are pumped there)
    const unsigned now = buttons & ~before; // a gamepad: A the right button, B the left one
    before = buttons;
    if (now & 1u) press(n - 1);
    if (now & 2u && n > 1) press(0);
    if (GetFocus() != kb.edit && GetForegroundWindow() == panel) SetFocus(kb.edit);
    // the thread's messages, ours with them (the game's window does not hand its pump typed characters): SDL's go to
    // its own window procedure all the same
    for (MSG m; PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE);) TranslateMessage(&m), DispatchMessageW(&m);
    Sleep(15);
  }
  if (open) text = edit_text(), button = kb.pressed;
  DestroyWindow(panel);
  DeleteObject(kb.font), DeleteObject(kb.title);
  SetForegroundWindow(game);
  g_f1 = false;
  return open;
}

} // namespace host

#else
#if defined(__ANDROID__)
#include "picanative/api.h"
#include <SDL3/SDL.h>
#include <android/bitmap.h>
#include <jni.h>
#include <cstdlib>
#include <filesystem>
#include <vector>

namespace host {
std::function<void(const uint8_t*)> overlay_show;
::pn_window* overlay_window = nullptr;
std::function<void(int, int)> overlay_slots;
namespace {

// after the look's rows, as on Windows: the amiibo on the console's reader, the gamepad's buttons, then the way back
// to the list of games
// the motion sensors' calibration, and the save states: save in the slot, load it (both rows show the same slot)
constexpr int kAmiibo = kCount, kPad = kCount + 1, kMotion = kCount + 2, kSave = kCount + 3, kLoad = kCount + 4, kLeave = kCount + 5;
int g_slot = 1, g_request = 0; // the slot of the rows; 5 save, 8 load asked by the menu, for state_key
int motion_tried = 0; // the last calibration asked: pn_window_motion's answer, 0 none yet
// the console's controls, in pn_window_pad_learn's order
const wchar_t* const kPadNames[14] = {L"A", L"B", L"X", L"Y", L"L", L"R", L"ZL", L"ZR", L"START", L"SELECT",
                                      L"↑", L"↓", L"←", L"→"};
// the dumps (.bin) of the amiibo folder (CTRN_AMIIBO_DIR: the app's own « amiibo », android.cpp), by name: no file
// dialog on a handheld, the row goes through them
std::vector<std::filesystem::path> amiibo_files() {
  std::vector<std::filesystem::path> files;
  std::error_code e;
  if (const char* dir = std::getenv("CTRN_AMIIBO_DIR"))
    for (std::filesystem::recursive_directory_iterator f(dir, e), end; !e && f != end; f.increment(e))
      if (f->is_regular_file(e) && f->path().extension() == ".bin") files.push_back(f->path());
  std::sort(files.begin(), files.end());
  return files;
}

// the menu as a picture of the bottom screen (320x240, bytes R G B A), drawn by the system's own text and boxes (a
// Paint on a Canvas over a Bitmap, through JNI, as the games' menu draws its texts); the row past the last leaves the game
void paint(const Look& look, int selected, int learning, std::vector<uint8_t>& out) {
  JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
  if (!env || env->PushLocalFrame(512) != 0) return;
  const jclass paint_class = env->FindClass("android/graphics/Paint");
  const jobject paint = env->NewObject(paint_class, env->GetMethodID(paint_class, "<init>", "(I)V"), jint(1)); // ANTI_ALIAS_FLAG
  const jclass config_class = env->FindClass("android/graphics/Bitmap$Config");
  const jobject config = env->GetStaticObjectField(config_class, env->GetStaticFieldID(config_class, "ARGB_8888", "Landroid/graphics/Bitmap$Config;"));
  const jclass bitmap_class = env->FindClass("android/graphics/Bitmap");
  const jobject bitmap = env->CallStaticObjectMethod(bitmap_class, env->GetStaticMethodID(bitmap_class, "createBitmap", "(IILandroid/graphics/Bitmap$Config;)Landroid/graphics/Bitmap;"), jint(320), jint(240), config);
  const jclass canvas_class = env->FindClass("android/graphics/Canvas");
  const jobject canvas = bitmap ? env->NewObject(canvas_class, env->GetMethodID(canvas_class, "<init>", "(Landroid/graphics/Bitmap;)V"), bitmap) : nullptr;
  if (paint && canvas) {
    const jmethodID set_color = env->GetMethodID(paint_class, "setColor", "(I)V");
    const jmethodID set_size = env->GetMethodID(paint_class, "setTextSize", "(F)V");
    const jmethodID set_bold = env->GetMethodID(paint_class, "setFakeBoldText", "(Z)V");
    const jmethodID measure = env->GetMethodID(paint_class, "measureText", "(Ljava/lang/String;)F");
    const jmethodID fit = env->GetMethodID(paint_class, "breakText", "(Ljava/lang/String;ZF[F)I");
    const jmethodID draw_rect = env->GetMethodID(canvas_class, "drawRect", "(FFFFLandroid/graphics/Paint;)V");
    const jmethodID draw_text = env->GetMethodID(canvas_class, "drawText", "(Ljava/lang/String;FFLandroid/graphics/Paint;)V");
    const auto box = [&](int x, int y, int w, int h, uint32_t rgb) {
      env->CallVoidMethod(paint, set_color, jint(0xFF000000u | rgb));
      env->CallVoidMethod(canvas, draw_rect, jfloat(x), jfloat(y), jfloat(x + w), jfloat(y + h), paint);
    };
    const auto text = [&](const std::u16string& s) { return env->NewString(reinterpret_cast<const jchar*>(s.data()), jsize(s.size())); };
    // a line at (x, baseline): from x, or centred on it
    const auto say = [&](const std::wstring& w, float size, bool bold, uint32_t rgb, float x, float y, bool centred) {
      const jstring j = text(std::u16string(w.begin(), w.end()));
      env->CallVoidMethod(paint, set_size, jfloat(size));
      env->CallVoidMethod(paint, set_bold, jboolean(bold));
      env->CallVoidMethod(paint, set_color, jint(0xFF000000u | rgb));
      if (centred) x -= env->CallFloatMethod(paint, measure, j) / 2;
      env->CallVoidMethod(canvas, draw_text, j, jfloat(x), jfloat(y), paint);
      env->DeleteLocalRef(j);
    };
    box(0, 0, 320, 240, 0x1D2228);
    if (learning >= 0) { // a control of the console taken from the gamepad: the next one asked
      say(tr(L"Manette  ·  configurer les boutons"), 13, true, 0xF0F3F6, 8, 14, false);
      say(tr(L"Appuyez sur le bouton de la manette pour"), 11, false, 0xC8CFD6, 160, 80, true);
      say(kPadNames[learning], 34, true, 0x6EB4F5, 160, 128, true);
      say(std::to_wstring(learning + 1) + L" / 14", 10, false, 0x8C96A0, 160, 150, true);
      say(tr(L"Un bouton, une gâchette ou un sens de stick."), 9, false, 0xC8CFD6, 160, 190, true);
      say(tr(L"Retour : arrêter (les boutons déjà pris sont gardés)"), 9, false, 0x8C96A0, 160, 235, true);
    } else {
    say(tr(L"Réglages  ·  jeu en pause"), 13, true, 0xF0F3F6, 8, 14, false);
    const float top = 20, row = 11.6f;
    for (int i = 0; i <= kLeave; ++i) {
      const int y = int(top + i * row);
      const bool on = i == selected;
      if (on) box(4, y, 312, int(row) - 1, 0x1E88E5);
      if (i == kLeave) {
        say(tr(L"Retour au choix des jeux"), 10, on, 0xE6EAEE, 8, y + 9, false);
        break;
      }
      if (i == kSave || i == kLoad) {
        say(tr(i == kSave ? L"Sauvegarder l'état" : L"Charger l'état"), 10, on, 0xE6EAEE, 8, y + 9, false);
        say(std::wstring(on ? L"‹  " : L"") + tr(L"Emplacement") + L" " + std::to_wstring(g_slot) + (on ? L"  ›" : L""), 10, on, on ? 0xFFFFFF : 0xAAB4BE, 240, y + 9, true);
        continue;
      }
      const int v = i == kAmiibo ? !look.amiibo.empty() : i == kPad ? pn_window_pad_mapping(overlay_window, 0)
                    : i == kMotion ? pn_window_motion(overlay_window, 0) : get(look, i);
      const std::wstring value = i == kPad ? (v ? tr(L"Personnalisée") : tr(L"Par position"))
                                 : i == kMotion ? (v > 0 ? tr(L"Calibrés") : v == 0 ? tr(L"Non calibrés") : tr(L"Aucun"))
                                 : i != kAmiibo ? tr(kRows[i].values[v])
                                 : v ? std::filesystem::path(look.amiibo).stem().wstring().substr(0, 24) : tr(L"Aucun");
      say(i == kAmiibo ? L"amiibo" : i == kPad ? tr(L"Boutons de la manette") : i == kMotion ? tr(L"Capteurs de mouvement")
          : tr(kRows[i].label), 10, on, 0xE6EAEE, 8, y + 9, false);
      say((on ? L"‹  " : L"") + value + (on ? L"  ›" : L""), 10, on, v > 0 ? (on ? 0xFFFFFF : 0x6EB4F5) : 0xAAB4BE, 240, y + 9, true);
    }
    // what the row does: wrapped at spaces to the screen's width
    const std::wstring about_w =
        selected < kCount ? tr(kRows[selected].about)
        : selected == kAmiibo ? tr(L"Pose un amiibo sur le lecteur de la console : ← → parcourent les fichiers .bin du dossier « amiibo » de l'application.")
        : selected == kPad ? tr(L"Quel bouton de la manette fait chaque bouton de la console, pour tous les jeux. A ou → : les choisir un par un ; ← : revenir aux boutons par position (A à droite, B en bas).")
        : selected == kSave ? tr(L"A : garde la partie telle qu'elle est dans cet emplacement, puis reprend. ← → : changer d'emplacement (10).")
        : selected == kLoad ? tr(L"A : remet la partie gardée dans cet emplacement. Ce qui n'est pas sauvegardé depuis est perdu.")
        : selected == kMotion && motion_tried == -2 ? tr(L"Pas pris : la console bougeait ou n'avait pas l'écran vers le haut. Pose-la à plat sur une table, sans la toucher, puis A.")
        : selected == kMotion && motion_tried == 1 ? tr(L"Calibrés : cette position compte maintenant comme à plat, pour tous les jeux. ← : oublier le calibrage.")
        : selected == kMotion ? tr(L"Le gyroscope de l'appareil sert de celui de la console. Pose l'appareil à plat sur une table, écran vers le haut, sans le toucher, puis A ou → ; ← : oublier le calibrage.")
        : tr(L"Arrête le jeu et revient à la liste des jeux. La partie non sauvegardée est perdue.");
    env->CallVoidMethod(paint, set_size, jfloat(9));
    env->CallVoidMethod(paint, set_bold, jboolean(false));
    std::u16string rest(about_w.begin(), about_w.end());
    for (float y = top + (kLeave + 1) * row + 10; !rest.empty() && y < 226; y += 10.5f) {
      const jstring j = text(rest);
      size_t n = size_t(std::max(1, int(env->CallIntMethod(paint, fit, j, jboolean(true), jfloat(304), nullptr))));
      env->DeleteLocalRef(j);
      if (n < rest.size())
        if (const size_t space = rest.rfind(u' ', n); space != std::u16string::npos && space > 0) n = space;
      const std::u16string line = rest.substr(0, n);
      say(std::wstring(line.begin(), line.end()), 9, false, 0xC8CFD6, 8, y, false);
      rest.erase(0, std::min(rest.size(), n + (n < rest.size() && rest[n] == u' ')));
    }
    say(tr(L"↑ ↓ choisir    ← → / A changer    B / Start reprendre"), 9, false, 0x8C96A0, 160, 235, true);
    }
    AndroidBitmapInfo info{};
    void* bits = nullptr;
    if (AndroidBitmap_getInfo(env, bitmap, &info) == 0 && AndroidBitmap_lockPixels(env, bitmap, &bits) == 0) {
      out.resize(320 * 240 * 4);
      for (int y = 0; y < 240; ++y) std::memcpy(&out[size_t(y) * 320 * 4], static_cast<const uint8_t*>(bits) + size_t(y) * info.stride, 320 * 4);
      AndroidBitmap_unlockPixels(env, bitmap);
    }
  }
  if (env->ExceptionCheck()) env->ExceptionClear();
  env->PopLocalFrame(nullptr);
}

} // namespace

// Start and Select held together, as they come to be: the menu (no F1 on a handheld)
bool overlay_asked(unsigned buttons) {
  static bool held = true; // not at the first call: nothing read yet
  const bool both = (buttons & 0xC) == 0xC; // PN_SELECT | PN_START
  const bool asked = both && !held;
  held = both;
  return asked;
}

int state_key() {
  const int key = g_request ? g_slot * 100 + g_request : 0;
  g_request = 0;
  return key;
}

bool overlay_run(Look& look, const std::function<void(const Look&)>& apply, const std::function<bool(unsigned&)>& frame) {
  if (!overlay_show) return true;
  int selected = 0, learning = -1; // learning: the console's control the gamepad gives now (kPad), -1: none
  bool leave = false, redraw = true;
  unsigned before = ~0u; // buttons held when the menu opened do nothing until let go
  std::vector<uint8_t> picture;
  for (;;) {
    if (redraw) {
      paint(look, selected, learning, picture);
      if (picture.empty()) return true; // no text from the system: no menu
      overlay_show(picture.data());
      redraw = false;
    }
    unsigned buttons = 0;
    if (!frame(buttons)) return true; // the game's window closed: the caller's own business
    // the console's buttons as picanative reads them (A 0, B 1, Start 3, right 4, left 5, up 6, down 7)
    const unsigned now = buttons & ~before;
    before = buttons;
    if (learning >= 0) { // the gamepad read by picanative alone until the control is taken, or the player gives up
      const int got = pn_window_pad_learned(overlay_window);
      if (got != 0) {
        learning = got > 0 && learning + 1 < 14 ? learning + 1 : -1;
        pn_window_pad_learn(overlay_window, learning);
        before = ~0u, redraw = true;
      }
      SDL_Delay(15);
      continue;
    }
    const auto change = [&](int step) {
      if (selected == kAmiibo) { // none, then each dump of the folder; the host puts it on the reader (or lifts it)
        const auto files = amiibo_files();
        const int n = int(files.size()) + 1;
        const auto at = std::find(files.begin(), files.end(), std::filesystem::path(look.amiibo));
        const int next = ((at == files.end() ? 0 : int(at - files.begin()) + 1) + step + n) % n;
        look.amiibo = next ? files[size_t(next) - 1].wstring() : std::wstring();
      } else {
        const int n = kRows[selected].count;
        set(look, selected, (get(look, selected) + step + n) % n);
      }
      apply(look);
    };
    const int slot_before = g_slot;
    if (now & (1u << 6)) selected = (selected + kLeave) % (kLeave + 1);
    if (now & (1u << 7)) selected = (selected + 1) % (kLeave + 1);
    if (selected == kLeave && now & 1u) leave = true;
    else if ((selected == kSave || selected == kLoad) && now & 1u) {
      g_request = selected == kSave ? 5 : 8;
      break;
    } else if ((selected == kSave || selected == kLoad) && now & (1u << 4 | 1u << 5)) g_slot = (g_slot + (now & (1u << 4) ? 0 : 8)) % 10 + 1;
    else if (selected == kPad && overlay_window && now & (1u << 4 | 1u << 0)) {
      learning = 0;
      pn_window_pad_learn(overlay_window, 0);
      redraw = true;
      continue;
    } else if (selected == kPad && overlay_window && now & (1u << 5)) pn_window_pad_mapping(overlay_window, 1);
    else if (selected == kPad) {}
    else if (selected == kMotion && overlay_window && now & (1u << 4 | 1u << 0)) motion_tried = pn_window_motion(overlay_window, 1);
    else if (selected == kMotion && overlay_window && now & (1u << 5)) motion_tried = 0, pn_window_motion(overlay_window, 2);
    else if (selected == kMotion) {}
    else if (selected < kLeave && now & (1u << 5)) change(-1);
    else if (selected < kLeave && now & (1u << 4 | 1u << 0)) change(1);
    if (leave || now & (1u << 1 | 1u << 3)) break;
    if (now && (selected == kSave || selected == kLoad) && overlay_slots) overlay_slots(slot_before, g_slot);
    redraw = now != 0;
    SDL_Delay(15);
  }
  overlay_show(nullptr);
  return !leave;
}

// ---- the console's keyboard: keys drawn on the bottom screen and touched there (no keyboard on a handheld) ----
Touch overlay_touch;
namespace {

// a picture of the bottom screen (320x240) drawn by the system's text and boxes, as paint() above draws the menu
struct Paper {
  JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
  jclass paint_class = nullptr, canvas_class = nullptr;
  jobject paint = nullptr, bitmap = nullptr, canvas = nullptr;
  jmethodID set_color = nullptr, set_size = nullptr, set_bold = nullptr, measure = nullptr, draw_rect = nullptr, draw_text = nullptr;
  bool ok = false;

  Paper() {
    if (!env || env->PushLocalFrame(1024) != 0) {
      env = nullptr;
      return;
    }
    paint_class = env->FindClass("android/graphics/Paint");
    paint = env->NewObject(paint_class, env->GetMethodID(paint_class, "<init>", "(I)V"), jint(1)); // ANTI_ALIAS_FLAG
    const jclass config_class = env->FindClass("android/graphics/Bitmap$Config");
    const jobject config = env->GetStaticObjectField(config_class, env->GetStaticFieldID(config_class, "ARGB_8888", "Landroid/graphics/Bitmap$Config;"));
    const jclass bitmap_class = env->FindClass("android/graphics/Bitmap");
    bitmap = env->CallStaticObjectMethod(bitmap_class, env->GetStaticMethodID(bitmap_class, "createBitmap", "(IILandroid/graphics/Bitmap$Config;)Landroid/graphics/Bitmap;"), jint(320), jint(240), config);
    canvas_class = env->FindClass("android/graphics/Canvas");
    canvas = bitmap ? env->NewObject(canvas_class, env->GetMethodID(canvas_class, "<init>", "(Landroid/graphics/Bitmap;)V"), bitmap) : nullptr;
    if (!paint || !canvas) return;
    set_color = env->GetMethodID(paint_class, "setColor", "(I)V");
    set_size = env->GetMethodID(paint_class, "setTextSize", "(F)V");
    set_bold = env->GetMethodID(paint_class, "setFakeBoldText", "(Z)V");
    measure = env->GetMethodID(paint_class, "measureText", "(Ljava/lang/String;)F");
    draw_rect = env->GetMethodID(canvas_class, "drawRect", "(FFFFLandroid/graphics/Paint;)V");
    draw_text = env->GetMethodID(canvas_class, "drawText", "(Ljava/lang/String;FFLandroid/graphics/Paint;)V");
    ok = true;
  }
  ~Paper() {
    if (!env) return;
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->PopLocalFrame(nullptr);
  }
  void box(int x, int y, int w, int h, uint32_t rgb) {
    env->CallVoidMethod(paint, set_color, jint(0xFF000000u | rgb));
    env->CallVoidMethod(canvas, draw_rect, jfloat(x), jfloat(y), jfloat(x + w), jfloat(y + h), paint);
  }
  jstring text(const std::wstring& w) {
    const std::u16string s(w.begin(), w.end());
    return env->NewString(reinterpret_cast<const jchar*>(s.data()), jsize(s.size()));
  }
  float width(const std::wstring& w, float size) {
    const jstring j = text(w);
    env->CallVoidMethod(paint, set_size, jfloat(size));
    const float wide = env->CallFloatMethod(paint, measure, j);
    env->DeleteLocalRef(j);
    return wide;
  }
  // a line at (x, baseline): from x, or centred on it
  void say(const std::wstring& w, float size, bool bold, uint32_t rgb, float x, float y, bool centred) {
    const jstring j = text(w);
    env->CallVoidMethod(paint, set_size, jfloat(size));
    env->CallVoidMethod(paint, set_bold, jboolean(bold));
    env->CallVoidMethod(paint, set_color, jint(0xFF000000u | rgb));
    if (centred) x -= env->CallFloatMethod(paint, measure, j) / 2;
    env->CallVoidMethod(canvas, draw_text, j, jfloat(x), jfloat(y), paint);
    env->DeleteLocalRef(j);
  }
  void pixels(std::vector<uint8_t>& out) {
    AndroidBitmapInfo info{};
    void* bits = nullptr;
    if (AndroidBitmap_getInfo(env, bitmap, &info) != 0 || AndroidBitmap_lockPixels(env, bitmap, &bits) != 0) return;
    out.resize(320 * 240 * 4);
    for (int y = 0; y < 240; ++y) std::memcpy(&out[size_t(y) * 320 * 4], static_cast<const uint8_t*>(bits) + size_t(y) * info.stride, 320 * 4);
    AndroidBitmap_unlockPixels(env, bitmap);
  }
};

// a key: where it is, and what it does: 0 its character, 1 the other characters, 2 the last character erased,
// 3 and more a button of the keyboard (3: the leftmost)
struct Key { int x, y, w, h; char16_t c; int act; };
// shortcut: the keys of an English keyboard, no accents nor kana; a second page when a game needs them
std::vector<Key> keyboard_keys(const KeyboardAsk& ask, bool shift) {
  static const char16_t* const kLower[4] = {u"1234567890", u"qwertyuiop", u"asdfghjkl-", u"zxcvbnm,.'"};
  static const char16_t* const kUpper[4] = {u"!?@#&()+=/", u"QWERTYUIOP", u"ASDFGHJKL_", u"ZXCVBNM;:\""};
  std::vector<Key> keys;
  const int rows = ask.numbers ? 1 : 4;
  for (int r = 0; r < rows; ++r)
    for (int k = 0; k < 10; ++k) keys.push_back({k * 32, 46 + r * 28, 32, 28, (shift && !ask.numbers ? kUpper : kLower)[r][k], 0});
  const int y = 46 + rows * 28;
  if (!ask.numbers) keys.push_back({0, y, 64, 28, u'⇧', 1}), keys.push_back({64, y, 192, 28, u' ', 0});
  keys.push_back({ask.numbers ? 0 : 256, y, ask.numbers ? 320 : 64, 28, u'⌫', 2});
  const int n = std::max(1, int(ask.labels.size()));
  for (int b = 0; b < n; ++b) keys.push_back({b * 320 / n, 204, 320 / n, 34, 0, 3 + b});
  return keys;
}

void paint_keyboard(const KeyboardAsk& ask, const std::u16string& typed, const std::vector<Key>& keys, bool acceptable, std::vector<uint8_t>& out) {
  Paper p;
  if (!p.ok) return;
  p.box(0, 0, 320, 240, 0x1D2228);
  // what is typed (a password: dots), its end when it is wider than the field; the hint while there is nothing
  p.box(4, 6, 312, 32, 0xF4F6F8);
  std::wstring shown = ask.password ? std::wstring(typed.size(), L'•') : std::wstring(typed.begin(), typed.end());
  std::replace(shown.begin(), shown.end(), L'\n', L' ');
  while (shown.size() > 1 && p.width(shown + L"|", 14) > 300) shown.erase(0, 1);
  if (typed.empty()) p.say(std::wstring(ask.hint.begin(), ask.hint.end()).substr(0, 40), 12, false, 0x8C96A0, 10, 27, false);
  p.say(shown + L"|", 14, false, 0x14181C, 10, 28, false);
  const int n = std::max(1, int(ask.labels.size()));
  for (const Key& k : keys) {
    const bool button = k.act >= 3, right = k.act == 3 + n - 1;
    p.box(k.x + 1, k.y + 1, k.w - 2, k.h - 2, button ? (right ? (acceptable ? 0x1E88E5 : 0x3A4450) : 0x4A5560) : k.act ? 0x4A5560 : 0x2E363E);
    std::wstring label(1, wchar_t(k.c));
    if (button) label = size_t(k.act - 3) < ask.labels.size() ? std::wstring(ask.labels[size_t(k.act - 3)].begin(), ask.labels[size_t(k.act - 3)].end()) : L"OK";
    if (k.act == 0 && k.c == u' ') label.clear();
    p.say(label, button ? 12 : 14, button, 0xF0F3F6, float(k.x) + float(k.w) / 2, float(k.y) + float(k.h) / 2 + 5, true);
  }
  p.pixels(out);
}

} // namespace

bool keyboard_available() { return SDL_GetAndroidJNIEnv() != nullptr; }

bool keyboard_run(const KeyboardAsk& ask, std::u16string& text, int& button, const std::function<bool(unsigned&)>& frame) {
  const int last = std::max(1, int(ask.labels.size())) - 1;
  text = ask.text, button = last;
  if (!overlay_show) return true; // nowhere to draw it: answered as without a keyboard
  // what the right button accepts (KeyboardAsk::valid)
  const auto acceptable = [&] {
    const bool blank = text.find_first_not_of(u" 　") == std::u16string::npos;
    return ask.valid == 1 ? !text.empty() : ask.valid == 2 ? !blank : ask.valid == 3 ? text.empty() || !blank
           : ask.valid == 4 ? text.size() == ask.max_length : true;
  };
  bool shift = false, redraw = true, was_down = true; // a touch or buttons held as it opens do nothing until let go
  unsigned before = ~0u;
  std::vector<uint8_t> picture;
  for (;;) {
    const std::vector<Key> keys = keyboard_keys(ask, shift);
    if (redraw) {
      paint_keyboard(ask, text, keys, acceptable(), picture);
      if (picture.empty()) return true; // no text from the system: no keyboard
      overlay_show(picture.data());
      redraw = false;
    }
    unsigned buttons = 0;
    if (!frame(buttons)) return false; // the game's window closed
    const unsigned now = buttons & ~before;
    before = buttons;
    const Touch touch = overlay_touch;
    const bool pressed = touch.down && !was_down;
    was_down = touch.down;
    int act = -1;
    char16_t c = 0;
    if (pressed)
      for (const Key& k : keys)
        if (touch.x >= k.x && touch.x < k.x + k.w && touch.y >= k.y && touch.y < k.y + k.h) act = k.act, c = k.c;
    if (now & 2u) act = 2;        // B: the last character erased
    if (now & 1u) act = 3 + last; // A: the right button
    if (act == 0 && (!ask.max_length || text.size() < ask.max_length)) text.push_back(c), redraw = true;
    else if (act == 1) shift = !shift, redraw = true;
    else if (act == 2 && !text.empty()) text.pop_back(), redraw = true;
    else if (act >= 3 && (act - 3 != last || acceptable())) {
      button = act - 3;
      break;
    }
    SDL_Delay(15);
  }
  overlay_show(nullptr);
  return true;
}
} // namespace host
#else
namespace host {
bool overlay_asked(unsigned) { return false; }
int state_key() { return 0; }
bool overlay_run(Look&, const std::function<void(const Look&)>&, const std::function<bool(unsigned&)>&) { return true; }
} // namespace host
#endif
#if !defined(__ANDROID__)
namespace host {
// shortcut: no keyboard shown elsewhere (the game gets its text back at once)
bool keyboard_available() { return false; }
bool keyboard_run(const KeyboardAsk& ask, std::u16string& text, int& button, const std::function<bool(unsigned&)>&) {
  text = ask.text, button = int(ask.labels.size()) - 1;
  return true;
}
} // namespace host
#endif
#endif
