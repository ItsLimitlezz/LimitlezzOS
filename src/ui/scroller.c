/* Scroll compositor, see scroller.h.
 *
 * A picture of the list is kept in a ring in PSRAM. In Glass the wallpaper
 * stands still while the list moves over it, so the ring cannot hold finished
 * pixels. Each pixel is instead "colour + weight x background", where the
 * background is one of the fixed full-screen wallpapers (sharp, blurred,
 * blurred + tint). LVGL fills it through its own drawing code: only the last
 * step, blending into a buffer, is replaced (sc_blend). In Solid and Outdoor
 * the background is one colour, and the pixels are finished.
 *
 * The same format holds what lies over the list (header, hint bar) and the
 * focus lens, which LVGL draws on top of everything.
 *
 * Reading PSRAM is what a frame costs: a miss in the data cache takes as long as
 * composing ten pixels or more, and nothing stays in the cache until the next
 * frame. So everything is kept in cells, 8 lines high and one column wide, whose
 * pixels lie in the order they are used in. A cache line holds 2 columns of
 * colours or 4 of weights. One byte per cell says what is in it: a cell of bare
 * background, of one colour or of a common pattern (the edge of a panel) needs
 * nothing else from the ring.
 *
 * Frames go out by landscape columns, the way the panel refreshes itself, and
 * leave out what cannot change: the inside of the header, the side margins.
 *
 * The pages of Home are kept as if they lay below each other in one list, and a
 * frame shows two of them side by side (F.x).
 *
 * Nothing here is thread-safe or needs to be: one core composes a frame in less
 * time than the panel takes to receive it. The rest of that wait goes into
 * drawing the lines that come into view next (pump). */
#ifdef __XTENSA__
#pragma GCC optimize("O2")            /* our sources are built with -Os */
#endif
#include "scroller.h"
#include "ui.h"
#include "ui_debug.h"
#include "lq/lq.h"
#include "perf/lz_perf.h"
#include "pix/lz_pix.h"
#include "src/draw/sw/lv_draw_sw.h"
#include "../services/debug_trace.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SW        320
#define SH        240
#define SLICE     8                   /* lines of a cell, drawn by LVGL at a time */
#define ROWS      128                 /* rows of cells kept of the list, a power of two */
#define AHEAD     40                  /* lines drawn before they come into view */
#define AHEAD_IDLE 96                 /* the same while nothing moves: a trackball jump needs them at once */
#define OVER_ROWS (SH / SLICE)
#define LENS_ROWS 33
#define LENS_H    (LENS_ROWS * SLICE)
#define SETTLE_MS 120                 /* still for this long: LVGL draws the screen again */
#define GLIDE_MS  100                 /* a trackball jump */
#define GLIDE_MAX 200                 /* px; further than that it jumps */
#define OTHERS    12

/* what a cell holds */
enum {
    C_COPY = 0,                       /* + background: nothing but that */
    C_OPAQUE = 8,                     /* c */
    C_OVER = 16,                      /* + background: c + w x background */
    C_MIX = 24,                       /* pixels of several kinds, or of the soft edge of a panel: see m */
    C_FLAT = 128,                     /* + index into g_flat: one colour */
    C_PAT = 192,                      /* + index into g_pat: looks like the cells beside it */
};
#define FLATS 64
#define PATS  64
#define PAT_RUN 4                     /* as many equal cells side by side make a pattern */

/* c: colour already multiplied by its share. w: 0..32 share of the background.
 * m, only for C_MIX: the background of this pixel | 128 on the soft edge of a
 * panel, where w is panel share << 4 | background share, both 0..15.
 * Only what the kind of a cell needs is written, and valid. */
typedef struct {
    lv_color_t *c;                    /* 2 columns side by side, then the next row of cells below */
    uint8_t *w, *m;                   /* 4 columns side by side */
    uint8_t *kind;                    /* [row][column] */
    int16_t (*ext)[2];                /* per row of cells: the columns that differ from the bare background */
    int rows;
} layer_t;
#define TILE_C(l, x, r) ((l)->c + (((x) >> 1) * (l)->rows + (r)) * 2 * SLICE + ((x) & 1) * SLICE)
#define TILE_B(p, l, x, r) ((p) + (((x) >> 2) * (l)->rows + (r)) * 4 * SLICE + ((x) & 3) * SLICE)

static const lz_sc_ops_t *O;
static lv_disp_t *g_disp;
static void (*g_next_start)(lv_disp_drv_t *);
static bool     g_on = true, g_ready, g_failed;
static layer_t  g_list, g_over, g_lens, g_top;       /* g_top: above the lens (key hints) */
static int16_t  g_ext_list[ROWS][2], g_ext_over[OVER_ROWS][2], g_ext_top[OVER_ROWS][2], g_ext_lens[LENS_ROWS][2];
static int16_t  g_tag[ROWS];          /* which cell row of the list is in it, -1 = none */
static bool     g_weak[ROWS];         /* drawn before all its rows of the list existed */
static bool     g_over_ok[OVER_ROWS];
static uint8_t  *g_solid;             /* [row][column] of g_over: a bit per line that hides the list */
static uint16_t g_flat[FLATS];
static int      g_flat_n;
/* The edge of a panel is the same cell a few hundred times. Such a cell is kept
 * once: a cache line that stays where it is. w and c as in a layer; bg: the
 * background | 16 x how many lines from here on are the same */
typedef struct { uint16_t c[SLICE]; uint8_t w[SLICE], bg[SLICE]; } pat_t;
static pat_t    *g_pat;
static int      g_pat_n;
/* the wallpapers by columns, made when a list first shows them */
static struct { const lv_color_t *of; lv_color_t *px; int done; } g_bg[LZ_SC_BGS + 2];
static uint8_t  g_bg_used[2];         /* [1]: on Home, which has other wallpapers */
/* two columns each: from line, to line of what opaque parts above the list hide,
 * once in the upper and once in the lower half. The same all across a strip */
static uint8_t  g_hole[SW / 2][4] __attribute__((aligned(4)));
static bool     g_holes_ok;
static uint32_t *g_cap;               /* SLICE lines being drawn */
static unsigned g_frames, g_lens_frames;

/* ---- state of the screen that is shown ---- */
static int8_t   g_elig = -1;          /* -1 = not checked since the last rebuild */
static bool     g_opaque;             /* Solid, Outdoor: no wallpaper */
static lv_color_t g_bgcol;
static int      g_height;             /* of the list; a change moves everything */
static int      g_view;               /* list line at the top of the viewport on the panel */
static int      g_px0, g_px1;         /* columns the last frame drew into */
static lv_area_t g_lens_was;          /* where it drew the lens; x2 < x1 = nowhere */
static int      g_lens_w, g_lens_h, g_lens_ext;   /* what g_lens holds, 0 = nothing */

static bool     g_expect, g_scrolled, g_lens_moved, g_due, g_bypass, g_building, g_moving;
static lv_area_t g_others[OTHERS];
static int      g_others_n;
static uint32_t g_last_ms, g_reset_ms;
static int      g_settle;
static bool     g_glide_req;
static int      g_glide_from;
static uint32_t g_glide_t0;
static uint32_t g_slice_us = 1500;

static struct { uint32_t compose, lines, rows, wait, period_max, px, time[LZ_SC_T_COUNT], frames, last, slices; } T;

/* the frame being made */
static struct { int view, v0, v1, y0, y1, x; bool lens;   /* v: the list, y: what is sent, x: <= 0, where its column 0 is */
    lv_area_t lens_at; int lens_y0;   /* where line 0 of the lens would be */
    const lv_color_t *bg[LZ_SC_BGS];  /* by columns: [x * SH + y] */
} F;

/* Home: its pages, beside each other. The empty places before the first and after
 * the last count as pages too, so page p starts at line PAGE_LINE(p) of g_list */
static struct { lv_obj_t *view; int x; } P;           /* x: where page 0 is on the panel */
#define PAGE_LINES (18 * SLICE)                       /* 140 of them are seen */
#define PAGE_LINE(p) (((p) + 1) * PAGE_LINES)
static int page_at(int x) { return (x - P.x + 64 * SW) / SW - 64; }    /* rounded down */

static lv_obj_t *body_get(void) { lv_obj_t *b = lz_nav_scroll(); return b ? b : P.view; }

bool lz_sc_enabled(void) { return g_on && g_ready; }
bool lz_sc_moving(void)  { return g_moving || g_due; }
unsigned lz_sc_frames(void) { return g_frames; }
int  lz_sc_pages_at(void) { return P.x; }
bool lz_sc_defers(void)  { return g_on && g_ready && g_elig == 1; }

/* scrolltest, see the end of this file */
static struct {
    int phase, last;                  /* 0 = old path, 1 = new, 2 = jumps on the new one */
    int px, dir, secs, start_y;
    uint32_t t0, jump_at, jumps, jump_us, jump_f0;
    bool on, was_on, jump_wait;
    lv_obj_t *body;
    unsigned visit, rebuilds;
} B;

static bool touching(void)            /* or a list still glides after a flick */
{
    for(lv_indev_t *i = lv_indev_get_next(NULL); i; i = lv_indev_get_next(i))
        if(i->proc.state == LV_INDEV_STATE_PRESSED || lv_indev_get_scroll_obj(i)) return true;
    return false;
}
bool lz_sc_busy(void)                 /* from the scroll event until the list has rested */
{
    return B.on || g_scrolled || g_due || g_glide_from || (g_moving && lv_tick_elaps(g_last_ms) < SETTLE_MS) || touching();
}

/* in internal RAM, and never inlined into a function that is not */
#ifdef LZ_TARGET_TDECK
#include "esp_attr.h"
#define SC_HOT IRAM_ATTR __attribute__((noinline))
#define COST(px, rows)
#else
#define SC_HOT __attribute__((noinline))
void sim_cost(int px, int rows);      /* the time it takes the T-Deck, on the clock of sim/scroll_test.c */
#define COST(px, rows) sim_cost(px, rows)
#endif

/* ================= inner loops =================
 * A tile that is sent is stored by columns, and so are the wallpapers. A row of
 * cells is drawn from left to right, and those that look alike together: a line
 * after the other, each across all of them. ds, ss: bytes to the next column. */

typedef uint32_t __attribute__((may_alias)) u32a;
typedef uint16_t __attribute__((may_alias)) u16a;
#define M_ODD  0x07E0F81Fu            /* of two pixels in a word: R and B of one, G of the other */
#define M_EVEN 0xF81F07E0u
#define TWO(p) (!((p) & 2))           /* two lines at a time? */

