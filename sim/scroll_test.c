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
extern uint32_t sim_px_ns, sim_row_us, sim_piece_us;
void sim_clock_set(bool own);
static void wait_ms(int ms) { sim_clock_us += (uint64_t)ms * 1000; }
/* LZ_SCROLL_ONLY=f: only the flicks; p pictures, l lens, d new data */
static bool part(char p) { const char *o = getenv("LZ_SCROLL_ONLY"); return !o || strchr(o, p); }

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
static void finger_init(void)
{
    static lv_indev_drv_t drv;
    if(g_finger) return;
    lv_indev_drv_init(&drv);
    drv.type = LV_INDEV_TYPE_POINTER;
    drv.read_cb = finger_cb;
    drv.scroll_throw = 1;
    g_finger = lv_indev_drv_register(&drv);
    lv_timer_set_period(drv.read_timer, 16);
}
/* What the T-Deck needs, measured there and modelled from its machine code: ns to
 * compose a pixel of a list; us to draw 8 new lines of it, for a rectangle more on
 * the wire, and for a turn of loop() beside the frame. MIN_FPS: slower is seen */
static const struct { const char *name; uint32_t px_ns; } FLICKS[] = {
    { "Meshtastic nodes", 100 }, { "Settings", 105 }, { "Chat, channel", 180 }, { "Chat, direct", 120 } };
#define ROW_US   1800
#define PIECE_US 50
#define OTHER_US 3000
#define MIN_FPS  55
/* px_ns = 0: only the wire takes time. cold: nothing is drawn yet. phase: ms, against the timers */
static int flick(const char *name, uint32_t px_ns, int other, bool cold, int phase, double *fps)
{
    finger_init();
    lv_obj_t *b = lz_nav_scroll();
    if(cold) { lz_sc_enable(false); lz_sc_enable(true); }
    lv_obj_scroll_to_y(b, 0, LV_ANIM_OFF);
    for(int i = 0; i < 60; i++) loop_once(other);
    wait_ms(phase);
    lv_area_t v;
    lv_obj_get_coords(b, &v);
    const int from = LV_MIN(v.y2, LZ_H - 1) - 70;             /* not on the input line of a chat */
    if(px_ns) { sim_px_ns = px_ns; sim_row_us = ROW_US; sim_piece_us = PIECE_US; }
    g_finger_y = from;
    g_finger_down = true;
    for(uint64_t t0 = sim_clock_us; sim_clock_us - t0 < 120000; ) { g_finger_y = from - (int)((sim_clock_us - t0) / 1000); loop_once(other); }
    g_finger_down = false;
    loop_once(other);
    unsigned f0 = lz_sc_frames(), stale = 0, late = 0;
    int moves = 0, y = lv_obj_get_scroll_y(b), turn_y = y;
    uint64_t t0 = sim_clock_us, was = t0;
    while(lv_indev_get_scroll_obj(g_finger)) {
        unsigned f = lz_sc_frames();
        loop_once(other);
        int now = lv_obj_get_scroll_y(b);
        bool moved = now != turn_y, drawn = lz_sc_frames() != f;
        turn_y = now;
        if(getenv("LZ_TURNS")) printf("  %6.1f ms +%4.1f: %d%s%s\n", (sim_clock_us - t0) / 1000.0, (sim_clock_us - was) / 1000.0, now, moved ? "" : ", no move", drawn ? "" : ", no frame");
        was = sim_clock_us;
        if(!drawn) continue;
        if(!moved) late++;
        if(now != y) moves++;
        else stale++;
        y = now;
    }
    double s = (double)(sim_clock_us - t0) / 1e6, frames = lz_sc_frames() - f0;
    sim_px_ns = sim_row_us = sim_piece_us = 0;
    for(int i = 0; i < 200; i++) loop_once(other);
    if(moves / s < *fps) *fps = moves / s;
    if(stale <= 1 && late <= 2 && moves + 2 >= frames && moves >= 5 && (!px_ns || moves / s >= MIN_FPS)) return 0;
    printf("  %s, %s, %s, %.1f ms beside the frame, phase %d: %.0f frames, %.1f/s, %.1f moves/s, %u frames without a move, %u a turn late\n", name,
           sim_sender ? "in step" : "send old", cold ? "cold" : "warm", other / 1000.0, phase, frames, frames / s, moves / s, stale, late);
    return 1;
}
static int flicks(const char *name)
{
    int bad = 0;
    for(size_t i = 0; i < sizeof FLICKS / sizeof FLICKS[0]; i++) if(!strcmp(FLICKS[i].name, name)) for(int old = 0; old < 2; old++) {
        double any = 999, real = 999;
        int n = 0;
        sim_sender = !old;
        for(int k = 0; k < 8; k++) {
            for(int o = 500; o <= 9500 && !i; o += 500, n++) bad += flick(name, 0, o, k & 1, k / 2 * 5, &any);
            bad += flick(name, FLICKS[i].px_ns, OTHER_US, k & 1, k / 2 * 5, &real);
            n++;
        }
        sim_sender = true;
        printf("%s: scroll: %d flicks on %s, %s: the list moves in every frame, at the T-Deck's speed %.1f times a second or more\n",
               bad ? "FAIL" : "ok  ", n, name, old ? "send old" : "in step", real);
    }
    return bad;
}

