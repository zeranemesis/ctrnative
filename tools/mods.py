r"""mods.py : les mods d'un jeu sur GameBanana, pour le menu (une ligne « mod⇥id⇥nom⇥catégorie⇥j'aime⇥auteur » par
mod, séparée par des tabulations ; « [mods] ... » sinon).

  mods.py liste <title id> <titre anglais> [page]   les mods du jeu, les plus téléchargés d'abord
  mods.py apercu <id du mod>                        sa première image (dans <mods>/apercus/) et sa description
  mods.py installe <title id> <id du mod>           son fichier téléchargé, vérifié, rangé dans <mods>/<title id>/

Un mod installé est un dossier <mods>/<title id>/<id> <nom>/ : romfs/ (fichiers en place de ceux du jeu) et code.ips
(le code du jeu modifié), comme Luma3DS les range ; mod.json dit d'où il vient ; un fichier « desactive » l'écarte.
<mods> : CTRN_MODS_DIR, sinon %LOCALAPPDATA%\ctrnative\mods (ce que lit ctrn.py)."""
import hashlib, json, os, re, shutil, subprocess, sys, tempfile, urllib.parse, urllib.request, zipfile
from pathlib import Path
from tr import tr  # the words in the player's language (CTRN_LANG)
import deflate64

API = "https://gamebanana.com/apiv11"
ARCHIVES = (".zip", ".7z", ".rar")
# the games GameBanana names apart from their 3DS title (simple() of the SMDH's English title: its page's ID)
# names GameBanana writes otherwise: « Mario & Luigi: Bowser's Inside Story DX », the European « M & S » of Mario & Sonic
NAMED = {"marioluigibowsersinsidestorybowserjrsjourney": 8683, "msatthelondon2012olympicgames": 6977,
         "msattherio2016olympicgames": 6975}


def mods_root():
    base = os.environ.get("LOCALAPPDATA")
    default = Path(base) / "ctrnative" / "mods" if base else Path.home() / ".cache" / "ctrnative" / "mods"
    return Path(os.environ.get("CTRN_MODS_DIR") or default)


def get(url):
    request = urllib.request.Request(url, headers={"User-Agent": "ctrnative"})
    with urllib.request.urlopen(request, timeout=30) as r:
        return json.load(r)


def simple(name):  # for comparing names: letters and digits only, é as e
    import unicodedata
    return re.sub(r"[^a-z0-9]", "", unicodedata.normalize("NFKD", name.lower()).encode("ascii", "ignore").decode())


def simple_words(name):  # lower case without accents, words kept apart
    import unicodedata
    return unicodedata.normalize("NFKD", name.lower()).encode("ascii", "ignore").decode()


def game_id(title_id, title):
    """the game's page on GameBanana: found once by its name, kept in <mods>/gamebanana.json by title ID and name (a
    page found from another name, the short title the menu gave before, is looked for again)"""
    known_file = mods_root() / "gamebanana.json"
    known = json.loads(known_file.read_text(encoding="utf-8")) if known_file.is_file() else {}
    key = f"{title_id} {title}"
    if key in known:
        return known[key]
    if simple(title) in NAMED:
        found = NAMED[simple(title)]
    else:
        import unicodedata  # searched without accents: « Pokémon X » finds nothing, « Pokemon X » its page
        plain = unicodedata.normalize("NFKD", title).encode("ascii", "ignore").decode()
        query = urllib.parse.urlencode({"_sModelName": "Game", "_sSearchString": plain, "_nPage": 1})
        records = get(f"{API}/Util/Search/Results?{query}").get("_aRecords", [])
        # the same name, else one that holds all its words (« Pokemon Omega Ruby and Alpha Sapphire », « Pokemon X and
        # Y »; not « Pokemon Yellow » for « Pokemon Y »)
        words = lambda name: set(re.findall(r"[a-z0-9]+", simple_words(name)))
        exact = [r for r in records if simple(r["_sName"]) == simple(title)]
        holding = [r for r in records if words(title) <= words(r["_sName"])]
        # else the longest one (three words at least) it starts with: « Mario & Luigi Dream Team » for the European
        # « Mario & Luigi Dream Team Bros. » (not « Family Tennis 3D » for « Family Table Tennis 3D »)
        held = sorted((r for r in records if len(words(r["_sName"])) >= 3 and simple(title).startswith(simple(r["_sName"]))),
                      key=lambda r: -len(simple(r["_sName"])))
        if not exact and not holding and not held:
            return None  # shortcut: a name GameBanana writes otherwise is not found; then NAMED gets it
        found = (exact or holding or held)[0]["_idRow"]
    known[key] = found
    known_file.parent.mkdir(parents=True, exist_ok=True)
    known_file.write_text(json.dumps(known, indent=1, ensure_ascii=False), encoding="utf-8")
    return found


