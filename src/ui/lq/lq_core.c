/**
 * Liquid UI core: looks, inks, backdrop, glass panels, focus lens, tile palette.
 * See lq.h. The glass trick (spec §3): the wallpaper is screen-fixed, so a
 * glass panel at (x,y,w,h) draws the PRE-BLURRED wallpaper's pixels at the
 * same screen position, clipped to its rounded rect. Nothing blurs at runtime.
 */
#include "lq.h"
#include "assets/lq_wallpapers.h"
#include <string.h>

/* ---------------- looks ---------------- */

static lq_look_t g_look = LQ_LOOK_GLASS;
static lq_wp_t   g_wp   = LQ_WP_APP;

lq_look_t lq_look(void) { return g_look; }
void lq_set_look(lq_look_t look)
{
    if(look < LQ_LOOK_GLASS || look > LQ_LOOK_OUTDOOR) look = LQ_LOOK_GLASS;
    g_look = look;
}
bool lq_reduce_motion(void) { return g_look != LQ_LOOK_GLASS; }

/* ---------------- inks ---------------- */

lv_color_t lq_ink(lq_ink_t ink)
{
    if(g_look == LQ_LOOK_OUTDOOR)
        return ink == LQ_INK_DANGER ? lv_color_hex(0xB00020) : LQ_C_OUT_TEXT;
    switch(ink) {
        case LQ_INK_MESH:      return LQ_C_MESH;
        case LQ_INK_MESH_SOFT: return LQ_C_MESH_SOFT;
        case LQ_INK_CORE:      return LQ_C_CORE;
        case LQ_INK_DANGER:    return LQ_C_DANGER_TEXT;
        case LQ_INK_MUTED:
        case LQ_INK_PRIMARY:
        default:               return LQ_C_TEXT;
    }
}

lv_opa_t lq_ink_opa(lq_ink_t ink)
{
    if(ink != LQ_INK_MUTED) return LV_OPA_COVER;
    return g_look == LQ_LOOK_OUTDOOR ? 200 : LQ_OPA_TEXT_MUTED;
}

lv_obj_t *lq_label(lv_obj_t *parent, const char *text, const lv_font_t *font, lq_ink_t ink)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, text ? text : "");
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lq_ink(ink), 0);
    lv_obj_set_style_text_opa(l, lq_ink_opa(ink), 0);
    return l;
}

lv_obj_t *lq_icon(lv_obj_t *parent, const char *glyph, const lv_font_t *icon_font, lq_ink_t ink)
{
    return lq_label(parent, glyph, icon_font, ink);
}

lv_color_t lq_net_color(lq_net_t net)
{
    if(net == LQ_NET_MC) return LQ_C_CORE;
    if(net == LQ_NET_MT) return LQ_C_MESH;
    return lv_color_hex(0x8A93A8);
}

/* ---------------- backdrop ---------------- */

static const lv_img_dsc_t *wp_sharp(void) { return g_wp == LQ_WP_HOME ? &lq_wp_home : &lq_wp_app; }
static const lv_img_dsc_t *wp_blur(void)  { return g_wp == LQ_WP_HOME ? &lq_wp_home_blur : &lq_wp_app_blur; }

void lq_paint_root(lv_obj_t *root, lq_wp_t wp)
{
    g_wp = wp;
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    if(g_look == LQ_LOOK_OUTDOOR) {
        lv_obj_set_style_bg_color(root, LQ_C_OUT_BG, 0);
        lv_obj_set_style_bg_img_src(root, NULL, 0);
    } else if(g_look == LQ_LOOK_SOLID) {
        lv_obj_set_style_bg_color(root, LQ_C_BG_BASE, 0);
        lv_obj_set_style_bg_img_src(root, NULL, 0);
    } else {
        lv_obj_set_style_bg_color(root, LQ_C_BG_BASE, 0);
        lv_obj_set_style_bg_img_src(root, wp_sharp(), 0);
        lv_obj_set_style_bg_img_opa(root, LV_OPA_COVER, 0);
    }
}

/* ---------------- glass ---------------- */

