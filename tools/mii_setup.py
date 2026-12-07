#!/usr/bin/env python3
"""The console owner's Mii, asked once: python mii_setup.py <user folder> [--test]

A 3DS asks its owner for a Mii the first time it is used. Here: a Mii imported from one's own console (a Mii file
of 0x5C or 0x60 bytes, or the console's CFL_DB.dat), made in a simple editor (no 3D preview: drawing a Mii takes
the console's own Mii data), or none (the host then hands the games its generic one).
Writes <user folder>/mii.bin (the 0x5C bytes of a Mii, as 3dbrew lays them out), or mii.skipped when refused.
Not read from a QR code: those are encrypted with a key of the console's."""
import struct, sys
from pathlib import Path
from tr import tr  # the words in the player's language (CTRN_LANG)

SIZE = 0x5C

# the host's generic Mii (services.cpp, owner_mii), the editor's starting point
def generic():
    m = bytearray(SIZE)
    m[0x00], m[0x02], m[0x03] = 3, 0x10, 0x30
    m[0x04:0x18] = bytes.fromhex("D285B6B300C8850A" "98391EE4" "40F407B73710" "0000")
    m[0x18:0x1A] = bytes.fromhex("A600")
    m[0x2E:0x48] = bytes.fromhex("4040" "0000" "2101" "02684418" "26344614" "8112" "1768" "0D00" "0029" "0052" "4850")
    set_name(m, "Player")
    return m

def set_name(m, name):
    text = name[:10].encode("utf-16-le").ljust(20, b"\0")
    m[0x1A:0x2E] = text  # the Mii's name
    m[0x48:0x5C] = text  # its author's

def get_name(m):
    return bytes(m[0x1A:0x2E]).decode("utf-16-le", "replace").split("\0")[0]

# the fields the editor offers: label, offset, bytes of the word, first bit, bits, values (count or names)
COLORS = ["Rouge", "Orange", "Jaune", "Vert clair", "Vert", "Bleu", "Bleu clair", "Rose", "Violet", "Marron", "Blanc", "Noir"]
FIELDS = [
    ("Sexe", 0x18, 2, 0, 1, ["Homme", "Femme"]),
    ("Couleur favorite", 0x18, 2, 10, 4, COLORS),
    ("Taille", 0x2E, 1, 0, 7, 128),
    ("Corpulence", 0x2F, 1, 0, 7, 128),
    ("Forme du visage", 0x30, 1, 1, 4, 12),
    ("Teint", 0x30, 1, 5, 3, 7),
    ("Coiffure", 0x32, 1, 0, 8, 132),
    ("Couleur des cheveux", 0x33, 1, 0, 3, 8),
    ("Yeux", 0x34, 4, 0, 6, 60),
    ("Couleur des yeux", 0x34, 4, 6, 3, 6),
    ("Sourcils", 0x38, 4, 0, 5, 24),
    ("Nez", 0x3C, 2, 0, 5, 18),
    ("Bouche", 0x3E, 2, 0, 6, 36),
    ("Moustache", 0x40, 2, 5, 3, 6),
    ("Barbe", 0x42, 2, 0, 3, 6),
    ("Lunettes", 0x44, 2, 0, 4, 9),
]
FORMATS = {1: "<B", 2: "<H", 4: "<I"}

def get_field(m, field):
    _, at, size, bit, bits, _ = field
    return struct.unpack_from(FORMATS[size], m, at)[0] >> bit & ((1 << bits) - 1)

def set_field(m, field, value):
    _, at, size, bit, bits, values = field
    count = values if isinstance(values, int) else len(values)
    if not 0 <= value < count:
        raise ValueError(tr("{field}: {value} hors de 0..{top}", field=tr(field[0]), value=value, top=count - 1))
    mask = ((1 << bits) - 1) << bit
    word = struct.unpack_from(FORMATS[size], m, at)[0]
    struct.pack_into(FORMATS[size], m, at, word & ~mask | value << bit)

# a Mii out of a file of one's console: a Mii alone (0x5C bytes, or 0x60 with its CRC), or the first of CFL_DB.dat
def imported(data):
    if data[:4] == b"CFOG":  # the console's Mii database: 100 places of 0x5C from 8
        for i in range(100):
            m = data[8 + i * SIZE:8 + (i + 1) * SIZE]
            if len(m) == SIZE and m[0] == 3 and any(m[0x1A:0x2E]):
                return bytearray(m)
        raise ValueError(tr("ce CFL_DB.dat ne contient aucun Mii"))
    if len(data) not in (SIZE, 0x60):
        raise ValueError(tr("{size} octets : un fichier de Mii en fait 92 ou 96", size=len(data)))
    if data[0] != 3:
        raise ValueError(tr("ce n'est pas un Mii de 3DS (version {version})", version=data[0]))
    return bytearray(data[:SIZE])

def save(folder, m):
    folder.mkdir(parents=True, exist_ok=True)
    (folder / "mii.bin").write_bytes(bytes(m))
    (folder / "mii.skipped").unlink(missing_ok=True)

