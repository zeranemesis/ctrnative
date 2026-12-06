ctrnative: Nintendo 3DS games on PC, natively, without an emulator
===================================================================

Needed, once:
  - Python 3 (python.org or the Microsoft Store), in the PATH;
  - LLVM (clang), in C:\Program Files\LLVM: https://github.com/llvm/llvm-project/releases

Then:
  1. Put your decrypted ROMs (.3ds or .cci) in the "jeux" folder, beside this file.
     Only copies of cartridges you own: nothing from any game is provided here.
  2. Run ctrnative_menu.exe.
     Each game prepares itself in the background, once and for all: code translation, compilation, then shaders
     (a few minutes per game). A game launched before the end shows a loading bar and starts by itself afterwards.

Language: Settings (Y or Tab), first row. Automatic: Windows' language. The twelve languages of the 3DS (French,
English, Spanish, German, Italian, Japanese, Chinese simplified and traditional, Korean, Dutch, Portuguese, Russian),
for the menu, the in-game settings (F1) and the games themselves (in the languages a console of their region has).

Mods: L (gamepad) or F3 in the menu. The chosen game's mods on GameBanana, most downloaded first, each with its
picture and description: A installs one (an archive checked by GameBanana, without an executable), then turns it on
or off.
They are kept in %LOCALAPPDATA%\ctrnative\mods\<game id>\, applied in the order of their names.

Other folders: "roms" setting of %LOCALAPPDATA%\ctrnative\menu.json (folders separated by ";").
Built games and saves are in %LOCALAPPDATA%\ctrnative.
Updates: automatic (maj.ps1, log maj.log), applied once the menu is closed.
Source: https://github.com/zeranemesis/ctrnative
