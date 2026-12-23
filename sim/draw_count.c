/**
 * What a frame costs, counted (program --drawcount; build: scripts/draw_count.sh).
 *
 * Per screen: opening it, a full redraw, a focus step, a focus step that has to
 * scroll, and an 8 px scroll. For each the pixels sent to the panel, the pixels
 * written into the draw buffer by kind (overdraw), and the work around them.
 * Drawing goes through a wrapped draw context; style lookups, masks and events
 * are counted in functions the script renames inside LVGL. Bands are 48 rows
 * like on the T-Deck. The counts do not depend on the computer. The last column
 * is a checksum of the pictures at rest: a change that only saves work keeps it.
 */
#ifdef LZ_DRAW_COUNT
#include "lvgl.h"
#include "src/draw/sw/lv_draw_sw.h"
#include "ui/ui.h"
#include "ui/lq/lq.h"
#include "services/mesh.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    unsigned frames, areas, flush_px;
    unsigned copy_px, fill_px, mix_px, mask_px;   /* image/plain copies, solid fill, translucent, through a mask */
    unsigned blends, rects, letters, imgs, arcs, lines;
    unsigned drawn, visited, styles, masks, txtlines, layouts;
    unsigned who[6];                              /* pixels written: root, glass, lens, text, other */
} cnt_t;
static cnt_t C;
uint32_t draw_count_now;                  /* the clock while counting: moves only in settle() */
static lv_obj_t *g_obj;
static bool g_text;

/* ---- renamed LVGL functions (scripts/draw_count.sh) ---- */
lv_style_value_t lv_obj_get_style_prop_real(const lv_obj_t *, lv_part_t, lv_style_prop_t);
lv_style_value_t lv_obj_get_style_prop(const lv_obj_t *o, lv_part_t p, lv_style_prop_t s) { C.styles++; return lv_obj_get_style_prop_real(o, p, s); }
int16_t lv_draw_mask_add_real(void *, void *);
int16_t lv_draw_mask_add(void *p, void *id) { C.masks++; return lv_draw_mask_add_real(p, id); }
lv_layer_type_t _lv_obj_get_layer_type_real(const lv_obj_t *);
lv_layer_type_t _lv_obj_get_layer_type(const lv_obj_t *o) { C.visited++; return _lv_obj_get_layer_type_real(o); }
uint32_t _lv_txt_get_next_line_real(const char *, const lv_font_t *, lv_coord_t, lv_coord_t, lv_coord_t *, lv_text_flag_t);
uint32_t _lv_txt_get_next_line(const char *t, const lv_font_t *f, lv_coord_t ls, lv_coord_t mw, lv_coord_t *uw, lv_text_flag_t fl)
{ C.txtlines++; return _lv_txt_get_next_line_real(t, f, ls, mw, uw, fl); }
lv_res_t lv_event_send_real(lv_obj_t *, lv_event_code_t, void *);
lv_res_t lv_event_send(lv_obj_t *o, lv_event_code_t c, void *p)
{
    if(c == LV_EVENT_DRAW_MAIN_BEGIN) { C.drawn++; g_obj = o; }
    if(c == LV_EVENT_LAYOUT_CHANGED) C.layouts++;
    return lv_event_send_real(o, c, p);
}

