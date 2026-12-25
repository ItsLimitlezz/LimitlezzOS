/**
 * Liquid UI core: looks, inks, backdrop, glass panels, focus lens, tile palette.
 * See lq.h. The glass trick (spec §3): the wallpaper is screen-fixed, so a
 * glass panel at (x,y,w,h) draws the PRE-BLURRED wallpaper's pixels at the
 * same screen position, clipped to its rounded rect. Nothing blurs at runtime.
 */
#include "lq.h"
#include "assets/lq_wallpapers.h"
#include "../scroller.h"
#include "../ui.h"
#include <stdlib.h>
#include <string.h>
#ifdef LZ_TARGET_TDECK
#include "esp_heap_caps.h"
#endif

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

/* ---------------- objects ----------------
 * Most objects of a screen only hold others in place, or are labels without a
 * background. LVGL still looks up some 25 style properties of each in every band
 * of every frame to find that out. These two classes know it from the kinds of
 * properties their styles hold, and are never scrollable (clearing that flag
 * afterwards costs a scrollbar calculation). */
#define GROUP(prop) (1 << ((prop) >> 4))       /* as _lv_style_get_prop_group() */
#define HAS_BOX (GROUP(LV_STYLE_BG_COLOR) | GROUP(LV_STYLE_BORDER_COLOR) | GROUP(LV_STYLE_SHADOW_WIDTH))
#define HAS_PAD  GROUP(LV_STYLE_PAD_TOP)       /* and clip_corner */
static bool has_style(const lv_obj_t *o, unsigned groups)
{
    for(uint32_t i = 0; i < o->style_cnt; i++) if(o->styles[i].style->has_group & groups) return true;
    return false;
}

static void never_scrolls(const lv_obj_class_t *c, lv_obj_t *o) { (void)c; o->flags &= ~LV_OBJ_FLAG_SCROLLABLE; }

static void obj_event(const lv_obj_class_t *c, lv_event_t *e);
static const lv_obj_class_t obj_class = {
    .constructor_cb = never_scrolls, .event_cb = obj_event, .base_class = &lv_obj_class,
    .instance_size = sizeof(lv_obj_t),
};
/* a label that remembers how big its text is: LVGL asks for that five times or
 * more per label of a new screen, and measuring looks up every letter */
typedef struct {
    lv_label_t  l;
    uint32_t    key;         /* of the text, font and spacing it was measured for */
    lv_coord_t  w;           /* and the width it may take */
    lv_point_t  size;
} label_t;
static void label_event(const lv_obj_class_t *c, lv_event_t *e);
static const lv_obj_class_t label_class = {
    .constructor_cb = never_scrolls, .event_cb = label_event, .base_class = &lv_label_class,
    .width_def = LV_SIZE_CONTENT, .height_def = LV_SIZE_CONTENT, .instance_size = sizeof(label_t),
};

static void obj_event(const lv_obj_class_t *c, lv_event_t *e)
{
    (void)c;
    lv_event_code_t code = lv_event_get_code(e);
    if((code == LV_EVENT_DRAW_MAIN || code == LV_EVENT_DRAW_POST) && !has_style(lv_event_get_target(e), HAS_BOX)) return;
    lv_obj_event_base(&obj_class, e);
}

/* as LV_EVENT_GET_SELF_SIZE in lv_label.c */
static lv_point_t text_size(lv_obj_t *o)
{
    label_t *l = (label_t *)o;
    const lv_font_t *font = lv_obj_get_style_text_font(o, LV_PART_MAIN);
    lv_coord_t ls = lv_obj_get_style_text_letter_space(o, LV_PART_MAIN);
    lv_coord_t w = lv_obj_get_style_width(o, LV_PART_MAIN) == LV_SIZE_CONTENT && !o->w_layout ? LV_COORD_MAX : lv_obj_get_content_width(o);
    uint32_t key = ((uint32_t)(uintptr_t)font ^ (uint32_t)ls ^ (uint32_t)l->l.expand << 8) * 16777619u + 2166136261u;
    for(const char *p = l->l.text; p && *p; p++) key = (key ^ (uint8_t)*p) * 16777619u;
    key |= 1;                /* 0: never measured */
    if(l->key == key && l->w == w) return l->size;
    lv_txt_get_size(&l->size, l->l.text, font, ls, lv_obj_get_style_text_line_space(o, LV_PART_MAIN), w,
                    l->l.expand ? LV_TEXT_FLAG_EXPAND : LV_TEXT_FLAG_NONE);
    l->key = key;
    l->w = w;
    return l->size;
}

/* the text, style or size changed: LVGL measures the text for its dots and
 * animations. Most labels have neither. */
