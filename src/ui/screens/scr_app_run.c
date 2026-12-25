/**
 * Screen of a running scripted app (API 0.2): a 24-row bar that belongs to the
 * OS, with the way out, and below it the app's canvas.
 *
 * The app itself runs in app_rt.c. A timer here pumps it, sends the areas it
 * changed through the normal display path, and passes input on.
 */
#include "../ui.h"
#include "../lq/lq.h"
#include "../../services/app_rt.h"
#include "../../services/appstore.h"
#include "../../services/debug_trace.h"

#define BAR_H (LZ_H - LZ_APP_H)

static lv_timer_t *g_pump;
static lv_obj_t   *g_view;           /* the canvas on the screen, NULL = not built */
static unsigned    g_view_run;       /* which run it shows */
static bool        g_starting;       /* waiting for the app before, or the App Store, to give memory back */
static uint32_t    g_wait_ms;        /* when it last had to */
static bool        g_failed;         /* the end was already shown */
static bool        g_leave;          /* leave with the next pump, outside of event handlers */

static bool active(void) { return S.view == LZ_V_LOCALAPP_RUN && S.local_app_run.scripted; }

/* dimensions of the picture, not of the data: LVGL copies the rows as they are */
static lv_img_dsc_t g_img;

static void pump(lv_timer_t *t)
{
    (void)t;
    lz_rt_poll();
    if(!active()) {                                  /* the screen is gone: wait for the task to end */
        lz_rt_stop();
        lz_rt_poll();
        if(lz_rt_state() != LZ_RT_OFF) return;
        lv_timer_del(g_pump);
        g_pump = NULL;
        if(S.view != LZ_V_LOCALAPP_RUN) lz_as_app_closed();      /* only now is its memory free again */
        return;
    }
    if(g_leave) { g_leave = false; lz_back(); return; }
    if(g_starting) {
        /* lz_as_app_opened() stopped a refresh of the list; its task takes a moment to go */
        if(lz_rt_state() != LZ_RT_OFF || lz_as_phase() != LZ_AS_IDLE) { g_wait_ms = lv_tick_get(); return; }
        if(lv_tick_elaps(g_wait_ms) < 50) return;
        g_starting = false;
        lz_rt_start(&S.local_app_sel, S.local_app_run.data_path, S.local_app_run.data_used_bytes);
    }
    if(lz_rt_wants_back()) { lz_back(); return; }
    if(lz_rt_state() == LZ_RT_ENDED) {
        if(!lz_rt_error()[0]) { lz_back(); return; }     /* app.exit() */
        if(!g_failed) { g_failed = true; lz_rebuild(); }
        return;
    }
    if(lz_rt_state() == LZ_RT_RUNNING && !g_view) lz_rebuild();
    if(!g_view) return;
    lv_area_t a[LZ_APP_DIRTY_MAX];
    int n = lz_rt_take_dirty(a, LZ_APP_DIRTY_MAX);
    for(int i = 0; i < n; i++) {
        lv_area_move(&a[i], 0, BAR_H);
        lv_obj_invalidate_area(g_view, &a[i]);
    }
    if(n) lv_refr_now(NULL);                         /* on the panel before the next frame changes it */
    lz_rt_frame_shown();
}

static void view_event(lv_event_t *e)
{
    static bool down;
    lv_event_code_t c = lv_event_get_code(e);
    if(c == LV_EVENT_DELETE) { if(lv_event_get_target(e) == g_view) g_view = NULL; return; }
    if(c != LV_EVENT_PRESSED && c != LV_EVENT_PRESSING && c != LV_EVENT_RELEASED && c != LV_EVENT_PRESS_LOST) return;
    lv_point_t p;
    static lv_point_t last;
    lv_indev_get_point(lv_indev_get_act(), &p);
    p.y -= BAR_H;
    if(c == LV_EVENT_PRESSED) { down = true; last = p; lz_rt_touch("down", p.x, p.y); }
    else if(!down) return;
    else if(c == LV_EVENT_PRESSING) {
        if(p.x != last.x || p.y != last.y) { last = p; lz_rt_touch("move", p.x, p.y); }
    } else { down = false; lz_rt_touch("up", p.x, p.y); }
}

static void leave(void) { g_leave = true; }

