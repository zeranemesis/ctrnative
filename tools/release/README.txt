ctrnative: Nintendo 3DS games on PC, natively, without an emulator
===================================================================

Needed, once:
  - Python 3 (python.org or the Microsoft Store), in the PATH;
  - LLVM (clang), in C:\Program Files\LLVM: https://github.com/llvm/llvm-project/releases

Then:
  1. Run ctrnative_menu.exe. On the first launch it asks for the folder holding your decrypted ROMs (.3ds or .cci),
     or keeps the "jeux" folder beside this file. Only copies of cartridges you own: nothing from any game is
     provided here. The folder can be changed later in the settings ("ROM" button, L / F3).
  2. Choose a game.
     Each game prepares itself in the background, once and for all: code translation, compilation, then shaders
     (a few minutes per game). A game launched before the end shows a loading bar and starts by itself afterwards.

Language: Settings (Y or Tab), first row. Automatic: Windows' language. The twelve languages of the 3DS (French,
English, Spanish, German, Italian, Japanese, Chinese simplified and traditional, Korean, Dutch, Portuguese, Russian),
for the menu, the in-game settings (F1) and the games themselves (in the languages a console of their region has).

amiibo: in the in-game settings (F1), the "amiibo" row places a dump of one of your amiibo (.bin file) on the
console's reader; the left arrow removes it. What a game writes on it is kept in
%LOCALAPPDATA%\ctrnative\user\amiibo: your file is never changed. The dialog opens in the
"amiibo" folder beside this file, a good place for your dumps; the menu's settings change it ("amiibo"
button, R / F4).
The first time an amiibo is placed, its picture is fetched from the Internet (AmiiboAPI, on GitHub) and kept in
%LOCALAPPDATA%\ctrnative\amiibo\images; only its model is asked for. Your own picture beside the .bin, under the same
name (.png), comes first. CTRN_NO_AMIIBO_PICTURES=1: never the Internet.

Mods: L (gamepad) or F3 in the menu. The chosen game's mods on GameBanana, most downloaded first, each with its
picture and description: A installs one (an archive checked by GameBanana, without an executable), then turns it on
or off.
They are kept in %LOCALAPPDATA%\ctrnative\mods\<game id>\, applied in the order of their names.

No keys, firmware or system files are needed: the ROMs only have to be decrypted, and the "sysdata" folder already
holds open-source stand-ins for the system data games read (do not replace it with an emulator's).
No Visual Studio needed either: without it, games are compiled against Windows' own C library (ucrtbase.dll).

A game that stops: its whole output is in %LOCALAPPDATA%\ctrnative\logs\<game id>.log. Please attach that file to a
bug report (https://github.com/zeranemesis/ctrnative/issues), with the game's name and region.

Several folders: "roms" setting of %LOCALAPPDATA%\ctrnative\menu.json (folders separated by ";").
Built games and saves are in %LOCALAPPDATA%\ctrnative.
Updates: when a newer release is out, the menu shows what's new in your language and installs it only if you
choose "Install" (the menu closes, then opens again by itself). Log: maj.log.
Source: https://github.com/zeranemesis/ctrnative
