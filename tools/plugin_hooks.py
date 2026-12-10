"""A plugin's writes into a game's code (its hooks), translated guarded.

Each group it wrote (a hook: ldr pc, [pc, #-4] and its address; or one word) becomes, in the code given to 3dsrecomp,
a branch to a relay of its own, the relays translated apart at RELAYS. A relay reads the game's memory: the plugin's
words there, their version runs, else the game's own; then on after the group. A plugin hooks when it likes (CTGP-7's
plugin: some functions long after the game ran them): as on the console, a hook works from when it is written, no
sooner. A relay changes no register nor flag but what the instructions it runs change; it reads no word of its own
(no literal), so nothing of it needs to be in the game's memory."""
import struct

RELAYS = 0x01000000  # unused by games (their code from 0x00100000, heaps from 0x08000000); a branch reaches it
HOOK = 0xE51FF004    # ldr pc, [pc, #-4]


def const(rd, value):
    """rd = value: mov and up to three orr, one byte each"""
    value &= 0xFFFFFFFF
    out = [0xE3A00000 | rd << 12 | value & 0xFF]
    for k in (1, 2, 3):
        if b := value >> 8 * k & 0xFF:
            out.append(0xE3800000 | rd << 16 | rd << 12 | (16 - 4 * k) << 8 | b)
    return out


def jump(target):
    """to target, every register and flag as it was: target on the stack, popped into pc with r0"""
    return [0xE24DD008, 0xE58D0000, *const(0, target), 0xE58D0004, 0xE8BD8001]


def conditional(cond, body):
    """body only when cond holds (body: words that do not depend on where they are)"""
    if cond == 0xE:
        return body
    return [cond << 28 | 0x0A000000, 0xEA000000 | (len(body) - 1) & 0xFFFFFF, *body]


def uses_pc(x):
    """an instruction that reads pc (its result depends on where it is), as those relocate() does not know"""
    kind = x >> 26 & 3
    if kind == 0:
        opcode = x >> 21 & 0xF
        reads_rn = opcode not in (0xD, 0xF) or x >> 4 & 9 == 9  # mov, mvn have none; multiplies, extra loads do
        return (reads_rn and x >> 16 & 0xF == 15) or (not x >> 25 & 1 and (x & 0xF == 15 or (x >> 4 & 1 and x >> 8 & 0xF == 15)))
    if kind == 1:
        if x >> 25 & 1 and x >> 4 & 1:  # media instructions (uxth, sxtb, usat...): Rn 15 there is "none"
            return x & 0xF == 15
        return x >> 16 & 0xF == 15 or (x >> 25 & 1 and x & 0xF == 15)
    if x >> 25 & 7 == 0b100:  # ldm, stm
        return x >> 16 & 0xF == 15
    if x >> 25 & 7 == 0b110:  # coprocessor loads and stores
        return x >> 16 & 0xF == 15
    return False


def relocate(x, at, read):
    """the instruction x that was at `at`, as words that do the same anywhere (read: a word of the code then); None
    when not known how"""
    cond = x >> 28
    if cond == 0xF:
        return None
    if x >> 25 & 7 == 0b101:  # b, bl
        offset = x & 0xFFFFFF
        offset -= (offset & 0x800000) << 1
        link = const(14, at + 4) if x >> 24 & 1 else []
        return conditional(cond, link + jump(at + 8 + offset * 4))
    if x & 0x0FFFFFF0 == 0x012FFF10:  # bx
        return [x]
    if x & 0x0FFFFFF0 == 0x012FFF30:  # blx register
        return None if x & 0xF == 14 else conditional(cond, const(14, at + 4) + [0xE12FFF10 | x & 0xF])
    if x & 0x0F7F0000 == 0x051F0000:  # ldr rd, [pc, #imm]
        rd, imm = x >> 12 & 0xF, x & 0xFFF
        value = read(at + 8 + (imm if x >> 23 & 1 else -imm))
        return conditional(cond, jump(value) if rd == 15 else const(rd, value))
    if x & 0x0FEF0000 in (0x028F0000, 0x024F0000) and x >> 12 & 0xF != 15:  # add, sub rd, pc, #imm
        rotate, imm = (x >> 8 & 0xF) * 2, x & 0xFF
        imm = (imm >> rotate | imm << (32 - rotate)) & 0xFFFFFFFF if rotate else imm
        value = at + 8 + (imm if x & 0x0FEF0000 == 0x028F0000 else -imm)
        return conditional(cond, const(x >> 12 & 0xF, value))
    if x & 0x0F3F0F00 == 0x0D1F0A00:  # vldr s, [pc, #imm]: through r0, kept on the stack
        s, offset = (x >> 12 & 0xF) << 1 | x >> 22 & 1, (x & 0xFF) * 4
        value = read((at + 8 & ~3) + (offset if x >> 23 & 1 else -offset))
        return conditional(cond, [0xE24DD004, 0xE58D0000, *const(0, value),
                                  0xEE000A10 | (s >> 1) << 16 | (s & 1) << 7, 0xE59D0000, 0xE28DD004])
    return None if uses_pc(x) else [x]


