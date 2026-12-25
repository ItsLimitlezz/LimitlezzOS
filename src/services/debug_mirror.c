/* debug_mirror: implementation, see debug_mirror.h for the protocol. */
#include "debug_mirror.h"
#include "card_copy.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define T LZ_MIRROR_TILE

static lz_mirror_io_t g_io;
static bool      g_on;
static bool      g_no_ui;                      /* selftest: there is no UI to ask */
static uint16_t *g_fb;                         /* shadow of the panel */
static uint8_t   g_dirty[(LZ_MIRROR_TILES + 7) / 8];
static int       g_ndirty, g_cursor;
static uint16_t  g_tcrc[LZ_MIRROR_TILES];      /* CRC of each tile as last sent */
static bool      g_hash_due;
static uint32_t  g_seen_ms, g_ui_ms, g_perf_ms;
static uint32_t  g_state_crc, g_text_crc;

/* host pointer: a press must be seen down at least once by the touch driver,
 * even if down and up arrive between two of its polls */
static struct { bool own, down, seen, up; int x, y; } g_ptr;

/* RLE worst case: one length byte per 128 literal pixels */
#define RLE_MAX (T * T * 2 + T * T / 128 + 1)
static char g_line[32 + (RLE_MAX + 2) / 3 * 4 + 2];

static uint16_t crc16(uint16_t c, const void *data, size_t n)      /* CCITT, init 0xFFFF */
{
    const uint8_t *p = (const uint8_t *)data;
    while(n--) {
        uint8_t x = (uint8_t)(c >> 8) ^ *p++;
        x ^= x >> 4;
        c = (uint16_t)((c << 8) ^ ((uint16_t)x << 12) ^ ((uint16_t)x << 5) ^ x);
    }
    return c;
}

static uint32_t fnv(uint32_t h, const char *s)
{
    while(*s) h = (h ^ (uint8_t)*s++) * 16777619u;
    return (h ^ 0xFFu) * 16777619u;                   /* separator */
}

static uint32_t now(void) { return g_io.clock ? g_io.clock() : 0; }

static void stop(void) { g_on = false; g_ptr.own = false; }

static bool put(const char *buf, size_t n)
{
    if(!g_on) return false;
    if(!g_io.write(buf, n)) { stop(); return false; }
    return true;
}

/* one text line: RS + formatted text + newline */
static bool putf(const char *fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 1, 2)))
#endif
    ;

static bool putf(const char *fmt, ...)
{
    char b[640];
    va_list ap;
    b[0] = LZ_MIRROR_RS;
    va_start(ap, fmt);
    int n = vsnprintf(b + 1, sizeof b - 2, fmt, ap);
    va_end(ap);
    if(n < 0) return false;
    if(n > (int)sizeof b - 3) n = (int)sizeof b - 3;
    b[1 + n] = '\n';
    return put(b, (size_t)n + 2);
}

static void mark(int t)
{
    uint8_t bit = (uint8_t)(1u << (t & 7));
    if(!(g_dirty[t >> 3] & bit)) { g_dirty[t >> 3] |= bit; g_ndirty++; }
}

static void mark_all(void) { for(int t = 0; t < LZ_MIRROR_TILES; t++) mark(t); }

/* n < 128: n+1 literal pixels follow; else the next pixel repeats n-126 times */
static int rle(const uint16_t *px, int n, uint8_t *out)
{
    int o = 0, i = 0;
    while(i < n) {
        int run = 1;
        while(i + run < n && run < 129 && px[i + run] == px[i]) run++;
        if(run >= 2) {
            out[o++] = (uint8_t)(run + 126);
            out[o++] = (uint8_t)px[i]; out[o++] = (uint8_t)(px[i] >> 8);
            i += run;
            continue;
        }
        int lit = 1;
        while(i + lit < n && lit < 128 && !(i + lit + 1 < n && px[i + lit] == px[i + lit + 1])) lit++;
        out[o++] = (uint8_t)(lit - 1);
        for(int k = 0; k < lit; k++) { out[o++] = (uint8_t)px[i + k]; out[o++] = (uint8_t)(px[i + k] >> 8); }
        i += lit;
    }
    return o;
}

