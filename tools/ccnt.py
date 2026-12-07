"""A mod's CCNTpatch.xml applied to the game's SystemData/CreatorClassNameTable.szs, natively: what the Windows
patcher such mods ship (Every File Explorer's patcher.exe, to run by hand) does. The table says which C++ class makes
each object of a level; a mod adding objects (Super Mario 3D Land: new map parts) adds its rows there.

The .szs: Yaz0 holding a NARC holding one BYML (version 1, little-endian: Super Mario 3D Land's). The patch: that BYML
as Every File Explorer writes it in XML (<C0> an array, <C1> a dictionary, <A0 Name= StringValue=> a string); its rows
go into the table's array, those already there (same ObjectName) left out."""
import struct
import xml.etree.ElementTree as ET

STRING, ARRAY, DICT, STRINGS = 0xA0, 0xC0, 0xC1, 0xC2


def read_byml(data):
    """the BYML as Python: str (as bytes), list, dict, or (type, raw word) for the other values"""
    assert data[:4] == b"YB\x01\x00", data[:4]  # shortcut: version 1 little-endian only (SM3DL), others when a mod needs them
    keys_at, strings_at, root_at = struct.unpack_from("<3I", data, 4)

    def table(at):
        if not at:
            return []
        count = struct.unpack_from("<I", data, at)[0] >> 8
        offsets = struct.unpack_from(f"<{count + 1}I", data, at + 4)
        return [data[at + offsets[i]:data.index(b"\0", at + offsets[i])] for i in range(count)]

    keys, strings = table(keys_at), table(strings_at)

    def value(kind, word):
        if kind == STRING:
            return strings[word]
        if kind in (ARRAY, DICT):
            return node(word)
        return (kind, word)

    def node(at):
        kind, count = data[at], struct.unpack_from("<I", data, at)[0] >> 8
        if kind == ARRAY:
            kinds = data[at + 4:at + 4 + count]
            words = struct.unpack_from(f"<{count}I", data, at + 4 + (count + 3 & ~3))
            return [value(k, w) for k, w in zip(kinds, words)]
        assert kind == DICT, hex(kind)
        out = {}
        for i in range(count):
            word, v = struct.unpack_from("<II", data, at + 4 + 8 * i)
            out[keys[word & 0xFFFFFF]] = value(word >> 24, v)
        return out

    return node(root_at)


def write_byml(root):
    keys, strings = set(), set()

    def collect(v):
        if isinstance(v, bytes):
            strings.add(v)
        elif isinstance(v, list):
            for x in v:
                collect(x)
        elif isinstance(v, dict):
            keys.update(v)
            for x in v.values():
                collect(x)

    collect(root)
    keys, strings = sorted(keys), sorted(strings)  # sorted: the game finds a key by bisection
    key_index, string_index = {k: i for i, k in enumerate(keys)}, {s: i for i, s in enumerate(strings)}
    out = bytearray(16)

    def align():
        out.extend(b"\0" * (-len(out) % 4))

    def table(items):
        if not items:
            return 0
        at = len(out)
        offsets, o = [], 4 + 4 * (len(items) + 1)
        for s in items:
            offsets.append(o)
            o += len(s) + 1
        out.extend(struct.pack("<I", STRINGS | len(items) << 8) + struct.pack(f"<{len(items) + 1}I", *offsets, o))
        for s in items:
            out.extend(s + b"\0")
        align()
        return at

    keys_at, strings_at = table(keys), table(strings)

    def kind_word(v):
        if isinstance(v, bytes):
            return STRING, string_index[v]
        if isinstance(v, list):
            return ARRAY, None
        if isinstance(v, dict):
            return DICT, None
        return v

    def node(v):
        at = len(out)
        if isinstance(v, list):
            items = [(kind_word(x), x) for x in v]
            out.extend(struct.pack("<I", ARRAY | len(v) << 8) + bytes(k for (k, _), _ in items))
            align()
            words_at = len(out)
            out.extend(b"\0" * 4 * len(v))
            slots = [(words_at + 4 * i, w, x) for i, ((_, w), x) in enumerate(items)]
        else:
            items = sorted(v.items(), key=lambda kv: key_index[kv[0]])
            out.extend(struct.pack("<I", DICT | len(v) << 8))
            slots = []
            for k, x in items:
                kind, w = kind_word(x)
                out.extend(struct.pack("<I", key_index[k] | kind << 24) + b"\0" * 4)
                slots.append((len(out) - 4, w, x))
        for slot, w, x in slots:
            struct.pack_into("<I", out, slot, node(x) if w is None else w)
        return at

    root_at = node(root)
    out[:16] = b"YB\x01\x00" + struct.pack("<3I", keys_at, strings_at, root_at)
    return bytes(out)