static void bar(lv_obj_t *root)
{
    lv_obj_t *b = lz_box(root);
    lv_obj_set_size(b, LZ_W, BAR_H);
    lv_obj_set_style_bg_color(b, lv_color_hex(0x14181D), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_t *back = lz_icon(b, LZ_I_CHEV_L, &lz_icons_18, lv_color_hex(0xF2F4F6));
    lv_obj_align(back, LV_ALIGN_LEFT_MID, 6, 0);
    lv_obj_t *t = lz_text(b, S.local_app_sel.name, LZ_F_BODY, lv_color_hex(0xF2F4F6));
    lv_obj_set_width(t, 230);
    lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
    lv_obj_align(t, LV_ALIGN_LEFT_MID, 30, 0);
    lv_obj_t *x = lz_text(b, "Close", LZ_F_BODY, lv_color_hex(0x9AA3AD));
    lv_obj_align(x, LV_ALIGN_RIGHT_MID, -10, 0);
    lz_on_click(b, leave);                           /* the whole bar is the way out */
}

static void failed(lv_obj_t *root)
{
    lv_obj_t *c = lz_box(root);
    lv_obj_set_size(c, LZ_W, LZ_APP_H);
    lv_obj_set_pos(c, 0, BAR_H);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(c, 14, 0);
    lv_obj_set_style_pad_row(c, 8, 0);
    lz_rt_stats_t st;
    lz_rt_stats(&st);
    lz_text(c, st.started ? "This app stopped" : "This app didn't start", LZ_F_TITLE, lv_color_hex(0xF2F4F6));
    lv_obj_t *e = lz_text(c, lz_rt_error(), LZ_F_BODY, lv_color_hex(0xE9B05F));
    lv_obj_set_width(e, lv_pct(100));
    lv_label_set_long_mode(e, LV_LABEL_LONG_WRAP);
    lv_obj_t *n = lz_text(c, "Messages and the rest of the device were not affected.", LZ_F_SMALL, lv_color_hex(0x9AA3AD));
    lv_obj_set_width(n, lv_pct(100));
    lv_label_set_long_mode(n, LV_LABEL_LONG_WRAP);
    lv_obj_t *b = lz_box(c);
    lv_obj_set_size(b, 110, 30);
    lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(b, LZ_STORE_BTN, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_center(lz_text(b, "Close", LZ_F_BODY, LZ_ON_MINT));
    lz_on_click(b, leave);
}

void lz_scr_app_run(lv_obj_t *root)
{
    if(!g_pump) g_pump = lv_timer_create(pump, 4, NULL);
    lv_obj_set_style_bg_color(root, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_img_src(root, NULL, 0);
    bar(root);
    if(g_failed) { failed(root); return; }
    const lv_color_t *px = lz_rt_canvas();
    if(!px || g_starting) {
        lv_obj_t *l = lz_text(root, "Starting...", LZ_F_BODY, lv_color_hex(0x9AA3AD));
        lv_obj_align(l, LV_ALIGN_CENTER, 0, BAR_H / 2);
        return;
    }
    g_img.header.cf = LV_IMG_CF_TRUE_COLOR;
    g_img.header.w = LZ_APP_W;
    g_img.header.h = LZ_APP_H;
    g_img.data_size = LZ_APP_W * LZ_APP_H * sizeof(lv_color_t);
    g_img.data = (const uint8_t *)px;
    lv_img_cache_invalidate_src(&g_img);
    g_view = lv_img_create(root);
    lv_img_set_src(g_view, &g_img);
    lv_obj_set_pos(g_view, 0, BAR_H);
    lv_obj_add_flag(g_view, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(g_view, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_GESTURE_BUBBLE | LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_add_event_cb(g_view, view_event, LV_EVENT_ALL, NULL);
    g_view_run = lz_rt_run_id();
}

/* every rebuild asks this first: also how the app learns that its screen is left,
 * by whatever way (back, lock, sleep) */
bool lz_app_run_keep(void)
{
    if(!active()) {
        if(g_pump) lz_rt_stop();
        g_starting = g_failed = g_leave = false;
        return false;
    }
    return g_view && g_view_run == lz_rt_run_id() && lz_rt_state() == LZ_RT_RUNNING;
}

/* lz_start_local_app() calls this before it opens the screen */
void lz_app_run_begin(void)
{
    lz_rt_stop();
    g_wait_ms = lv_tick_get() - 50;
    g_starting = true;
    g_failed = g_leave = false;
}

/* the app is still there for a moment after its screen is left */
bool lz_app_run_closing(void) { return g_pump != NULL; }

bool lz_app_run_key(lz_key_t k, char c)
{
    static const char *const names[] = { "up", "down", "left", "right", "ok" };
    if(!active()) return false;
    if(g_failed) {                                   /* any way of saying "ok" closes it */
        if(k == LZ_K_ENTER || k == LZ_K_BACK || k == LZ_K_DEL) lz_back();
        return true;
    }
    if(k == LZ_K_BACK) return false;                 /* the OS's own back always works */
    if(k <= LZ_K_ENTER) { lz_rt_key(names[k]); return true; }
    if(k == LZ_K_DEL) return lz_rt_key("back");      /* not taken: the OS goes back */
    char one[2] = { c, 0 };
    lz_rt_key(one);
    return true;
}
