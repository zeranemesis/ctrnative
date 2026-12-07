"""Deflate64 (zip method 9, what Windows' Explorer writes for big archives), which Python's zipfile and Windows' tar
cannot read: inflated here. Deflate with a 64 KiB window, length code 285 taking 16 extra bits, distance codes 30-31.
  deflate64.py <archive.zip>   self-check: every Deflate64 member inflated and its CRC checked"""
import struct, zlib

LEN_BASE = [3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 3]
LEN_EXTRA = [0] * 8 + [1] * 4 + [2] * 4 + [3] * 4 + [4] * 4 + [5] * 4 + [16]
DIST_BASE = [1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097,
             6145, 8193, 12289, 16385, 24577, 32769, 49153]
DIST_EXTRA = [0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13, 14, 14]
ORDER = [16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15]


def inflate(data):
    # shortcut: decoded bit by bit (zlib's puff), some MB/s; a table decoder when a big mod comes this way
    out, pos, buf, cnt = bytearray(), 0, 0, 0

    def bits(n):
        nonlocal pos, buf, cnt
        while cnt < n:
            buf |= data[pos] << cnt
            pos, cnt = pos + 1, cnt + 8
        v = buf & ((1 << n) - 1)
        buf, cnt = buf >> n, cnt - n
        return v

    def table(lengths):
        counts, offsets = [0] * 16, [0] * 16
        for n in lengths:
            counts[n] += 1
        counts[0] = 0
        for n in range(1, 15):
            offsets[n + 1] = offsets[n] + counts[n]
        symbols = [0] * len(lengths)
        for s, n in enumerate(lengths):
            if n:
                symbols[offsets[n]] = s
                offsets[n] += 1
        return counts, symbols

    def decode(t):
        counts, symbols = t
        code = first = index = 0
        for n in range(1, 16):
            code |= bits(1)
            if code - counts[n] < first:
                return symbols[index + code - first]
            index, first = index + counts[n], (first + counts[n]) << 1
            code <<= 1
        raise ValueError("Deflate64: bad code")

    fixed = None
    while True:
        last, kind = bits(1), bits(2)
        if kind == 0:  # stored: from the next byte
            pos -= cnt // 8
            buf = cnt = 0
            n = struct.unpack_from("<H", data, pos)[0]
            out += data[pos + 4:pos + 4 + n]
            pos += 4 + n
        else:
            if kind == 1:
                fixed = fixed or (table([8] * 144 + [9] * 112 + [7] * 24 + [8] * 8), table([5] * 32))
                lit, dist = fixed
            elif kind == 2:
                hlit, hdist, hclen = bits(5) + 257, bits(5) + 1, bits(4) + 4
                order = [0] * 19
                for i in range(hclen):
                    order[ORDER[i]] = bits(3)
                lencode, lengths = table(order), []
                while len(lengths) < hlit + hdist:
                    s = decode(lencode)
                    if s < 16:
                        lengths.append(s)
                    elif s == 16:
                        lengths += [lengths[-1]] * (3 + bits(2))
                    else:
                        lengths += [0] * (3 + bits(3) if s == 17 else 11 + bits(7))
                lit, dist = table(lengths[:hlit]), table(lengths[hlit:])
            else:
                raise ValueError("Deflate64: bad block")
            while (s := decode(lit)) != 256:
                if s < 256:
                    out.append(s)
                    continue
                s -= 257
                length = LEN_BASE[s] + bits(LEN_EXTRA[s])
                d = decode(dist)
                start = len(out) - DIST_BASE[d] - bits(DIST_EXTRA[d])
                if start < 0:
                    raise ValueError("Deflate64: distance before the start")
                if start + length <= len(out):
                    out += out[start:start + length]
                else:  # the copy overlaps what it writes
                    for i in range(length):
                        out.append(out[start + i])
        if last:
            return bytes(out)


def unzip(path, item):
    """a zipfile.ZipInfo's bytes, its data read after its local header and checked against its CRC"""
    with open(path, "rb") as f:
        f.seek(item.header_offset)
        name, extra = struct.unpack_from("<HH", f.read(30), 26)
        f.seek(item.header_offset + 30 + name + extra)
        data = inflate(f.read(item.compress_size))
    if len(data) != item.file_size or zlib.crc32(data) != item.CRC:
        raise ValueError(f"Deflate64: {item.filename} does not match its CRC")
    return data


if __name__ == "__main__":
    import sys, zipfile
    with zipfile.ZipFile(sys.argv[1]) as z:
        items = [i for i in z.infolist() if i.compress_type == 9 and not i.is_dir()]
        for i in items:
            unzip(sys.argv[1], i)
    print(len(items), "membres Deflate64, CRC justes")