static inline __attribute__((always_inline)) uint32_t scale(uint32_t c, uint32_t w)      /* c * w / 32: the lower half */
{
    c = (((c | c << 16) & M_ODD) * w >> 5) & M_ODD;
    return c + (c >> 16);
}

/* w times. The processor can do that without spending time on counting, but GCC
 * takes the registers of the arguments for in use until the function returns, and
 * a counter must not be in one of those */
#define FOR_W(...) do { int i_ = w; __asm__ volatile("" : "+r"(i_)); do { __VA_ARGS__ } while(--i_); __asm__("" : : "r"(w)); } while(0)
#ifdef __XTENSA__
#define DONE __asm__("" : : : "a2", "a3", "a4", "a5", "a6", "a7")        /* nothing in them is needed any more */
#else
#define DONE
#endif

/* w > 0 columns of n > 0 lines. In a tile of odd height every other column starts
 * in the middle of a word, so each half of them is done by itself */
static SC_HOT void b_copy(uint8_t *d, int ds, const uint8_t *s, int ss, int w, int n)
{
    if(ds & 2) {
        if(w > 1) b_copy(d + ds, ds * 2, s + ss, ss * 2, w >> 1, n);
        ds *= 2; ss *= 2; w = (w + 1) >> 1;
    }
    const uintptr_t at = ((uintptr_t)d ^ (uintptr_t)s) | (uintptr_t)(ds | ss);        /* both on the same side of a word? */
    if(n == SLICE && TWO(at | (uintptr_t)d)) {
        FOR_W(
            uint32_t a = ((const u32a *)s)[0], b = ((const u32a *)s)[1], c = ((const u32a *)s)[2], e = ((const u32a *)s)[3];
            ((u32a *)d)[0] = a; ((u32a *)d)[1] = b; ((u32a *)d)[2] = c; ((u32a *)d)[3] = e;
            d += ds; s += ss;
        );
        DONE;
        return;
    }
    if(n == SLICE && TWO(at)) {
        FOR_W(
            uint32_t a = *(const u16a *)s, b = *(const u32a *)(s + 2), c = *(const u32a *)(s + 6),
                     e = *(const u32a *)(s + 10), f = *(const u16a *)(s + 14);
            *(u16a *)d = (uint16_t)a; *(u32a *)(d + 2) = b; *(u32a *)(d + 6) = c; *(u32a *)(d + 10) = e; *(u16a *)(d + 14) = (uint16_t)f;
            d += ds; s += ss;
        );
        DONE;
        return;
    }
    do {
        uint8_t *t = d;
        const uint8_t *f = s;
        if(n > 1 && TWO(at | (uintptr_t)d)) {
            FOR_W( uint32_t v = *(const u32a *)f; f += ss; *(u32a *)t = v; t += ds; );
            d += 4; s += 4; n -= 2;
        } else {
            FOR_W( uint32_t v = *(const u16a *)f; f += ss; *(u16a *)t = (uint16_t)v; t += ds; );
            d += 2; s += 2; n--;
        }
    } while(n > 0);
    DONE;
}

static SC_HOT void b_fill(uint8_t *d, int ds, uint32_t c, int w, int n)
{
    if(ds & 2) {
        if(w > 1) b_fill(d + ds, ds * 2, c, w >> 1, n);
        ds *= 2; w = (w + 1) >> 1;
    }
    c |= c << 16;
    do {
        uint8_t *t = d;
        if(n > 1 && TWO((uintptr_t)d | (uintptr_t)ds)) {
            FOR_W( *(u32a *)t = c; t += ds; );
            d += 4; n -= 2;
        } else {
            FOR_W( *(u16a *)t = (uint16_t)c; t += ds; );
            d += 2; n--;
        }
    } while(n > 0);
    DONE;
}

/* c + k x background */
static SC_HOT void b_over(uint8_t *d, int ds, const uint8_t *s, int ss, int w, int n, uint32_t c, uint32_t k)
{
    if(ds & 2) {
        if(w > 1) b_over(d + ds, ds * 2, s + ss, ss * 2, w >> 1, n, c, k);
        ds *= 2; ss *= 2; w = (w + 1) >> 1;
    }
    c |= c << 16;
    do {
        uint8_t *t = d;
        const uint8_t *f = s;
        if(n > 1 && TWO((uintptr_t)d | (uintptr_t)s | (uintptr_t)(ds | ss))) {
            FOR_W(
                uint32_t v = *(const u32a *)f;
                f += ss;
                *(u32a *)t = (((v & M_ODD) * k >> 5 & M_ODD) | (((v & M_EVEN) >> 5) * k & M_EVEN)) + c;
                t += ds;
            );
            d += 4; s += 4; n -= 2;
        } else {
            FOR_W( uint32_t v = *(const u16a *)f; f += ss; *(u16a *)t = (uint16_t)(scale(v, k) + c); t += ds; );
            d += 2; s += 2; n--;
        }
    } while(n > 0);
    DONE;
}

/* a cell; c is aligned */
static inline __attribute__((always_inline)) void k_copy(lv_color_t *d, const lv_color_t *c)
{
    const u32a *f = (const u32a *)c;
    uint32_t a = f[0], b = f[1], e = f[2], g = f[3];
    if(TWO((uintptr_t)d)) {
        u32a *t = (u32a *)d;
        t[0] = a; t[1] = b; t[2] = e; t[3] = g;
    } else {
        u32a *t = (u32a *)(d + 1);
        d[0].full = (uint16_t)a;
        t[0] = a >> 16 | b << 16; t[1] = b >> 16 | e << 16; t[2] = e >> 16 | g << 16;
        d[7].full = (uint16_t)(g >> 16);
    }
}

/* c + w x what is at s, 32 = nothing but that. Around text most pixels are */
#define PX(i, k) do { \
        uint32_t o = (k); \
        if(o == 32) d[i] = s[i]; \
        else if(!o) d[i] = c[i]; \
        else d[i].full = (uint16_t)(c[i].full + scale(s[i].full, o)); \
    } while(0)

static inline uint32_t up16(uint32_t v) { return v + (v >> 3); }     /* 0..15 to 0..16 */

/* Lines k..k+n-1 of a cell with pixels of any kind: finished ones, over what is at
 * s, over several wallpapers, and on the soft edge of a panel over two at once.
 * at: this pixel in the wallpapers, < 0 = over s in any case */
static SC_HOT void k_any(const layer_t *l, int r, int x, int k, int n, lv_color_t *d, const lv_color_t *s, int at)
{
    const int is = l->kind[r * SW + x];
    const lv_color_t *c = TILE_C(l, x, r) + k;
    if(is == C_OPAQUE) {
        if(n == SLICE) k_copy(d, c);
        else for(; n > 0; n--) *d++ = *c++;
        return;
    }
    const uint8_t *w = TILE_B(l->w, l, x, r) + k;
    if(is != C_MIX || at < 0) {
        for(; n > 0; n--, d++, c++, s++) PX(0, *w++);
        return;
    }
    const uint8_t *m = l->m + (w - l->w);
    for(; n > 0; n--, d++, c++, at++) {
        uint32_t o = *w++, i = *m++, v = F.bg[i & 7][at].full;
        if(i & 128) {
            uint32_t p = up16(o >> 4);
            o = up16(o & 15) * 2;
            v = (scale(F.bg[0][at].full, (16 - p) * 2) + scale(v, p * 2)) & 0xFFFF;
        }
        d->full = (uint16_t)(c->full + (o ? scale(v, o) : 0));
    }
}

/* Whole cells side by side from column x on: over what is at s, or nothing but that.
 * Returns the first column that is something else, or many of nothing but that */
static SC_HOT int k_over(const layer_t *l, int r, int x, int x1, lv_color_t *d, int ds, const lv_color_t *s, int ss)
{
    const uint8_t *const row = l->kind + r * SW, *const end = row + x1, *kind = row + x, *w = TILE_B(l->w, l, x, r);
    const lv_color_t *c = TILE_C(l, x, r);
    const uint32_t bare = (*kind & 7) * 0x01010101u;
    const int next = (l->rows - 1) * 4 * SLICE;       /* bytes: tiles of the next columns lie elsewhere */
    ds -= 2 * SLICE;
    ss -= 2 * SLICE;
    do {
        const uint32_t is = *kind ^ (bare & 255);
        if(is == C_OVER) {
            do {
                const uint32_t v = *(const u32a *)w;
                if(v == 0x20202020u) {
                    uint32_t p = s[0].full, q = s[1].full, m = s[2].full, n = s[3].full;
                    d[0].full = (uint16_t)p; d[1].full = (uint16_t)q; d[2].full = (uint16_t)m; d[3].full = (uint16_t)n;
                } else {
                    PX(0, v & 255);
                    PX(1, v >> 8 & 255);
                    PX(2, v >> 16 & 255);
                    PX(3, v >> 24);
                }
                w += 4; c += 4; s += 4; d += 4;
            } while((uintptr_t)w & 4);
        } else {
            if(is || (!((uintptr_t)kind & 3) && *(const u32a *)kind == bare)) break;
            for(int i = 0; i < SLICE; i++) *d++ = *s++;
            w += SLICE;
            c += SLICE;
        }
        d = (lv_color_t *)((uint8_t *)d + ds);
        s = (const lv_color_t *)((const uint8_t *)s + ss);
        kind++;
        if(!((uintptr_t)kind & 1)) {
            c = (const lv_color_t *)((const uint8_t *)c + next);
            if(!((uintptr_t)kind & 3)) w += next;
        }
    } while(kind < end);
    return (int)(kind - row);
}

/* Lines k..k+n-1 of the cells x..x1-1 in row r of l. at >= 0: over the wallpapers,
 * from this pixel on; otherwise over what d holds already */
