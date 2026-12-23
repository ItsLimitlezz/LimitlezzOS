/* Fast RGB565 pixel routines and the LVGL hook; see lz_pix.h.
 *
 * LVGL 8.3 mixes 16-bit colours in two different ways, and both are kept to the
 * last bit so that nothing on screen changes:
 *  - lv_color_mix: the opacity is rounded to m = 0..32, then per channel
 *    bg + ((fg - bg) * m >> 5), which equals (bg*(32-m) + fg*m) >> 5;
 *  - lv_color_mix_premult (only a translucent fill without a mask): per channel
 *    (fg*a + bg*(255-a)) / 255 with a = the opacity rounded to a multiple of 8. */
#ifdef __GNUC__
#pragma GCC optimize("O2")          /* the project builds its own sources with -Os */
#endif
#include "lz_pix.h"
#include "../perf/lz_perf.h"
#include "lvgl.h"
#include "src/draw/sw/lv_draw_sw.h"
#include <string.h>
#include <stdio.h>

#if LV_COLOR_DEPTH != 16 || LV_COLOR_16_SWAP != 0 || LV_COLOR_MIX_ROUND_OFS != 0
#error "lz_pix is written for LV_COLOR_DEPTH 16, LV_COLOR_16_SWAP 0, LV_COLOR_MIX_ROUND_OFS 0"
#endif

#if defined(LZ_TARGET_TDECK) && defined(__XTENSA__)
#define PIE 1
#include "esp_attr.h"
#include "esp32s3/rom/ets_sys.h"
#define HOT IRAM_ATTR
static inline __attribute__((always_inline)) uint32_t CYCLES(void) { uint32_t c; __asm__ volatile("rsr.ccount %0" : "=a"(c)); return c; }
#else
#define PIE 0
#define HOT
#define CYCLES() 0u
#endif

#define INL static inline __attribute__((always_inline))
/* one copy each: internal RAM is short, and a call per row costs little */
#define ROW static HOT __attribute__((noinline))

typedef uint32_t __attribute__((may_alias)) u32a;

static lz_pix_mode_t g_mode = LZ_PIX_VECTOR;

/* ---------------- one or two pixels in C ---------------- */

/* A pixel doubled into 32 bits and masked with this has its three channels far
 * enough apart to be multiplied together. Applied to two neighbouring pixels at
 * once it picks G of the second and R, B of the first; rotated by 16 bits, the
 * other half. */
#define CH 0x07E0F81Fu

INL uint32_t spread(uint16_t c) { return (c | ((uint32_t)c << 16)) & CH; }
INL uint32_t rot16(uint32_t v) { return (v << 16) | (v >> 16); }
INL uint16_t pack(uint32_t v) { return (uint16_t)(v | (v >> 16)); }

/* fg_m = spread(fg) * m, im = 32 - m */
INL uint16_t mix1(uint16_t bg, uint32_t fg_m, uint32_t im)
{
    return pack(((spread(bg) * im + fg_m) >> 5) & CH);
}
INL uint32_t mix2(uint32_t bg, uint32_t fg_m, uint32_t im)
{
    uint32_t a = (((bg & CH) * im + fg_m) >> 5) & CH;
    uint32_t b = (((rot16(bg) & CH) * im + fg_m) >> 5) & CH;
    return a | rot16(b);
}

/* LVGL's translucent fill */
typedef struct { uint32_t rb, g, inv; } tint_t;    /* fg*a + 1 per channel, R and B in halves */

INL tint_t tint_of(uint16_t c, uint8_t opa)
{
    uint8_t a = (uint8_t)(((opa + 4u) >> 3) << 3);  /* 252 wraps to 0, as in LVGL */
    tint_t t;
    t.rb = (((uint32_t)(c >> 11) << 16) | (c & 31u)) * a + 0x00010001u;
    t.g = ((c >> 5) & 63u) * a + 1u;
    t.inv = 255u - a;
    return t;
}
/* (x + (x >> 8)) >> 8 with the +1 already in x is x / 255 */
INL uint16_t tint1(uint16_t bg, const tint_t *t)
{
    uint32_t rb = (((uint32_t)(bg >> 11) << 16) | (bg & 31u)) * t->inv + t->rb;
    uint32_t g = ((bg >> 5) & 63u) * t->inv + t->g;
    rb = ((rb + (((rb - 0x00010001u) >> 8) & 0x00FF00FFu)) >> 8) & 0x001F001Fu;
    g = (g + ((g - 1u) >> 8)) >> 8;
    return (uint16_t)((rb >> 5) | (g << 5) | rb);
}

