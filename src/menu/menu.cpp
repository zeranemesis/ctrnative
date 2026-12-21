// ctrnative's menu: the games of a few folders shown as the console's HOME menu shows them (the icons
// on the bottom screen, the chosen game on the top one), the host's settings, and a game launched
// through tools/ctrn.py, the menu coming back when the game closes.
//   ctrnative_menu [--list] [--at X,Y]
// --list prints the games found and stops; --at places the window (a test off the screen).
// Settings: %LOCALAPPDATA%\ctrnative\menu.json (scale, layout, the ROM folders, 3dsrecomp).
// Android (the AYN Thor): the same menu, in the app itself (ctrn_menu, called by the host's android.cpp). The games
// are the folders of the app's own that hold a rom.3ds, the text is drawn by the system (android.graphics, through
// JNI) as GDI draws it on Windows, and the game chosen is run by the app. A game without its module is prepared on the
// device itself, as on the PC (tools/ctrn.py, with the Python, 3dsrecomp and clang the APK carries: prepare_script).
// shortcut: no codes page on Android (the codes are applied by tools/ctrn.py, which does not run there);
// to add when the host applies them itself.
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <tlhelp32.h>
#include <wincodec.h>
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")
#undef small // rpcndr.h (through wincodec.h) makes it a macro
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#else
#include <SDL3/SDL.h>
#include <android/bitmap.h>
#include <android/native_window.h>
#include <jni.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cwchar>
#define _fseeki64 fseeko
// host/android.cpp: the second display's window (a reference to release; null: none) and its touch (where, of it)
ANativeWindow* ctrn_lower_window();
bool ctrn_lower_touch(float& u, float& v, unsigned& presses, float& press_u, float& press_v); // presses: counted
#endif
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <memory>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include "../tr.hpp"

namespace fs = std::filesystem;

#if defined(_WIN32)
static std::wstring widen(const std::string& s) {
  std::wstring w(MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), int(w.size()));
  return w;
}
static std::string narrow(const std::wstring& w) {
  std::string s(WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), int(s.size()), nullptr, nullptr);
  return s;
}
static fs::path cache_dir() {
  const wchar_t* base = _wgetenv(L"LOCALAPPDATA");
  return (base ? fs::path(base) : fs::temp_directory_path()) / "ctrnative";
}
// a game's last launch, its whole output: what a bug report attaches. The launch before is kept beside it
// (.previous.log), and a preparation in the background writes its own, over neither
static std::wstring run_log_name(uint64_t title_id, bool preparation = false) {
  wchar_t name[60];
  swprintf(name, 60, L"logs\\%016llX%ls.log", static_cast<unsigned long long>(title_id), preparation ? L".preparation" : L"");
  return name;
}
#else
static std::wstring widen(const std::string& s) { // UTF-8 to code points
  std::wstring w;
  for (size_t i = 0; i < s.size();) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    const int n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
    uint32_t v = n == 1 ? c : c & (0xFFu >> (n + 1));
    for (int k = 1; k < n && i + k < s.size(); ++k) v = v << 6 | (static_cast<unsigned char>(s[i + k]) & 0x3F);
    w += static_cast<wchar_t>(v), i += n;
  }
  return w;
}
static std::string narrow(const std::wstring& w) {
  std::string s;
  for (const wchar_t c : w) {
    const uint32_t v = static_cast<uint32_t>(c);
    if (v < 0x80) s += char(v);
    else if (v < 0x800) s += char(0xC0 | v >> 6), s += char(0x80 | (v & 0x3F));
    else if (v < 0x10000) s += char(0xE0 | v >> 12), s += char(0x80 | (v >> 6 & 0x3F)), s += char(0x80 | (v & 0x3F));
    else s += char(0xF0 | v >> 18), s += char(0x80 | (v >> 12 & 0x3F)), s += char(0x80 | (v >> 6 & 0x3F)), s += char(0x80 | (v & 0x3F));
  }
  return s;
}
static fs::path g_base; // the app's own folder: the games, menu.json
static fs::path cache_dir() { return g_base; }
#endif

// ---- the games: what their ROM's SMDH (the ExeFS's "icon") says ----
struct Game {
  fs::path rom;
  std::string name; // Android: its folder in the app's own, and its module's name (lib<name>_aot.so)
  uint64_t title_id = 0;
  std::wstring title, description, publisher;
  std::wstring title_en; // the SMDH's long English title: the name GameBanana knows it by (the mods)
  std::vector<uint32_t> icon; // 48x48 ARGB, empty when the ROM has none (or is encrypted)
  bool encrypted = false, ready = false;
  bool warm = true;   // PC: its GPU pipelines compiled ahead for this host (ctrn.py's shaders.warmed)
  bool tried = false; // PC: prepared in the background once since the menu opened (a failure is not tried again)
  SDL_Texture* texture = nullptr;
};

static uint32_t le32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | uint32_t(p[3]) << 24; }
static bool read_at(FILE* f, uint64_t offset, void* out, size_t size) {
  return _fseeki64(f, int64_t(offset), SEEK_SET) == 0 && fread(out, 1, size, f) == size;
}
static std::wstring utf16(const uint8_t* p, size_t chars) {
  std::wstring s;
  for (size_t i = 0; i < chars && (p[2 * i] | p[2 * i + 1]); ++i) s += wchar_t(p[2 * i] | p[2 * i + 1] << 8);
  return s;
}
// the large icon: 48x48 RGB565 in 8x8 tiles, row by row, each tile's pixels in Z order
static std::vector<uint32_t> untile(const uint8_t* p) {
  std::vector<uint32_t> out(48 * 48);
  for (int i = 0; i < 48 * 48; ++i) {
    const int tile = i / 64, in = i % 64;
    const int x = tile % 6 * 8 + ((in & 1) | (in >> 1 & 2) | (in >> 2 & 4));
    const int y = tile / 6 * 8 + ((in >> 1 & 1) | (in >> 2 & 2) | (in >> 3 & 4));
    const uint32_t c = p[2 * i] | p[2 * i + 1] << 8;
    out[y * 48 + x] = 0xFF000000u | ((c >> 11) * 255 / 31) << 16 | ((c >> 5 & 63) * 255 / 63) << 8 | (c & 31) * 255 / 31;
  }
  return out;
}

// false when the file is not a 3DS ROM (.3ds/.cci: NCSD, or a lone NCCH)
static bool load_game(const fs::path& rom, Game& g) {
  g.rom = rom;
  g.title = rom.stem().wstring();
#if defined(_WIN32)
  FILE* f = _wfopen(rom.c_str(), L"rb");
#else
  FILE* f = std::fopen(rom.c_str(), "rb");
#endif
  if (!f) return false;
  uint8_t h[0x200];
  uint64_t ncch = 0;
  bool ok = read_at(f, 0, h, sizeof h);
  if (ok && !std::memcmp(h + 0x100, "NCSD", 4)) ok = read_at(f, ncch = uint64_t(le32(h + 0x120)) * 0x200, h, sizeof h);
  if (!ok || std::memcmp(h + 0x100, "NCCH", 4)) return std::fclose(f), false;
  g.title_id = le32(h + 0x108) | uint64_t(le32(h + 0x10C)) << 32;
  const uint64_t exefs = ncch + uint64_t(le32(h + 0x1A0)) * 0x200;
  uint8_t table[0x200];
  // decrypted: the NoCrypto flag, or an ExeFS that reads in clear (some tools decrypt and leave the flag)
  g.encrypted = !(h[0x18F] & 4) && !(read_at(f, exefs, table, sizeof table) && !std::memcmp(table, ".code\0\0\0", 8));
  if (!g.encrypted && le32(h + 0x1A4) && read_at(f, exefs, table, sizeof table))
    for (int i = 0; i < 10; ++i) {
      std::vector<uint8_t> smdh(0x36C0);
      if (std::memcmp(table + i * 16, "icon\0\0\0\0", 8) || le32(table + i * 16 + 12) < smdh.size() ||
          !read_at(f, exefs + 0x200 + le32(table + i * 16 + 8), smdh.data(), smdh.size()) ||
          std::memcmp(smdh.data(), "SMDH", 4))
        continue;
      // titles by language (0 Japanese, 1 English, 2 French...): the menu's, else English, else the first given
      for (int lang : {int(kCfgLanguage[tr_lang()]), 1, 0, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11}) {
        const uint8_t* t = smdh.data() + 8 + lang * 0x200;
        if (utf16(t, 0x40).empty()) continue;
        g.title = utf16(t, 0x40), g.description = utf16(t + 0x80, 0x80), g.publisher = utf16(t + 0x180, 0x40);
        break;
      }
      // the long English title (« Paper Mario: Sticker Star », where the short one says « PAPER MARIO »), on one line
      g.title_en = utf16(smdh.data() + 8 + 0x200 + 0x80, 0x80);
      std::replace(g.title_en.begin(), g.title_en.end(), L'\n', L' ');
      if (g.title_en.empty()) g.title_en = utf16(smdh.data() + 8 + 0x200, 0x40);
      g.icon = untile(smdh.data() + 0x24C0);
    }
  std::fclose(f);
  return true;
}

#if defined(_WIN32)
// shortcut: "ready" = a module was built for this title ID (any version of the ROM), not ctrn.py's digest
// the folder of the title's newest module (empty: none built)
static fs::path game_dir(uint64_t title_id) {
  wchar_t prefix[24];
  swprintf(prefix, 24, L"%016llX-", static_cast<unsigned long long>(title_id));
  std::error_code e;
  fs::path newest;
  fs::file_time_type at{};
  for (const auto& d : fs::directory_iterator(cache_dir() / "games", e))
    if (d.path().filename().wstring().starts_with(prefix) && fs::is_regular_file(d.path() / "module.dll", e))
      if (const auto t = fs::last_write_time(d.path() / "module.dll", e); newest.empty() || t > at) newest = d.path(), at = t;
  return newest;
}
static bool is_ready(uint64_t title_id) { return !game_dir(title_id).empty(); }
// its pipelines compiled ahead since its shaders and this host's engine last changed (what ctrn.py's stamp says)
static bool is_warm(uint64_t title_id) {
  const fs::path game = game_dir(title_id), engine = fs::path(SDL_GetBasePath()) / "picanative_engine.dll";
  std::error_code e;
  if (game.empty() || !fs::is_regular_file(game / "shaders.pnvs", e)) return true; // nothing to compile
  const auto warmed = fs::last_write_time(game / "shaders.warmed", e);
  if (e) return false;
  return warmed >= fs::last_write_time(game / "shaders.pnvs", e) && (!fs::is_regular_file(engine, e) || warmed >= fs::last_write_time(engine, e));
}

static std::vector<Game> find_games(const std::wstring& folders) {
  std::vector<Game> games;
  std::wstringstream list(folders);
  for (std::wstring folder; std::getline(list, folder, L';');) {
    std::error_code e;
    for (const auto& entry : fs::directory_iterator(folder, e)) {
      std::wstring ext = entry.path().extension().wstring();
      for (auto& c : ext) c = towlower(c);
      Game g;
      if ((ext != L".3ds" && ext != L".cci") || !load_game(entry.path(), g)) continue;
      // the same game in two folders: the first one found
      if (std::any_of(games.begin(), games.end(), [&](const Game& o) { return o.title_id == g.title_id; })) continue;
      g.ready = is_ready(g.title_id), g.warm = g.ready && is_warm(g.title_id);
      games.push_back(std::move(g));
    }
  }
  std::sort(games.begin(), games.end(), [](const Game& a, const Game& b) { return _wcsicmp(a.title.c_str(), b.title.c_str()) < 0; });
  return games;
}
#else
// the folder of the app's libraries (the games' modules): where libmain.so was loaded from
static fs::path library_dir() {
  std::ifstream maps("/proc/self/maps");
  for (std::string line; std::getline(maps, line);)
    if (const size_t at = line.find('/'); at != std::string::npos && line.ends_with("/libmain.so")) return fs::path(line.substr(at)).parent_path();
  return {};
}
// a game's module made on the device, as the PC makes it: tools/ctrn.py --build-only with the APK's Python, 3dsrecomp,
// clang and lld (executables among its libraries, the only place an app may start one from; the rest in
// libpreparation.so, a tar.gz unpacked once per version of the app: android/paquet_preparation.py). Then the game's
// files beside its ROM, as android/aligner_jeux.py puts them from the PC
// learn: why the game stopped last (apprendre.txt: an address not translated, a module it unpacked), learnt first
static std::string prepare_script(const Game& g, const std::string& learn = {}) {
  const char* internal = SDL_GetAndroidInternalStoragePath();
  return "L='" + library_dir().string() + "' I='" + std::string(internal ? internal : "") + "' G='" + g.rom.parent_path().string() +
         "' B='" + g_base.string() + "' N='" + g.name + "' A='" + learn + "'\n" R"SH(set -e -o pipefail
umask 007 # the files readable by adb too (their group), as those it pushed
P=$I/prep X=$I/prep/tx/usr
S=$(stat -c '%s %Y' $L/libpreparation.so)
if [ "$(cat $P/stamp 2>/dev/null)" != "$S" ]; then
  echo "[prep] the tools unpacked (once per version of the app)"
  rm -rf $P; mkdir -p $P/tmp $P/bin; tar xzf $L/libpreparation.so -C $P
  # started through links: lld chooses what it links as by its name; Python finds its home beside it
  mkdir -p $P/py/bin; ln -s $L/liblld.so $P/bin/ld.lld; ln -s $L/libpython.so $P/py/bin/python3
  echo "$S" > $P/stamp
fi
export LD_LIBRARY_PATH=$P/py/lib:$X/lib PYTHONHOME=$P/py HOME=$P TMPDIR=$P/tmp CTRN_PN_SHADERS=$L/libpn_shaders.so
export CTRN_CC_FLAGS="--target=aarch64-linux-android29 -resource-dir $X/lib/clang/21 --sysroot=$P/tx -O1"
D=$I/jeux/games/$($P/py/bin/python3 -c "import sys; sys.path.insert(0, sys.argv[2]); from ctrn import game_identity; t, d = game_identity(sys.argv[1]); print(f'{t:016X}-{d[:12]}')" "$G/rom.3ds" $P/tools)
mkdir -p $D # a game whose module came from the PC: prepared here from the start, with what it learns
# the modules the game unpacks itself, known already (the PC's, put beside the game by android/aligner_jeux.py, or
# saved here by the host): translated with the others from the start, not learnt one stop at a time
for f in $G/modules/*.cro; do
  [ -f "$f" ] && [ ! -f $D/modules/${f##*/} ] && { mkdir -p $D/modules; cp $f $D/modules/; rm -f $D/module.so; }
done; : # (the last file's test false: no stop under set -e)
if [ -n "$A" ]; then # as the PC's launcher does when the game stops there (tools/ctrn.py): learnt, then rebuilt
  case "$A" in
  "no recompiled code at "*)
    H=$(echo ${A##* } | tr a-f A-F)
    # a hint already: a fault only once a module was built with it (a preparation stopped before: built now)
    if grep -q "^$H\$" $D/hints.txt 2>/dev/null; then
      if [ $D/module.so -nt $D/hints.txt ]; then echo "[prep] $H is a hint already and still not translated: 3dsrecomp needs a fix"; exit 1; fi
      echo "[prep] $H is a hint already, its module not built yet (a preparation stopped): rebuilding"
    else
      $P/py/bin/python3 -c "import struct, sys; sys.path.insert(0, sys.argv[2]); from ctrn import read_code; e, _ = read_code(sys.argv[1]); s, p = struct.unpack_from('<II', e, 0x10); a = int(sys.argv[3], 16); sys.exit(0 if s <= a < s + p * 0x1000 else 3)" "$G/rom.3ds" $P/tools $H \
        || { echo "[prep] $H is outside the game's code (a loaded module, data): no hint for it"; exit 1; }
      echo "[prep] $H was not translated: added to the hints, rebuilding"
      echo $H >> $D/hints.txt
    fi;;
  "module "*)
    C=${A#module }; C=${C% saved for translation}
    if [ -f $D/modules/$C.cro ] && [ $D/module.so -nt $D/modules/$C.cro ]; then echo "[prep] module $C translated already and still without code"; exit 1; fi
    echo "[prep] module $C: translating it with the others, rebuilding"
    mkdir -p $D/modules; cp $G/modules/$C.cro $D/modules/;;
  esac
  rm -f $D/module.so # ctrn.py builds again a module that is not there (only the files that changed are compiled)
fi
export CTRN_LINK_FLAGS="--ld-path=$P/bin/ld.lld -nostdlib $X/lib/crtbegin_so.o $X/lib/clang/21/lib/linux/libclang_rt.builtins-aarch64-android.a /system/lib64/libc.so /system/lib64/libm.so /system/lib64/libdl.so $X/lib/crtend_so.o"
$P/py/bin/python3 -u $P/tools/ctrn.py "$G/rom.3ds" --build-only --cache $I/jeux --3dsrecomp $L/lib3dsrecomp.so --compiler $L/libclang.so --host $P/sans-hote 2>&1 | tee $P/derniere.txt
M=$(tail -n 1 $P/derniere.txt); D=${M%/*}
$P/py/bin/python3 -c "import sys; sys.path.insert(0, sys.argv[3]); from ctrn import read_code; e, c = read_code(sys.argv[1]); open(sys.argv[2] + '/exh.bin.part', 'wb').write(e); open(sys.argv[2] + '/code.bin.part', 'wb').write(c)" "$G/rom.3ds" "$G" $P/tools
# each file put in place by a rename: one pushed by adb (another owner's) cannot be written over, only replaced
mv $G/exh.bin.part $G/exh.bin; mv $G/code.bin.part $G/code.bin
for f in game.env shaders.pnvs; do [ ! -f $D/$f ] || { cp $D/$f $G/$f.part; mv $G/$f.part $G/$f; }; done
# the game's known pipeline recipes (android/paquet_recettes.py: librecettes.so, a tar of <title id>.pnpl.xz), when
# none came from a PC: all compiled before its first picture, not met one stop at a time as it is played
T=${D##*/}; T=${T%%-*}
if [ ! -f $G/pipelines.pnpl ] && tar xf $L/librecettes.so -C $P/tmp $T.pnpl.xz 2>/dev/null; then
  $P/py/bin/python3 -c "import lzma, sys; open(sys.argv[2], 'wb').write(lzma.open(sys.argv[1]).read())" $P/tmp/$T.pnpl.xz $G/pipelines.pnpl.part
  mv $G/pipelines.pnpl.part $G/pipelines.pnpl; rm -f $P/tmp/$T.pnpl.xz
  echo "[prep] its known GPU pipelines put beside it: compiled at its first start"
fi
[ -f $B/shared_font_stand_in.bin ] || $P/py/bin/python3 $P/tools/shared_font.py $B/shared_font_stand_in.bin
[ "$G" = "$B" ] || [ -f $G/env.txt ] || printf 'CTRN_SHARED_FONT=%s/shared_font_stand_in.bin\nCTRN_GPU_THREAD=1\n' "$B" > $G/env.txt
cp $M $G/lib${N}_aot.so.part && mv $G/lib${N}_aot.so.part $G/lib${N}_aot.so
echo "[prep] ready: $G/lib${N}_aot.so"
)SH";
}
// the app's folder itself (Super Mario 3D Land, as the app was first made) and each folder in it, with a rom.3ds
static std::vector<Game> find_games(const std::wstring&) {
  std::vector<Game> games;
  std::error_code e;
  const fs::path libraries = library_dir();
  const auto add = [&](const fs::path& folder, const std::string& name) {
    Game g;
    if (!load_game(folder / "rom.3ds", g)) return;
    g.name = name;
    if (g.title == L"rom") g.title = widen(name); // no title in the ROM
    // its module: among the app's libraries (the development APK), or beside its files (the published one carries none)
    g.ready = fs::is_regular_file(libraries / ("lib" + name + "_aot.so"), e) || fs::is_regular_file(folder / ("lib" + name + "_aot.so"), e);
    games.push_back(std::move(g));
  };
  add(g_base, "sm3dl");
  for (const auto& entry : fs::directory_iterator(g_base, e))
    if (entry.is_directory(e)) add(entry.path(), entry.path().filename().string());
  std::sort(games.begin(), games.end(), [](const Game& a, const Game& b) { return wcscasecmp(a.title.c_str(), b.title.c_str()) < 0; });
  return games;
}
#endif