def narc_files(data):
    """(the NARC's bytes before its file data, [each file's bytes]); its BTAF lists each file's start and end"""
    assert data[:4] == b"NARC", data[:4]
    at = struct.unpack_from("<H", data, 0xC)[0]
    sections = {}
    while at < len(data):
        sections[data[at:at + 4]] = at
        at += struct.unpack_from("<I", data, at + 4)[0]
    btaf, gmif = sections[b"BTAF"], sections[b"GMIF"]
    count = struct.unpack_from("<I", data, btaf + 8)[0]
    spans = [struct.unpack_from("<II", data, btaf + 12 + 8 * i) for i in range(count)]
    return data[:gmif + 8], [data[gmif + 8 + s:gmif + 8 + e] for s, e in spans], btaf, gmif


def narc_write(head, files, btaf, gmif):
    head, body = bytearray(head), bytearray()
    for i, f in enumerate(files):
        struct.pack_into("<II", head, btaf + 12 + 8 * i, len(body), len(body) + len(f))
        body += f + b"\xff" * (-len(f) % 4)
    struct.pack_into("<I", head, gmif + 4, 8 + len(body))
    out = head + body
    struct.pack_into("<I", out, 8, len(out))
    return bytes(out)


def yaz0_stored(data):
    """Yaz0 every byte a literal (no compression: the game unpacks it the same)"""
    out = bytearray(b"Yaz0" + struct.pack(">I", len(data)) + bytes(8))
    for i in range(0, len(data), 8):
        out += b"\xff" + data[i:i + 8]
    return bytes(out)


def from_xml(e):
    if e.tag == "C0":
        return [from_xml(c) for c in e]
    if e.tag == "C1":
        return {c.get("Name").encode(): from_xml(c) for c in e}
    if e.tag == "A0":
        return e.get("StringValue").encode()
    raise ValueError(f"CCNTpatch.xml: <{e.tag}> not read")  # shortcut: strings, arrays, dictionaries; numbers when a patch has them


def patch(szs, xml_bytes, unpacked):
    """the .szs with the patch's rows added. unpacked: Yaz0 to bytes (ctrn.py's)"""
    head, files, btaf, gmif = narc_files(unpacked(szs))
    table = read_byml(files[0])
    root = ET.fromstring(xml_bytes)
    rows = from_xml(root.find("C0"))
    have = {r.get(b"ObjectName") for r in table}
    added = [r for r in rows if r.get(b"ObjectName") not in have]
    names = [r.get(b"ObjectName", b"") for r in table]
    table += added
    if names == sorted(names):  # the game's is in order (found by bisection, maybe): kept so
        table.sort(key=lambda r: r.get(b"ObjectName", b""))
    files[0] = write_byml(table)
    return yaz0_stored(narc_write(head, files, btaf, gmif)), len(added)


if __name__ == "__main__":  # self-check: the game's table read and written back gives the same table
    import sys
    sys.path.insert(0, __file__.rsplit("\\", 1)[0])
    import romfs, ctrn
    rom = sys.argv[1]
    tree = romfs.read_tree(rom, romfs.level3(rom)[0])
    path, off, size = tree.dirs["SystemData"].files["CreatorClassNameTable.szs"]
    with open(path, "rb") as f:
        f.seek(off)
        szs = f.read(size)
    head, files, btaf, gmif = narc_files(ctrn.unpacked(szs))
    table = read_byml(files[0])
    assert read_byml(write_byml(table)) == table
    names = [r.get(b"ObjectName", b"") for r in table]
    print(len(table), "rows; sorted by ObjectName:", names == sorted(names), table[:3])
    xml = b'<?xml version="1.0"?><Root><C0><C1><A0 Name="ClassName" StringValue="FixMapParts"/>' \
          b'<A0 Name="ObjectName" StringValue="FirstLevel"/></C1></C0></Root>'
    new, n = patch(szs, xml, ctrn.unpacked)
    t2 = read_byml(narc_files(ctrn.unpacked(new))[1][0])
    row = {b"ClassName": b"FixMapParts", b"ObjectName": b"FirstLevel"}
    assert n == 1 and len(t2) == len(table) + 1 and row in t2 and t2 == sorted(t2, key=lambda r: r.get(b"ObjectName", b""))
    assert patch(new, xml, ctrn.unpacked)[1] == 0
    print("ok")
