#include "lz_perf.h"
#include "lvgl.h"
#include "src/draw/sw/lv_draw_sw.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(LZ_TARGET_TDECK) && defined(__XTENSA__)
#define DEVICE 1
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp32s3/rom/ets_sys.h"
#include "soc/extmem_reg.h"
static uint32_t us_now(void) { return (uint32_t)esp_timer_get_time(); }
static uint32_t mhz(void) { return ets_get_cpu_frequency(); }
static void *big_alloc(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM); }
#else
#define DEVICE 0
#include <time.h>
static uint32_t us_now(void) { return (uint32_t)((uint64_t)clock() * 1000000u / CLOCKS_PER_SEC); }
#if LZ_PROF
static uint32_t mhz(void) { return 1000; }
uint32_t lz_prof_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint32_t)(t.tv_sec * 1000000000ull + t.tv_nsec); }
#endif
static void *big_alloc(size_t n) { return malloc(n); }
#endif

/* ---------------- cache misses ----------------
 * The chip counts them for both cores together: measure with Wi-Fi off. */

/* one 32-byte line: flash QIO 80 MHz, PSRAM octal 80 MHz (calculated, us) */
#define FLASH_LINE_US 1.05
#define PSRAM_LINE_US 0.45

typedef struct { uint32_t code, flash, psram; } miss_t;

/* The chip tells flash data from PSRAM data by address, and that range is empty
 * after a reset: flash data then counts as 0. Set it to the constants (fonts,
 * tables, strings). PSRAM is mapped behind them, so it stays outside. */
static void miss_setup(void)
{
#if DEVICE
    extern const char _rodata_reserved_start, _rodata_reserved_end;      /* the core's linker script */
    REG_WRITE(EXTMEM_DBUS_TO_FLASH_START_VADDR_REG, (uint32_t)&_rodata_reserved_start);
    REG_WRITE(EXTMEM_DBUS_TO_FLASH_END_VADDR_REG, (uint32_t)&_rodata_reserved_end);
#endif
}
static const char *flash_txt(char *b, size_t n, double v)
{
    if(v > 0) snprintf(b, n, "%.0f", v);
    else snprintf(b, n, "n/a");                       /* drawing always reads some: it is not counting */
    return b;
}

static inline miss_t miss_now(void)
{
    miss_t m = { 0, 0, 0 };
#if DEVICE
    m.code = REG_READ(EXTMEM_IBUS_ACS_MISS_CNT_REG);
    m.flash = REG_READ(EXTMEM_DBUS_ACS_FLASH_MISS_CNT_REG);
    m.psram = REG_READ(EXTMEM_DBUS_ACS_SPIRAM_MISS_CNT_REG);
#endif
    return m;
}
uint32_t lz_perf_psram_lines(void) { return miss_now().psram; }
static miss_t miss_since(miss_t a)
{
    miss_t b = miss_now();
    b.code -= a.code; b.flash -= a.flash; b.psram -= a.psram;
    return b;
}
static double miss_ms(double code, double flash, double psram)
{
    return ((code + flash) * FLASH_LINE_US + psram * PSRAM_LINE_US) / 1000.0;
}

/* ---------------- stages of a frame ---------------- */

#if LZ_PROF
lz_prof_t lz_prof;

#if DEVICE
/* LVGL functions that are stages. The linker sends calls from other source files
 * here (-Wl,--wrap in platformio.ini); the library itself stays as it is. */
#define WRAP(ret, name, stage, params, args) \
    ret __real_##name params; \
    ret __wrap_##name params; \
    IRAM_ATTR ret __wrap_##name params { LZ_STAGE(stage); ret r = __real_##name args; LZ_STAGE_END(stage); return r; }
#define WRAP_VOID(name, stage, params, args) \
    void __real_##name params; \
    void __wrap_##name params; \
    IRAM_ATTR void __wrap_##name params { LZ_STAGE(stage); __real_##name args; LZ_STAGE_END(stage); }

