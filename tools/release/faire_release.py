r"""faire_release.py <tag> [--publier] : les fichiers d'une release de ctrnative, l'hôte seul, aucun jeu.

Construit depuis l'état commité de ctrnative, picanative et 3dsrecomp (dépôts voisins, exportés par git archive dans
<sortie>\src : le travail en cours n'y entre pas), avec CTRN_VERSION=<tag> : ces versions se mettent à jour seules
(maj.ps1 sur PC, Maj.java sur Android). Sortie (RELEASE_DIR, par défaut ..\..\..\release) :
  ctrnative-windows-x64.zip   le menu, l'hôte, picanative, Dawn, DXC, SDL3, maj.ps1, sysdata libres, licences, et
                              de quoi construire un jeu depuis sa ROM : tools/ (ctrn.py...), 3dsrecomp.exe
  ctrnative-android-arm64.apk le paquet fr.portnatif.ctrnative : hôte, picanative, SDL3, Maj ; aucun module de jeu
--publier : le tag poussé sur origin et la release créée par gh avec ces fichiers et NOTES.md (de la sortie).
Dans la sortie aussi : nouveautes\<langue>.txt, les nouveautés de cette version dans les 12 langues du menu, mises dans
le zip : le menu les montre en proposant la mise à jour, puis une fois après l'avoir installée.
Les chemins de cette machine (Dawn, SDL3, NDK, partie Java de l'APK de développement) se changent par variables."""
import os, subprocess, sys, shutil, tarfile, io, zipfile
from pathlib import Path

TAG = sys.argv[1]
PUBLIER = "--publier" in sys.argv
ICI = Path(__file__).resolve().parent
CTRN = ICI.parents[1]
RACINE = CTRN.parent
OUT = Path(os.environ.get("RELEASE_DIR", RACINE / "release"))
SRC = OUT / "src"
VS = os.environ.get("VCVARS", r"C:\Program Files\Microsoft Visual Studio\18\Insiders\VC\Auxiliary\Build\vcvars64.bat")
SDK = Path(os.environ["LOCALAPPDATA"]) / "Android" / "Sdk"
NDK = SDK / "ndk" / "29.0.14206865"
TOOLS = SDK / "build-tools" / "36.1.0"
ANDROID_JAR = SDK / "platforms" / "android-35" / "android.jar"
DAWN = os.environ.get("DAWN_DIR", str(RACINE / "deps" / "dawn"))
SDL3_PC = os.environ.get("SDL3_DIR", str(RACINE / "deps" / "SDL3-3.4.20" / "cmake"))
DAWN_ANDROID = os.environ.get("DAWN_ANDROID", "D:/3dsnative/deps/dawn-android")
SDL3_ANDROID = os.environ.get("SDL3_ANDROID", "D:/3dsnative/deps/SDL3-3.4.10")
BASE_APK = Path(os.environ.get("BASE_APK", "D:/3dsnative/android/ancien/base.apk"))  # SDL's Java side, the dev APK's
ARM = '-DCMAKE_CXX_FLAGS=-O3 -march=armv8.2-a -mtune=cortex-a710'


def lancer(*commandes):  # cmd lines run after vcvars, in one cmd
    script = OUT / "construire.bat"
    script.write_text("@call \"%s\" >nul\r\nset \"PATH=C:\\Program Files\\LLVM\\bin;%%PATH%%\"\r\n" % VS +
                      "".join(c + " || exit /b 1\r\n" for c in commandes), encoding="utf-8")
    subprocess.run(["cmd", "/c", str(script)], check=True)


def q(p): return '"%s"' % str(p).replace("\\", "/")


# 1. l'état commité des trois dépôts, et les nouveautés de la version (une par langue du menu, toutes)
OUT.mkdir(parents=True, exist_ok=True)
LANGUES = ["fr", "en", "es", "de", "it", "ja", "zh", "zh-tw", "ko", "nl", "pt", "ru"]  # kLangCodes de src/tr.hpp
manquantes = [l for l in LANGUES if not (OUT / "nouveautes" / (l + ".txt")).is_file()]
assert not manquantes, "nouveautés à écrire : %s" % ", ".join(str(OUT / "nouveautes" / (l + ".txt")) for l in manquantes)
commits = {}
for depot in ("ctrnative", "picanative", "3dsrecomp"):
    archive = subprocess.run(["git", "-C", str(RACINE / depot), "archive", "HEAD"], check=True, capture_output=True).stdout
    (SRC / depot).mkdir(parents=True, exist_ok=True)
    tarfile.open(fileobj=io.BytesIO(archive)).extractall(SRC / depot, filter="data")
    commits[depot] = subprocess.run(["git", "-C", str(RACINE / depot), "rev-parse", "--short", "HEAD"], check=True,
                                    capture_output=True, text=True).stdout.strip()