/* ---- packets arrive while a list moves ----
 * Building a screen takes the T-Deck 100 ms: not under a finger, and not while the
 * list moves. Once it rests the new data must show soon, with one rebuild, and what
 * is on the screen must stay in its place, also when the news sorts the list again
 * or pushes the oldest message out of a chat. */
static lz_thread_rt *g_last;          /* one and the same until data_begin() */
static void packets(int n)            /* for the channel, and for the last chat of the list, which moves to its top */
{
    static int no;
    lz_thread_rt *last = g_last;
    for(int i = 0; !g_last && i < lz_svc_thread_count_all(); i++) {
        lz_thread_rt *t = lz_svc_thread_at(i);
        if(!t->is_channel && t->net == LZ_NET_MT) last = t;
    }
    g_last = last;
    while(n--) {
        char s[24];
        snprintf(s, sizeof s, "late news %d", ++no);
        lz_core_on_text(0x31, LZ_BROADCAST, s, 1, -5.0f);
        if(last) lz_core_on_text(last->node_num, lz_svc_identity()->num, s, 1, -5.0f);
    }
}

/* the texts that are fully in the view of the list, and their lines */
typedef struct { char s[28]; int y; } text_t;
static struct {
    uint64_t moved, up, built;        /* up: the finger */
    unsigned shown, early, glides, jumps, kept;     /* shown: how often, in place or by a rebuild */
    text_t was[80];                   /* right before that */
    int was_n;
    bool follows;                     /* it shows what is new: a chat at its end, a list at its top; or a chat at the end of the list goes */
} D;
static int texts(lv_obj_t *o, const lv_area_t *v, text_t *out, int max)
{
    lv_area_t a;
    int n = 0;
    lv_obj_get_coords(o, &a);
    if(max < 1 || lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return 0;
    if(lv_obj_has_class(o, &lv_label_class)) {
        if(a.y1 < v->y1 || a.y2 > v->y2) return 0;
        snprintf(out->s, sizeof out->s, "%s", lv_label_get_text(o));
        out->y = a.y1;
        return 1;
    }
    for(uint32_t i = 0; i < lv_obj_get_child_cnt(o); i++) n += texts(lv_obj_get_child(o, (int32_t)i), v, out + n, max - n);
    return n;
}
static int list_texts(text_t *out, int max)
{
    lv_area_t v;
    lv_obj_get_coords(lz_nav_scroll(), &v);
    return texts(lz_nav_scroll(), &v, out, max);
}
static void data_turn(void)
{
    static text_t t[80];
    unsigned f = lz_sc_frames();
    lv_obj_t *b = lz_nav_scroll();
    int y = b ? lv_obj_get_scroll_y(b) : 0, tn = b ? list_texts(t, 80) : 0;
    bool follows = b && (S.view == LZ_V_CONVO ? lv_obj_get_scroll_bottom(b) <= 4 : y < 17 || lv_obj_get_scroll_bottom(b) < 33);
    if(lz_svc_ui_poll(g_finger_down || lz_sc_busy() ? LZ_UI_MOVES : LZ_UI_IDLE)) {     /* as redraw_poll() in main_tdeck.cpp */
        D.shown++;
        D.built = sim_clock_us;
        D.was_n = tn; D.follows = follows;
        memcpy(D.was, t, sizeof t);
        y = (b = lz_nav_scroll()) ? lv_obj_get_scroll_y(b) : 0;      /* it may keep the rows in place by scrolling */
        if(g_finger_down || sim_clock_us - D.moved < 100000) D.early++;
    }
    loop_once(2000);
    if(g_finger_down) D.up = sim_clock_us;
    if(lz_sc_frames() != f || (b && lv_obj_get_scroll_y(b) != y)) D.moved = sim_clock_us;
}
static void data_turns(int ms) { for(uint64_t t0 = sim_clock_us; sim_clock_us - t0 < (uint64_t)ms * 1000; ) data_turn(); }

/* the list has just stopped, or will: is the new data there in time, once, and in place? */
static int data_after(const char *name, const char *what, unsigned before)
{
    static text_t now[80];
    int bad = 0;
    for(uint64_t t0 = sim_clock_us; D.shown == before && sim_clock_us - t0 < 9000000; ) data_turn();
    data_turns(400);
    uint64_t still = D.up > D.moved ? D.up : D.moved;
    unsigned n = D.shown - before, ms = (unsigned)((D.built - still) / 1000);
    if(D.early) { bad++; printf("  %s, %s: new data was shown while the list moved\n", name, what); }
    if(n != 1) { bad++; printf("  %s, %s: new data was shown %u times, not once\n", name, what, n); }
    else if(D.built < still || ms > 200) { bad++; printf("  %s, %s: the new data shows after %d ms\n", name, what, (int)ms); }
    int now_n = list_texts(now, 80), kept = 0;
    for(int i = 0; i < D.was_n; i++) for(int j = 0; j < now_n; j++) if(D.was[i].y == now[j].y && !strcmp(D.was[i].s, now[j].s)) { kept++; break; }
    if(getenv("LZ_DATA")) printf("   %s, %s: scroll %d of %d, %d of %d texts kept%s\n", name, what, lv_obj_get_scroll_y(lz_nav_scroll()),
                                 lv_obj_get_scroll_y(lz_nav_scroll()) + lv_obj_get_scroll_bottom(lz_nav_scroll()), kept, D.was_n, D.follows ? ", follows" : "");
    if(!D.follows) D.kept++;
    if(!D.was_n && n) { bad++; printf("  %s, %s: no texts found\n", name, what); }
    else if(!D.follows && kept * 10 < D.was_n * 8) {
        bad++;
        printf("  %s, %s: the list jumped, %d of %d texts are where they were; first '%s' at line %d, now '%s' at %d\n", name, what, kept, D.was_n, D.was[0].s, D.was[0].y, now[0].s, now[0].y);
    }
    static lv_color_t px[NPX];
    memcpy(px, g_fb, sizeof px);
    lv_obj_invalidate(lv_scr_act());
    lv_refr_now(NULL);
    diff_t d = diff(px, g_fb);
    if(d.px) { bad++; printf("  %s, %s: %ld px are wrong at rest\n", name, what, d.px); }
    return bad;
}

static void data_begin(void)
{
    lz_svc_ui_drawn();
    g_finger_down = false;
    g_last = NULL;
    data_turns(400);
    D.early = 0;
}

static int data_test(const char *name)
{
    int bad = 0;
    finger_init();

    data_begin();                     /* drag, hold still, drag again and let go: it glides */
    unsigned n = D.shown;
    lv_area_t v;
    lv_obj_get_coords(lz_nav_scroll(), &v);
    g_finger_y = v.y2 - 60;           /* not on the input line of a chat */
    g_finger_down = true;
    for(int i = 0; i < 8; i++) { g_finger_y -= 8; if(i == 3) packets(1); data_turns(16); }
    data_turns(1500);
    if(D.shown != n) { bad++; printf("  %s: new data was shown under a resting finger\n", name); }
    for(int i = 0; i < 6; i++) { g_finger_y -= 14; data_turns(16); }
    packets(2);
    g_finger_down = false;
    data_turns(16);
    if(lv_indev_get_scroll_obj(g_finger)) D.glides++;
    bad += data_after(name, "a flick", n);

    data_begin();                     /* the trackball: the list slides after the focus */
    n = D.shown;
    unsigned built = lz_rebuild_count();             /* a step that takes a rebuild is not this test's */
    int y = lv_obj_get_scroll_y(lz_nav_scroll());
    for(int i = 0; i < 12 && lv_obj_get_scroll_y(lz_nav_scroll()) == y && lz_rebuild_count() == built; i++) { focus_case_key('d'); if(lv_obj_get_scroll_y(lz_nav_scroll()) == y) data_turns(150); }
    if(lv_obj_get_scroll_y(lz_nav_scroll()) != y && lz_rebuild_count() == built) {
        packets(1);
        D.moved = sim_clock_us;
        D.jumps++;
        bad += data_after(name, "a trackball jump", n);
    }
    return bad;
}

/* scrolltest stands for a finger: it measures what a finger would see */
static int data_scrolltest(const char *name)
{
    data_begin();
    unsigned n = D.shown;
    lz_sc_command("scrolltest new 1");
    data_turns(300);
    packets(1);
    data_turns(300);
    if(!lz_sc_busy() || D.shown != n) { printf("  %s: new data was shown during scrolltest\n", name); return 1; }
    return data_after(name, "scrolltest", n);
}

static int data_all(void)
{
    int fails = 0, lists = 0;
    for(int c = 0; ; c++) {
        const char *name = focus_case_open(c, 0);
        if(!name) break;
        if(lz_nav_scroll() && lv_obj_get_scroll_bottom(lz_nav_scroll()) >= 40) {
            lists++;
            int bad = data_test(name);
            if(!strcmp(name, "Settings")) bad += data_scrolltest(name);
            if(bad) { fails++; printf("FAIL: scroll: new data, %s\n", name); }
        }
        focus_case_close(c);
    }
    for(uint32_t i = 6; i < 28; i++) lz_core_on_text(0x7e570000u + i, lz_svc_identity()->num, "one more chat", 1, 5.5f);     /* see focus_seed() */
    S.view = LZ_V_HOME;
    S.msg_tab = LZ_TAB_DMS;
    lz_go(LZ_V_MESSAGES);
    draw_lvgl();
    if(data_test("Messages, many chats")) { fails++; printf("FAIL: scroll: new data, many chats\n"); }
    lz_thread_rt *t = lz_svc_channel_thread();        /* and a full chat that is read further up */
    packets(LZ_TAIL_MAX);
    S.convo = t;
    lz_svc_open_thread(t);
    lz_go(LZ_V_CONVO);
    draw_lvgl();
    lv_obj_scroll_by(lz_nav_scroll(), 0, 400, LV_ANIM_OFF);
    if(data_test("Chat")) { fails++; printf("FAIL: scroll: new data, Chat\n"); }
    if(!fails) printf("ok  : scroll: %d lists and a chat, %u glides, %u trackball jumps: new data waits until they rest, then shows at once, and nothing on the screen moves (%u times in the middle of a list)\n", lists + 1, D.glides, D.jumps, D.kept);
    return fails;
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
    for(int look = 0; look < 3 && part('p'); look++) {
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
        if(part('l') && (!strcmp(name, "Settings") || !strcmp(name, "Messages, direct") || !strcmp(name, "App Store")))
            if(lens_steps(name)) { fails++; printf("FAIL: scroll: lens on %s\n", name); }
        if(part('f') && flicks(name)) fails++;
        focus_case_close(c);
    }
    if(all_px) fclose(all_px);
    if(part('d')) fails += data_all();
    sim_clock_set(false);
    free(ref); free(snap);
    printf(fails ? "\nSCROLL SELFTEST: %d FAILURE(S)\n" : "\nSCROLL SELFTEST: all passed\n", fails);
    return fails;
}