WRAP(lv_style_value_t, lv_obj_get_style_prop, STYLE, (const lv_obj_t *o, lv_part_t p, lv_style_prop_t s), (o, p, s))
WRAP(lv_style_value_t, _lv_obj_style_apply_color_filter, STYLE, (const lv_obj_t *o, uint32_t p, lv_style_value_t v), (o, p, v))
WRAP(lv_opa_t, lv_obj_get_style_opa_recursive, STYLE, (const lv_obj_t *o, lv_part_t p), (o, p))
WRAP(lv_draw_mask_res_t, lv_draw_mask_apply, MASKS, (lv_opa_t *m, lv_coord_t x, lv_coord_t y, lv_coord_t n), (m, x, y, n))
WRAP_VOID(lv_draw_mask_radius_init, MASKS, (lv_draw_mask_radius_param_t *m, const lv_area_t *a, lv_coord_t r, bool inv), (m, a, r, inv))
WRAP_VOID(lv_draw_label, TEXT, (lv_draw_ctx_t *c, const lv_draw_label_dsc_t *d, const lv_area_t *a, const char *t, lv_draw_label_hint_t *h), (c, d, a, t, h))
WRAP_VOID(lv_txt_get_size, TEXT, (lv_point_t *s, const char *t, const lv_font_t *f, lv_coord_t ls, lv_coord_t line, lv_coord_t w, lv_text_flag_t fl), (s, t, f, ls, line, w, fl))
WRAP_VOID(lv_draw_img, IMAGES, (lv_draw_ctx_t *c, const lv_draw_img_dsc_t *d, const lv_area_t *a, const void *src), (c, d, a, src))
WRAP_VOID(lv_obj_update_layout, LAYOUT, (const lv_obj_t *o), (o))
#endif

static struct {
    uint32_t frames, small, pauses;
    uint32_t hist[5];
    uint32_t start;                 /* cycle counter at the end of the last frame */
    uint32_t min, max;
    uint64_t total, px, cyc[LZ_P_N], calls[LZ_P_N];
    miss_t   at, refr_at, refr_now;
    uint64_t miss[3], refr_miss[3];
    uint32_t pair;                  /* cycles one marker pair costs while on */
} g;

#if DEVICE
void __real__lv_disp_refr_timer(lv_timer_t *t);
void __wrap__lv_disp_refr_timer(lv_timer_t *t);
void __wrap__lv_disp_refr_timer(lv_timer_t *t)
{
    LZ_STAGE(WALK);
    if(lz_prof.on) g.refr_at = miss_now();
    __real__lv_disp_refr_timer(t);
    LZ_STAGE_END(WALK);
}
#endif

void lz_prof_refresh(void) { if(lz_prof.on) g.refr_at = miss_now(); }

static const uint32_t HIST_US[4] = { 17000, 20000, 25000, 34000 };

static const char *const NAME[LZ_P_N] = {
    "object walk, events", "layout", "style lookups", "text lines, widths", "letters", "rectangles, corners",
    "image set-up", "masks", "pixels", "byte swap", "wait for the wire", "start of a send", "wait, last band",
    "scroll, animation", "touch", "keys", "services", "mesh, packets", "card writes", "screen rebuild",
    "screen mirror", "delay", "rest of the loop" };

static void frame_clear(void)
{
    memset(lz_prof.cyc, 0, sizeof lz_prof.cyc);
    memset(lz_prof.calls, 0, sizeof lz_prof.calls);
    if(lz_prof.on) g.at = miss_now();
}

void lz_prof_longest(char *b, int n)
{
    const uint32_t f = mhz();
    uint32_t done = 0;
    int at = 0;
    b[0] = 0;
    lz_prof_to(lz_prof.cur);                          /* bring the clock up to date */
    for(int k = 0; k < 4 && at < n; k++) {
        int top = -1;
        for(int i = 0; i < LZ_P_N; i++) if(!(done >> i & 1) && (top < 0 || lz_prof.cyc[i] > lz_prof.cyc[top])) top = i;
        const unsigned us = lz_prof.cyc[top] / f;
        if(us < 500 && k) break;
        done |= 1u << top;
        at += snprintf(b + at, (size_t)(n - at), "%s%s %u.%u", at ? "; " : "",
                       top == LZ_P_WALK && !lz_prof.on ? "drawing by LVGL" : NAME[top], us / 1000, us / 100 % 10);
    }
}

void lz_prof_frame(uint32_t px)
{
    lz_prof_to(lz_prof.cur);
    if(!lz_prof.on) { frame_clear(); return; }
    const uint32_t f = mhz();
    const uint32_t took = lz_prof.last - g.start;
    g.start = lz_prof.last;
    /* the first frame after a pause contains the pause; small redraws (the clock,
     * a cursor, a focus step) would hide the frames that matter */
    if(took / f > 100000) g.pauses++;
    else if(px < (uint32_t)LV_HOR_RES * LV_VER_RES / 4) g.small++;
    else {
        const miss_t m = miss_since(g.at), r = miss_since(g.refr_at);
        g.miss[0] += m.code; g.miss[1] += m.flash; g.miss[2] += m.psram;
        g.refr_miss[0] += r.code; g.refr_miss[1] += r.flash; g.refr_miss[2] += r.psram;
        for(int i = 0; i < LZ_P_N; i++) { g.cyc[i] += lz_prof.cyc[i]; g.calls[i] += lz_prof.calls[i]; }
        g.total += took;
        g.px += px;
        if(!g.frames || took < g.min) g.min = took;
        if(took > g.max) g.max = took;
        int h = 0;
        while(h < 4 && took / f > HIST_US[h]) h++;
        g.hist[h]++;
        g.frames++;
    }
    frame_clear();
}

