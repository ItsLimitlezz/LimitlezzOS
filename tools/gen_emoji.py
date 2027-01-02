#!/usr/bin/env python3
"""Make src/ui/lq/fonts/lz_emoji_data.c from the Twemoji pictures.

  curl -L https://github.com/jdecked/twemoji/archive/refs/tags/v16.0.1.tar.gz | tar xz
  curl -O https://unicode.org/Public/emoji/16.0/emoji-test.txt
  python3 tools/gen_emoji.py twemoji-16.0.1/assets/72x72 emoji-test.txt

Every emoji that is one character, 13 px high, with up to 15 colours of its own; and
the ones of the picker once more, larger. Needs only Python.
Twemoji: (c) Twitter, Inc. and other contributors, graphics CC BY 4.0.
"""
import re
import struct
import sys
import zlib
from multiprocessing import Pool
from pathlib import Path

SIZE, PICK_SIZE, COLORS = 13, 20, 15
OUT = Path(__file__).resolve().parent.parent / "src/ui/lq/fonts/lz_emoji_data.c"

# the picker, row by row
PICK = ("😀😂🤣😊😍😘😎🤔😅😉"
        "😢😭😡😱🥳😴🙄🤷🤦👀"
        "👍👎👌🙏👏💪👋🤝❤🔥"
        "✅❌⚠❓📍📡🔋⛰🏕🎉")


