#include "overlay.hpp"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <algorithm>
#include <cstring>
#include <string>

namespace host {
namespace {

struct Row {
  const wchar_t* label;
  int count;
  const wchar_t* values[8];
  const wchar_t* about;
};
const Row kRows[] = {
  {L"Filtre de l'image", 3, {L"Désactivé", L"Pixels nets", L"Net lissé"},
   L"Comment l'image est agrandie. Pixels nets : sans lissage ; net lissé : pixels nets aux bords adoucis."},
  {L"Anticrénelage (FXAA)", 2, {L"Désactivé", L"Activé"}, L"Adoucit les bords en escalier des objets 3D."},
  {L"Accentuation", 2, {L"Désactivé", L"Activé"}, L"Rend l'image plus nette après l'agrandissement."},
  {L"Couleurs de l'écran 3DS", 2, {L"Désactivé", L"Activé"}, L"Imite les couleurs plus ternes de l'écran de la console."},
  {L"Lignes de balayage", 2, {L"Désactivé", L"Activé"}, L"Assombrit une ligne sur deux, façon écran cathodique."},
  {L"Filtrage anisotrope", 5, {L"Désactivé", L"2×", L"4×", L"8×", L"16×"},
   L"Textures plus nettes vues de biais. Appliqué à la reprise : les textures sont rechargées."},
  {L"Mipmaps", 2, {L"Désactivé", L"Activé"},
   L"Moins de scintillement des textures au loin. Appliqué à la reprise : les textures sont rechargées."},
  {L"3D", 3, {L"Désactivé", L"Anaglyphe", L"Côte à côte"},
   L"L'écran du haut en relief, quand le jeu dessine les deux yeux : lunettes rouge et cyan, ou télévision 3D."},
  {L"Échelle de rendu", 8, {L"1×", L"2×", L"3×", L"4×", L"5×", L"6×", L"7×", L"8×"},
   L"La résolution interne du rendu (1× : les pixels de la console). Appliquée à la reprise, après un court rechargement."},
  {L"Agrandir les textures", 3, {L"Désactivé", L"2×", L"4×"},
   L"Textures et interface agrandies en suivant leurs contours au lieu d'être étirées. Appliqué à la reprise."},
  {L"Suréchantillonnage", 2, {L"Désactivé", L"2×"},
   L"Le rendu fait deux fois plus fin puis réduit : bords des objets 3D lissés. Coûteux pour la carte graphique."},
  {L"Fréquence (FPS)", 5, {L"Original", L"60 FPS", L"90 FPS", L"120 FPS", L"144 FPS"},
   L"Cadence d'affichage : Original (30/60 Hz natif du jeu) ou rendu fluide à 60, 90, 120 ou 144 FPS."},
  {L"Fluidité (haut FPS)", 3, {L"Fluide (SLERP)", L"Équilibré", L"Faible latence"},
   L"Mode des images intermédiaires (jeux sans profil moteur) : Fluide, Équilibré demi-latence, ou Faible latence."},
};
constexpr int kCount = sizeof kRows / sizeof kRows[0];
constexpr int kAniso[5] = {0, 2, 4, 8, 16};
constexpr int kFps[5] = {0, 60, 90, 120, 144};

int get(const Look& l, int row) {
  if (row == 0) return l.filter;
  if (row <= 4) return l.effects >> (row - 1) & 1; // PN_EFFECT_FXAA, SHARPEN, LCD_COLORS, SCANLINES: bits 0-3
  if (row == 5) return int(std::find(kAniso, kAniso + 5, l.anisotropy) - kAniso) % 5;
  if (row == 9) return l.upscale >= 4 ? 2 : l.upscale >= 2 ? 1 : 0;
  if (row == 10) return l.ssaa - 1;
  if (row == 11) return l.target_fps >= 135 ? 4 : l.target_fps >= 105 ? 3 : l.target_fps >= 75 ? 2 : l.target_fps >= 45 ? 1 : 0;
  if (row == 12) return std::clamp(l.interp_mode, 0, 2);
  return row == 6 ? l.mipmaps : row == 7 ? l.stereo : l.scale - 1;
}
void set(Look& l, int row, int v) {
  if (row == 0) l.filter = v;
  else if (row <= 4) l.effects = (l.effects & ~(1 << (row - 1))) | v << (row - 1);
  else if (row == 5) l.anisotropy = kAniso[v];
  else if (row == 6) l.mipmaps = v;
  else if (row == 7) l.stereo = v;
  else if (row == 9) l.upscale = v == 2 ? 4 : v + 1;
  else if (row == 10) l.ssaa = v + 1;
  else if (row == 11) l.target_fps = kFps[std::clamp(v, 0, 4)];
  else if (row == 12) l.interp_mode = v;
  else l.scale = v + 1;
}

struct State {
  Look* look = nullptr;
  const std::function<void(const Look&)>* apply = nullptr;
  int selected = 0;
  bool closed = false;
  float row_top = 0, row_h = 1; // in client pixels, for the mouse
} g;
bool g_f1 = false;     // F1 pressed over the game's window (its messages, seen by a hook as SDL takes them)
HWND g_overlay = nullptr;
LRESULT CALLBACK on_message(int code, WPARAM wp, LPARAM lp) {
  const MSG* m = reinterpret_cast<const MSG*>(lp);
  if (code == HC_ACTION && wp == PM_REMOVE && m->message == WM_KEYDOWN && m->wParam == VK_F1 && !(m->lParam & (1 << 30)) &&
      m->hwnd != g_overlay)
    g_f1 = true;
  return CallNextHookEx(nullptr, code, wp, lp);
}
constexpr COLORREF kKey = RGB(255, 0, 255); // outside the panel: the game, seen as it is

void change(int step) {
  const int n = kRows[g.selected].count;
  set(*g.look, g.selected, (get(*g.look, g.selected) + step + n) % n);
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
  say(title, RGB(240, 243, 246), px + m, py + int(4 * u), px + pw - m, py + int(22 * u), L"Réglages  ·  jeu en pause",
      DT_SINGLELINE | DT_VCENTER);
  g.row_top = py + 23 * u, g.row_h = 12.6f * u;
  for (int i = 0; i < kCount; ++i) {
    const int y = int(g.row_top + i * g.row_h), h = int(g.row_h) - 1;
    const bool on = i == g.selected;
    if (on) box(px + m / 2, y, pw - m, h, RGB(30, 136, 229));
    const int v = get(*g.look, i);
    say(on ? bold : normal, RGB(230, 234, 238), px + m, y, px + pw / 2 + m, y + h, kRows[i].label, DT_SINGLELINE | DT_VCENTER);
    say(on ? bold : normal, v ? (on ? RGB(255, 255, 255) : RGB(110, 180, 245)) : RGB(170, 180, 190), px + pw / 2, y,
        px + pw - m, y + h, (on ? L"‹  " : L"") + std::wstring(kRows[i].values[v]) + (on ? L"  ›" : L""),
        DT_SINGLELINE | DT_VCENTER | DT_CENTER);
  }
  const int about_y = int(g.row_top + kCount * g.row_h + 4 * u);
  say(small, RGB(200, 207, 214), px + m, about_y, px + pw - m, py + ph - int(18 * u), kRows[g.selected].about, DT_WORDBREAK);
  say(small, RGB(140, 150, 160), px + m, py + ph - int(17 * u), px + pw - m, py + ph - int(3 * u),
      L"↑ ↓ choisir    ← → / Entrée changer    F1 / Échap reprendre", DT_SINGLELINE | DT_CENTER | DT_VCENTER);
  BitBlt(out, 0, 0, cw, ch, dc, 0, 0, SRCCOPY);
  for (HFONT f : {title, normal, bold, small}) DeleteObject(f);
  SelectObject(dc, old_bitmap);
  DeleteObject(bitmap);
  DeleteDC(dc);
}

LRESULT CALLBACK proc(HWND w, UINT message, WPARAM wp, LPARAM lp) {
  switch (message) {
  case WM_KEYDOWN:
    if (wp == VK_UP) g.selected = (g.selected + kCount - 1) % kCount;
    if (wp == VK_DOWN) g.selected = (g.selected + 1) % kCount;
    if (wp == VK_LEFT) change(-1);
    if (wp == VK_RIGHT || wp == VK_RETURN || wp == VK_SPACE) change(1);
    if (wp == VK_ESCAPE || wp == VK_F1) g.closed = true;
    InvalidateRect(w, nullptr, FALSE);
    return 0;
  case WM_LBUTTONDOWN: {
    const int i = int((short(HIWORD(lp)) - g.row_top) / g.row_h);
    if (short(HIWORD(lp)) >= g.row_top && i < kCount) {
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

bool overlay_asked() {
  static const HHOOK hook = SetWindowsHookExW(WH_GETMESSAGE, on_message, nullptr, GetCurrentThreadId());
  (void)hook;
  const bool asked = g_f1;
  g_f1 = false;
  return asked;
}

void overlay_run(Look& look, const std::function<void(const Look&)>& apply, const std::function<bool(unsigned&)>& frame) {
  HWND game = game_window();
  if (!game) return;
  static const bool registered = [] {
    WNDCLASSW c{};
    c.lpfnWndProc = proc;
    c.hInstance = GetModuleHandleW(nullptr);
    c.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)) /* IDC_ARROW */;
    c.lpszClassName = L"ctrnative_settings";
    return RegisterClassW(&c) != 0;
  }();
  if (!registered) return;
  g = State{};
  g.look = &look, g.apply = &apply;
  auto place = [&](RECT& r) {
    GetClientRect(game, &r);
    MapWindowPoints(game, nullptr, reinterpret_cast<POINT*>(&r), 2);
  };
  RECT at;
  place(at);
  HWND w = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW, L"ctrnative_settings", L"Réglages", WS_POPUP, at.left, at.top,
                           at.right - at.left, at.bottom - at.top, game, nullptr, GetModuleHandleW(nullptr), nullptr);
  if (!w) return;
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
    if (now & (1u << 6)) g.selected = (g.selected + kCount - 1) % kCount;
    if (now & (1u << 7)) g.selected = (g.selected + 1) % kCount;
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
    std::wstring head = hint.empty() ? L"Clavier" : std::wstring(hint.begin(), hint.end());
    if (kb.ask->max_length) head += L"   (" + std::to_wstring(kb.ask->max_length) + L" caractères au plus)";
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
  HWND panel = CreateWindowExW(WS_EX_TOOLWINDOW, L"ctrnative_keyboard", L"Clavier", WS_POPUP | WS_BORDER, x, y, w, h, game,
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
namespace host {
bool overlay_asked() { return false; }
void overlay_run(Look&, const std::function<void(const Look&)>&, const std::function<bool(unsigned&)>&) {}
// shortcut: no keyboard shown on Android yet (the game gets its text back at once), until a touch keyboard is drawn
bool keyboard_available() { return false; }
bool keyboard_run(const KeyboardAsk& ask, std::u16string& text, int& button, const std::function<bool(unsigned&)>&) {
  text = ask.text, button = int(ask.labels.size()) - 1;
  return true;
}
} // namespace host
#endif