/* ---------------- vector loops ---------------- */

#if PIE
typedef struct { uint16_t v[8]; } __attribute__((aligned(16))) lz_vec_t;
void lz_s3_fill(uint16_t *dst, const uint16_t *color, int blocks);
void lz_s3_copy(uint16_t *dst, const uint16_t *src, int blocks);
void lz_s3_swap(uint16_t *px, int pairs_of_blocks);
void lz_s3_mixc(uint16_t *dst, const lz_vec_t *k, int blocks);
void lz_s3_tint(uint16_t *dst, const lz_vec_t *k, int blocks);
void lz_s3_blend(uint16_t *dst, const uint16_t *src, int src_step, const uint16_t *mix, int mix_step, const lz_vec_t *k);
void lz_s3_mask(uint16_t *mix, const uint8_t *mask, const lz_vec_t *k, int blocks);

INL void splat(lz_vec_t *q, uint32_t v)
{
    u32a *p = (u32a *)q->v;
    v |= v << 16;
    p[0] = v; p[1] = v; p[2] = v; p[3] = v;
}
INL int to16(const uint16_t *p) { return (int)((-(uintptr_t)p >> 1) & 7); }   /* pixels up to the next 16-byte address */
/* the loops may read one block past the end of a source; keep out of the next
 * 64 KB page, which may not be mapped */
INL bool may_overread(const void *end) { return ((uintptr_t)(end) & 0xFFFFu) - 1u < 0xFFFFu - 32u; }
#define VEC (g_mode == LZ_PIX_VECTOR)
#endif

/* ---------------- rows ---------------- */

ROW void row_fill(uint16_t *d, int n, uint16_t c)
{
#if PIE
    if(n >= 24 && VEC) {
        int h = to16(d);
        n -= h;
        while(h--) *d++ = c;
        lz_s3_fill(d, &c, n >> 3);
        d += n & ~7;
        n &= 7;
    }
#endif
    if(n > 0 && ((uintptr_t)d & 2)) { *d++ = c; n--; }
    uint32_t cc = c | ((uint32_t)c << 16);
    for(int i = n >> 1; i > 0; i--) { *(u32a *)d = cc; d += 2; }
    if(n & 1) *d = c;
}

ROW void row_copy(uint16_t *d, const uint16_t *s, int n)
{
#if PIE
    if(n >= 24 && VEC) {
        int h = to16(d);
        n -= h;
        while(h--) *d++ = *s++;
        lz_s3_copy(d, s, n >> 3);
        d += n & ~7;
        s += n & ~7;
        n &= 7;
        while(n--) *d++ = *s++;
        return;
    }
#endif
    if(n < 8) { while(n-- > 0) *d++ = *s++; return; }
    memcpy(d, s, (size_t)n * 2);
}

/* one colour, one mix value: set up once, then many rows */
typedef struct {
    uint32_t fg_m, im;
#if PIE
    bool vec;
    lz_vec_t k[8];
#endif
} mixc_t;

ROW void mixc_init(mixc_t *x, uint16_t c, uint32_t m, int w)
{
    x->fg_m = spread(c) * m;
    x->im = 32 - m;
#if PIE
    x->vec = w >= 24 && VEC;
    if(x->vec) {
        splat(&x->k[0], 0x07E0);
        splat(&x->k[1], 0x07C0);
        splat(&x->k[2], 32 - m);
        splat(&x->k[3], 0x001F);
        splat(&x->k[4], ((c >> 5) & 63u) * m);
        splat(&x->k[5], (c >> 11) * m * 2);
        splat(&x->k[6], c & 31u);
        splat(&x->k[7], m);
    }
#else
    (void)w;
#endif
}

ROW void row_mixc(uint16_t *d, int n, const mixc_t *x)
{
    const uint32_t f = x->fg_m, im = x->im;
#if PIE
    if(x->vec && n >= 24) {
        int h = to16(d);
        n -= h;
        if(h & 1) { *d = mix1(*d, f, im); d++; }
        for(h >>= 1; h > 0; h--) { *(u32a *)d = mix2(*(u32a *)d, f, im); d += 2; }
        lz_s3_mixc(d, x->k, n >> 3);
        d += n & ~7;
        n &= 7;
    }
#endif
    if(n > 0 && ((uintptr_t)d & 2)) { *d = mix1(*d, f, im); d++; n--; }
    for(int i = n >> 1; i > 0; i--) { *(u32a *)d = mix2(*(u32a *)d, f, im); d += 2; }
    if(n & 1) *d = mix1(*d, f, im);
}