/* ---- draw context ---- */
static lv_draw_sw_ctx_t real;
static void n_rect(lv_draw_ctx_t *d, const lv_draw_rect_dsc_t *r, const lv_area_t *a) { C.rects++; real.base_draw.draw_rect(d, r, a); }
static void n_arc(lv_draw_ctx_t *d, const lv_draw_arc_dsc_t *s, const lv_point_t *c, uint16_t r, uint16_t a, uint16_t b) { C.arcs++; real.base_draw.draw_arc(d, s, c, r, a, b); }
static void n_img(lv_draw_ctx_t *d, const lv_draw_img_dsc_t *s, const lv_area_t *a, const uint8_t *m, lv_img_cf_t cf) { C.imgs++; real.base_draw.draw_img_decoded(d, s, a, m, cf); }
static void n_letter(lv_draw_ctx_t *d, const lv_draw_label_dsc_t *s, const lv_point_t *p, uint32_t l)
{ C.letters++; g_text = true; real.base_draw.draw_letter(d, s, p, l); g_text = false; }
static void n_line(lv_draw_ctx_t *d, const lv_draw_line_dsc_t *s, const lv_point_t *a, const lv_point_t *b) { C.lines++; real.base_draw.draw_line(d, s, a, b); }
static void n_blend(lv_draw_ctx_t *d, const lv_draw_sw_blend_dsc_t *b)
{
    lv_area_t a;
    if(_lv_area_intersect(&a, b->blend_area, d->clip_area)) {
        unsigned n = lv_area_get_size(&a);
        C.blends++;
        bool m = b->mask_buf && b->mask_res != LV_DRAW_MASK_RES_FULL_COVER;
        if(m && b->mask_res == LV_DRAW_MASK_RES_TRANSP) n = 0;
        if(m) C.mask_px += n;
        else if(b->opa < LV_OPA_MAX) C.mix_px += n;
        else if(b->src_buf) C.copy_px += n;
        else C.fill_px += n;
        bool lens = g_obj && lv_obj_get_parent(g_obj) == lv_layer_top();
        C.who[g_text ? 3 : g_obj == lz_ui_root() ? 0 : lens ? 2 : b->src_buf || lv_area_get_width(b->blend_area) > 150 ? 1 : 4] += n;
    }
    real.blend(d, b);
}
void draw_count_ctx_init(lv_disp_drv_t *drv, lv_draw_ctx_t *d)
{
    lv_draw_sw_init_ctx(drv, d);
    real = *(lv_draw_sw_ctx_t *)d;
    d->draw_rect = n_rect; d->draw_arc = n_arc; d->draw_img_decoded = n_img; d->draw_letter = n_letter; d->draw_line = n_line;
    ((lv_draw_sw_ctx_t *)d)->blend = n_blend;
}
void draw_count_flush(const lv_area_t *a) { C.flush_px += lv_area_get_size(a); C.areas++; if(getenv("LZ_AREAS")) printf("    %u: %d,%d %dx%d\n", (unsigned)draw_count_now, a->x1, a->y1, lv_area_get_width(a), lv_area_get_height(a)); }

/* ---- scenarios ---- */
static cnt_t sum, worst;                  /* since settle() began; the frame with the most pixels written */
static unsigned written(const cnt_t *c) { return c->copy_px + c->fill_px + c->mix_px + c->mask_px; }
static void add(cnt_t *t, const cnt_t *c) { for(size_t i = 0; i < sizeof *t / 4; i++) ((unsigned *)t)[i] += ((const unsigned *)c)[i]; }

/* LVGL's monitor_cb: one refresh is complete */
void draw_count_frame(lv_disp_drv_t *d, uint32_t ms, uint32_t px)
{
    (void)d; (void)ms; (void)px;
    C.frames = 1;
    add(&sum, &C);
    if(written(&C) > written(&worst)) worst = C;
    memset(&C, 0, sizeof C);
}

static const lv_color_t *g_fb;
static uint32_t g_sum = 2166136261u;      /* of the pictures since the last line() */

/* draw until nothing is left, at `ms` per frame; includes the work since the last
 * settle(), such as handling a key */
static cnt_t settle(int ms)
{
    memset(&sum, 0, sizeof sum);
    for(int i = 0; i < 20; i++) { draw_count_now += (uint32_t)ms; lv_timer_handler(); }
    add(&sum, &C);
    memset(&C, 0, sizeof C);
    for(int i = 0; i < LZ_W * LZ_H; i++) g_sum = (g_sum ^ g_fb[i].full) * 16777619u;
    return sum;
}
static lv_obj_t *scroller(void)
{
    for(uint32_t i = 0; i < lv_obj_get_child_cnt(lz_ui_root()); i++) {
        lv_obj_t *c = lv_obj_get_child(lz_ui_root(), (int32_t)i);
        if(lv_obj_has_flag(c, LV_OBJ_FLAG_SCROLLABLE)) return c;
    }
    return NULL;
}
static void line(const char *what, const cnt_t *c, unsigned n)
{
    uint32_t sum_of = g_sum;
    if(what[0] != '^') g_sum = 2166136261u; else sum_of = 0;
    if(!n) return;
    #define P(f) ((c->f + n / 2) / n)
    printf("  %-7s %4.1f %6u %7u %5.2f |%6u %6u %6u %6u |%5u %5u %5u |%5u %5u %6u %4u %4u |%6u %6u %6u %6u %6u | %08x\n",
           what, (double)c->frames / n, P(flush_px), written(c) / n, c->flush_px ? (double)written(c) / c->flush_px : 0.0,
           P(copy_px), P(fill_px), P(mix_px), P(mask_px), P(rects), P(letters), P(blends),
           P(drawn), P(visited), P(styles), P(masks), P(txtlines), P(who[0]), P(who[1]), P(who[2]), P(who[3]), P(who[4]), (unsigned)sum_of);
}

