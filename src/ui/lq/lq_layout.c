/**
 * Laying out a new screen in one pass.
 *
 * LVGL lays out children before their parent and repeats until nothing changes.
 * A new screen needs 5-17 of those passes: a label that is 100 % of its parent
 * is first measured at a width of nothing, the width a growing column gets
 * arrives after its labels were laid out, and so on up the tree.
 *
 * Here every object gets its final size the first time: what is known from above
 * (pixels, percent, the share of a growing item) is set on the way down, what
 * depends on the content on the way up. Placing the children is still LVGL's own
 * code, and a normal pass follows that corrects whatever this one could not know.
 *
 * While a screen is built, style changes are not acted on one by one either:
 * everything is measured afterwards anyway.
 */
#include "lq.h"
#include "src/misc/lv_gc.h"

static bool g_building;
bool lq_building(void) { return g_building; }

void lq_build_begin(void) { g_building = true;  lv_obj_enable_style_refresh(false); }
void lq_build_end(void)   { g_building = false; lv_obj_enable_style_refresh(true); }

bool lq_part_begin(void)
{
    if(g_building) return false;
    lv_disp_enable_invalidation(NULL, false);
    lq_build_begin();
    return true;
}
void lq_part_end(bool mine, lv_obj_t *tree)
{
    if(!mine) return;
    lq_build_lay(tree);
    lq_build_end();
    lv_disp_enable_invalidation(NULL, true);
    lv_obj_invalidate(tree);
}

#define ST(o, prop) lv_obj_get_style_##prop(o, LV_PART_MAIN)
#define HIDES (LV_OBJ_FLAG_HIDDEN | LV_OBJ_FLAG_IGNORE_LAYOUT | LV_OBJ_FLAG_FLOATING)

static bool wide_open(const lv_obj_t *o) { return !o->w_layout && ST(o, width)  == LV_SIZE_CONTENT; }
static bool high_open(const lv_obj_t *o) { return !o->h_layout && ST(o, height) == LV_SIZE_CONTENT; }

/* min and max as LVGL does, for those in pixels */
static lv_coord_t clamp_px(lv_coord_t v, lv_coord_t min, lv_coord_t max)
{
    if(!LV_COORD_IS_SPEC(max)) v = LV_MIN(v, max);
    if(!LV_COORD_IS_SPEC(min)) v = LV_MAX(v, min);
    return v;
}

/* set the width and height that do not depend on o's content. A percentage of a
 * parent that is as big as its content is LVGL's special case: left to LVGL */
static void size_from_above(lv_obj_t *o)
{
    lv_obj_t *p = lv_obj_get_parent(o);
    if(!o->w_layout) {
        lv_coord_t v = ST(o, width);
        if(LV_COORD_IS_PCT(v)) v = wide_open(p) ? LV_SIZE_CONTENT : LV_COORD_GET_PCT(v) * lv_obj_get_content_width(p) / 100;
        if(v != LV_SIZE_CONTENT) lv_area_set_width(&o->coords, clamp_px(v, ST(o, min_width), ST(o, max_width)));
    }
    if(!o->h_layout) {
        lv_coord_t v = ST(o, height);
        if(LV_COORD_IS_PCT(v)) v = high_open(p) ? LV_SIZE_CONTENT : LV_COORD_GET_PCT(v) * lv_obj_get_content_height(p) / 100;
        if(v != LV_SIZE_CONTENT) lv_area_set_height(&o->coords, clamp_px(v, ST(o, min_height), ST(o, max_height)));
    }
}

static void lay(lv_obj_t *o);

/* what flex_update() in lv_flex.c will give the growing items of a line */
static void lay_growing(lv_obj_t *o, bool row, int32_t room)
{
    int32_t sum = 0;
    uint32_t n = lv_obj_get_child_cnt(o);
    for(uint32_t i = 0; i < n; i++) {
        lv_obj_t *c = lv_obj_get_child(o, (int32_t)i);
        if(!lv_obj_has_flag_any(c, HIDES)) sum += ST(c, flex_grow);
    }
    for(uint32_t i = 0; i < n; i++) {
        lv_obj_t *c = lv_obj_get_child(o, (int32_t)i);
        int32_t g = lv_obj_has_flag_any(c, HIDES) ? 0 : ST(c, flex_grow);
        if(!g) continue;
        int32_t s = room / sum * g;
        s = LV_CLAMP(row ? ST(c, min_width) : ST(c, min_height), s, row ? ST(c, max_width) : ST(c, max_height));
        sum -= g; room -= s;
        if(row) { c->w_layout = 1; lv_area_set_width(&c->coords, (lv_coord_t)s); }
        else    { c->h_layout = 1; lv_area_set_height(&c->coords, (lv_coord_t)s); }
        size_from_above(c);
        lay(c);
    }
}

