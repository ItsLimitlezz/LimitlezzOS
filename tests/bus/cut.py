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
put("display.inc", ("#if 1\n" + send + part(m, "static void flush_cb(", "/* trackball edges counted in ISRs"))
    .replace("static void lz_disp_release(", 'extern "C" void lz_disp_release('))       # as it was before the display task
put("pump.inc", part(sc, "static void pump(", "\n}\n", True))
put("strips.inc", part(sc, "static void holes_at(", "\n}\n", True) + "static void strips(int x0, int x1, int rows_all)\n{\n" + part(sc, "    O->begin();\n", ", false);", True) + "    O->frame(0, px_all);\n}\n")
if '#include "disp_send.h"' in m:            # when the next frame begins, and what loop() does until then
    put("loop.inc", part(sc, "#define FRAME_MS", "\n", True) + part(sc, "static void next_frame(", "\n}\n", True) +
        "static void frame_over(uint32_t now) { next_frame(now%s); }\nstatic void loop_pause(uint32_t t0)\n{\n" % (", false" if "bool still)" in sc else "") +
        part(m, "    uint32_t due = lvgl_due_ms();", "#else\n    delay(5);") + "}\n")
put("scroller.inc", part(sh, "#define LZ_SC_TILE_PX", "} lz_sc_ops_t;", True))
rx = r.index("static const uint32_t RX_SETTLE_MS")          # up to the end of apply_profile()
rx = r[rx:r.index("\n}\n", r.index("static void apply_profile(", rx)) + 3]
put("radio.inc", "".join('#include "%s"\n' % h for h in ("lz_radio_hal.h", "lz_radio.h") if '#include "%s"' % h in r) + part(r, "#define PIN_LORA_NSS", "static volatile bool g_dio_flag;") +
    part(r, "typedef struct { float freq", "static bool     g_net_mt") + rx)
put("flags.h", "#define HAS_SD_BUS %d\n" % os.path.exists(os.path.join(src, "sd_write.h")) + "#define HOLE_COLS %d\n#define HAS_LOCK %d\n#define HAS_STROBE %d\n#define HAS_SENDER %d\n#define HAS_GUARD %d\n#define GUARD_ASKS %d\n" % (2 if "g_hole[x >> 1]" in sc else 1, os.path.exists(os.path.join(src, "disp_lock.h")), "strobe_test(" in m, '#include "disp_send.h"' in m, "g_snd_sel" in (read("disp_send.h") if os.path.exists(os.path.join(src, "disp_send.h")) else ""), "lz_radio_shares_bus" in m))
