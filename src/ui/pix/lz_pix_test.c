/* Checks and timings for lz_pix.c. The reference is LVGL's own compiled code,
 * called on the same pixels: `pix test` / `pix bench` on the T-Deck's serial
 * console, --selftest in the simulator (where only the C routines exist). */
#include "lz_pix.h"
#include "lvgl.h"
#include "src/draw/sw/lv_draw_sw.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(LZ_TARGET_TDECK) && defined(__XTENSA__)
#define DEVICE 1
#include "esp_heap_caps.h"
#include "esp32s3/rom/ets_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
static void *mem(size_t n, bool psram) { return heap_caps_aligned_alloc(16, n, psram ? MALLOC_CAP_SPIRAM : MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT); }
static inline uint32_t cyc(void) { uint32_t c; __asm__ volatile("rsr.ccount %0" : "=a"(c)); return c; }
#else
#define DEVICE 0
static void *mem(size_t n, bool psram) { (void)psram; return malloc(n); }
static inline uint32_t cyc(void) { return 0; }
#endif

static uint32_t g_rng;
static uint32_t rnd(uint32_t n) { g_rng = g_rng * 1664525u + 1013904223u; return (uint32_t)(((uint64_t)g_rng * n) >> 32); }

/* a drawing context on plain memory */
typedef struct { lv_draw_sw_ctx_t sw; lv_area_t buf, clip; } canvas_t;

static lv_draw_ctx_t *canvas(canvas_t *c, uint16_t *px, int w, int h)
{
    lv_draw_sw_init_ctx(lv_disp_get_default()->driver, &c->sw.base_draw);
    lv_area_set(&c->buf, 0, 0, (lv_coord_t)(w - 1), (lv_coord_t)(h - 1));
    c->clip = c->buf;
    c->sw.base_draw.buf = px;
    c->sw.base_draw.buf_area = &c->buf;
    c->sw.base_draw.clip_area = &c->clip;
    return &c->sw.base_draw;
}

/* ---------------- comparison ---------------- */

#define TW 112
#define TH 5
#define MW 116                  /* source and mask stride */

enum { T_FILL, T_FILL_OPA, T_FILL_MASK, T_COPY, T_BLEND, T_BLEND_MASK, T_SWAP, T_N };
static const char *const T_NAME[T_N] = { "fill", "fill_opa", "fill_mask", "copy", "blend", "blend_mask", "swap" };

static void random_px(uint16_t *p, int n)
{
    int kind = (int)rnd(4);
    uint16_t v = (uint16_t)rnd(65536);
    for(int i = 0; i < n; i++) {
        if(kind == 0 || rnd(8) == 0) v = (uint16_t)rnd(65536);
        if(kind == 2 && rnd(3)) { p[i] = 0; continue; }     /* leading black: LVGL's odd case */
        if(kind == 3) { p[i] = rnd(2) ? 0xFFFF : 0; continue; }
        p[i] = v;
    }
}

static void random_mask(uint8_t *p, int n)
{
    int kind = (int)rnd(4);
    uint8_t v = 255;
    for(int i = 0; i < n; i++) {
        if(kind == 0) v = (uint8_t)rnd(256);
        else if(rnd(kind == 1 ? 6 : 40) == 0) v = rnd(3) == 0 ? 0 : rnd(2) ? 255 : (uint8_t)rnd(256);
        else if(kind == 3 && rnd(4) == 0) v = (uint8_t)(250 + rnd(6));
        p[i] = v;
    }
}

typedef struct { uint16_t *ref, *got, *src; uint8_t *mask; canvas_t cv; } bench_t;

