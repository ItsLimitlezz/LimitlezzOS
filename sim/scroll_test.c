/**
 * Scroll compositor tests (src/ui/scroller.c), part of `program --selftest`;
 * `--scrolltest` runs only these.
 *
 * Every list is scrolled twice through the same positions, by hand and by
 * trackball: LVGL draws the first run, the compositor the second. Frames in
 * motion may differ by rounding (the differences are printed), the picture once
 * the list rests may not differ at all.
 */
#include "lvgl.h"
#include "ui/ui.h"
#include "ui/ui_debug.h"
#include "ui/scroller.h"
#include "ui/lq/lq.h"
#include <SDL.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NPX (LZ_W * LZ_H)

void focus_seed(void);
const char *focus_case_open(int c, int look);
void focus_case_close(int c);
void focus_case_key(char k);

static const lv_color_t *g_fb;
extern uint64_t sim_clock_us;             /* main_sim.c: only moves here, so every run is the same */
extern bool sim_wire_free, sim_sender;
void sim_clock_set(bool own);
static void wait_ms(int ms) { sim_clock_us += (uint64_t)ms * 1000; }

/* pixels to scroll by; k = the next letter of KEYS */
enum { k = 9999 };
static const int STEPS[] = { 6, 6, 6, 7, 13, 1, 25, -3, 60, 60, -40, k, k, k, k, k, k, 90, 90, -6, -6, -120, k, k, 500, -500, 11, k, k, k, 31, 31, 31, -77 };
static const char KEYS[] = "dddddduuudd";
#define NSTEPS (int)(sizeof STEPS / sizeof STEPS[0])

static bool step(int i, int *key)
{
    lv_obj_t *b = lz_nav_scroll();
    if(STEPS[i] == k) { focus_case_key(KEYS[(*key)++]); return true; }
    int room = STEPS[i] > 0 ? lv_obj_get_scroll_bottom(b) : lv_obj_get_scroll_top(b), by = abs(STEPS[i]);
    if(by > room) by = room;
    if(by > 0) lv_obj_scroll_by(b, 0, STEPS[i] > 0 ? -by : by, LV_ANIM_OFF);
    return false;
}

static void draw_lvgl(void)
{
    lv_timer_handler(); lv_timer_handler();
    lv_obj_invalidate(lv_scr_act());
    lv_refr_now(NULL);
}

static void turn(void)
{
    lv_timer_ready(lv_disp_get_default()->refr_timer);
    lv_timer_handler();
    lz_sc_run();
}

typedef struct { long px; int max; int x1, y1, x2, y2; } diff_t;

static diff_t diff(const lv_color_t *a, const lv_color_t *b)
{
    diff_t d = { 0, 0, LZ_W, LZ_H, -1, -1 };
    for(int i = 0; i < NPX; i++) {
        if(a[i].full == b[i].full) continue;
        int x = i % LZ_W, y = i / LZ_W;
        d.px++;
        if(x < d.x1) d.x1 = x;
        if(x > d.x2) d.x2 = x;
        if(y < d.y1) d.y1 = y;
        if(y > d.y2) d.y2 = y;
        int m = abs(a[i].ch.red - b[i].ch.red) * 8, g = abs(a[i].ch.green - b[i].ch.green) * 4, bl = abs(a[i].ch.blue - b[i].ch.blue) * 8;
        if(g > m) m = g;
        if(bl > m) m = bl;
        if(m > d.max) d.max = m;
    }
    return d;
}

/* What the eye would see as a jump when LVGL's picture takes over: single pixels
 * that round the other way are invisible, an area that gets lighter or darker is
 * not. So: the largest average change of an 8 x 8 block, in 1/255. */
static double block_jump(const lv_color_t *a, const lv_color_t *b, int *bx, int *by)
{
    double top = 0;
    for(int y = 0; y < LZ_H; y += 8) for(int x = 0; x < LZ_W; x += 8) {
        int s[3] = { 0 };
        for(int i = 0; i < 64; i++) {
            const lv_color_t p = a[(y + i / 8) * LZ_W + x + i % 8], q = b[(y + i / 8) * LZ_W + x + i % 8];
            s[0] += (p.ch.red - q.ch.red) * 8; s[1] += (p.ch.green - q.ch.green) * 4; s[2] += (p.ch.blue - q.ch.blue) * 8;
        }
        double l = fabs(0.299 * s[0] + 0.587 * s[1] + 0.114 * s[2]) / 64;      /* brightness */
        if(l > top) { top = l; *bx = x; *by = y; }
    }
    return top;
}

