"""A campaign: tries a list of games one after the other and says where each stops.
usage: python tools/campagne.py <list.txt> [--only name,name] [--frames 3600] [--run-limit 900] [--out DIR] [--real-time]
The list: one decrypted ROM path a line (# comments). For each game: ctrn.py --build-only (translation and module,
skipped by ctrn.py when the cache has it), then ctrn.py headless, fixed step, A held, minimum settings, captures every
600 frames into <out>/<short name>/, its own user directory. Results: <out>/resultats.md and resultats.json, one entry
a game; a later run with --only redoes those games and keeps the others' entries.
Only the processes this tool started are killed (their tree, by PID), on its time limits."""

import argparse, json, os, re, shutil, subprocess, sys, time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import ctrn  # noqa: E402  (game_identity: the title ID, or why the ROM is not readable)

ROOT = HERE.parents[1]  # the folder holding ctrnative, 3dsrecomp and cache
HOST = Path(os.environ.get("CTRN_CAMPAIGN_HOST", ROOT / "ctrnative/build/ctrnative.exe"))  # a frozen copy for a long campaign
RECOMP = ROOT / "3dsrecomp/target/release/3dsrecomp.exe"
CLANG = Path("C:/Program Files/LLVM/bin/clang.exe")
VCVARS = Path("C:/Program Files/Microsoft Visual Studio/18/Insiders/VC/Auxiliary/Build/vcvars64.bat")
CACHE = ROOT / "cache"
BUILD_LIMIT = 3600  # s for translating and compiling a game
REBUILD_ALLOWANCE = 900  # s more of the run's limit for each rebuild ctrn.py's retry makes

STAGES = ["not readable", "translation failed", "module build failed", "host stopped before the first picture",
          "pictures shown", "ran to the frame limit"]


def short_name(rom):
    stem = re.split(r" \(|-USA|-EUR| Decrypted", Path(rom).stem)[0]
    return re.sub(r"[^a-z0-9]+", "-", stem.lower()).strip("-")[:40]


assert short_name("D:/x/Mario Kart 7 (Europe) (Rev 2) Decrypted.3ds") == "mario-kart-7"
assert short_name("D:/x/Pokemon X-USA-Decrypted.3ds") == "pokemon-x"


def build_env():
    """the environment lancer-jeu.bat gives ctrn.py: Visual Studio's (the linker's libraries) and LLVM on PATH"""
    out = subprocess.run(f'cmd /c ""{VCVARS}" >nul && set"', capture_output=True, text=True, shell=True).stdout
    env = dict(line.split("=", 1) for line in out.splitlines() if "=" in line and not line.startswith("="))
    env = env if "PATH" in {k.upper() for k in env} else dict(os.environ)
    path_key = next(k for k in env if k.upper() == "PATH")
    env[path_key] = str(CLANG.parent) + os.pathsep + env[path_key]
    return env


def run_logged(cmd, env, log, limit, allowance=0):
    """runs cmd, its output in log; past limit (plus allowance for each rebuild it reports) its tree is killed.
    -> (exit code or None when killed, seconds, the log's text)"""
    start = time.monotonic()
    with open(log, "w", encoding="utf-8", errors="replace") as out:
        p = subprocess.Popen(cmd, stdout=out, stderr=subprocess.STDOUT, env=env, cwd=str(HERE.parent))
        code = None
        while (code := p.poll()) is None:
            time.sleep(2)
            text = Path(log).read_text(encoding="utf-8", errors="replace")
            if time.monotonic() - start > limit + allowance * text.count("rebuilding"):
                subprocess.run(["taskkill", "/PID", str(p.pid), "/T", "/F"], capture_output=True)  # by PID only
                p.wait()
                code = None
                break
    return code, time.monotonic() - start, Path(log).read_text(encoding="utf-8", errors="replace")


def pictures(folder):
    """captures (top and bottom of a frame together) that differ from the previous one, one-color screens left out"""
    def screen(path):
        return path.read_bytes() if path.is_file() else b""
    count, previous = 0, None
    for top in sorted(folder.glob("f*.ppm")):
        both = [screen(top), screen(folder / ("b" + top.name[1:]))]
        # the pixels are past the PPM header (P6, size, 255): a sample of them, more than one color: a picture
        varied = any(len({d[i:i + 3] for i in range(len(d) - 3 * 240 * 320, len(d), 3 * 97)}) > 1 for d in both if d)
        if both != previous and varied:
            count += 1
        previous = both
    return count


def last(pattern, text):
    found = re.findall(pattern, text, re.M)
    return found[-1] if found else None