/* one operation at a given place; true if every pixel of the canvas agrees */
static bool same(bench_t *t, int op, int x, int y, int w, int h, int sx, int mx, uint16_t color, uint8_t opa)
{
    lv_draw_ctx_t *ctx = canvas(&t->cv, t->ref, TW, TH);
    lv_area_t at, ma;
    lv_draw_sw_blend_dsc_t d;
    memset(&d, 0, sizeof d);
    /* the source starts sx pixels left of the clip, so its alignment varies */
    lv_area_set(&t->cv.clip, (lv_coord_t)x, (lv_coord_t)y, (lv_coord_t)(x + w - 1), (lv_coord_t)(y + h - 1));
    lv_area_set(&at, (lv_coord_t)(x - sx), (lv_coord_t)y, (lv_coord_t)(x - sx + MW - 1), (lv_coord_t)(y + h - 1));
    lv_area_set(&ma, (lv_coord_t)(x - mx), (lv_coord_t)y, (lv_coord_t)(x - mx + MW - 1), (lv_coord_t)(y + h - 1));
    d.blend_area = &at;
    d.mask_area = &ma;
    d.color.full = color;
    d.opa = opa;
    d.mask_res = LV_DRAW_MASK_RES_CHANGED;
    if(op == T_FILL || op == T_COPY) d.opa = opa = 255;
    if(op == T_FILL_MASK || op == T_BLEND_MASK) d.mask_buf = t->mask;
    if(op == T_COPY || op == T_BLEND || op == T_BLEND_MASK) d.src_buf = (const lv_color_t *)t->src;
    memcpy(t->got, t->ref, TW * TH * 2);
    uint16_t *g = t->got + y * TW + x;
    if(op == T_SWAP) for(int i = 0; i < w; i++) { uint16_t *p = t->ref + y * TW + x + i; *p = (uint16_t)(*p << 8 | *p >> 8); }
    else lv_draw_sw_blend_basic(ctx, &d);
    switch(op) {
        case T_FILL:       lz_pix_fill(g, TW, w, h, color); break;
        case T_FILL_OPA:   lz_pix_fill_opa(g, TW, w, h, color, opa); break;
        case T_FILL_MASK:  lz_pix_fill_mask(g, TW, w, h, color, opa, t->mask + mx, MW); break;
        case T_COPY:       lz_pix_copy(g, TW, t->src + sx, MW, w, h); break;
        case T_BLEND:      lz_pix_blend(g, TW, t->src + sx, MW, w, h, opa); break;
        case T_BLEND_MASK: lz_pix_blend_mask(g, TW, t->src + sx, MW, w, h, opa, t->mask + mx, MW); break;
        case T_SWAP:       lz_pix_swap(g, (uint32_t)w); break;
    }
    return memcmp(t->ref, t->got, TW * TH * 2) == 0;
}

/* rectangles and letters, through the hook as LVGL calls it */
static bool same_shape(bench_t *t, bool text)
{
    canvas_t mine;
    lv_draw_sw_ctx_t *hook = (lv_draw_sw_ctx_t *)lv_disp_get_default()->driver->draw_ctx;
    lv_draw_ctx_t *a = canvas(&t->cv, t->ref, TW, TH * 4), *b = canvas(&mine, t->got, TW, TH * 4);
    mine.sw.blend = hook->blend;
    b->draw_rect = hook->base_draw.draw_rect;
    b->draw_letter = hook->base_draw.draw_letter;
    lv_coord_t x1 = (lv_coord_t)rnd(TW), y1 = (lv_coord_t)rnd(TH * 4);
    lv_area_set(&t->cv.clip, x1, y1, (lv_coord_t)(x1 + rnd((uint32_t)(TW - x1))), (lv_coord_t)(y1 + rnd((uint32_t)(TH * 4 - y1))));
    mine.clip = t->cv.clip;
    random_px(t->ref, TW * TH * 4);
    memcpy(t->got, t->ref, TW * TH * 4 * 2);
    static const uint8_t OPA[] = { 255, 253, 252, 251, 128, 40, 3, 0 };
    uint8_t opa = rnd(2) ? OPA[rnd(sizeof OPA)] : (uint8_t)rnd(256);
    if(text) {
        static const lv_font_t *const F[] = { &lv_font_montserrat_10, &lv_font_montserrat_12, &lv_font_montserrat_20, &lv_font_montserrat_48, &lv_font_unscii_8 };
        lv_draw_label_dsc_t d;
        lv_draw_label_dsc_init(&d);
        d.font = F[rnd(5)];
        d.color.full = (uint16_t)rnd(65536);
        d.opa = opa;
        lv_point_t p = { (lv_coord_t)((int)rnd(TW + 30) - 20), (lv_coord_t)((int)rnd(TH * 4 + 40) - 40) };
        uint32_t c = 32 + rnd(95);
        a->draw_letter(a, &d, &p, c);
        b->draw_letter(b, &d, &p, c);
    } else {
        lv_draw_rect_dsc_t d;
        lv_draw_rect_dsc_init(&d);
        d.bg_color.full = (uint16_t)rnd(65536);
        d.bg_opa = opa;
        d.radius = (lv_coord_t)(rnd(4) == 0 ? LV_RADIUS_CIRCLE : rnd(14));
        if(rnd(3) == 0) { d.border_width = (lv_coord_t)rnd(4); d.border_opa = rnd(2) ? 255 : (lv_opa_t)rnd(256); d.border_color.full = (uint16_t)rnd(65536); d.border_side = (lv_border_side_t)rnd(16); }
        lv_area_t r;
        lv_coord_t rx = (lv_coord_t)((int)rnd(TW + 20) - 20), ry = (lv_coord_t)((int)rnd(TH * 4 + 10) - 10);
        lv_area_set(&r, rx, ry, (lv_coord_t)(rx + rnd(TW + 20)), (lv_coord_t)(ry + rnd(TH * 4 + 10)));
        lv_draw_mask_radius_param_t mp;               /* now and then inside another mask */
        int16_t id = LV_MASK_ID_INV;
        if(rnd(8) == 0) { lv_draw_mask_radius_init(&mp, &a->buf_area[0], 9, false); id = lv_draw_mask_add(&mp, NULL); }
        a->draw_rect(a, &d, &r);
        b->draw_rect(b, &d, &r);
        if(id != LV_MASK_ID_INV) { lv_draw_mask_free_param(&mp); lv_draw_mask_remove_id(id); }
    }
    return memcmp(t->ref, t->got, TW * TH * 4 * 2) == 0;
}

