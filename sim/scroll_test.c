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
    for(int i = 0; i < 100 && lz_sc_moving(); i++) { SDL_Delay(5); turn(); }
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

int scroll_selftest(const lv_color_t *fb, bool prepared)
{
    static const char *const LOOKS[3] = { "Glass", "Solid", "Outdoor" };
    const char *dir = getenv("LZ_SCROLL_SHOTS");          /* save the worst frames here */
    lv_color_t *ref = malloc((size_t)(NSTEPS + 1) * NPX * sizeof *ref), *snap = malloc(NPX * sizeof *snap);
    int fails = 0;
    g_fb = fb;
    setvbuf(stdout, NULL, _IOLBF, 0);
    if(!prepared) { lz_note_activity(); focus_seed(); }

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
            key = 0;
            for(int i = 0; i < NSTEPS; i++) {
                unsigned f = lz_sc_frames(), rb = lz_rebuild_count();
                int y0 = lv_obj_get_scroll_y(lz_nav_scroll());
                bool glide = step(i, &key);
                turn();
                if(abs(STEPS[i]) > 100) turn();            /* a far jump: the focused row, and with it the lens, exists one frame later */
                for(int n = 0; n < 12 && glide; n++) { SDL_Delay(10); turn(); }
                int y = lv_obj_get_scroll_y(lz_nav_scroll());
                if(y != ys[i]) { if(!bad++) printf("  %s: step %d is at %d, not %d\n", name, i, y, ys[i]); break; }
                if(y != y0 && lz_sc_frames() == f && lz_rebuild_count() == rb) { if(!bad++) printf("  %s: step %d was not composed\n", name, i); }
                diff_t d = diff(ref + (size_t)i * NPX, g_fb);
                sum += d.px;
                int bx = 0, by = 0;
                double j = block_jump(ref + (size_t)i * NPX, g_fb, &bx, &by);
                if(j > jump) { jump = j; if(getenv("LZ_SCROLL_JUMPS")) printf("  jump %.2f at %d,%d: %s step %d\n", j, bx, by, name, i); }
                frames++;
                if(d.max > top.max || (d.max == top.max && d.px > top.px)) { top = d; top_i = i; memcpy(snap, g_fb, NPX * sizeof *snap); }
            }
            all += sum;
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
    free(ref); free(snap);
    printf(fails ? "\nSCROLL SELFTEST: %d FAILURE(S)\n" : "\nSCROLL SELFTEST: all passed\n", fails);
    return fails;
}