/* two images, one mix value */
ROW void row_mixi(uint16_t *d, const uint16_t *s, int n, uint32_t m)
{
    const uint32_t im = 32 - m;
    while(n-- > 0) { *d = mix1(*d, spread(*s) * m, im); d++; s++; }
}

/* ---- rows through a mask ---- */

#define CHUNK 64                       /* pixels per vector step, multiple of 16 */

typedef struct {
    uint16_t color;
    uint32_t thr, opa;                 /* mask above thr counts as 256 */
#if PIE
    bool vec, ready;
    lz_vec_t kb[4], km[5], col;
#endif
} masked_t;

INL uint32_t mask_mix(uint32_t v, const masked_t *x)
{
    return ((((v > x->thr ? 256u : v) * x->opa) >> 8) + 4u) >> 3;
}

#if PIE
/* uneven masks (shadows, large glyphs): n is a multiple of 8, d is aligned */
ROW void vec_masked(uint16_t *d, const uint16_t *s, const uint8_t *mask, int n, masked_t *x)
{
    uint16_t mix[CHUNK] __attribute__((aligned(16)));
    if(!x->ready) {
        x->ready = true;
        splat(&x->kb[0], 0x07E0);
        splat(&x->kb[1], 0x07C0);
        splat(&x->kb[2], 0x001F);
        splat(&x->km[0], 4);
        splat(&x->km[1], x->opa);
        splat(&x->km[2], 32);
        splat(&x->km[3], 256);
        splat(&x->km[4], x->thr);
        splat(&x->col, x->color);
    }
    lz_s3_mask(mix, mask, x->km, (n + 15) >> 4);
    *(u32a *)x->kb[3].v = (uint32_t)n >> 3;
    lz_s3_blend(d, s ? s : x->col.v, s ? 16 : 0, mix, 16, x->kb);
}
#endif

/* Most masks are long runs of one value (LVGL also puts the opacity of a rounded
 * rectangle in there), with a few anti-aliased pixels at the ends. */
ROW void row_masked(uint16_t *d, const uint16_t *s, const uint8_t *mask, int n, masked_t *x)
{
    int i = 0, uneven = 0;
    (void)uneven;
    while(i < n) {
        uint32_t v = mask[i];
        if(i + 4 <= n && mask[i + 1] == v && mask[i + 2] == v && mask[i + 3] == v) {
            int e = i + 4;
            while(e < n && ((uintptr_t)(mask + e) & 3) && mask[e] == v) e++;
            if(!((uintptr_t)(mask + e) & 3)) {
                uint32_t v4 = v * 0x01010101u;
                while(e + 4 <= n && *(const u32a *)(mask + e) == v4) e += 4;
                while(e < n && mask[e] == v) e++;
            }
            uint32_t m = mask_mix(v, x);
            if(m == 0) { }
            else if(m == 32) { if(s) row_copy(d + i, s + i, e - i); else row_fill(d + i, e - i, x->color); }
            else if(s) row_mixi(d + i, s + i, e - i, m);
            else { mixc_t c; mixc_init(&c, x->color, m, e - i); row_mixc(d + i, e - i, &c); }
            i = e;
            uneven = 0;
            continue;
        }
#if PIE
        if(++uneven > 8 && n - i >= 24 && x->vec && !to16(d + i)) {
            int c = n - i > CHUNK ? CHUNK : (n - i) & ~7;
            if(may_overread(mask + i + c + 16) && (!s || may_overread(s + i + c))) {
                vec_masked(d + i, s ? s + i : NULL, mask + i, c, x);
                i += c;
                continue;
            }
        }
#endif
        uint32_t m = mask_mix(v, x);
        if(m) d[i] = mix1(d[i], spread(s ? s[i] : x->color) * m, 32 - m);
        i++;
    }
}

/* ---------------- rectangles ---------------- */

HOT void lz_pix_fill(uint16_t *dst, int ds, int w, int h, uint16_t color)
{
    if(w <= 0) return;
    for(; h > 0; h--, dst += ds) row_fill(dst, w, color);
}