static int base64(const uint8_t *in, int n, char *out)
{
    static const char A[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int o = 0;
    for(int i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < n ? (uint32_t)in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
        out[o++] = A[v >> 18];
        out[o++] = A[(v >> 12) & 63];
        out[o++] = i + 1 < n ? A[(v >> 6) & 63] : '=';
        out[o++] = i + 2 < n ? A[v & 63] : '=';
    }
    return o;
}

static bool send_tile(int t)
{
    uint16_t px[T * T];
    static uint8_t enc[RLE_MAX + 2];
    const uint16_t *src = g_fb + (t / LZ_MIRROR_TX) * T * LZ_MIRROR_W + (t % LZ_MIRROR_TX) * T;
    for(int y = 0; y < T; y++) memcpy(px + y * T, src + y * LZ_MIRROR_W, T * 2);
    g_tcrc[t] = crc16(0xFFFF, px, sizeof px);
    int n = snprintf(g_line, 32, "%cf %d %04x ", LZ_MIRROR_RS, t, g_tcrc[t]);
    n += base64(enc, rle(px, T * T, enc), g_line + n);
    g_line[n++] = '\n';
    return put(g_line, (size_t)n);
}

void lz_mirror_init(const lz_mirror_io_t *io) { g_io = *io; }
bool lz_mirror_on(void) { return g_on; }
bool lz_mirror_shows(const uint16_t *px) { return g_on && !memcmp(g_fb, px, LZ_MIRROR_W * LZ_MIRROR_H * 2); }

static void hello(void)
{
    g_state_crc = g_text_crc = 0;
    g_ui_ms = g_perf_ms = now() - 10000;
    putf("hello 1 %d %d", LZ_MIRROR_W, LZ_MIRROR_H);
}

static void start(void)
{
    if(!g_io.write) return;
    if(!g_fb) g_fb = (uint16_t *)(g_io.alloc ? g_io.alloc(LZ_MIRROR_W * LZ_MIRROR_H * 2) : NULL);
    g_on = true;
    if(!g_fb) { putf("bye no memory"); stop(); return; }
    /* the host starts from a black screen too, so black tiles need no sending */
    memset(g_fb, 0, LZ_MIRROR_W * LZ_MIRROR_H * 2);
    memset(g_dirty, 0, sizeof g_dirty);
    g_ndirty = 0;
    for(int t = 0; t < LZ_MIRROR_TILES; t++) g_tcrc[t] = crc16(0xFFFF, g_fb, T * T * 2);
    g_hash_due = true;
    hello();
    if(!g_no_ui) lz_mirror_ui_invalidate();    /* fills the shadow on the next frame */
}

bool lz_mirror_line(const char *line)
{
    int x, y, c;
    char w[12];
    if(line[0] != '@') return false;
    if(lz_card_line(line, &g_io)) return true;
    line++;
    g_seen_ms = now();
    if(!strcmp(line, "on"))  { if(!g_on) start(); return true; }
    if(!g_on) return !strcmp(line, "off");
    if(!strcmp(line, "off")) { putf("bye off"); stop(); return true; }
    if(!strcmp(line, "full")) { mark_all(); g_hash_due = true; hello(); return true; }
    if(sscanf(line, "key %11s", w) == 1)   { lz_mirror_ui_key(w, 0); return true; }
    if(sscanf(line, "char %d", &c) == 1)   { if(c >= 32 && c < 127) lz_mirror_ui_key("char", c); return true; }
    bool down = sscanf(line, "down %d %d", &x, &y) == 2;
    if(down || sscanf(line, "move %d %d", &x, &y) == 2) {
        if(x < 0 || y < 0 || x >= LZ_MIRROR_W || y >= LZ_MIRROR_H) return true;
        if(down) { g_ptr.own = g_ptr.down = true; g_ptr.seen = g_ptr.up = false; }
        if(g_ptr.own) { g_ptr.x = x; g_ptr.y = y; }
        return true;
    }
    if(!strcmp(line, "up")) { g_ptr.up = true; return true; }
    return false;
}

bool lz_mirror_pointer(int *x, int *y, bool *down)
{
    if(!g_ptr.own) return false;
    *x = g_ptr.x; *y = g_ptr.y;
    if(g_ptr.up && g_ptr.seen) { g_ptr.own = false; *down = false; return true; }
    g_ptr.seen = true;
    *down = true;
    return true;
}

void lz_mirror_flush(int x1, int y1, int x2, int y2, const uint16_t *px)
{
    if(!g_on) return;
    int w = x2 - x1 + 1;
    for(int y = y1; y <= y2; y++, px += w) {
        if(y < 0 || y >= LZ_MIRROR_H) continue;
        uint16_t *row = g_fb + y * LZ_MIRROR_W;
        for(int x = x1; x <= x2; ) {
            int end = (x / T + 1) * T;                 /* stay inside one tile */
            if(end > x2 + 1) end = x2 + 1;
            if(x >= 0 && end <= LZ_MIRROR_W && memcmp(row + x, px + (x - x1), (size_t)(end - x) * 2)) {
                memcpy(row + x, px + (x - x1), (size_t)(end - x) * 2);
                mark(y / T * LZ_MIRROR_TX + x / T);
                g_hash_due = true;
            }
            x = end;
        }
    }
}

static void hash_text(void *ctx, int x, int y, int w, int h, const char *text)
{
    char b[32];
    snprintf(b, sizeof b, "%d %d %d %d", x, y, w, h);
    uint32_t *c = (uint32_t *)ctx;
    *c = fnv(fnv(*c, b), text);
}

static void send_text(void *ctx, int x, int y, int w, int h, const char *text)
{
    (void)ctx;
    putf("x %d %d %d %d %s", x, y, w, h, text);
}

static void send_ui(void)
{
    static char js[560];
    lz_mirror_ui_state(js, sizeof js);
    uint32_t c = fnv(2166136261u, js);
    if(c != g_state_crc) { g_state_crc = c; putf("s %s", js); }

    c = 2166136261u;
    int n = lz_mirror_ui_texts(hash_text, &c);
    if(c != g_text_crc) {
        g_text_crc = c;
        putf("t %d", n);
        lz_mirror_ui_texts(send_text, NULL);
    }
}

void lz_mirror_poll(uint32_t budget_ms)
{
    lz_card_poll(&g_io);
    if(!g_on) return;
    uint32_t t0 = now();
    if(t0 - g_seen_ms > LZ_MIRROR_TIMEOUT_MS) { putf("bye timeout"); stop(); return; }
    /* walking every label costs milliseconds too: less often while the picture
     * is still moving, and within the budget like everything else */
    if(!g_no_ui && budget_ms && t0 - g_ui_ms >= (g_ndirty ? 250u : 100u)) { g_ui_ms = t0; send_ui(); }
    if(!g_no_ui && t0 - g_perf_ms >= 1000) {
        int fps, heap, batt;
        g_perf_ms = t0;
        lz_mirror_ui_perf(&fps, &heap, &batt);
        putf("p %lu %d %d %d", (unsigned long)t0, fps, heap, batt);
    }
    for(int scanned = 0; g_on && g_ndirty > 0 && scanned < LZ_MIRROR_TILES && now() - t0 < budget_ms; scanned++) {
        int t = g_cursor;
        g_cursor = (g_cursor + 1) % LZ_MIRROR_TILES;
        uint8_t bit = (uint8_t)(1u << (t & 7));
        if(!(g_dirty[t >> 3] & bit)) continue;
        g_dirty[t >> 3] &= (uint8_t)~bit;
        g_ndirty--;
        send_tile(t);
    }
    if(g_ndirty == 0 && g_hash_due) {
        uint8_t b[LZ_MIRROR_TILES * 2];                 /* fixed byte order for the host */
        for(int i = 0; i < LZ_MIRROR_TILES; i++) { b[2 * i] = (uint8_t)g_tcrc[i]; b[2 * i + 1] = (uint8_t)(g_tcrc[i] >> 8); }
        g_hash_due = false;
        putf("h %04x", crc16(0xFFFF, b, sizeof b));
    }
}

void lz_mirror_note_key(const char *name, int ch, const char *src) { if(g_on) putf("k %s %d %s", name, ch, src); }
static int g_move_x, g_move_y;
static uint32_t g_move_ms;
void lz_mirror_note_touch(bool down, int x, int y)
{
    if(!g_on) return;
    g_move_x = x; g_move_y = y; g_move_ms = now();
    putf("%c %d %d", down ? 'd' : 'u', x, y);
}

void lz_mirror_note_move(int x, int y)
{
    if(!g_on || (x == g_move_x && y == g_move_y)) return;
    uint32_t t = now();
    if(t - g_move_ms < 50) return;
    g_move_x = x; g_move_y = y; g_move_ms = t;
    putf("m %d %d", x, y);
}

/* ---- selftest: encoder round trip, dirty tracking, pointer latch, stall ---- */
static int  st_lines, st_tiles;
static bool st_stall;
static char st_last[80];
static bool st_write(const char *b, size_t n)
{
    if(st_stall) return false;
    st_lines++;
    if(n > 2 && b[1] == 'f') st_tiles++;
    snprintf(st_last, sizeof st_last, "%.*s", (int)(n < 60 ? n - 1 : 60), b);
    return true;
}
static uint32_t st_ms;
static uint32_t st_clock(void) { return st_ms; }
static void *st_alloc(size_t n) { static uint16_t fb[LZ_MIRROR_W * LZ_MIRROR_H]; return n <= sizeof fb ? fb : NULL; }

int lz_mirror_selftest(char *err, int cap)
{
    lz_mirror_io_t sv = g_io, io = { st_write, st_clock, st_alloc };
    uint16_t *sv_fb = g_fb;
    int rc = 1;
    #define ST(c, m) do { if(!(c)) { snprintf(err, (size_t)cap, "%s", m); goto out; } } while(0)

    uint16_t in[256], back[256];
    uint8_t enc[RLE_MAX + 2];
    for(int pat = 0; pat < 4; pat++) {
        for(int i = 0; i < 256; i++)
            in[i] = (uint16_t)(pat == 0 ? 0x1234 : pat == 1 ? i * 77 : pat == 2 ? i / 3 : (i % 7 < 3 ? 5 : i));
        int n = rle(in, 256, enc), o = 0;
        ST(n <= RLE_MAX, "rle: output larger than the worst case");
        for(int i = 0; i < n; ) {
            int c = enc[i++];
            if(c < 128) for(int k = 0; k <= c && o < 256; k++, i += 2) back[o++] = (uint16_t)(enc[i] | enc[i + 1] << 8);
            else { for(int k = 0; k < c - 126 && o < 256; k++) back[o++] = (uint16_t)(enc[i] | enc[i + 1] << 8); i += 2; }
        }
        ST(o == 256 && !memcmp(in, back, sizeof in), "rle: round trip");
    }
    ST(crc16(0xFFFF, "123456789", 9) == 0x29B1, "crc16 check value");

    stop(); g_no_ui = true; g_fb = NULL; st_stall = false; st_ms = 1000; st_tiles = 0;
    lz_mirror_init(&io);
    lz_mirror_line("@on");
    lz_mirror_line("@full");
    lz_mirror_poll(1000);
    ST(g_on && st_tiles == LZ_MIRROR_TILES && g_ndirty == 0, "first poll must send every tile");
    ST(st_last[1] == 'h', "checksum must follow the last tile");
    uint16_t px[4] = { 1, 2, 3, 4 };
    st_tiles = 0;
    lz_mirror_flush(15, 15, 16, 16, px);               /* touches four tiles */
    lz_mirror_flush(15, 15, 16, 16, px);               /* same pixels: nothing new */
    lz_mirror_poll(1000);
    ST(st_tiles == 4, "only changed tiles are sent");
    px[0] = 9; st_tiles = 0;
    lz_mirror_flush(15, 15, 16, 16, px);
    lz_mirror_poll(0);                                 /* a list moves */
    ST(st_tiles == 0, "without time no tile is sent");
    lz_mirror_poll(1000);
    ST(st_tiles == 1, "a tile that had to wait is sent later");

    int x = 0, y = 0; bool down = false;
    lz_mirror_line("@down 10 20"); lz_mirror_line("@up");
    ST(lz_mirror_pointer(&x, &y, &down) && down && x == 10 && y == 20, "pointer: press lost");
    ST(lz_mirror_pointer(&x, &y, &down) && !down, "pointer: release lost");
    ST(!lz_mirror_pointer(&x, &y, &down), "pointer: must be handed back");

    lz_mirror_note_touch(true, 5, 5);
    st_lines = 0;
    lz_mirror_note_move(9, 9);                         /* too soon */
    st_ms += 50; lz_mirror_note_move(5, 5);            /* has not moved */
    ST(st_lines == 0, "drag: only real, spaced movement is sent");
    lz_mirror_note_move(5, 30);
    ST(st_lines == 1 && !strcmp(st_last + 1, "m 5 30"), "drag: movement lost");

    st_ms += LZ_MIRROR_TIMEOUT_MS + 1;
    lz_mirror_poll(1000);
    ST(!g_on, "must stop without keep-alive");
    lz_mirror_line("@on"); st_stall = true;
    lz_mirror_poll(1000);
    ST(!g_on, "must stop when the host does not read");
    rc = 0;
out:
    stop();
    g_no_ui = false; g_io = sv; g_fb = sv_fb;
    #undef ST
    return rc;
}