static bool open_bench(bench_t *t, bool src_psram)
{
    memset(t, 0, sizeof *t);
    t->ref = mem(TW * TH * 4 * 2, false);
    t->got = mem(TW * TH * 4 * 2, false);
    t->src = mem(MW * TH * 2 + 32, src_psram);
    t->mask = mem(MW * TH + 32, src_psram);
    return t->ref && t->got && t->src && t->mask;
}
static void close_bench(bench_t *t) { free(t->ref); free(t->got); free(t->src); free(t->mask); }

#if DEVICE
/* A second task on this core that also uses the vector registers. FreeRTOS gives
 * them to one task at a time and swaps them when the other touches them; if it
 * did not, the comparison running meanwhile would fail. */
static volatile int g_rival;           /* 1 running, 2 asked to stop, 0 gone */
static volatile uint32_t g_rival_laps;
static void rival(void *arg)
{
    uint16_t px[64] __attribute__((aligned(16)));
    (void)arg;
    for(uint32_t i = 0; g_rival == 1; i++) {
        lz_pix_fill(px, 64, 64, 1, (uint16_t)(i * 7919u));
        lz_pix_fill_opa(px, 64, 64, 1, (uint16_t)i, 100);
        lz_pix_swap(px, 64);
        g_rival_laps = i;
    }
    g_rival = 0;
    vTaskDelete(NULL);
}
#endif

