# ctrnative

Runs Nintendo 3DS games **natively on PC**, with no emulator. The game's ARM code
is translated ahead of time into C by [3dsrecomp](https://github.com/fearkov/3dsrecomp)
and compiled into a regular Windows DLL. It then runs on the 3DS kernel and system
services, rewritten here. The PICA200 GPU is rendered by
[picanative](https://github.com/zeranemesis/picanative), a WebGPU renderer (Dawn,
Direct3D 12 on Windows, Vulkan on Android).

This repository contains nothing from any game: no ROMs, no keys, no firmware, no
recompiled game modules, no Nintendo code. You need **your own decrypted dumps**
(.3ds/.cci) of cartridges you own.

**Download (Windows 10/11 x64): [Releases](https://github.com/zeranemesis/ctrnative/releases)**

## Features

- **Native code, no CPU emulation.** The game runs as compiled machine code. It is
  translated once, then cached, so later launches start right away.
- **Real 120/144 Hz.** Games can run their own logic at 120 or 144 Hz. The game
  computes every image itself: nothing is replayed or interpolated. Animations,
  fades, 2D and particles move on every refresh. Videos keep their original rate.
- **No shader stutter, even the first time.**
  - Drop a ROM into the games folder. The menu notices it within seconds and
    prepares it in the background, at low priority: translation, compilation,
    then the GPU pipelines, compiled into a disk cache once per game and per PC.
  - If you launch a game before it is ready, its preparation moves to the front
    with a progress bar (pipelines done, time left). The game starts by itself
    when it is done.
- **Console-style menu.** It has two screens: game icons read from the ROMs, and
  per-game settings. It works with mouse, keyboard or gamepad. **F1** in game
  opens an overlay and pauses the game.
- **The 12 languages of the 3DS.** They apply to the menu, the in-game overlay
  and the games themselves, in the languages a console of the game's region has.
  By default it follows Windows' language.
- **Mods from GameBanana, in the menu.** Open the Mods page with L or F3. It lists
  the chosen game's mods, most downloaded first, each with its picture and
  description. One button installs a mod; it can be turned on or off later.
  - Luma3DS mods work as-is: `luma/titles/<title id>/romfs/` and `code.ips`
    (checked against the game's version).
  - Also supported:
    - Citra-style folders (`exefs/code.ips`);
    - loose RomFS layouts;
    - `CCNTpatch.xml` (Super Mario 3D Land), applied natively;
    - CTGP-7-style `gamefs` packs;
    - zip, 7z and rar archives, including Deflate64 zips.
  - File names match case-insensitively, as on the console's SD card.
  - Mods that cannot work are refused with a clear message. Examples are Citra
    texture packs, CTGP-7 character packs, and code patches made for another
    version of the game.
- **Per-game cheats.** Turn them on from the menu's Cheats page. Nothing is on by
  default.
- **Graphics options.** All are off by default, so the game looks as it did on
  the console:
  - render scale from 1× to 4×;
  - FXAA and sharpening;
  - 3DS LCD colours and scanlines;
  - anisotropic filtering up to 16×, and mipmaps;
  - texture packs;
  - stereoscopic 3D (anaglyph or side by side).
- **amiibo.** In the in-game settings (F1), the "amiibo" row places a dump of
  one of your own amiibo (a .bin file) on the console's reader. The dialog opens in the `amiibo`
  folder next to the menu; the settings' "amiibo" button (R / F4) changes it. The game reads
  which amiibo it is, as on a New 3DS. What a game writes on it is kept in the
  user folder (`amiibo/<UID>.bin`); your dump is never changed. The dump is read
  without its keys, so the amiibo reads as registered to your Mii, named after
  its file, with no game's data until a game creates some.
- **Screen layouts.** Stacked, side by side, large top screen, top only, or both
  screens placed freely with the mouse. An automatic layout fits the window.
- **Updates, installed when you say so.** When the menu opens, it checks GitHub
  for a newer release and downloads it in the background, checking its size and
  SHA-256. The menu then shows what's new, in your language, and installs it only
  if you choose "Install": it closes, the files are swapped (all of them or none),
  and it opens again. Set `CTRN_NO_UPDATE=1` to turn the check off.
- **One engine for every game.**
  - The kernel (threads, memory, synchronisation) and the services answer system
    requests (IPC) the same way for every game. There are no per-game patches at
    hard-coded addresses.
  - Services not written yet (network, friends, StreetPass, DLC…) answer like an
    offline console.
  - System applets (keyboard, Mii selector, error dialogs) answer like a player
    confirming.
- **Regression suite.** 63 games are replayed at a fixed step after every engine
  change. Their screens are compared pixel by pixel with references.
- **Android (experimental).** An APK runs on ARM64 with Vulkan; it was developed
  on the AYN Thor. It is not covered by the releases yet.

## Games

These games boot and are played in the regression suite. Some still have bugs.
Bug reports are welcome: give the game, its region, and the crash report.

- **Mario:** Super Mario 3D Land, New Super Mario Bros. 2, Mario Kart 7, Super
  Mario Maker, Paper Mario: Sticker Star, Mario Golf: World Tour, Mario Tennis
  Open, Mario Sports Superstars, Mario vs. Donkey Kong: Mini-Land Mayhem!, Mario
  Party (Island Tour, Star Rush, The Top 100), Mario & Luigi (Superstar Saga,
  Bowser's Inside Story, Dream Team, Paper Jam), Mario & Sonic at the London 2012
  and Rio 2016 Olympic Games
- **Zelda:** Ocarina of Time 3D, Majora's Mask 3D, A Link Between Worlds, Tri
  Force Heroes, Hyrule Warriors Legends
- **Pokémon:** X, Y, Omega Ruby, Alpha Sapphire, Mystery Dungeon (Gates to
  Infinity, Super), Rumble World, Super Pokémon Rumble, Pokémon Art Academy
- **Kirby:** Triple Deluxe, Planet Robobot, Battle Royale, Extra Epic Yarn
- **Inazuma Eleven:** 3 (Bomb Blast, Lightning Bolt, Team Ogre Attacks), GO
  (Light, Shadow), GO Chrono Stones (Thunderflash, Wildfire)
- **Others:** Puzzle & Dragons Z, Puyo Puyo Chronicle, Super Monkey Ball 3D,
  Super Strike Volleyball, and the Arc System Works, Family and Okiraku
  eShop series

## Using the release

1. Unzip it anywhere: nothing to install. Python, clang (LLVM) and the Visual C++ runtime are in the zip.
2. Run `ctrnative_menu.exe`. On the first launch it asks for the folder holding your
   decrypted ROMs (.3ds/.cci), or keeps the `jeux` folder next to it. The settings'
   "ROM" button (L / F3) changes it later.

Other ROM folders are set in `%LOCALAPPDATA%\ctrnative\menu.json`, key `roms`, as
folders separated by `;`. Built games, saves and mods (`mods\<title id>\`) are in
`%LOCALAPPDATA%\ctrnative`.

## Building

You need clang and clang-cl (LLVM), CMake, Ninja, Python 3, a built
[3dsrecomp](https://github.com/fearkov/3dsrecomp), and picanative built next to
this repository (`../picanative`, see its README).

```bash
# the host; recomp.h, the same for every game, is in 3dsrecomp's abi/
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DRECOMP_DIR=<3dsrecomp>/abi
cmake --build build

# the menu
cmake -S src/menu -B build-menu -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_COMPILER=clang-cl -DSDL3_DIR=<SDL3>/cmake
cmake --build build-menu
```

The menu runs the host placed next to it (`build-menu/ctrnative.exe`, with its
DLLs), otherwise the one in `build`.

## Running a game from the command line

```bash
python tools/ctrn.py game.3ds --3dsrecomp <3dsrecomp.exe>
```

On the first launch, the launcher translates the game's code with 3dsrecomp and
compiles it. This takes a few minutes. The module is cached in
`%LOCALAPPDATA%\ctrnative`, by title ID and code hash. Saves go to `<cache>/user`.

The game's shaders are translated at the same time. The launcher looks for shader
binaries (DVLB blocks) in the code and in every RomFS file. It checks each file
as-is and decompressed (LZ10/LZ11, Yaz0, LzS). `pn_shaders` (from picanative)
translates them into `shaders.pnvs`, and their pipelines are precompiled into the
GPU cache. At the end of a session, the host reports how many shader programs
were translated in advance and how many during play; the goal is zero.

The launcher also finds code that 3dsrecomp cannot see: C++ constructors, jump
tables, and hand-written assembly calls (video decoders).

### The host on its own

`build/ctrnative <module> game.3ds` reads the code, exheader, title and RomFS
from the ROM.

| Variable | Effect |
|---|---|
| `CTRN_USER_DIR` | save folder |
| `CTRN_HEADLESS=1`, `CTRN_FRAMES=n` | no window, stop after n frames |
| `CTRN_SCALE` | internal resolution (2 by default) |
| `CTRN_LAYOUT` | `stacked`, `side`, `large` or `top` (F10 cycles) |
| `CTRN_SHOT_EVERY=n`, `CTRN_SHOT_DIR` | both screens every n frames (`f*.ppm`, `b*.ppm`) |
| `CTRN_PRESS_A=1`, `CTRN_TAP_AT=x,y` | tests without a player: A, or a touch, 6 frames out of 60 |
| `CTRN_INPUT_SCRIPT` | scripted input, one line per span of frames: `start end BUTTONS… [x=..] [y=..] [touch=x,y] [gx=.. gy=.. gz=..] [accel=x,y,z]` (gyroscope in degrees per second, accelerometer in G; see `src/host/input.hpp`) |
| `CTRN_LOG_THREADS=1` | log each thread created, with its priority and stack |
| `CTRN_LOG_IPC=1` | log each service request (except GPU, DSP, files) |
| `CTRN_SVC_STATS=1` | at exit: system calls, requests, and what each thread waits on |
| `CTRN_STRICT=1` | peripheral services give no default answer: stop at the first missing one |
| `CTRN_UNCACHED=1` | the renderer rereads every surface (slow, for comparison) |
| `CTRN_NO_UPDATE=1` | no automatic update check |

Every 10 s, the host prints the game's frame rate and the share of time its code
was busy. Near 100 % means the PC's CPU is the limit. Lower than that, the game
is waiting for the console's pace.

## Acknowledgements

[3dsrecomp](https://github.com/fearkov/3dsrecomp) and
[Zakuro](https://github.com/fearkov/zakuro) (fearkov, MIT) define the translated
code's format and the scheduling rules this kernel follows. Thanks also to 3dbrew
and everyone working on 3DS preservation and documentation. The few system data
files shipped are open-source stand-ins from citra_system_archives.

## License

MIT.