static void tint_of(lq_tint_t t, lv_color_t *c, lv_opa_t *o)
{
    switch(t) {
        case LQ_GLASS_LIGHT:  *c = LQ_C_GLASS_LIGHT;  *o = LQ_OPA_GLASS_LIGHT;  break;
        case LQ_GLASS_DARKER: *c = LQ_C_GLASS_DARKER; *o = LQ_OPA_GLASS_DARKER; break;
        case LQ_GLASS_DARK:
        default:              *c = LQ_C_GLASS_DARK;   *o = LQ_OPA_GLASS_DARK;   break;
    }
}

/* DRAW_MAIN_BEGIN runs before the object's own background: lay down the blurred
 * wallpaper under the object, clipped to its rounded rect. */
static void glass_backdrop_cb(lv_event_t *e)
{
    if(g_look != LQ_LOOK_GLASS) return;
    lv_obj_t *obj = lv_event_get_target(e);
    lv_draw_ctx_t *dc = lv_event_get_draw_ctx(e);
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    lv_area_t clip;
    if(!_lv_area_intersect(&clip, dc->clip_area, &a)) return;

    const lv_area_t *old_clip = dc->clip_area;
    dc->clip_area = &clip;
    lv_draw_mask_radius_param_t mp;
    lv_draw_mask_radius_init(&mp, &a, lv_obj_get_style_radius(obj, LV_PART_MAIN), false);
    int16_t mid = lv_draw_mask_add(&mp, NULL);

    lv_draw_img_dsc_t d;
    lv_draw_img_dsc_init(&d);
    d.opa = lv_obj_get_style_opa_recursive(obj, LV_PART_MAIN);
    lv_area_t scr = { 0, 0, 319, 239 };      /* screen-fixed: same pixels as the wallpaper */
    lv_draw_img(dc, &d, &scr, wp_blur());

    lv_draw_mask_free_param(&mp);
    lv_draw_mask_remove_id(mid);
    dc->clip_area = old_clip;
}

/* DRAW_MAIN_END: the 1px top inner highlight, inset by the radius */
static void glass_hilite_cb(lv_event_t *e)
{
    if(g_look == LQ_LOOK_OUTDOOR) return;
    lv_obj_t *obj = lv_event_get_target(e);
    lv_draw_ctx_t *dc = lv_event_get_draw_ctx(e);
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    lv_coord_t r = lv_obj_get_style_radius(obj, LV_PART_MAIN);
    lv_coord_t h = lv_area_get_height(&a), w = lv_area_get_width(&a);
    if(r > h / 2) r = h / 2;
    if(r > w / 2) r = w / 2;
    lv_area_t line = { a.x1 + r, a.y1 + 1, a.x2 - r, a.y1 + 1 };
    if(line.x2 <= line.x1) return;
    lv_draw_rect_dsc_t rd;
    lv_draw_rect_dsc_init(&rd);
    rd.bg_color = LQ_C_WHITE;
    rd.bg_opa = (lv_opa_t)((LQ_OPA_GLASS_HILITE * lv_obj_get_style_opa_recursive(obj, LV_PART_MAIN)) >> 8);
    lv_draw_rect(dc, &rd, &line);
}