static void prof_start(void)
{
    miss_setup();
    lz_prof.on = 0;
    memset(&g, 0, sizeof g);
    lz_prof.cur = LZ_P_SERVICES;                      /* the console runs in it */
    lz_prof.on = 1;
    uint32_t t = lz_prof_now();
    for(int i = 0; i < 64; i++) { LZ_STAGE(STYLE); LZ_STAGE_END(STYLE); }
    g.pair = (lz_prof_now() - t) / 64;
    g.start = lz_prof.last = lz_prof_now() - 200000u * mhz();   /* first frame: a pause */
    frame_clear();
}

void lz_perf_frame(const char *args, lz_perf_out_t out)
{
    char b[112], fl[12];
    if(!strcmp(args, "off")) { lz_prof.on = 0; out("frame timing off"); return; }
    if(!strcmp(args, "on") || !lz_prof.on) {
        prof_start();
        out("frame timing on: scroll, then `perf frame` again. Wi-Fi and mirror off for clean numbers.");
        return;
    }
    if(!g.frames) {
        snprintf(b, sizeof b, "no frames of a quarter screen or more yet (%u smaller, %u after a pause)",
                 (unsigned)g.small, (unsigned)g.pauses);
        out(b);
        return;
    }
    const double f = g.frames, ms = 1.0 / (1000.0 * mhz() * f), all = (double)g.total * ms;
    snprintf(b, sizeof b, "%u frames, %.0f px each at %u MHz: %.2f ms per frame = %.1f fps (%.1f to %.1f ms)",
             (unsigned)g.frames, (double)g.px / f, (unsigned)mhz(), all, 1000.0 / all, g.min * ms * f, g.max * ms * f);
    out(b);
    snprintf(b, sizeof b, "up to 17 ms %u, 20 ms %u, 25 ms %u, 34 ms %u, longer %u; left out: %u small, %u after a pause",
             (unsigned)g.hist[0], (unsigned)g.hist[1], (unsigned)g.hist[2], (unsigned)g.hist[3], (unsigned)g.hist[4],
             (unsigned)g.small, (unsigned)g.pauses);
    out(b);
    out("stage                    ms     %   calls");
    double refr = 0, pairs = 0;
    for(int i = 0; i < LZ_P_N; i++) {
        const double t = (double)g.cyc[i] * ms;
        if(i == LZ_P_TIMERS) {
            snprintf(b, sizeof b, "= refresh             %5.2f  %4.1f", refr, 100.0 * refr / all);
            out(b);
        }
        if(i < LZ_P_TIMERS) refr += t;
        pairs += (double)g.calls[i] / f;
        snprintf(b, sizeof b, "%-20s  %5.2f  %4.1f  %6.1f", NAME[i], t, 100.0 * t / all, (double)g.calls[i] / f);
        out(b);
    }
    out("cache misses           code  flash data  PSRAM   about ms");
    const uint64_t *m[2] = { g.refr_miss, g.miss };
    for(int i = 0; i < 2; i++) {
        double c = (double)m[i][0] / f, d = (double)m[i][1] / f, p = (double)m[i][2] / f;
        snprintf(b, sizeof b, "%-20s  %5.0f  %10s  %5.0f   %8.2f", i ? "whole frame" : "refresh", c, flash_txt(fl, sizeof fl, d), p, miss_ms(c, d, p));
        out(b);
    }
    snprintf(b, sizeof b, "the counting itself: about %.2f ms per frame", pairs * g.pair / (1000.0 * mhz()));
    out(b);
    prof_start();
}
#else
void lz_perf_frame(const char *args, lz_perf_out_t out) { (void)args; out("frame timing is not built in (LZ_PROF)"); }
#endif

/* ---------------- redraws with parts left out ---------------- */

static void no_rect(lv_draw_ctx_t *c, const lv_draw_rect_dsc_t *d, const lv_area_t *a) { (void)c; (void)d; (void)a; }
static void no_arc(lv_draw_ctx_t *c, const lv_draw_arc_dsc_t *d, const lv_point_t *p, uint16_t r, uint16_t s, uint16_t e) { (void)c; (void)d; (void)p; (void)r; (void)s; (void)e; }
static void no_img(lv_draw_ctx_t *c, const lv_draw_img_dsc_t *d, const lv_area_t *a, const uint8_t *m, lv_img_cf_t f) { (void)c; (void)d; (void)a; (void)m; (void)f; }
static void no_letter(lv_draw_ctx_t *c, const lv_draw_label_dsc_t *d, const lv_point_t *p, uint32_t l) { (void)c; (void)d; (void)p; (void)l; }
static void no_line(lv_draw_ctx_t *c, const lv_draw_line_dsc_t *d, const lv_point_t *p, const lv_point_t *q) { (void)c; (void)d; (void)p; (void)q; }
static void no_poly(lv_draw_ctx_t *c, const lv_draw_rect_dsc_t *d, const lv_point_t *p, uint16_t n) { (void)c; (void)d; (void)p; (void)n; }
static void no_blend(lv_draw_ctx_t *c, const lv_draw_sw_blend_dsc_t *d) { (void)c; (void)d; }
static void no_flush(lv_disp_drv_t *drv, const lv_area_t *a, lv_color_t *px) { (void)a; (void)px; lv_disp_flush_ready(drv); }

