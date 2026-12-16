"""Compiles a game's 3dsrecomp output (generate <rom> <dir>) into the module ctrnative loads.
usage: python tools/build_module.py <recomp dir> <module.dll|.so> [--compiler clang] [--jobs n]
Objects are kept next to the module and rebuilt only when their C file, the headers holding code it includes or the
flags change."""
import argparse, concurrent.futures, hashlib, json, os, re, shutil, subprocess, sys
from pathlib import Path

FLAGS = ["-O2", "-ffp-contract=off", "-fno-math-errno", "-w"]  # the game's float results, bit for bit
LIBC = Path(__file__).resolve().parent / "libc"
OVTEXT = Path(__file__).resolve().parent / "ovtext.h"


def standalone(compiler):
    """True on a Windows PC with LLVM but without Visual Studio's C library (its headers, link.exe, its runtime): the
    module is then built against tools/libc and linked by lld to Windows' own ucrtbase.dll (issue #4: the release
    asks for LLVM alone). CTRN_LIBC=standalone forces it, to try it on a PC that has Visual Studio"""
    if os.environ.get("CTRN_LIBC") == "standalone":
        return True
    test = subprocess.run([compiler, "-fsyntax-only", "-x", "c", "-"], input=b"#include <string.h>\n#include <math.h>\n",
                          capture_output=True)
    return test.returncode != 0


def digest(path, include, seen=None):
    """the file's bytes and those of the generated headers it includes that hold code: overrides.h's originals
    name the function holding the replaced address, which moves when the analysis does while natives.c stays the
    same (Mario Sports Superstars' kept natives.o called f_00222970, gone into f_0026AD20). recomp.h is in the
    flags' key; the prototypes of *functions.h change no object (a call to a function gone changes its file)"""
    seen = set() if seen is None else seen
    data = path.read_bytes()
    h = hashlib.sha256(data)
    for name in re.findall(rb'^\s*#\s*include\s+"([^"]+)"', data, re.M):
        header = path.parent / name.decode()
        header = header if header.is_file() else include / name.decode()  # as -I finds it, for hand/
        if header.name == "recomp.h" or header.name.endswith("functions.h") or header in seen or not header.is_file():
            continue
        seen.add(header)
        h.update(digest(header, include, seen).encode())
    return h.hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("recomp", type=Path)
    parser.add_argument("module", type=Path)
    parser.add_argument("--compiler", default="clang")
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    parser.add_argument("--flags", default="", help="more compiler flags, e.g. \"-O3 -mcpu=cortex-a710\" for a target")
    args = parser.parse_args()
    recomp, module = args.recomp.resolve(), args.module.resolve()
    if not (recomp / "entries.c").is_file():
        sys.exit(f"{recomp}: no entries.c, run 3dsrecomp generate first")
    objects = module.parent / (module.stem + "-objects")
    objects.mkdir(parents=True, exist_ok=True)
    flags = FLAGS + (["-fPIC"] if module.suffix == ".so" else []) + args.flags.split()  # -fPIC: a shared library on Linux and Android
    # CTRN_CC_FLAGS, CTRN_LINK_FLAGS: a compiler that has no target or library of its own (the one an Android device
    # carries: its headers, its C runtime and the system's libraries given here)
    flags += os.environ.get("CTRN_CC_FLAGS", "").split()
    alone = module.suffix == ".dll" and standalone(args.compiler)
    if alone:
        print("Visual Studio's C library not found: the game is built with tools/libc and Windows' ucrtbase.dll", flush=True)
        flags += ["-nostdlibinc", "-isystem", str(LIBC)]
    key = hashlib.sha256(json.dumps([args.compiler, flags, hashlib.sha256((recomp / "recomp.h").read_bytes()).hexdigest()]).encode()).hexdigest()
    cache_path = objects / "cache.json"
    cache = json.loads(cache_path.read_text()) if cache_path.exists() else {}
    known = cache.get("files", {}) if cache.get("key") == key else {}
    # hand/: functions written by hand that 3dsrecomp put in place of its own (overrides)
    sources = sorted(recomp.glob("*.c")) + sorted(recomp.glob("hand/*.c"))
    todo, files = [], {}
    for source in sources:
        obj, h = objects / (source.stem + ".o"), digest(source, recomp)
        if source.parent.name == "hand":
            h += "-ovtext2"  # compiled into the sections of hand-written code (OVTEXT)
        if known.get(source.name) == h and obj.is_file():
            files[source.name] = h
        else:
            todo.append((source, obj, h))
    print(f"{len(files)} objects kept, {len(todo)} to compile", flush=True)

    def compile_one(item):
        source, obj, h = item
        log = obj.with_suffix(".log")
        with log.open("w", encoding="utf-8") as out:
            # the functions written by hand (overrides) in a section of their own: a save state is taken only while no
            # game thread is in one (the host finds them by their place, ovtext.h)
            hand = ["-include", str(OVTEXT)] if source.parent.name == "hand" else []
            subprocess.run([args.compiler, *flags, *hand, "-I", str(recomp), "-c", str(source), "-o", str(obj)],
                           stdout=out, stderr=subprocess.STDOUT, check=True)
        return source.name, h

    failed = []
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        for job in concurrent.futures.as_completed([pool.submit(compile_one, t) for t in todo]):
            try:
                name, h = job.result()
                files[name] = h
                print("compiled", name, flush=True)
            except subprocess.CalledProcessError as error:
                failed.append(Path(error.cmd[-3]).name)
    cache_path.write_text(json.dumps({"key": key, "files": files}, indent=1))  # what compiled is kept
    if failed:  # the first one's errors shown: a report then says why (often the same for every file)
        print((objects / (Path(failed[0]).stem + ".log")).read_text(encoding="utf-8", errors="replace")[:3000], flush=True)
        sys.exit(f"{len(failed)} files failed to compile (see the .log next to each object in {objects}): "
                 + " ".join(sorted(failed)[:10]) + (" ..." if len(failed) > 10 else ""))
    # the section of hand-written code in every module, overrides or not (ovmark.c)
    subprocess.run([args.compiler, *flags, "-c", str(OVTEXT.with_name("ovmark.c")), "-o", str(objects / "ovmark.obj")], check=True)
    rsp = objects / "objects.rsp"
    rsp.write_text("\n".join('"' + p.as_posix() + '"' for p in [objects / (s.stem + ".o") for s in sources] + [objects / "ovmark.obj"]))
    temporary = module.with_name("pending-" + module.name)
    link = os.environ.get("CTRN_LINK_FLAGS", "").split()
    if alone:  # lld (LLVM's), no C runtime: tools/libc/crt.c and an import library of ucrtbase.dll made by llvm-dlltool
        tools = Path(shutil.which(args.compiler) or args.compiler).parent
        subprocess.run([args.compiler, *flags, "-c", str(LIBC / "crt.c"), "-o", str(objects / "crt.o")], check=True)
        subprocess.run([str(tools / "llvm-dlltool"), "-m", "i386:x86-64", "-d", str(LIBC / "ucrtbase.def"),
                        "-l", str(objects / "ucrtbase.lib")], check=True)
        link = ["-fuse-ld=lld", "-nostdlib", "-Wl,/noentry", str(objects / "crt.o"), str(objects / "ucrtbase.lib")]
    subprocess.run([args.compiler, *flags, "-shared", "-o", str(temporary), "@" + str(rsp), *link], check=True)
    os.replace(temporary, module)  # a module in use stays whole: the new one only lands complete
    print("built", module)


if __name__ == "__main__":
    main()