def liste(title_id, title, page=1):
    gid = game_id(title_id, title)
    if gid is None:
        print("[mods] " + tr("« {title} » n'est pas sur GameBanana sous ce nom", title=title), flush=True)
        return
    query = urllib.parse.urlencode({"_nPage": page, "_nPerpage": 30, "_aFilters[Generic_Game]": gid,
                                    "_sSort": "Generic_MostDownloaded"})
    data = get(f"{API}/Mod/Index?{query}")
    for r in data.get("_aRecords", []):
        if not r.get("_bHasFiles") or r.get("_bIsObsolete"):
            continue
        fields = [r["_idRow"], r["_sName"], (r.get("_aRootCategory") or {}).get("_sName", ""), r.get("_nLikeCount", 0),
                  (r.get("_aSubmitter") or {}).get("_sName", "")]
        print("\t".join(["mod", *(re.sub(r"\s", " ", str(f)) for f in fields)]), flush=True)
    print("[mods] " + tr("{count} mods pour ce jeu sur GameBanana", count=data['_aMetadata']['_nRecordCount']), flush=True)


def extract(archive, into):
    """zip by Python (no path outside into), 7z and rar by Windows' tar (libarchive, which refuses those paths)"""
    if archive.suffix.lower() == ".zip":
        with zipfile.ZipFile(archive) as z:
            for item in z.infolist():
                target = (into / item.filename).resolve()
                if not target.is_relative_to(into.resolve()):
                    raise ValueError(tr("chemin hors de l'archive : {name}", name=item.filename))
            for item in z.infolist():
                if item.compress_type == 9 and not item.is_dir():  # Deflate64 (Windows' Explorer): zipfile cannot
                    (into / item.filename).parent.mkdir(parents=True, exist_ok=True)
                    (into / item.filename).write_bytes(deflate64.unzip(archive, item))
                else:
                    z.extract(item, into)
    else:  # Windows' own tar, not another one first in the PATH (Git's cannot read 7z); -C needs the folder made
        into.mkdir(parents=True, exist_ok=True)
        tar = Path(os.environ.get("SystemRoot", r"C:\Windows")) / "System32" / "tar.exe"
        subprocess.run([str(tar) if tar.is_file() else "tar", "-xf", str(archive), "-C", str(into)], check=True,
                       capture_output=True)


def child(folder, name):
    """folder's entry of that name whatever its case (« ROMFS », « RomFS »), else folder / name"""
    if folder.is_dir():
        for p in folder.iterdir():
            if p.name.lower() == name:
                return p
    return folder / name


PC_FILES = (".exe", ".dll", ".bat", ".cmd", ".ps1", ".vbs", ".com", ".scr", ".msi", ".jar", ".sh")


def mod_folders(top, title_id):
    """the folders of the archive that are a mod (a romfs folder, or code.ips, at its top or in exefs/), each with the
    title ID its path names (luma/titles/<id>/, <id>/), or None"""
    found = []
    for d in [top, *[p for p in top.rglob("*") if p.is_dir()]]:
        if child(d, "romfs").is_dir() or child(d, "code.ips").is_file() or child(child(d, "exefs"), "code.ips").is_file() \
                or (child(d, "gamefs").is_dir() and child(d, "resources").is_dir()):  # a pack laid out as CTGP-7's
            named = next((p.name.upper() for p in [d, *d.parents] if re.fullmatch(r"[0-9A-Fa-f]{16}", p.name)), None)
            found.append((d, named))
    # the folder for this game first (a mod for several regions has one each)
    found.sort(key=lambda f: (f[1] != title_id, f[1] is None, len(f[0].parts)))
    return found


PICTURES = (".webp", ".jpg", ".jpeg", ".png", ".gif")
DOCS = (".txt", ".md", ".pdf", ".url", ".html", ".rtf")


