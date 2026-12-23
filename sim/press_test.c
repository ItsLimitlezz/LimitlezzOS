/**
 * Finger tests (part of `program --selftest`): what lights up at touch-down,
 * what a drag does with it, and that the focus lens moves in the first frame.
 */
#include "lvgl.h"
#include "ui/ui.h"
#include "ui/lq/lq.h"
#include <SDL.h>
#include <stdio.h>
#include <string.h>

static const lv_color_t *g_fb;
static lv_indev_t *g_finger;
static int  g_x, g_y, g_fails;
static bool g_down;

static void read_cb(lv_indev_drv_t *drv, lv_indev_data_t *data)
{
    (void)drv;
    data->point.x = g_x; data->point.y = g_y;
    data->state = g_down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    lz_press_aim(g_finger, data);
}

/* only the finger's own report is handled: other timers would add noise */
static void finger(bool down, int x, int y)
{
    g_down = down; g_x = x; g_y = y;
    lv_indev_read_timer_cb(g_finger->driver->read_timer);
    lv_refr_now(NULL);
}
static void settle(void)        /* the tap's own work is deferred */
{
    for(int i = 0; i < 3; i++) { SDL_Delay(2); lv_timer_handler(); }
    lv_refr_now(NULL);
}

static void check(bool ok, const char *what)
{
    printf("%s: touch: %s\n", ok ? "ok  " : "FAIL", what);
    if(!ok) g_fails++;
}

static lv_color_t g_snap[LZ_W * LZ_H];
static void snap(void) { lv_refr_now(NULL); memcpy(g_snap, g_fb, sizeof g_snap); }
/* 0 = nothing changed since snap(), 1 = only inside obj, 2 = also elsewhere */
static int changed(lv_obj_t *obj)
{
    lv_area_t a; int r = 0;
    lv_obj_get_coords(obj, &a);
    for(int i = 0; i < LZ_W * LZ_H; i++) {
        if(g_snap[i].full == g_fb[i].full) continue;
        lv_point_t p = { (lv_coord_t)(i % LZ_W), (lv_coord_t)(i / LZ_W) };
        if(!_lv_area_is_point_on(&a, &p, 0)) return 2;
        r = 1;
    }
    return r;
}

/* the tappable object there, whatever lies on it */
static lv_obj_t *at(int x, int y)
{
    lv_point_t p = { (lv_coord_t)x, (lv_coord_t)y };
    lv_obj_t *o = lv_indev_search_obj(lv_scr_act(), &p);
    while(o && !lv_obj_has_flag(o, LZ_FLAG_TAPPABLE)) o = lv_obj_get_parent(o);
    return o;
}