// ---- the settings, kept in menu.json ----
// each setting: an index into its values, 0 the game as it is (the console's look) except the layout's
enum { LANG, SCALE, LAYOUT, SHARPEN, LCD, SCANLINES, ANISOTROPY, STEREO, PACK,
       SMALL_PLACE, SMALL_ALIGN, SMALL_SIZE, SWAP, UPSCALE, SSAA, FPS, kChoices };
struct Choice {
  const char* key;                     // in menu.json
  const wchar_t* label;
  std::vector<const char*> names;      // in menu.json and in the variable passed to the game
  std::vector<const wchar_t*> values;  // shown
  const wchar_t* about;
};
static const Choice kChoices_[kChoices] = {
  {"language", L"Langue", {"auto", "fr", "en", "es", "de", "it", "ja", "zh", "zh-tw", "ko", "nl", "pt", "ru"},
#if defined(_WIN32)
   {L"Auto (Windows)",
#else
   {L"Auto (Android)",
#endif
    L"Français", L"English", L"Español", L"Deutsch", L"Italiano", L"日本語", L"简体中文", L"繁體中文",
    L"한국어", L"Nederlands", L"Português", L"Русский"},
#if defined(_WIN32)
   L"La langue de ce menu, des réglages en jeu et des jeux eux-mêmes (ceux qui l'ont). Automatique : celle de Windows."},
#else
   L"La langue de ce menu, des réglages en jeu et des jeux eux-mêmes (ceux qui l'ont). Automatique : celle d'Android."},
#endif
  {"scale", L"Échelle de rendu", {"1", "2", "3", "4", "5", "6", "7", "8"},
   {L"1× (défaut)", L"2×", L"3×", L"4×", L"5×", L"6×", L"7×", L"8×"},
   L"La résolution interne du rendu, en multiple de celle de la console. 1× donne les pixels d'origine (défaut)."},
  {"layout", L"Disposition", {"auto", "stacked", "side", "large", "top", "custom"},
   {L"Automatique", L"Console", L"Côte à côte", L"Grand haut", L"Haut seul", L"Personnalisée"},
   L"Comment les deux écrans se partagent la fenêtre (F10 en jeu). « Automatique » (défaut) : l'un au-dessus de "
   L"l'autre ou côte à côte selon la forme de la fenêtre, celle qui les montre le plus grand. « Console » : l'un au-dessus de l'autre. "
   L"« Personnalisée » : les quatre réglages du petit écran plus bas, ou les écrans placés à la souris (X). "
   L"En jeu, F9 : placer les écrans à la souris dans la fenêtre (glisser, molette pour la taille) ; le choix est gardé."},
  {"sharpen", L"Accentuation", {"off", "on"}, {L"Désactivé", L"Activé"},
   L"Rend l'image plus nette après l'agrandissement."},
  {"lcd", L"Couleurs de l'écran 3DS", {"off", "on"}, {L"Désactivé", L"Activé"},
   L"Imite les couleurs plus ternes de l'écran LCD de la console."},
  {"scanlines", L"Lignes de balayage", {"off", "on"}, {L"Désactivé", L"Activé"},
   L"Assombrit une ligne sur deux, façon écran cathodique."},
  {"anisotropy", L"Filtrage anisotrope", {"0", "2", "4", "8", "16"}, {L"Désactivé", L"2×", L"4×", L"8×", L"16×"},
   L"Des textures plus nettes quand on les voit de biais (sols, routes)."},
  {"stereo", L"3D", {"off", "anaglyph", "sbs"}, {L"Désactivé", L"Anaglyphe", L"Côte à côte"},
   L"L'écran du haut en relief, quand le jeu dessine les deux yeux. Anaglyphe : lunettes rouge et cyan ; "
   L"côte à côte : pour une télévision 3D ou un casque."},
  {"texture_pack", L"Pack de textures", {"off", "on"}, {L"Désactivé", L"Activé"},
   L"Remplace les textures du jeu par celles du dossier %LOCALAPPDATA%\\ctrnative\\textures\\<id du jeu> "
   L"(fichiers .tga nommés par leur contenu)."},
  // the layout « Personnalisée »: the large screen (the top one, unless swapped) and the small one against it
  {"small_place", L"Petit écran : position", {"right", "below", "left", "above"}, {L"À droite", L"Dessous", L"À gauche", L"Dessus"},
   L"Disposition personnalisée : de quel côté du grand écran se place le petit."},
  {"small_align", L"Petit écran : alignement", {"end", "center", "start"}, {L"Bas / droite", L"Centré", L"Haut / gauche"},
   L"Disposition personnalisée : le petit écran calé en bas (ou à droite), au centre, ou en haut (ou à gauche) du grand."},
  {"small_size", L"Petit écran : taille", {"50", "25", "33", "75", "100"}, {L"50 %", L"25 %", L"33 %", L"75 %", L"100 %"},
   L"Disposition personnalisée : la taille du petit écran, en part de sa taille d'origine."},
  {"swap", L"Inverser les écrans", {"off", "on"}, {L"Désactivé", L"Activé"},
   L"Disposition personnalisée : l'écran du bas en grand et celui du haut en petit, pour les jeux qui se jouent au tactile."},
  // as the in-game menu (F1) has them, its words too
  {"texture_upscale", L"Agrandir les textures", {"1", "2", "4"}, {L"Désactivé", L"2×", L"4×"},
   L"Textures et interface agrandies en suivant leurs contours au lieu d'être étirées."},
  {"ssaa", L"Suréchantillonnage", {"1", "2"}, {L"Désactivé", L"2×"},
   L"Le rendu fait deux fois plus fin puis réduit : bords des objets 3D lissés. Coûteux pour la carte graphique."},
  {"fps", L"Fréquence (FPS)", {"original", "60", "90", "120", "144"}, {L"Original", L"60 FPS", L"90 FPS", L"120 FPS", L"144 FPS"},
   L"Cadence d'affichage : Original (30/60 Hz natif du jeu) ou rendu fluide à 60, 90, 120 ou 144 FPS."},
};
// the settings page's rows, in this order: the custom layout's four only when it is chosen
static std::vector<int> shown_choices(const int* choice) {
  std::vector<int> rows{LANG, SCALE, SSAA, UPSCALE, FPS, LAYOUT};
  if (std::string(kChoices_[LAYOUT].names[choice[LAYOUT]]) == "custom") rows.insert(rows.end(), {SMALL_PLACE, SMALL_ALIGN, SMALL_SIZE, SWAP});
  rows.insert(rows.end(), {SHARPEN, LCD, SCANLINES, ANISOTROPY, PACK, STEREO});
  return rows;
}
struct Settings {
  int choice[kChoices] = {}; // all 0: the game as it is
#if !defined(_WIN32)
  Settings() { choice[SCALE] = 2, choice[LAYOUT] = 3; } // the AYN Thor's own: 3x, the top screen large
#endif
  std::wstring roms; // the folders, ; between them. Not set: the « jeux » folder beside the menu (the release's)
  std::wstring amiibo; // where the in-game F1 dialog opens to put an amiibo on the reader. Not set: « amiibo » beside the menu
  std::wstring recomp; // 3dsrecomp's executable, empty: CTRN_3DSRECOMP or found beside the repository
  std::string seen;     // the menu's version when it last opened: another one, its news shown once
  // the layout « Personnalisée » placed with the mouse: each screen's x, y, width, height in the console's pixels
  // (not placed: the four settings of the small screen say)
  bool placed = false;
  float top[4] = {0, 0, 400, 240}, bottom[4] = {400, 120, 160, 120};
};
static fs::path settings_path() { return cache_dir() / "menu.json"; }

// the value of "key" in a flat JSON object: a string's text (\\ and \" undone) or a number's digits
static std::string json_value(const std::string& text, const std::string& key) {
  size_t at = text.find("\"" + key + "\"");
  if (at == std::string::npos || (at = text.find(':', at)) == std::string::npos) return {};
  at = text.find_first_not_of(" \t\r\n", at + 1);
  if (at == std::string::npos) return {};
  std::string out;
  if (text[at] != '"') {
    while (at < text.size() && std::strchr("-0123456789", text[at])) out += text[at++];
    return out;
  }
  for (++at; at < text.size() && text[at] != '"'; ++at) out += text[at] == '\\' && at + 1 < text.size() ? text[++at] : text[at];
  return out;
}
static std::string json_string(const std::wstring& s) {
  std::string out = "\"";
  for (char c : narrow(s)) out += c == '\\' || c == '"' ? std::string("\\") + c : std::string(1, c);
  return out + "\"";
}
static Settings load_settings() {
  Settings s;
  std::ifstream f(settings_path(), std::ios::binary);
  const std::string text((std::istreambuf_iterator<char>(f)), {});
  for (int c = 0; c < kChoices; ++c) {
    const std::string v = json_value(text, kChoices_[c].key);
    for (size_t i = 0; i < kChoices_[c].names.size(); ++i)
      if (v == kChoices_[c].names[i]) s.choice[c] = int(i);
  }
  if (const std::string v = json_value(text, "roms"); !v.empty()) s.roms = widen(v);
#if defined(_WIN32)
  if (s.roms.empty()) s.roms = (fs::path(SDL_GetBasePath()) / "jeux").wstring();
  s.amiibo = widen(json_value(text, "amiibo"));
  if (s.amiibo.empty()) s.amiibo = (fs::path(SDL_GetBasePath()) / "amiibo").wstring();
#endif
  s.recomp = widen(json_value(text, "3dsrecomp"));
  s.seen = json_value(text, "version");
  s.placed = std::sscanf(json_value(text, "layout_top").c_str(), "%f,%f,%f,%f", &s.top[0], &s.top[1], &s.top[2], &s.top[3]) == 4 &&
             std::sscanf(json_value(text, "layout_bottom").c_str(), "%f,%f,%f,%f", &s.bottom[0], &s.bottom[1], &s.bottom[2], &s.bottom[3]) == 4;
  return s;
}
static void save_settings(const Settings& s) {
  std::error_code e;
  fs::create_directories(cache_dir(), e);
  std::ofstream f(settings_path(), std::ios::binary);
  f << "{\n";
  for (int c = 0; c < kChoices; ++c) f << "  \"" << kChoices_[c].key << "\": \"" << kChoices_[c].names[s.choice[c]] << "\",\n";
  char at[2][96] = {};
  std::snprintf(at[0], sizeof at[0], "%g,%g,%g,%g", s.top[0], s.top[1], s.top[2], s.top[3]);
  std::snprintf(at[1], sizeof at[1], "%g,%g,%g,%g", s.bottom[0], s.bottom[1], s.bottom[2], s.bottom[3]);
  if (s.placed) f << "  \"layout_top\": \"" << at[0] << "\",\n  \"layout_bottom\": \"" << at[1] << "\",\n";
  if (!s.seen.empty()) f << "  \"version\": \"" << s.seen << "\",\n";
#if defined(_WIN32)
  // the default (« jeux » beside this menu) is not written: a menu moved or run from elsewhere looks beside itself
  const bool beside = s.roms == (fs::path(SDL_GetBasePath()) / "jeux").wstring();
  if (s.amiibo != (fs::path(SDL_GetBasePath()) / "amiibo").wstring()) f << "  \"amiibo\": " << json_string(s.amiibo) << ",\n";
#else
  const bool beside = false;
#endif
  f << "  \"roms\": " << json_string(beside ? std::wstring() : s.roms) << ",\n  \"3dsrecomp\": " << json_string(s.recomp) << "\n}\n";
}
// the layout the player chose in the game's window (F9: placed with the mouse; F10), written by the host where
// CTRN_LAYOUT_SAVE says: taken into the settings and saved, the file gone
// the language the menu shows and passes on (to the game, tools/mods.py, ctrn.py's dialogs): the setting's, or the
// system's when automatic
static void apply_language(const Settings& s) {
  tr_lang() = s.choice[LANG] ? s.choice[LANG] - 1 : tr_system();
#if defined(_WIN32)
  SetEnvironmentVariableA("CTRN_LANG", kLangCodes[tr_lang()]);
#endif
}
#if defined(_WIN32) && defined(CTRN_VERSION)
static const char* const kVersion = CTRN_VERSION; // a published build: it offers the newer releases (tools/release/maj.ps1)
#else
static const char* const kVersion = nullptr;
#endif
// a release's news, nouveautes/<language>.txt of its folder (UTF-8): in the menu's language, else English, else French
static std::wstring read_news(const fs::path& folder) {
  for (const char* code : {kLangCodes[tr_lang()], "en", "fr"}) {
    std::ifstream f(folder / "nouveautes" / (std::string(code) + ".txt"), std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(f)), {});
    if (text.rfind("\xEF\xBB\xBF", 0) == 0) text.erase(0, 3);
    text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
    while (!text.empty() && text.back() == '\n') text.pop_back();
    if (!text.empty()) return widen(text);
  }
  return {};
}
static fs::path chosen_layout_path() { return cache_dir() / "disposition.txt"; }
static void take_chosen_layout(Settings& s) {
  std::ifstream f(chosen_layout_path());
  std::string name, top, bottom;
  if (!(f >> name)) return;
  f >> top >> bottom;
  f.close();
  std::error_code e;
  fs::remove(chosen_layout_path(), e);
  for (size_t i = 0; i < kChoices_[LAYOUT].names.size(); ++i)
    if (name == kChoices_[LAYOUT].names[i]) s.choice[LAYOUT] = int(i);
  float t[4], b[4];
  if (name == "custom" && std::sscanf(top.c_str(), "%f,%f,%f,%f", &t[0], &t[1], &t[2], &t[3]) == 4 &&
      std::sscanf(bottom.c_str(), "%f,%f,%f,%f", &b[0], &b[1], &b[2], &b[3]) == 4) {
    s.placed = true;
    for (int k = 0; k < 4; ++k) s.top[k] = t[k], s.bottom[k] = b[k];
  }
  save_settings(s);
}
// the layout « Personnalisée »: where the two screens go (the console's pixels, on a plane of their own)
static void arrange(const Settings& s, float top[4], float bottom[4]) {
  if (s.placed) {
    for (int k = 0; k < 4; ++k) top[k] = s.top[k], bottom[k] = s.bottom[k];
    return;
  }
  static const float sizes[] = {0.5f, 0.25f, 1 / 3.f, 0.75f, 1.f};
  const bool swap = s.choice[SWAP] != 0;
  const float size = sizes[s.choice[SMALL_SIZE]], bw = swap ? 320.f : 400.f, sw = (swap ? 400.f : 320.f) * size, sh = 240 * size;
  const float along = s.choice[SMALL_ALIGN] == 0 ? 1.f : s.choice[SMALL_ALIGN] == 1 ? 0.5f : 0.f; // end, center, start
  float big[4] = {0, 0, bw, 240}, small[4] = {0, 0, sw, sh};
  switch (s.choice[SMALL_PLACE]) {
  case 0: small[0] = bw, small[1] = (240 - sh) * along; break;  // right
  case 1: small[1] = 240, small[0] = (bw - sw) * along; break;  // below
  case 2: small[0] = -sw, small[1] = (240 - sh) * along; break; // left
  default: small[1] = -sh, small[0] = (bw - sw) * along; break; // above
  }
  for (int k = 0; k < 4; ++k) top[k] = swap ? small[k] : big[k], bottom[k] = swap ? big[k] : small[k];
}

// ---- the cheats, as Luma3DS has them: <cheats>/<title ID>.txt ([name] then code lines), the ones on in
// <title ID>.on, one name a line (read by tools/ctrn.py); none on by default ----
struct Cheat { std::string name; int lines = 0; bool on = false; };
static fs::path cheats_path(uint64_t title_id, const char* ext) {
#if defined(_WIN32)
  const wchar_t* dir = _wgetenv(L"CTRN_CHEATS_DIR");
#else
  const wchar_t* dir = nullptr;
#endif
  char name[32];
  std::snprintf(name, sizeof name, "%016llX.%s", static_cast<unsigned long long>(title_id), ext);
  return (dir && *dir ? fs::path(dir) : cache_dir() / "cheats") / name;
}
static std::string trim(std::string s) { // as the host trims: the names must match its own
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
  return s.erase(0, std::min(s.size(), s.find_first_not_of(" \t\r\n\v\f")));
}
// false when the game has no file of codes
static bool load_cheats(uint64_t title_id, std::vector<Cheat>& out) {
  out.clear();
  std::ifstream codes(cheats_path(title_id, "txt"), std::ios::binary);
  if (!codes) return false;
  std::vector<std::string> on;
  std::ifstream on_file(cheats_path(title_id, "on"), std::ios::binary);
  for (std::string l; std::getline(on_file, l);)
    if (!(l = trim(l)).empty()) on.push_back(l.starts_with("\xEF\xBB\xBF") ? l.substr(3) : l);
  for (std::string l; std::getline(codes, l);) {
    if (l.starts_with("\xEF\xBB\xBF")) l.erase(0, 3);
    if ((l = trim(l)).empty() || l[0] == '#' || l[0] == ';') continue;
    unsigned a = 0, b = 0;
    if (l.front() == '[' && l.back() == ']') {
      Cheat c{trim(l.substr(1, l.size() - 2))};
      c.on = std::find(on.begin(), on.end(), c.name) != on.end();
      out.push_back(c);
    } else if (!out.empty() && std::sscanf(l.c_str(), "%8x %8x", &a, &b) == 2) ++out.back().lines;
  }
  return true;
}
static void save_cheats(uint64_t title_id, const std::vector<Cheat>& cheats) {
  const fs::path path = cheats_path(title_id, "on");
  std::error_code e;
  if (std::none_of(cheats.begin(), cheats.end(), [](const Cheat& c) { return c.on; })) { fs::remove(path, e); return; }
  std::ofstream f(path, std::ios::binary);
  for (const Cheat& c : cheats) if (c.on) f << c.name << "\n";
}