static SC_HOT void cells(const layer_t *l, int r, int x, int x1, int k, int n, lv_color_t *d, int h, int at)
{
    const uint8_t *kind = l->kind + r * SW;
    const int ds = h * 2, ss = at < 0 ? ds : SH * 2;
    for(int e; x < x1; x = e) {
        const int is = kind[x];
        const lv_color_t *s = at < 0 ? d : F.bg[is & 7] + at;
        e = x + 1;
        if(is < C_OPAQUE || is >= C_FLAT) {                   /* the same up to column e? four at a time */
            const uint32_t four = (uint32_t)is * 0x01010101u;
            const u32a *q = (const u32a *)(kind + (x & ~3));
            uint32_t other = (*q ^ four) >> (x & 3) * 8;
            e = x;
            if(!other) for(e = (x & ~3) + 4; e < x1 && !(other = *++q ^ four); ) e += 4;
            if(other) e += __builtin_ctz(other) >> 3;
            if(e > x1) e = x1;
        }
        const int w = e - x;
        if(is < C_OPAQUE) {
            if(at >= 0) b_copy((uint8_t *)d, ds, (const uint8_t *)s, ss, w, n);
        } else if(is >= C_PAT) {
            const pat_t *p = &g_pat[is - C_PAT];
            for(int i = k, m; i < k + n; i += m) {
                uint32_t v = p->w[i], c = p->c[i];
                m = LV_MIN(p->bg[i] >> 4, k + n - i);
                uint8_t *t = (uint8_t *)(d + i - k);
                const uint8_t *f = at < 0 ? t : (const uint8_t *)(F.bg[p->bg[i] & 7] + at + i - k);
                if(!v) b_fill(t, ds, c, w, m);
                else if(v != 32) b_over(t, ds, f, ss, w, m, c, v);
                else if(f != t) b_copy(t, ds, f, ss, w, m);
            }
        } else if(is >= C_FLAT) b_fill((uint8_t *)d, ds, g_flat[is - C_FLAT], w, n);
        else if(n == SLICE && (is & ~7) == C_OVER) e = k_over(l, r, x, x1, d, ds, s, ss);
        else k_any(l, r, x, k, n, d, s, at);
        d += (e - x) * h;
        if(at >= 0) at += (e - x) * SH;
    }
}

/* ================= drawing into lines =================
 * One pixel while LVGL draws: colour | w (0..255) << 16 | background << 24 |
 * its share against the sharp wallpaper (0..15) << 27 */
#define PX_CLEAR (255u << 16)

static lv_draw_sw_ctx_t g_dc;
static bool g_capturing;
static int  g_mark = -1;

bool lz_sc_capturing(void) { return g_capturing; }
void lz_sc_mark(int bg)    { g_mark = bg; }

/* Colour over an open pixel, rounded to the nearest value. LVGL rounds down
 * once, after adding the background; here the background is added later, and
 * that rounds down. Rounding down twice would make every panel a shade darker
 * than LVGL's, seen as a flash when the list comes to rest. */
static inline uint32_t open_mix(uint32_t col, uint32_t c, uint32_t o)      /* o: 0..32 */
{
    col = (col | col << 16) & 0x07E0F81Fu;
    c = (c | c << 16) & 0x07E0F81Fu;
    c = (col * o + c * (32 - o) + 0x02008010u) >> 5 & 0x07E0F81Fu;
    return (c | c >> 16) & 0xFFFFu;
}

static inline uint32_t px_over(uint32_t d, lv_color_t col, uint32_t a)
{
    if(d >> 16 & 255) {
        uint32_t o = (a + 4) >> 3;
        return (d & 0xFF000000u) | ((d >> 16 & 255) * (32 - o) >> 5) << 16 | open_mix(col.full, d & 0xFFFFu, o);
    }
    lv_color_t c = { .full = (uint16_t)d };
    c = lv_color_mix(col, c, (uint8_t)a);
    return (d & 0xFF000000u) | c.full;
}

static uint32_t px_mark(uint32_t d, uint32_t a)
{
    const uint32_t full = PX_CLEAR | (uint32_t)g_mark << 24 | 15u << 27;
    if(a >= LV_OPA_MAX) return full;
    if(!a) return d;
    uint32_t w0 = d >> 16 & 255, bg = d >> 24 & 7, m = d >> 27 & 15;
    d = px_over(d, lv_color_black(), a);
    uint32_t w = (d >> 16 & 255) + a;
    if(w > 255) w = 255;
    if(!w0) { bg = (uint32_t)g_mark; m = 15; }
    else if(!m) { bg = (uint32_t)g_mark; m = (a * 15 + w / 2) / w; }
    else if(bg != (uint32_t)g_mark && a >= 128) { bg = (uint32_t)g_mark; m = 15; }
    return (d & 0xFFFFu) | w << 16 | bg << 24 | m << 27;
}

/* stands in for lv_draw_sw_blend_basic(), with the same arithmetic */
static SC_HOT void sc_blend(lv_draw_ctx_t *dc, const lv_draw_sw_blend_dsc_t *d)
{
    const lv_opa_t *mask = d->mask_buf;
    if(mask && d->mask_res == LV_DRAW_MASK_RES_TRANSP) return;
    if(d->mask_res == LV_DRAW_MASK_RES_FULL_COVER) mask = NULL;
    lv_area_t a;
    if(!_lv_area_intersect(&a, d->blend_area, dc->clip_area)) return;
    int w = lv_area_get_width(&a), h = lv_area_get_height(&a);
    uint32_t *dst = (uint32_t *)dc->buf + SW * (a.y1 - dc->buf_area->y1) + (a.x1 - dc->buf_area->x1);
    int ms = 0, ss = 0;
    if(mask) {
        ms = lv_area_get_width(d->mask_area);
        mask += ms * (a.y1 - d->mask_area->y1) + (a.x1 - d->mask_area->x1);
    }
    const lv_color_t *src = d->src_buf;
    if(src) {
        ss = lv_area_get_width(d->blend_area);
        src += ss * (a.y1 - d->blend_area->y1) + (a.x1 - d->blend_area->x1);
    }
    uint32_t opa = d->opa;
    bool solid = opa >= LV_OPA_MAX;

    for(int y = 0; y < h; y++, dst += SW, mask = mask ? mask + ms : NULL, src = src ? src + ss : NULL) {
        if(g_mark >= 0) {
            for(int x = 0; x < w; x++)
                dst[x] = px_mark(dst[x], !mask ? opa : solid ? mask[x] : mask[x] * opa >> 8);
        } else if(!mask && solid) {
            if(src) for(int x = 0; x < w; x++) dst[x] = src[x].full;
            else for(int x = 0; x < w; x++) dst[x] = d->color.full;
        } else if(!mask && !src) {
            uint16_t pm[3];
            uint32_t o = (opa + 4) >> 3;
            lv_color_premult(d->color, (uint8_t)(o << 3), pm);
            uint8_t inv = (uint8_t)(255 - (o << 3));
            uint32_t was = ~dst[0], res = 0;
            for(int x = 0; x < w; x++) {
                if(dst[x] != was) {
                    was = dst[x];
                    lv_color_t c = { .full = (uint16_t)was };
                    c = lv_color_mix_premult(pm, c, inv);
                    if(was >> 16 & 255) c.full = (uint16_t)open_mix(d->color.full, was & 0xFFFFu, o);
                    res = (was & 0xFF000000u) | ((was >> 16 & 255) * (32 - o) >> 5) << 16 | c.full;
                }
                dst[x] = res;
            }
        } else if(!mask) {
            for(int x = 0; x < w; x++) dst[x] = px_over(dst[x], src[x], opa);
        } else {
            for(int x = 0; x < w; x++) {
                uint32_t m = mask[x];
                if(!m) continue;
                lv_color_t c = src ? src[x] : d->color;
                if(!solid) m = m == LV_OPA_COVER ? opa : m * opa >> 8;
                dst[x] = m == LV_OPA_COVER ? c.full : px_over(dst[x], c, m);
            }
        }
    }
}

static inline uint32_t min_u(uint32_t a, uint32_t b) { return a < b ? a : b; }

/* keep c + background * k / 32 inside each channel, whatever the background */
static uint16_t fit(uint32_t c, uint32_t k)
{
    uint32_t hi5 = 31 - (31 * k >> 5), hi6 = 63 - (63 * k >> 5);
    return (uint16_t)(min_u(c >> 11, hi5) << 11 | min_u(c >> 5 & 63, hi6) << 5 | min_u(c & 31, hi5));
}

static int flat_of(uint16_t c)        /* -1 = no room for one more colour */
{
    static int last;
    if(last < g_flat_n && g_flat[last] == c) return last;
    for(int i = 0; i < g_flat_n; i++) if(g_flat[i] == c) return last = i;
    if(g_flat_n == FLATS) return -1;
    g_flat[g_flat_n] = c;
    return last = g_flat_n++;
}

/* the pattern of a cell. -1 = none: too many of them, or it has a soft edge */
static int pat_of(const lv_color_t *c, const uint8_t *w, const uint8_t *m)
{
    pat_t p;
    for(int i = SLICE - 1; i >= 0; i--) {
        if(m[i] & 128) return -1;
        p.c[i] = c[i].full;
        p.w[i] = w[i];
        bool more = i < SLICE - 1 && p.c[i] == p.c[i + 1] && w[i] == w[i + 1] && m[i] == m[i + 1];
        p.bg[i] = (uint8_t)(m[i] | ((more ? p.bg[i + 1] >> 4 : 0) + 1) << 4);
    }
    for(int i = 0; i < g_pat_n; i++) if(!memcmp(&g_pat[i], &p, sizeof p)) return i;
    if(g_pat_n == PATS) return -1;
    g_pat[g_pat_n] = p;
    return g_pat_n++;
}

/* store the cells of g_cap in row r. scr_y >= 0: fixed lines on the screen; their
 * panels show known wallpaper pixels, so only what lies underneath stays open */