int press_tests(const lv_color_t *fb)
{
    static lv_indev_drv_t drv;
    g_fb = fb;
    lv_indev_drv_init(&drv);
    drv.type = LV_INDEV_TYPE_POINTER;
    drv.read_cb = read_cb;
    drv.feedback_cb = lz_press_feedback;
    drv.scroll_limit = 6;
    g_finger = lv_indev_drv_register(&drv);
    lv_timer_pause(drv.read_timer);
    lq_lens_set_animate(false);

    for(int look = 0; look < 3; look++) {
        printf("info: look %d\n", look);
        S.settings.look = look; lq_set_look((lq_look_t)look);
        S.view = LZ_V_HOME; S.focus = 0; S.nav_depth = 0; lz_rebuild(); settle();
        lz_go(LZ_V_SETTINGS); settle();
        lv_obj_t *row = at(100, 150);
        check(row != NULL, "there is a row to press");
        if(!row) break;
        lv_obj_t *list = lv_obj_get_parent(row);
        while(list && !(lv_obj_has_flag(list, LV_OBJ_FLAG_SCROLLABLE) && lv_obj_get_scroll_bottom(list) > 0)) list = lv_obj_get_parent(list);
        if(!list) { check(false, "the list scrolls"); break; }
        snap();
        finger(true, 100, 150);
        check(changed(row) == 0, "a row in a list does not flash at once");
        SDL_Delay(45); finger(true, 101, 151);
        check(changed(row) == 1, "it lights up when the finger rests, and only it");
        finger(true, 100, 155);
        check(changed(row) == 1 && lv_obj_get_scroll_y(list) == 0, "5 px are still a tap");
        finger(true, 100, 143);
        check(g_finger->proc.types.pointer.scroll_obj == list, "7 px are a drag");
        lv_obj_scroll_to_y(list, 0, LV_ANIM_OFF); lv_refr_now(NULL);
        check(changed(row) == 0, "which puts the light out");
        finger(false, 100, 143); settle();
        lv_obj_scroll_to_y(list, 0, LV_ANIM_OFF); settle();

        row = at(100, 150);
        finger(true, 100, 150); finger(true, 100, 130); SDL_Delay(45); snap();
        finger(true, 100, 130);
        check(changed(row) == 0, "a swipe lights nothing");
        finger(false, 100, 130); settle();
        check(S.view == LZ_V_SETTINGS, "and opens nothing");

        lv_obj_scroll_to_y(list, 0, LV_ANIM_OFF); settle();
        row = at(100, 150);
        finger(true, 100, 150); SDL_Delay(45); finger(true, 100, 150);
        lz_rebuild(); settle();           /* the lit row is deleted under the finger */
        finger(false, 100, 150); settle();
        check(at(100, 150) != NULL, "a rebuild under the finger is harmless");
    }

    for(int x = 30; x <= 290; x += 65) {            /* icon, text, gap, value: all of a row is the row */
        S.view = LZ_V_HOME; S.nav_depth = 0; lz_go(LZ_V_SETTINGS); S.focus = 0; lz_rebuild(); settle();
        bool was = S.net_mt;                        /* that row is the Meshtastic switch */
        finger(true, x, 150); finger(false, x, 150); settle();
        char what[40]; snprintf(what, sizeof what, "a tap at x %d acts on the row", x);
        check(S.net_mt != was, what);
    }

    S.net_mt = true;
    static const lz_view_t WITH_BACK[] = { LZ_V_SETTINGS, LZ_V_CONTACTS, LZ_V_SYSTEM };
    for(int i = 0; i < 3; i++) {
        S.view = LZ_V_HOME; S.nav_depth = 0; lz_rebuild(); settle();
        lz_go(WITH_BACK[i]); settle();
        finger(true, 22, 24); settle();
        check(S.view == LZ_V_HOME, "the back button acts at touch-down");
        unsigned n = lz_rebuild_count();
        SDL_Delay(450); finger(true, 22, 24); finger(true, 60, 90); finger(false, 60, 90); settle();
        check(S.view == LZ_V_HOME && lz_rebuild_count() == n && lz_press_lit() == NULL, "and the same touch does nothing more");
    }

    S.settings.look = 0; lq_set_look(LQ_LOOK_GLASS);
    S.view = LZ_V_HOME; S.nav_depth = 0; lz_go(LZ_V_SETTINGS); S.focus = 0; lz_rebuild(); settle();
    lv_obj_scroll_to_y(lz_nav_focus_obj() ? lv_obj_get_parent(lv_obj_get_parent(lz_nav_focus_obj())) : lv_scr_act(), 0, LV_ANIM_OFF); settle();
    lz_ui_key(LZ_K_DOWN, 0); settle();
    lq_lens_set_animate(true);
    lv_obj_t *lens = NULL;
    for(uint32_t i = 0; i < lv_obj_get_child_cnt(lv_layer_top()); i++) {
        lv_obj_t *c = lv_obj_get_child(lv_layer_top(), (int32_t)i);
        if(!lv_obj_has_flag(c, LV_OBJ_FLAG_HIDDEN)) lens = c;
    }
    int y0 = lens ? lens->coords.y1 : 0;
    lz_ui_key(LZ_K_DOWN, 0);
    lv_obj_update_layout(lv_layer_top());
    lv_obj_t *to = lz_nav_focus_obj();
    int moved = lens ? lens->coords.y1 - y0 : 0, way = to ? to->coords.y1 - y0 : 0;
    if(way < 0) { way = -way; moved = -moved; }       /* the list can have scrolled up under it */
    printf("info: %d of %d px\n", moved, way);
    check(moved > 0 && moved < way, "the lens is on its way before the first frame");
    lq_lens_set_animate(false);      /* the scroll tests compare pictures of a lens at rest */
    return g_fails;
}