// ---- the mods (PC): <mods>/<title ID>/<id> <name>/, installed from GameBanana by tools/mods.py and applied by
// tools/ctrn.py in their folders' order; a « desactive » file in one leaves it out ----
struct Mod { std::wstring id, name, detail; fs::path dir; bool on = false; }; // dir empty: on GameBanana, not installed
#if defined(_WIN32)
static fs::path mods_dir(uint64_t title_id) {
  const wchar_t* dir = _wgetenv(L"CTRN_MODS_DIR");
  char name[32];
  std::snprintf(name, sizeof name, "%016llX", static_cast<unsigned long long>(title_id));
  return (dir && *dir ? fs::path(dir) : cache_dir() / "mods") / name;
}
static std::vector<Mod> installed_mods(uint64_t title_id) {
  std::vector<Mod> out;
  std::error_code e;
  for (const auto& d : fs::directory_iterator(mods_dir(title_id), e)) {
    if (!d.is_directory(e)) continue;
    const std::wstring folder = d.path().filename().wstring();
    const size_t space = folder.find(L' ');
    Mod m{space == std::wstring::npos ? L"" : folder.substr(0, space), space == std::wstring::npos ? folder : folder.substr(space + 1)};
    m.dir = d.path(), m.on = !fs::exists(d.path() / "desactive", e);
    m.detail = tr(fs::is_regular_file(d.path() / "code.ips", e) ? L"change le code du jeu (traduit à nouveau au lancement)"
                                                                 : L"remplace des fichiers du jeu");
    out.push_back(m);
  }
  std::sort(out.begin(), out.end(), [](const Mod& a, const Mod& b) { return a.dir.filename() < b.dir.filename(); });
  return out;
}
#endif

// ---- text: drawn by GDI (any character of the titles, smoothed) into textures, kept by content ----
struct Label { SDL_Texture* texture = nullptr; int w = 0, h = 0; };
#if defined(_WIN32)
struct Texts {
  SDL_Renderer* renderer = nullptr;
  HDC dc = CreateCompatibleDC(nullptr);
  std::map<std::wstring, Label> labels;
  std::map<std::wstring, HFONT> fonts;

  void clear() {
    for (auto& [_, l] : labels) SDL_DestroyTexture(l.texture);
    labels.clear();
  }
  // width > 0: the text's room in pixels (cut with "…" on one line, wrapped when wrap)
  const Label& get(const std::wstring& s, int px, bool bold, bool mono, int width, bool wrap) {
    const std::wstring face = mono ? L"Consolas" : L"Segoe UI";
    const std::wstring font_key = face + L"|" + std::to_wstring(px) + (bold ? L"b" : L"");
    const std::wstring key = font_key + L"|" + std::to_wstring(width) + (wrap ? L"w|" : L"|") + s;
    if (auto it = labels.find(key); it != labels.end()) return it->second;
    HFONT& font = fonts[font_key];
    if (!font)
      font = CreateFontW(-px, 0, 0, 0, bold ? FW_SEMIBOLD : FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                         CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, face.c_str());
    SelectObject(dc, font);
    const UINT flags = DT_NOPREFIX | (wrap ? DT_WORDBREAK : DT_SINGLELINE | DT_END_ELLIPSIS);
    RECT r{0, 0, width > 0 ? width : 1 << 20, 0};
    DrawTextW(dc, s.c_str(), -1, &r, flags | DT_CALCRECT);
    Label& l = labels[key];
    l.w = width > 0 ? std::min<int>(r.right, width) : r.right, l.h = r.bottom;
    if (l.w <= 0 || l.h <= 0) return l;
    BITMAPINFO info{};
    info.bmiHeader = {sizeof(BITMAPINFOHEADER), l.w, -l.h, 1, 32, BI_RGB};
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bitmap) return l;
    HGDIOBJ old = SelectObject(dc, bitmap);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    RECT area{0, 0, l.w, l.h};
    DrawTextW(dc, s.c_str(), -1, &area, flags);
    GdiFlush();
    auto* p = static_cast<uint32_t*>(bits);
    for (int i = 0; i < l.w * l.h; ++i) { // white on black: the coverage becomes the alpha
      const uint32_t c = p[i], a = std::max({c & 0xFF, c >> 8 & 0xFF, c >> 16 & 0xFF});
      p[i] = a << 24 | 0xFFFFFF;
    }
    l.texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, l.w, l.h);
    SDL_UpdateTexture(l.texture, nullptr, bits, l.w * 4);
    SDL_SetTextureBlendMode(l.texture, SDL_BLENDMODE_BLEND);
    SelectObject(dc, old);
    DeleteObject(bitmap);
    return l;
  }
};
#else
// Android: the same, drawn by the system's own text (a Paint on a Canvas over a Bitmap, through JNI)
struct Texts {
  SDL_Renderer* renderer = nullptr;
  std::map<std::wstring, Label> labels;

  void clear() {
    for (auto& [_, l] : labels) SDL_DestroyTexture(l.texture);
    labels.clear();
  }
  const Label& get(const std::wstring& s, int px, bool bold, bool mono, int width, bool wrap) {
    const std::wstring key = (mono ? L"m" : L"s") + std::to_wstring(px) + (bold ? L"b|" : L"|") + std::to_wstring(width) + (wrap ? L"w|" : L"|") + s;
    if (auto it = labels.find(key); it != labels.end()) return it->second;
    Label& l = labels[key];
    JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    if (!env || env->PushLocalFrame(256) != 0) return l;
    const jclass paint_class = env->FindClass("android/graphics/Paint");
    const jobject paint = env->NewObject(paint_class, env->GetMethodID(paint_class, "<init>", "(I)V"), jint(1)); // ANTI_ALIAS_FLAG
    env->CallVoidMethod(paint, env->GetMethodID(paint_class, "setTextSize", "(F)V"), jfloat(px));
    env->CallVoidMethod(paint, env->GetMethodID(paint_class, "setColor", "(I)V"), jint(-1));
    const jclass face_class = env->FindClass("android/graphics/Typeface");
    const jobject family = env->GetStaticObjectField(face_class, env->GetStaticFieldID(face_class, mono ? "MONOSPACE" : "SANS_SERIF", "Landroid/graphics/Typeface;"));
    const jobject face = env->CallStaticObjectMethod(face_class, env->GetStaticMethodID(face_class, "create", "(Landroid/graphics/Typeface;I)Landroid/graphics/Typeface;"), family, jint(bold ? 1 : 0));
    env->CallObjectMethod(paint, env->GetMethodID(paint_class, "setTypeface", "(Landroid/graphics/Typeface;)Landroid/graphics/Typeface;"), face);
    const jmethodID measure = env->GetMethodID(paint_class, "measureText", "(Ljava/lang/String;)F");
    const auto wide = [&](const std::wstring& t) {
      const jstring j = env->NewStringUTF(narrow(t).c_str());
      const float w = env->CallFloatMethod(paint, measure, j);
      env->DeleteLocalRef(j);
      return w;
    };
    // the lines: wrapped at spaces to the room given, or one line cut with "…"
    std::vector<std::wstring> lines;
    if (width > 0 && wrap) {
      std::wstring line, word;
      const auto flush_word = [&] {
        if (word.empty()) return;
        const std::wstring longer = line.empty() ? word : line + L" " + word;
        if (line.empty() || wide(longer) <= float(width)) line = longer;
        else lines.push_back(line), line = word;
        word.clear();
      };
      for (const wchar_t c : s) {
        if (c == L' ') flush_word();
        else if (c == L'\n') flush_word(), lines.push_back(line), line.clear();
        else word += c;
      }
      flush_word();
      if (!line.empty()) lines.push_back(line);
    } else {
      std::wstring line = s;
      if (width > 0 && wide(line) > float(width)) {
        while (!line.empty() && wide(line + L"\u2026") > float(width)) line.pop_back();
        line += L"\u2026";
      }
      lines.push_back(line);
    }
    const float spacing = env->CallFloatMethod(paint, env->GetMethodID(paint_class, "getFontSpacing", "()F"));
    const float ascent = -env->CallFloatMethod(paint, env->GetMethodID(paint_class, "ascent", "()F"));
    float widest = 0;
    for (const auto& line : lines) widest = std::max(widest, wide(line));
    l.w = width > 0 ? std::min(int(std::ceil(widest)), width) : int(std::ceil(widest));
    l.h = int(std::ceil(spacing * float(lines.size())));
    if (l.w > 0 && l.h > 0) {
      const jclass config_class = env->FindClass("android/graphics/Bitmap$Config");
      const jobject config = env->GetStaticObjectField(config_class, env->GetStaticFieldID(config_class, "ARGB_8888", "Landroid/graphics/Bitmap$Config;"));
      const jclass bitmap_class = env->FindClass("android/graphics/Bitmap");
      const jobject bitmap = env->CallStaticObjectMethod(bitmap_class, env->GetStaticMethodID(bitmap_class, "createBitmap", "(IILandroid/graphics/Bitmap$Config;)Landroid/graphics/Bitmap;"), jint(l.w), jint(l.h), config);
      const jclass canvas_class = env->FindClass("android/graphics/Canvas");
      const jobject canvas = env->NewObject(canvas_class, env->GetMethodID(canvas_class, "<init>", "(Landroid/graphics/Bitmap;)V"), bitmap);
      const jmethodID draw = env->GetMethodID(canvas_class, "drawText", "(Ljava/lang/String;FFLandroid/graphics/Paint;)V");
      for (size_t k = 0; k < lines.size(); ++k) {
        const jstring j = env->NewStringUTF(narrow(lines[k]).c_str());
        env->CallVoidMethod(canvas, draw, j, jfloat(0), jfloat(ascent + spacing * float(k)), paint);
        env->DeleteLocalRef(j);
      }
      AndroidBitmapInfo info{};
      void* bits = nullptr;
      if (bitmap && AndroidBitmap_getInfo(env, bitmap, &info) == 0 && AndroidBitmap_lockPixels(env, bitmap, &bits) == 0) {
        std::vector<uint32_t> pixels(size_t(l.w) * l.h);
        for (int y = 0; y < l.h; ++y)
          for (int x = 0; x < l.w; ++x) // white, its coverage in the alpha (the bitmap's bytes: R, G, B, A)
            pixels[size_t(y) * l.w + x] = uint32_t(static_cast<const uint8_t*>(bits)[size_t(y) * info.stride + size_t(x) * 4 + 3]) << 24 | 0xFFFFFF;
        AndroidBitmap_unlockPixels(env, bitmap);
        l.texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, l.w, l.h);
        SDL_UpdateTexture(l.texture, nullptr, pixels.data(), l.w * 4);
        SDL_SetTextureBlendMode(l.texture, SDL_BLENDMODE_BLEND);
      }
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->PopLocalFrame(nullptr);
    return l;
  }
};
#endif

#if defined(_WIN32) || defined(__ANDROID__)
// ---- a game running: tools/ctrn.py in a job (its compilers and the host die with it), its output kept ----
// Android: a game's preparation only (prepare_script), in a process group of its own; the game runs in the app
struct Run {
#if defined(_WIN32)
  HANDLE process = nullptr, job = nullptr;
#else
  pid_t process = -1;
#endif
  std::thread reader;
  std::mutex lock;
  std::vector<std::wstring> recent; // the output's last lines
  std::string partial;              // a line not ended yet
  // the preparation's progress, from ctrn.py's and build_module.py's lines
  enum Phase { STARTING, TRANSLATING, COMPILING, LINKING, SHADERS, WARMING, PLAYING } phase = STARTING;
  int to_compile = 0, compiled = 0;
  int warm_share = 0, warm_done = 0, warm_total = 0; // the GPU pipelines compiled ahead: percent, how many of how many
  bool then_play = false; // a background preparation the player chose the game of: the game launched once it ends
  uint64_t phase_start = 0;
  bool built = false; // a translation happened in this run
  bool finished = false, window_seen = false, cancelled = false;
  std::ofstream log; // the whole output, kept after the menu closes (the screen shows its last lines, cut)
#if defined(_WIN32)
  DWORD code = 0;
#else
  unsigned long code = 0;
#endif
  uint64_t start = 0;

  void line(std::string text) { // under the lock
    if (!text.empty() && text.back() == '\r') text.pop_back();
    const auto set = [&](Phase p) { phase = p, phase_start = SDL_GetTicks(); };
    int kept = 0, todo = 0, share = 0, done = 0, total = 0;
    if (text.find("translating the code") != std::string::npos) set(TRANSLATING), built = true;
    else if (std::sscanf(text.c_str(), "%d objects kept, %d to compile", &kept, &todo) == 2) set(COMPILING), to_compile = todo, compiled = 0;
    else if (text.starts_with("compiled ") && ++compiled >= to_compile && phase == COMPILING) set(LINKING);
    else if (text.find("[ctrn] compiled in") != std::string::npos || text.find("shader binaries") != std::string::npos) set(SHADERS);
    else if (text.find("GPU pipelines compiled ahead") != std::string::npos) set(WARMING), built = true;
    else if (std::sscanf(text.c_str(), "[ctrn] GPU pipelines %d%% (%d/%d)", &share, &done, &total) == 3) {
      if (phase != WARMING) set(WARMING), built = true;
      warm_share = share, warm_done = done, warm_total = total;
    }
    else if (text.starts_with("[host]") && phase != PLAYING) set(PLAYING);
    // the compiled files, one line each, would push everything else out
    if (text.starts_with("compiled ") && !recent.empty() && recent.back().starts_with(L"compiled ")) recent.pop_back();
    recent.push_back(widen(text));
    if (recent.size() > 200) recent.erase(recent.begin(), recent.begin() + 100);
    if (log.is_open()) log << text << '\n' << std::flush;
  }

#if defined(_WIN32)
  // low: below normal priority, its compilers too (a preparation in the background)
  bool begin(std::wstring command, const fs::path& folder, bool low = false, const fs::path& log_path = {}) {
    if (!log_path.empty()) {
      std::error_code e;
      fs::create_directories(log_path.parent_path(), e);
      fs::rename(log_path, fs::path(log_path).replace_extension(L".previous.log"), e); // none yet: nothing to keep
      log.open(log_path, std::ios::binary | std::ios::trunc);
    }
    SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
    HANDLE read = nullptr, write = nullptr;
    if (!CreatePipe(&read, &write, &inherit, 0)) return false;
    SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr);
    STARTUPINFOW si{sizeof si};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul, si.hStdOutput = si.hStdError = write;
    PROCESS_INFORMATION pi{};
    // a console without a window: python's children (clang, the host) share it instead of opening theirs
    const bool started = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED,
                                        nullptr, folder.c_str(), &si, &pi);
    CloseHandle(write);
    CloseHandle(nul);
    if (!started) return CloseHandle(read), false;
    job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | (low ? JOB_OBJECT_LIMIT_PRIORITY_CLASS : 0);
    limits.BasicLimitInformation.PriorityClass = BELOW_NORMAL_PRIORITY_CLASS;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits);
    AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    process = pi.hProcess;
    start = SDL_GetTicks();
    reader = std::thread([this, read] {
      char buffer[4096];
      DWORD n = 0;
      while (ReadFile(read, buffer, sizeof buffer, &n, nullptr) && n) {
        std::lock_guard<std::mutex> hold(lock);
        partial.append(buffer, n);
        for (size_t end; (end = partial.find('\n')) != std::string::npos; partial.erase(0, end + 1)) line(partial.substr(0, end));
      }
      std::lock_guard<std::mutex> hold(lock);
      if (!partial.empty()) line(partial), partial.clear(); // a last line without its end
      CloseHandle(read);
    });
    return true;
  }
  // true once the launcher has stopped
  bool poll() {
    if (finished || !process || WaitForSingleObject(process, 0) != WAIT_OBJECT_0) return finished;
    GetExitCodeProcess(process, &code);
    TerminateJobObject(job, 1); // anything left (the pipe's other writers)
    if (reader.joinable()) reader.join();
    return finished = true;
  }
  void cancel() {
    cancelled = true;
    if (job) TerminateJobObject(job, 1);
  }
  // a visible window of a process of the job: the game's
  bool game_window() const {
    struct Search { HANDLE job; bool found; } search{job, false};
    EnumWindows([](HWND w, LPARAM p) -> BOOL {
      auto* s = reinterpret_cast<Search*>(p);
      DWORD pid = 0;
      if (!IsWindowVisible(w) || !GetWindowThreadProcessId(w, &pid)) return TRUE;
      if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        BOOL in = FALSE;
        s->found = IsProcessInJob(h, s->job, &in) && in;
        CloseHandle(h);
      }
      return !s->found;
    }, reinterpret_cast<LPARAM>(&search));
    return search.found;
  }
#else
  // sh -c script, its output read as on Windows
  bool begin(const std::string& script, const fs::path& log_path) {
    std::error_code e;
    fs::create_directories(log_path.parent_path(), e);
    log.open(log_path, std::ios::binary | std::ios::trunc);
    int ends[2];
    if (pipe2(ends, O_CLOEXEC) != 0) return false;
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&actions, ends[1], 1);
    posix_spawn_file_actions_adddup2(&actions, ends[1], 2);
    posix_spawnattr_t attributes;
    posix_spawnattr_init(&attributes);
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP); // its own group: cancelled whole (python, clang)
    posix_spawnattr_setpgroup(&attributes, 0);
    const char* argv[] = {"sh", "-c", script.c_str(), nullptr};
    const int failed = posix_spawn(&process, "/system/bin/sh", &actions, &attributes, const_cast<char**>(argv), environ);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    close(ends[1]);
    if (failed) return process = -1, close(ends[0]), false;
    start = SDL_GetTicks();
    reader = std::thread([this, read = ends[0]] {
      char buffer[4096];
      for (ssize_t n; (n = ::read(read, buffer, sizeof buffer)) > 0;) {
        std::lock_guard<std::mutex> hold(lock);
        partial.append(buffer, size_t(n));
        for (size_t end; (end = partial.find('\n')) != std::string::npos; partial.erase(0, end + 1)) line(partial.substr(0, end));
      }
      std::lock_guard<std::mutex> hold(lock);
      if (!partial.empty()) line(partial), partial.clear();
      close(read);
    });
    return true;
  }
  bool poll() {
    int status = 0;
    if (finished || process < 0 || waitpid(process, &status, WNOHANG) != process) return finished;
    code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    kill(-process, SIGKILL); // anything left of its group (the pipe's other writers)
    if (reader.joinable()) reader.join();
    return finished = true;
  }
  void cancel() {
    cancelled = true;
    if (process > 0 && !finished) kill(-process, SIGKILL);
  }
#endif
  // the preparation's share done (0..1, or -1: not measurable now) and seconds left (-1: unknown)
  void progress(float& share, int& left) {
    std::lock_guard<std::mutex> hold(lock);
    const float elapsed = (SDL_GetTicks() - phase_start) / 1000.f;
    share = -1, left = -1;
    if (phase == COMPILING && to_compile > 0) {
      share = float(compiled) / to_compile;
      // the files' rate so far; the first ones say little
      if (compiled >= 3) left = int(elapsed / compiled * (to_compile - compiled)) + 1;
    } else if (phase == LINKING) share = 1;
    else if (phase == WARMING && warm_total > 0) {
      share = warm_share / 100.f;
      if (warm_share >= 3) left = int(elapsed / share * (1 - share)) + 1;
    }
  }
