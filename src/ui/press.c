/* What a finger is on lights up at touch-down, before it is known what the
 * touch will do. In a list that can scroll it first has to rest for a moment, or
 * every swipe would flash the row it starts on.
 *
 * It also tells a slide from a tap. LVGL only does where there is something to
 * scroll: in a list that fits on the screen, sliding over a row opened it.
 *
 * It hangs on the input driver's feedback hook, so rows need no callback of
 * their own. The light is drawn as part of the touched object, by a callback
 * that is only there meanwhile: showing it redraws that object and no more. */
#include "ui.h"
#include "lq/lq.h"

#define REST_MS      40
#define REST_PX      3
#define SLIDE_PX     15                  /* on the T-Deck a tap moves 0 to 2 px, hardly any touch 3 to 14 */
#define MAX_AREA     (LZ_W * LZ_H / 2)   /* a tap anywhere on the lock screen need not light all of it */

static lv_obj_t  *g_obj;                 /* touched; NULL = nothing (more) to light */
static bool       g_lit;
static uint32_t   g_since;
static lv_point_t g_from;                /* where the finger came down */
static bool       g_slid;                /* it was further away than SLIDE_PX since */

lv_obj_t *lz_press_lit(void) { return g_lit ? g_obj : NULL; }

/* Only while a touch is handled: a key, or code that sends an event, has nothing
 * to do with what the last finger did. */
bool lz_press_slid(void) { return g_slid && lv_indev_get_act() != NULL; }

static void draw_cb(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_target(e);
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    bool light = lq_look() != LQ_LOOK_OUTDOOR;
    d.bg_color = light ? lv_color_white() : lv_color_black();
    d.bg_opa = 36;
    int r = lz_nav_radius(obj);
    d.radius = r >= 0 ? r : lv_obj_get_style_radius(obj, LV_PART_MAIN);
    lv_draw_rect(lv_event_get_draw_ctx(e), &d, &obj->coords);
}

static void gone_cb(lv_event_t *e) { (void)e; g_obj = NULL; g_lit = false; }

static void drop(void)
{
    if(!g_obj) return;
    lv_obj_remove_event_cb(g_obj, gone_cb);
    if(g_lit) {
        lv_obj_remove_event_cb(g_obj, draw_cb);
        lv_obj_invalidate(g_obj);
    }
    g_obj = NULL;
    g_lit = false;
}

static void light(void)
{
    g_lit = true;
    lv_obj_add_event_cb(g_obj, draw_cb, LV_EVENT_DRAW_MAIN_END, NULL);
    lv_obj_invalidate(g_obj);
}

static bool in_a_list(const lv_obj_t *obj)
{
    for(lv_obj_t *p = lv_obj_get_parent(obj); p; p = lv_obj_get_parent(p))
        if(lv_obj_has_flag(p, LV_OBJ_FLAG_SCROLLABLE) &&
           (lv_obj_get_scroll_top(p) > 0 || lv_obj_get_scroll_bottom(p) > 0 ||
            lv_obj_get_scroll_left(p) > 0 || lv_obj_get_scroll_right(p) > 0)) return true;
    return false;
}

/* LVGL gives a touch to the innermost clickable object, and a plain LVGL object
 * is clickable: icons and text columns swallowed the taps meant for their row.
 * Call this at the end of the read callback: at touch-down it takes whatever
 * is not tappable itself, but lies in something that is, out of the way. */
void lz_press_aim(const lv_indev_t *indev, const lv_indev_data_t *data)
{
    if(!indev || data->state != LV_INDEV_STATE_PRESSED || indev->proc.state == LV_INDEV_STATE_PRESSED) return;
    lv_point_t p = data->point;
    g_from = p;              /* here, as LVGL sends PRESSED again when a row is rebuilt under the finger */
    g_slid = false;
    lv_obj_t *layers[] = { lv_layer_sys(), lv_layer_top(), lv_scr_act() }, *hit;
    for(int i = 0; i < 3; i++) {
        while((hit = lv_indev_search_obj(layers[i], &p)) != NULL) {
            lv_obj_t *o = hit;
            while(o && !lv_obj_has_flag(o, LZ_FLAG_TAPPABLE)) o = lv_obj_get_parent(o);
            if(!o || o == hit) return;
            lv_obj_clear_flag(hit, LV_OBJ_FLAG_CLICKABLE);
        }
    }
}

/* The driver's feedback_cb: LVGL calls it before it sends an event, for every
 * event while it handles the pointer. */
void lz_press_feedback(lv_indev_drv_t *drv, uint8_t code)
{
    (void)drv;
    int far = 0;
    if(code == LV_EVENT_PRESSING || code == LV_EVENT_RELEASED) {     /* a fast finger lifts without a PRESSING on its way */
        lv_point_t p;
        lv_indev_get_point(lv_indev_get_act(), &p);
        far = LV_MAX(LV_ABS(p.x - g_from.x), LV_ABS(p.y - g_from.y));
        if(far > SLIDE_PX) g_slid = true;
    }
    if(code == LV_EVENT_PRESSED) {
        lv_obj_t *obj = lv_indev_get_obj_act();
        drop();
        if(!obj || !lv_obj_has_flag(obj, LZ_FLAG_TAPPABLE)) return;
        if((int)lv_obj_get_width(obj) * lv_obj_get_height(obj) > MAX_AREA) return;
        g_obj = obj;
        g_since = lv_tick_get();
        lv_obj_add_event_cb(obj, gone_cb, LV_EVENT_DELETE, NULL);
        if(!in_a_list(obj)) light();
    } else if(!g_obj) {
        return;
    } else if(code == LV_EVENT_PRESSING) {
        if(g_slid || (!g_lit && far > REST_PX)) drop();
        else if(!g_lit && lv_tick_elaps(g_since) >= REST_MS) light();
    } else if(code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST || code == LV_EVENT_SCROLL_BEGIN) {
        drop();              /* before a list moves: its rows may be moved as pictures */
    }
}