static void store(layer_t *l, int r, bool opaque, int scr_y)
{
    uint8_t *kinds = l->kind + r * SW, solid = 0;
    int x0 = SW, x1 = 0, kind = 0, run = 0;           /* run: cells like this one so far, 0 = do not compare */
    bool bare = false;
    lv_color_t c8[SLICE];
    uint8_t w8[SLICE], m8[SLICE];
    for(int x = 0; x < SW; x++) {
        const uint32_t *px = g_cap + x;
        uint32_t v = px[0];
        int i = 0;
        if(run) while(i < SLICE && px[i * SW] == px[i * SW - 1]) i++;
        if(i == SLICE) {              /* like the one before it, as most are */
            run++;
            if(run == PAT_RUN && kind >= C_OPAQUE && kind < C_FLAT) {
                int p = pat_of(c8, w8, m8);
                if(p >= 0) {
                    kind = C_PAT + p;
                    for(i = 1; i < PAT_RUN; i++) kinds[x - i] = (uint8_t)kind;
                }
            }
        } else {
            run = 1;
            kind = -1;
            i = 1;
            while(i < SLICE && px[i * SW] == v) i++;
            if(i == SLICE) {          /* the same from top to bottom */
                uint32_t bg = v >> 24 & 7, m = v >> 27;
                if(!(v >> 16 & 255)) { int f = flat_of((uint16_t)v); if(f >= 0) kind = C_FLAT + f; }
                else if((v & 0xFFFFFFu) == PX_CLEAR && (!m || (m == 15 && scr_y < 0))) kind = C_COPY + (m ? bg : 0);
            }
            solid = kind >= C_FLAT ? 255 : 0;
            bare = kind >= C_FLAT ? opaque && (uint16_t)v == g_bgcol.full : kind == C_COPY && !opaque;
            if(kind < 0) {
                uint8_t all_w = 0;
                int bg_of = -1;       /* the background all open pixels share */
                bool copy = true, mix = false;
                bare = true;
                for(i = 0; i < SLICE; i++) {
                    v = px[i * SW];
                    uint32_t c = v & 0xFFFF, w = v >> 16 & 255, bg = v >> 24 & 7, m = v >> 27;
                    if(scr_y >= 0 && w && m && bg) {
                        const lv_color_t *p = lq_bg_pixels((int)bg);
                        uint32_t part = w * m / 15, k = (part * 32 + 127) / 255;
                        if(p) c = (fit(c, k) + scale(p[(scr_y + i) * SW + x].full, k)) & 0xFFFF;
                        w -= part;
                        m = 0;
                        run = 0;      /* the next one shows another place of it */
                    }
                    if(!m) bg = 0;
                    m8[i] = (uint8_t)bg;
                    if(!w) { w8[i] = 0; m8[i] = 0; copy = false; solid |= (uint8_t)(1u << i); }
                    else {
                        if(m && m < 15) {
                            uint32_t k = w >> 4;
                            w8[i] = (uint8_t)(m << 4 | k);
                            m8[i] |= 128;
                            c = fit(c, up16(k) * 2);
                            mix = true;
                            copy = false;
                        } else {
                            uint32_t k = (w * 32 + 127) / 255;
                            w8[i] = (uint8_t)k;
                            if(k != 32 || c) { c = fit(c, k); copy = false; }
                        }
                        if(bg_of < 0) bg_of = (int)bg;
                        else if(bg_of != (int)bg) mix = true;
                    }
                    c8[i].full = (uint16_t)c;
                    all_w |= w8[i];
                    if(opaque ? c != g_bgcol.full : w8[i] != 32 || c || m8[i]) bare = false;
                }
                kind = !all_w ? C_OPAQUE : mix ? C_MIX : copy ? C_COPY + bg_of : C_OVER + bg_of;
                if(kind == C_MIX) for(i = 0; i < SLICE; i++) g_bg_used[P.view != NULL] |= (uint8_t)(1u << (m8[i] & 7));
            }
            if((kind & ~7) == C_COPY || (kind & ~7) == C_OVER) g_bg_used[P.view != NULL] |= (uint8_t)(1u << (kind & 7));
        }
        if(kind >= C_OPAQUE && kind < C_FLAT) {
            memcpy(TILE_C(l, x, r), c8, sizeof c8);
            if(kind >= C_OVER) memcpy(TILE_B(l->w, l, x, r), w8, sizeof w8);
            if(kind == C_MIX && l->m) memcpy(TILE_B(l->m, l, x, r), m8, sizeof m8);
        }
        kinds[x] = (uint8_t)kind;
        if(!bare) { if(x < x0) x0 = x; x1 = x + 1; }
        if(l == &g_over) g_solid[r * SW + x] = solid;
    }
    l->ext[r][0] = (int16_t)x0;
    l->ext[r][1] = (int16_t)x1;
}

static void cap_begin(const lv_area_t *area, uint32_t clear)
{
    for(int i = 0; i < SW * SLICE; i++) g_cap[i] = clear;
    g_dc.base_draw.buf = g_cap;
    g_dc.base_draw.buf_area = (lv_area_t *)area;
    g_dc.base_draw.clip_area = area;
    g_capturing = true;
}

static void cap_obj(lv_obj_t *o)
{
    if(!lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) lv_obj_redraw(&g_dc.base_draw, o);
}

/* ================= the three layers ================= */

static int view_h(void)
{
    lv_area_t v;
    lv_obj_get_coords(body_get(), &v);
    return (v.y2 < SH - 1 ? v.y2 : SH - 1) - v.y1 + 1;
}

/* is a row of cells there that this part of the list needs? */
static bool missing(int from, int to)
{
    for(from >>= 3; from * SLICE < to; from++) if(g_tag[from & (ROWS - 1)] != from) return true;
    return false;
}

/* draw the first missing row of cells of [from, to); false = nothing is missing.
 * whole: only if all the rows of the list in it exist, otherwise it is good for
 * this frame only (weak) */
static bool list_step(int from, int to, bool whole)
{
    int q = (from < 0 ? 0 : from) >> 3;
    bool has = true;
    for(; q * SLICE < to; q++)
        if(g_tag[q & (ROWS - 1)] != q && ((has = lz_vlist_has(q * SLICE, q * SLICE + SLICE - 1)) || !whole)) break;
    if(q * SLICE >= to) return false;

    uint32_t t0 = O->us();
    lv_obj_t *b = body_get();
    lv_area_t v, a;
    lv_obj_get_coords(b, &v);
    int y = v.y1 + q * SLICE - lv_obj_get_scroll_y(b), r = q & (ROWS - 1), x = 0;
    if(P.view) { x = P.x + (q * SLICE / PAGE_LINES - 1) * SW; y = v.y1 + q * SLICE % PAGE_LINES; }
    lv_area_set(&a, (lv_coord_t)x, (lv_coord_t)y, (lv_coord_t)(x + SW - 1), (lv_coord_t)(y + SLICE - 1));
    cap_begin(&a, g_opaque ? g_bgcol.full : PX_CLEAR);
    for(uint32_t i = 0; i < lv_obj_get_child_cnt(b); i++) cap_obj(lv_obj_get_child(b, (int32_t)i));
    g_capturing = false;
    store(&g_list, r, g_opaque, -1);
    COST(0, 1);
    g_tag[r] = (int16_t)q;
    g_weak[r] = !has;
    uint32_t us = O->us() - t0;
    g_slice_us = (g_slice_us * 3 + us) / 4;
    T.rows += us;
    T.slices++;
    return true;
}

/* lines about to come into view, as far as their rows exist */
static bool ahead(int view, int vh, int more)
{
    if(P.view) {                      /* the neighbours of the page in the middle, once they are built */
        const int p = page_at(SW / 2);
        for(uint32_t i = 0; i < lv_obj_get_child_cnt(P.view); i++) {
            const int n = page_at(lv_obj_get_child(P.view, (int32_t)i)->coords.x1);
            if((n == p - 1 || n == p + 1) && list_step(PAGE_LINE(n), PAGE_LINE(n) + vh, true)) return true;
        }
        return false;
    }
    return list_step(view + vh, view + vh + more, true) || list_step(view - more, view, true);
}

/* Home has its own wallpapers. The two that its pages show have a place of their own:
 * going to a list and back would make them anew each time */
static int bg_place(int i) { return !P.view ? i : i == 0 ? LZ_SC_BGS : i == 2 + LQ_GLASS_DARK ? LZ_SC_BGS + 1 : i; }

/* the wallpapers the cells show, by columns; a piece at a time. false = all there */
static bool bg_step(void)
{
    if(g_opaque) return false;
    for(int b = 0; b < LZ_SC_BGS; b++) {
        const lv_color_t *p = lq_bg_pixels(b);
        const int i = bg_place(b);
        if(!(g_bg_used[P.view != NULL] & 1u << b) || !g_bg[i].px || !p) continue;
        if(g_bg[i].of != p) { g_bg[i].of = p; g_bg[i].done = 0; }
        int x = g_bg[i].done;
        if(x == SW) continue;
        for(int y = 0; y < SH; y += 16)                       /* 16 x 16: both sides stay in the cache */
            for(int k = x; k < x + 16; k++) {
                const lv_color_t *s = p + y * SW + k;
                lv_color_t *d = g_bg[i].px + k * SH + y;
                for(int n = 0; n < 16; n++, s += SW) *d++ = *s;
            }
        g_bg[i].done = x + 16;
        return true;
    }
    return false;
}

#define HOLE(p) (*(const u32a *)g_hole[p])
#define PIECE_PX 192                  /* a rectangle more costs as much time as sending so many pixels */

/* lines that both leave out */
static void both(uint8_t h[4], const uint8_t q[4])
{
    for(int k = 0; k < 4; k += 2) {
        h[k] = LV_MAX(h[k], q[k]);
        h[k + 1] = LV_MIN(h[k + 1], q[k + 1]);
        if(h[k + 1] <= h[k]) h[k] = h[k + 1] = 0;
    }
}

static void holes_find(void)
{
    /* the most lines in a row that are hidden, in each half */
    uint8_t run[SW / 2];
    memset(g_hole, 0, sizeof g_hole);
    for(int y = 0; y < SH; y++) {
        const uint8_t *row = g_solid + (y >> 3) * SW, bit = (uint8_t)(1u << (y & 7));
        int p = 0;
        if(y % (SH / 2) == 0) memset(run, 0, sizeof run);
        for(int x = 0; x < SW; x++) {
            int end = x;
            while(end < SW && row[end] & bit) end++;
            if(end - x >= 32) {
                for(; p < (x + 1) / 2; p++) run[p] = 0;
                for(; p < end / 2; p++) {
                    uint8_t *h = g_hole[p] + (y < SH / 2 ? 0 : 2);
                    if(++run[p] > h[1] - h[0]) { h[0] = (uint8_t)(y + 1 - run[p]); h[1] = (uint8_t)(y + 1); }
                }
            }
            x = end;
        }
        for(; p < SW / 2; p++) run[p] = 0;
    }

    /* Columns beside each other go out in one strip and leave out what all of them
     * can. best: the least it takes for all columns before this one, as pixels;
     * from: where the last strip of that begins. Round corners end up with the panel */
    uint32_t best[SW / 2 + 1];
    uint8_t from[SW / 2 + 1];
    best[0] = 0;
    for(int e = 1; e <= SW / 2; e++) {
        if(e < SW / 2 && HOLE(e) == HOLE(e - 1)) continue;
        uint8_t h[4] = { 0, SH / 2, SH / 2, SH };
        best[e] = UINT32_MAX;
        for(int b = e - 1; b >= 0; b--) {
            if(b && HOLE(b) == HOLE(b - 1)) continue;
            both(h, g_hole[b]);
            uint32_t all = best[b] + PIECE_PX + (uint32_t)(e - b) * 2 * SH;
            for(int k = 0; k < 4; k += 2) {
                int less = (h[k + 1] - h[k]) * (e - b) * 2 - PIECE_PX;
                if(less > 0) all -= (uint32_t)less;
            }
            if(all < best[e]) { best[e] = all; from[e] = (uint8_t)b; }
        }
    }
    for(int e = SW / 2, b; e > 0; e = b) {
        uint8_t h[4] = { 0, SH / 2, SH / 2, SH };
        b = from[e];
        for(int p = b; p < e; p++) both(h, g_hole[p]);
        for(int k = 0; k < 4; k += 2) if((h[k + 1] - h[k]) * (e - b) * 2 <= PIECE_PX) h[k] = h[k + 1] = 0;
        for(int p = b; p < e; p++) memcpy(g_hole[p], h, 4);
    }
    g_holes_ok = true;
}

