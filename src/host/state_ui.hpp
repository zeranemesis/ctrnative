// The save states on the screen: each one's picture (both screens, beside its file), the ten slots to choose from, and
// what a save or a load did, animated over the game (pn_window_set_overlay: in full screen and on Android alike).
#pragma once
#include <array>
#include <atomic>
#include <filesystem>
#include <memory>
#include <string>

struct pn_window; // picanative's window (api.h)

namespace host {

constexpr int kStateSlots = 10;

class StateUi {
public:
  // window null: nothing shown
  explicit StateUi(::pn_window* window);
  ~StateUi();
  // picture: the state's, 400 by 480 at any scale (pn_window_shot's .bmp)
  void saved(int slot, const std::filesystem::path& picture);
  void loading(int slot, const std::filesystem::path& picture); // over the game until loaded() or say()
  void loaded(int slot);
  // the slots, from the one chosen before to this one; each state's file, its picture beside it
  void choose(int from, int slot, const std::array<std::filesystem::path, kStateSlots>& states);
  void say(const std::wstring& text);
  // something is on the screen: pictures to be shown even when the game gives none
  bool active() const { return active_.load(std::memory_order_relaxed); }

  static std::filesystem::path picture_of(std::filesystem::path state) { return state.replace_extension(".bmp"); }

private:
  struct Scene;
  void show(Scene* scene);
  ::pn_window* window_;
  Scene* scene_ = nullptr; // picanative's until the next one is given
  std::atomic<bool> active_{false};
  struct Kept; // the slots' cards, made again only for a state that changed
  std::unique_ptr<Kept> kept_;
};

} // namespace host