def loose_romfs(top):
    """the shallowest folder laid out as the RomFS itself, without romfs/ above it (« StageData/… » at the archive's
    top): one of its subfolders holds game files (no pictures, documents or PC programs), else None"""
    # shortcut: a game file next to those subfolders (« Mod/x.szs » beside « Mod/StageData/ ») puts the folder one level
    # too high; the game's own RomFS list would settle it, once the installer is given the ROM
    data = lambda p: p.is_file() and p.suffix.lower() not in PC_FILES + PICTURES + DOCS
    for d in sorted([top, *[p for p in top.rglob("*") if p.is_dir()]], key=lambda p: len(p.parts)):
        if any(s.is_dir() and any(map(data, s.iterdir())) for s in d.iterdir()):
            return d
    return None


def plain(html_text):
    """GameBanana's HTML description as lines of plain text"""
    import html
    text = re.sub(r"(?i)<br\s*/?>|</p>|</li>|</h\d>|</div>", "\n", html_text or "")
    text = re.sub(r"(?i)<li[^>]*>", "• ", text)
    text = html.unescape(re.sub(r"<[^>]+>", "", text)).replace("\xa0", " ")
    return [re.sub(r"\s+", " ", line).strip() for line in text.split("\n") if line.strip()]


def apercu(mod_id):
    """a mod's first picture, kept in <mods>/apercus/ (« image<tab>path »), its summary and description (« resume »,
    « texte » lines), for the menu"""
    info = get(f"{API}/Mod/{mod_id}?_csvProperties=_sDescription,_sText,_aPreviewMedia")
    images = (info.get("_aPreviewMedia") or {}).get("_aImages") or []
    if images:
        first = images[0]
        url = first.get("_sBaseUrl", "") + "/" + (first.get("_sFile530") or first.get("_sFile", ""))
        ext = Path(urllib.parse.urlparse(url).path).suffix.lower()
        # only GameBanana's own pictures, of a picture's kind and size
        if url.startswith("https://images.gamebanana.com/") and ext in PICTURES:
            picture = mods_root() / "apercus" / f"{mod_id}{ext}"
            if not picture.is_file():
                picture.parent.mkdir(parents=True, exist_ok=True)
                request = urllib.request.Request(url, headers={"User-Agent": "ctrnative"})
                with urllib.request.urlopen(request, timeout=30) as r:
                    data = r.read((4 << 20) + 1)
                if len(data) <= 4 << 20:
                    picture.write_bytes(data)
            if picture.is_file():
                print(f"image\t{picture}", flush=True)
    if info.get("_sDescription"):
        print("resume\t" + re.sub(r"\s+", " ", info["_sDescription"]).strip(), flush=True)
    for line in plain(info.get("_sText"))[:30]:
        print("texte\t" + line[:400], flush=True)
    return 0