/* header, hint bar, badges: everything above the list except the lens */
static bool over_step(void)
{
    int r = 0;
    while(r < OVER_ROWS && g_over_ok[r]) r++;
    if(r == OVER_ROWS) {
        if(g_holes_ok) return false;
        holes_find();
        return true;
    }
    uint32_t t0 = O->us();
    int y = r * SLICE;
    lv_area_t a;
    lv_area_set(&a, 0, (lv_coord_t)y, SW - 1, (lv_coord_t)(y + SLICE - 1));
    lv_obj_t *b = body_get(), *root = lv_obj_get_parent(b), *lens = lq_lens_shown();
    lv_obj_t *lay[2] = { lv_disp_get_layer_top(g_disp), lv_disp_get_layer_sys(g_disp) };
    for(int top = 0; top < 2; top++) {
        cap_begin(&a, PX_CLEAR);
        if(!top) for(uint32_t i = 0; i < lv_obj_get_child_cnt(root); i++) {
            lv_obj_t *o = lv_obj_get_child(root, (int32_t)i);
            if(o != b) cap_obj(o);
        }
        bool above = !lens;           /* it is a child of one of the layers */
        for(int l = 0; l < 2; l++)
            for(uint32_t i = 0; i < lv_obj_get_child_cnt(lay[l]); i++) {
                lv_obj_t *o = lv_obj_get_child(lay[l], (int32_t)i);
                if(o == lens) above = true;
                else if(above == (top == 1)) cap_obj(o);
            }
        g_capturing = false;
        store(top ? &g_top : &g_over, r, false, y);
    }
    g_over_ok[r] = true;
    g_holes_ok = false;
    T.rows += O->us() - t0;
    return true;
}

static bool lens_box(lv_obj_t *lens, lv_area_t *a)     /* with its glow */
{
    if(!lens) return false;
    int ext = _lv_obj_get_ext_draw_size(lens);
    lv_obj_get_coords(lens, a);
    lv_area_increase(a, (lv_coord_t)ext, (lv_coord_t)ext);
    return lv_area_get_width(a) <= SW && lv_area_get_height(a) <= LENS_H;
}

static bool lens_step(void)
{
    lv_obj_t *lens = lq_lens_shown();
    lv_area_t box, a;
    if(!lens_box(lens, &box)) return false;
    int w = lv_area_get_width(&box), h = lv_area_get_height(&box);
    if(g_lens_w == w && g_lens_h == h) return false;
    uint32_t t0 = O->us();
    for(int r = 0; r < LENS_ROWS; r++) {
        int y = r * SLICE;
        if(y >= h) { g_ext_lens[r][0] = SW; g_ext_lens[r][1] = 0; continue; }
        lv_area_set(&a, box.x1, (lv_coord_t)(box.y1 + y), (lv_coord_t)(box.x1 + SW - 1), (lv_coord_t)(box.y1 + y + SLICE - 1));
        cap_begin(&a, PX_CLEAR);
        cap_obj(lens);
        g_capturing = false;
        store(&g_lens, r, false, -1);
    }
    g_lens_w = w;
    g_lens_h = h;
    T.rows += O->us() - t0;
    return true;
}

/* ================= a frame ================= */

/* what lies over the list: line 0, column 0 of l is at oy, ox; only rows ya..yb-1 */
static SC_HOT void lay(lv_color_t *out, int x0, int x1, int y0, int y1, const layer_t *l, int ox, int oy, int ya, int yb)
{
    const int h = y1 - y0;
    if(ya < y0) ya = y0;
    if(yb > y1) yb = y1;
    for(int r = (ya - oy) >> 3; r < l->rows; r++) {
        if(l->ext[r][0] == SW) continue;                      /* nothing in it */
        const int y = oy + r * SLICE;
        if(y >= yb) return;
        const int a = LV_MAX(x0, l->ext[r][0] + ox), b = LV_MIN(x1, l->ext[r][1] + ox);
        const int k = y < ya ? ya - y : 0, n = LV_MIN(SLICE, yb - y) - k;
        if(a < b) cells(l, r, a - ox, b - ox, k, n, out + (a - x0) * h + y + k - y0, h, -1);
    }
}

static SC_HOT void compose(lv_color_t *out, int x0, int x1, int y0, int y1)
{
    const int h = y1 - y0;
    for(int y = y0, n; y < y1; y += n) {
        lv_color_t *d = out + y - y0;
        const int at = x0 * SH + y;
        if(y >= F.v0 && y < F.v1) {   /* the list */
            const int line = F.view + y - F.v0, k = line & (SLICE - 1), end = F.x + SW, a = LV_MAX(x0, end);
            n = LV_MIN(SLICE - k, LV_MIN(F.v1, y1) - y);
            if(x0 < end) cells(&g_list, line >> 3 & (ROWS - 1), x0 - F.x, LV_MIN(x1, end) - F.x, k, n, d, h, at);
            if(a < x1)                /* the page beside it */
                cells(&g_list, (line + PAGE_LINES) >> 3 & (ROWS - 1), a - end, x1 - end, k, n, d + (a - x0) * h, h, at + (a - x0) * SH);
        } else {
            n = LV_MIN(SLICE, (y < F.v0 ? LV_MIN(F.v0, y1) : y1) - y);
            if(g_opaque) b_fill((uint8_t *)d, h * 2, g_bgcol.full, x1 - x0, n);
            else b_copy((uint8_t *)d, h * 2, (const uint8_t *)(F.bg[0] + at), SH * 2, x1 - x0, n);
        }
    }
    lay(out, x0, x1, y0, y1, &g_over, 0, 0, y0, y1);
    if(F.lens) lay(out, x0, x1, y0, y1, &g_lens, F.lens_at.x1, F.lens_y0, F.lens_at.y1, F.lens_at.y2 + 1);
    lay(out, x0, x1, y0, y1, &g_top, 0, 0, y0, y1);
    COST((x1 - x0) * h, 0);
}

/* lines of columns x..x+1 that need no drawing: under the header, for example */
static void holes_at(int x, bool lens, uint8_t h[4])
{
    for(int k = 0; k < 4; k += 2) {
        int a = LV_MAX(g_hole[x >> 1][k], F.y0), b = LV_MIN(g_hole[x >> 1][k + 1], F.y1);
        /* LVGL draws the lens over the header too */
        if(lens && b > a && ((F.lens && F.lens_at.y1 < b && F.lens_at.y2 >= a) ||
                             (g_lens_was.x2 >= g_lens_was.x1 && g_lens_was.y1 < b && g_lens_was.y2 >= a))) b = a;
        if(b - a < 8) a = b = 0;
        h[k] = (uint8_t)a;
        h[k + 1] = (uint8_t)b;
    }
}

/* does the frame send everything in here? Its lines were drawn again (inv_cb) */
static bool covered(const lv_area_t *a)
{
    if(a->y1 < F.v0 || a->y2 >= F.v1) return false;
    for(int p = a->x1 >> 1; p <= a->x2 >> 1; p++)
        for(int k = 0; k < 4; k += 2) if(g_hole[p][k] <= a->y2 && g_hole[p][k + 1] > a->y1) return false;
    return true;
}

/* The finger is read and the picture drawn in the same turn of the loop, in that
 * order: the glide after a flick moves when the finger is read. A frame takes
 * about as long as the period of both timers. When it ends a millisecond early,
 * the loop would go round once more for nothing: after a full frame the next one
 * is due at once. */
#define FRAME_MS 12
static struct { uint32_t t0, t1, gap; int n; bool on; } G;   /* the last glide, for `scroll` */
static char g_gap_text[80];           /* where its longest gap went, or that of scrolltest */
static void note_glide(void)
{
    bool on = false;
    for(lv_indev_t *i = lv_indev_get_next(NULL); i; i = lv_indev_get_next(i))
        if(i->proc.state == LV_INDEV_STATE_RELEASED && (P.view ? P.x % SW != 0 : lv_indev_get_scroll_obj(i) == body_get())) on = true;
    if(on && !G.on) { G.t0 = O->us(); G.n = 0; G.gap = 0; }
    if(on) { G.t1 = O->us(); G.n++; }
    G.on = on;
}

/* A picture is on its way to the panel. A gap before it that anybody would see is
 * logged with what took so long, and the longest one of a motion is kept */
#define GAP_LOG_US 50000
static uint32_t note_frame(void)
{
    const uint32_t now = O->us(), gap = T.last ? now - T.last : 0;
    const bool longest = gap > (B.on ? T.period_max : G.on ? G.gap : UINT32_MAX);
    if(longest || (gap > GAP_LOG_US && (B.on || G.on))) {
        char b[sizeof g_gap_text];
        lz_prof_longest(b, sizeof b);
        if(longest) memcpy(g_gap_text, b, sizeof b);
        if(longest && !B.on) G.gap = gap;
        if(gap > GAP_LOG_US) lz_dbg_log(LZ_DBG_PERF, NULL, "list stood still for %u ms: %s", (unsigned)(gap / 1000), b);
    }
    if(gap > T.period_max) T.period_max = gap;
    T.last = now;
    T.frames++;
    return now;
}