def png(path):
    """pixels of a PNG as rows of (r, g, b, a)"""
    data = path.read_bytes()
    assert data[:8] == b"\x89PNG\r\n\x1a\n", path
    at, idat, plte, trns = 8, b"", None, b""
    while at < len(data):
        n, kind = struct.unpack(">I4s", data[at:at + 8])
        body = data[at + 8:at + 8 + n]
        if kind == b"IHDR":
            w, h, depth, ctype, _, _, lace = struct.unpack(">IIBBBBB", body)
            assert lace == 0, path
        elif kind == b"PLTE":
            plte = [tuple(body[i:i + 3]) for i in range(0, n, 3)]
        elif kind == b"tRNS":
            trns = body
        elif kind == b"IDAT":
            idat += body
        at += n + 12
    assert ctype in (0, 3, 4, 6) and (depth == 8 or ctype in (0, 3)), (path, ctype, depth)
    channels = {0: 1, 3: 1, 4: 2, 6: 4}[ctype]
    raw, stride, step = zlib.decompress(idat), (w * depth * channels + 7) // 8, max(1, depth * channels // 8)
    rows, prev, p = [], bytearray(stride), 0
    for _ in range(h):
        f, line = raw[p], bytearray(raw[p + 1:p + 1 + stride])
        p += 1 + stride
        for i in range(stride):
            a = line[i - step] if i >= step else 0
            b, c = prev[i], prev[i - step] if i >= step else 0
            if f == 1: line[i] = (line[i] + a) & 255
            elif f == 2: line[i] = (line[i] + b) & 255
            elif f == 3: line[i] = (line[i] + (a + b) // 2) & 255
            elif f == 4:
                e = a + b - c
                pa, pb, pc = abs(e - a), abs(e - b), abs(e - c)
                line[i] = (line[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        prev, row = line, []
        for x in range(w):
            if ctype == 6: row.append(tuple(line[4 * x:4 * x + 4]))
            elif ctype == 4: row.append((line[2 * x],) * 3 + (line[2 * x + 1],))
            else:
                v = line[x * depth // 8] >> (8 - depth - x * depth % 8) & ((1 << depth) - 1)
                if ctype == 3: row.append(plte[v] + (trns[v] if v < len(trns) else 255,))
                else: row.append((v * 255 // ((1 << depth) - 1),) * 3 + (255,))
        rows.append(row)
    return rows


def shrink(rows, size):
    """the mean over each target pixel, weighted by how solid the source is"""
    n, out = len(rows), []
    k = n / size
    def parts(i):
        lo, hi = i * k, (i + 1) * k
        return [(j, min(hi, j + 1) - max(lo, j)) for j in range(int(lo), min(n, int(hi - 1e-9) + 1))]
    for y in range(size):
        for x in range(size):
            r = g = b = a = 0.0
            for j, wy in parts(y):
                for i, wx in parts(x):
                    p = rows[j][i]
                    m = wx * wy * p[3]
                    r += p[0] * m; g += p[1] * m; b += p[2] * m; a += m
            out.append((r / a, g / a, b / a, a / (k * k)) if a > 0 else (0, 0, 0, 0))
    return out


def dist(p, q):
    """as seen over a dark and over a light background"""
    pa, qa, d = p[3] / 255, q[3] / 255, 0
    for i in range(3):
        e = p[i] * pa - q[i] * qa
        f = e + 255 * (qa - pa)
        d += e * e + f * f
    return d


def palette(px):
    """k-means; the first colours are the ones farthest from those before"""
    pts = [p for p in px if p[3] >= 8]
    pal = [max(pts, key=lambda p: p[3])]
    while len(pal) < COLORS:
        far = max(pts, key=lambda p: min(dist(p, q) for q in pal))
        if min(dist(far, q) for q in pal) < 1: break
        pal.append(far)
    for _ in range(12):
        sets = [[] for _ in pal]
        for p in pts: sets[min(range(len(pal)), key=lambda i: dist(p, pal[i]))].append(p)
        new = []
        for q, s in zip(pal, sets):
            m = sum(p[3] for p in s)
            new.append(tuple(sum(p[i] * p[3] for p in s) / m for i in range(3)) + (m / len(s),) if s else q)
        if new == pal: break
        pal = new
    return pal


def encode(job):
    path, size = job
    px = shrink(png(path), size)
    pal = palette(px)
    out = bytearray()
    for i in range(COLORS):
        r, g, b, _ = pal[i] if i < len(pal) else (0, 0, 0, 0)
        out += struct.pack("<H", round(r * 31 / 255) << 11 | round(g * 63 / 255) << 5 | round(b * 31 / 255))
    nib = [0] + [round(pal[i][3] * 15 / 255) if i < len(pal) else 0 for i in range(COLORS)]
    nib += [0 if p[3] < 8 else 1 + min(range(len(pal)), key=lambda i: dist(p, pal[i])) for p in px]
    if len(nib) & 1: nib.append(0)
    return bytes(out) + bytes(nib[i] << 4 | nib[i + 1] for i in range(0, len(nib), 2))


def key(cp):
    return cp if cp < 0x10000 else cp - 0x1F000


def main():
    pics, test = Path(sys.argv[1]), Path(sys.argv[2]).read_text(encoding="utf-8")
    cps = set(range(0x1F1E6, 0x1F200))                  # the letters flags are made of
    for m in re.finditer(r"^([0-9A-F ]+?)\s*; (fully-qualified|unqualified)", test, re.M):
        seq = [int(c, 16) for c in m[1].split() if c != "FE0F"]
        if len(seq) == 1: cps.add(seq[0])
    cps = [c for c in cps if c > 0xFF and (pics / f"{c:x}.png").exists()]
    assert all(0x2000 <= c < 0x10000 or 0x1F000 <= c < 0x20000 for c in cps)
    cps.sort(key=key)
    pick = [ord(c) for c in PICK]
    assert len(set(pick)) == len(pick) and set(pick) <= set(cps)
    with Pool() as pool:
        small = pool.map(encode, [(pics / f"{c:x}.png", SIZE) for c in cps], 16)
        large = pool.map(encode, [(pics / f"{c:x}.png", PICK_SIZE) for c in pick])

    def nums(data): return "\n".join(",".join(map(str, data[i:i + 40])) + "," for i in range(0, len(data), 40))
    OUT.write_text(f"""/* Generated by tools/gen_emoji.py, do not edit.
 * Twemoji 16.0.1, (c) Twitter, Inc. and other contributors, CC BY 4.0
 * (https://creativecommons.org/licenses/by/4.0/); made smaller, fewer colours. */
#include "../lz_emoji.h"

/* sorted; characters from U+1F000 on without the 0x1F000 */
const uint16_t lz_emoji_key[LZ_EMOJI_N] = {{
{nums([key(c) for c in cps])}
}};
/* per picture: {COLORS} colours (RGB565), then half bytes: 0, how solid each is, the pixels */
const uint8_t lz_emoji_px[LZ_EMOJI_N][LZ_EMOJI_BYTES(LZ_EMOJI_SIZE)] = {{
{chr(10).join("{" + ",".join(map(str, d)) + "}," for d in small)}
}};
const uint32_t lz_emoji_pick[LZ_EMOJI_PICK_N] = {{
{",".join(f"0x{c:X}" for c in pick)}
}};
const uint8_t lz_emoji_pick_px[LZ_EMOJI_PICK_N][LZ_EMOJI_BYTES(LZ_EMOJI_PICK_SIZE)] = {{
{chr(10).join("{" + ",".join(map(str, d)) + "}," for d in large)}
}};
""")
    print(f"{len(cps)} emoji, {sum(map(len, small)) + sum(map(len, large)) + 2 * len(cps)} bytes; LZ_EMOJI_N must be {len(cps)}, LZ_EMOJI_PICK_N {len(pick)}")


if __name__ == "__main__":
    main()