print("commits", commits)
P, C, R = SRC / "picanative", SRC / "ctrnative", SRC / "3dsrecomp" / "abi"
V = "-DCTRN_VERSION=%s" % TAG

# 2. PC
lancer(f'cmake -S {q(P)} -B {q(P / "build")} -G "Visual Studio 18 2026" -DCMAKE_PREFIX_PATH={q(DAWN)} -DSDL3_DIR={q(SDL3_PC)} -DPICANATIVE_TOOLS=OFF',
       f'cmake --build {q(P / "build")} --config Release',
       f'copy /y {q(Path(DAWN) / "bin" / "dxcompiler.dll").replace("/", chr(92))} {q(P / "build" / "Release").replace("/", chr(92))}',
       f'copy /y {q(Path(DAWN) / "bin" / "dxil.dll").replace("/", chr(92))} {q(P / "build" / "Release").replace("/", chr(92))}',
       f'cmake -S {q(C)} -B {q(C / "build")} -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DPICANATIVE_DIR={q(P)} -DRECOMP_DIR={q(R)} {V}',
       f'cmake --build {q(C / "build")} --target ctrnative',
       f'cmake -S {q(C / "src" / "menu")} -B {q(C / "build-menu")} -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=clang-cl -DSDL3_DIR={q(SDL3_PC)} {V}',
       f'cmake --build {q(C / "build-menu")}')
X = SRC / "3dsrecomp"  # its own target folder: the repository's builds are not the committed state
subprocess.run(["cargo", "build", "--release", "--manifest-path", str(X / "Cargo.toml")], check=True)
B = C / "build"
pc = OUT / "ctrnative-windows-x64.zip"
fichiers = {n: B / n for n in ["ctrnative.exe", "picanative_engine.dll", "webgpu_dawn.dll", "dxcompiler.dll", "dxil.dll",
                               "SDL3.dll", "pn_shaders.exe"]}
fichiers.update({"ctrnative_menu.exe": C / "build-menu" / "ctrnative_menu.exe",
                 "3dsrecomp.exe": X / "target" / "release" / "3dsrecomp.exe", "LISEZ-MOI.txt": ICI / "LISEZ-MOI.txt", "README.txt": ICI / "README.txt",
                 "jeux/LISEZ-MOI.txt": ICI / "jeux-LISEZ-MOI.txt", "amiibo/LISEZ-MOI.txt": ICI / "amiibo-LISEZ-MOI.txt"})
# the launcher and what it runs (tools/ctrn.py: build_module, mii_setup, cheats... and engine_overrides/)
fichiers.update({"tools/" + f.relative_to(C / "tools").as_posix(): f for f in (C / "tools").rglob("*")
                 if f.is_file() and not {"release", "__pycache__"} & set(f.relative_to(C / "tools").parts)})
fichiers.update({"maj.ps1": ICI / "maj.ps1", "LICENSE": C / "LICENSE", "README.md": C / "README.md",
                 "licences/picanative-LICENSE": P / "LICENSE",
                 "licences/SDL3-LICENSE.txt": Path(SDL3_PC).parent / "LICENSE.txt"})
fichiers.update({"sysdata/" + f.name: f for f in (C / "sysdata").iterdir()})
fichiers.update({"nouveautes/%s.txt" % l: OUT / "nouveautes" / (l + ".txt") for l in LANGUES})
# a new PC has nothing installed: the Visual C++ runtime beside the programs (app-local, as Microsoft allows),
# Python in python\ and clang in llvm\ (the menu and ctrn.py take these first)
VC = sorted(Path(r"C:\Program Files\Microsoft Visual Studio").glob("*/*/VC/Redist/MSVC/*/x64/Microsoft.VC*.CRT"))[-1]
fichiers.update({f.name: f for f in VC.glob("*.dll")})
PY = Path(os.environ.get("CTRN_PYTHON_DIST", Path(os.environ["LOCALAPPDATA"]) / "Programs" / "Python" / "Python313"))
# all of it but its tests, IDLE and what builds extensions; tkinter and Tcl/Tk stay (mii_setup.py's window)
SANS = {"test", "idlelib", "turtledemo", "ensurepip", "site-packages", "__pycache__", "Scripts", "Doc", "include", "libs"}
for f in PY.rglob("*"):
    r = f.relative_to(PY)
    if f.is_file() and not SANS & set(r.parts) and not f.name.startswith(("_test", "pythonw")) \
            and f.suffix.lower() not in (".ico", ".cat", ".lib", ".chm") and f.name != "NEWS.txt":
        fichiers["python/" + r.as_posix()] = f