#if defined(_WIN32)
  // the player waits for it now: back to normal priority, its compilers too
  void hurry() {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE; // the limit lifted
    if (!job) return;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits);
    // then python and all it started at normal priority: the Store's python puts its children in a job of its own,
    // inside this one, which neither the limit nor the job's list reaches
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return;
    std::vector<std::pair<DWORD, DWORD>> parents; // pid, its parent's
    PROCESSENTRY32W entry{sizeof entry};
    for (BOOL more = Process32FirstW(snapshot, &entry); more; more = Process32NextW(snapshot, &entry))
      parents.emplace_back(entry.th32ProcessID, entry.th32ParentProcessID);
    CloseHandle(snapshot);
    std::vector<DWORD> tree{GetProcessId(process)};
    for (size_t i = 0; i < tree.size(); ++i)
      for (const auto& [pid, parent] : parents)
        if (parent == tree[i] && std::find(tree.begin(), tree.end(), pid) == tree.end()) tree.push_back(pid);
    for (const DWORD pid : tree)
      if (HANDLE h = OpenProcess(PROCESS_SET_INFORMATION, FALSE, pid)) SetPriorityClass(h, NORMAL_PRIORITY_CLASS), CloseHandle(h);
  }
  ~Run() {
    if (job) TerminateJobObject(job, 1);
    if (reader.joinable()) reader.join();
    if (process) CloseHandle(process);
    if (job) CloseHandle(job);
  }
#else
  ~Run() {
    if (process > 0 && !finished) kill(-process, SIGKILL), waitpid(process, nullptr, 0);
    if (reader.joinable()) reader.join();
  }
#endif
};
#endif

// ---- the window: the two screens in console pixels, scaled to the window ----
enum Where { TOP, BOTTOM };
static SDL_Renderer* g_renderer;
static Texts g_texts;
static float g_k = 1, g_x[2], g_y[2]; // pixels per console pixel; each screen's corner in pixels

static void color(uint32_t rgb, uint8_t alpha = 255) {
  SDL_SetRenderDrawColor(g_renderer, uint8_t(rgb >> 16), uint8_t(rgb >> 8), uint8_t(rgb), alpha);
}
static SDL_FRect to_pixels(Where s, float x, float y, float w, float h) {
  return {g_x[s] + x * g_k, g_y[s] + y * g_k, w * g_k, h * g_k};
}
static void fill(Where s, float x, float y, float w, float h, uint32_t rgb, uint8_t alpha = 255) {
  color(rgb, alpha);
  const SDL_FRect r = to_pixels(s, x, y, w, h);
  SDL_RenderFillRect(g_renderer, &r);
}
static void frame(Where s, float x, float y, float w, float h, float thick, uint32_t rgb) {
  fill(s, x, y, w, thick, rgb), fill(s, x, y + h - thick, w, thick, rgb);
  fill(s, x, y, thick, h, rgb), fill(s, x + w - thick, y, thick, h, rgb);
}
static void gradient(Where s, float x, float y, float w, float h, uint32_t top, uint32_t bottom) {
  auto c = [](uint32_t rgb) { return SDL_FColor{(rgb >> 16 & 255) / 255.f, (rgb >> 8 & 255) / 255.f, (rgb & 255) / 255.f, 1}; };
  const SDL_FRect r = to_pixels(s, x, y, w, h);
  const SDL_Vertex v[4] = {{{r.x, r.y}, c(top), {}}, {{r.x + r.w, r.y}, c(top), {}},
                           {{r.x, r.y + r.h}, c(bottom), {}}, {{r.x + r.w, r.y + r.h}, c(bottom), {}}};
  const int index[6] = {0, 1, 2, 2, 1, 3};
  SDL_RenderGeometry(g_renderer, nullptr, v, 4, index, 6);
}
enum { LEFT = 0, CENTER = 1, RIGHT = 2 };
struct Style { float size = 12; uint32_t rgb = 0x26303B; bool bold = false, mono = false, wrap = false; int align = LEFT; };
// draws s with its left (or center, or right) edge at x; width: its room (0: unbounded). Its height.
static float text(Where s, float x, float y, const std::wstring& str, Style st, float width = 0) {
  if (str.empty()) return 0;
  const Label& l = g_texts.get(str, int(st.size * g_k + 0.5f), st.bold, st.mono, int(width * g_k), st.wrap);
  if (!l.texture) return l.h / g_k;
  const SDL_FRect at = to_pixels(s, x, y, 0, 0);
  const float left = st.align == CENTER ? at.x - l.w / 2.f : st.align == RIGHT ? at.x - l.w : at.x;
  const SDL_FRect r{std::round(left), std::round(at.y), float(l.w), float(l.h)};
  SDL_SetTextureColorMod(l.texture, uint8_t(st.rgb >> 16), uint8_t(st.rgb >> 8), uint8_t(st.rgb));
  SDL_RenderTexture(g_renderer, l.texture, nullptr, &r);
  return l.h / g_k;
}
static void icon(Where s, const Game& g, float x, float y, float size) {
  if (!g.texture) {
    fill(s, x, y, size, size, 0xB9C1CB);
    text(s, x + size / 2, y + size / 2 - size * 0.3f, L"?", {size * 0.5f, 0xFFFFFF, true, false, false, CENTER});
    return;
  }
  const SDL_FRect r = to_pixels(s, x, y, size, size);
  SDL_RenderTexture(g_renderer, g.texture, nullptr, &r);
}
static bool inside(float px, float py, float x, float y, float w, float h) { return px >= x && px < x + w && py >= y && py < y + h; }

#if defined(_WIN32)
// a picture file (WebP, JPEG, PNG, GIF: Windows' own decoders, WIC) as a texture; nullptr when it cannot be read
static SDL_Texture* load_picture(const fs::path& path, int& w, int& h) {
  static const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED); // already there (another mode): fine
  (void)com;
  IWICImagingFactory* factory = nullptr;
  IWICBitmapDecoder* decoder = nullptr;
  IWICBitmapFrameDecode* frame = nullptr;
  IWICFormatConverter* converter = nullptr;
  SDL_Texture* texture = nullptr;
  UINT uw = 0, uh = 0;
  if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) &&
      SUCCEEDED(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder)) &&
      SUCCEEDED(decoder->GetFrame(0, &frame)) && SUCCEEDED(factory->CreateFormatConverter(&converter)) &&
      SUCCEEDED(converter->Initialize(frame, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) &&
      SUCCEEDED(converter->GetSize(&uw, &uh)) && uw && uh && uw <= 4096 && uh <= 4096) {
    std::vector<uint8_t> pixels(size_t(uw) * uh * 4);
    if (SUCCEEDED(converter->CopyPixels(nullptr, uw * 4, UINT(pixels.size()), pixels.data())) &&
        (texture = SDL_CreateTexture(g_renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, int(uw), int(uh))))
      SDL_UpdateTexture(texture, nullptr, pixels.data(), int(uw) * 4), w = int(uw), h = int(uh);
  }
  for (IUnknown* p : {static_cast<IUnknown*>(converter), static_cast<IUnknown*>(frame), static_cast<IUnknown*>(decoder),
                      static_cast<IUnknown*>(factory)})
    if (p) p->Release();
  return texture;
}
#endif

// ---- the screens ----
enum class Page { Home, Settings, Cheats, Launch, Layout, Mods, Welcome, News };
static const uint32_t kAccent = 0x1E88E5, kInk = 0x26303B, kMuted = 0x66717E;
static const int kColumns = 5, kRows = 3; // the grid on the bottom screen: cells of 60, from (10, 30)

static void status_bar() {
  static const wchar_t* days[] = {L"dim.", L"lun.", L"mar.", L"mer.", L"jeu.", L"ven.", L"sam."};
  static const wchar_t* months[] = {L"janv.", L"févr.", L"mars", L"avr.", L"mai", L"juin", L"juil.", L"août", L"sept.", L"oct.", L"nov.", L"déc."};
  const time_t now = time(nullptr);
  tm t{};
#if defined(_WIN32)
  localtime_s(&t, &now);
#else
  localtime_r(&now, &t);
#endif
  wchar_t clock[64], date[64];
  swprintf(clock, 64, L"%02d:%02d", t.tm_hour, t.tm_min);
  swprintf(date, 64, L"%ls %d %ls", tr(days[t.tm_wday]), t.tm_mday, tr(months[t.tm_mon]));
  fill(TOP, 0, 0, 400, 18, 0xFFFFFF, 150);
  text(TOP, 8, 2, date, {11, kMuted});
  text(TOP, 392, 2, clock, {11, kInk, true, false, false, RIGHT});
}
static void top_background() {
  gradient(TOP, 0, 0, 400, 240, 0xF5F7FA, 0xD9E0E8);
  status_bar();
}
static void bottom_bars(const std::wstring& heading, const std::wstring& button, const std::wstring& hints) {
  fill(BOTTOM, 0, 0, 320, 240, 0xE4E8ED);
  fill(BOTTOM, 0, 0, 320, 26, 0xF8F9FB);
  fill(BOTTOM, 0, 26, 320, 1, 0xC9D0D8);
  text(BOTTOM, 8, 5, heading, {13, kInk, true}, 200);
  if (!button.empty()) {
    fill(BOTTOM, 236, 3, 78, 20, 0xFFFFFF);
    frame(BOTTOM, 236, 3, 78, 20, 1, 0xAEB8C4);
    text(BOTTOM, 275, 5, button, {12, kInk, false, false, false, CENTER});
  }
  fill(BOTTOM, 0, 214, 320, 26, 0xF8F9FB);
  fill(BOTTOM, 0, 213, 320, 1, 0xC9D0D8);
  text(BOTTOM, 160, 220, hints, {10.5f, kMuted, false, false, false, CENTER}, 310);
}
// a long path's end, where its folder's name is: "…" and its last characters
static std::wstring path_end(const std::wstring& p, size_t keep = 64) { return p.size() <= keep ? p : L"…" + p.substr(p.size() - keep); }
static void chip(float y, uint32_t rgb, const std::wstring& what) {
  fill(TOP, 26, y + 5, 7, 7, rgb);
  text(TOP, 40, y, what, {12, kInk}, 350);
}
static void game_card(const Game& g, float y) {
  fill(TOP, 18, y + 2, 366, 132, 0xC3CBD5);
  fill(TOP, 16, y, 366, 132, 0xFFFFFF);
  icon(TOP, g, 28, y + 12, 96);
  float at = y + 12;
  at += text(TOP, 138, at, g.title, {19, kInk, true, false, true}, 236) + 4;
  if (!g.description.empty() && g.description != g.title) text(TOP, 138, at, g.description, {12.5f, 0x3B4552, false, false, true}, 236);
  text(TOP, 138, y + 110, g.publisher, {11.5f, kMuted}, 236);
}

#if !defined(_WIN32)
// the AYN Thor: the bottom screen's picture (RGBA bytes) on the second display, as large as it allows, centred: put in
// a buffer of the window's shape (the system scales it to the window). Where it went, for its touches: the buffer's
// size, the picture's corner in it, and its pixels per console pixel
static struct { int bw = 0, bh = 0, ox = 0, oy = 0; float k = 1; } g_lower_at;
static void show_lower(ANativeWindow* window, const SDL_Surface* picture, float k) {
  const int ww = ANativeWindow_getWidth(window), wh = ANativeWindow_getHeight(window);
  if (ww <= 0 || wh <= 0) return;
  int bw = picture->w, bh = picture->h;
  if (int64_t(bw) * wh > int64_t(bh) * ww) bh = int(int64_t(bw) * wh / ww);
  else bw = int(int64_t(bh) * ww / wh);
  ANativeWindow_setBuffersGeometry(window, bw, bh, AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM);
  ANativeWindow_Buffer buffer;
  if (ANativeWindow_lock(window, &buffer, nullptr) != 0) return;
  uint32_t* to = static_cast<uint32_t*>(buffer.bits);
  const int ox = std::max(0, (buffer.width - picture->w) / 2), oy = std::max(0, (buffer.height - picture->h) / 2);
  for (int y = 0; y < buffer.height; ++y)
    for (int x = 0; x < buffer.width; ++x) to[size_t(y) * buffer.stride + x] = 0xFF2D2723; // the menu's background
  for (int y = 0; y < picture->h && oy + y < buffer.height; ++y)
    std::memcpy(&to[size_t(oy + y) * buffer.stride + ox], static_cast<const uint8_t*>(picture->pixels) + size_t(y) * picture->pitch,
                size_t(std::min(picture->w, buffer.width - ox)) * 4);
  ANativeWindow_unlockAndPost(window);
  g_lower_at = {buffer.width, buffer.height, ox, oy, k};
}
#endif

// Android: the game chosen's name into *chosen (empty: the menu was left), the settings for it into *passed
static int menu(int argc, char** argv, std::string* chosen, std::vector<std::pair<std::string, std::string>>* passed) {
  const bool first = !fs::exists(settings_path()); // the menu's first opening: where the ROMs are is asked
  (void)first; // (Android: its games are in the app)
  Settings settings = load_settings();
  apply_language(settings);
  take_chosen_layout(settings); // a game that ended without the menu seeing it
  std::vector<Game> games = find_games(settings.roms);
  bool list_only = false;
  std::string first_page, shot;
  int at_x = SDL_WINDOWPOS_CENTERED, at_y = SDL_WINDOWPOS_CENTERED;
  for (int i = 1; i < argc; ++i) {
    if (!std::strcmp(argv[i], "--list")) list_only = true;
    if (!std::strcmp(argv[i], "--at") && i + 1 < argc) std::sscanf(argv[++i], "%d,%d", &at_x, &at_y);
    // a test: the page shown first (settings, layout) and its picture saved (a .bmp) once drawn, the menu then left
    if (!std::strcmp(argv[i], "--page") && i + 1 < argc) first_page = argv[++i];
    if (!std::strcmp(argv[i], "--shot") && i + 1 < argc) shot = argv[++i];
  }
  if (list_only) {
    for (const Game& g : games)
      std::printf("%016llX %-9s %-5s %s | %s | %s\n", static_cast<unsigned long long>(g.title_id),
                  g.encrypted ? "chiffree" : g.ready ? "pret" : "a-faire", g.icon.empty() ? "-" : "icone",
                  narrow(g.title).c_str(), narrow(g.publisher).c_str(), narrow(g.rom.filename().wstring()).c_str());
    return 0;
  }

  if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) return 1;
  SDL_Rect usable{0, 0, 1280, 1000};
  SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &usable);
  const int height = std::clamp(usable.h - 60, 480, 960);
#if defined(_WIN32)
  SDL_Window* window = SDL_CreateWindow("ctrnative", height * 400 / 480, height, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
  if (!window || !(g_renderer = SDL_CreateRenderer(window, nullptr))) return 1;
  SDL_SetWindowPosition(window, at_x, at_y);
#else
  (void)height, (void)at_x, (void)at_y;
  SDL_Window* window = SDL_CreateWindow("ctrnative", 0, 0, SDL_WINDOW_FULLSCREEN);
  if (!window || !(g_renderer = SDL_CreateRenderer(window, nullptr))) return 1;
#endif
  SDL_SetRenderVSync(g_renderer, 1);
  SDL_SetRenderDrawBlendMode(g_renderer, SDL_BLENDMODE_BLEND);
  g_texts.renderer = g_renderer;
  for (Game& g : games)
    if (!g.icon.empty()) {
      g.texture = SDL_CreateTexture(g_renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, 48, 48);
      SDL_UpdateTexture(g.texture, nullptr, g.icon.data(), 48 * 4);
    }

#if defined(_WIN32)
  const fs::path here = SDL_GetBasePath();
  // the release's zip: tools/ beside the menu; else the repository it was built from
  const fs::path root = fs::is_regular_file(here / "tools" / "ctrn.py") ? here : fs::path(CTRN_ROOT);
  std::unique_ptr<Run> run;
  std::unique_ptr<Run> prep; // a game prepared in the background: ctrn.py --build-only
  uint64_t prep_tid = 0, last_scan = 0;
  std::map<fs::path, uintmax_t> sizes; // the ROM files' sizes at the last look: a file still being copied waits
  std::set<fs::path> unreadable;       // not a game, or a second copy of one
#else
  std::unique_ptr<Run> run; // a game's preparation on the device, the game after
  std::string learn;        // what that preparation learns first (apprendre.txt)
  std::vector<std::pair<std::string, std::string>> relaunch; // and the settings the game is started again with
  bool prepare_only = false; // preparer.txt: prepared, then the app leaves (the test starts the game itself)
#endif
  Page page = first_page == "settings" ? Page::Settings : first_page == "layout" ? Page::Layout : Page::Home;
  int drawn = 0;
  int selected = 0, top_row = 0, option = 0, games_count = int(games.size());
  int running = -1;
  uint64_t deaf_until = 0, last_window_check = 0;
  std::wstring error;
  bool quit = false;
  std::vector<Cheat> cheats; // the chosen game's, on the Cheats page
  bool has_cheats = false;
  int cheat = 0, cheat_top = 0;
  const int kCheatRows = 6;
#if defined(_WIN32)
  std::vector<Mod> mods, online; // the chosen game's on the Mods page: installed then GameBanana's; GameBanana's
  int mod = 0, mod_top = 0;
  const int kModRows = 6;
  std::unique_ptr<Run> mods_run; // tools/mods.py: GameBanana's list, or an installation
  bool mods_installing = false, mods_failed = false;
  std::wstring mods_note, installing_id, installing_name; // the last run's outcome; the mod being installed
  // each mod's preview (tools/mods.py apercu: its first picture, its summary and description), by GameBanana id, asked
  // once the choice has rested a moment on it
  struct Preview { SDL_Texture* image = nullptr; int w = 0, h = 0; std::wstring summary, text; };
  std::map<std::wstring, Preview> previews;
  std::unique_ptr<Run> preview_run;
  std::wstring preview_id;
  uint64_t mod_moved = 0;
#endif
  int option_top = 0;
  const int kOptionRows = 7;
#if defined(_WIN32)
  // the news: of a release ready to install (news_tag, maj\pret.txt), or of this version, just installed (news_tag empty)
  std::wstring news, news_tag;
  bool update_later = false; // « plus tard »: offered again when the menu opens again
  // tools/release/maj.ps1, beside the menu, run hidden: it looks for a newer release, or installs the one ready
  auto maj = [&](const std::wstring& args) {
    std::wstring command = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -WindowStyle Hidden -File \"" +
                           (here / "maj.ps1").wstring() + L"\" " + args;
    STARTUPINFOW startup{sizeof startup};
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) return false;
    CloseHandle(process.hProcess), CloseHandle(process.hThread);
    return true;
  };
  auto look_for_update = [&] {
    if (!kVersion || update_later || page != Page::Home) return;
    std::ifstream f(here / "maj" / "pret.txt", std::ios::binary);
    std::string tag;
    std::getline(f, tag);
    if (tag.rfind("\xEF\xBB\xBF", 0) == 0) tag.erase(0, 3);
    while (!tag.empty() && std::isspace(static_cast<unsigned char>(tag.back()))) tag.pop_back();
    if (tag.empty() || tag <= std::string(kVersion)) return; // as maj.ps1 compares them
    news = read_news(here / "maj" / tag / "ctrnative"), news_tag = widen(tag), page = Page::News;
  };
  // the ROMs' folder chosen in Windows' own dialog, which answers from a thread of its own
  // (the amiibo's folder too: picked_amiibo)
  struct Picked { std::mutex lock; bool done = false; std::wstring folder; };
  static Picked picked, picked_amiibo;
  auto choose_folder = [&](Picked& into, const std::wstring& from) {
    SDL_ShowOpenFolderDialog([](void* user, const char* const* list, int) {
      auto* p = static_cast<Picked*>(user);
      std::lock_guard<std::mutex> hold(p->lock);
      p->done = true, p->folder = list && list[0] ? widen(list[0]) : std::wstring();
    }, &into, window, narrow(from).c_str(), false);
  };
  auto choose_roms = [&] { choose_folder(picked, settings.roms.substr(0, settings.roms.find(L';'))); };
  auto use_roms = [&](const std::wstring& folder) {
    settings.roms = folder;
    save_settings(settings);
    prep.reset();
    for (Game& g : games) if (g.texture) SDL_DestroyTexture(g.texture);
    games = find_games(settings.roms);
    for (Game& g : games)
      if (!g.icon.empty()) {
        g.texture = SDL_CreateTexture(g_renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, 48, 48);
        SDL_UpdateTexture(g.texture, nullptr, g.icon.data(), 48 * 4);
      }
    games_count = int(games.size()), selected = top_row = 0;
    sizes.clear(), unreadable.clear();
  };
  auto end_welcome = [&] {
    settings.seen = kVersion ? kVersion : "";
    save_settings(settings);
    page = Page::Home;
  };
  if (first_page == "welcome" || (first && first_page.empty())) page = Page::Welcome;
  else if (first_page == "news") news = read_news(here), news_tag = L"v2099.01.01", page = Page::News; // a test: an update offered
  else if (kVersion && settings.seen != kVersion) { // installed since the menu last opened: what it brings, once
    news = read_news(here), news_tag.clear();
    if (!news.empty() && first_page.empty()) page = Page::News;
    settings.seen = kVersion, save_settings(settings);
  }
  if (kVersion && fs::is_regular_file(here / "maj.ps1") && !_wgetenv(L"CTRN_NO_UPDATE")) maj(L"-Version " + widen(kVersion));