HOT void lz_pix_copy(uint16_t *dst, int ds, const uint16_t *src, int ss, int w, int h)
{
    if(w <= 0) return;
    for(; h > 0; h--, dst += ds, src += ss) row_copy(dst, src, w);
}

HOT void lz_pix_fill_opa(uint16_t *dst, int ds, int w, int h, uint16_t color, uint8_t opa)
{
    if(w <= 0 || h <= 0) return;
    if(opa >= LV_OPA_MAX) { lz_pix_fill(dst, ds, w, h, color); return; }
    const tint_t t = tint_of(color, opa);
    /* LVGL remembers the last colour it mixed and starts with black, mixed the
     * other way: black pixels before the first other pixel come out like this */
    const uint32_t m = (opa + 4u) >> 3;
    const uint16_t black = pack((spread(color) * m >> 5) & CH);
    bool lead = true;
#if PIE
    lz_vec_t k[10];
    const bool vec = w >= 24 && VEC;
    if(vec) {
        splat(&k[0], 0x07E0);
        splat(&k[1], 0x07C0);
        splat(&k[2], t.inv);
        splat(&k[3], 257u << 5);
        splat(&k[4], 0x001F);
        splat(&k[5], t.inv << 5);
        splat(&k[6], t.g);
        splat(&k[7], (t.rb >> 16) * 2);
        splat(&k[8], t.rb & 0xFFFFu);
        splat(&k[9], 257);
    }
#endif
    for(; h > 0; h--, dst += ds) {
        uint16_t *d = dst;
        int n = w;
        if(lead) {
            while(n && *d == 0) { *d++ = black; n--; }
            if(!n) continue;
            lead = false;
        }
#if PIE
        if(vec && n >= 24) {
            int hd = to16(d);
            n -= hd;
            for(; hd > 0; hd--, d++) *d = tint1(*d, &t);
            lz_s3_tint(d, k, n >> 3);
            d += n & ~7;
            n &= 7;
        }
#endif
        for(; n > 0; n--, d++) *d = tint1(*d, &t);
    }
}

static HOT void masked_rows(uint16_t *dst, int ds, const uint16_t *src, int ss, int w, int h,
                            const uint8_t *mask, int ms, masked_t *x)
{
    if(w <= 0) return;
#if PIE
    x->vec = w >= 24 && VEC;
    x->ready = false;
#endif
    for(; h > 0; h--, dst += ds, mask += ms) {
        row_masked(dst, src, mask, w, x);
        if(src) src += ss;
    }
}

HOT void lz_pix_fill_mask(uint16_t *dst, int ds, int w, int h, uint16_t color, uint8_t opa, const uint8_t *mask, int ms)
{
    masked_t x;
    x.color = color;
    x.thr = 254;
    x.opa = opa >= LV_OPA_MAX ? 256 : opa;
    masked_rows(dst, ds, NULL, 0, w, h, mask, ms, &x);
}

HOT void lz_pix_blend_mask(uint16_t *dst, int ds, const uint16_t *src, int ss, int w, int h, uint8_t opa, const uint8_t *mask, int ms)
{
    masked_t x;
    bool full = opa > LV_OPA_MAX;                  /* LVGL's limits here differ from the fill's */
    x.color = 0;
    x.thr = full ? 254 : LV_OPA_MAX - 1;
    x.opa = full ? 256 : opa;
    masked_rows(dst, ds, src, ss, w, h, mask, ms, &x);
}

HOT void lz_pix_blend(uint16_t *dst, int ds, const uint16_t *src, int ss, int w, int h, uint8_t opa)
{
    if(opa >= LV_OPA_MAX) { lz_pix_copy(dst, ds, src, ss, w, h); return; }
    const uint32_t m = (opa + 4u) >> 3;
    if(w <= 0 || m == 0) return;
#if PIE
    lz_vec_t kb[4], km;
    const bool vec = w >= 24 && VEC;
    if(vec) {
        splat(&kb[0], 0x07E0);
        splat(&kb[1], 0x07C0);
        splat(&kb[2], 0x001F);
        splat(&km, m);
    }
#endif
    for(; h > 0; h--, dst += ds, src += ss) {
        uint16_t *d = dst;
        const uint16_t *s = src;
        int n = w;
#if PIE
        if(vec && may_overread(s + n)) {
            int hd = to16(d);
            n -= hd;
            row_mixi(d, s, hd, m);
            d += hd; s += hd;
            *(u32a *)kb[3].v = (uint32_t)n >> 3;
            lz_s3_blend(d, s, 16, km.v, 0, kb);
            d += n & ~7; s += n & ~7;
            n &= 7;
        }
#endif
        row_mixi(d, s, n, m);
    }
}

