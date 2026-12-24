/**
 * Scroll compositor tests (src/ui/scroller.c), part of `program --selftest`;
 * `--scrolltest` runs only these.
 *
 * Every list is scrolled twice through the same positions, by hand and by
 * trackball: LVGL draws the first run, the compositor the second. Frames in
 * motion may differ by rounding (the differences are printed), the picture once
 * the list rests may not differ at all. The pages of Home are swiped the same way.
 */
#include "lvgl.h"
#include "ui/ui.h"
#include "ui/ui_debug.h"
#include "ui/scroller.h"
#include "ui/lq/lq.h"
#include "ui/home_layout.h"
#include "services/debug_mirror.h"
#include <SDL.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NPX (LZ_W * LZ_H)

void focus_seed(void);
void focus_ages(void);
const char *focus_case_open(int c, int look);
void focus_case_close(int c);
void focus_case_key(char k);

static const lv_color_t *g_fb;
extern uint64_t sim_clock_us;             /* main_sim.c: only moves here, so every run is the same */
extern bool sim_wire_free, sim_sender;
extern uint32_t sim_px_ns, sim_row_us, sim_piece_us;
void sim_clock_set(bool own);
static void wait_ms(int ms) { sim_clock_us += (uint64_t)ms * 1000; }
/* LZ_SCROLL_ONLY=f: only the flicks; p pictures, l lens, d new data, h Home, t very tall lists */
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

/* A screen mirror watches all along. It hears nothing while a list moves, that took longer
 * than a frame, but whenever one rests it must have what is on the panel. */
static int g_rests, g_behind;
static bool usb(const char *b, size_t n) { (void)b; (void)n; return true; }
static void mirror(bool on)
{
    static const lz_mirror_io_t io = { usb, lz_tick_ms, malloc };
    lz_mirror_init(&io);
    lz_mirror_line(on ? "@on" : "@off");
}