#endif
#if defined(__ANDROID__)
  // issue #10: a ROM taken from Android's file picker (any folder, a memory card, a cloud drive: the app's own folder
  // is out of reach of file managers) and copied into a folder of the app's own, named after its title id
  struct Adding {
    std::mutex lock;
    bool picked = false;
    std::string uri;
    std::atomic<int> state{0}; // 0 nothing, 1 copying, 2 added, 3 failed
    std::atomic<uint64_t> done{0}, size{0};
    std::wstring why; // (under the lock) a failure's reason
  };
  static Adding adding;
  auto add_game = [&] {
    if (adding.state == 1) return;
    SDL_ShowOpenFileDialog([](void* user, const char* const* list, int) {
      auto* a = static_cast<Adding*>(user);
      std::lock_guard<std::mutex> hold(a->lock);
      if (list && list[0]) a->picked = true, a->uri = list[0];
    }, &adding, window, nullptr, 0, nullptr, false); // no filter: .3ds and .cci have no MIME type Android knows
  };
  auto copy_game = [](Adding* a, std::string uri) {
    const auto fail = [a](const wchar_t* why) {
      std::lock_guard<std::mutex> hold(a->lock);
      a->why = why, a->state = 3;
    };
    SDL_IOStream* in = SDL_IOFromFile(uri.c_str(), "rb");
    if (!in) return fail(tr(L"le fichier n'a pas pu être ouvert"));
    a->size = std::max<Sint64>(SDL_GetIOSize(in), 0);
    const fs::path part = g_base / "ajout-en-cours";
    std::error_code e;
    fs::remove_all(part, e);
    fs::create_directories(part, e);
    std::vector<char> chunk(8 << 20);
    {
      std::ofstream out(part / "rom.3ds", std::ios::binary);
      size_t n = 0;
      bool first = true;
      while ((n = SDL_ReadIO(in, chunk.data(), chunk.size())) > 0) {
        if (first && (n < 0x104 || std::memcmp(chunk.data() + 0x100, "NCSD", 4))) { // a .3ds/.cci begins so
          SDL_CloseIO(in), out.close(), fs::remove_all(part, e);
          return fail(tr(L"ce n'est pas une ROM 3DS (.3ds, .cci)"));
        }
        first = false;
        out.write(chunk.data(), static_cast<std::streamsize>(n));
        if (!out) {
          SDL_CloseIO(in), out.close(), fs::remove_all(part, e);
          return fail(tr(L"plus de place sur l'appareil"));
        }
        a->done += n;
      }
    }
    SDL_CloseIO(in);
    Game g;
    if (!load_game(part / "rom.3ds", g)) return fs::remove_all(part, e), fail(tr(L"ce n'est pas une ROM 3DS (.3ds, .cci)"));
    char name[24];
    std::snprintf(name, sizeof name, "t%016llx", static_cast<unsigned long long>(g.title_id));
    const fs::path to = g_base / name;
    if (fs::exists(to / "rom.3ds", e)) { // the game there already: its ROM replaced, its saves and files kept
      fs::rename(part / "rom.3ds", to / "rom.3ds", e);
      fs::remove_all(part, e);
    } else {
      fs::rename(part, to, e);
    }
    if (e) return fail(tr(L"la copie n'a pas pu être mise en place"));
    a->state = 2;
  };
#endif

  auto keep_visible = [&] {
    const int row = selected / kColumns;
    top_row = std::clamp(top_row, std::max(0, row - kRows + 1), row);
  };
#if defined(_WIN32)
  // the release's own Python and clang (python\, llvm\ beside the menu): nothing to install on a new PC
  const fs::path own_python = here / "python" / "python.exe", own_llvm = here / "llvm" / "bin";
  const std::wstring python = fs::is_regular_file(own_python) ? L"\"" + own_python.wstring() + L"\"" : L"python";
  if (fs::is_regular_file(own_python)) SetEnvironmentVariableW(L"PYTHONHOME", nullptr), SetEnvironmentVariableW(L"PYTHONPATH", nullptr);
  // ctrn.py's command for a game, and what it needs from the environment
  auto ctrn_command = [&](const Game& g) {
    fs::path host = here / "ctrnative.exe";
    std::wstring command = python + L" -u \"" + (root / "tools" / "ctrn.py").wstring() + L"\" \"" + g.rom.wstring() + L"\"";
    if (fs::is_regular_file(host)) command += L" --host \"" + host.wstring() + L"\"";
    // 3dsrecomp for a first launch: CTRN_3DSRECOMP, else the setting, else a build beside the repository
    if (!_wgetenv(L"CTRN_3DSRECOMP")) {
      fs::path recomp = settings.recomp;
      for (const char* guess : {"3dsrecomp", "3dsrecomp-fastmem"})
        if (recomp.empty() && fs::is_regular_file(root.parent_path() / guess / "target" / "release" / "3dsrecomp.exe"))
          recomp = root.parent_path() / guess / "target" / "release" / "3dsrecomp.exe";
      if (!recomp.empty()) command += L" --3dsrecomp \"" + recomp.wstring() + L"\"";
    }
    SetEnvironmentVariableW(L"PYTHONIOENCODING", L"utf-8");
    const fs::path llvm = fs::is_directory(own_llvm) ? own_llvm : fs::path(L"C:\\Program Files\\LLVM\\bin");
    if (fs::is_directory(llvm)) { // clang, for the module's compilation: the release's own first
      std::wstring path(32767, L'\0');
      path.resize(GetEnvironmentVariableW(L"PATH", path.data(), DWORD(path.size())));
      if (path.find(llvm.wstring()) == std::wstring::npos) SetEnvironmentVariableW(L"PATH", (llvm.wstring() + L";" + path).c_str());
    }
    return command;
  };
  auto tid_text = [](uint64_t id) {
    wchar_t t[32];
    swprintf(t, 32, L"%016llX", static_cast<unsigned long long>(id));
    return std::wstring(t);
  };
  auto mods_command = [&](const std::wstring& args) {
    // the game's folder made by the menu: the Store's python may keep a folder it makes in a %LOCALAPPDATA% of its own
    std::error_code e;
    fs::create_directories(mods_dir(games[selected].title_id), e);
    mods_run = std::make_unique<Run>();
    if (!mods_run->begin(python + L" -u \"" + (root / "tools" / "mods.py").wstring() + L"\" " + args, root))
      mods_run.reset(), mods_installing = false, mods_failed = true, mods_note = tr(L"échec : python introuvable (Python 3 est nécessaire)");
  };
  auto merge_mods = [&] {
    mods = installed_mods(games[selected].title_id);
    for (const Mod& o : online)
      if (std::none_of(mods.begin(), mods.end(), [&](const Mod& m) { return m.id == o.id; })) mods.push_back(o);
    mod = std::clamp(mod, 0, std::max(0, int(mods.size()) - 1));
  };
  auto open_mods = [&] {
    const Game& g = games[selected];
    online.clear(), mod = mod_top = 0, mods_installing = mods_failed = false, mods_note.clear();
    merge_mods();
    page = Page::Mods;
    std::wstring title = g.title_en.empty() ? g.title : g.title_en;
    std::replace(title.begin(), title.end(), L'"', L' ');
    mods_command(L"liste " + tid_text(g.title_id) + L" \"" + title + L"\"");
  };
#endif
  auto launch = [&](int i) {
    const Game& g = games[i];
    if (g.encrypted) return;
#if defined(_WIN32)
    if (prep && prep_tid == g.title_id && !prep->finished) { // its preparation goes on in front, its bar shown, the game after
      run = std::move(prep);
      run->hurry();
      run->then_play = run->built = true;
      running = i;
      page = Page::Launch;
      error.clear();
      return;
    }
    if (prep) { // the game's compilers alone: the one in the background stops, to go on after the game
      for (Game& o : games) if (o.title_id == prep_tid) o.tried = false;
      prep.reset();
    }
    const std::wstring command = ctrn_command(g);
#else
    if (!g.ready) { // its module made here first: the preparation's screen, then the game
      run = std::make_unique<Run>();
      run->built = run->then_play = true;
      running = i;
      page = Page::Launch;
      error.clear();
      if (!run->begin(prepare_script(g, learn), g_base / "preparation.log")) error = tr(L"La préparation n'a pas pu démarrer."), run->finished = true;
      return;
    }
#endif
    // the settings, as the host and picanative read them; a setting off sets nothing (the game as it is)
    take_chosen_layout(settings); // (a game's window may have changed it since)
    const int* c = settings.choice;
#if defined(_WIN32)
    auto pass = [](const wchar_t* name, const std::string& value) {
      SetEnvironmentVariableW(name, value.empty() ? nullptr : widen(value).c_str());
    };
#else
    auto pass = [&](const wchar_t* name, const std::string& value) { passed->emplace_back(narrow(name), value); };
#endif
    pass(L"CTRN_SCALE", kChoices_[SCALE].names[c[SCALE]]);
    pass(L"CTRN_LAYOUT", kChoices_[LAYOUT].names[c[LAYOUT]]);
    pass(L"CTRN_LANG", kLangCodes[tr_lang()]);
    {
      float top[4], bottom[4];
      arrange(settings, top, bottom);
      char at[2][96] = {};
      std::snprintf(at[0], sizeof at[0], "%g,%g,%g,%g", top[0], top[1], top[2], top[3]);
      std::snprintf(at[1], sizeof at[1], "%g,%g,%g,%g", bottom[0], bottom[1], bottom[2], bottom[3]);
      const bool custom = std::string(kChoices_[LAYOUT].names[c[LAYOUT]]) == "custom";
      pass(L"CTRN_LAYOUT_TOP", custom ? at[0] : ""), pass(L"CTRN_LAYOUT_BOTTOM", custom ? at[1] : "");
      pass(L"CTRN_LAYOUT_SAVE", narrow(chosen_layout_path().wstring()));
    }
    std::string effects;
    for (int e : {SHARPEN, LCD, SCANLINES})
      if (c[e]) effects += (effects.empty() ? "" : ",") + std::string(kChoices_[e].key);
    pass(L"CTRN_EFFECTS", effects);
    pass(L"PN_ANISOTROPY", c[ANISOTROPY] ? kChoices_[ANISOTROPY].names[c[ANISOTROPY]] : "");
    pass(L"CTRN_STEREO", c[STEREO] ? kChoices_[STEREO].names[c[STEREO]] : "");
    char id[20];
    std::snprintf(id, sizeof id, "%016llX", static_cast<unsigned long long>(g.title_id));
    pass(L"PN_TEXTURE_PACK", c[PACK] ? narrow((cache_dir() / "textures" / id).wstring()) : "");
    pass(L"PN_TEXTURE_UPSCALE", c[UPSCALE] ? kChoices_[UPSCALE].names[c[UPSCALE]] : "");
    pass(L"CTRN_SSAA", c[SSAA] ? kChoices_[SSAA].names[c[SSAA]] : "");
    pass(L"CTRN_FPS", c[FPS] ? kChoices_[FPS].names[c[FPS]] : ""); // (ctrn.py: the engine's rate, for a game it knows)
#if defined(_WIN32)
    pass(L"CTRN_AMIIBO_DIR", narrow(settings.amiibo)); // where the game's F1 dialog opens
#else
    { // the codes on, as the PC's tools/ctrn.py hands them to the host: it makes their writes to data each frame.
      // shortcut: those into the game's code need its module built again with them (ctrn.py, on the PC): they do nothing here
      std::vector<Cheat> codes;
      std::string on;
      if (load_cheats(g.title_id, codes))
        for (const Cheat& code : codes)
          if (code.on) on += (on.empty() ? "" : ";") + code.name;
      pass(L"CTRN_CHEATS", on.empty() ? "" : cheats_path(g.title_id, "txt").string());
      pass(L"CTRN_CHEATS_ON", on);
      for (const auto& setting : relaunch) passed->push_back(setting); // after the menu's: they win
    }
#endif
#if defined(_WIN32)
    run = std::make_unique<Run>();
    run->built = !g.ready || !g.warm; // the preparation's screen at once
    running = i;
    page = Page::Launch;
    error.clear();
    if (!run->begin(command, root, false, cache_dir() / run_log_name(g.title_id)))
      error = tr(L"Python introuvable : installez Python 3 et ajoutez-le au PATH."), run->finished = true;
#else
    *chosen = g.name;
    quit = true;
#endif
  };
#if defined(_WIN32)
  auto back_home = [&] {
    take_chosen_layout(settings); // what the player chose in the game's window, shown here now
    if (running >= 0) games[running].ready = is_ready(games[running].title_id), games[running].warm = games[running].ready && is_warm(games[running].title_id);
    run.reset();
    running = -1;
    page = Page::Home;
  };
#else
  auto back_home = [&] { run.reset(), running = -1, page = Page::Home; };
#endif

#if defined(_WIN32)
  // a ROM put in a folder since: shown, and prepared like the others (once its size has stopped changing)
  auto look_for_new_games = [&] {
    std::map<fs::path, uintmax_t> now;
    std::wstringstream list(settings.roms);
    for (std::wstring folder; std::getline(list, folder, L';');) {
      std::error_code e;
      for (const auto& entry : fs::directory_iterator(folder, e)) {
        std::wstring ext = entry.path().extension().wstring();
        for (auto& c : ext) c = towlower(c);
        if (ext == L".3ds" || ext == L".cci") now[entry.path()] = entry.file_size(e);
      }
    }
    const uint64_t chosen = games_count ? games[selected].title_id : 0;
    bool added = false;
    for (const auto& [path, size] : now) {
      if (unreadable.count(path) || std::any_of(games.begin(), games.end(), [&](const Game& o) { return o.rom == path; })) continue;
      if (const auto was = sizes.find(path); was == sizes.end() || was->second != size) continue; // still being copied
      Game g;
      if (!load_game(path, g) || std::any_of(games.begin(), games.end(), [&](const Game& o) { return o.title_id == g.title_id; })) {
        unreadable.insert(path);
        continue;
      }
      g.ready = is_ready(g.title_id), g.warm = g.ready && is_warm(g.title_id);
      if (!g.icon.empty()) {
        g.texture = SDL_CreateTexture(g_renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, 48, 48);
        SDL_UpdateTexture(g.texture, nullptr, g.icon.data(), 48 * 4);
      }
      games.push_back(std::move(g));
      added = true;
    }
    sizes = std::move(now);
    if (!added) return;
    std::sort(games.begin(), games.end(), [](const Game& a, const Game& b) { return _wcsicmp(a.title.c_str(), b.title.c_str()) < 0; });
    games_count = int(games.size());
    for (int i = 0; i < games_count; ++i) if (games[i].title_id == chosen) selected = i;
    keep_visible();
  };
  // where the background preparation is, for the home page
  auto prep_status = [&]() -> std::wstring {
    float share = -1;
    int left = -1;
    prep->progress(share, left);
    Run::Phase phase;
    {
      std::lock_guard<std::mutex> hold(prep->lock);
      phase = prep->phase;
    }
    wchar_t what[64];
    if (phase == Run::COMPILING && share >= 0) swprintf(what, 64, tr(L"compilation du code, %d %%"), int(share * 100));
    else if (phase == Run::WARMING && share >= 0) swprintf(what, 64, tr(L"compilation des shaders, %d %%"), int(share * 100));
    else swprintf(what, 64, L"%ls", phase == Run::TRANSLATING ? tr(L"traduction du code") : phase == Run::LINKING ? tr(L"assemblage du module")
                                     : phase == Run::SHADERS ? tr(L"traduction des shaders") : phase == Run::WARMING ? tr(L"compilation des shaders")
                                     : tr(L"démarrage"));
    return what;
  };