static bool label_settled(lv_obj_t *o)
{
    lv_label_t *l = (lv_label_t *)o;
    if(l->recolor || l->dot_end != LQ_NO_DOTS) return false;
    if(l->long_mode == LV_LABEL_LONG_WRAP || l->long_mode == LV_LABEL_LONG_CLIP) return true;
    return l->long_mode == LV_LABEL_LONG_DOT
           && text_size(o).y <= lv_font_get_line_height(lv_obj_get_style_text_font(o, LV_PART_MAIN));
}

static void label_event(const lv_obj_class_t *c, lv_event_t *e)
{
    (void)c;
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t *o = lv_event_get_target(e);
    lv_label_t *l = (lv_label_t *)o;
    if(code == LV_EVENT_GET_SELF_SIZE && !l->recolor) {
        lv_point_t *p = lv_event_get_param(e), s = text_size(o);
        p->x = LV_MAX(p->x, s.x);
        p->y = LV_MAX(p->y, s.y);
        return;
    }
    if((code == LV_EVENT_SIZE_CHANGED || code == LV_EVENT_STYLE_CHANGED) && label_settled(o)) {
        if(lv_obj_event_base(&lv_label_class, e) != LV_RES_OK) return;
        lv_obj_refresh_self_size(o);
        lv_obj_invalidate(o);
        return;
    }
    if((code != LV_EVENT_DRAW_MAIN && code != LV_EVENT_DRAW_POST) || has_style(o, HAS_BOX | HAS_PAD)
       || l->long_mode == LV_LABEL_LONG_SCROLL || l->long_mode == LV_LABEL_LONG_SCROLL_CIRCULAR) {
        lv_obj_event_base(&label_class, e);
        return;
    }
    if(code == LV_EVENT_DRAW_POST) return;
    /* the text only: what lv_label.c does, for the long modes that do not move */
    lv_draw_ctx_t *dc = lv_event_get_draw_ctx(e);
    lv_draw_label_dsc_t d;
    lv_draw_label_dsc_init(&d);
    if(l->recolor) d.flag |= LV_TEXT_FLAG_RECOLOR;
    if(l->expand) d.flag |= LV_TEXT_FLAG_EXPAND;
    if(!o->w_layout && lv_obj_get_style_width(o, LV_PART_MAIN) == LV_SIZE_CONTENT) d.flag |= LV_TEXT_FLAG_FIT;
    lv_obj_init_draw_label_dsc(o, LV_PART_MAIN, &d);
    lv_bidi_calculate_align(&d.align, &d.bidi_dir, l->text);
    /* the box LVGL draws for a letter the font lacks ends one row below the text.
     * LVGL skips a label that is outside the clip area, and with it that row when a
     * band, or a piece the scroll compositor draws, starts right there */
    lv_area_t a = o->coords;
    a.y2++;
    lv_draw_label(dc, &d, &a, l->text, NULL);
}

static lv_obj_t *create(const lv_obj_class_t *c, lv_obj_t *parent)
{
    lv_obj_t *o = lv_obj_class_create_obj(c, parent);
    lv_obj_class_init_obj(o);
    if(lq_building()) lv_obj_enable_style_refresh(false);     /* it was switched on again */
    return o;
}
lv_obj_t *lq_obj(lv_obj_t *parent) { return create(&obj_class, parent); }
lv_obj_t *lq_label_create(lv_obj_t *parent) { return create(&label_class, parent); }

bool lq_plain(const lv_obj_t *o)
{
    return o->class_p == &obj_class && !has_style(o, GROUP(LV_STYLE_OUTLINE_WIDTH) | GROUP(LV_STYLE_SHADOW_WIDTH) | GROUP(LV_STYLE_TRANSFORM_WIDTH));
}

void lq_label_dots(lv_obj_t *o)
{
    if(!lq_building()) { lv_label_set_long_mode(o, LV_LABEL_LONG_DOT); return; }
    ((lv_label_t *)o)->long_mode = LV_LABEL_LONG_DOT;         /* applied when it gets its size */
}

/* lv_label_set_text() for a label that has no size yet: does not measure it */
static void first_text(lv_obj_t *o, const char *text)
{
    lv_label_t *l = (lv_label_t *)o;
    size_t n = strlen(text) + 1;
    char *p = lv_mem_realloc(l->text, n);
    LV_ASSERT_MALLOC(p);
    if(!p) return;
    memcpy(p, text, n);
    l->text = p;
}

lv_obj_t *lq_label_text(lv_obj_t *parent, const char *text)
{
    lv_obj_t *o = lq_label_create(parent);
    if(lq_building()) first_text(o, text);
    else lv_label_set_text(o, text);
    return o;
}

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
    lv_obj_t *l = lq_label_text(parent, text ? text : "");
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lq_ink(ink), 0);
    lv_obj_set_style_text_opa(l, lq_ink_opa(ink), 0);
    return l;
}