HOT void lz_pix_swap(uint16_t *px, uint32_t n)
{
#if PIE
    if(n >= 40 && VEC) {
        int h = to16(px);
        n -= h;
        for(; h > 0; h--, px++) *px = (uint16_t)(*px << 8 | *px >> 8);
        lz_s3_swap(px, (int)(n >> 4));
        px += n & ~15u;
        n &= 15;
    }
#endif
    if(n && ((uintptr_t)px & 2)) { *px = (uint16_t)(*px << 8 | *px >> 8); px++; n--; }
    for(uint32_t i = n >> 1; i; i--, px += 2) {
        uint32_t v = *(u32a *)px;
        *(u32a *)px = ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu);
    }
    if(n & 1) *px = (uint16_t)(*px << 8 | *px >> 8);
}

/* ---------------- LVGL hook ---------------- */

enum { OP_FILL, OP_FILL_OPA, OP_FILL_MASK, OP_COPY, OP_BLEND, OP_BLEND_MASK, OP_OTHER, OP_RECT, OP_TEXT, OP_N };
static const char *const OP_NAME[OP_N] = { "fill", "fill opacity", "fill mask", "image copy", "image opacity",
                                           "image mask", "other", "rectangles", "letters" };
static struct { uint32_t calls, px; uint64_t cyc; } g_st[OP_N];
static bool g_nested;                  /* inside a rectangle or letter, which is timed as a whole */

static bool plain_target(void)
{
    const lv_disp_drv_t *drv = _lv_refr_get_disp_refreshing()->driver;
    return !drv->set_px_cb && !drv->screen_transp && drv->antialiasing;
}

static HOT int blend_op(const lv_draw_sw_blend_dsc_t *dsc, bool masked)
{
    if(dsc->src_buf) return masked ? OP_BLEND_MASK : dsc->opa >= LV_OPA_MAX ? OP_COPY : OP_BLEND;
    return masked ? OP_FILL_MASK : dsc->opa >= LV_OPA_MAX ? OP_FILL : OP_FILL_OPA;
}

static HOT void blend_do(lv_draw_ctx_t *ctx, const lv_draw_sw_blend_dsc_t *dsc)
{
    const uint32_t t0 = CYCLES();
    const uint8_t *mask = NULL;
    if(dsc->mask_buf && dsc->mask_res != LV_DRAW_MASK_RES_FULL_COVER) {
        if(dsc->mask_res == LV_DRAW_MASK_RES_TRANSP) return;
        mask = dsc->mask_buf;
    }
    const lv_area_t *b = dsc->blend_area, *c = ctx->clip_area, *buf = ctx->buf_area;
    const int x1 = LV_MAX(b->x1, c->x1), x2 = LV_MIN(b->x2, c->x2);
    const int y1 = LV_MAX(b->y1, c->y1), y2 = LV_MIN(b->y2, c->y2);
    const int w = x2 - x1 + 1, h = y2 - y1 + 1;
    if(w <= 0 || h <= 0) return;

    int op = OP_OTHER;
    if(g_mode == LZ_PIX_LVGL || dsc->blend_mode != LV_BLEND_MODE_NORMAL || !plain_target()) {
        if(dsc->blend_mode == LV_BLEND_MODE_NORMAL) op = blend_op(dsc, mask != NULL);
        lv_draw_sw_blend_basic(ctx, dsc);
    } else {
        op = blend_op(dsc, mask != NULL);
        const int ds = buf->x2 - buf->x1 + 1, bw = b->x2 - b->x1 + 1;
        uint16_t *d = (uint16_t *)ctx->buf + ds * (y1 - buf->y1) + (x1 - buf->x1);
        int ms = 0;
        if(mask) {
            const lv_area_t *m = dsc->mask_area;
            ms = m->x2 - m->x1 + 1;
            mask += ms * (y1 - m->y1) + (x1 - m->x1);
        }
        const uint16_t *s = (const uint16_t *)dsc->src_buf;
        if(s) {
            s += bw * (y1 - b->y1) + (x1 - b->x1);
            if(mask) lz_pix_blend_mask(d, ds, s, bw, w, h, dsc->opa, mask, ms);
            else     lz_pix_blend(d, ds, s, bw, w, h, dsc->opa);
        }
        else if(mask) lz_pix_fill_mask(d, ds, w, h, dsc->color.full, dsc->opa, mask, ms);
        else          lz_pix_fill_opa(d, ds, w, h, dsc->color.full, dsc->opa);
    }
    if(!g_nested) {
        g_st[op].calls++;
        g_st[op].px += (uint32_t)(w * h);
        g_st[op].cyc += CYCLES() - t0;
    }
}