static void next_frame(uint32_t began_ms, bool still)
{
    lv_timer_t *pic = g_disp->refr_timer;
    /* at once, if this one took long: not a small one, such as only the lens. Queued: always
     * when the list moves, because the display keeps the pace, not the time it takes here */
    if(lv_tick_elaps(began_ms) >= FRAME_MS || (O->queued() && !still)) lv_timer_ready(pic);
    for(lv_indev_t *i = lv_indev_get_next(NULL); i; i = lv_indev_get_next(i))
        if(i->proc.state == LV_INDEV_STATE_PRESSED || lv_indev_get_scroll_obj(i)) i->driver->read_timer->last_run = pic->last_run;
}

/* the wire is busy: use the time. wait = false: return when there is nothing (more) to do.
 * Queued: the panel does not wait for a frame that has begun. So nothing that takes longer
 * than there is time for, and whole rows, which may take many ms, only between two frames */
static void pump(int part, bool wait)
{
    const bool queued = O->queued();
    uint32_t t0 = O->us(), spent = T.rows, t1;
    bool tried = false;
    LZ_STAGE(WIRE);
    while(O->busy(part)) {
        if(tried || O->left_us() < (int)(queued ? g_slice_us : g_slice_us / 2)) {
            if(!wait) break;
            if(O->nap) O->nap(part);
            continue;
        }
        t1 = O->us();
        LZ_STAGE(WALK);
        if(!(queued && wait) && (lz_vlist_pump() || lz_lazy_pump())) T.rows += O->us() - t1;
        else tried = !ahead(F.view, F.v1 - F.v0, AHEAD);
        LZ_STAGE_END(WALK);
    }
    LZ_STAGE_END(WIRE);
    T.wait += (O->us() - t0) - (T.rows - spent);
}

static void frame(void)
{
    uint32_t t_frame = O->us();
    lz_prof_refresh();
    lv_obj_t *b = body_get();
    lv_area_t v;
    lv_obj_get_coords(b, &v);
    F.v0 = v.y1;
    F.v1 = F.v0 + view_h();
    int sy = lv_obj_get_scroll_y(b), vh = F.v1 - F.v0;

    /* a jump by trackball: the UI is there already, the picture follows */
    uint32_t now = lv_tick_get();
    if(g_glide_req) {
        int d = g_view - sy;
        bool warm = d && d <= GLIDE_MAX && d >= -GLIDE_MAX && !g_others_n;
        if(warm) warm = !missing(g_view, g_view + vh);
        g_glide_from = warm ? d : 0;
        g_glide_t0 = now - 16;
    } else if(g_scrolled || g_others_n) g_glide_from = 0;
    g_glide_req = false;
    int off = 0;
    if(g_glide_from) {
        int left = GLIDE_MS - (int)(now - g_glide_t0);
        if(left > 0) off = g_glide_from * left / GLIDE_MS * left / GLIDE_MS;
        if(!off) g_glide_from = 0;
    }
    F.view = sy + off;
    if(F.view < 0) F.view = 0;
    F.x = 0;
    if(P.view) { F.view = PAGE_LINE(page_at(0)); F.x = P.x + page_at(0) * SW; }

    lv_area_t others[OTHERS];
    int others_n = g_others_n;
    memcpy(others, g_others, sizeof others);
    g_others_n = 0;
    g_disp->inv_p = 0;
    memset(g_disp->inv_area_joined, 0, sizeof g_disp->inv_area_joined);
    bool still = g_moving && !g_scrolled && !others_n && F.view == g_view;
    g_scrolled = g_lens_moved = false;

    for(int i = 0; i < ROWS; i++) if(g_weak[i]) { g_weak[i] = false; g_tag[i] = -1; }
    for(int i = 0; i <= (F.x < 0); i++) {                      /* two pages, or once */
        const int at = F.view + i * PAGE_LINES;
        if(!missing(at, at + vh)) continue;
        while(lz_vlist_pump() || lz_lazy_pump()) { }           /* new lines in view: their rows must exist */
        while(list_step(at, at + vh, false)) { }
    }
    while(over_step()) { }
    int left_n = 0;
    for(int i = 0; i < others_n; i++) if(!covered(&others[i])) others[left_n++] = others[i];
    others_n = left_n;
    lens_step();
    lv_obj_t *lens = lq_lens_shown();
    F.lens = lens_box(lens, &F.lens_at);
    if(F.lens && off && lq_reduce_motion()) lv_area_move(&F.lens_at, 0, (lv_coord_t)-off);   /* stays on its row */
    F.lens_y0 = F.lens_at.y1;
    if(F.lens && F.lens_at.y1 < lq_lens_top()) {
        F.lens_at.y1 = lq_lens_top();
        F.lens = F.lens_at.y1 <= F.lens_at.y2;
    }
    g_bg_used[P.view != NULL] |= 1;
    while(bg_step()) { }
    for(int i = 0; i < LZ_SC_BGS; i++) F.bg[i] = g_bg[bg_place(lq_bg_pixels(i) ? i : 0)].px;

    /* rows: the list, and wherever the lens is or was. If only the lens moves,
     * the list is on the panel already */
    const bool was = g_lens_was.x2 >= g_lens_was.x1;
    if(!F.lens && !was) still = false;
    F.y0 = still ? SH : F.v0;
    F.y1 = still ? 0 : F.v1;
    if(F.lens) { F.y0 = LV_MIN(F.y0, F.lens_at.y1); F.y1 = LV_MAX(F.y1, F.lens_at.y2 + 1); }
    if(was) { F.y0 = LV_MIN(F.y0, g_lens_was.y1); F.y1 = LV_MAX(F.y1, g_lens_was.y2 + 1); }
    F.y0 = LV_MAX(F.y0, 0);
    F.y1 = LV_MIN(F.y1, SH);
    int rows_all = F.y1 - F.y0;

    /* columns that change: what is there now and what was there before */
    int x0 = SW, x1 = 0;
    for(int q = F.view >> 3; q * SLICE < F.view + vh && !still; q++) {
        const int16_t *ext = g_ext_list[q & (ROWS - 1)];
        if(ext[0] < x0) x0 = ext[0];
        if(ext[1] > x1) x1 = ext[1];
    }
    if(P.view) { x0 = 0; x1 = SW; }
    if(F.lens) { x0 = LV_MIN(x0, F.lens_at.x1); x1 = LV_MAX(x1, F.lens_at.x2 + 1); }
    int nx0 = x0, nx1 = x1;
    if(still) {
        if(was) { x0 = LV_MIN(x0, g_lens_was.x1); x1 = LV_MAX(x1, g_lens_was.x2 + 1); }
        nx0 = LV_MIN(nx0, g_px0);
        nx1 = LV_MAX(nx1, g_px1);
        g_lens_frames++;
    } else {
        x0 = LV_MIN(x0, g_px0);
        x1 = LV_MAX(x1, g_px1);
    }
    x0 = LV_MAX(0, x0) & ~1;
    x1 = (LV_MIN(SW, x1) + 1) & ~1;
    g_px0 = nx0;
    g_px1 = nx1;

    O->begin();
    uint32_t px_all = 0;
    static int part;                  /* goes on from the frame before: that one is free sooner */
    const bool queued = O->queued();
    bool sent = false;
    /* Queued: pieces of one size, because the panel moves on at its own speed: one that takes
     * longer to compose than those before it take to send comes too late and tears the picture.
     * Else the first one is small: the wire starts at once, and each piece goes out while the
     * next, larger one is composed */
    const int step = queued ? 1 : 2, most = step * LZ_SC_PART_PX;
    int room = queued ? most : LZ_SC_TILE_PX / 5;
    if(!queued) part &= ~1;
    for(int x = x0; x < x1; part = (part + step) % LZ_SC_PARTS, room = LV_MIN(room * 2, most)) {
        lz_sc_rect_t r[LZ_SC_RECTS];
        const int xe = queued ? LV_MIN(x + LZ_SC_COLS, x1) : x1;
        int n = 0, used = 0;
        if(queued) pump(part, true);  /* this one may still wait to be sent */
        uint32_t t0 = O->us(), m0 = lz_perf_psram_lines();
        LZ_STAGE_ALWAYS(BLEND);
        while(x < xe && n + 3 <= LZ_SC_RECTS) {               /* strips with the same gaps */
            uint8_t h[4], q[4];
            holes_at(x, true, h);
            int rows = LV_MAX(1, rows_all - (h[1] - h[0]) - (h[3] - h[2])), wmax = (room - used) / rows & ~1, w = 2;
            if(wmax < 8 && wmax < xe - x) break;
            while(w < wmax && x + w < xe) {
                holes_at(x + w, true, q);
                if(abs(q[0] - h[0]) + abs(q[1] - h[1]) + abs(q[2] - h[2]) + abs(q[3] - h[3]) > (w < 4 ? 0 : 8)) break;
                /* keep to what both leave out */
                int s = rows_all;
                for(int k = 0; k < 4; k += 2) {
                    q[k] = LV_MAX(q[k], h[k]);
                    q[k + 1] = LV_MIN(q[k + 1], h[k + 1]);
                    if(q[k + 1] < q[k]) q[k + 1] = q[k];
                    s -= q[k + 1] - q[k];
                }
                if(s * (w + 2) > room - used) break;
                memcpy(h, q, 4);
                w += 2;
            }
            int cut[4] = { h[1] > h[0] ? h[0] : F.y0, h[1] > h[0] ? h[1] : F.y0,
                           h[3] > h[2] ? h[2] : F.y1, h[3] > h[2] ? h[3] : F.y1 };
            int span[3][2] = { { F.y0, cut[0] }, { cut[1], cut[2] }, { cut[3], F.y1 } };
            for(int k = 0; k < 3; k++) {
                int a = span[k][0], e = span[k][1];
                if(e <= a) continue;
                r[n].x = (int16_t)x; r[n].y = (int16_t)a; r[n].w = (int16_t)w; r[n].h = (int16_t)(e - a);
                r[n].px = O->buf[part / 2] + part % 2 * LZ_SC_PART_PX + used;
                compose(r[n].px, x, x + w, a, e);
                used += w * (e - a);
                n++;
            }
            x += w;
        }
        T.compose += O->us() - t0;
        T.lines += lz_perf_psram_lines() - m0;
        LZ_STAGE_END(BLEND);
        if(!queued && sent) pump(part, true);
        LZ_STAGE(SEND);
        O->send(r, n);
        LZ_STAGE_END(SEND);
        sent = true;
        px_all += (uint32_t)used;
    }
    pump(part, false);                /* the last pieces are still on their way */
    g_lens_was = F.lens_at;
    if(!F.lens) g_lens_was.x2 = (lv_coord_t)(g_lens_was.x1 - 1);
    g_view = F.view;
    g_moving = true;
    g_settle = 0;
    g_last_ms = now;
    g_frames++;
    T.px += px_all;
    O->frame(note_frame() - t_frame, px_all);
    lz_prof_frame(px_all);

    if(others_n) {                    /* something else changed as well: LVGL draws that part over it */
        O->finish();
        g_bypass = true;
        for(int i = 0; i < others_n; i++) _lv_inv_area(g_disp, &others[i]);
        g_bypass = false;
        _lv_disp_refr_timer(g_disp->refr_timer);
    }
    if(g_glide_from) lv_timer_resume(g_disp->refr_timer);     /* the next step */
    note_glide();
    next_frame(now, still);
}