void focus_seed(void);
int draw_count_run(const lv_color_t *fb)
{
    static const struct { const char *name; lz_view_t v; } T[] = {
        { "Home", LZ_V_HOME }, { "Messages", LZ_V_MESSAGES }, { "Conversation", LZ_V_CONVO }, { "Contacts", LZ_V_CONTACTS },
        { "Settings", LZ_V_SETTINGS }, { "Meshtastic", LZ_V_MESHTASTIC }, { "MeshCore", LZ_V_MESHCORE },
        { "App Store", LZ_V_APPSTORE }, { "Files", LZ_V_FILES } };
    static const char *const LOOKS[3] = { "Glass", "Solid", "Outdoor" };
    g_fb = fb;
    draw_count_now = 100000;
    focus_seed();
    lq_lens_set_animate(true);
    for(int look = 0; look < 3; look++) {
        printf("\n%s\n  %-7s %4s %6s %7s %5s |%6s %6s %6s %6s |%5s %5s %5s |%5s %5s %6s %4s %4s |%6s %6s %6s %6s %6s\n", LOOKS[look],
               "", "frms", "panel", "written", "over", "copy", "fill", "mix", "masked", "rects", "glyph", "blend", "objs", "visit", "styles",
               "mask", "txt", "wallpr", "glass", "lens", "text", "other");
        for(size_t s = 0; s < sizeof T / sizeof T[0]; s++) {
            S.settings.look = look; lq_set_look((lq_look_t)look);
            S.nav_depth = 0; S.focus = 0; S.view = LZ_V_HOME; lz_rebuild(); settle(16); g_sum = 2166136261u;
            for(int i = 0; !S.convo && i < lz_svc_thread_count_all(); i++) if(!lz_svc_thread_at(i)->is_channel) S.convo = lz_svc_thread_at(i);
            printf("%s\n", T[s].name);
            memset(&C, 0, sizeof C); lz_go(T[s].v);
            cnt_t c = settle(16); line("open", &c, 1);
            lv_obj_invalidate(lv_scr_act()); c = settle(16); line("full", &c, 1);
            cnt_t st, jump; unsigned nst = 0, njump = 0;
            memset(&st, 0, sizeof st); memset(&jump, 0, sizeof jump); memset(&worst, 0, sizeof worst);
            cnt_t w; memset(&w, 0, sizeof w);
            for(int i = 0; i < 16; i++) {
                lv_obj_t *b = scroller();
                int y = b ? lv_obj_get_scroll_y(b) : 0, f = S.focus;
                lz_note_activity();
                lz_ui_key(S.view == LZ_V_HOME ? (i & 1 ? LZ_K_LEFT : LZ_K_RIGHT) : LZ_K_DOWN, 0);
                if(S.focus == f && S.view == LZ_V_FILES) lz_ui_key(i & 1 ? LZ_K_LEFT : LZ_K_RIGHT, 0);
                c = settle(16);
                if(S.focus == f && S.view != LZ_V_CONVO) continue;
                b = scroller();
                if(b && lv_obj_get_scroll_y(b) != y) { add(&jump, &c); njump++; }
                else { add(&st, &c); nst++; w = worst; }
                memset(&worst, 0, sizeof worst);
            }
            line("step", &st, nst); line("^worst", &w, nst ? 1 : 0); line("jump", &jump, njump);
            lv_obj_t *b = scroller();
            if(b) {
                lv_obj_scroll_to_y(b, 0, LV_ANIM_OFF); settle(16);
                cnt_t sc; memset(&sc, 0, sizeof sc); unsigned n = 0;
                for(int i = 0; i < 24 && lv_obj_get_scroll_bottom(b) >= 8; i++, n++) { lv_obj_scroll_by(b, 0, -8, LV_ANIM_OFF); c = settle(16); add(&sc, &c); }
                line("scroll", &sc, n);
            }
            S.nav_depth = 0;
        }
    }
    return 0;
}
#endif
