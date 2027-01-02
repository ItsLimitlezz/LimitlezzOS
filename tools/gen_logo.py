#!/usr/bin/env python3
"""
The LimitlezzOS logo, drawn from one set of numbers. Pillow and numpy only.

One line makes an infinity sign: the left loop in the Meshtastic teal, the right
loop in the MeshCore amber (LQ_C_MESH and LQ_C_CORE in lq_tokens.h). It crosses
itself at 45 degrees and leaves a small gap where it passes under.

Writes the SVGs and PNGs in docs/brand, scripts/favicon.ico for the T-Deck mirror,
and src/ui/lq/assets/lq_logo.c for the device.

Usage: python3 tools/gen_logo.py
"""
import io
import math
import os

import numpy as np
from PIL import Image

BASE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BRAND = os.path.join(BASE, "docs", "brand")
FAVICON = os.path.join(BASE, "scripts", "favicon.ico")
DEVICE = os.path.join(BASE, "src", "ui", "lq", "assets", "lq_logo.c")

TEAL, AMBER = (0x3F, 0xE6, 0xC8), (0xF0, 0xB2, 0x4A)
TILE = (0x0B, 0x22, 0x30), (0x2A, 0x18, 0x48)       # the icon's background, corner to corner
TILE_R = 0.225                                      # its corner radius, of the side

# In units of the loops' radius:
STROKE, GAP = 0.40, 0.13
D = math.sqrt(2)                                    # loop centre: the line crosses at 45 degrees
P = math.sqrt(0.5)                                  # x and y where the straight part meets the loop
BLEND = 0.6                                         # teal becomes amber between -BLEND and BLEND
HALF_W, HALF_H = D + 1 + STROKE / 2, 1 + STROKE / 2


def mark(w, h, r, stroke=STROKE, gap=GAP, ss=8):
    """RGBA array of w x h pixels, the mark centred, loops of radius r pixels."""
    y, x = np.mgrid[0:h * ss, 0:w * ss]
    x, y = ((x + 0.5) / ss - w / 2) / r, ((y + 0.5) / ss - h / 2) / r
    along = (np.abs(x) + np.abs(y)) * P             # past 1 the line is on a loop
    ring = np.abs(np.hypot(np.abs(x) - D, y) - 1)
    over, under = np.abs(x + y) * P, np.abs(x - y) * P      # distance to the two straight parts
    line = np.where(along >= 1, ring, over) <= stroke / 2
    line |= (along < 1) & (under <= stroke / 2) & (over >= stroke / 2 + gap)
    t = np.clip(x / (2 * BLEND) + 0.5, 0, 1)[..., None]
    rgb = np.array(TEAL) * (1 - t) + np.array(AMBER) * t
    a = line[..., None].astype(float)
    small = lambda v: v.reshape(h, ss, w, ss, -1).mean((1, 3))
    alpha = small(a)
    # The colour of a see-through pixel is that of its place on the line, not black.
    rgb = np.where(alpha > 0, small(rgb * a) / np.maximum(alpha, 1e-9), small(rgb))
    return np.concatenate([rgb, alpha * 255], 2).round().astype("uint8")


def tile(size, ss=8):
    y, x = np.mgrid[0:size * ss, 0:size * ss]
    x, y = (x + 0.5) / (size * ss), (y + 0.5) / (size * ss)
    q = np.maximum(np.abs(np.stack([x, y]) - 0.5) - (0.5 - TILE_R), 0)
    a = (np.hypot(q[0], q[1]) <= TILE_R)[..., None].astype(float)
    t = ((x + y) / 2)[..., None]
    rgb = np.array(TILE[0]) * (1 - t) + np.array(TILE[1]) * t
    small = lambda v: v.reshape(size, ss, size, ss, -1).mean((1, 3))
    return Image.fromarray(np.concatenate([small(rgb), small(a) * 255], 2).round().astype("uint8"))


def icon(size):
    """The mark on its tile. Small sizes get a wider mark and a thicker line."""
    fill, stroke, gap = (0.90, 0.52, 0.24) if size <= 20 else (0.84, 0.46, 0.17) if size <= 48 else (0.76, STROKE, GAP)
    r = size * fill / 2 / (D + 1 + stroke / 2)
    return Image.alpha_composite(tile(size), Image.fromarray(mark(size, size, r, stroke, gap)))