static HOT void blend_cb(lv_draw_ctx_t *ctx, const lv_draw_sw_blend_dsc_t *dsc)
{
    LZ_STAGE(BLEND);
    blend_do(ctx, dsc);
    LZ_STAGE_END(BLEND);
}

/* Background of a rounded rectangle. LVGL fills a mask for every corner row,
 * applies the circle to it and blends the row through it; here the circle's own
 * table gives the few edge pixels and the rest of the row is one colour. */
static HOT bool rect_bg(lv_draw_ctx_t *ctx, const lv_draw_rect_dsc_t *dsc, const lv_area_t *coords)
{
    if(dsc->blend_mode != LV_BLEND_MODE_NORMAL || dsc->bg_grad.dir != LV_GRAD_DIR_NONE
       || (dsc->shadow_width && dsc->shadow_opa > LV_OPA_MIN) || !plain_target()) return false;

    lv_area_t bg = *coords, c;
    if(dsc->border_width > 1 && dsc->border_opa >= LV_OPA_MAX && dsc->radius != 0) {     /* as LVGL */
        bg.x1 += (dsc->border_side & LV_BORDER_SIDE_LEFT) ? 1 : 0;
        bg.y1 += (dsc->border_side & LV_BORDER_SIDE_TOP) ? 1 : 0;
        bg.x2 -= (dsc->border_side & LV_BORDER_SIDE_RIGHT) ? 1 : 0;
        bg.y2 -= (dsc->border_side & LV_BORDER_SIDE_BOTTOM) ? 1 : 0;
    }
    if(!_lv_area_intersect(&c, &bg, ctx->clip_area)) return true;
    if(lv_draw_mask_is_any(&bg)) return false;

    const lv_area_t *buf = ctx->buf_area;
    const int ds = buf->x2 - buf->x1 + 1, w = c.x2 - c.x1 + 1;
    uint16_t *const base = (uint16_t *)ctx->buf - ds * buf->y1 - buf->x1;    /* pixel (0,0) */
    const uint16_t color = dsc->bg_color.full;
    const uint32_t opa = dsc->bg_opa >= LV_OPA_MAX ? LV_OPA_COVER : dsc->bg_opa;
    const int bw = bg.x2 - bg.x1 + 1, bh = bg.y2 - bg.y1 + 1;
    const int r = LV_MIN(dsc->radius, LV_MIN(bw, bh) >> 1);

    if(r > 0 && (c.y1 < bg.y1 + r || c.y2 > bg.y2 - r)) {
        lv_draw_mask_radius_param_t mp;
        lv_draw_mask_radius_init(&mp, &bg, r, false);
        const _lv_draw_mask_radius_circle_dsc_t *circ = mp.circle;
        const uint32_t m = (opa + 4) >> 3;
        const uint32_t fg = spread(color);
        mixc_t mx;
        mixc_init(&mx, color, m, w);
        for(int i = 0; i < 2 * r; i++) {
            const int cy = i < r ? i : 2 * r - 1 - i;           /* rows from the edge inwards */
            const int y = i < r ? bg.y1 + i : bg.y2 - cy;
            if(y < c.y1 || y > c.y2) continue;
            const int row = r - 1 - cy, first = circ->opa_start_on_y[row];
            const int aa = circ->opa_start_on_y[row + 1] - first;
            const uint8_t *edge = &circ->cir_opa[first];
            uint16_t *line = base + ds * y;
            const int xr = bg.x2 + 1 - r + circ->x_start_on_y[row];   /* first edge pixel, right */
            const int xl = bg.x1 + r - 1 - circ->x_start_on_y[row];   /* first edge pixel, left */
            for(int k = 0; k < aa; k++) {
                uint32_t v = edge[aa - 1 - k];
                if(opa < LV_OPA_MAX) v = v * opa / 255;
                const uint32_t em = (v + 4) >> 3;
                if(xr + k >= c.x1 && xr + k <= c.x2) line[xr + k] = mix1(line[xr + k], fg * em, 32 - em);
                if(xl - k >= c.x1 && xl - k <= c.x2) line[xl - k] = mix1(line[xl - k], fg * em, 32 - em);
            }
            const int a = LV_MAX(xl + 1, c.x1), e = LV_MIN(xr - 1, c.x2);
            if(a <= e) {
                if(m == 32) row_fill(line + a, e - a + 1, color);
                else        row_mixc(line + a, e - a + 1, &mx);
            }
        }
        lv_draw_mask_free_param(&mp);
    }
    const int y1 = LV_MAX(c.y1, bg.y1 + r), y2 = LV_MIN(c.y2, bg.y2 - r);
    if(y1 <= y2) {
        LZ_STAGE(BLEND);
        lz_pix_fill_opa(base + ds * y1 + c.x1, ds, w, y2 - y1 + 1, color, (uint8_t)opa);
        LZ_STAGE_END(BLEND);
    }
    return true;
}