void lq_glass_apply(lv_obj_t *obj, lq_tint_t tint, lv_coord_t radius)
{
    lv_color_t c; lv_opa_t o;
    tint_of(tint, &c, &o);
    lv_obj_set_style_radius(obj, radius, 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    if(g_look == LQ_LOOK_OUTDOOR) {
        lv_obj_set_style_bg_color(obj, LQ_C_OUT_BG, 0);
        lv_obj_set_style_border_color(obj, LQ_C_OUT_TEXT, 0);
        lv_obj_set_style_border_opa(obj, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(obj, LQ_OUT_BORDER_W, 0);
    } else {
        if(g_look == LQ_LOOK_SOLID) {
            lv_obj_set_style_bg_color(obj, lv_color_mix(c, LQ_C_BG_BASE, o), 0);  /* pre-blended, opaque */
        } else {
            lv_obj_set_style_bg_color(obj, c, 0);
            lv_obj_set_style_bg_opa(obj, o, 0);
        }
        lv_obj_set_style_border_color(obj, LQ_C_WHITE, 0);
        lv_obj_set_style_border_opa(obj, LQ_OPA_GLASS_EDGE, 0);
        lv_obj_set_style_border_width(obj, 1, 0);
    }
    lv_obj_add_event_cb(obj, glass_backdrop_cb, LV_EVENT_DRAW_MAIN_BEGIN, NULL);
    lv_obj_add_event_cb(obj, glass_hilite_cb, LV_EVENT_DRAW_MAIN_END, NULL);
}

lv_obj_t *lq_glass(lv_obj_t *parent, lq_tint_t tint, lv_coord_t radius)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lq_glass_apply(o, tint, radius);
    return o;
}

/* ---------------- focus lens ---------------- */

static lv_obj_t  *g_lens;
static lv_obj_t  *g_lens_target;
static lv_coord_t g_lens_r;
static bool       g_lens_shown;
static lv_obj_t  *g_lens_obj;      /* committed target, valid until lq_lens_detach() */
static bool       g_lens_animate = true;

void lq_lens_set_animate(bool on) { g_lens_animate = on; }

static void lens_target_del_cb(lv_event_t *e)
{
    if(lv_event_get_target(e) == g_lens_obj) g_lens_obj = NULL;
}

void lq_lens_target(lv_obj_t *obj, lv_coord_t radius)
{
    g_lens_target = obj;
    g_lens_r = radius;
}

static void lens_style(void)
{
    lv_obj_set_style_radius(g_lens, g_lens_r, 0);
    lv_obj_set_style_bg_opa(g_lens, LV_OPA_COVER, 0);
    lv_obj_set_style_shadow_width(g_lens, 0, 0);
    if(g_look == LQ_LOOK_OUTDOOR) {
        lv_obj_set_style_bg_color(g_lens, LQ_C_OUT_HILITE, 0);
        lv_obj_set_style_bg_opa(g_lens, 90, 0);
        lv_obj_set_style_border_color(g_lens, LQ_C_OUT_TEXT, 0);
        lv_obj_set_style_border_width(g_lens, LQ_OUT_BORDER_W, 0);
        lv_obj_set_style_border_opa(g_lens, LV_OPA_COVER, 0);
        return;
    }
    lv_obj_set_style_bg_color(g_lens, LQ_C_WHITE, 0);
    lv_obj_set_style_bg_opa(g_lens, 38, 0);                 /* fill white 15% */
    lv_obj_set_style_border_color(g_lens, LQ_C_WHITE, 0);
    lv_obj_set_style_border_opa(g_lens, 230, 0);            /* 1px inner ring 90% */
    lv_obj_set_style_border_width(g_lens, 1, 0);
    if(g_look == LQ_LOOK_GLASS) {                           /* 11px teal glow 45% */
        lv_obj_set_style_shadow_color(g_lens, LQ_C_MESH, 0);
        lv_obj_set_style_shadow_width(g_lens, 11, 0);
        lv_obj_set_style_shadow_opa(g_lens, 115, 0);
    }
}

static void anim_x(void *o, int32_t v) { lv_obj_set_x(o, v); }
static void anim_y(void *o, int32_t v) { lv_obj_set_y(o, v); }
static void anim_w(void *o, int32_t v) { lv_obj_set_width(o, v); }
static void anim_h(void *o, int32_t v) { lv_obj_set_height(o, v); }

static void lens_anim(lv_anim_exec_xcb_t cb, int32_t from, int32_t to)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, g_lens);
    lv_anim_set_exec_cb(&a, cb);
    lv_anim_set_values(&a, from, to);
    lv_anim_set_time(&a, LQ_MOTION_FAST);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_start(&a);
}

void lq_lens_hide(void)
{
    g_lens_target = NULL;
    g_lens_obj = NULL;                 /* also cancels a pending target */
    if(g_lens) {
        lv_anim_del(g_lens, NULL);
        lv_obj_add_flag(g_lens, LV_OBJ_FLAG_HIDDEN);
    }
    g_lens_shown = false;
}

void lq_lens_detach(void) { g_lens_obj = NULL; }

void lq_lens_sync(void)
{
    if(!g_lens || !g_lens_obj || !g_lens_shown) return;
    lv_area_t a;
    lv_obj_get_coords(g_lens_obj, &a);
    lv_anim_del(g_lens, NULL);
    lv_obj_set_pos(g_lens, a.x1, a.y1);
    lv_obj_set_size(g_lens, lv_area_get_width(&a), lv_area_get_height(&a));
}