import PIL  # Pillow, for tools/shared_font.py (the stand-in font, drawn from Windows' own)
PIL_DIR = Path(PIL.__file__).parent
assert any(PIL_DIR.glob("*.cp%s-win_amd64.pyd" % PY.name[6:])), "Pillow built for another Python than " + PY.name
fichiers.update({"python/Lib/site-packages/PIL/" + f.relative_to(PIL_DIR).as_posix(): f for f in PIL_DIR.rglob("*")
                 if f.is_file() and "__pycache__" not in f.parts})
fichiers["licences/Pillow-LICENSE"] = next(PIL_DIR.parent.glob("pillow-*.dist-info/licenses/LICENSE"))
LLVM = Path(r"C:\Program Files\LLVM")
fichiers.update({"llvm/bin/" + n: LLVM / "bin" / n for n in ["clang.exe", "lld-link.exe", "llvm-dlltool.exe"]})
fichiers.update({"llvm/" + f.relative_to(LLVM).as_posix(): f for f in (LLVM / "lib" / "clang").glob("*/include/**/*") if f.is_file()})
fichiers["licences/LLVM-LICENSE.txt"] = NDK / "toolchains" / "llvm" / "prebuilt" / "windows-x86_64" / "NOTICE"  # the installer has none: the same Apache 2.0 with LLVM exceptions
fichiers["licences/Python-LICENSE.txt"] = PY / "LICENSE.txt"
with zipfile.ZipFile(pc, "w", zipfile.ZIP_DEFLATED) as z:
    for nom, chemin in fichiers.items():
        z.write(chemin, "ctrnative/" + nom)

# 3. Android : bibliothèques, Maj en classes2.dex, manifeste de la release
lancer(f'cmake -S {q(P)} -B {q(P / "build-android")} -G Ninja -DCMAKE_TOOLCHAIN_FILE={q(NDK / "build/cmake/android.toolchain.cmake")} -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-29 -DCMAKE_BUILD_TYPE=Release -DPICANATIVE_DAWN_ANDROID={q(DAWN_ANDROID)} -DPICANATIVE_SDL3_SOURCE={q(SDL3_ANDROID)} -DPICANATIVE_TOOLS=OFF "{ARM}" -DCMAKE_SHARED_LINKER_FLAGS=-Wl,-Bsymbolic-functions',
       f'cmake --build {q(P / "build-android")}',
       f'cmake -S {q(C)} -B {q(C / "build-android")} -G Ninja -DCMAKE_TOOLCHAIN_FILE={q(NDK / "build/cmake/android.toolchain.cmake")} -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-29 -DCMAKE_BUILD_TYPE=Release -DPICANATIVE_DIR={q(P)} -DPICANATIVE_ANDROID_BUILD={q(P / "build-android")} -DRECOMP_DIR={q(R)} -DSDL3_INCLUDE={q(Path(SDL3_ANDROID) / "include")} "{ARM}" -DCMAKE_SHARED_LINKER_FLAGS=-Wl,-Bsymbolic-functions {V}',
       f'cmake --build {q(C / "build-android")}')
travail = OUT / "apk"
shutil.rmtree(travail, ignore_errors=True)
(travail / "classes").mkdir(parents=True)
subprocess.run(["javac", "-source", "11", "-target", "11", "-nowarn", "-cp", str(ANDROID_JAR), "-d", str(travail / "classes"),
                str(ICI / "Maj.java")], check=True)
subprocess.run(["cmd", "/c", str(TOOLS / "d8.bat"), "--release", "--min-api", "28", "--lib", str(ANDROID_JAR), "--output",
                str(travail)] + [str(f) for f in (travail / "classes").rglob("*.class")], check=True)
