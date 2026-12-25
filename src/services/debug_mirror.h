/* debug_mirror: shows the device's screen on a computer, pixel for pixel, over
 * the USB serial console. Host side: scripts/tdeck_mirror.py.
 *
 * Every pixel LVGL flushes to the panel is also compared with a shadow copy;
 * only 16x16 tiles that really changed are sent, between UI frames. Each tile
 * carries a CRC, and once everything is sent the device reports a checksum of
 * the whole screen, so the host can tell "identical" from "still catching up".
 *
 * Device -> host lines start with 0x1E so they can share the port with the
 * text console and the debug trace:
 *   hello <proto> <w> <h>            mirror switched on (host: forget old pixels)
 *   f <tile> <crc16> <base64>        tile pixels, RGB565 LE, run-length encoded
 *   h <crc16>                        nothing pending; CRC over all tile CRCs
 *   s <json>                         which page, focus, tabs... (when it changes)
 *   t <n> / x <x> <y> <w> <h> <text> n visible labels follow (when they change)
 *   p <ms> <fps> <heapK> <battery%>  once a second
 *   k <key> <char> <src>             a key reached the UI (typed text is sent as '*',
 *                                    a letter that opens Search as 'x')
 *   d <x> <y> / u <x> <y>            finger down / up
 *   m <x> <y>                        finger moved while down (at most every 50 ms)
 *   bye <reason>
 * Host -> device lines start with '@' (not echoed, don't keep the screen awake):
 *   @on (also the keep-alive)  @off  @full  @key <name>  @char <code>
 *   @down <x> <y>  @move <x> <y>  @up
 *   @sd ...: see card_copy.h
 *
 * Runs on the UI task only. Costs nothing but one branch per flush when off.
 */
#ifndef LZ_DEBUG_MIRROR_H
#define LZ_DEBUG_MIRROR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LZ_MIRROR_W    320
#define LZ_MIRROR_H    240
#define LZ_MIRROR_TILE 16
#define LZ_MIRROR_TX   (LZ_MIRROR_W / LZ_MIRROR_TILE)
#define LZ_MIRROR_TILES (LZ_MIRROR_TX * (LZ_MIRROR_H / LZ_MIRROR_TILE))
#define LZ_MIRROR_RS   '\x1e'
#define LZ_MIRROR_TIMEOUT_MS 6000      /* off when the host stops sending @on */

typedef struct {
    /* write all n bytes; false = the host is not reading (the mirror stops) */
    bool     (*write)(const char *buf, size_t n);
    uint32_t (*clock)(void);           /* milliseconds */
    void    *(*alloc)(size_t n);       /* shadow frame, 150 KB, kept once allocated */
} lz_mirror_io_t;

void lz_mirror_init(const lz_mirror_io_t *io);
bool lz_mirror_on(void);
bool lz_mirror_line(const char *line);                /* one '@' line; false = not understood */

/* display flush hook; px is RGB565, native byte order */
void lz_mirror_flush(int x1, int y1, int x2, int y2, const uint16_t *px);
void lz_mirror_poll(uint32_t budget_ms);              /* main loop: send what's pending; 0 = only the sign of life */
bool lz_mirror_shows(const uint16_t *px);             /* tests: is this whole screen the picture it has? */

/* pointer from the host. Call from the touch driver's read callback; returns
 * true while the host owns the pointer (then x, y and down are set). */
bool lz_mirror_pointer(int *x, int *y, bool *down);

/* input that happened, for replaying it into another device or the simulator */
void lz_mirror_note_key(const char *name, int ch, const char *src);
void lz_mirror_note_touch(bool down, int x, int y);
void lz_mirror_note_move(int x, int y);             /* call on every sample while down */

int  lz_mirror_selftest(char *err, int cap);          /* 0 = ok */

/* --- provided by the UI (src/ui/ui_mirror.c) --- */
void lz_mirror_ui_invalidate(void);                   /* redraw everything */
void lz_mirror_ui_key(const char *name, int ch);
int  lz_mirror_ui_state(char *out, size_t cap);       /* JSON object */
int  lz_mirror_ui_texts(void (*fn)(void *ctx, int x, int y, int w, int h, const char *text), void *ctx);
void lz_mirror_ui_perf(int *fps, int *heap_kb, int *battery);

#ifdef __cplusplus
}
#endif
#endif