def installe(title_id, mod_id):
    page = get(f"{API}/Mod/{mod_id}/DownloadPage")
    files = [f for f in page.get("_aFiles", []) if f.get("_sAnalysisResult") == "ok" and not f.get("_bContainsExe")
             and Path(f["_sFile"]).suffix.lower() in ARCHIVES]
    if not files:
        print("[mods] " + tr("refusé : aucun fichier de ce mod n'est une archive vérifiée par GameBanana (sans exécutable)"), flush=True)
        return 1
    info = get(f"{API}/Mod/{mod_id}?_csvProperties=_sName,_sVersion,_aSubmitter")
    chosen = files[0]  # shortcut: the first file GameBanana lists; a mod of several files (variants) gets a choice later
    with tempfile.TemporaryDirectory(prefix="ctrnative-mod-") as temp:
        temp = Path(temp)
        archive = temp / ("mod" + Path(chosen["_sFile"]).suffix.lower())
        print("[mods] " + tr("téléchargement de {file} ({size} Kio)", file=chosen['_sFile'], size=chosen['_nFilesize'] >> 10), flush=True)
        request = urllib.request.Request(chosen["_sDownloadUrl"], headers={"User-Agent": "ctrnative"})
        md5 = hashlib.md5()
        with urllib.request.urlopen(request, timeout=60) as r, archive.open("wb") as out:
            while block := r.read(1 << 16):
                out.write(block)
                md5.update(block)
        if archive.stat().st_size != chosen["_nFilesize"] or md5.hexdigest() != chosen.get("_sMd5Checksum", md5.hexdigest()):
            print("[mods] " + tr("refusé : le fichier reçu n'est pas celui annoncé (taille ou MD5)"), flush=True)
            return 1
        extract(archive, temp / "x")
        folders = mod_folders(temp / "x", title_id)
        if not folders and any((temp / "x").rglob("*.chpack")):
            print("[mods] " + tr("refusé : c'est un pack de personnage de CTGP-7 (.chpack), qui ne marche qu'avec CTGP-7"), flush=True)
            return 1
        if not folders and any(re.fullmatch(r"tex1_\d+x\d+_[0-9a-f]{16}_\d+\.png", p.name.lower()) for p in (temp / "x").rglob("*.png")):
            print("[mods] " + tr("refusé : c'est un pack de textures pour l'émulateur Citra (tex1_….png), pas un mod du jeu"), flush=True)
            return 1
        loose = None if folders else loose_romfs(temp / "x")
        if not folders and not loose:
            print("[mods] " + tr("refusé : rien dans l'archive n'est rangé comme un mod 3DS (romfs/ ou code.ips)"), flush=True)
            return 1
        source, named = folders[0] if folders else (loose, None)
        name = re.sub(r'[<>:"/\\|?*]', "", info.get("_sName", str(mod_id))).strip()[:60]
        target = mods_root() / title_id / f"{mod_id} {name}"
        if target.exists():
            shutil.rmtree(target)  # the same mod again: its new version in place of the old
        target.mkdir(parents=True)
        romfs = loose or child(source, "romfs")
        if not romfs.is_dir() and child(source, "gamefs").is_dir():  # CTGP-7's layout (Mario Kart Wii 3DS): gamefs is its RomFS
            romfs = child(source, "gamefs")
            plugins = list(child(source, "resources").glob("*.3gx"))
            if plugins:
                print("[mods] " + tr("son plugin 3GX ({name}) n'est pas chargé : seuls ses fichiers du jeu sont installés",
                                     name=plugins[0].name), flush=True)
        if romfs.is_dir():
            # a PC program shipped with it (a patcher to run by hand) is not the game's data: left out, never run
            pc = [p for p in romfs.rglob("*") if p.is_file() and p.suffix.lower() in PC_FILES]
            shutil.copytree(romfs, target / "romfs", ignore=lambda d, names: [n for n in names if Path(n).suffix.lower() in PC_FILES])
            if pc and not any(p.name.lower() == "ccntpatch.xml" for p in romfs.rglob("*")):  # that patcher: ctrn.py does it
                print("[mods] " + tr("{count} programme(s) pour PC laissé(s) de côté ({names}) : ce mod demande peut-être de les lancer à la main",
                                     count=len(pc), names=", ".join(p.name for p in pc[:3])), flush=True)
        ips = child(source, "code.ips") if child(source, "code.ips").is_file() else child(child(source, "exefs"), "code.ips")
        code_kept = ips.is_file() and named in (None, title_id)
        if code_kept:
            shutil.copy2(ips, target / "code.ips")
        elif ips.is_file():  # its code patch is for another version of the game: its addresses are not this one's
            print("[mods] " + tr("son code.ips est fait pour {named}, pas ce jeu ({title_id}) : laissé de côté", named=named, title_id=title_id), flush=True)
        if not code_kept and not (target / "romfs").is_dir():
            shutil.rmtree(target)
            print("[mods] " + tr("refusé : ce mod ne change que le code d'une autre version du jeu ({named})", named=named), flush=True)
            return 1
        (target / "mod.json").write_text(json.dumps({
            "gamebanana": mod_id, "nom": info.get("_sName"), "version": info.get("_sVersion", ""),
            "auteur": (info.get("_aSubmitter") or {}).get("_sName", ""), "fichier": chosen["_sFile"],
            "code": code_kept}, ensure_ascii=False, indent=1), encoding="utf-8")
        print("[mods] " + tr("installé : {target}", target=target), flush=True)
    return 0


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    command, title_id = sys.argv[1], sys.argv[2].upper()
    try:
        if command == "liste":
            liste(title_id, sys.argv[3], int(sys.argv[4]) if len(sys.argv) > 4 else 1)
        elif command == "apercu":
            sys.exit(apercu(int(sys.argv[2])))
        elif command == "installe":
            sys.exit(installe(title_id, int(sys.argv[3])))
    except Exception as e:  # the network, GameBanana's answer: said to the menu, not a trace
        print("[mods] " + tr("échec : {error}", error=e), flush=True)
        sys.exit(1)