static HOT void rect_cb(lv_draw_ctx_t *ctx, const lv_draw_rect_dsc_t *dsc, const lv_area_t *coords)
{
    LZ_STAGE(RECTS);
    const uint32_t t0 = CYCLES();
    const bool outer = !g_nested;
    g_nested = true;
    if(g_mode != LZ_PIX_LVGL && dsc->bg_opa > LV_OPA_MIN && rect_bg(ctx, dsc, coords)) {
        if(dsc->bg_img_src || (dsc->border_width && dsc->border_opa > LV_OPA_MIN)
           || (dsc->outline_width && dsc->outline_opa > LV_OPA_MIN)) {
            lv_draw_rect_dsc_t rest = *dsc;
            rest.bg_opa = LV_OPA_TRANSP;
            lv_draw_sw_rect(ctx, &rest, coords);
        }
    }
    else lv_draw_sw_rect(ctx, dsc, coords);
    if(outer) {
        g_nested = false;
        g_st[OP_RECT].calls++;
        g_st[OP_RECT].cyc += CYCLES() - t0;
    }
    LZ_STAGE_END(RECTS);
}

/* A 4-bit glyph straight from the font to the screen. LVGL first unpacks it into
 * a mask (allocated in PSRAM) and then blends that, in pieces. */
static HOT bool letter(lv_draw_ctx_t *ctx, const lv_draw_label_dsc_t *dsc, const lv_point_t *pos, uint32_t code)
{
    if(dsc->blend_mode != LV_BLEND_MODE_NORMAL || !plain_target()) return false;
    lv_font_glyph_dsc_t g;
    if(!lv_font_get_glyph_dsc(dsc->font, &g, code, '\0')) return false;
    if(g.box_h == 0 || g.box_w == 0) return true;
    if(g.bpp != 4 || g.resolved_font->subpx) return false;

    const lv_area_t *clip = ctx->clip_area, *buf = ctx->buf_area;
    const int gx = pos->x + g.ofs_x;
    const int gy = pos->y + (dsc->font->line_height - dsc->font->base_line) - g.box_h - g.ofs_y;
    lv_area_t a;
    a.x1 = LV_MAX(gx, clip->x1); a.x2 = LV_MIN(gx + g.box_w - 1, clip->x2);
    a.y1 = LV_MAX(gy, clip->y1); a.y2 = LV_MIN(gy + g.box_h - 1, clip->y2);
    if(a.x1 > a.x2 || a.y1 > a.y2) return true;
    if(lv_draw_mask_is_any(&a)) return false;
    const uint8_t *map = lv_font_get_glyph_bitmap(g.resolved_font, code);
    if(!map) return true;

    /* the 16 shades mixed with this colour; a run of text shares them */
    static uint32_t fg_m[16];
    static uint8_t  im[16];
    static uint32_t have = 0xFFFFFFFFu;
    const uint16_t color = dsc->color.full;
    const uint32_t opa = dsc->opa >= LV_OPA_MAX ? LV_OPA_COVER : dsc->opa;
    const uint32_t want = color | opa << 16;
    if(want != have) {
        have = want;
        const uint32_t fg = spread(color);
        for(uint32_t i = 0; i < 16; i++) {
            uint32_t v = i * 17;
            if(opa < LV_OPA_MAX) {
                v = v == 255 ? opa : (v * opa) >> 8;      /* LVGL applies the opacity to the shades */
                v = (v * opa) >> 8;                       /* and once more when it blends them */
            }
            const uint32_t m = (v + 4) >> 3;
            fg_m[i] = fg * m;
            im[i] = (uint8_t)(32 - m);
        }
    }

    const int ds = buf->x2 - buf->x1 + 1, w = a.x2 - a.x1 + 1;
    uint16_t *line = (uint16_t *)ctx->buf + ds * (a.y1 - buf->y1) + (a.x1 - buf->x1);
    uint32_t nib = (uint32_t)((a.y1 - gy) * g.box_w + (a.x1 - gx));
#define SHADE(p, v) do { if(im[v] == 0) *(p) = color; else *(p) = mix1(*(p), fg_m[v], im[v]); } while(0)
    for(int h = a.y2 - a.y1 + 1; h > 0; h--, line += ds, nib += g.box_w) {
        const uint8_t *p = map + (nib >> 1);
        uint16_t *d = line;
        int n = w;
        if(nib & 1) { uint32_t v = *p++ & 15; if(v) SHADE(d, v); d++; n--; }
        for(; n >= 2; n -= 2, d += 2) {
            const uint32_t v = *p++;
            if(!v) continue;
            const uint32_t hi = v >> 4, lo = v & 15;
            if(hi) SHADE(d, hi);
            if(lo) SHADE(d + 1, lo);
        }
        if(n > 0) { uint32_t v = *p >> 4; if(v) SHADE(d, v); }
    }
#undef SHADE
    return true;
}