/* ================= what changed? ================= */

static void drop_lines(int from, int to)
{
    from = (from < 0 ? 0 : from) >> 3;
    if(to >> 3 >= from + ROWS) { memset(g_tag, 0xFF, sizeof g_tag); return; }
    for(; from * SLICE <= to; from++) if(g_tag[from & (ROWS - 1)] == from) g_tag[from & (ROWS - 1)] = -1;
}

/* what is in this area of the panel, or beside it, no longer looks as it was drawn */
static void drop_area(const lv_area_t *a)
{
    lv_obj_t *b = body_get();
    lv_area_t v;
    lv_obj_get_coords(b, &v);
    if(!P.view) { drop_lines(a->y1 - v.y1 + lv_obj_get_scroll_y(b), a->y2 - v.y1 + lv_obj_get_scroll_y(b)); return; }
    const int y0 = LV_MAX(a->y1, v.y1) - v.y1, y1 = LV_MIN(a->y2, v.y2) - v.y1;
    for(int p = page_at(a->x1); y0 <= y1 && p <= page_at(a->x2); p++) drop_lines(PAGE_LINE(p) + y0, PAGE_LINE(p) + y1);
}

static void forget(void)
{
    memset(g_tag, 0xFF, sizeof g_tag);
    memset(g_over_ok, 0, sizeof g_over_ok);
    g_holes_ok = false;
    g_flat_n = g_pat_n = 0;
    g_lens_w = 0;
    g_elig = -1;
    g_height = -1;
}

void lz_sc_reset(void)
{
    forget();
    g_expect = g_glide_req = false;
    g_glide_from = 0;
    g_reset_ms = lv_tick_get();
    P.view = NULL;
}

void lz_sc_scrolled(lv_obj_t *body)
{
    (void)body;
    if(g_disp && lv_disp_is_invalidation_enabled(g_disp)) g_expect = true;
}

void lz_sc_glide(void) { g_glide_req = true; }

void lz_sc_dirty(lv_obj_t *obj)
{
    if(!g_ready || !body_get() || !obj) return;
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    lv_area_increase(&a, 0, _lv_obj_get_ext_draw_size(obj));
    drop_area(&a);
}

/* A swipe, or a jump from page to page: LVGL draws that, or lets it be where a swipe
 * has just ended. What the pages look like does not change */
static enum { NO_SHIFT, SHIFT, JUMP } g_shift;
void lz_sc_pages(lv_obj_t *view, int x)
{
    const bool moved = view == P.view && x != P.x;
    P.view = view;
    P.x = x;
    if(!moved) return;
    g_shift = g_moving || x % SW ? SHIFT : JUMP;
    lv_obj_invalidate(view);
    g_shift = NO_SHIFT;
}

/* is `a` the redraw of an object with this box? LVGL adds up to 5 px around it */
static bool redraws(const lv_area_t *a, lv_area_t box)
{
    static const lv_area_t scr = { 0, 0, SW - 1, SH - 1 };
    lv_area_t wide = box;
    lv_area_increase(&wide, 5, 5);
    return _lv_area_intersect(&box, &box, &scr) && _lv_area_is_in(&box, a, 0) && _lv_area_is_in(a, &wide, 0);
}

/* rows are being built: LVGL redraws the cards and lists around them as well,
 * though nothing changes but those rows (lz_sc_dirty) */
void lz_sc_building(bool on) { g_building = on; }

/* LVGL reports every area it wants to draw again: sort them */
static void inv_cb(lv_disp_drv_t *drv, lv_area_t *a)
{
    (void)drv;
    if(g_bypass || g_disp->rendering_in_progress) return;
    if(g_shift == SHIFT) { g_scrolled = true; return; }
    lv_obj_t *b = body_get();
    lv_area_t v;
    if(g_building && (g_moving || g_scrolled)) { g_scrolled = true; return; }
    if(b && g_expect) {               /* the list itself, right after its scroll event */
        lv_obj_get_coords(b, &v);
        if(redraws(a, v)) {
            g_expect = false;
            g_scrolled = true;
            return;
        }
    }
    lv_obj_t *lens = lq_lens_shown();
    if(lens) {
        int ext = _lv_obj_get_ext_draw_size(lens);
        lv_obj_get_coords(lens, &v);
        lv_area_increase(&v, (lv_coord_t)ext, (lv_coord_t)ext);
        if(redraws(a, v)) { g_lens_moved = true; return; }
    }
    if(lv_area_get_size(a) >= SW * SH * 9 / 10) { forget(); g_others_n = OTHERS + 1; return; }
    if(g_others_n < OTHERS) g_others[g_others_n++] = *a;
    else _lv_area_join(&g_others[OTHERS - 1], &g_others[OTHERS - 1], a);
    if(!b || g_shift) return;
    lv_obj_get_coords(b, &v);
    if(P.view && !_lv_area_is_on(a, &v)) return;               /* nothing beside the pages is ever composed */
    drop_area(a);
    for(int r = a->y1 >> 3; r <= a->y2 >> 3; r++) g_over_ok[r] = false;
}

/* LVGL starts drawing */
static void start_cb(lv_disp_drv_t *drv)
{
    lv_obj_t *b = body_get();
    uint32_t px = 0;
    for(int i = 0; i < g_disp->inv_p; i++) if(!g_disp->inv_area_joined[i]) px += lv_area_get_size(&g_disp->inv_areas[i]);
    g_others_n = 0;
    g_scrolled = g_lens_moved = g_expect = false;
    if(px >= SW * SH * 3 / 4) {       /* the panel shows LVGL's picture from now on */
        g_moving = false;
        g_px0 = 0; g_px1 = SW;
        g_glide_from = 0;
        g_lens_was.x1 = 0; g_lens_was.x2 = -1;
    }
    if(b && !g_moving) g_view = lv_obj_get_scroll_y(b);
    if(g_next_start) g_next_start(drv);
}

/* ================= running it ================= */

/* in whole cache lines */
static void *big(size_t n)
{
    uint8_t *p = O->alloc_big(n + 31);
    return p ? (void *)(((uintptr_t)p + 31) & ~(uintptr_t)31) : NULL;
}

static bool layer_alloc(layer_t *l, int rows, int16_t (*ext)[2], bool mixes)
{
    const size_t px = (size_t)rows * SLICE * SW;
    l->rows = rows;
    l->ext = ext;
    l->c = big(px * sizeof(lv_color_t));
    l->w = big(px);
    l->m = mixes ? big(px) : NULL;
    l->kind = big((size_t)rows * SW);
    return l->c && l->w && (l->m || !mixes) && l->kind;
}

static bool all_alloc(void)
{
    g_cap = O->alloc_fast(SW * SLICE * sizeof *g_cap);
    g_solid = big(OVER_ROWS * SW);
    g_pat = big(PATS * sizeof *g_pat);
    if(!g_cap || !g_solid || !g_pat) return false;
    for(size_t i = 0; i < sizeof g_bg / sizeof g_bg[0]; i++) if(!(g_bg[i].px = big(SW * SH * sizeof(lv_color_t)))) return false;
    return layer_alloc(&g_list, ROWS, g_ext_list, true) && layer_alloc(&g_over, OVER_ROWS, g_ext_over, false)
        && layer_alloc(&g_top, OVER_ROWS, g_ext_top, false) && layer_alloc(&g_lens, LENS_ROWS, g_ext_lens, false);
}

static bool eligible(void)
{
    lv_obj_t *b = body_get();
    if(!g_on || g_failed || !b || g_others_n > OTHERS) return false;
    if(g_elig < 0) {
        lv_obj_t *root = lv_obj_get_parent(b);
        lv_area_t v, a;
        lv_obj_get_coords(b, &v);
        g_elig = root == lz_ui_root() && v.x1 == 0 && lv_area_get_width(&v) == SW && v.y1 >= 0 && v.y2 < SH
              && lv_obj_get_style_bg_opa(b, 0) == LV_OPA_TRANSP && !lv_obj_get_style_border_width(b, 0)
              && lv_obj_get_style_opa(b, 0) == LV_OPA_COVER && !lv_obj_has_flag(b, LV_OBJ_FLAG_HIDDEN);
        for(uint32_t i = 0; g_elig && i < lv_obj_get_index(b); i++) {       /* nothing may lie under it */
            lv_obj_t *o = lv_obj_get_child(root, (int32_t)i);
            lv_obj_get_coords(o, &a);
            if(!lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN) && _lv_area_is_on(&a, &v)) g_elig = 0;
        }
        g_opaque = lq_look() != LQ_LOOK_GLASS;
        g_bgcol = lv_obj_get_style_bg_color(root, 0);
    }
    if(g_elig && !g_ready) {
        g_ready = all_alloc();
        if(!g_ready) { g_failed = true; lz_dbg_log(LZ_DBG_ERR, NULL, "scroll: no memory, LVGL draws scrolling"); return false; }
        lv_draw_sw_init_ctx(g_disp->driver, &g_dc.base_draw);
        g_dc.blend = sc_blend;
    }
    if(!g_elig) return false;
    int h = lv_obj_get_scroll_top(b) + lv_obj_get_scroll_bottom(b);
    if(h != g_height) { g_height = h; memset(g_tag, 0xFF, sizeof g_tag); }
    return true;
}

static void refr_cb(lv_timer_t *t)
{
    if(g_on) {
        lv_obj_update_layout(g_disp->act_scr);
        lv_obj_update_layout(g_disp->top_layer);
        lv_obj_update_layout(g_disp->sys_layer);
        bool move = g_scrolled || g_glide_from || (g_moving && g_lens_moved);
        if(!g_scrolled) g_glide_req = false;
        lv_area_t box;
        lv_obj_t *lens = lq_lens_shown();
        if(move && eligible() && (!lens || lens_box(lens, &box))) {
            g_due = true;             /* lz_sc_run() draws it, once LVGL's timers are through */
            lv_timer_pause(t);
            return;
        }
        if(g_scrolled) while(lz_vlist_pump() || lz_lazy_pump()) { }
        if(g_glide_from || (g_moving && g_lens_moved)) lv_obj_invalidate(g_disp->act_scr);
    }
    _lv_disp_refr_timer(t);
}