void lq_lens_commit(void)
{
    lv_obj_t *t = g_lens_target;
    g_lens_target = NULL;
    g_lens_obj = t;
    if(t) lv_obj_add_event_cb(t, lens_target_del_cb, LV_EVENT_DELETE, NULL);
    if(!t) { lq_lens_hide(); return; }
    if(!g_lens) {
        g_lens = lv_obj_create(lv_layer_top());
        lv_obj_remove_style_all(g_lens);
        lv_obj_clear_flag(g_lens, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(g_lens, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_update_layout(t);
    lv_area_t a;
    lv_obj_get_coords(t, &a);
    lens_style();
    lv_coord_t x = a.x1, y = a.y1, w = lv_area_get_width(&a), h = lv_area_get_height(&a);
    lv_anim_del(g_lens, NULL);
    if(!g_lens_shown || !g_lens_animate || lq_reduce_motion()) {
        lv_obj_set_pos(g_lens, x, y);
        lv_obj_set_size(g_lens, w, h);
    } else {
        lens_anim(anim_x, lv_obj_get_x(g_lens), x);
        lens_anim(anim_y, lv_obj_get_y(g_lens), y);
        lens_anim(anim_w, lv_obj_get_width(g_lens), w);
        lens_anim(anim_h, lv_obj_get_height(g_lens), h);
    }
    lv_obj_clear_flag(g_lens, LV_OBJ_FLAG_HIDDEN);
    g_lens_shown = true;
}

/* ---------------- tile palette ---------------- */

static const uint32_t TILE_PAIRS[LQ_TILE__COUNT][2] = {
    [LQ_TILE_TEAL]   = { 0x2FE0B4, 0x0E9479 },
    [LQ_TILE_CYAN]   = { 0x38D3E6, 0x0B87A8 },
    [LQ_TILE_PURPLE] = { 0x9C84FF, 0x6247DB },
    [LQ_TILE_VIOLET] = { 0xB592FF, 0x7650D6 },
    [LQ_TILE_BLUE]   = { 0x52B4FF, 0x1F6BDB },
    [LQ_TILE_ORANGE] = { 0xFF9E57, 0xE05A26 },
    [LQ_TILE_RED]    = { 0xFF6E73, 0xD23748 },
    [LQ_TILE_SLATE]  = { 0x8C93AA, 0x4F566B },
    [LQ_TILE_GLASS]  = { 0x434B60, 0x272D3D },
    [LQ_TILE_AMBER]  = { 0xC79A45, 0x8A6420 },
    [LQ_TILE_GREEN]  = { 0x6EE07E, 0x2E9E4A },
    [LQ_TILE_PINK]   = { 0xFF7DC2, 0xCE3E88 },
};

void lq_tile_colors(lq_tile_color_t c, lv_color_t *top, lv_color_t *bottom)
{
    if(c < 0 || c >= LQ_TILE__COUNT) c = LQ_TILE_SLATE;
    *top = lv_color_hex(TILE_PAIRS[c][0]);
    *bottom = lv_color_hex(TILE_PAIRS[c][1]);
}

lv_color_t lq_tile_pastel(lq_tile_color_t c)
{
    lv_color_t t, b;
    lq_tile_colors(c, &t, &b);
    return lv_color_mix(t, LQ_C_WHITE, 90);     /* ~35% color, 65% white */
}

lq_tile_color_t lq_tile_for_hue(int hue)
{
    if(hue < 0)    return LQ_TILE_SLATE;
    hue %= 360;
    if(hue < 16)   return LQ_TILE_RED;
    if(hue < 46)   return LQ_TILE_ORANGE;
    if(hue < 76)   return LQ_TILE_AMBER;
    if(hue < 151)  return LQ_TILE_GREEN;
    if(hue < 186)  return LQ_TILE_TEAL;
    if(hue < 216)  return LQ_TILE_CYAN;
    if(hue < 251)  return LQ_TILE_BLUE;
    if(hue < 291)  return LQ_TILE_PURPLE;
    if(hue < 331)  return LQ_TILE_VIOLET;
    if(hue < 346)  return LQ_TILE_PINK;
    return LQ_TILE_RED;
}

void lq_lens_flush(void)
{
    if(g_lens_target) lq_lens_commit();
}