chiffres = TAG.lstrip("v").split(".")  # v2026.12.06[.N] -> 2026120600 + N
code = int("".join(chiffres[:3])) * 100 + (int(chiffres[3]) if len(chiffres) > 3 else 0)
manifeste = (ICI / "AndroidManifest.xml").read_text(encoding="utf-8").replace("VERSION_CODE", str(code)).replace("VERSION_NAME", TAG)
(travail / "AndroidManifest.xml").write_text(manifeste, encoding="utf-8")
subprocess.run([str(TOOLS / "aapt2.exe"), "link", "-o", str(travail / "manifeste.apk"), "-I", str(ANDROID_JAR), "--manifest",
                str(travail / "AndroidManifest.xml")], check=True)
libs = {"libmain.so": C / "build-android" / "libmain.so",
        "libpicanative_engine.so": P / "build-android" / "libpicanative_engine.so",
        "libSDL3.so": P / "build-android" / "SDL3" / "libSDL3.so"}
strip = NDK / "toolchains" / "llvm" / "prebuilt" / "windows-x86_64" / "bin" / "llvm-strip.exe"
for nom, chemin in libs.items():
    subprocess.run([str(strip), "--strip-unneeded", str(chemin), "-o", str(travail / nom)], check=True)
brut = travail / "brut.apk"
with zipfile.ZipFile(BASE_APK) as base, zipfile.ZipFile(travail / "manifeste.apk") as m, zipfile.ZipFile(brut, "w") as apk:
    for item in base.infolist():
        if item.filename.startswith(("META-INF/", "lib/")): continue
        apk.writestr(item, m.read("AndroidManifest.xml") if item.filename == "AndroidManifest.xml" else base.read(item))
    apk.write(travail / "classes.dex", "classes2.dex", compress_type=zipfile.ZIP_DEFLATED)
    for nom in libs:
        apk.write(travail / nom, f"lib/arm64-v8a/{nom}", compress_type=zipfile.ZIP_DEFLATED)
aligne = travail / "aligne.apk"
subprocess.run([str(TOOLS / "zipalign.exe"), "-f", "-p", "4", str(brut), str(aligne)], check=True)
android = OUT / "ctrnative-android-arm64.apk"
cle = Path.home() / ".android" / "debug.keystore"  # shortcut: the debug key signs it; every update must keep this key
subprocess.run(["cmd", "/c", str(TOOLS / "apksigner.bat"), "sign", "--ks", str(cle), "--ks-pass", "pass:android",
                "--key-pass", "pass:android", "--out", str(android), str(aligne)], check=True)
(OUT / (android.name + ".idsig")).unlink(missing_ok=True)
noms = zipfile.ZipFile(android).namelist()
assert not any(n.endswith("_aot.so") for n in noms) and "classes2.dex" in noms, noms
assert "ctrnative/tools/ctrn.py" in zipfile.ZipFile(pc).namelist() and "ctrnative/nouveautes/fr.txt" in zipfile.ZipFile(pc).namelist()
print("prêts :", pc, pc.stat().st_size >> 20, "Mo ;", android, android.stat().st_size >> 20, "Mo ; versionCode", code)

# 4. publication
if PUBLIER:
    gh = os.environ.get("GH", str(RACINE / "outils" / "gh" / "bin" / "gh.exe"))
    env = dict(os.environ)
    # gh not logged in: git's own GitHub access (its credential manager), handed to gh alone, never shown
    if "GH_TOKEN" not in env and subprocess.run([gh, "auth", "status"], capture_output=True).returncode:
        sortie = subprocess.run(["git", "credential", "fill"], input="protocol=https\nhost=github.com\n\n", text=True,
                                capture_output=True, check=True).stdout
        env["GH_TOKEN"] = dict(l.split("=", 1) for l in sortie.splitlines() if "=" in l)["password"]
    subprocess.run(["git", "-C", str(CTRN), "tag", TAG], check=True)
    subprocess.run(["git", "-C", str(CTRN), "push", "origin", "HEAD", TAG], check=True)
    subprocess.run([gh, "release", "create", TAG, str(pc), str(android), "--repo", "zeranemesis/ctrnative", "--title",
                    "ctrnative " + TAG, "--notes-file", str(OUT / "NOTES.md"), "--verify-tag"], check=True, env=env)