static void bench_step(void);

void lz_sc_run(void)
{
    if(!g_disp) return;
    lv_disp_t *was = _lv_refr_get_disp_refreshing();
    _lv_refr_set_disp_refreshing(g_disp);
    if(g_due) {
        g_due = false;
        LZ_STAGE(WALK);
        if(eligible()) frame();
        else { g_bypass = true; lv_obj_invalidate(g_disp->act_scr); g_bypass = false; }
        LZ_STAGE_END(WALK);
    } else if(lz_vlist_pump() || lz_lazy_pump()) {            /* rows that no frame had time for */
    } else if(g_on && g_disp->inv_p == 0 && !lz_is_dimmed()) {
        if(P.view) lv_obj_update_layout(P.view);               /* where a new page is */
        if(g_moving) {                /* back to LVGL's own picture, a band at a time so input never waits */
            const int page = PAGE_LINE(page_at(SW / 2)), top = P.view ? F.v0 : 0, end = P.view ? F.v1 : SH, y = top + g_settle * 48;
            if(P.view && !touching() && (list_step(page, page + end - top, true) || ahead(0, end - top, 0))) {    /* the next swipe may come first */
            } else if(lv_tick_elaps(g_last_ms) >= SETTLE_MS && !touching()) {
                lv_area_t a;
                lv_area_set(&a, 0, (lv_coord_t)y, SW - 1, (lv_coord_t)(LV_MIN(y + 48, end) - 1));
                g_bypass = true;
                _lv_inv_area(g_disp, &a);
                g_bypass = false;
                T.last = 0;           /* a rest is no gap between frames */
                g_settle++;
                if(y + 48 >= end) {
                    g_moving = false;
                    g_px0 = 0; g_px1 = SW;
                    g_lens_was.x1 = 0; g_lens_was.x2 = -1;
                }
            }
        } else if(lv_tick_elaps(g_reset_ms) > 30 && body_get() && eligible() && (g_height > 0 || P.view)) {
            /* nothing to do: get ready, a slice per call */
            int sy = P.view ? PAGE_LINE(page_at(SW / 2)) : lv_obj_get_scroll_y(body_get()), vh = view_h();
            if(!list_step(sy, sy + vh, true) && !over_step() && !lens_step() && !bg_step()) ahead(sy, vh, AHEAD_IDLE);
        }
    }
    bench_step();
    _lv_refr_set_disp_refreshing(was);
}

void lz_sc_enable(bool on)
{
    if(on == g_on) return;
    if(!on && g_disp) {
        g_due = g_moving = false;
        g_glide_from = 0;
        lv_obj_invalidate(g_disp->act_scr);
    }
    g_on = on;
    forget();
}

void lz_sc_init(lv_disp_t *disp, const lz_sc_ops_t *ops)
{
    O = ops;
    g_disp = disp;
    g_next_start = disp->driver->render_start_cb;
    disp->driver->render_start_cb = start_cb;
    disp->driver->rounder_cb = inv_cb;
    lv_timer_set_cb(disp->refr_timer, refr_cb);
    g_px1 = SW;
    lz_sc_reset();
}

/* ================= measuring ================= */

void lz_sc_time(int what, uint32_t us) { T.time[what] += us; }

void lz_sc_lvgl_frame(void) { if(O) note_frame(); }

static void say(const char *fmt, ...)
{
    char b[LZ_DBG_LINE_MAX];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    lz_dbg_raw(b);
}

static void bench_phase(int phase)
{
    B.phase = phase;
    B.rebuilds = lz_rebuild_count();
    B.dir = 1;
    lz_sc_enable(phase > 0);
    lv_obj_scroll_to_y(B.body, 0, LV_ANIM_OFF);
    memset(&T, 0, sizeof T);
    G.gap = 0;                        /* its text goes */
    g_gap_text[0] = 0;
    B.t0 = O->us();
    B.jumps = B.jump_us = 0;
    B.jump_wait = false;
    B.jump_at = B.t0;
}

static void bench_report(uint32_t us)
{
    static const char *const NAME[3] = { "old (LVGL)", "new (compositor)", "jumps (trackball)" };
    double f = T.frames ? T.frames : 1, s = us / 1e6;
    if(B.phase == 2) {
        say("%s: %u jumps, %.1f frames each", NAME[2], (unsigned)B.jumps, B.jumps ? (double)T.frames / B.jumps : 0);
        say("  first new picture after %.1f ms, longest gap between frames %.1f ms",
            B.jumps ? B.jump_us / 1000.0 / B.jumps : 0, T.period_max / 1000.0);
        return;
    }
    say("%s: %u frames in %.1f s = %.1f fps, %.1f ms per frame (longest %.1f)", NAME[B.phase],
        (unsigned)T.frames, s, T.frames / s, us / 1000.0 / f, T.period_max / 1000.0);
    double lv = T.time[LZ_SC_T_LVGL] - (double)T.time[LZ_SC_T_LVWAIT], wait = B.phase ? T.wait : T.time[LZ_SC_T_LVWAIT];
    if(B.phase) lv = T.rows;
    double rest = us - T.compose - lv - wait - T.time[LZ_SC_T_TOUCH];
    say("  per frame: compose %.2f ms, LVGL %.2f, wire wait %.2f, touch %.2f, other %.2f; %u px",
        T.compose / 1000.0 / f, lv / 1000.0 / f, wait / 1000.0 / f, T.time[LZ_SC_T_TOUCH] / 1000.0 / f,
        rest / 1000.0 / f, (unsigned)(T.px / (T.frames ? T.frames : 1)));
    if(B.phase && T.lines) say("  composing read %.0f lines of PSRAM per frame: at 0.45 us each %.2f ms of its time", T.lines / f, T.lines * 0.00045 / f);
    if(g_gap_text[0]) say("  the longest gap, in ms: %s", g_gap_text);
    if(lz_rebuild_count() != B.rebuilds) say("  the screen was rebuilt %u times meanwhile: see the longest frame", lz_rebuild_count() - B.rebuilds);
}

static void bench_stop(void)
{
    B.on = false;
    lz_sc_enable(B.was_on);
}

static void bench_step(void)
{
    if(!B.on) return;
    if(body_get() && lz_nav_visit() == B.visit) B.body = body_get();     /* refreshed in place: go on */
    if(body_get() != B.body || lz_nav_visit() != B.visit) { bench_stop(); say("scrolltest stopped: the screen changed"); return; }
    lz_note_activity();
    uint32_t now = O->us();
    if(B.jump_wait && T.frames != B.jump_f0) { B.jump_wait = false; B.jump_us += now - B.jump_at; }
    if(now - B.t0 >= (uint32_t)B.secs * 1000000u) {
        bench_report(now - B.t0);
        if(B.phase < B.last) { bench_phase(B.phase + 1); return; }
        lv_obj_scroll_to_y(B.body, (lv_coord_t)B.start_y, LV_ANIM_OFF);
        bench_stop();
        say("scrolltest done");
        return;
    }
    if(g_disp->inv_p || g_due) return;                        /* the last step is not on the panel yet */
    if(B.phase == 2 && now - B.jump_at < 300000u && B.jumps) return;
    int px = B.phase == 2 ? 130 : B.px;
    int room = B.dir > 0 ? lv_obj_get_scroll_bottom(B.body) : lv_obj_get_scroll_top(B.body);
    if(room <= 0) { B.dir = -B.dir; return; }
    if(px > room) px = room;
    if(B.phase == 2) { lz_sc_glide(); T.last = 0; B.jump_at = now; B.jumps++; B.jump_wait = true; B.jump_f0 = T.frames; }
    lv_obj_scroll_by(B.body, 0, (lv_coord_t)(-B.dir * px), LV_ANIM_OFF);
}

static bool word(const char **s, const char *w)
{
    size_t n = strlen(w);
    if(strncmp(*s, w, n) || ((*s)[n] && (*s)[n] != ' ')) return false;
    *s += n;
    while(**s == ' ') (*s)++;
    return true;
}

bool lz_sc_command(const char *s)
{
    if(word(&s, "scroll")) {
        if(word(&s, "new")) lz_sc_enable(true);
        else if(word(&s, "old")) lz_sc_enable(false);
        else if(*s) { say("usage: scroll [new|old]"); return true; }
        say("scroll: %s%s, %u frames (%u of the lens only), row of cells %u us, %d colours, %d patterns", g_on ? "new (compositor)" : "old (LVGL)",
            g_failed ? ", no memory" : g_ready ? "" : ", not used yet", g_frames, g_lens_frames, (unsigned)g_slice_us, g_flat_n, g_pat_n);
        if(G.n > 2) say("last glide after a flick: %d frames in %.0f ms = %.1f moves/s", G.n, (G.t1 - G.t0) / 1000.0, (G.n - 1) * 1e6 / (G.t1 - G.t0));
        if(G.gap) say("  longest gap in it %.1f ms: %s", G.gap / 1000.0, g_gap_text);
        return true;
    }
    if(!word(&s, "scrolltest")) return false;
    if(!O) { say("[--] no compositor on this display"); return true; }
    lv_obj_t *b = body_get();
    int first = 0, last = 2;
    if(word(&s, "old")) last = 0;
    else if(word(&s, "new")) first = last = 1;
    else if(word(&s, "jump")) first = last = 2;
    int secs = 0, px = 0;
    sscanf(s, "%d %d", &secs, &px);
    if(!b || lv_obj_get_scroll_top(b) + lv_obj_get_scroll_bottom(b) < 40) { say("[--] open a list that scrolls first"); return true; }
    if(B.on) bench_stop();
    B.secs = secs < 1 ? 4 : secs > 60 ? 60 : secs;
    B.px = px < 1 ? 6 : px > 120 ? 120 : px;
    B.last = last;
    B.body = b;
    B.visit = lz_nav_visit();
    B.start_y = lv_obj_get_scroll_y(b);
    B.was_on = g_on;
    B.on = true;
    say("scrolltest on %s: %d s each, %d px per frame", lz_view_name(S.view), B.secs, B.px);
    bench_phase(first);
    return true;
}