int lz_pix_selftest(int rounds, lz_pix_out_t out)
{
    char b[128];
    bench_t t;
    int bad_all = 0;
    if(!open_bench(&t, true)) { close_bench(&t); out("pix test: not enough memory"); return 1; }
    lv_disp_t *was = _lv_refr_get_disp_refreshing();
    _lv_refr_set_disp_refreshing(lv_disp_get_default());
    const lz_pix_mode_t mode = lz_pix_mode();
    enum { SHARED = LZ_PIX_VECTOR + 1 };              /* vector, against a rival task */
    for(int m = LZ_PIX_C; m <= (DEVICE ? SHARED : LZ_PIX_C); m++) {
        const char *const who = m == LZ_PIX_C ? "C" : m == LZ_PIX_VECTOR ? "vector" : "shared";
        lz_pix_set_mode(m == LZ_PIX_C ? LZ_PIX_C : LZ_PIX_VECTOR);
#if DEVICE
        if(m == SHARED) {
            g_rival = 1;
            g_rival_laps = 0;
            if(xTaskCreatePinnedToCore(rival, "pixrival", 3072, NULL, uxTaskPriorityGet(NULL), NULL, xPortGetCoreID()) != pdPASS) {
                g_rival = 0;
                out("pix test: no memory for the second task, sharing not checked");
                bad_all++;
                break;
            }
        }
#endif
        g_rng = 1;
        for(int op = 0; op < T_N; op++) {
            int n = 0, bad = 0;
            char first[64] = "";
            /* every width with every alignment of the destination, then random */
            for(int i = 0; i < 97 * 8 + rounds; i++) {
                const bool sweep = i < 97 * 8;
                int w = sweep ? i / 8 + 1 : 1 + (int)rnd(97), x = sweep ? i % 8 : (int)rnd((uint32_t)(TW - w + 1));
                int h = op == T_SWAP || sweep ? 1 : 1 + (int)rnd(TH), y = (int)rnd((uint32_t)(TH - h + 1));
                int sx = (int)rnd(17), mx = (int)rnd(17);
                uint8_t opa = rnd(4) == 0 ? (uint8_t)(248 + rnd(8)) : (uint8_t)rnd(256);
                uint16_t color = rnd(6) == 0 ? (uint16_t)(rnd(2) * 0xFFFFu) : (uint16_t)rnd(65536);
                random_px(t.ref, TW * TH);
                random_px(t.src, MW * TH);
                random_mask(t.mask, MW * TH);
                n++;
                if(!same(&t, op, x, y, w, h, sx, mx, color, opa) && !bad++)
                    snprintf(first, sizeof first, "  first: x%d w%d h%d sx%d mx%d opa%d", x, w, h, sx, mx, opa);
            }
            if(op == T_FILL_OPA || op == T_BLEND) {       /* every opacity with every channel value */
                for(int o = 0; o < 256; o++) for(int k = 0; k < 4; k++) {
                    for(int i = 0; i < TW * TH; i++) t.ref[i] = (uint16_t)((i & 31) << 11 | (i & 63) << 5 | (i * 7 & 31));
                    for(int i = 0; i < MW * TH; i++) t.src[i] = (uint16_t)rnd(65536);
                    n++;
                    if(!same(&t, op, 0, 0, 64, 1, k, 0, (uint16_t)rnd(65536), (uint8_t)o) && !bad++)
                        snprintf(first, sizeof first, "  first: opacity %d", o);
                }
            }
            snprintf(b, sizeof b, "pix test %-6s %-10s %5d cases, %d differ%s", who, T_NAME[op], n, bad, first);
            out(b);
            bad_all += bad;
        }
        for(int s = 0; s < 2; s++) {
            int bad = 0;
            for(int i = 0; i < rounds * 2; i++) if(!same_shape(&t, s != 0)) bad++;
            snprintf(b, sizeof b, "pix test %-6s %-10s %5d cases, %d differ", who, s ? "letters" : "rectangles", rounds * 2, bad);
            out(b);
            bad_all += bad;
        }
#if DEVICE
        if(m == SHARED) {
            if(g_rival) g_rival = 2;
            while(g_rival) vTaskDelay(1);
            snprintf(b, sizeof b, "pix test shared: the other task ran %u laps meanwhile", (unsigned)g_rival_laps);
            out(b);
            if(!g_rival_laps) bad_all++;
        }
#endif
    }
    lz_pix_set_mode(mode);
    _lv_refr_set_disp_refreshing(was);
    close_bench(&t);
    out(bad_all ? "pix test: FAIL" : "pix test: PASS, every pixel as LVGL draws it");
    return bad_all;
}

/* ---------------- timing ---------------- */

#define BW 320
#define BH 16

typedef struct { uint16_t *dst, *src; uint8_t *mask; canvas_t cv; lv_draw_sw_ctx_t *hook; } speed_t;

enum { S_FILL, S_FILL_OPA, S_EVEN, S_UNEVEN, S_COPY, S_COPY_ODD, S_COPY_RAM, S_BLEND, S_IMG_MASK, S_RECT, S_TEXT, S_TEXT_OPA, S_SWAP, S_N };
static const char *const S_NAME[S_N] = {
    "fill", "fill, opacity 60%", "mask, long run", "mask, shadow", "image from PSRAM", "same, shifted 1 px",
    "image from RAM", "image, opacity 60%", "image, rounded", "rounded panel", "letters 12 px", "same, opacity 60%", "byte swap" };