void lq_label_set(lv_obj_t *label, const char *text)
{
    if(strcmp(text, lv_label_get_text(label)) != 0) lv_label_set_text(label, text);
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

static void tint_of(lq_tint_t t, lv_color_t *c, lv_opa_t *o)
{
    switch(t) {
        case LQ_GLASS_LIGHT:  *c = LQ_C_GLASS_LIGHT;  *o = LQ_OPA_GLASS_LIGHT;  break;
        case LQ_GLASS_DARKER: *c = LQ_C_GLASS_DARKER; *o = LQ_OPA_GLASS_DARKER; break;
        case LQ_GLASS_DARK:
        default:              *c = LQ_C_GLASS_DARK;   *o = LQ_OPA_GLASS_DARK;   break;
    }
}

/* The wallpapers are read on every redraw, so they are copied from flash (QIO,
 * 4 bits per clock) to PSRAM (octal DDR, 16 bits per clock) after boot: 600 KB.
 * An image that cannot be copied is simply drawn from flash. */
static const lv_img_dsc_t *const WP_ROM[4] = { &lq_wp_app, &lq_wp_app_blur, &lq_wp_home, &lq_wp_home_blur };
static lv_img_dsc_t g_wp_img[4];

/* the blurred pair with each glass tint already mixed in (900 KB of PSRAM), so
 * the body of a panel is one row copy instead of a copy plus a per-pixel blend */
#define TINTS 3
static lv_color_t *g_wp_tinted[2][TINTS];

static void *wp_alloc(size_t n)
{
#ifdef LZ_TARGET_TDECK
    return heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
#else
    return malloc(n);
#endif
}

/* the same arithmetic as LVGL's translucent fill (fill_normal in
 * lv_draw_sw_blend.c), so the result is the same to the last bit */
static void tint_px(lv_color_t *out, const lv_color_t *in, uint32_t n, lv_color_t c, lv_opa_t opa)
{
    uint16_t pm[3];
#if LV_COLOR_MIX_ROUND_OFS == 0 && LV_COLOR_DEPTH == 16
    opa = (lv_opa_t)(((opa + 4) >> 3) << 3);
#endif
    lv_color_premult(c, opa, pm);
    for(uint32_t i = 0; i < n; i++) out[i] = lv_color_mix_premult(pm, in[i], 255 - opa);
}

/* In small steps, so the screen is up long before this is finished. */
bool lq_wallpaper_step(void)
{
    static int step;
    if(step < 4) {
        size_t n = WP_ROM[step]->data_size;
        if(!g_wp_img[step].data) g_wp_img[step] = *WP_ROM[step];
        uint8_t *p = (uint8_t *)wp_alloc(n);
        if(p) {
            memcpy(p, WP_ROM[step]->data, n);
            g_wp_img[step].data = p;
            lv_img_cache_invalidate_src(&g_wp_img[step]);
        }
    } else if(step < 4 + 2 * TINTS) {
        int w = (step - 4) / TINTS, t = (step - 4) % TINTS;
        const lv_img_dsc_t *blur = &g_wp_img[w * 2 + 1];
        lv_color_t c; lv_opa_t o;
        tint_of((lq_tint_t)t, &c, &o);
        lv_color_t *p = (lv_color_t *)wp_alloc(blur->data_size);
        if(p) tint_px(p, (const lv_color_t *)blur->data, blur->data_size / sizeof(lv_color_t), c, o);
        g_wp_tinted[w][t] = p;
    } else return false;
    step++;
    return true;
}

/* until a copy exists the wallpaper is drawn from flash */
static const lv_img_dsc_t *wp_get(int i)
{
    if(!g_wp_img[i].data) g_wp_img[i] = *WP_ROM[i];
    return &g_wp_img[i];
}
static const lv_img_dsc_t *wp_sharp(void) { return wp_get(g_wp == LQ_WP_HOME ? 2 : 0); }
static const lv_img_dsc_t *wp_blur(void)  { return wp_get(g_wp == LQ_WP_HOME ? 3 : 1); }

/* the full-screen pictures a panel can show, for the scroll compositor */
const lv_color_t *lq_bg_pixels(int bg)
{
    if(bg < 2) return (const lv_color_t *)(bg ? wp_blur() : wp_sharp())->data;
    return bg - 2 < TINTS ? g_wp_tinted[g_wp == LQ_WP_HOME][bg - 2] : NULL;
}

/* ---- what later glass will hide ----
 * A panel is opaque in every look (in Glass it repaints the blurred wallpaper),
 * so whatever lies under it is not worth drawing: on a list screen that is most
 * of the wallpaper. The glass objects alive are kept here for that. */
#define GLASS_MAX 48
static lv_obj_t *g_glass[GLASS_MAX];
static int       g_glass_n;

static void glass_del_cb(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_target(e);
    for(int i = 0; i < g_glass_n; i++)
        if(g_glass[i] == obj) { g_glass[i] = g_glass[--g_glass_n]; return; }
}

/* cut `a` out of the n rectangles in r; a list that would get too long stays */
#define PIECES_MAX 24
static int cut(lv_area_t *r, int n, const lv_area_t *a)
{
    for(int i = n - 1; i >= 0; i--) {
        lv_area_t c, o = r[i];
        if(n + 3 > PIECES_MAX || !_lv_area_intersect(&c, &o, a)) continue;
        r[i] = r[--n];
        if(o.y1 < c.y1) r[n++] = (lv_area_t){ o.x1, o.y1, o.x2, c.y1 - 1 };
        if(o.y2 > c.y2) r[n++] = (lv_area_t){ o.x1, c.y2 + 1, o.x2, o.y2 };
        if(o.x1 < c.x1) r[n++] = (lv_area_t){ o.x1, c.y1, c.x1 - 1, c.y2 };
        if(o.x2 > c.x2) r[n++] = (lv_area_t){ c.x2 + 1, c.y1, o.x2, c.y2 };
    }
    return n;
}

/* the object right below the root that holds obj */
static lv_obj_t *top_of(lv_obj_t *obj, lv_obj_t *root)
{
    lv_obj_t *p;
    while(obj && (p = lv_obj_get_parent(obj)) != root) obj = p;
    return obj;
}

/* the parts of clip where something drawn by obj stays visible. obj is the root,
 * or a glass panel: that one is hidden only by glass in later children of the root
 * (the header over the list). */
static int visible_parts(lv_obj_t *obj, const lv_area_t *clip, lv_area_t *out)
{
    lv_obj_t *root = lv_obj_get_screen(obj);
    lv_obj_t *mine = obj == root ? NULL : top_of(obj, root);
    int n = 1;
    out[0] = *clip;
    for(int i = 0; i < g_glass_n && n; i++) {
        lv_obj_t *g = g_glass[i];
        lv_area_t a, c;
        lv_obj_get_coords(g, &a);
        lv_coord_t w = lv_area_get_width(&a), h = lv_area_get_height(&a);
        if(g == obj || w < 60 || !_lv_area_intersect(&c, &a, clip)) continue;
        if(mine) {
            lv_obj_t *t = top_of(g, root);
            if(!t || t == mine || lv_obj_get_index(t) < lv_obj_get_index(mine)) continue;
        }
        bool shown = !lv_obj_has_flag(g, LV_OBJ_FLAG_HIDDEN)
                     && lv_obj_get_style_opa_recursive(g, LV_PART_MAIN) == LV_OPA_COVER
                     && (g_look == LQ_LOOK_GLASS || lv_obj_get_style_bg_opa(g, LV_PART_MAIN) == LV_OPA_COVER);
        lv_obj_t *p = g;
        while(shown && (p = lv_obj_get_parent(p)) != NULL) {
            shown = !lv_obj_has_flag(p, LV_OBJ_FLAG_HIDDEN);
            if(!lv_obj_has_flag(p, LV_OBJ_FLAG_OVERFLOW_VISIBLE)) shown = shown && _lv_area_intersect(&c, &c, &p->coords);
            if(p == root) break;
        }
        if(!shown || p != root) continue;
        /* all but the corner squares: the middle rows, and the rows between the corners */
        lv_coord_t r = LV_MIN3(lv_obj_get_style_radius(g, LV_PART_MAIN), w / 2, h / 2);
        lv_area_t m = { a.x1, a.y1 + r, a.x2, a.y2 - r }, v = { a.x1 + r, a.y1, a.x2 - r, a.y2 };
        if(m.y1 <= m.y2 && _lv_area_intersect(&m, &m, &c)) n = cut(out, n, &m);
        if(v.x1 <= v.x2 && _lv_area_intersect(&v, &v, &c)) n = cut(out, n, &v);
    }
    return n;
}

static void wp_piece(lv_draw_ctx_t *dc, const lv_draw_img_dsc_t *d, const lv_area_t *clip, const void *px,
                     lv_coord_t x1, lv_coord_t y1, lv_coord_t x2, lv_coord_t y2);

/* the backdrop, only where no panel covers it; then nothing is left for LVGL */
static void root_draw_cb(lv_event_t *e)
{
    lv_obj_draw_part_dsc_t *part = lv_event_get_param(e);
    if(part->class_p != &lv_obj_class || part->type != LV_OBJ_DRAW_PART_RECTANGLE) return;
    lv_draw_ctx_t *dc = part->draw_ctx;
    lv_draw_rect_dsc_t *rd = part->rect_dsc;
    const lv_area_t *clip = dc->clip_area;
    lv_area_t vis[PIECES_MAX];
    int n = visible_parts(lv_event_get_target(e), clip, vis);
    lv_draw_img_dsc_t d;
    lv_draw_img_dsc_init(&d);
    lv_draw_rect_dsc_t fill;
    lv_draw_rect_dsc_init(&fill);
    fill.bg_color = rd->bg_color;
    for(int i = 0; i < n; i++) {
        if(rd->bg_img_src) wp_piece(dc, &d, clip, wp_sharp()->data, vis[i].x1, vis[i].y1, vis[i].x2, vis[i].y2);
        else { dc->clip_area = &vis[i]; lv_draw_rect(dc, &fill, &vis[i]); }
    }
    dc->clip_area = clip;
    rd->bg_opa = LV_OPA_TRANSP;
    rd->bg_img_opa = LV_OPA_TRANSP;
}

/* The opaque wallpaper covers the whole root, so in Glass the root has no
 * background fill under it (that was a second full-screen write per frame).
 * Tell LVGL the root still hides everything behind it. */
static void root_cover_cb(lv_event_t *e)
{
    lv_obj_t *root = lv_event_get_target(e);
    lv_cover_check_info_t *info = lv_event_get_param(e);
    if(info->res != LV_COVER_RES_NOT_COVER) return;
    if(!lv_obj_get_style_bg_img_src(root, LV_PART_MAIN)) return;
    if(_lv_area_is_in(info->area, &root->coords, 0)) info->res = LV_COVER_RES_COVER;
}

void lq_paint_root(lv_obj_t *root, lq_wp_t wp)
{
    g_wp = wp;
    lv_obj_remove_event_cb(root, root_cover_cb);      /* the root is repainted, not recreated */
    lv_obj_add_event_cb(root, root_cover_cb, LV_EVENT_COVER_CHECK, NULL);
    lv_obj_remove_event_cb(root, root_draw_cb);
    lv_obj_add_event_cb(root, root_draw_cb, LV_EVENT_DRAW_PART_BEGIN, NULL);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    if(g_look == LQ_LOOK_OUTDOOR) {
        lv_obj_set_style_bg_color(root, LQ_C_OUT_BG, 0);
        lv_obj_set_style_bg_img_src(root, NULL, 0);
    } else if(g_look == LQ_LOOK_SOLID) {
        lv_obj_set_style_bg_color(root, LQ_C_BG_BASE, 0);
        lv_obj_set_style_bg_img_src(root, NULL, 0);
    } else {
        lv_obj_set_style_bg_opa(root, LV_OPA_TRANSP, 0);
        lv_obj_set_style_bg_img_src(root, wp_sharp(), 0);
        lv_obj_set_style_bg_img_opa(root, LV_OPA_COVER, 0);
    }
}

/* ---------------- glass ---------------- */

/* one piece of a wallpaper; screen-fixed: same pixels as the backdrop */
static void wp_piece(lv_draw_ctx_t *dc, const lv_draw_img_dsc_t *d, const lv_area_t *clip, const void *px,
                     lv_coord_t x1, lv_coord_t y1, lv_coord_t x2, lv_coord_t y2)
{
    static const lv_area_t scr = { 0, 0, 319, 239 };
    lv_area_t a = { x1, y1, x2, y2 };
    if(x1 > x2 || y1 > y2 || !_lv_area_intersect(&a, &a, clip)) return;
    dc->clip_area = &a;
    lv_draw_img_decoded(dc, d, &scr, (const uint8_t *)px, LV_IMG_CF_TRUE_COLOR);
}

/* the already tinted wallpaper for this panel, if its background is a plain
 * full-strength glass tint (not faded, recolored, a gradient or glowing) */
static const lv_color_t *tinted_for(const lv_draw_rect_dsc_t *rd)
{
    if(rd->bg_grad.dir != LV_GRAD_DIR_NONE || rd->shadow_width || rd->border_width > 1
       || rd->bg_img_src || rd->blend_mode != LV_BLEND_MODE_NORMAL) return NULL;
    for(int t = 0; t < TINTS; t++) {
        lv_color_t c; lv_opa_t o;
        tint_of((lq_tint_t)t, &c, &o);
        if(rd->bg_opa == o && rd->bg_color.full == c.full) return g_wp_tinted[g_wp == LQ_WP_HOME][t];
    }
    return NULL;
}

/* The list is being drawn for the scroll compositor: it wants to know where a
 * panel shows which background, not its pixels. */
static void glass_mark(lv_draw_ctx_t *dc, lv_draw_rect_dsc_t *rd, const lv_area_t *a, lv_opa_t opa)
{
    const lv_color_t *tinted = opa == LV_OPA_COVER ? tinted_for(rd) : NULL;
    lv_draw_rect_dsc_t m;
    lv_draw_rect_dsc_init(&m);
    m.radius = rd->radius;
    m.bg_opa = opa;
    int bg = 1;
    for(int t = 0; tinted && t < TINTS; t++) if(tinted == g_wp_tinted[g_wp == LQ_WP_HOME][t]) bg = 2 + t;
    lz_sc_mark(bg);
    lv_draw_rect(dc, &m, a);
    lz_sc_mark(-1);
    if(tinted) rd->bg_opa = LV_OPA_TRANSP;
}

/* Runs right before the object's own rectangle: lay down the blurred wallpaper
 * under the object, clipped to its rounded rect. Only the four corner squares go
 * through the radius mask (copy, mask, blend per pixel); everything else is a
 * plain row copy, with the tint already in it where possible. */
static void glass_backdrop_cb(lv_event_t *e)
{
    if(g_look != LQ_LOOK_GLASS) return;
    lv_obj_draw_part_dsc_t *part = lv_event_get_param(e);
    if(part->class_p != &lv_obj_class || part->type != LV_OBJ_DRAW_PART_RECTANGLE || part->part != LV_PART_MAIN) return;
    lv_obj_t *obj = lv_event_get_target(e);
    lv_draw_ctx_t *dc = part->draw_ctx;
    lv_draw_rect_dsc_t *rd = part->rect_dsc;
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    if(lz_sc_capturing()) { glass_mark(dc, rd, &a, lv_obj_get_style_opa_recursive(obj, LV_PART_MAIN)); return; }
    lv_area_t clip, scr = { 0, 0, 319, 239 };
    if(!_lv_area_intersect(&clip, dc->clip_area, &a) || !_lv_area_intersect(&clip, &clip, &scr)) return;

    const lv_area_t *old_clip = dc->clip_area;
    const void *blur = wp_blur()->data;
    lv_coord_t r = LV_MIN3(rd->radius, lv_area_get_width(&a) / 2, lv_area_get_height(&a) / 2);

    lv_draw_img_dsc_t d;
    lv_draw_img_dsc_init(&d);
    d.opa = lv_obj_get_style_opa_recursive(obj, LV_PART_MAIN);

    /* anything but a plain panel (another mask, resized while drawing) keeps the two steps */
    const lv_color_t *tinted = NULL;
    if(d.opa == LV_OPA_COVER && lv_area_get_width(part->draw_area) == lv_area_get_width(&a)
       && lv_area_get_height(part->draw_area) == lv_area_get_height(&a) && !lv_draw_mask_is_any(&a))
        tinted = tinted_for(rd);

    lv_area_t vis[PIECES_MAX];
    int n = visible_parts(obj, &clip, vis);          /* the header hides part of a scrolled list */
    for(int i = 0; i < n; i++) {
        wp_piece(dc, &d, &vis[i], tinted ? tinted : blur, a.x1, a.y1 + r, a.x2, a.y2 - r);   /* middle rows */
        if(r > 0) {                                                                  /* between the corners */
            wp_piece(dc, &d, &vis[i], tinted ? tinted : blur, a.x1 + r, a.y1, a.x2 - r, a.y1 + r - 1);
            wp_piece(dc, &d, &vis[i], tinted ? tinted : blur, a.x1 + r, a.y2 - r + 1, a.x2 - r, a.y2);
        }
    }
    if(r > 0 && (clip.y1 < a.y1 + r || clip.y2 > a.y2 - r)) {
        lv_draw_mask_radius_param_t mp;
        lv_draw_mask_radius_init(&mp, &a, r, false);
        int16_t mid = lv_draw_mask_add(&mp, NULL);
        wp_piece(dc, &d, &clip, blur, a.x1, a.y1, a.x1 + r - 1, a.y1 + r - 1);
        wp_piece(dc, &d, &clip, blur, a.x2 - r + 1, a.y1, a.x2, a.y1 + r - 1);
        wp_piece(dc, &d, &clip, blur, a.x1, a.y2 - r + 1, a.x1 + r - 1, a.y2);
        wp_piece(dc, &d, &clip, blur, a.x2 - r + 1, a.y2 - r + 1, a.x2, a.y2);
        lv_draw_mask_remove_id(mid);
        lv_draw_mask_free_param(&mp);
    }

    if(tinted) {
        /* only the corner squares still need their tint: with a mask, the wallpaper
         * and the tint have to go on one after the other. The border is LVGL's. */
        lv_draw_rect_dsc_t bg;
        lv_draw_rect_dsc_init(&bg);
        bg.radius = rd->radius;
        bg.bg_color = rd->bg_color;
        bg.bg_opa = rd->bg_opa;
        for(int i = 0; i < 4 && r > 0; i++) {
            lv_coord_t x = i & 1 ? a.x2 - r + 1 : a.x1, y = i & 2 ? a.y2 - r + 1 : a.y1;
            lv_area_t c = { x, y, x + r - 1, y + r - 1 };
            if(!_lv_area_intersect(&c, &c, &clip)) continue;
            dc->clip_area = &c;
            lv_draw_rect(dc, &bg, &a);
        }
        rd->bg_opa = LV_OPA_TRANSP;
    }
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
    lv_draw_rect_dsc_t rd;
    lv_draw_rect_dsc_init(&rd);
    rd.bg_color = LQ_C_WHITE;
    rd.bg_opa = (lv_opa_t)((LQ_OPA_GLASS_HILITE / 2 * lv_obj_get_style_opa_recursive(obj, LV_PART_MAIN)) >> 8);
    /* two half-strength lines, the second one shorter: the ends fade out */
    for(int inset = r; inset <= r + 12; inset += 12) {
        lv_area_t line = { a.x1 + inset, a.y1 + 1, a.x2 - inset, a.y1 + 1 };
        if(line.x2 > line.x1) lv_draw_rect(dc, &rd, &line);
    }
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
    if(g_glass_n < GLASS_MAX) {        /* one that does not fit only saves nothing */
        g_glass[g_glass_n++] = obj;
        lv_obj_add_event_cb(obj, glass_del_cb, LV_EVENT_DELETE, NULL);
    }
    lv_obj_add_event_cb(obj, glass_backdrop_cb, LV_EVENT_DRAW_PART_BEGIN, NULL);
    lv_obj_add_event_cb(obj, glass_hilite_cb, LV_EVENT_DRAW_MAIN_END, NULL);
}

lv_obj_t *lq_glass(lv_obj_t *parent, lq_tint_t tint, lv_coord_t radius)
{
    lv_obj_t *o = lq_obj(parent);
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
static bool       g_lens_out;       /* its row was swiped out of the list: hidden until it is back */
static lv_coord_t g_lens_top = LV_COORD_MIN;     /* it is not drawn above this line */
lv_coord_t lq_lens_top(void) { return g_lens_top; }
lv_obj_t *lq_lens_shown(void) { return g_lens_shown && !g_lens_out ? g_lens : NULL; }

static void lens_target_del_cb(lv_event_t *e)
{
    if(lv_event_get_target(e) == g_lens_obj) g_lens_obj = NULL;
}

void lq_lens_target(lv_obj_t *obj, lv_coord_t radius)
{
    g_lens_target = obj;
    g_lens_r = radius;
}

/* LVGL draws the glow under the whole lens and masks it away again, because the
 * fill is translucent. Draw it only where it shows: around the lens, and in the
 * four corner squares. */
static void lens_glow_cb(lv_event_t *e);

/* a row half under the header must not show its lens over it */
static void lens_clip_cb(lv_event_t *e)
{
    static const lv_area_t *was;
    static lv_area_t c;
    lv_draw_ctx_t *dc = lv_event_get_draw_ctx(e);
    if(lz_sc_capturing()) return;                 /* it keeps the whole lens and cuts it itself */
    if(lv_event_get_code(e) == LV_EVENT_DRAW_MAIN_END) { if(was) dc->clip_area = was; was = NULL; return; }
    was = NULL;
    if(dc->clip_area->y1 >= g_lens_top) return;
    was = dc->clip_area;
    c = *was;
    c.y1 = g_lens_top;
    if(c.y1 > c.y2) lv_area_set(&c, -20, -20, -20, -20);      /* nothing of it */
    dc->clip_area = &c;
}

static void lens_glow_cb(lv_event_t *e)
{
    lv_obj_draw_part_dsc_t *part = lv_event_get_param(e);
    lv_draw_rect_dsc_t *rd = part->rect_dsc;
    if(part->class_p != &lv_obj_class || part->type != LV_OBJ_DRAW_PART_RECTANGLE || rd->shadow_width == 0) return;
    lv_draw_ctx_t *dc = part->draw_ctx;
    const lv_area_t *a = part->draw_area, *old_clip = dc->clip_area;
    lv_coord_t r = LV_MIN3(rd->radius, lv_area_get_width(a) / 2, lv_area_get_height(a) / 2);
    lv_draw_rect_dsc_t glow = *rd;
    glow.border_opa = LV_OPA_TRANSP;
    glow.bg_opa = LV_OPA_TRANSP;
    /* LVGL lets the glow reach 1 px under the edge */
    lv_coord_t x1 = a->x1 + 1, y1 = a->y1 + 1, x2 = a->x2 - 1, y2 = a->y2 - 1;
    const lv_area_t where[8] = {
        { old_clip->x1, old_clip->y1, old_clip->x2, y1 - 1 }, { old_clip->x1, y2 + 1, old_clip->x2, old_clip->y2 },
        { old_clip->x1, y1, x1 - 1, y2 },                     { x2 + 1, y1, old_clip->x2, y2 },
        { x1, y1, x1 + r - 1, y1 + r - 1 },                   { x2 - r + 1, y1, x2, y1 + r - 1 },
        { x1, y2 - r + 1, x1 + r - 1, y2 },                   { x2 - r + 1, y2 - r + 1, x2, y2 },
    };
    for(int i = 0; i < 8; i++) {
        lv_area_t c;
        if(where[i].x1 > where[i].x2 || where[i].y1 > where[i].y2 || !_lv_area_intersect(&c, &where[i], old_clip)) continue;
        dc->clip_area = &c;
        lv_draw_rect(dc, &glow, a);
    }
    dc->clip_area = old_clip;
    rd->shadow_opa = LV_OPA_TRANSP;
}

/* only when it changes: every style set redraws the lens where it stands, which
 * made one more frame before the first one that moves it (as did clearing the
 * hidden flag, see lq_lens_commit) */
static void lens_style(void)
{
    static lq_look_t look;
    static lv_coord_t r = -1;
    if(r == g_lens_r && look == g_look) return;
    r = g_lens_r;
    look = g_look;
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
    lv_anim_t *run = lv_anim_start(&a);
    if(!run) return;
    run->act_time = LV_DISP_DEF_REFR_PERIOD;      /* the next frame already shows it moving */
    run->current_value = run->path_cb(run);
    cb(g_lens, run->current_value);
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

/* The lens lies above everything, so it would float over the header once its row
 * has left the list. Only a change of the hidden flag redraws anything. */
static void lens_hide_out(void)
{
    lv_obj_t *list = lz_nav_scroll(), *o = g_lens_obj;
    while(o && o != list) o = lv_obj_get_parent(o);
    bool out = false;
    g_lens_top = LV_COORD_MIN;
    if(list && o) {
        lv_area_t a, v;
        lv_obj_get_coords(g_lens_obj, &a);
        lv_obj_get_coords(list, &v);
        g_lens_top = v.y1;                      /* most lists lie under the header, too */
        if(lv_obj_get_style_pad_top(list, 0) >= LQ_CONTENT_Y) g_lens_top = LV_MAX(v.y1, LQ_HEADER_Y + LQ_HEADER_H);
        out = a.y2 < g_lens_top || a.y1 > v.y2;
    }
    if(out) {
        if(!lv_obj_has_flag(g_lens, LV_OBJ_FLAG_HIDDEN)) lv_obj_add_flag(g_lens, LV_OBJ_FLAG_HIDDEN);
        g_lens_out = true;                      /* after: the redraw is still the lens's */
    } else {
        g_lens_out = false;
        if(lv_obj_has_flag(g_lens, LV_OBJ_FLAG_HIDDEN)) lv_obj_clear_flag(g_lens, LV_OBJ_FLAG_HIDDEN);
    }
}

void lq_lens_sync(void)
{
    if(!g_lens || !g_lens_obj || !g_lens_shown) return;
    lv_area_t a;
    lv_obj_get_coords(g_lens_obj, &a);
    lv_anim_del(g_lens, NULL);
    lv_obj_set_pos(g_lens, a.x1, a.y1);
    lv_obj_set_size(g_lens, lv_area_get_width(&a), lv_area_get_height(&a));
    lens_hide_out();
}

void lq_lens_commit(void)
{
    lv_obj_t *t = g_lens_target;
    g_lens_target = NULL;
    g_lens_obj = t;
    if(t) {                            /* once per object: LVGL's callback count wraps after 63 */
        lv_obj_remove_event_cb(t, lens_target_del_cb);
        lv_obj_add_event_cb(t, lens_target_del_cb, LV_EVENT_DELETE, NULL);
    }
    if(!t) { lq_lens_hide(); return; }
    if(!g_lens) {
        g_lens = lv_obj_create(lv_layer_top());
        lv_obj_remove_style_all(g_lens);
        lv_obj_clear_flag(g_lens, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(g_lens, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_event_cb(g_lens, lens_glow_cb, LV_EVENT_DRAW_PART_BEGIN, NULL);
        lv_obj_add_event_cb(g_lens, lens_clip_cb, LV_EVENT_DRAW_MAIN_BEGIN, NULL);
        lv_obj_add_event_cb(g_lens, lens_clip_cb, LV_EVENT_DRAW_MAIN_END, NULL);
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
    g_lens_shown = true;
    lens_hide_out();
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