/* o's size is known as far as it can be; lay out what is in it, then finish o */
static void lay(lv_obj_t *o)
{
    uint32_t n = lv_obj_get_child_cnt(o);
    uint32_t layout = n ? ST(o, layout) : 0;
    bool w_open = wide_open(o), h_open = high_open(o);

    if(lv_obj_has_class(o, &lv_label_class) && !n) {
        /* measured at its final width; and told so, for its dots. Dots it got before
         * it had a size are taken back (what leaving the mode does) */
        lv_label_t *l = (lv_label_t *)o;
        if(l->dot_end != LQ_NO_DOTS) { lv_label_set_long_mode(o, LV_LABEL_LONG_WRAP); l->long_mode = LV_LABEL_LONG_DOT; }
        o->layout_inv = 0;
        if(!lv_obj_refr_size(o)) lv_event_send(o, LV_EVENT_SIZE_CHANGED, &o->coords);
    } else if(!layout) {
        for(uint32_t i = 0; i < n; i++) { lv_obj_t *c = lv_obj_get_child(o, (int32_t)i); size_from_above(c); lay(c); }
        if(w_open || h_open) lv_obj_refr_size(o);
    } else {
        lv_flex_flow_t flow = ST(o, flex_flow);
        bool row = !(flow & _LV_FLEX_COLUMN);
        lv_coord_t gap = row ? ST(o, pad_column) : ST(o, pad_row);
        int32_t main = 0, cross = 0;
        bool grow = false;
        for(uint32_t i = 0; i < n; i++) {
            lv_obj_t *c = lv_obj_get_child(o, (int32_t)i);
            bool flows = !lv_obj_has_flag_any(c, HIDES);
            if(flows && ST(c, flex_grow)) { grow = true; main += gap; continue; }
            size_from_above(c);
            lay(c);
            if(flows) main += (row ? lv_obj_get_width(c) : lv_obj_get_height(c)) + gap;
        }
        if(main) main -= gap;
        if(grow) lay_growing(o, row, (row ? lv_obj_get_content_width(o) : lv_obj_get_content_height(o)) - main);
        if((w_open || h_open) && !(flow & LV_FLEX_FLOW_ROW_WRAP)) {
            for(uint32_t i = 0; i < n; i++) {
                lv_obj_t *c = lv_obj_get_child(o, (int32_t)i);
                if(!lv_obj_has_flag_any(c, HIDES)) cross = LV_MAX(cross, row ? lv_obj_get_height(c) : lv_obj_get_width(c));
            }
            lv_coord_t b = ST(o, border_width);
            if(w_open) lv_area_set_width(&o->coords, clamp_px((lv_coord_t)((row ? main : cross) + ST(o, pad_left) + ST(o, pad_right) + 2 * b),
                                                              ST(o, min_width), ST(o, max_width)));
            if(h_open) lv_area_set_height(&o->coords, clamp_px((lv_coord_t)((row ? cross : main) + ST(o, pad_top) + ST(o, pad_bottom) + 2 * b),
                                                               ST(o, min_height), ST(o, max_height)));
        }
    }
    lv_obj_refr_pos(o);
    /* o has its size: place the children that are aligned to it, or a share of it */
    for(uint32_t i = 0; i < n; i++) {
        lv_obj_t *c = lv_obj_get_child(o, (int32_t)i);
        c->layout_inv = 0;
        if((w_open && LV_COORD_IS_PCT(ST(c, width))) || (h_open && LV_COORD_IS_PCT(ST(c, height)))) lv_obj_refr_size(c);
        if(!layout || lv_obj_has_flag_any(c, HIDES)) lv_obj_refr_pos(c);
    }
    o->layout_inv = 0;
    if(layout) {
        lv_layout_dsc_t *l = &LV_GC_ROOT(_lv_layout_list)[layout - 1];
        l->cb(o, l->user_data);
    }
    if(!lq_plain(o)) lv_obj_refresh_ext_draw_size(o);
}

void lq_build_lay(lv_obj_t *tree)
{
    size_from_above(tree);
    lay(tree);
    lv_obj_t *p = lv_obj_get_parent(tree);
    if(p) lv_obj_mark_layout_as_dirty(p);       /* it places the tree; and LVGL looks at the rest once more */
}