/* one run; returns cycles, *px = pixels covered */
static uint32_t run(speed_t *s, int what, int y, uint32_t *px)
{
    lv_draw_ctx_t *ctx = &s->cv.sw.base_draw;
    lv_area_t at = s->cv.buf;
    lv_draw_sw_blend_dsc_t d;
    memset(&d, 0, sizeof d);
    d.blend_area = &at;
    d.mask_area = &at;
    d.color.full = 0x3A9F;
    d.opa = 255;
    d.mask_res = LV_DRAW_MASK_RES_CHANGED;
    *px = BW * BH;
    if(what == S_FILL_OPA || what == S_BLEND) d.opa = 153;
    if(what == S_EVEN || what == S_UNEVEN || what == S_IMG_MASK) {
        for(int r = 0; r < BH; r++) for(int x = 0; x < BW; x++)
            s->mask[r * BW + x] = (uint8_t)(what == S_EVEN ? 153 : what == S_UNEVEN ? (x * 5 + r * 9) & 255 :
                                            x < 4 || x >= BW - 4 ? 0 : x < 8 || x >= BW - 8 ? 90 + x % 8 : 255);
        d.mask_buf = s->mask;
    }
    if(what == S_COPY || what == S_COPY_ODD || what == S_COPY_RAM || what == S_BLEND || what == S_IMG_MASK) {
        d.src_buf = (const lv_color_t *)(what == S_COPY_RAM ? s->dst + BW * BH : s->src + BW * y + (what == S_COPY_ODD));
    }
    uint32_t t0 = cyc();
    if(what == S_SWAP) {
        if(lz_pix_mode() == LZ_PIX_LVGL) {            /* the loop flush_cb had */
            typedef uint32_t __attribute__((may_alias)) u32a;
            u32a *p = (u32a *)s->dst;
            for(uint32_t i = BW * BH / 2; i; i--, p++) { uint32_t v = *p; *p = ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu); }
        }
        else lz_pix_swap(s->dst, BW * BH);
    }
    else if(what == S_RECT) {
        lv_draw_rect_dsc_t r;
        lv_draw_rect_dsc_init(&r);
        r.radius = 8; r.bg_opa = 153; r.bg_color.full = 0x3A9F;
        lv_area_set(&at, 5, 0, BW - 6, BH - 1);
        t0 = cyc();
        ctx->draw_rect(ctx, &r, &at);
        *px = (BW - 10) * BH;
    }
    else if(what == S_TEXT || what == S_TEXT_OPA) {
        static const char TXT[] = "Quick brown fox jumps over the lazy";
        lv_draw_label_dsc_t l;
        lv_draw_label_dsc_init(&l);
        l.font = &lv_font_montserrat_12; l.color.full = 0xFFFF; l.opa = what == S_TEXT ? 255 : 153;
        t0 = cyc();
        for(int i = 0; TXT[i]; i++) { lv_point_t p = { (lv_coord_t)(i * 9), 0 }; ctx->draw_letter(ctx, &l, &p, (uint8_t)TXT[i]); }
        *px = sizeof TXT - 1;                         /* per letter */
    }
    else s->hook->blend(ctx, &d);
    return cyc() - t0;
}

void lz_pix_bench(lz_pix_out_t out)
{
    char b[128];
    speed_t s;
    memset(&s, 0, sizeof s);
    s.hook = (lv_draw_sw_ctx_t *)lv_disp_get_default()->driver->draw_ctx;
    s.dst = mem(BW * BH * 2 * 2, false);
    s.mask = mem(BW * BH, true);                      /* where LVGL's masks are */
    s.src = mem(BW * 241 * 2, true);
    if(!s.dst || !s.mask || !s.src) { free(s.dst); free(s.mask); free(s.src); out("pix bench: not enough memory"); return; }
    lv_disp_t *was = _lv_refr_get_disp_refreshing();
    _lv_refr_set_disp_refreshing(lv_disp_get_default());
    canvas(&s.cv, s.dst, BW, BH);
    s.cv.sw.base_draw.draw_rect = s.hook->base_draw.draw_rect;
    s.cv.sw.base_draw.draw_letter = s.hook->base_draw.draw_letter;
    s.cv.sw.blend = s.hook->blend;
    g_rng = 1;
    for(int i = 0; i < BW * 241; i++) s.src[i] = (uint16_t)rnd(65536);
    const lz_pix_mode_t mode = lz_pix_mode();
    out("cycles per pixel       LVGL       C  vector");
    for(int what = 0; what < S_N; what++) {
        double best[3] = { 1e9, 1e9, 1e9 };
        for(int m = 0; m < 3; m++) {
            lz_pix_set_mode((lz_pix_mode_t)m);
            /* 15 bands of a full-screen image: more than the cache holds, so the
             * source is always read from PSRAM; the fastest band had no interrupt */
            for(int rep = 0; rep < 15; rep++) {
                uint32_t px;
                for(int i = 0; i < BW * BH; i++) s.dst[i] = (uint16_t)(i * 40503u);
                double c = (double)run(&s, what, rep * BH, &px) / px;
                if(c < best[m]) best[m] = c;
            }
        }
        snprintf(b, sizeof b, "%-19s %7.2f %7.2f %7.2f%s", S_NAME[what], best[0], best[1], best[2],
                 what == S_TEXT || what == S_TEXT_OPA ? "  per letter" : "");
        out(b);
    }
    lz_pix_set_mode(mode);
#if DEVICE
    snprintf(b, sizeof b, "at %u MHz a full frame (76800 px) takes %.2f ms per cycle/px",
             (unsigned)ets_get_cpu_frequency(), 76.8 / ets_get_cpu_frequency());
    out(b);
#endif
    _lv_refr_set_disp_refreshing(was);
    free(s.dst); free(s.mask); free(s.src);
}