static void save(const char *dir, const char *name, int look, int i, const char *what, const lv_color_t *px)
{
    char p[300];
    snprintf(p, sizeof p, "%s/%s-%d-%02d-%s.bmp", dir, name, look, i, what);
    SDL_Surface *s = SDL_CreateRGBSurfaceWithFormatFrom((void *)px, LZ_W, LZ_H, 16, LZ_W * 2, SDL_PIXELFORMAT_RGB565);
    SDL_SaveBMP(s, p);
    SDL_FreeSurface(s);
}

static void rest(void)
{
    for(int i = 0; i < 100 && lz_sc_moving(); i++) { wait_ms(5); turn(); }
    turn();
}

/* A row that changes while the list moves, on the screen or beside it, must not
 * come back from the cache with its old look. */
static int changed_rows(const char *name)
{
    static lv_color_t px[NPX];
    lv_obj_t *b = lz_nav_scroll(), *o = b;
    if(!b) return 0;
    lv_obj_scroll_to_y(b, 0, LV_ANIM_OFF);
    turn(); rest();
    for(int i = 0; i < 40; i++) lz_sc_run();                  /* everything near is cached */
    while(lv_obj_get_child_cnt(o)) o = lv_obj_get_child(o, lv_obj_get_child_cnt(o) > 1 ? 1 : 0);
    lv_obj_scroll_by(b, 0, -6, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(o, lv_color_hex(0xFF0000), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    turn();
    memcpy(px, g_fb, sizeof px);
    lv_obj_scroll_by(b, 0, -6, LV_ANIM_OFF);
    turn();
    lv_obj_scroll_by(b, 0, 6, LV_ANIM_OFF);
    turn();
    diff_t d = diff(px, g_fb);
    int bad = 0;
    if(d.max > 40) { bad++; printf("  %s: a changed row comes back old, %ld px by %d, %d,%d..%d,%d\n", name, d.px, d.max, d.x1, d.y1, d.x2, d.y2); }
    rest();
    d = diff(px, g_fb);
    if(d.max > 40) { bad++; printf("  %s: a changed row is wrong at rest, %ld px by %d, %d,%d..%d,%d\n", name, d.px, d.max, d.x1, d.y1, d.x2, d.y2); }
    return bad;
}

/* ---- the focus moves while the list has just stopped ----
 * Only the lens slides then, so only that part may be sent, and the whole
 * screen must still be right at every step on the way. */
extern unsigned long sim_flushed_px(void);
static int lens_steps(const char *name)
{
    static lv_color_t px[NPX];
    lv_obj_t *b = lz_nav_scroll();
    int bad = 0, small = 0;
    unsigned long most = 0;
    lq_lens_set_animate(true);
    focus_case_key('d'); focus_case_key('d');
    for(int stop = 1; stop <= 9; stop++) {
        turn(); rest();
        lv_obj_scroll_by(b, 0, stop & 1 ? -4 : 4, LV_ANIM_OFF);
        wait_ms(20); turn();
        int y = lv_obj_get_scroll_y(b);
        focus_case_key(stop & 1 ? 'd' : 'u');
        for(int i = 0; i < stop; i++) {
            unsigned f = lz_sc_frames();
            unsigned long p = sim_flushed_px();
            wait_ms(16);
            sim_wire_free = i == stop - 1;       /* the redraw below must find the lens at the same place */
            lv_anim_refr_now();
            turn();
            sim_wire_free = false;
            p = sim_flushed_px() - p;
            if(i && lv_obj_get_scroll_y(b) == y && lz_sc_frames() != f) { small++; if(p > most) most = p; }
        }
        if(lv_obj_get_scroll_y(b) != y) continue;            /* the list glides there: not this case */
        memcpy(px, g_fb, sizeof px);
        lv_obj_invalidate(lv_scr_act());
        lv_refr_now(NULL);
        diff_t d = diff(g_fb, px);
        if(d.max > 40) { bad++; printf("  %s: lens step %d differs by %d in %ld px, %d,%d..%d,%d\n", name, stop, d.max, d.px, d.x1, d.y1, d.x2, d.y2); }
        rest();
    }
    lq_lens_set_animate(false);
    printf("info: scroll: %s, %d frames of a sliding lens sent at most %lu px each\n", name, small, most);
    return bad + (!small || most > NPX / 2);
}

/* ---- a flick at the T-Deck's pace ----
 * The loop of main_tdeck.cpp on the test's clock: LVGL's timers, the frame (the
 * clock runs while it waits for the wire), `other` us for the rest, and the
 * pause. Every frame must show the list at a new place, and at one speed. The
 * finger is read in the turn that draws, or the move is shown a turn late; with
 * the display in step, that may take two frames to settle. */
static lv_indev_t *g_finger;
static int  g_finger_y;
static bool g_finger_down;
static void finger_cb(lv_indev_drv_t *d, lv_indev_data_t *data)
{
    (void)d;
    data->point.x = LZ_W / 2;
    data->point.y = (lv_coord_t)g_finger_y;
    data->state = g_finger_down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    lz_glide_step(g_finger, g_finger_down, lv_tick_get());
}
static void loop_once(int other)
{
    lv_timer_handler();
    lz_sc_run();
    sim_clock_us += (uint64_t)other;
    uint32_t left = 16;
    for(lv_timer_t *t = lv_timer_get_next(NULL); t; t = lv_timer_get_next(t)) {
        uint32_t ran = lv_tick_elaps(t->last_run), l = ran >= t->period ? 0 : t->period - ran;
        if(!t->paused && l < left) left = l;
    }
    if(left) sim_clock_us = (sim_clock_us / 1000 + 1) * 1000;
}
static int flick(const char *name, int other)
{
    static lv_indev_drv_t drv;
    if(!g_finger) {
        lv_indev_drv_init(&drv);
        drv.type = LV_INDEV_TYPE_POINTER;
        drv.read_cb = finger_cb;
        drv.scroll_throw = 1;
        g_finger = lv_indev_drv_register(&drv);
        lv_timer_set_period(drv.read_timer, 16);
    }
    lv_obj_t *b = lz_nav_scroll();
    lv_obj_scroll_to_y(b, 0, LV_ANIM_OFF);
    for(int i = 0; i < 60; i++) loop_once(other);
    g_finger_y = 200;
    g_finger_down = true;
    for(uint64_t t0 = sim_clock_us; sim_clock_us - t0 < 120000; ) { g_finger_y = 200 - (int)((sim_clock_us - t0) / 1000); loop_once(other); }
    g_finger_down = false;
    loop_once(other);
    unsigned f0 = lz_sc_frames(), stale = 0, late = 0;
    int moves = 0, y = lv_obj_get_scroll_y(b), turn_y = y;
    uint64_t t0 = sim_clock_us;
    while(lv_indev_get_scroll_obj(g_finger)) {
        unsigned f = lz_sc_frames();
        loop_once(other);
        int now = lv_obj_get_scroll_y(b);
        bool moved = now != turn_y;
        turn_y = now;
        if(lz_sc_frames() == f) continue;
        if(!moved) late++;
        if(now != y) moves++;
        else stale++;
        y = now;
    }
    double s = (double)(sim_clock_us - t0) / 1e6, frames = lz_sc_frames() - f0;
    printf("info: scroll: flick on %s, %s, with %.1f ms beside the frame: %.1f frames/s, %.1f moves/s, %u frames without a move, %u a turn late\n",
           name, sim_sender ? "in step" : "send old", other / 1000.0, frames / s, moves / s, stale, late);
    for(int i = 0; i < 200; i++) loop_once(other);
    return stale > 1 || late > 2 || moves + 2 < frames;
}

int scroll_selftest(const lv_color_t *fb, bool prepared)
{
    static const char *const LOOKS[3] = { "Glass", "Solid", "Outdoor" };
    const char *dir = getenv("LZ_SCROLL_SHOTS");          /* save the worst frames here */
    lv_color_t *ref = malloc((size_t)(NSTEPS + 1) * NPX * sizeof *ref), *snap = malloc(NPX * sizeof *snap);
    int fails = 0;
    FILE *all_px = getenv("LZ_SCROLL_DUMP") ? fopen(getenv("LZ_SCROLL_DUMP"), "wb") : NULL;      /* every picture in motion */
    g_fb = fb;
    setvbuf(stdout, NULL, _IOLBF, 0);
    if(!prepared) { lz_note_activity(); focus_seed(); }

    sim_clock_set(true);
    for(int look = 0; look < 3; look++) {
        long all = 0, frames = 0;
        int worst = 0, lists = 0;
        double jump = 0;
        for(int c = 0; ; c++) {
            lz_sc_enable(false);
            const char *name = focus_case_open(c, look);
            if(!name) break;
            lv_obj_t *b = lz_nav_scroll();
            if(!b || lv_obj_get_scroll_bottom(b) < 40) { focus_case_close(c); continue; }
            lists++;
            int ys[NSTEPS], key = 0, bad = 0;
            for(int i = 0; i < NSTEPS; i++) {
                step(i, &key);
                draw_lvgl();
                ys[i] = lv_obj_get_scroll_y(lz_nav_scroll());
                memcpy(ref + (size_t)i * NPX, g_fb, NPX * sizeof *ref);
            }
            focus_case_close(c);

            lz_sc_enable(true);
            focus_case_open(c, look);
            draw_lvgl();
            for(int i = 0; i < 80 && c % 2; i++) lz_sc_run();        /* every other list starts with a cold cache */
            diff_t top = { 0 };
            int top_i = 0;
            long sum = 0;
            uint32_t pic = 2166136261u;                /* of all pictures in motion: LZ_SCROLL_SUMS */
            key = 0;
            for(int i = 0; i < NSTEPS; i++) {
                unsigned f = lz_sc_frames(), rb = lz_rebuild_count();
                int y0 = lv_obj_get_scroll_y(lz_nav_scroll());
                bool glide = step(i, &key);
                turn();
                if(abs(STEPS[i]) > 100) turn();            /* a far jump: the focused row, and with it the lens, exists one frame later */
                for(int n = 0; n < 12 && glide; n++) { wait_ms(10); turn(); }
                int y = lv_obj_get_scroll_y(lz_nav_scroll());
                if(y != ys[i]) { if(!bad++) printf("  %s: step %d is at %d, not %d\n", name, i, y, ys[i]); break; }
                if(y != y0 && lz_sc_frames() == f && lz_rebuild_count() == rb) { if(!bad++) printf("  %s: step %d was not composed\n", name, i); }
                diff_t d = diff(ref + (size_t)i * NPX, g_fb);
                sum += d.px;
                if(all_px) fwrite(g_fb, sizeof *g_fb, NPX, all_px);
                for(int n = 0; n < NPX; n++) pic = (pic ^ g_fb[n].full) * 16777619u;
                int bx = 0, by = 0;
                double j = block_jump(ref + (size_t)i * NPX, g_fb, &bx, &by);
                if(j > jump) { jump = j; if(getenv("LZ_SCROLL_JUMPS")) printf("  jump %.2f at %d,%d: %s step %d\n", j, bx, by, name, i); }
                frames++;
                if(d.max > top.max || (d.max == top.max && d.px > top.px)) { top = d; top_i = i; memcpy(snap, g_fb, NPX * sizeof *snap); }
            }
            all += sum;
            if(getenv("LZ_SCROLL_SUMS")) printf("sum: %s, %s: %08x\n", LOOKS[look], name, (unsigned)pic);
            if(top.max > worst) worst = top.max;
            int limit = look ? 24 : 40;       /* rounding: 3 and 5 steps of 5-bit colour, at soft edges */
            if(top.max > limit) {
                bad++;
                printf("  %s: step %d (scroll %d) differs by %d in %ld px, %d,%d..%d,%d\n", name, top_i, ys[top_i], top.max, top.px, top.x1, top.y1, top.x2, top.y2);
            }
            if(dir && top.px) { save(dir, name, look, top_i, "lvgl", ref + (size_t)top_i * NPX); save(dir, name, look, top_i, "new", snap); }

            rest();
            diff_t d = diff(ref + (size_t)(NSTEPS - 1) * NPX, g_fb);
            if(lz_sc_moving() || d.px) { bad++; printf("  %s: at rest %ld px differ by up to %d, %d,%d..%d,%d\n", name, d.px, d.max, d.x1, d.y1, d.x2, d.y2); }
            bad += changed_rows(name);
            focus_case_close(c);
            if(bad) { fails++; printf("FAIL: scroll: %s, %s\n", LOOKS[look], name); }
        }
        if(jump > 6.5) { fails++; printf("FAIL: scroll: %s, visible jump when the list comes to rest\n", LOOKS[look]); }
        printf("info: scroll: %s, at rest no 8x8 block changes its brightness by more than %.2f of 255\n", LOOKS[look], jump);
        printf("%s: scroll: %s, %d lists, %ld frames: %.2f%% of the pixels differ from LVGL, by at most %d of 255\n", fails ? "info" : "ok  ",
               LOOKS[look], lists, frames, frames ? 100.0 * (double)all / (double)frames / NPX : 0.0, worst);
    }
    lz_sc_enable(true);
    for(int c = 0; ; c++) {
        const char *name = focus_case_open(c, 0);
        if(!name) break;
        if(!strcmp(name, "Meshtastic nodes")) for(int old = 0; old < 2; old++) {
            sim_sender = !old;
            for(int o = 500; o <= 9500; o += 1500) if(flick(name, o)) { fails++; printf("FAIL: scroll: the glide after a flick stands still or comes late in some frames\n"); }
            sim_sender = true;
        }
        if(!strcmp(name, "Settings") || !strcmp(name, "Messages, direct") || !strcmp(name, "App Store"))
            if(lens_steps(name)) { fails++; printf("FAIL: scroll: lens on %s\n", name); }
        focus_case_close(c);
    }
    if(all_px) fclose(all_px);
    sim_clock_set(false);
    free(ref); free(snap);
    printf(fails ? "\nSCROLL SELFTEST: %d FAILURE(S)\n" : "\nSCROLL SELFTEST: all passed\n", fails);
    return fails;
}