#endif

  enum Action { NONE, UP, DOWN, LEFT_, RIGHT_, A, B, X, Y, MODS, AMIIBO, QUIT };
  auto act = [&](Action a) {
    if (a == NONE || SDL_GetTicks() < deaf_until) return;
#if defined(_WIN32)
    if (page == Page::News) {
      if (news_tag.empty()) { // what the version just installed brings
        if (a == A || a == B || a == QUIT) page = Page::Home;
        return;
      }
      // installed by maj.ps1 once this menu has closed, the menu opened again after it
      if (a == A && maj(L"-Installer -Attendre " + std::to_wstring(GetCurrentProcessId()))) prep.reset(), quit = true;
      if (a == B || a == QUIT) update_later = true, page = Page::Home;
      return;
    }
    if (page == Page::Welcome) {
      if (a == A) choose_roms();
      if (a == B || a == QUIT) end_welcome();
      return;
    }
#endif
    if (page == Page::Home) {
      if (a == QUIT || a == B) quit = a == QUIT;
#if defined(_WIN32)
      if (games_count == 0) { if (a == Y) page = Page::Settings; if (a == A) choose_roms(); return; }
#else
      if (a == MODS) add_game();
      if (games_count == 0) { if (a == Y) page = Page::Settings; if (a == A) add_game(); return; }
#endif
      if (a == LEFT_ && selected > 0) --selected;
      if (a == RIGHT_ && selected + 1 < games_count) ++selected;
      if (a == UP && selected >= kColumns) selected -= kColumns;
      if (a == DOWN && selected / kColumns < (games_count - 1) / kColumns) selected = std::min(selected + kColumns, games_count - 1);
      if (a == A) launch(selected);
      if (a == Y) page = Page::Settings, option = option_top = 0; // (its list from the top, not where it was left)
      if (a == X) page = Page::Cheats, has_cheats = load_cheats(games[selected].title_id, cheats), cheat = cheat_top = 0;
#if defined(_WIN32)
      if (a == MODS) open_mods();
#endif
      keep_visible();
    } else if (page == Page::Cheats) {
      const int n = int(cheats.size());
      if (a == UP && cheat > 0) --cheat;
      if (a == DOWN && cheat + 1 < n) ++cheat;
      if (a == A && cheat < n) cheats[cheat].on = !cheats[cheat].on, save_cheats(games[selected].title_id, cheats);
      if (a == B || a == QUIT || a == X) page = Page::Home;
      cheat_top = std::clamp(cheat_top, std::max(0, cheat - kCheatRows + 1), cheat);
#if defined(_WIN32)
    } else if (page == Page::Mods) {
      const int n = int(mods.size());
      if (a == UP && mod > 0) --mod;
      if (a == DOWN && mod + 1 < n) ++mod;
      if (a == UP || a == DOWN) mod_moved = SDL_GetTicks();
      if (a == A && mod < n) {
        Mod& m = mods[mod];
        std::error_code e;
        if (!m.dir.empty()) { // installed: on or off, for the next launch
          if (m.on) std::ofstream{m.dir / "desactive"};
          else fs::remove(m.dir / "desactive", e);
          m.on = !fs::exists(m.dir / "desactive", e);
        } else if (!mods_run) {
          mods_installing = true, installing_id = m.id, installing_name = m.name;
          mods_command(L"installe " + tid_text(games[selected].title_id) + L" " + m.id);
        }
      }
      // an installation is waited for (cut, it would leave half a mod); the list is not
      if ((a == B || a == QUIT || a == MODS) && !mods_installing) mods_run.reset(), page = Page::Home;
      mod_top = std::clamp(mod_top, std::max(0, mod - kModRows + 1), mod);
#endif
    } else if (page == Page::Layout) { // the screens placed with the mouse
      if (a == Y) settings.placed = false, save_settings(settings); // back to the small screen's four settings
      if (a == A || a == B || a == X || a == QUIT) page = Page::Settings;
    } else if (page == Page::Settings) {
      const std::vector<int> rows = shown_choices(settings.choice);
      const int at = int(std::find(rows.begin(), rows.end(), option) - rows.begin());
      if (a == UP && at > 0) option = rows[at - 1];
      if (a == DOWN && at + 1 < int(rows.size())) option = rows[at + 1];
      if (a == LEFT_ || a == RIGHT_ || a == A) {
        const int n = int(kChoices_[option].values.size());
        settings.choice[option] = (settings.choice[option] + (a == LEFT_ ? n - 1 : 1)) % n;
        if (option >= SMALL_PLACE && option <= SWAP) settings.placed = false; // these say again where the screens go
        if (option == LANG) apply_language(settings);
        save_settings(settings);
      }
      if (a == X) page = Page::Layout;
#if defined(_WIN32)
      if (a == MODS) choose_roms();
      if (a == AMIIBO) choose_folder(picked_amiibo, settings.amiibo);
#endif
      if (a == B || a == QUIT || a == Y) page = Page::Home;
      const std::vector<int> now = shown_choices(settings.choice); // (the layout changed: its four came or went)
      const int row = int(std::find(now.begin(), now.end(), option) - now.begin());
      option_top = std::clamp(std::min(option_top, std::max(0, int(now.size()) - kOptionRows)), std::max(0, row - kOptionRows + 1), row);
    }
#if defined(_WIN32) || defined(__ANDROID__)
    else if (run) {
      if (!run->finished && (a == B || a == QUIT)) run->cancel();
      else if (run->finished && (a == A || a == B || a == QUIT)) back_home();
    } else if (a == A || a == B || a == QUIT) back_home(); // python could not start
#endif
  };
  // a finger dragged over a list scrolls it, a row at a time (issue #8: no controller, no way down the lists);
  // a setting's value changes when the finger lifts without having moved, not under a drag that began on it
  float drag_y = 0;
  bool pressed = false, dragged = false;
  Action lifted = NONE;
  auto touch = [&](float x, float y) { // console pixels of the bottom screen
    if (SDL_GetTicks() < deaf_until) return;
#if defined(_WIN32)
    if (page == Page::News || page == Page::Welcome) { // its buttons: A's on the left (alone, centred), B's on the right
      const bool one = page == Page::News && news_tag.empty();
      if (inside(x, y, one ? 90 : 20, 150, one ? 140 : 135, 44)) return act(A);
      if (!one && inside(x, y, 165, 150, 135, 44)) return act(B);
      return;
    }
#endif
    if (page == Page::Home) {
      if (inside(x, y, 236, 3, 78, 20)) return act(Y);
      if (inside(x, y, 152, 3, 78, 20)) return act(X);
      if (inside(x, y, 70, 3, 76, 20)) return act(MODS); // Windows: the mods; Android: a game added
#if defined(__ANDROID__)
      if (games_count == 0) return act(A);
#endif
      for (int i = top_row * kColumns; i < std::min(games_count, (top_row + kRows) * kColumns); ++i) {
        const float cx = 10 + i % kColumns * 60.f, cy = 32 + (i / kColumns - top_row) * 60.f;
        if (!inside(x, y, cx, cy, 60, 60)) continue;
        if (i == selected) return act(A); // as on the console: a touch chooses, a second one starts
        selected = i;
        return;
      }
    } else if (page == Page::Layout) {
      if (inside(x, y, 236, 3, 78, 20)) return act(B);
    } else if (page == Page::Settings) {
      if (inside(x, y, 236, 3, 78, 20)) return act(B);
      if (inside(x, y, 152, 3, 78, 20)) return act(X);
#if defined(_WIN32)
      if (inside(x, y, 6, 3, 66, 20)) return act(MODS);
      if (inside(x, y, 76, 3, 70, 20)) return act(AMIIBO);
#endif
      const std::vector<int> rows = shown_choices(settings.choice);
      const int i = option_top + int((y - 32) / 26);
      if (y >= 32 && y < 32 + kOptionRows * 26 && i < int(rows.size())) {
        option = rows[i];
        if (x >= 180) lifted = x < 245 ? LEFT_ : RIGHT_;
      }
    } else if (page == Page::Cheats) {
      if (inside(x, y, 236, 3, 78, 20)) return act(B);
      const int i = cheat_top + int((y - 32) / 30);
      if (y >= 32 && y < 32 + kCheatRows * 30 && i < int(cheats.size())) cheat = i, act(A);
    }
#if defined(_WIN32)
    else if (page == Page::Mods) {
      if (inside(x, y, 236, 3, 78, 20)) return act(B);
      const int i = mod_top + int((y - 32) / 30);
      // as for the games: a touch chooses, a second one acts (an installation is a download)
      if (y >= 32 && y < 32 + kModRows * 30 && i < int(mods.size())) i == mod ? act(A) : void(mod = i);
    }
    else act(run && !run->finished ? B : A);
#else
    else if (run && run->finished) act(A); // the preparation's end: back to the games
#endif
  };
  auto press = [&](float y) { pressed = true, dragged = false, drag_y = y, lifted = NONE; };
  auto slide = [&](float y) {
    const float step = page == Page::Home ? 60.f : page == Page::Settings ? 26.f : page == Page::Cheats || page == Page::Mods ? 30.f : 0.f;
    if (!pressed || !step) return;
    if (std::abs(y - drag_y) >= step / 2) dragged = true, lifted = NONE;
    for (; y - drag_y <= -step; drag_y -= step) act(DOWN); // the finger up: the list goes on below
    for (; y - drag_y >= step; drag_y += step) act(UP);
  };
  auto lift = [&] {
    if (pressed && !dragged && lifted != NONE) act(lifted);
    pressed = false, lifted = NONE;
  };

  // the layout page: the two screens drawn in the bottom screen's room (10, 34, 300 x 172) at `view` (scale, then
  // the corner), the one held by the mouse (-1 none) and where in it, or by its lower right corner (sized)
  float view[3] = {1, 0, 0};
  int held = -1;
  bool sizing = false;
  float held_x = 0, held_y = 0;
  auto look = [&] { // the scale and corner that show both screens whole
    float t[4], b[4];
    arrange(settings, t, b);
    const float x0 = std::min(t[0], b[0]), y0 = std::min(t[1], b[1]);
    const float x1 = std::max(t[0] + t[2], b[0] + b[2]), y1 = std::max(t[1] + t[3], b[1] + b[3]);
    view[0] = std::min(300 / std::max(1.f, x1 - x0), 172 / std::max(1.f, y1 - y0)) * 0.8f; // room left to move in
    view[1] = 160 - (x0 + x1) / 2 * view[0], view[2] = 120 - (y0 + y1) / 2 * view[0];
  };
  auto grab = [&](float x, float y) {
    if (y < 30 || y >= 212) return;
    look();
    if (!settings.placed) arrange(settings, settings.top, settings.bottom), settings.placed = true;
    for (int i = 0; i < kChoices_[LAYOUT].names.size() && i < 8; ++i)
      if (std::string(kChoices_[LAYOUT].names[i]) == "custom") settings.choice[LAYOUT] = i;
    // the smaller one first: over the other where they overlap
    const int order[2] = {settings.top[2] <= settings.bottom[2] ? 0 : 1, settings.top[2] <= settings.bottom[2] ? 1 : 0};
    for (int i : order) {
      const float* r = i ? settings.bottom : settings.top;
      const float rx = view[1] + r[0] * view[0], ry = view[2] + r[1] * view[0], rw = r[2] * view[0], rh = r[3] * view[0];
      if (!inside(x, y, rx, ry, rw, rh)) continue;
      held = i, sizing = x >= rx + rw - 9 && y >= ry + rh - 9, held_x = x - rx, held_y = y - ry;
      return;
    }
  };
  auto drag = [&](float x, float y) {
    if (held < 0) return;
    float* r = held ? settings.bottom : settings.top;
    const float native = held ? 320.f : 400.f;
    if (sizing) {
      r[2] = std::clamp((x - view[1]) / view[0] - r[0], native / 8, native * 2);
      r[3] = r[2] * 240 / native; // its own shape kept
    } else {
      r[0] = std::round((x - held_x - view[1]) / view[0]), r[1] = std::round((y - held_y - view[2]) / view[0]);
    }
  };
  SDL_Gamepad* pads[8] = {};
  int stick[2] = {}; // the left stick's last direction per axis (-1, 0, 1): one step per push
#if defined(_WIN32)
  const bool on_lower = false;
#else
  bool on_lower = false, lower_down = false; // the bottom screen drawn on the second display; touched there
  unsigned lower_presses = 0;
  {
    float u, v, pu, pv;
    ctrn_lower_touch(u, v, lower_presses, pu, pv);
  }
#endif
#if !defined(_WIN32)
  { // apprendre.txt (android.cpp: the game stopped at code not translated yet): that game prepared again with it, then
    // launched again; preparer.txt (a test, as jeu.txt is for a game): that game prepared again, then launched
    std::string name;
    for (const char* file : {"apprendre.txt", "preparer.txt"}) {
      std::ifstream wanted(g_base / file);
      if (!std::getline(wanted, name)) continue;
      std::getline(wanted, learn);
      for (std::string setting; std::getline(wanted, setting);) // apprendre.txt: the settings the game ran with
        if (const auto equals = setting.find('='); equals != std::string::npos)
          relaunch.emplace_back(setting.substr(0, equals), setting.substr(equals + 1));
      prepare_only = std::string(file) == "preparer.txt"; // a test: the app leaves once the game is prepared
      wanted.close();
      std::error_code e;
      fs::remove(g_base / file, e);
      for (int i = 0; i < games_count; ++i)
        if (games[i].name == name) games[i].ready = false, selected = i, launch(i);
      break;
    }
  }
#endif
  while (!quit) {
    SDL_Event e;
#if !defined(_WIN32)
    // the second display's touches come apart from SDL's events: looked at between them, as a mouse on the bottom screen
    if (on_lower) {
      float u = 0, v = 0, pu = 0, pv = 0;
      unsigned presses = 0;
      const bool down = ctrn_lower_touch(u, v, presses, pu, pv);
      const auto at = [](float uu, float vv) {
        return std::pair<float, float>{(uu * g_lower_at.bw - g_lower_at.ox) / g_lower_at.k, (vv * g_lower_at.bh - g_lower_at.oy) / g_lower_at.k};
      };
      const auto [x, y] = at(u, v);
      if (presses != lower_presses) { // a new press (perhaps already over): where it began
        lower_presses = presses;
        const auto [px, py] = at(pu, pv);
        touch(px, py);
        press(py);
        if (page == Page::Layout && down) grab(px, py);
      } else if (down && held >= 0) {
        drag(x, y);
      } else if (!down && lower_down && held >= 0) {
        held = -1, save_settings(settings);
      } else if (down) {
        slide(y);
      }
      if (!down && lower_down) lift();
      lower_down = down;
    }
#endif
    if (SDL_WaitEventTimeout(&e, page == Page::Launch ? 50 : on_lower ? 30 : 250)) do {
      if (e.type == SDL_EVENT_QUIT) act(QUIT), quit = true;
      if (e.type == SDL_EVENT_KEY_DOWN) {
        const SDL_Keycode k = e.key.key;
        if (e.key.repeat && k != SDLK_UP && k != SDLK_DOWN && k != SDLK_LEFT && k != SDLK_RIGHT) continue;
        // the keys of picanative's window too (X/Space = A, C/Shift = B, V = Y)
        act(k == SDLK_UP || k == SDLK_W ? UP : k == SDLK_DOWN || k == SDLK_S ? DOWN : k == SDLK_LEFT || k == SDLK_A ? LEFT_
            : k == SDLK_RIGHT || k == SDLK_D ? RIGHT_ : k == SDLK_RETURN || k == SDLK_KP_ENTER || k == SDLK_SPACE || k == SDLK_X || k == SDLK_J ? A
            : k == SDLK_BACKSPACE || k == SDLK_C || k == SDLK_K || k == SDLK_LSHIFT ? B : k == SDLK_TAB || k == SDLK_V || k == SDLK_I ? Y
            : k == SDLK_F2 || k == SDLK_U ? X
            : k == SDLK_F3 || k == SDLK_M ? MODS
            : k == SDLK_F4 ? AMIIBO
            : k == SDLK_ESCAPE || k == SDLK_AC_BACK ? (page == Page::Home ? QUIT : B) : NONE);
      }
      if (e.type == SDL_EVENT_GAMEPAD_ADDED)
        for (auto& p : pads) if (!p) { p = SDL_OpenGamepad(e.gdevice.which); break; }
      if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
        const int b = e.gbutton.button; // the console's layout, as picanative maps it: A east, B south
        act(b == SDL_GAMEPAD_BUTTON_DPAD_UP ? UP : b == SDL_GAMEPAD_BUTTON_DPAD_DOWN ? DOWN : b == SDL_GAMEPAD_BUTTON_DPAD_LEFT ? LEFT_
            : b == SDL_GAMEPAD_BUTTON_DPAD_RIGHT ? RIGHT_ : b == SDL_GAMEPAD_BUTTON_EAST || b == SDL_GAMEPAD_BUTTON_START ? A
            : b == SDL_GAMEPAD_BUTTON_SOUTH ? B : b == SDL_GAMEPAD_BUTTON_WEST ? Y
#if defined(_WIN32)
            : b == SDL_GAMEPAD_BUTTON_BACK ? Y
#else
            // the AYN Thor's pad gives its Back key (and Select) as this button: Back, as the page says
            : b == SDL_GAMEPAD_BUTTON_BACK ? (page == Page::Home ? QUIT : B)
#endif
            : b == SDL_GAMEPAD_BUTTON_NORTH ? X : b == SDL_GAMEPAD_BUTTON_LEFT_SHOULDER ? MODS
            : b == SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER ? AMIIBO : NONE);
      }
      if (e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION && e.gaxis.axis <= SDL_GAMEPAD_AXIS_LEFTY) {
        const int axis = e.gaxis.axis, now = e.gaxis.value > 16000 ? 1 : e.gaxis.value < -16000 ? -1 : 0;
        if (now && now != stick[axis]) act(axis == SDL_GAMEPAD_AXIS_LEFTX ? (now < 0 ? LEFT_ : RIGHT_) : (now < 0 ? UP : DOWN));
        stick[axis] = now;
      }
      if (on_lower && (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_MOTION)) continue; // this display: the top screen only
      if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN && e.button.button == SDL_BUTTON_LEFT) {
        SDL_ConvertEventToRenderCoordinates(g_renderer, &e);
        touch((e.button.x - g_x[BOTTOM]) / g_k, (e.button.y - g_y[BOTTOM]) / g_k);
        press((e.button.y - g_y[BOTTOM]) / g_k);
        if (page == Page::Layout) grab((e.button.x - g_x[BOTTOM]) / g_k, (e.button.y - g_y[BOTTOM]) / g_k);
      }
      if (e.type == SDL_EVENT_MOUSE_MOTION && held >= 0) {
        SDL_ConvertEventToRenderCoordinates(g_renderer, &e);
        drag((e.motion.x - g_x[BOTTOM]) / g_k, (e.motion.y - g_y[BOTTOM]) / g_k);
      }
      if (e.type == SDL_EVENT_MOUSE_MOTION && held < 0 && (e.motion.state & SDL_BUTTON_LMASK)) {
        SDL_ConvertEventToRenderCoordinates(g_renderer, &e);
        slide((e.motion.y - g_y[BOTTOM]) / g_k);
      }
      if (e.type == SDL_EVENT_MOUSE_BUTTON_UP && e.button.button == SDL_BUTTON_LEFT) lift();
      if (e.type == SDL_EVENT_MOUSE_BUTTON_UP && held >= 0) held = -1, save_settings(settings);
      if (e.type == SDL_EVENT_MOUSE_WHEEL && (page == Page::Home || page == Page::Settings || page == Page::Cheats || page == Page::Mods)) act(e.wheel.y > 0 ? UP : e.wheel.y < 0 ? DOWN : NONE);
    } while (!quit && SDL_PollEvent(&e));