void lz_perf_empty(int n, lz_perf_out_t out)
{
    enum { SHAPES = 1, LETTERS = 2, PIXELS = 4, ONE_PIECE = 8 };
    static const struct { const char *name; uint8_t with; } PASS[] = {
        { "nothing drawn",          0 },
        { "same, in one piece",     ONE_PIECE },
        { "letters only",           LETTERS | PIXELS },
        { "shapes, no pixels",      SHAPES },
        { "shapes",                 SHAPES | PIXELS },
        { "everything, not sent",   SHAPES | LETTERS | PIXELS },
    };
    char b[112], fl[12];
    lv_disp_t *disp = lv_disp_get_default();
    lv_disp_drv_t *drv = disp->driver;
    lv_draw_sw_ctx_t *sw = (lv_draw_sw_ctx_t *)drv->draw_ctx;
    miss_setup();
    if(n < 1) n = 1;
    if(n > 200) n = 200;
    lv_color_t *whole = big_alloc((size_t)LV_HOR_RES * LV_VER_RES * sizeof(lv_color_t));
    lv_refr_now(disp);                                /* what is still to be drawn, the usual way */
#if LZ_PROF
    const uint8_t prof_on = lz_prof.on;
    lz_prof.on = 0;                                   /* these redraws are not frames */
#endif
    const lv_draw_sw_ctx_t sw_was = *sw;
    const lv_disp_draw_buf_t buf_was = *drv->draw_buf;
    void (*const flush)(lv_disp_drv_t *, const lv_area_t *, lv_color_t *) = drv->flush_cb;
    void (*const start)(lv_disp_drv_t *) = drv->render_start_cb;
    void (*const monitor)(lv_disp_drv_t *, uint32_t, uint32_t) = drv->monitor_cb;
    drv->flush_cb = no_flush;
    drv->render_start_cb = NULL;
    drv->monitor_cb = NULL;
    snprintf(b, sizeof b, "%d redraws each   ms   code  flash data  PSRAM misses  about ms", n);
    out(b);
    for(unsigned i = 0; i < sizeof PASS / sizeof *PASS; i++) {
        const uint8_t with = PASS[i].with;
        if((with & ONE_PIECE) && !whole) continue;
        lv_draw_ctx_t *c = &sw->base_draw;
        if(!(with & SHAPES)) {
            c->draw_rect = no_rect; c->draw_bg = no_rect; c->draw_arc = no_arc; c->draw_img_decoded = no_img;
            c->draw_line = no_line; c->draw_polygon = no_poly;
        }
        if(!(with & LETTERS)) c->draw_letter = no_letter;
        if(!(with & PIXELS)) sw->blend = no_blend;
        if(with & ONE_PIECE) lv_disp_draw_buf_init(drv->draw_buf, whole, NULL, (uint32_t)LV_HOR_RES * LV_VER_RES);
        uint32_t t0 = 0;
        miss_t m0 = { 0, 0, 0 };
        for(int k = -1; k < n; k++) {                 /* the first one fills the caches */
            if(k == 0) { m0 = miss_now(); t0 = us_now(); }
            lv_obj_invalidate(lv_disp_get_scr_act(disp));
            lv_refr_now(disp);
        }
        const double us = (double)(us_now() - t0) / n;
        const miss_t m = miss_since(m0);
        const double mc = (double)m.code / n, mf = (double)m.flash / n, mp = (double)m.psram / n;
        snprintf(b, sizeof b, "%-20s %6.2f  %5.0f  %10s  %12.0f  %8.2f", PASS[i].name, us / 1000.0, mc, flash_txt(fl, sizeof fl, mf), mp, miss_ms(mc, mf, mp));
        out(b);
        *sw = sw_was;
        *drv->draw_buf = buf_was;
    }
    drv->flush_cb = flush;
    drv->render_start_cb = start;
    drv->monitor_cb = monitor;
    free(whole);
#if LZ_PROF
    if(prof_on) prof_start();
#endif
    lv_obj_invalidate(lv_disp_get_scr_act(disp));     /* the bands were drawn over: send the screen again */
}