static void rest(void)
{
    for(int i = 0; i < 100 && lz_sc_moving(); i++) { wait_ms(5); turn(); }
    turn();
    g_rests++;
    if(!lz_mirror_shows((const uint16_t *)g_fb)) g_behind++;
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
static int  g_finger_y, g_finger_x = LZ_W / 2;
static bool g_finger_down;
static void finger_cb(lv_indev_drv_t *d, lv_indev_data_t *data)
{
    (void)d;
    data->point.x = (lv_coord_t)g_finger_x;
    data->point.y = (lv_coord_t)g_finger_y;
    data->state = g_finger_down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    lz_glide_step(g_finger, g_finger_down, lv_tick_get());
    lz_press_aim(g_finger, data);
}
static void loop_once(int other)
{
    lv_timer_t *refr = lv_disp_get_default()->refr_timer;
    if(lv_tick_elaps(refr->last_run) >= refr->period) lv_anim_refr_now();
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
        if(g_finger_down || sim_clock_us - D.moved < 90000) D.early++;        /* SETTLE_MS, less the time to send a frame */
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

/* ================= the pages of Home ================= */

/* four of them: widgets and apps, apps below the search pill, widgets, one app */
static void home_pages(void)
{
    static hl_t l;
    static const struct { uint8_t page, slot, kind; const char *id; } AT[] = {
        { 0, 0, HL_WIDGET, "meshtastic" }, { 0, 2, HL_WIDGET, "messages" }, { 0, 4, HL_APP, "contacts" }, { 0, 5, HL_APP, "appstore" },
        { 1, 0, HL_LOCAL, "weather.mesh" }, { 1, 2, HL_LOCAL, "field.notes" }, { 1, 5, HL_APP, "terminal" },
        { 2, 0, HL_WIDGET, "clock" }, { 2, 3, HL_WIDGET, "battery" }, { 2, 4, HL_WIDGET, "radio" }, { 2, 5, HL_WIDGET, "meshcore" },
        { 3, 6, HL_APP, "files" } };
    static const char *const DOCK[HL_DOCK] = { "messages", "meshtastic", "meshcore", "settings" };
    memset(&l, 0, sizeof l);
    l.custom = true;
    l.pages = 4;
    for(int i = 0; i < HL_DOCK; i++) { l.cell[i].kind = HL_APP; snprintf(l.cell[i].id, sizeof l.cell[i].id, "%s", DOCK[i]); }
    for(size_t i = 0; i < sizeof AT / sizeof AT[0]; i++) {    /* all of it exists here, or the page goes */
        hl_item_t *it = &l.cell[hl_at(AT[i].page, AT[i].slot)];
        it->kind = AT[i].kind;
        snprintf(it->id, sizeof it->id, "%s", AT[i].id);
        if(AT[i].kind == HL_WIDGET && strcmp(AT[i].id, "battery") && strcmp(AT[i].id, "radio")) it[1].kind = HL_SPAN;
    }
    hl_save(&l);
}

static void home_news(const char *text)
{
    for(int i = 0; i < lz_svc_thread_count_all(); i++) lz_svc_thread_at(i)->unread = 0;
    lz_core_on_text(0x31, LZ_BROADCAST, text, 1, -5.0f);
}

static void home_open(int look, int page, int focus, bool edit)
{
    g_finger_down = false;
    focus_ages();                     /* the same time in every run */
    home_news("early news");
    S.settings.look = look; lq_set_look((lq_look_t)look);
    S.view = LZ_V_HOME; S.nav_depth = 0; S.hints = false; S.settings.developer = true;
    lz_home_storage_ready();
    S.home_page = page; S.focus = focus;
    lz_rebuild();
    if(edit) lz_ui_key(LZ_K_CHAR, '2');
}

static void idle(int ms) { for(; ms > 0; ms -= 8) { wait_ms(8); turn(); } }      /* everything gets prepared */

static void finger_at(int x)          /* 16 ms later; 0 = nowhere */
{
    wait_ms(16);
    g_finger_down = x > 0;
    if(x > 0) g_finger_x = x;
    lv_timer_ready(g_finger->driver->read_timer);
    lv_anim_refr_now();
}

/* What changes on prepared pages before a swipe; false = it did not */
static bool news_comes(void)
{
    const unsigned rb = lz_rebuild_count();
    lz_svc_ui_drawn();
    home_news("late news");
    for(int i = 0; i < 200; i++) { lz_svc_ui_poll(LZ_UI_IDLE); idle(8); }
    return lz_rebuild_count() == rb;
}
static bool ball(const char *keys)
{
    for(; *keys; keys++) { lz_ui_key(*keys == 'd' ? LZ_K_DOWN : *keys == 'r' ? LZ_K_RIGHT : *keys == 'l' ? LZ_K_LEFT : LZ_K_ENTER, 0); idle(8); }
    idle(600);
    return S.home_page == 1;
}
static bool focus_flips(void) { return ball("drrrr"); }
static bool icon_moves(void)  { return ball("errrre"); }
static bool hints_show(void)
{
    S.hints = true;
    lz_rebuild();
    idle(640);
    S.hints = false;
    return true;
}
static bool key_in_glide(void)        /* the page is there at once, and the focus one further */
{
    static const int16_t X[] = { 250, 246, 228, 200, 0, 0, 0 };
    for(int i = 0; i < 7; i++) { finger_at(X[i]); turn(); }
    const bool on_its_way = lq_reduce_motion() || (S.home_page == 0 && lz_sc_pages_at() < 0);
    lz_ui_key(LZ_K_RIGHT, 0);
    return on_its_way && S.home_page == 1;
}

/* x of the finger every 16 ms; -n = it is up for n of them; 0 = the end */
#define HOLD(n) (1000 + (n))          /* it stays for n of them */
#define FREE_Y 28                     /* no icon there, also while editing: for all but the first touch */
static const struct { const char *name; int page, y; bool edit; int16_t x[30]; bool (*before)(void); int focus; } SWIPES[] = {
    { "on to the next page",    0, 110, false, { 250, 246, 241, 228, 210, 181, 150, 130, 121, -14 } },
    { "let go half way",        1, 110, false, { 100, 108, 117, 130, 141, 150, HOLD(6), -14 } },
    { "flicks there and back",  1, 110, false, { 250, 234, 213, -10, 60, 75, 99, -10, 60, 81, 102, -10, 250, 235, 207, -3, 250, 230, -14 } },
    { "before the first page",  0, 110, false, { 60, 90, 130, 200, 290, 291, -14 } },
    { "after the last page",    3, 110, false, { 290, 250, 130, 40, 20, -14 } },
    { "to both sides",          2, 110, false, { 160, 120, 60, 10, 100, 165, 160, 240, 310, 170, 159, -14 } },
    { "while editing",          1, FREE_Y, true, { 250, 246, 238, 190, 130, 100, -10, 60, 75, 99, -14 } },
    { "an icon held at the side", 1, 110, true, { 100, 120, 150, 200, 260, 310, HOLD(40), 260, 160, -3, 60, 75, 99, 160, -10, 250, 246, 238, 190, -14 } },
    { "after news",             1, 110, false, { 60, 75, 99, 160, 200, -10, 250, 230, 200, -14 }, news_comes, LZ_HOME_FOCUS },
    { "after the trackball",    0, 110, false, { 60, 75, 99, 160, 200, -10, 250, 230, 200, -14 }, focus_flips, 0 },
    { "after a move",           0, FREE_Y, true, { 60, 75, 99, 160, 200, -10, 250, 230, 200, -14 }, icon_moves, 5 },
    { "a key during the glide", 0, 110, false, { -5, 60, 75, 99, -14, 250, 230, 200, -14 }, key_in_glide, 0 },
    { "below the hints",        1, 110, false, { 60, 75, 99, 160, 200, -10, 250, 230, 200, -14 }, hints_show, LZ_HOME_FOCUS },
};
#define SWIPE_STEPS 96

static int swipe_pictures(int look, lv_color_t *ref, long *px, long *frames, int *worst, double *jump)
{
    static const int FOCUS[] = { LZ_HOME_FOCUS, 5, 0 };        /* the dock, an app, a widget */
    int fails = 0, at[SWIPE_STEPS];
    const char *dir = getenv("LZ_SCROLL_SHOTS");
    for(size_t s = 0; s < sizeof SWIPES / sizeof SWIPES[0]; s++) for(int f = 0; f < (SWIPES[s].before ? 1 : 3); f++) {
        const int focus = SWIPES[s].before ? SWIPES[s].focus : FOCUS[f];
        const bool cold = !SWIPES[s].before && (s + (size_t)f) % 2;           /* it starts before anything is prepared */
        int bad = 0, i = 0;
        for(int run = 0; run < 2; run++) {
            lz_sc_enable(run);
            home_open(look, SWIPES[s].page, focus, SWIPES[s].edit);
            draw_lvgl();
            if(!cold) idle(640);
            if(SWIPES[s].before && !SWIPES[s].before() && !bad++) printf("  %s: that did not work, page %d\n", SWIPES[s].name, S.home_page);
            g_finger_y = SWIPES[s].y;
            i = 0;
            int x = 0;
            for(const int16_t *c = SWIPES[s].x; *c; c++) for(int n = *c < 0 ? -*c : *c > 1000 ? *c - 1000 : 1; n > 0 && i < SWIPE_STEPS; n--, i++) {
                const int was = lz_sc_pages_at();
                const unsigned fr = lz_sc_frames();
                if(*c < 0 && x) { x = 0; finger_at(0); g_finger_y = FREE_Y; }
                else { if(*c < 1000) x = LV_MAX(*c, 0); finger_at(x); }
                if(!run) {
                    draw_lvgl();
                    at[i] = lz_sc_pages_at();
                    memcpy(ref + (size_t)i * NPX, g_fb, NPX * sizeof *ref);
                    continue;
                }
                turn();
                if(lz_sc_pages_at() != at[i]) { if(!bad++) printf("  %s, focus %d: step %d is at %d, not %d\n", SWIPES[s].name, focus, i, lz_sc_pages_at(), at[i]); }
                if((at[i] - was) % LZ_W && lz_sc_frames() == fr) { if(!bad++) printf("  %s, focus %d: step %d was not composed\n", SWIPES[s].name, focus, i); }
                diff_t d = diff(ref + (size_t)i * NPX, g_fb);
                int bx = 0, by = 0;
                double j = block_jump(ref + (size_t)i * NPX, g_fb, &bx, &by);
                if(j > *jump) *jump = j;
                *px += d.px;
                ++*frames;
                if(d.max > *worst) *worst = d.max;
                if(d.max > (look ? 24 : 40)) {
                    if(!bad++) printf("  %s, focus %d, %s: step %d (at %d) differs by %d in %ld px, %d,%d..%d,%d\n", SWIPES[s].name, focus, cold ? "cold" : "warm", i, at[i], d.max, d.px, d.x1, d.y1, d.x2, d.y2);
                    if(dir && bad == 1) { save(dir, SWIPES[s].name, look, i, "lvgl", ref + (size_t)i * NPX); save(dir, SWIPES[s].name, look, i, "new", g_fb); }
                }
            }
        }
        rest();
        static lv_color_t snap[NPX];
        memcpy(snap, g_fb, sizeof snap);
        lv_obj_invalidate(lv_scr_act());
        lv_refr_now(NULL);
        diff_t d = diff(snap, g_fb);
        if(lz_sc_moving() || d.px) { bad++; printf("  %s, focus %d: at rest %ld px differ by up to %d, %d,%d..%d,%d\n", SWIPES[s].name, focus, d.px, d.max, d.x1, d.y1, d.x2, d.y2); }
        if(bad) { fails++; printf("FAIL: scroll: Home, %s\n", SWIPES[s].name); }
    }
    return fails;
}

/* At the T-Deck's pace: 90 ns for a pixel of Home, see FLICKS. Both ways of sending */
typedef struct { double fps; int first, gap, stale; } pace_t;
static pace_t swipe_at_pace(int dir, int ms, int phase)
{
    pace_t r = { 0, 0, 0, 0 };
    wait_ms(phase);
    const int from = dir < 0 ? 280 : 40;
    int x = lz_sc_pages_at(), moves = 0;
    uint64_t t0 = sim_clock_us, went = 0, first = 0, was = 0;
    g_finger_x = from;
    g_finger_down = true;
    loop_once(OTHER_US);
    while(sim_clock_us - t0 < 900000) {
        int t = (int)((sim_clock_us - t0) / 1000);
        if(t < ms) g_finger_x = from + dir * t;
        else g_finger_down = false;
        if(t >= 7 && !went) went = sim_clock_us;
        unsigned f = lz_sc_frames();
        loop_once(OTHER_US);
        if(getenv("LZ_TURNS")) printf("  %6.1f ms: finger %d%s, pages at %d%s\n", (sim_clock_us - t0) / 1000.0, g_finger_x, g_finger_down ? "" : " up", lz_sc_pages_at(), lz_sc_frames() != f ? "" : ", no frame");
        if(lz_sc_frames() == f) { if(!g_finger_down && !(lz_sc_pages_at() % LZ_W) && moves) break; continue; }
        if(!first) { first = sim_clock_us; r.first = (int)((first - went) / 1000); }
        else { moves++; if((int)(sim_clock_us - was) > r.gap) r.gap = (int)(sim_clock_us - was); }
        if(lz_sc_pages_at() == x) r.stale++;
        x = lz_sc_pages_at();
        was = sim_clock_us;
    }
    r.fps = moves ? moves * 1e6 / (double)(was - first) : 0;
    return r;
}

static int swipe_paces(void)
{
    int fails = 0;
    for(int old = 0; old < 2; old++) for(int cold = 0; cold < 2; cold++) {
        int bad = 0, n = 0, first = 0, gap = 0;
        double fps = 999;
        sim_sender = !old;
        for(int phase = 0; phase < 20; phase += 5) {
            home_open(0, 0, LZ_HOME_FOCUS, false);
            draw_lvgl();
            if(!cold) for(int i = 0; i < 80; i++) loop_once(OTHER_US);
            sim_px_ns = 90; sim_row_us = ROW_US; sim_piece_us = PIECE_US;
            for(int i = 0; i < 6; i++, n++) {              /* to the last page and back */
                pace_t r = swipe_at_pace(i < 3 ? -1 : 1, 100 + 20 * i, phase);
                if(r.fps < fps) fps = r.fps;
                if(r.first > first) first = r.first;
                if(r.gap > gap) gap = r.gap;
                for(int k = 0; k < (cold ? 6 : 60); k++) loop_once(OTHER_US);      /* hardly a rest, or 0.2 s */
                if(r.stale > 1 || r.fps < MIN_FPS || S.home_page != (i < 3 ? i + 1 : 5 - i)) { bad++; printf("  Home, %s, %s, phase %d, swipe %d: %.1f moves/s, %d frames without a move, page %d\n", old ? "send old" : "in step", cold ? "cold" : "warm", phase, i, r.fps, r.stale, S.home_page); }
            }
            sim_px_ns = sim_row_us = sim_piece_us = 0;
        }
        printf("%s: scroll: %d swipes on Home, %s, %s: at the T-Deck's speed %.1f new places a second or more, the first after %d ms at most, %.1f ms at most from one to the next\n",
               bad ? "FAIL" : "ok  ", n, old ? "send old" : "in step", cold ? "at once" : "prepared", fps, first, gap / 1000.0);
        fails += bad != 0;
    }
    sim_sender = true;
    return fails;
}

/* a packet comes in during a swipe: it shows once the pages rest, also on the page beside them */
static int swipe_news(void)
{
    int bad = 0;
    static lv_color_t px[NPX];
    home_open(0, 0, LZ_HOME_FOCUS, false);
    data_begin();
    const unsigned shown = D.shown, rb = lz_rebuild_count();
    g_finger_y = 110; g_finger_x = 250; g_finger_down = true;
    for(int i = 0; i < 12; i++) { data_turns(16); g_finger_x -= 11; if(i == 4) packets(1); }
    data_turns(1500);                 /* it rests under the finger */
    if(D.shown != shown) { bad++; printf("  Home: news was shown under a finger\n"); }
    packets(1);
    g_finger_x -= 6; data_turns(16); g_finger_x -= 6; data_turns(16);
    g_finger_down = false;
    data_turns(16);
    for(uint64_t t0 = sim_clock_us; D.shown == shown && sim_clock_us - t0 < 3000000; ) data_turn();
    int ms = (int)((int64_t)(D.built - D.moved) / 1000);
    data_turns(400);
    if(D.early || D.shown != shown + 1 || ms > 200 || lz_rebuild_count() != rb) { bad++; printf("  Home: news was shown %u times, %s%d ms after the pages came to rest, %u rebuilds\n", D.shown - shown, D.early ? "early, " : "", ms, lz_rebuild_count() - rb); }
    memcpy(px, g_fb, sizeof px);
    lv_obj_invalidate(lv_scr_act());
    lv_refr_now(NULL);
    diff_t d = diff(px, g_fb);
    if(d.px) { bad++; printf("  Home: %ld px are wrong after the news\n", d.px); }
    return bad;
}

static int home_tests(void)
{
    static const char *const LOOKS[3] = { "Glass", "Solid", "Outdoor" };
    lv_color_t *ref = malloc((size_t)SWIPE_STEPS * NPX * sizeof *ref);
    int fails = 0;
    bool dev = S.settings.developer;
    finger_init();
    home_pages();
    for(int look = 0; look < 3; look++) {
        long px = 0, frames = 0;
        double jump = 0;
        sim_wire_free = true;         /* the glide goes by the clock: both runs must see the same */
        int worst = 0, bad = swipe_pictures(look, ref, &px, &frames, &worst, &jump);
        if(jump > 6.5) bad++;
        sim_wire_free = false;
        printf("%s: scroll: Home, %s, %ld frames of swipes: %.2f%% of the pixels differ from LVGL, by at most %d of 255, no 8x8 block by more than %.2f\n", bad ? "FAIL" : "ok  ",
               LOOKS[look], frames, frames ? 100.0 * (double)px / (double)frames / NPX : 0.0, worst, jump);
        fails += bad;
    }
    fails += swipe_paces();
    int bad = swipe_news();
    printf("%s: scroll: Home: news waits until the pages rest\n", bad ? "FAIL" : "ok  ");
    fails += bad != 0;
    remove("lzdata_shots/home.cfg");
    home_open(0, 0, LZ_HOME_FOCUS, false);
    S.settings.developer = dev;
    g_finger_x = LZ_W / 2;
    free(ref);
    return fails;
}

/* ================= lists taller than LVGL's coordinates ================= */

/* An object can be 8191 px tall, a place in a list 32767 px away. Every one of 250 nodes,
 * and a chat of little but line breaks, must be reachable to the last row by trackball, by
 * finger and by flicks; the last row opens; and the header still tells the true number. */
static const struct { const char *name; lz_view_t view; lz_net_t net; int n; const char *count; } TALL[] = {
    { "202 nodes",            LZ_V_MESHTASTIC, LZ_NET_MT, 202, "202 nodes" },
    { "203 nodes",            LZ_V_MESHTASTIC, LZ_NET_MT, 203, "203 nodes" },
    { "206 nodes",            LZ_V_MESHTASTIC, LZ_NET_MT, 206, "206 nodes" },
    { "250 nodes",            LZ_V_MESHTASTIC, LZ_NET_MT, 250, "250 nodes" },
    { "241 MeshCore nodes",   LZ_V_MESHCORE,   LZ_NET_MC, 241, "241 contacts" },
    { "244 MeshCore nodes",   LZ_V_MESHCORE,   LZ_NET_MC, 244, "244 contacts" },
    { "250 MeshCore nodes",   LZ_V_MESHCORE,   LZ_NET_MC, 250, "250 contacts" },
    { "250 contacts",         LZ_V_CONTACTS,   LZ_NET_MT, 250, "250 saved" },
    { "chat of line breaks",  LZ_V_CONVO },
};
#define NTALL (int)(sizeof TALL / sizeof TALL[0])
#define END_TEXT "that was it"

/* the store full, n nodes of this network beside the T-Deck's own. same: they all look alike */
static const lz_node_rt *g_last_node;
static void nodes_are(lz_net_t net, int n, bool same)
{
    const lz_node_rt *nds;
    for(uint32_t i = 0; lz_svc_nodes(&nds) < LZ_MAX_NODES; i++) {
        char id[12];
        snprintf(id, sizeof id, "!%08x", (unsigned)(0x7e580000u + i));
        lz_core_on_nodeinfo(0x7e580000u + i, id, id, "N", 0, "T-Deck", 5.5f);
    }
    for(int i = 0, k = 0; i < LZ_MAX_NODES; i++) {
        lz_node_rt *d = (lz_node_rt *)&nds[i];
        if(d->num == lz_svc_identity()->num) d->num = 0x7e580000u + LZ_MAX_NODES;      /* it is no other node: the list leaves it out */
        d->net = k++ < n ? net : net == LZ_NET_MT ? LZ_NET_MC : LZ_NET_MT;
        if(k == n) g_last_node = d;
        d->contact = true;
        snprintf(d->role, sizeof d->role, "Client");
        snprintf(d->name, sizeof d->name, same ? "Node" : "Node %03d", k);
        if(!same) continue;
        snprintf(d->shortcode, sizeof d->shortcode, "N");
        snprintf(d->hw, sizeof d->hw, "T-Deck");
        snprintf(d->dist, sizeof d->dist, "1 hop");
        d->snr = 5.5f;
        d->last_heard = nds[0].last_heard;
    }
}

void lz_store_append(const char *addr, const lz_msg_rt *m);
static void tall_chat(void)
{
    static lz_thread_rt t = { .net = LZ_NET_MT, .node_num = 0x7e570003u, .messageable = true };
    const lz_msg_rt *have;
    snprintf(t.addr, sizeof t.addr, "ttall");
    snprintf(t.name, sizeof t.name, "Test_node 03");
    snprintf(t.path, sizeof t.path, "2 hops");
    lz_svc_open_thread(&t);
    for(int i = lz_svc_tail(&have); i < LZ_TAIL_MAX; i++) {
        lz_msg_rt m = { .self = i % 5 == 1, .ts = 1781270580u + (uint32_t)i * 60, .status = LZ_MSG_DELIVERED };
        memset(m.text, i % 4 == 2 ? 'W' : '\n', sizeof m.text - 1);       /* most are 199 line breaks */
        for(size_t k = 0; i % 4 == 1 && k < sizeof m.text - 1; k += 2) m.text[k] = (char)('a' + k % 26);
        if(i % 4 == 3) snprintf(m.text, sizeof m.text, i == LZ_TAIL_MAX - 1 ? END_TEXT : "ok");
        lz_store_append("ttall", &m);
    }
    S.convo = &t;
    lz_svc_open_thread(&t);
}

static void tall_open(int c, int look, bool same)
{
    g_finger_down = false;
    S.focus = 0; S.hints = false; S.nav_depth = 0; S.draft[0] = 0;
    S.mt_tab = S.mc_tab = 0;
    S.settings.look = look; lq_set_look((lq_look_t)look);
    S.view = TALL[c].view;
    if(TALL[c].n) nodes_are(TALL[c].net, TALL[c].n, same);
    else tall_chat();
    focus_ages();
    lz_nav_forget_place();
    lz_rebuild();
    if(!TALL[c].n) lv_obj_scroll_to_y(lz_nav_scroll(), 0, LV_ANIM_OFF);     /* it opens at its end */
    draw_lvgl();
}

static bool shows(lv_obj_t *in, const char *text)
{
    static text_t t[120];
    const lv_area_t all = { 0, 0, LZ_W - 1, LZ_H - 1 };
    for(int i = 0, n = texts(in, &all, t, 120); i < n; i++) if(strstr(t[i].s, text)) return true;
    return false;
}

/* by px up (a list goes on by as much), in ms; hold: then it stops before it lifts */
static void drag(int by, int ms, bool hold)
{
    const int from = 165;
    g_finger_x = LZ_W / 2;
    g_finger_y = from;
    g_finger_down = true;
    loop_once(3000);
    for(uint64_t t0 = sim_clock_us; sim_clock_us - t0 < (uint64_t)ms * 1000; loop_once(3000)) g_finger_y = from - by * (int)((sim_clock_us - t0) / 1000) / ms;
    g_finger_y = from - by;
    for(int i = 0; i < (hold ? 16 : 1); i++) loop_once(3000);
    g_finger_down = false;
    do loop_once(3000); while(lv_indev_get_scroll_obj(g_finger));
}

/* the list has gone as far as it goes: is that its last row, whole, as LVGL draws it? */
static int at_the_end(int c, const char *how)
{
    static lv_color_t px[NPX];
    int bad = 0;
    char last[16] = END_TEXT;
    lv_obj_t *b = lz_nav_scroll();
    for(int i = 0; i < 100; i++) loop_once(3000);        /* at rest LVGL draws the lines again, strip by strip: up to 65 with LZ_SC_OLD=1 */
    if(TALL[c].n) snprintf(last, sizeof last, "Node %03d", TALL[c].n);
    if(lv_obj_get_scroll_bottom(b) > 0 || !shows(b, last))
        { bad++; printf("  %s, %s: stops at %d, %d px before the end\n", TALL[c].name, how, lv_obj_get_scroll_y(b), lv_obj_get_scroll_bottom(b)); }
    memcpy(px, g_fb, sizeof px);
    draw_lvgl();
    diff_t d = diff(px, g_fb);
    if(d.px) { bad++; printf("  %s, %s: at the end %ld px are wrong, %d,%d..%d,%d\n", TALL[c].name, how, d.px, d.x1, d.y1, d.x2, d.y2); }
    return bad;
}

/* it opens, and going back shows the list where it was; a chat stays at its end */
static int last_opens(int c, const char *how)
{
    const int y = lv_obj_get_scroll_y(lz_nav_scroll());
    const lz_view_t v = S.view;
    if(!TALL[c].n) {
        lz_rebuild();
        if(lv_obj_get_scroll_bottom(lz_nav_scroll()) <= 0) return 0;
        printf("  %s: opens %d px before its end\n", TALL[c].name, lv_obj_get_scroll_bottom(lz_nav_scroll()));
        return 1;
    }
    if(!strcmp(how, "by trackball")) lz_ui_key(LZ_K_ENTER, 0);
    else {                                                           /* a tap */
        g_finger_y = LZ_H - 14 - 20;
        g_finger_down = true;  for(int i = 0; i < 16; i++) loop_once(3000);
        g_finger_down = false; for(int i = 0; i < 16; i++) loop_once(3000);
    }
    const bool ok = S.view == LZ_V_CONTACT && S.contact_sel == g_last_node;
    if(S.view != v) lz_back();
    draw_lvgl();
    if(ok && S.view == v && lv_obj_get_scroll_y(lz_nav_scroll()) == y) return 0;
    printf("  %s, %s: the last row %s\n", TALL[c].name, how, ok ? "is somewhere else on the way back" : "does not open");
    return 1;
}

static int tall_ends(int c)
{
    int bad = 0, n = 0;
    lv_area_t v;
    tall_open(c, 0, false);
    lv_obj_t *b = lz_nav_scroll();
    lv_obj_get_coords(b, &v);
    if(TALL[c].count && !shows(lz_ui_root(), TALL[c].count)) { bad++; printf("  %s: the header says something else\n", TALL[c].name); }
    for(uint32_t i = 1; i < lv_obj_get_child_cnt(b); i++)
        if(lv_obj_get_child(b, (int32_t)i)->coords.y1 < lv_obj_get_child(b, (int32_t)i - 1)->coords.y2) { bad++; printf("  %s: part %u is in the wrong place\n", TALL[c].name, (unsigned)i); break; }

    for(; n < 3000 && (TALL[c].n ? S.focus < lz_nav_count() - 1 : lv_obj_get_scroll_bottom(b) > 0); n++) {
        const int f = S.focus;
        lv_area_t a;
        lz_ui_key(LZ_K_DOWN, 0);
        loop_once(3000);
        if(!TALL[c].n) continue;
        if(lz_nav_focus_obj()) lv_obj_get_coords(lz_nav_focus_obj(), &a);
        if(S.focus != f + 1 || !lz_nav_focus_obj() || a.y1 < 45 || a.y2 > v.y2) { bad++; printf("  %s, by trackball: row %d is not there\n", TALL[c].name, S.focus); break; }
    }
    bad += at_the_end(c, "by trackball");
    bad += last_opens(c, "by trackball");

    for(int fast = 0; fast < 2; fast++) {
        const char *how = fast ? "by flicks" : "by finger";
        tall_open(c, 0, false);
        b = lz_nav_scroll();
        for(n = 0; n < 400 && lv_obj_get_scroll_bottom(b) > 0; n++) drag(110, fast ? 110 : 160, !fast);
        bad += at_the_end(c, how);
        bad += last_opens(c, how);
    }
    return bad;
}

/* Around the place where a list of nodes is cut in two, and at its end; all along the chat.
 * LVGL draws first, then the compositor. */
#define PLACES 90
static int tall_pictures(int c, int look, lv_color_t *ref, int *worst, double *jump)
{
    int at[PLACES], n = 0, bad = 0;
    for(int run = 0; run < 2; run++) {
        lz_sc_enable(run);
        tall_open(c, look, false);
        lv_obj_t *b = lz_nav_scroll();
        const int end = lv_obj_get_scroll_bottom(b);
        if(!run) {
            for(int y = TALL[c].n ? 7700 : 0; y < end && n < PLACES - 4; y += !TALL[c].n ? n % 3 ? 11 : end / 25 : n % 4 ? 17 : 5) at[n++] = y;
            at[n++] = end; at[n++] = end - 6; at[n++] = end - 90; at[n++] = end;
        }
        for(int i = 0; i < n; i++) {
            const bool moves = lv_obj_get_scroll_y(b) != at[i];
            lv_obj_scroll_to_y(b, (lv_coord_t)at[i], LV_ANIM_OFF);
            if(!run) { draw_lvgl(); memcpy(ref + (size_t)i * NPX, g_fb, NPX * sizeof *ref); continue; }
            turn(); turn();
            diff_t d = diff(ref + (size_t)i * NPX, g_fb);
            int x = 0, y = 0;
            double j = block_jump(ref + (size_t)i * NPX, g_fb, &x, &y);
            if(j > *jump) *jump = j;
            if(d.max > *worst) *worst = d.max;
            if((lv_obj_get_scroll_y(b) != at[i] || (moves && !lz_sc_moving()) || d.max > (look ? 24 : 40)) && !bad++) {
                printf("  %s: at %d of %d differs by %d in %ld px, %d,%d..%d,%d\n", TALL[c].name, at[i], end, d.max, d.px, d.x1, d.y1, d.x2, d.y2);
                if(getenv("LZ_SCROLL_SHOTS")) { save(getenv("LZ_SCROLL_SHOTS"), TALL[c].name, look, i, "lvgl", ref + (size_t)i * NPX); save(getenv("LZ_SCROLL_SHOTS"), TALL[c].name, look, i, "new", g_fb); }
            }
        }
        rest();
    }
    diff_t d = diff(ref + (size_t)(n - 1) * NPX, g_fb);
    if(d.px) { bad++; printf("  %s: at rest %ld px differ, %d,%d..%d,%d\n", TALL[c].name, d.px, d.x1, d.y1, d.x2, d.y2); }
    return bad;
}

/* nodes that look alike: a list of them looks the same again a row further, also at the cut */
static int tall_seam(int c, int look, int row, lv_color_t *ref)
{
    int bad = 0;
    lz_sc_enable(false);
    tall_open(c, look, true);
    lv_obj_t *b = lz_nav_scroll();
    for(int o = 0; o < row; o += 7) for(int i = 0; i < 12; i++) {
        lv_obj_scroll_to_y(b, (lv_coord_t)(4000 + o + (i ? (3800 / row + i) * row : 0)), LV_ANIM_OFF);
        draw_lvgl();
        if(!i) { memcpy(ref, g_fb, NPX * sizeof *ref); continue; }
        diff_t d = diff(ref, g_fb);
        if(d.px && getenv("LZ_SCROLL_SHOTS")) { save(getenv("LZ_SCROLL_SHOTS"), TALL[c].name, look, o * 100, "seam0", ref); save(getenv("LZ_SCROLL_SHOTS"), TALL[c].name, look, o * 100 + i, "seam", g_fb); }
        if(d.px && !bad++) printf("  %s: at %d the rows look different, %ld px, %d,%d..%d,%d\n", TALL[c].name, lv_obj_get_scroll_y(b), d.px, d.x1, d.y1, d.x2, d.y2);
    }
    return bad;
}

static int tall_tests(void)
{
    int fails = 0, worst = 0, lists = 0;
    double jump = 0;
    lv_color_t *ref = malloc((size_t)PLACES * NPX * sizeof *ref);
    finger_init();
    S.net_mc = true;
    for(int c = 0; c < NTALL; c++) {
        if(TALL[c].view == LZ_V_MESHCORE && !LZ_MESHCORE_ENABLED) continue;
        lists++;
        int bad = tall_ends(c);
        for(int look = 0; look < 3 && (!TALL[c].n || TALL[c].n == 250); look++) {
            bad += tall_pictures(c, look, ref, &worst, &jump);
            if(TALL[c].n && TALL[c].view != LZ_V_CONTACTS) bad += tall_seam(c, look, TALL[c].view == LZ_V_MESHTASTIC ? 40 : 33, ref);
        }
        lz_sc_enable(true);
        if(bad) { fails++; printf("FAIL: scroll: %s\n", TALL[c].name); }
    }
    if(jump > 6.5) { fails++; printf("FAIL: scroll: tall lists, visible jump when the list comes to rest\n"); }
    if(!fails) printf("ok  : scroll: %d very tall lists: trackball, finger and flicks reach the last row, and it opens; the pictures differ from LVGL's by at most %d of 255, no block by more than %.2f\n", lists, worst, jump);
    free(ref);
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
    mirror(true);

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
    if(part('h')) fails += home_tests();
    if(part('t')) fails += tall_tests();            /* last: they fill the node table */
    mirror(false);
    printf("%s: scroll: the screen mirror has the panel's picture at rest (%d times)\n", g_behind ? "FAIL" : "ok  ", g_rests);
    if(g_behind) { fails++; printf("  %d times it did not\n", g_behind); }
    sim_clock_set(false);
    free(ref); free(snap);
    printf(fails ? "\nSCROLL SELFTEST: %d FAILURE(S)\n" : "\nSCROLL SELFTEST: all passed\n", fails);
    return fails;
}
