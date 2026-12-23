#!/usr/bin/env python3
"""Cuts the bus users out of the firmware, as they are. Arguments: a directory with
the sources (main_tdeck.cpp, scroller.c, scroller.h, backend_sx1262.cpp), the target."""
import os, sys

src, out = sys.argv[1:3]
read = lambda f: open(os.path.join(src, f)).read()
def part(s, a, b, past=False):
    i = s.index(a)
    j = s.index(b, i + 1)
    return s[i:j + (len(b) if past else 0)] + "\n"
def put(name, text):
    open(os.path.join(out, name), "w").write(text)

m, sc, sh, r = read("main_tdeck.cpp"), read("scroller.c"), read("scroller.h"), read("backend_sx1262.cpp")
put("lgfx_device.inc", part(m, "class LGFX : public lgfx::LGFX_Device {", "static LGFX lcd;", True))
send = part(m, "typedef uint32_t __attribute__((may_alias)) u32a;", "static void flush_cb(")
put("display.inc", "#if 1\n" + send + part(m, "static void flush_cb(", "/* trackball edges counted in ISRs"))
put("pump.inc", part(sc, "static void pump(", "\n}\n", True))
put("scroller.inc", part(sh, "#define LZ_SC_TILE_PX", "} lz_sc_ops_t;", True))
put("radio.inc", ('#include "lz_radio_hal.h"\n' if "lz_radio_hal.h" in r else "") + part(r, "#define PIN_LORA_NSS", "static volatile bool g_dio_flag;") +
    part(r, "typedef struct { float freq", "static bool     g_net_mt") + part(r, "static const uint32_t RX_SETTLE_MS", "/* tune to a profile and (re)start"))
put("flags.h", "#define HAS_SENDER %d\n#define HAS_GUARD %d\n" % ('#include "disp_send.h"' in m, "g_snd_sel" in (read("disp_send.h") if os.path.exists(os.path.join(src, "disp_send.h")) else "")))