def try_game(rom, args, env):
    name = short_name(rom)
    folder = args.out / name
    entry = {"name": name, "rom": str(rom), "title": None, "stage": None, "message": None, "hints_added": 0,
             "distinct_pictures": 0, "build_s": 0, "run_s": 0, "cached": None, "log": None}
    try:
        title, _ = ctrn.game_identity(rom)
        entry["title"] = f"{title:016X}"
    except (SystemExit, OSError) as error:
        entry["stage"], entry["message"] = STAGES[0], str(error.code if isinstance(error, SystemExit) else error)
        return entry
    folder.mkdir(parents=True, exist_ok=True)
    for old in folder.glob("*.ppm"):
        old.unlink()
    shutil.rmtree(folder / "user", ignore_errors=True)
    common = [sys.executable, "-u", str(HERE / "ctrn.py"), str(rom), "--3dsrecomp", str(RECOMP), "--compiler",
              str(CLANG), "--cache", str(CACHE), "--host", str(HOST)]

    log = folder / "build.log"
    code, seconds, text = run_logged(common + ["--build-only"], env, log, BUILD_LIMIT)
    entry["build_s"], entry["log"], entry["cached"] = round(seconds), str(log), "translating the code" not in text
    if code != 0:
        stage = STAGES[1] if "translating the code" in text and "translated in" not in text else STAGES[2]
        if code is None:
            entry["message"] = f"build killed after {BUILD_LIMIT} s"
        else:
            lines = [l for l in text.splitlines() if l.strip()]
            entry["message"] = (last(r"^(?!subprocess\.|Traceback|\s)(.*(?:error|Error|failed|not a 3DS|encrypted).*)$", text) or
                                (lines[-1] if lines else f"exit code {code}"))[:300]
        if "not a 3DS ROM" in text or "encrypted" in text:
            stage = STAGES[0]
        entry["stage"] = stage
        return entry

    run_env = dict(env, CTRN_HEADLESS="1", CTRN_FRAMES=str(args.frames), CTRN_PRESS_A="1", CTRN_FIXED_STEP="1",
                   CTRN_SHOT_EVERY="600", CTRN_SHOT_DIR=str(folder), CTRN_RATE_FRAMES="600",
                   CTRN_USER_DIR=str(folder / "user"), CTRN_SCALE="1", PN_TEXTURE_UPSCALE="1", PN_ANISOTROPY="0",
                   CTRN_SSAA="1")
    if args.real_time:
        del run_env["CTRN_FIXED_STEP"]
    log = folder / "run.log"
    code, seconds, text = run_logged(common, run_env, log, args.run_limit, REBUILD_ALLOWANCE)
    entry["run_s"], entry["log"] = round(seconds), str(log)
    entry["hints_added"] = text.count("added to the hints, rebuilding") + text.count("translating it with the others")
    entry["distinct_pictures"] = pictures(folder)
    # how the last start ended, not one the retry has cured since (Rio 2016's 00707e1c, then a crash)
    final = text.split("translating the code")[-1]
    why = last(r"stopped after \d+ frames: (.*)$", final)
    shown = "first picture after" in text
    if code is None:
        frame = last(r"frame (\d+)\s*$", text)
        why = f"wall-clock limit ({args.run_limit} s) reached, frame {frame or '?'}"
    elif why is None and (crash := last(r"^\[host\] (crash in the guest function .*)$", final)):
        why = crash + ("" if (read := last(r"^\[host\] (the game (?:read|wrote) .*)$", final)) is None else f" ({read})")
    elif why is None:
        lines = [l for l in text.splitlines() if l.strip()]
        why = f"exit code {code}: " + (lines[-1] if lines else "no output")
    elif why == "fixed step stalled":
        why += ": " + (last(r"game time still for 20 s, (thread .*)$", text) or "")
    if retry := last(r"^\[ctrn\] (.* still not translated: 3dsrecomp needs a fix)", text):
        why = retry
    rebuilt = text.split("translating the code")[1:]  # what the last rebuild of ctrn.py's retry printed
    if rebuilt and "translated in" not in rebuilt[-1]:
        entry["stage"] = STAGES[1]
    elif rebuilt and "compiled in" not in rebuilt[-1]:
        entry["stage"] = STAGES[2]
    elif why == "frame limit reached" and shown:
        entry["stage"] = STAGES[5]
    elif why == "frame limit reached":  # it ran, but never showed a picture
        entry["stage"], why = STAGES[3], "frame limit reached with no picture ever shown"
    else:
        entry["stage"] = STAGES[4] if shown else STAGES[3]
    entry["message"] = why[:300]
    return entry


def write_results(results, order, out):
    (out / "resultats.json").write_text(json.dumps([results[n] for n in order if n in results], indent=1),
                                        encoding="utf-8")
    rows = ["| game | title id | stage | stopping message | hints added | distinct pictures | build s | run s | log |",
            "|---|---|---|---|---|---|---|---|---|"]
    for n in order:
        if e := results.get(n):
            message = (e["message"] or "").replace("|", "\\|")
            build = f"{e['build_s']}{' (cached)' if e['cached'] else ''}"
            rows.append(f"| {n} | {e['title'] or '-'} | {e['stage']} | {message} | {e['hints_added']} | "
                        f"{e['distinct_pictures']} | {build} | {e['run_s']} | {e['log'] or '-'} |")
    (out / "resultats.md").write_text("\n".join(rows) + "\n", encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("list", type=Path)
    parser.add_argument("--only", default="", help="short names (or parts of them), comma-separated")
    parser.add_argument("--frames", type=int, default=3600)
    parser.add_argument("--run-limit", type=int, default=900, help="wall-clock seconds for a run")
    parser.add_argument("--out", type=Path, default=ROOT / "essais" / "campagne")
    parser.add_argument("--real-time", action="store_true", help="no CTRN_FIXED_STEP (to tell its stalls from the game's)")
    args = parser.parse_args()
    roms = [Path(l.strip()) for l in args.list.read_text(encoding="utf-8").splitlines()
            if l.strip() and not l.lstrip().startswith("#")]
    args.out = args.out.resolve()  # the host runs in ctrnative/: a relative folder would put its captures there
    args.out.mkdir(parents=True, exist_ok=True)
    order = [short_name(r) for r in roms]
    saved = args.out / "resultats.json"
    results = {e["name"]: e for e in json.loads(saved.read_text(encoding="utf-8"))} if saved.is_file() else {}
    only = [o.strip() for o in args.only.split(",") if o.strip()]
    env = build_env()
    for rom in roms:
        if only and not any(o in short_name(rom) for o in only):
            continue
        print(f"[campagne] {short_name(rom)}: {rom}", flush=True)
        entry = try_game(rom, args, env)
        results[entry["name"]] = entry
        write_results(results, order, args.out)
        print(f"[campagne] {entry['name']}: {entry['stage']}: {entry['message']}", flush=True)


if __name__ == "__main__":
    main()