#if defined(_WIN32)
    // the game: its window found, the menu steps aside; the launcher stopped, it comes back
    if (run && page == Page::Launch) {
      if (!run->finished && SDL_GetTicks() - last_window_check > 250) {
        last_window_check = SDL_GetTicks();
        const bool open = run->game_window(), hidden = SDL_GetWindowFlags(window) & SDL_WINDOW_HIDDEN;
        if (open && !hidden) run->window_seen = true, SDL_HideWindow(window);
        // the game stopped but ctrn.py goes on (it learnt an address: a rebuild, then the game again)
        if (!open && hidden) SDL_ShowWindow(window);
      }
      if (run->poll() && (SDL_GetWindowFlags(window) & SDL_WINDOW_HIDDEN)) {
        SDL_ShowWindow(window);
        SDL_RaiseWindow(window);
        deaf_until = SDL_GetTicks() + 400; // the key that closed the game
      }
      if (run->finished && run->then_play && !run->cancelled && run->code == 0) {
        games[running].ready = is_ready(games[running].title_id), games[running].warm = games[running].ready && is_warm(games[running].title_id);
        launch(running); // prepared: the game itself now
      } else if (run->finished && (run->cancelled || (run->window_seen && run->code == 0))) back_home();
    }
    // the games not ready yet, prepared one at a time while the menu waits: the module built and the GPU pipelines
    // compiled, as at a first launch, so that the game starts at once when chosen. Stopped while a game runs.
    if (prep && prep->poll()) {
      for (Game& g : games)
        if (g.title_id == prep_tid) g.ready = is_ready(g.title_id), g.warm = g.ready && is_warm(g.title_id);
      prep.reset();
    }
    if (!run && SDL_GetTicks() - last_scan > 3000) last_scan = SDL_GetTicks(), look_for_new_games(), look_for_update();
    {
      std::lock_guard<std::mutex> hold(picked.lock);
      if (picked.done) {
        picked.done = false;
        if (!picked.folder.empty()) use_roms(picked.folder);
        if (!picked.folder.empty() && page == Page::Welcome) end_welcome();
      }
    }
#if defined(__ANDROID__)
    {
      std::lock_guard<std::mutex> hold(adding.lock);
      if (adding.picked && adding.state != 1) {
        adding.picked = false, adding.done = 0, adding.size = 0, adding.state = 1;
        std::thread(copy_game, &adding, adding.uri).detach(); // (one at a time: state 1 until it ends)
      }
    }
    if (adding.state == 2) { // the games read again, the one added chosen
      adding.state = 0;
      for (Game& g : games) if (g.texture) SDL_DestroyTexture(g.texture);
      games = find_games(settings.roms);
      for (Game& g : games)
        if (!g.icon.empty()) {
          g.texture = SDL_CreateTexture(g_renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, 48, 48);
          SDL_UpdateTexture(g.texture, nullptr, g.icon.data(), 48 * 4);
        }
      games_count = int(games.size()), selected = top_row = 0;
    }
#endif
    {
      std::lock_guard<std::mutex> hold(picked_amiibo.lock);
      if (picked_amiibo.done && !picked_amiibo.folder.empty()) settings.amiibo = picked_amiibo.folder, save_settings(settings);
      picked_amiibo.done = false;
    }
    if (!run && !prep)
      for (Game& g : games)
        if (!g.encrypted && !g.tried && (!g.ready || !g.warm)) {
          g.tried = true, prep_tid = g.title_id;
          prep = std::make_unique<Run>();
          if (!prep->begin(ctrn_command(g) + L" --build-only", root, true, cache_dir() / run_log_name(g.title_id, true))) prep.reset();
          break;
        }
    // tools/mods.py done: GameBanana's list (« mod<tab>id<tab>name<tab>category<tab>likes<tab>author » lines) or an
    // installation; its last « [mods] » line says how it went
    if (mods_run && mods_run->poll()) {
      std::vector<std::wstring> lines;
      {
        std::lock_guard<std::mutex> hold(mods_run->lock);
        lines = mods_run->recent;
      }
      std::vector<Mod> found;
      std::wstring last;
      for (const std::wstring& l : lines) {
        if (l.starts_with(L"[mods] ")) last = l.substr(7);
        if (!l.starts_with(L"mod\t")) continue;
        std::vector<std::wstring> f;
        for (size_t at = 4;;) {
          const size_t end = l.find(L'\t', at);
          f.push_back(l.substr(at, end == std::wstring::npos ? end : end - at));
          if (end == std::wstring::npos) break;
          at = end + 1;
        }
        if (f.size() >= 5) found.push_back({f[0], f[1], f[2] + L" · " + f[3] + tr(L" j'aime · par ") + f[4]});
      }
      if (!mods_installing) online = found;
      const bool installed = mods_installing && mods_run->code == 0;
      mods_failed = mods_run->code != 0;
      wchar_t done[400];
      swprintf(done, 400, tr(L"Installé : %ls, pris en compte au prochain lancement"), installing_name.c_str());
      mods_note = installed ? done
                  : !last.empty() ? last : tr(L"échec : tools/mods.py s'est arrêté sans rien dire");
      mods_installing = false;
      mods_run.reset();
      merge_mods();
      for (int i = 0; installed && i < int(mods.size()); ++i)
        if (mods[i].id == installing_id && !mods[i].dir.empty()) mod = i;
      mod_top = std::clamp(mod_top, std::max(0, mod - kModRows + 1), mod);
    }
    if (preview_run && preview_run->poll()) {
      std::vector<std::wstring> lines;
      {
        std::lock_guard<std::mutex> hold(preview_run->lock);
        lines = preview_run->recent;
      }
      Preview p;
      for (const std::wstring& l : lines) {
        if (l.starts_with(L"image\t")) p.image = load_picture(l.substr(6), p.w, p.h);
        else if (l.starts_with(L"resume\t")) p.summary = l.substr(7);
        else if (l.starts_with(L"texte\t")) p.text += (p.text.empty() ? L"" : L"   ") + l.substr(6);
      }
      previews[preview_id] = p; // also when it failed (no network): not asked again while the menu is open
      preview_run.reset();
    }
    if (page == Page::Mods && !preview_run && mod < int(mods.size()) && SDL_GetTicks() - mod_moved > 300) {
      const std::wstring& id = mods[mod].id;
      if (!id.empty() && id.find_first_not_of(L"0123456789") == std::wstring::npos && !previews.count(id)) {
        preview_id = id;
        preview_run = std::make_unique<Run>();
        if (!preview_run->begin(python + L" -u \"" + (root / "tools" / "mods.py").wstring() + L"\" apercu " + id, root))
          preview_run.reset(), previews[id] = {};
      }
    }
#else
    if (run && run->poll() && run->then_play && !run->cancelled && run->code == 0 && !quit) {
      games[running].ready = true;
      if (prepare_only) quit = true; // (no game chosen: the app leaves)
      else launch(running); // prepared: the game itself now
    }
#endif
    if (SDL_GetWindowFlags(window) & SDL_WINDOW_HIDDEN) continue;

    int w = 0, h = 0;
    SDL_GetCurrentRenderOutputSize(g_renderer, &w, &h);
#if !defined(_WIN32)
    // the AYN Thor: the bottom screen on the second display, as in the games, and the top one alone on this one. Both
    // drawn as ever into a picture of the two (the top one at this display's size), then shared out
    ANativeWindow* lower = ctrn_lower_window();
    static SDL_Texture* both = nullptr;
    if (lower) {
      const float kt = std::min(w / 400.f, h / 240.f);
      const int bw = int(400 * kt), bh = int(480 * kt);
      if (!both || both->w != bw || both->h != bh) {
        if (both) SDL_DestroyTexture(both);
        both = SDL_CreateTexture(g_renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_TARGET, bw, bh);
      }
      if (both && SDL_SetRenderTarget(g_renderer, both)) w = bw, h = bh;
      else ANativeWindow_release(lower), lower = nullptr;
    }
    on_lower = lower != nullptr;