def guard(code, text_start, words):
    """(the code to translate, the relays' bytes, the relays' function starts, the game's new function starts,
    groups left as plain patches) for the plugin's words {address: word} over the game's code"""
    word = lambda image, a: struct.unpack_from("<I", image, a - text_start)[0]
    patched = bytearray(code)
    for a, w in words.items():
        struct.pack_into("<I", patched, a - text_start, w)
    groups, addresses = [], sorted(words)
    for a in addresses:
        if groups and a in groups[-1]:
            continue
        groups.append((a, a + 4) if words[a] == HOOK and a + 4 in words else (a,))
    out, relays, relay_starts, game_starts, plain = bytearray(code), [], [], [], 0
    for group in groups:
        end = group[-1] + 4
        original = [relocate(word(code, a), a, lambda at: word(code, at)) for a in group]
        if words[group[0]] == HOOK and len(group) == 2:
            mine = jump(words[group[1]])
        else:
            mine = relocate(words[group[0]], group[0], lambda at: word(patched, at))
        here = RELAYS + len(relays) * 4
        if None in original or mine is None or abs(here - (group[0] + 8)) >= 1 << 25:
            for a in group:
                struct.pack_into("<I", out, a - text_start, words[a])
            plain += 1
            game_starts.append(end)
            continue
        original = [w for part in original for w in part] + jump(end)
        mine = mine + jump(end)
        checks = []
        for a in group:
            checks += [*const(0, a), 0xE5900000, *const(1, words[a]), 0xE0200001, 0xE16F0F10, 0xE1A002A0, 0xE0022000]
        head = [0xE24DD010, 0xE58D0000, 0xE58D1004, 0xE58D2008, 0xE3A02001, *checks, 0xE2622000]
        size = len(head) + len(const(0, 0xFFFFFFFF)) * 2 + 4  # the selection below, its constants at their longest
        at_original = here + size * 4
        at_mine = at_original + len(original) * 4
        select = const(0, at_original) + const(1, at_mine - at_original)
        select += [0xE0011002, 0xE0800001, 0xE58D000C, 0xE8BD8007]
        select += [0xE320F000] * (size - len(head) - len(select))  # nop up to the fixed size
        relays += head + select + original + mine
        relay_starts += [here, at_original, at_mine]
        struct.pack_into("<I", out, group[0] - text_start, 0xEA000000 | (here - (group[0] + 8)) >> 2 & 0xFFFFFF)
        game_starts.append(end)
        game_starts += [a + 4 for a, x in zip(group, (word(code, a) for a in group)) if x >> 25 & 7 == 0b101 and
                        x >> 24 & 1 or x & 0x0FFFFFF0 == 0x012FFF30]  # where an original call returns
    return bytes(out), struct.pack(f"<{len(relays)}I", *relays), relay_starts, sorted(set(game_starts)), plain


if __name__ == "__main__":
    # a check: a hook and a changed comparison, the game's words around
    base = 0x100000
    game = struct.pack("<8I", 0xE92D4010, 0xE24DD008, 0xE3500028, 0xEB000010, 0xE59F0004, 0xE1A00000, 0, 0x12345678)
    translated, relays, starts, game_starts, plain = guard(game, base, {
        0x100000: HOOK, 0x100004: 0x07001234, 0x100008: 0xE3500C01, 0x10000C: 0xE320F000, 0x100010: 0xE3A00001})
    assert plain == 0 and len(starts) == 12, (plain, starts)
    first = struct.unpack_from("<I", translated, 0)[0]
    assert first >> 24 == 0xEA and base + 8 + ((first & 0xFFFFFF) - ((first & 0x800000) << 1)) * 4 == RELAYS
    assert struct.unpack_from("<I", translated, 4)[0] == 0xE24DD008  # the second word of the hook: the game's
    assert game_starts == [0x100008, 0x10000C, 0x100010, 0x100014], game_starts
    assert relocate(0xE59F0004, 0x100010, lambda a: 0x12345678 if a == 0x10001C else 0) == const(0, 0x12345678)
    assert relocate(0xEB000010, 0x10000C, None)[:len(const(14, 0x100010))] == const(14, 0x100010)
    assert relocate(0xE08FF100, 0, None) is None  # add pc, pc, r0, lsl #2: a jump table
    assert relocate(0xE1A0F00E, 0, None) == [0xE1A0F00E]  # mov pc, lr
    assert relocate(0xE6FF1070, 0, None) == [0xE6FF1070]  # uxth r1, r0
    print("ok")