static HOT void letter_cb(lv_draw_ctx_t *ctx, const lv_draw_label_dsc_t *dsc, const lv_point_t *pos, uint32_t code)
{
    LZ_STAGE(LETTERS);
    const uint32_t t0 = CYCLES();
    const bool outer = !g_nested;
    g_nested = true;
    if(g_mode == LZ_PIX_LVGL || !letter(ctx, dsc, pos, code)) lv_draw_sw_letter(ctx, dsc, pos, code);
    if(outer) {
        g_nested = false;
        g_st[OP_TEXT].calls++;
        g_st[OP_TEXT].cyc += CYCLES() - t0;
    }
    LZ_STAGE_END(LETTERS);
}

void lz_pix_install(void)
{
    lv_disp_t *disp = lv_disp_get_default();
    lv_draw_sw_ctx_t *sw = disp ? (lv_draw_sw_ctx_t *)disp->driver->draw_ctx : NULL;
    if(!sw || sw->blend != lv_draw_sw_blend_basic) return;      /* another renderer, or already done */
    sw->blend = blend_cb;
    sw->base_draw.draw_rect = rect_cb;
    sw->base_draw.draw_letter = letter_cb;
}

void lz_pix_set_mode(lz_pix_mode_t m) { g_mode = m; }
lz_pix_mode_t lz_pix_mode(void) { return g_mode; }

void lz_pix_stats(lz_pix_out_t out)
{
    char b[96];
    uint32_t us = 0;
#if PIE
    const uint32_t mhz = ets_get_cpu_frequency();
#else
    const uint32_t mhz = 240;
#endif
    out("drawing      calls      pixels      us  cycles/px");
    for(int i = 0; i < OP_N; i++) {
        if(!g_st[i].calls) continue;
        uint32_t t = (uint32_t)(g_st[i].cyc / mhz);
        us += t;
        if(g_st[i].px) snprintf(b, sizeof b, "%-13s%6u %10u %8u  %6.1f", OP_NAME[i], (unsigned)g_st[i].calls,
                                (unsigned)g_st[i].px, (unsigned)t, (double)g_st[i].cyc / g_st[i].px);
        else snprintf(b, sizeof b, "%-13s%6u %10s %8u", OP_NAME[i], (unsigned)g_st[i].calls, "-", (unsigned)t);
        out(b);
    }
    snprintf(b, sizeof b, "all drawing: %u us at %u MHz", (unsigned)us, (unsigned)mhz);
    out(b);
    memset(g_st, 0, sizeof g_st);
}