def path(cx, cy, r, stroke=STROKE, gap=GAP):
    c = (stroke / 2 + gap) * P                      # where the line stops before it passes under
    p = lambda x, y: "%.2f %.2f" % (cx + x * r, cy + y * r)
    return ("M%s L%s A%.2f %.2f 0 1 0 %s L%s A%.2f %.2f 0 1 1 %s L%s"
            % (p(-c, -c), p(-P, -P), r, r, p(-P, P), p(P, -P), r, r, p(P, P), p(c, c)))


def hexa(c):
    return "#%02X%02X%02X" % c


def svg(w, h, r, background="", defs="", paint="url(#line)"):
    grad = "" if paint != "url(#line)" else (
        '<linearGradient id="line" gradientUnits="userSpaceOnUse" x1="%.2f" y1="0" x2="%.2f" y2="0">'
        '<stop stop-color="%s"/><stop offset="1" stop-color="%s"/></linearGradient>'
        % (w / 2 - BLEND * r, w / 2 + BLEND * r, hexa(TEAL), hexa(AMBER)))
    d = "<defs>%s%s</defs>\n" % (defs, grad) if defs or grad else ""
    return ('<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 %d %d" role="img" aria-label="LimitlezzOS">\n'
            '%s%s<path d="%s" fill="none" stroke="%s" stroke-width="%.2f"/>\n</svg>\n'
            % (w, h, d, background, path(w / 2, h / 2, r), paint, STROKE * r))


def device_image(w=72):
    """Colour and opacity per pixel, the way LVGL 8.3 wants it with 16-bit colour (no swap)."""
    r = (w - 1) / 2 / HALF_W
    h = math.ceil(2 * HALF_H * r) + 1
    out = []
    for px in mark(w, h, r).reshape(-1, 4):
        red, green, blue, a = (int(v) for v in px)
        c = (red >> 3) << 11 | (green >> 2) << 5 | blue >> 3
        out += [c & 0xFF, c >> 8, a]
    rows = "\n".join("  " + " ".join("0x%02x," % b for b in out[i:i + 18]) for i in range(0, len(out), 18))
    return """/* The LimitlezzOS logo, %d x %d. Made by tools/gen_logo.py: change it there. */
#include "lq_logo.h"

static const LV_ATTRIBUTE_MEM_ALIGN uint8_t lq_logo_map[] = {
%s
};

const lv_img_dsc_t lq_logo = {
  .header.cf = LV_IMG_CF_TRUE_COLOR_ALPHA,
  .header.always_zero = 0,
  .header.reserved = 0,
  .header.w = %d,
  .header.h = %d,
  .data_size = sizeof lq_logo_map,
  .data = lq_logo_map,
};
""" % (w, h, rows, w, h)


def write(name, data):
    with open(name, "wb") as f:
        f.write(data if isinstance(data, bytes) else data.encode())
    print("%7d  %s" % (os.path.getsize(name), os.path.relpath(name, BASE)))


def png(im):
    b = io.BytesIO()
    im.save(b, "PNG", optimize=True)
    return b.getvalue()


def main():
    os.makedirs(BRAND, exist_ok=True)
    r = 100
    w, h = 2 * math.ceil(HALF_W * r + 10), 2 * math.ceil(HALF_H * r + 10)
    write(os.path.join(BRAND, "logo.svg"), svg(w, h, r))
    write(os.path.join(BRAND, "logo-black.svg"), svg(w, h, r, paint="#000"))
    write(os.path.join(BRAND, "logo-white.svg"), svg(w, h, r, paint="#FFF"))
    write(os.path.join(BRAND, "logo.png"), png(Image.fromarray(mark(2 * w, 2 * h, 2 * r, ss=4))))
    write(os.path.join(BRAND, "icon.svg"), svg(
        512, 512, 512 * 0.76 / 2 / HALF_W,
        '<rect width="512" height="512" rx="%.1f" fill="url(#tile)"/>\n' % (512 * TILE_R),
        '<linearGradient id="tile" x2="1" y2="1"><stop stop-color="%s"/><stop offset="1" stop-color="%s"/>'
        '</linearGradient>' % tuple(hexa(c) for c in TILE)))
    write(os.path.join(BRAND, "icon-512.png"), png(icon(512)))
    sizes = [icon(s) for s in (48, 32, 16)]
    b = io.BytesIO()
    sizes[0].save(b, "ICO", sizes=[i.size for i in sizes], append_images=sizes[1:])
    write(FAVICON, b.getvalue())
    write(DEVICE, device_image())


if __name__ == "__main__":
    main()