def ask(folder):
    import tkinter as tk
    from tkinter import filedialog, messagebox, ttk
    m = generic()
    set_name(m, "")
    root = tk.Tk()
    root.title(tr("Votre Mii"))
    ttk.Label(root, text=tr("Créez le Mii du propriétaire de la console, comme au premier allumage d'une 3DS.\n"
                            "Sans aperçu 3D ; il se modifie plus tard en relançant tools\\mii_setup.py."),
              justify="left").grid(row=0, column=0, columnspan=4, padx=12, pady=(12, 6), sticky="w")
    name = tk.StringVar()
    ttk.Label(root, text=tr("Nom (10 caractères)")).grid(row=1, column=0, padx=12, sticky="w")
    entry = ttk.Entry(root, textvariable=name, width=16)
    entry.grid(row=1, column=1, sticky="w")
    entry.focus()
    widgets = []

    def show():  # the Mii's values into the widgets
        name.set(get_name(m))
        for field, variable in widgets:
            values = field[5]
            value = get_field(m, field)
            variable.set(value if isinstance(values, int) else tr(values[min(value, len(values) - 1)]))

    for i, field in enumerate(FIELDS):
        row, column = 2 + i // 2, i % 2 * 2
        ttk.Label(root, text=tr(field[0])).grid(row=row, column=column, padx=12, pady=2, sticky="w")
        values = field[5]
        if isinstance(values, int):
            variable = tk.IntVar()
            widget = ttk.Spinbox(root, from_=0, to=values - 1, textvariable=variable, width=6)
        else:
            variable = tk.StringVar()
            widget = ttk.Combobox(root, values=[tr(v) for v in values], textvariable=variable, state="readonly", width=12)
        widget.grid(row=row, column=column + 1, padx=(0, 12), sticky="w")
        widgets.append((field, variable))
    show()

    def bring():
        nonlocal m
        path = filedialog.askopenfilename(title=tr("Un Mii de votre 3DS"), filetypes=[(tr("Mii ou CFL_DB.dat"), "*.*")])
        if not path:
            return
        try:
            m = imported(Path(path).read_bytes())
        except (OSError, ValueError) as error:
            messagebox.showerror(tr("Import impossible"), str(error))
            return
        show()

    def done():
        if not name.get().strip():
            messagebox.showerror(tr("Nom manquant"), tr("Donnez un nom à votre Mii."))
            return
        try:
            for field, variable in widgets:
                values = field[5]
                value = int(variable.get()) if isinstance(values, int) else [tr(v) for v in values].index(variable.get())
                if value != get_field(m, field):  # one left as it came is kept, even past what the editor offers
                    set_field(m, field, value)
        except (ValueError, tk.TclError) as error:
            messagebox.showerror(tr("Valeur refusée"), str(error))
            return
        set_name(m, name.get().strip())
        save(folder, m)
        root.destroy()

    def skip():  # the generic Mii, and not asked again
        folder.mkdir(parents=True, exist_ok=True)
        (folder / "mii.skipped").write_bytes(b"")
        root.destroy()

    buttons = ttk.Frame(root)
    buttons.grid(row=3 + len(FIELDS) // 2, column=0, columnspan=4, pady=12)
    ttk.Button(buttons, text=tr("Importer de ma 3DS…"), command=bring).pack(side="left", padx=6)
    ttk.Button(buttons, text=tr("Valider"), command=done).pack(side="left", padx=6)
    ttk.Button(buttons, text=tr("Passer (Mii générique)"), command=skip).pack(side="left", padx=6)
    root.protocol("WM_DELETE_WINDOW", root.destroy)  # closed: asked again next time
    if "--test" in sys.argv:
        root.after(300, root.destroy)
    root.mainloop()

def self_check():
    m = generic()
    assert len(m) == SIZE and get_name(m) == "Player"
    for field in FIELDS:  # each field written and read back, its neighbours untouched
        values = field[5]
        top = (values if isinstance(values, int) else len(values)) - 1
        before = bytes(m)
        set_field(m, field, top)
        assert get_field(m, field) == top, field[0]
        set_field(m, field, 0)
        assert get_field(m, field) == 0, field[0]
        changed = [i for i in range(SIZE) if m[i] != before[i]]
        assert all(field[1] <= i < field[1] + field[2] for i in changed), field[0]
        m[:] = before
    assert get_field(m, FIELDS[6]) == 0x21 and get_field(m, FIELDS[8]) == 2  # the generic one's hair and eyes
    for field in FIELDS:  # the generic Mii within what the editor offers
        values = field[5]
        assert get_field(m, field) < (values if isinstance(values, int) else len(values)), field[0]
    assert imported(bytes(m) + b"\0\0\0\0") == m
    database = b"CFOG" + b"\0\0\0\0" + bytes(SIZE) + bytes(m)
    assert imported(database) == m
    for bad in (b"abc", bytes([4]) + bytes(SIZE - 1)):
        try:
            imported(bad)
            raise AssertionError("accepted")
        except ValueError:
            pass

if __name__ == "__main__":
    self_check()
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    ask(Path(sys.argv[1]))