#endif
    const float k = std::min(w / 400.f, h / 480.f);
    if (k != g_k) g_texts.clear(), g_k = k;
    g_x[TOP] = (w - 400 * k) / 2, g_x[BOTTOM] = (w - 320 * k) / 2;
    g_y[TOP] = (h - 480 * k) / 2, g_y[BOTTOM] = g_y[TOP] + 240 * k;
    SDL_SetRenderDrawColor(g_renderer, 0x23, 0x27, 0x2D, 255);
    SDL_RenderClear(g_renderer);
    top_background();

    if (page == Page::Home) {
      if (games.empty()) {
        text(TOP, 200, 80, tr(L"Aucun jeu trouvé"), {20, kInk, true, false, false, CENTER});
#if defined(__ANDROID__)
        text(TOP, 30, 115, tr(L"Touchez « Ajouter » (ou A) et choisissez une ROM 3DS déchiffrée (.3ds, .cci) : "
                              L"elle est copiée dans l'application."), {12, kMuted, false, false, true}, 340);
#else
        wchar_t where[2048];
        swprintf(where, 2048, tr(L"Les ROM .3ds déchiffrées sont cherchées dans : %ls (réglage « roms » de %ls)."), settings.roms.c_str(),
                 settings_path().wstring().c_str());
        text(TOP, 30, 115, where, {12, kMuted, false, false, true}, 340);
#endif
#if defined(_WIN32)
        text(TOP, 200, 190, tr(L"A : choisir le dossier des ROM"), {13, kAccent, true, false, false, CENTER});
#endif
      } else {
        const Game& g = games[selected];
        game_card(g, 34);
        if (g.encrypted) chip(180, 0xD32F2F, tr(L"ROM chiffrée : déchiffrez-la d'abord pour la jouer."));
#if defined(_WIN32)
        else if (prep && prep_tid == g.title_id) chip(180, 0x1E88E5, tr(L"Préparation en arrière-plan : ") + prep_status());
        else if (g.ready && g.warm) chip(180, 0x2E9D4A, tr(L"Prêt à jouer"));
        else if (g.tried) chip(180, 0xD32F2F, tr(L"La préparation a échoué : lancez-le pour en voir la raison."));
        else if (g.ready) chip(180, 0xEF8A17, tr(L"Shaders à compiler : préparation en arrière-plan bientôt."));
        else chip(180, 0xEF8A17, tr(L"Pas encore préparé : traduction et compilation en arrière-plan bientôt."));
#else
        else if (g.ready) chip(180, 0x2E9D4A, tr(L"Prêt à jouer"));
        else chip(180, 0xD32F2F, tr(L"Le module de ce jeu n'est pas dans l'application."));
#endif
        text(TOP, 26, 200, g.rom.filename().wstring(), {10, kMuted}, 356);
#if defined(_WIN32)
        if (prep && prep_tid != g.title_id)
          for (const Game& o : games)
            if (o.title_id == prep_tid) text(TOP, 26, 216, tr(L"En arrière-plan : ") + o.title + L", " + prep_status(), {10, kMuted}, 356);
#endif
      }
      wchar_t heading[64];
      swprintf(heading, 64, tr(L"Jeux (%d)"), games_count);
#if defined(_WIN32)
      bottom_bars(heading, tr(L"Réglages"), tr(L"A : jouer     X / F2 : codes     L / F3 : mods     Y / Tab : réglages"));
      if (games_count) {
        fill(BOTTOM, 70, 3, 76, 20, 0xFFFFFF);
        frame(BOTTOM, 70, 3, 76, 20, 1, 0xAEB8C4);
        text(BOTTOM, 108, 5, tr(L"Mods"), {12, kInk, false, false, false, CENTER});
#else
      bottom_bars(heading, tr(L"Réglages"), tr(L"A : jouer     X : codes     L : ajouter     Y : réglages"));
      if (adding.state == 1) {
        wchar_t t[120];
        swprintf(t, 120, tr(L"Copie du jeu dans l'application : %d %%"), adding.size ? int(adding.done * 100 / adding.size) : 0);
        chip(196, 0xEF8A17, t);
      } else if (adding.state == 3) {
        std::lock_guard<std::mutex> hold(adding.lock);
        chip(196, 0xD32F2F, tr(L"Jeu non ajouté : ") + adding.why);
      }
      fill(BOTTOM, 70, 3, 76, 20, 0xFFFFFF);
      frame(BOTTOM, 70, 3, 76, 20, 1, 0xAEB8C4);
      text(BOTTOM, 108, 5, tr(L"Ajouter"), {12, kInk, false, false, false, CENTER});
      if (games_count) {
#endif
        fill(BOTTOM, 152, 3, 78, 20, 0xFFFFFF);
        frame(BOTTOM, 152, 3, 78, 20, 1, 0xAEB8C4);
        text(BOTTOM, 191, 5, tr(L"Codes"), {12, kInk, false, false, false, CENTER});
      }
      for (int i = top_row * kColumns; i < std::min(games_count, (top_row + kRows) * kColumns); ++i) {
        const float cx = 10 + i % kColumns * 60.f, cy = 32 + (i / kColumns - top_row) * 60.f;
        if (i == selected) fill(BOTTOM, cx + 2, cy + 2, 56, 56, kAccent);
        fill(BOTTOM, cx + 5, cy + 5, 50, 50, 0xFFFFFF);
        icon(BOTTOM, games[i], cx + 6, cy + 6, 48);
        if (games[i].encrypted || !games[i].ready) fill(BOTTOM, cx + 47, cy + 47, 7, 7, games[i].encrypted ? 0xD32F2F : 0xEF8A17);
      }
      const int rows = (games_count + kColumns - 1) / kColumns;
      if (rows > kRows) {
        fill(BOTTOM, 314, 32, 3, 180, 0xC9D0D8);
        fill(BOTTOM, 314, 32 + 180.f * top_row / rows, 3, 180.f * kRows / rows, 0x8A96A3);
      }
    } else if (page == Page::Settings) {
      text(TOP, 22, 28, tr(L"Réglages"), {20, kInk, true});
      fill(TOP, 16, 62, 368, 112, 0xFFFFFF);
      text(TOP, 28, 72, tr(kChoices_[option].label), {14, kInk, true});
      text(TOP, 28, 94, tr(kChoices_[option].about), {12, 0x3B4552, false, false, true}, 344);
#if defined(_WIN32)
      text(TOP, 22, 177, tr(L"Pris en compte au prochain lancement d'un jeu ; en jeu, F1 ouvre ces réglages. Tout désactivé : "
                            L"le jeu tel qu'il est sur la console."), {11, kMuted, false, false, true}, 356);
      bottom_bars(L"", tr(L"Retour"), tr(L"↑ ↓ : choisir      ← → : changer      B / Échap : retour"));
#else
      text(TOP, 22, 186, tr(L"Pris en compte au prochain lancement d'un jeu. Tout désactivé : le jeu tel qu'il est sur la console."),
           {11, kMuted, false, false, true}, 356);
      bottom_bars(tr(L"Réglages"), tr(L"Retour"), tr(L"↑ ↓ : choisir      ← → : changer      B : retour"));
#endif
      fill(BOTTOM, 152, 3, 78, 20, 0xFFFFFF);
      frame(BOTTOM, 152, 3, 78, 20, 1, 0xAEB8C4);
      text(BOTTOM, 191, 5, tr(L"Placer"), {12, kInk, false, false, false, CENTER});
#if defined(_WIN32)
      fill(BOTTOM, 6, 3, 66, 20, 0xFFFFFF);
      frame(BOTTOM, 6, 3, 66, 20, 1, 0xAEB8C4);
      text(BOTTOM, 39, 5, L"ROM", {12, kInk, false, false, false, CENTER}, 60);
      fill(BOTTOM, 76, 3, 70, 20, 0xFFFFFF);
      frame(BOTTOM, 76, 3, 70, 20, 1, 0xAEB8C4);
      text(BOTTOM, 111, 5, L"amiibo", {12, kInk, false, false, false, CENTER}, 64);
      text(TOP, 22, 207, tr(L"Dossier des ROM (L / F3 pour le changer) : ") + path_end(settings.roms, 28), {10, kMuted}, 356);
      text(TOP, 22, 221, tr(L"Dossier des amiibo (R / F4 pour le changer) : ") + path_end(settings.amiibo, 28), {10, kMuted}, 356);
#endif
      const std::vector<int> rows = shown_choices(settings.choice);
      for (int r = option_top; r < std::min<int>(int(rows.size()), option_top + kOptionRows); ++r) {
        const int i = rows[r];
        const float y = 32 + (r - option_top) * 26.f;
        fill(BOTTOM, 6, y, 306, 24, 0xFFFFFF);
        if (i == option) frame(BOTTOM, 6, y, 306, 24, 2, kAccent);
        text(BOTTOM, 14, y + 5, tr(kChoices_[i].label), {11.5f, kInk, true}, 166);
        text(BOTTOM, 186, y + 2, L"‹", {15, i == option ? kAccent : kMuted, true});
        text(BOTTOM, 246, y + 5, tr(kChoices_[i].values[settings.choice[i]]), {11.5f, settings.choice[i] && i != LAYOUT ? kAccent : kInk,
             false, false, false, CENTER}, 104);
        text(BOTTOM, 302, y + 2, L"›", {15, i == option ? kAccent : kMuted, true, false, false, RIGHT});
      }
      fill(BOTTOM, 315, 32, 2, 180, 0xC9D0D8);
      fill(BOTTOM, 315, 32 + 180.f * option_top / int(rows.size()), 2, 180.f * kOptionRows / int(rows.size()), 0x8A96A3);
#if defined(_WIN32)
    } else if (page == Page::News || page == Page::Welcome) {
      const bool offer = page == Page::News && !news_tag.empty(), one = page == Page::News && !offer;
      wchar_t title[160];
      if (page == Page::Welcome) swprintf(title, 160, L"%ls", tr(L"Bienvenue dans ctrnative"));
      else if (offer) swprintf(title, 160, tr(L"Mise à jour disponible : %ls"), news_tag.c_str());
      else swprintf(title, 160, tr(L"Nouveautés de la version %ls"), widen(kVersion ? kVersion : "").c_str());
      text(TOP, 22, 26, title, {17, kInk, true}, 356);
      if (page == Page::Welcome) {
        text(TOP, 22, 56, tr(L"Où sont vos jeux ? Choisissez le dossier qui contient vos ROM 3DS déchiffrées (.3ds, .cci). "
                              L"Vous pourrez le changer dans les réglages."), {12, kInk, false, false, true}, 356);
        text(TOP, 22, 120, tr(L"Dossier actuel : "), {12, kMuted});
        text(TOP, 22, 138, path_end(settings.roms, 44), {12, kInk, true}, 356);
      }
      else text(TOP, 22, 52, news.empty() ? std::wstring(tr(L"(pas de description)")) : news, {11, kInk, false, false, true}, 362);
      bottom_bars(page == Page::Welcome ? tr(L"Premier lancement") : tr(L"Mise à jour"), L"",
                  offer ? tr(L"A : installer maintenant     B : plus tard") : one ? tr(L"A : continuer")
                        : tr(L"A : choisir le dossier     B : garder ce dossier"));
      if (offer) text(BOTTOM, 160, 60, tr(L"Le menu se ferme pendant l'installation, puis se rouvre tout seul."),
                      {11.5f, kInk, false, false, true, CENTER}, 280);
      const auto button = [](float x, float w, const std::wstring& label, bool main) {
        fill(BOTTOM, x, 150, w, 44, main ? kAccent : 0xFFFFFF);
        frame(BOTTOM, x, 150, w, 44, 1, main ? kAccent : 0xAEB8C4);
        text(BOTTOM, x + w / 2, 162, label, {13, main ? 0xFFFFFF : kInk, true, false, false, CENTER}, int(w) - 8);
      };
      if (one) button(90, 140, tr(L"Continuer"), true);
      else {
        button(20, 135, offer ? tr(L"Installer") : tr(L"Choisir le dossier"), true);
        button(165, 135, offer ? tr(L"Plus tard") : tr(L"Garder ce dossier"), false);
      }
#endif
    } else if (page == Page::Layout) {
      text(TOP, 22, 28, tr(L"Disposition personnalisée"), {20, kInk, true});
      fill(TOP, 16, 62, 368, 112, 0xFFFFFF);
      text(TOP, 28, 72, tr(L"Placer les écrans à la souris"), {14, kInk, true});
      text(TOP, 28, 94, tr(L"Glissez un écran pour le déplacer ; tirez son coin en bas à droite pour changer sa taille. "
                           L"Seule compte leur place l'un par rapport à l'autre : en jeu, l'ensemble remplit la fenêtre."),
           {12, 0x3B4552, false, false, true}, 344);
      text(TOP, 22, 186, settings.placed ? tr(L"Placés à la souris. Y : revenir aux quatre réglages du petit écran.")
                                         : tr(L"Pas encore placés à la souris : ce sont les quatre réglages du petit écran."),
           {11, kMuted, false, false, true}, 356);
      bottom_bars(tr(L"Placement"), tr(L"Retour"), tr(L"Glisser : déplacer     coin : taille     Y : réinitialiser     B : retour"));
      if (held < 0) look();
      float rects[2][4];
      arrange(settings, rects[0], rects[1]);
      const int first = rects[0][2] <= rects[1][2] ? 1 : 0; // the larger one below
      for (int n = 0; n < 2; ++n) {
        const int i = n ? 1 - first : first;
        const float x = view[1] + rects[i][0] * view[0], y = view[2] + rects[i][1] * view[0];
        const float w = rects[i][2] * view[0], h = rects[i][3] * view[0];
        fill(BOTTOM, x, y, w, h, i ? 0xF2B766 : 0x7DB7EE);
        frame(BOTTOM, x, y, w, h, i == held ? 2.f : 1.f, i == held ? kAccent : kInk);
        fill(BOTTOM, x + w - 7, y + h - 7, 7, 7, kInk);
        text(BOTTOM, x + w / 2, y + h / 2 - 7, i ? tr(L"Bas") : tr(L"Haut"), {11, kInk, true, false, false, CENTER});
      }
    } else if (page == Page::Cheats) {
      const Game& g = games[selected];
      game_card(g, 30);
      const int on = int(std::count_if(cheats.begin(), cheats.end(), [](const Cheat& c) { return c.on; }));
      wchar_t t[120];
      if (!has_cheats) {
        chip(170, 0xEF8A17, tr(L"Aucun fichier de codes pour ce jeu. Placez-le ici :"));
        const fs::path p = cheats_path(g.title_id, "txt"); // folder and name apart: a path has no space to wrap at
#if defined(__ANDROID__)
        // as a file manager shows it (without the storage's own root, which made the line too long to read whole)
        std::wstring folder = p.parent_path().wstring() + L"/";
        if (const std::wstring root = L"/storage/emulated/0/"; folder.rfind(root, 0) == 0) folder.erase(0, root.size());
        text(TOP, 40, 186, folder, {10.5f, kInk, false, true}, 344);
#else
        text(TOP, 40, 186, p.parent_path().wstring() + L"\\", {10.5f, kInk, false, true}, 344);
#endif
        text(TOP, 40, 200, p.filename().wstring(), {10.5f, kInk, true, true}, 344);
        text(TOP, 40, 217, tr(L"Format Luma3DS : [Nom du code] puis des lignes XXXXXXXX YYYYYYYY"), {10, kMuted}, 344);
      } else {
        if (on) swprintf(t, 120, tr(on > 1 ? L"%d codes actifs sur %d, au prochain lancement" : L"%d code actif sur %d, au prochain lancement"),
                         on, int(cheats.size()));
        else swprintf(t, 120, tr(cheats.size() > 1 ? L"Aucun code actif : le jeu d'origine (%d codes dans le fichier)"
                                                   : L"Aucun code actif : le jeu d'origine (%d code dans le fichier)"), int(cheats.size()));
        chip(170, on ? 0xEF8A17 : 0x2E9D4A, t);
        text(TOP, 40, 190, cheats_path(g.title_id, "txt").wstring(), {10, kMuted}, 344);
      }
      wchar_t heading[64];
      swprintf(heading, 64, tr(L"Codes (%d)"), int(cheats.size()));
      bottom_bars(heading, tr(L"Retour"), tr(L"↑ ↓ : choisir      A / Entrée : cocher      B / Échap : retour"));
      if (has_cheats && cheats.empty()) text(BOTTOM, 160, 100, tr(L"Le fichier ne contient aucun « [Nom] »."), {12, kMuted, false, false, false, CENTER});
      for (int i = cheat_top; i < std::min(int(cheats.size()), cheat_top + kCheatRows); ++i) {
        const float y = 32 + (i - cheat_top) * 30.f;
        fill(BOTTOM, 6, y, 308, 27, 0xFFFFFF);
        if (i == cheat) frame(BOTTOM, 6, y, 308, 27, 2, kAccent);
        frame(BOTTOM, 14, y + 7, 13, 13, 1.5f, cheats[i].on ? kAccent : 0x8A96A3);
        if (cheats[i].on) fill(BOTTOM, 17, y + 10, 7, 7, kAccent);
        text(BOTTOM, 36, y + 6, widen(cheats[i].name), {12, kInk, cheats[i].on}, 220);
        swprintf(t, 120, tr(cheats[i].lines > 1 ? L"%d lignes" : L"%d ligne"), cheats[i].lines);
        text(BOTTOM, 306, y + 7, t, {10, kMuted, false, false, false, RIGHT});
      }
      if (int(cheats.size()) > kCheatRows) {
        fill(BOTTOM, 316, 32, 2, 180, 0xC9D0D8);
        fill(BOTTOM, 316, 32 + 180.f * cheat_top / cheats.size(), 2, 180.f * kCheatRows / cheats.size(), 0x8A96A3);
      }
    }
#if defined(_WIN32)
    else if (page == Page::Mods) {
      const Game& g = games[selected];
      // the chosen mod: its name, its picture (180 x 120 at most, its shape kept), what it is, its description
      if (mod >= int(mods.size())) game_card(g, 30);
      else {
        const Mod& m = mods[mod];
        const auto found = previews.find(m.id);
        const Preview* p = found != previews.end() ? &found->second : nullptr;
        text(TOP, 12, 22, m.name, {15, kInk, true}, 376);
        fill(TOP, 12, 46, 180, 120, 0xFFFFFF);
        if (p && p->image) {
          const float k = std::min(180.f / p->w, 120.f / p->h), pw = p->w * k, ph = p->h * k;
          const SDL_FRect r = to_pixels(TOP, 12 + (180 - pw) / 2, 46 + (120 - ph) / 2, pw, ph);
          SDL_RenderTexture(g_renderer, p->image, nullptr, &r);
        } else text(TOP, 102, 94, p ? L"—" : L"…", {18, kMuted, false, false, false, CENTER});
        frame(TOP, 12, 46, 180, 120, 1, 0xC9D0D8);
        const float dy = text(TOP, 12, 170, m.dir.empty() ? m.detail : (m.on ? tr(L"Activé : ") : tr(L"Désactivé : ")) + m.detail,
                              {10, kMuted, false, false, true}, 180);
        if (m.dir.empty()) text(TOP, 12, 170 + dy, tr(L"A : installer"), {10, kAccent, true}, 180);
        float y = 46;
        if (p && !p->summary.empty() && p->summary != m.name) y += text(TOP, 202, y, p->summary, {11.5f, kInk, true, false, true}, 186) + 3;
        std::wstring about = !p ? tr(L"Chargement de l'aperçu…") : p->text.empty() ? tr(L"Pas de description pour ce mod.") : p->text;
        if (about.size() > 330) about = about.substr(0, std::min(about.size(), about.rfind(L' ', 330))) + L"…";
        text(TOP, 202, y, about, {10, 0x3B4552, false, false, true}, 186);
      }
      std::wstring last;
      if (mods_run) {
        std::lock_guard<std::mutex> hold(mods_run->lock);
        for (const std::wstring& l : mods_run->recent) if (l.starts_with(L"[mods] ")) last = l.substr(7);
      }
      wchar_t installing[400];
      swprintf(installing, 400, tr(L"Installation de %ls : %ls"), installing_name.c_str(), last.empty() ? tr(L"démarrage") : last.c_str());
      const float status_y = mod < int(mods.size()) ? 212 : 170;
      if (mods_run) chip(status_y, kAccent, mods_installing ? installing : tr(L"Recherche des mods du jeu sur GameBanana…"));
      else if (!mods_note.empty()) chip(status_y, mods_failed ? 0xD32F2F : online.empty() ? 0xEF8A17 : 0x2E9D4A, mods_note);
      const int count = int(std::count_if(mods.begin(), mods.end(), [](const Mod& m) { return !m.dir.empty(); }));
      wchar_t heading[64];
      swprintf(heading, 64, tr(count > 1 ? L"Mods (%d installés)" : L"Mods (%d installé)"), count);
      bottom_bars(heading, tr(L"Retour"), tr(L"↑ ↓ : choisir      A / Entrée : activer, installer      B / Échap : retour"));
      if (mods.empty() && !mods_run) text(BOTTOM, 160, 100, tr(L"Aucun mod pour ce jeu."), {12, kMuted, false, false, false, CENTER});
      for (int i = mod_top; i < std::min(int(mods.size()), mod_top + kModRows); ++i) {
        const float y = 32 + (i - mod_top) * 30.f;
        const Mod& m = mods[i];
        fill(BOTTOM, 6, y, 308, 27, 0xFFFFFF);
        if (i == mod) frame(BOTTOM, 6, y, 308, 27, 2, kAccent);
        if (!m.dir.empty()) {
          frame(BOTTOM, 14, y + 7, 13, 13, 1.5f, m.on ? kAccent : 0x8A96A3);
          if (m.on) fill(BOTTOM, 17, y + 10, 7, 7, kAccent);
        } else text(BOTTOM, 20, y + 4, L"+", {15, 0x8A96A3, true, false, false, CENTER});
        text(BOTTOM, 36, y + 6, m.name, {12, kInk, !m.dir.empty() && m.on}, 220);
        text(BOTTOM, 306, y + 7, m.dir.empty() ? L"GameBanana" : tr(L"installé"), {10, kMuted, false, false, false, RIGHT});
      }
      if (int(mods.size()) > kModRows) {
        fill(BOTTOM, 316, 32, 2, 180, 0xC9D0D8);
        fill(BOTTOM, 316, 32 + 180.f * mod_top / mods.size(), 2, 180.f * kModRows / mods.size(), 0x8A96A3);
      }
    }
#endif
#if defined(_WIN32) || defined(__ANDROID__)
    else if (running >= 0) {
      const Game& g = games[running];
      game_card(g, 30);
      std::vector<std::wstring> lines;
      Run::Phase phase = Run::STARTING;
      bool built = false;
      int to_compile = 0, compiled = 0;
      {
        std::lock_guard<std::mutex> hold(run->lock);
        lines = run->recent, phase = run->phase, built = run->built, to_compile = run->to_compile, compiled = run->compiled;
      }
      const uint64_t s = (SDL_GetTicks() - run->start) / 1000;
      wchar_t t[200];
      if (!error.empty()) chip(176, 0xD32F2F, error);
      else if (run->finished) {
#if defined(_WIN32)
        swprintf(t, 200, tr(L"Le jeu s'est arrêté (code %lu) : voir la sortie ci-dessous."), run->code);
        chip(176, 0xD32F2F, t);
        text(TOP, 26, 200, L"%LOCALAPPDATA%\\ctrnative\\" + run_log_name(g.title_id), {10, kMuted, false, true}, 348);
#else
        swprintf(t, 200, tr(L"La préparation a échoué (code %lu) : voir la sortie ci-dessous."), run->code);
        chip(176, 0xD32F2F, t);
        text(TOP, 26, 200, (g_base / "preparation.log").wstring(), {10, kMuted, false, true}, 348);
#endif
      } else if (built && phase != Run::PLAYING) {
        // the preparation (a first launch, or a module out of date): its step, a bar, the time left
        static const wchar_t* steps[] = {L"Lecture du code du jeu", L"Traduction du code du jeu en C (1/3)", L"Compilation du jeu (2/3)",
                                         L"Édition des liens (2/3)", L"Traduction des shaders (3/3)",
                                         L"Compilation des shaders pour la carte graphique (3/3)"};
        chip(170, 0xEF8A17, tr(steps[phase]));
        swprintf(t, 200, L"%llu:%02llu", s / 60, s % 60);
        text(TOP, 374, 170, t, {12, kMuted, false, false, false, RIGHT});
        float share = 0;
        int left = -1;
        run->progress(share, left);
        fill(TOP, 26, 190, 348, 10, 0xC9D0D8);
        if (share >= 0) fill(TOP, 26, 190, 348 * share, 10, kAccent);
        else { // not measurable: a block going to and fro
          const float at = std::abs(float((SDL_GetTicks() / 8) % 560) - 280) / 280;
          fill(TOP, 26 + at * 278, 190, 70, 10, kAccent);
        }
        std::wstring detail;
        if (phase == Run::COMPILING) {
          swprintf(t, 200, tr(L"%d %%  ·  %d / %d fichiers"), int(share * 100), compiled, to_compile), detail = t;
          if (left >= 0) {
            swprintf(t, 200, left >= 60 ? tr(L"  ·  reste environ %d min %02d s") : tr(L"  ·  reste environ %d s"), left >= 60 ? left / 60 : left, left % 60);
            detail += t;
          } else detail += tr(L"  ·  estimation du temps restant…");
        } else if (phase == Run::WARMING && share >= 0) {
          int done = 0, total = 0;
          {
            std::lock_guard<std::mutex> hold(run->lock);
            done = run->warm_done, total = run->warm_total;
          }
          swprintf(t, 200, L"%d %%  ·  %d / %d pipelines", int(share * 100), done, total), detail = t;
          if (left >= 0) {
            swprintf(t, 200, left >= 60 ? tr(L"  ·  reste environ %d min %02d s") : tr(L"  ·  reste environ %d s"), left >= 60 ? left / 60 : left, left % 60);
            detail += t;
          } else detail += tr(L"  ·  estimation du temps restant…");
        } else if (phase == Run::WARMING) detail = tr(L"Une fois par jeu : les lancements suivants sont immédiats.");
        else if (phase == Run::LINKING) detail = tr(L"Presque fini : assemblage du module.");
        else if (phase == Run::TRANSLATING) detail = tr(L"En général moins d'une minute ; la compilation suit (quelques minutes).");
        else detail = tr(L"Quelques minutes la première fois ; les lancements suivants sont immédiats.");
        text(TOP, 26, 205, detail, {11, kMuted}, 348);
      } else {
        swprintf(t, 200, tr(L"Lancement du jeu…  %llu:%02llu"), s / 60, s % 60);
        chip(176, 0x2E9D4A, t);
      }
      fill(BOTTOM, 0, 0, 320, 240, 0x1D2228);
      const int shown = 15;
      for (size_t i = lines.size() > shown ? lines.size() - shown : 0, n = 0; i < lines.size(); ++i, ++n)
        text(BOTTOM, 6, 6 + n * 13.f, lines[i], {10, 0xC9D1D9, false, true}, 308);
      fill(BOTTOM, 0, 214, 320, 26, 0x2A3038);
      text(BOTTOM, 160, 220, run && !run->finished && error.empty() ? tr(L"B / Échap : annuler") : tr(L"A / B : retour au menu"),
           {10.5f, 0xAEB8C4, false, false, false, CENTER});
    }
#endif
#if !defined(_WIN32)
    if (lower) { // shared out: the bottom part to the second display, the top part to this one
      const SDL_Rect part{int(g_x[BOTTOM] + 0.5f), int(g_y[BOTTOM] + 0.5f), int(320 * g_k), int(240 * g_k)};
      if (SDL_Surface* got = SDL_RenderReadPixels(g_renderer, &part)) {
        if (SDL_Surface* rgba = SDL_ConvertSurface(got, SDL_PIXELFORMAT_RGBA32)) show_lower(lower, rgba, g_k), SDL_DestroySurface(rgba);
        SDL_DestroySurface(got);
      }
      ANativeWindow_release(lower);
      SDL_SetRenderTarget(g_renderer, nullptr);
      int ww = 0, wh = 0;
      SDL_GetCurrentRenderOutputSize(g_renderer, &ww, &wh);
      SDL_SetRenderDrawColor(g_renderer, 0x23, 0x27, 0x2D, 255);
      SDL_RenderClear(g_renderer);
      const SDL_FRect from{g_x[TOP], g_y[TOP], 400 * g_k, 240 * g_k}, to{(ww - 400 * g_k) / 2, (wh - 240 * g_k) / 2, 400 * g_k, 240 * g_k};
      SDL_RenderTexture(g_renderer, both, &from, &to);
    }
#endif
    if (!shot.empty() && ++drawn == 3) { // (the first pictures: the texts made)
      if (SDL_Surface* picture = SDL_RenderReadPixels(g_renderer, nullptr)) SDL_SaveBMP(picture, shot.c_str()), SDL_DestroySurface(picture);
      quit = true;
    }
    SDL_RenderPresent(g_renderer);
  }
#if defined(_WIN32)
  (void)chosen, (void)passed;
  run.reset();
  g_texts.clear();
  SDL_Quit();
#else
  // the window is left to the game: the host makes its own (SDL stays started)
  (void)running;
  g_texts.clear();
  for (Game& g : games) SDL_DestroyTexture(g.texture);
  for (auto& pad : pads) if (pad) SDL_CloseGamepad(pad);
  SDL_DestroyRenderer(g_renderer);
  SDL_DestroyWindow(window);
  SDL_PumpEvents();
  SDL_FlushEvents(SDL_EVENT_FIRST, SDL_EVENT_LAST);
#endif
  return 0;
}

#if defined(_WIN32)
int main(int argc, char** argv) { return menu(argc, argv, nullptr, nullptr); }
#else
std::string ctrn_menu(const std::string& base, std::vector<std::pair<std::string, std::string>>& passed) {
  g_base = base;
  std::string chosen;
  menu(0, nullptr, &chosen, &passed);
  return chosen;
}
#endif
