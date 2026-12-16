// The settings over the game (F1): the screens' look and the texture improvements, changed while the game is
// paused, each change applied at once. Windows: a window of its own over the game's,
// drawn by GDI. Android: a picture on the bottom screen.
#pragma once
struct pn_window; // picanative's window (api.h)
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace host {

struct Look {
  int filter = 0;     // pn_window_set_filter: 0 bilinear, 1 nearest, 2 sharp
  int effects = 0;    // PN_EFFECT_*
  int anisotropy = 0; // 0 off, else samples
  int mipmaps = 0;
  int stereo = 0;     // pn_window_set_stereo
  int scale = 1;      // pn_set_resolution_scale, 1 to 8 (with ssaa: 8 at most in all)
  int upscale = 1;    // pn_set_texture_upscale: 1, 2 or 4
  int ssaa = 1;       // 1 or 2: drawn at scale * ssaa, shown at scale (each pixel the average of 2x2)
  int target_fps = 0; // 0: Original (native 30/60 Hz), 60, 120, or 144 FPS
  int interp_mode = 0; // pn_window_set_interp_mode: 0 smooth SLERP, 1 balanced, 2 low-latency
  std::wstring amiibo; // the dump of the amiibo on the console's reader (Windows); empty: none
};

// true when the menu was just asked for: F1 over the game's window (Windows), Start and Select held together
// (Android: buttons, the console's as just read); false elsewhere
bool overlay_asked(unsigned buttons = 0);
// save states: F5 save, F6 and F7 the slot before and after, F8 load (Windows, read after overlay_asked); 0 none.
// Android: the menu's rows, 5 save or 8 load plus 100 times the slot chosen there
int state_key();
// the menu over the game's window until it is closed (F1, Escape); apply at each change; frame between messages
// (the window kept alive, the console's buttons it read), false once the game's window is closed.
// False when the player asked to leave the game (Android: its last row, back to the list of games)
bool overlay_run(Look& look, const std::function<void(const Look&)>& apply, const std::function<bool(unsigned& buttons)>& frame);
#if defined(__ANDROID__)
// Android: the menu is a picture of the bottom screen (320x240, bytes R G B A) the host puts in the game's own
// framebuffer; null puts the game's picture back. Set by main.cpp
extern std::function<void(const uint8_t*)> overlay_show;
// the game's window, for the menu's gamepad row (pn_window_pad_*): set by main.cpp
extern ::pn_window* overlay_window;
// the save states' slots shown, as the menu's rows go from one to the next: set by main.cpp
extern std::function<void(int from, int slot)> overlay_slots;
// the bottom screen's touch as the keyboard's frame last read it (main.cpp), in the screen's pixels
struct Touch { bool down = false; int x = 0, y = 0; };
extern Touch overlay_touch;
#endif

// the console's software keyboard, as a game opens it: what it shows and allows
struct KeyboardAsk {
  std::u16string hint, text;          // the greyed hint, the text it starts with
  std::vector<std::u16string> labels; // its buttons, left to right (1 to 3)
  unsigned max_length = 0;            // 0: no limit
  bool numbers = false, password = false, multiline = false;
  int valid = 0; // what the right button accepts: 0 anything, 1 not empty, 2 not empty nor blank, 3 not blank, 4 full length
};
// true when the keyboard can be shown: over the game's window (Windows), on the bottom screen (Android)
bool keyboard_available();
// the keyboard over the game's window, typed on the PC's keyboard (Android: keys drawn on the bottom screen,
// touched): text, and the button pressed (its index from the left); false once the game's window is closed. frame as
// for overlay_run
bool keyboard_run(const KeyboardAsk& ask, std::u16string& text, int& button, const std::function<bool(unsigned& buttons)>& frame);

} // namespace host
