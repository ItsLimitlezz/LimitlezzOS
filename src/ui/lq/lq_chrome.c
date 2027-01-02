/**
 * Liquid UI chrome components: body, header, status pill, composer, dock,
 * hint bar, sheet.
 *
 * All sizes are 1x device pixels on the 320x240 panel.
 * Paint depends on lq_look() (Glass / Solid / Outdoor).
 */
#include "lq.h"
#include "lz_emoji.h"
#include "lq_fonts.h"
#include "../theme.h"
#include "../ui.h"
#include <string.h>
#include <stdio.h>

/* ================================================================
 * lq_body
 *
 * Full-screen scrollable container.  MUST be created BEFORE the header
 * so the header draws on top (LVGL renders later children above earlier
 * siblings).
 * ================================================================ */

lv_obj_t *lq_body(lv_obj_t *root, bool has_composer)
{
    lv_obj_t *o = lv_obj_create(root);
    lv_obj_remove_style_all(o);              /* transparent: the wallpaper shows through */

    lv_obj_set_size(o, 320, 240);
    lv_obj_set_pos(o, 0, 0);
    lv_obj_set_scroll_dir(o, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(o, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLL_ELASTIC);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLL_CHAIN);

    lv_obj_set_flex_flow(o, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(o, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_top(o, LQ_CONTENT_Y, 0);
    lv_obj_set_style_pad_left(o, LQ_MARGIN_CONTENT, 0);
    lv_obj_set_style_pad_right(o, LQ_MARGIN_CONTENT, 0);
    lv_obj_set_style_pad_bottom(o, has_composer
                                    ? (LQ_COMPOSER_H + LQ_COMPOSER_BOTTOM + 14)
                                    : 14, 0);
    lv_obj_set_style_pad_row(o, 5, 0);

    lz_nav_set_scroll(o);
    return o;
}

/* ================================================================
 * Slot info (allocated with lv_mem_alloc, freed on LV_EVENT_DELETE)
 * ================================================================ */

typedef struct {
    lv_obj_t *lead;
    lv_obj_t *right;
} lq_slot_info_t;


static void header_delete_cb(lv_event_t *e)
{
    lv_obj_t *hdr = lv_event_get_target(e);
    lq_slot_info_t *slots = (lq_slot_info_t *)lv_obj_get_user_data(hdr);
    if (slots) {
        lv_mem_free(slots);
        lv_obj_set_user_data(hdr, NULL);
    }
}

/* ================================================================
 * lq_header — floating capsule at (6,6), glass DARKER
 * ================================================================ */

lv_obj_t *lq_header(lv_obj_t *root, const char *title, const char *subtitle, bool back)
{
    lv_coord_t w = 320 - 2 * LQ_MARGIN_CHROME;

    lv_obj_t *hdr = lq_glass(root, LQ_GLASS_DARKER, LQ_R_CAPSULE);
    lv_obj_set_size(hdr, w, LQ_HEADER_H);
    lv_obj_set_pos(hdr, LQ_MARGIN_CHROME, LQ_HEADER_Y);

    lv_obj_set_flex_flow(hdr, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(hdr, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_left(hdr, 5, 0);
    lv_obj_set_style_pad_right(hdr, 5, 0);
    lv_obj_set_style_pad_column(hdr, 7, 0);

    /* Back button */
    lv_obj_t *btn = NULL;
    if (back) {
        btn = lq_circle_btn(hdr, LZ_I_CHEV_L, false);
        lz_on_press(btn, lz_back);
        /* A finger lands lower than it aims, and the row under it would change a setting.
         * The flag: outside of the header it is only looked for with that. */
        lv_obj_set_ext_click_area(btn, 12);
        lv_obj_add_flag(hdr, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
    } else {
        lv_obj_set_style_pad_left(hdr, 12, 0);
    }

    /* Lead slot (hidden when empty, collapses to 0 width) */
    lv_obj_t *lead = lq_obj(hdr);
    lv_obj_set_size(lead, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_add_flag(lead, LV_OBJ_FLAG_HIDDEN | LV_OBJ_FLAG_OVERFLOW_VISIBLE);   /* an avatar's net dot sits past its corner */

    /* Title + subtitle column (grows to fill available space) */
    lv_obj_t *col = lq_obj(hdr);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_grow(col, 1);
    lv_obj_set_style_pad_row(col, 0, 0);
    lv_obj_set_size(col, LV_SIZE_CONTENT, LV_SIZE_CONTENT);

    lv_obj_t *ttl = lq_label(col, title, LQ_F_HEAD, LQ_INK_PRIMARY);
    lv_obj_set_style_text_align(ttl, LV_TEXT_ALIGN_LEFT, 0);
    lq_label_dots(ttl);
    lv_obj_set_width(ttl, lv_pct(100));

    if (subtitle) {
        lv_obj_t *sub = lq_label(col, subtitle, LQ_F_META, LQ_INK_MESH_SOFT);
        lv_obj_set_style_text_align(sub, LV_TEXT_ALIGN_LEFT, 0);
        lq_label_dots(sub);
        lv_obj_set_width(sub, lv_pct(100));
    }

    /* Right slot */
    lv_obj_t *right = lq_obj(hdr);
    lv_obj_set_size(right, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(right, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(right, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(right, 5, 0);
    lv_obj_add_flag(right, LV_OBJ_FLAG_HIDDEN);

    /* Allocate slot info struct and register delete handler */
    lq_slot_info_t *slots = (lq_slot_info_t *)lv_mem_alloc(sizeof(lq_slot_info_t));
    slots->lead = lead;
    slots->right = right;
    lv_obj_set_user_data(hdr, slots);
    lv_obj_add_event_cb(hdr, header_delete_cb, LV_EVENT_DELETE, NULL);

    return hdr;
}

lv_obj_t *lq_header_lead(lv_obj_t *header)
{
    lq_slot_info_t *s = (lq_slot_info_t *)lv_obj_get_user_data(header);
    if (!s) return NULL;
    lv_obj_clear_flag(s->lead, LV_OBJ_FLAG_HIDDEN);
    return s->lead;
}

lv_obj_t *lq_header_right(lv_obj_t *header)
{
    lq_slot_info_t *s = (lq_slot_info_t *)lv_obj_get_user_data(header);
    if (!s) return NULL;
    lv_obj_clear_flag(s->right, LV_OBJ_FLAG_HIDDEN);
    return s->right;
}

/* ================================================================
 * lq_circle_btn — 23 px circle, action gradient or glass
 * ================================================================ */

lv_obj_t *lq_circle_btn(lv_obj_t *parent, const char *glyph, bool primary)
{
    lv_obj_t *o = lq_obj(parent);

    lv_obj_set_size(o, LQ_CIRCLE_BTN, LQ_CIRCLE_BTN);
    lv_obj_set_style_radius(o, LQ_CIRCLE_BTN / 2, 0);

    if (primary) {
        /* Action gradient */
        lv_obj_set_style_bg_color(o, LQ_C_ACTION_A, 0);
        lv_obj_set_style_bg_grad_color(o, LQ_C_ACTION_B, 0);
        lv_obj_set_style_bg_grad_dir(o, LV_GRAD_DIR_VER, 0);
        lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    } else {
        lq_glass_apply(o, LQ_GLASS_LIGHT, LQ_R_CAPSULE);
    }

    /* Outdoor: gradient becomes flat white + 2px black border */
    if (lq_look() == LQ_LOOK_OUTDOOR && primary) {
        lv_obj_set_style_bg_color(o, LQ_C_OUT_BG, 0);
        lv_obj_set_style_bg_grad_color(o, LQ_C_OUT_BG, 0);
        lv_obj_set_style_bg_grad_dir(o, LV_GRAD_DIR_VER, 0);
        lv_obj_set_style_border_color(o, LQ_C_OUT_TEXT, 0);
        lv_obj_set_style_border_width(o, LQ_OUT_BORDER_W, 0);
        lv_obj_set_style_border_opa(o, LV_OPA_COVER, 0);
    }

    lv_obj_set_flex_flow(o, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(o, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);

    lq_icon(o, glyph, LQ_I_SMALL, LQ_INK_PRIMARY);
    lv_obj_center(o);

    return o;
}

/* ================================================================
 * g_pill_dot — static pointer to the Meshtastic dot across pills
 * ================================================================ */

static lv_obj_t *g_pill_dot = NULL;

static void dot_delete_cb(lv_event_t *e)
{
    if (lv_event_get_target(e) == g_pill_dot)
        g_pill_dot = NULL;
}

/* Forward: status_pill calls lz_on_click(pill, lq_pill_open_cc) */
static void lq_pill_open_cc(void);

/* what the pill shows (ints only: compared as a whole) */
typedef struct { int nodes, lit, batt, usb, est, mc; } status_t;

static status_t status_now(void)
{
    status_t s = { .nodes = lz_svc_node_count(LZ_NET_MT), .mc = S.net_mc };

    /* lit bars from the strongest heard Meshtastic link (same as lz_status_bar) */
    bool any = false;
    float best = -1000.0f;
    const lz_node_rt *ns;
    int nc = lz_svc_nodes(&ns);
    const lz_identity_t *me = lz_svc_identity();
    for (int i = 0; i < nc; i++) {
        if (ns[i].num == me->num || ns[i].net != LZ_NET_MT)
            continue;
        float snr = ns[i].snr;
        if (snr == snr) {
            any = true;
            if (snr > best)
                best = snr;
        }
    }
    s.lit = !any ? 0 : best >= 5.0f ? 4 : best >= -2.0f ? 3 : best >= -8.0f ? 2 : 1;

    lz_sysinfo_t si;
    lz_svc_sysinfo(&si);
    s.batt = si.battery_pct;
    s.est = si.battery_est;
    s.usb = si.usb;
    return s;
}

/* ================================================================
 * status_pill — glass LIGHT capsule, node count, MeshCore ring,
 * signal bars, battery
 * ================================================================ */

static lv_obj_t *status_pill(lv_obj_t *parent, const status_t *s)
{
    lv_obj_t *pill = lq_glass(parent, LQ_GLASS_LIGHT, LQ_R_CAPSULE);
    lv_obj_set_size(pill, LV_SIZE_CONTENT, LQ_PILL_H);

    lv_obj_set_flex_flow(pill, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(pill, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_left(pill, 7, 0);
    lv_obj_set_style_pad_right(pill, 6, 0);
    lv_obj_set_style_pad_column(pill, 5, 0);

    /* 1. Meshtastic dot */
    lv_obj_t *dot = lq_obj(pill);
    lv_obj_set_size(dot, 6, 6);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(dot, LQ_C_MESH, 0);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
    g_pill_dot = dot;
    lv_obj_add_event_cb(dot, dot_delete_cb, LV_EVENT_DELETE, NULL);

    /* 2. Node count label */
    char nbuf[8];
    snprintf(nbuf, sizeof nbuf, "%d", s->nodes);
    lq_label(pill, nbuf, LQ_F_LABEL, LQ_INK_PRIMARY);

    /* 3. MeshCore ring */
    lv_obj_t *ring = lq_obj(pill);
    lv_obj_set_size(ring, 6, 6);
    lv_obj_set_style_radius(ring, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(ring, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(ring, 1, 0);
    lv_obj_set_style_border_color(ring, LQ_C_CORE, 0);
    lv_obj_set_style_border_opa(ring, LV_OPA_COVER, 0);
    if (s->mc) {
        lv_obj_set_style_bg_color(ring, LQ_C_CORE, 0);
        lv_obj_set_style_bg_opa(ring, LV_OPA_COVER, 0);
    }

    /* 4. Signal bars — 4 bars in an 11×9 box, bottom-aligned */
    lv_obj_t *bars = lq_obj(pill);
    lv_obj_set_size(bars, 11, 9);
    lv_obj_set_flex_flow(bars, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bars, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END,
                          LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_column(bars, 1, 0);

    static const int bar_h[4] = { 3, 5, 7, 9 };
    for (int i = 0; i < 4; i++) {
        lv_obj_t *b = lq_obj(bars);
        lv_obj_set_size(b, 2, bar_h[i]);
        lv_obj_set_style_radius(b, 1, 0);
        lv_obj_set_style_bg_color(b, lq_ink(LQ_INK_PRIMARY), 0);
        lv_obj_set_style_bg_opa(b, i < s->lit ? LV_OPA_COVER : LV_OPA_30, 0);
    }

    /* 5. Battery percent + glyph */
    if (s->batt < 0 && s->usb)
        ;                                   /* on USB: the bolt says it all */
    else if (s->batt < 0)
        lq_label(pill, "--", LQ_F_LABEL, LQ_INK_PRIMARY);
    else {
        char pctbuf[8];
        snprintf(pctbuf, sizeof pctbuf, "%s%d%%", s->est ? "~" : "", s->batt);
        lq_label(pill, pctbuf, LQ_F_LABEL, LQ_INK_PRIMARY);
    }
    lz_battery_glyph(pill);

    lz_on_click(pill, lq_pill_open_cc);
    lz_on_swipe(pill, lq_pill_open_cc);      /* pulled down */
    return pill;
}

/* ================================================================
 * lq_status_pill_pulse — 150 ms flash of TX / RX color
 * ================================================================ */

static uint32_t g_last_pulse_tick = 0;

static void pill_pulse_cb(lv_timer_t *t)
{
    (void)t;
    if (g_pill_dot) {
        lv_obj_set_style_bg_color(g_pill_dot, LQ_C_MESH, 0);
    }
}

void lq_status_pill_pulse(bool tx)
{
    if (!g_pill_dot)
        return;

    uint32_t now = lv_tick_get();
    if (now - g_last_pulse_tick < 150)
        return;
    g_last_pulse_tick = now;

    /* Color: TX = violet, RX = mesh brightened 50% with white */
    lv_color_t col;
    if (tx) {
        col = LQ_C_TX;
    } else {
        col = lv_color_mix(LQ_C_MESH, LQ_C_WHITE, 128);
    }

    lv_obj_set_style_bg_color(g_pill_dot, col, 0);

    lv_timer_t *t = lv_timer_create(pill_pulse_cb, 150, NULL);
    lv_timer_set_repeat_count(t, 1);
}

static void lq_pill_open_cc(void)
{
    if(S.view != LZ_V_CONTROL) lz_go(LZ_V_CONTROL);
}

/* ================================================================
 * lq_status_row — time label + status pill for Home / Lock
 * ================================================================ */

static struct { lv_obj_t *time, *right; status_t shown; } g_row;

static void row_delete_cb(lv_event_t *e)
{
    lv_obj_t *o = lv_event_get_target(e);
    if (o == g_row.time)
        g_row.time = NULL;
    if (o == g_row.right)
        g_row.right = NULL;
}

static void time_text(char out[16])
{
    lz_fmt_now(out, 16);
    out[strcspn(out, " ")] = '\0';
}

/* pill, or its Outdoor form */
static void status_right(lv_obj_t *root)
{
    const status_t s = status_now();
    lv_obj_t *right;

    if (lq_look() == LQ_LOOK_OUTDOOR) {
        /* Outdoor: no glass pill — a plain transparent row of black-on-white
         * elements (high contrast in sunlight) plus a full-width divider.
         * Touches go through: on the lock screen they unlock. */
        lv_obj_t *row = right = lz_box(root);
        lv_obj_set_size(row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                              LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(row, 6, 0);
        lv_obj_align(row, LV_ALIGN_TOP_RIGHT, -8, 6);   /* level with the time */

        /* "OUTDOOR" capsule: black fill, white label */
        lv_obj_t *cap = lz_box(row);
        lv_obj_set_size(cap, LV_SIZE_CONTENT, 13);
        lv_obj_set_style_radius(cap, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(cap, LQ_C_OUT_TEXT, 0);
        lv_obj_set_style_bg_opa(cap, LV_OPA_COVER, 0);
        lv_obj_set_style_pad_left(cap, 5, 0);
        lv_obj_set_style_pad_right(cap, 5, 0);
        lv_obj_t *capl = lq_label(cap, "OUTDOOR", LQ_F_LABEL, LQ_INK_PRIMARY);
        lv_obj_set_style_text_color(capl, lv_color_white(), 0);
        lv_obj_center(capl);

        /* Meshtastic dot */
        lv_obj_t *dot = lz_box(row);
        lv_obj_set_size(dot, 6, 6);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(dot, LQ_C_OUT_TEXT, 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);

        /* node count */
        char nbuf[16];
        snprintf(nbuf, sizeof nbuf, "%d nodes", s.nodes);
        lq_label(row, nbuf, LQ_F_ROW, LQ_INK_PRIMARY);

        /* battery */
        if (s.batt < 0)
            lq_label(row, "USB", LQ_F_ROW, LQ_INK_PRIMARY);
        else {
            char bbuf[8];
            snprintf(bbuf, sizeof bbuf, "%s%d%%", s.est ? "~" : "", s.batt);
            lq_label(row, bbuf, LQ_F_ROW, LQ_INK_PRIMARY);
        }
    } else {
        /* Status pill aligned to top-right */
        right = status_pill(root, &s);
        lv_obj_align(right, LV_ALIGN_TOP_RIGHT, -LQ_MARGIN_CHROME, 4);
    }
    g_row.right = right;
    g_row.shown = s;
    lv_obj_add_event_cb(right, row_delete_cb, LV_EVENT_DELETE, NULL);
}

void lq_status_row(lv_obj_t *root)
{
    char clk[16];
    time_text(clk);
    g_row.time = lq_label(root, clk, LQ_F_TITLE, LQ_INK_PRIMARY);
    lv_obj_set_pos(g_row.time, 10, 4);
    lv_obj_add_event_cb(g_row.time, row_delete_cb, LV_EVENT_DELETE, NULL);
    status_right(root);
    if (lq_look() == LQ_LOOK_OUTDOOR) {
        /* 1 px full-width divider under the status row */
        lv_obj_t *div = lz_box(root);
        lv_obj_set_size(div, 320, 1);
        lv_obj_set_pos(div, 0, 24);
        lv_obj_set_style_bg_color(div, LQ_C_OUT_TEXT, 0);
        lv_obj_set_style_bg_opa(div, LV_OPA_COVER, 0);
    }
}

void lq_status_live(void)
{
    if (!g_row.time || !g_row.right)
        return;
    char clk[16];
    time_text(clk);
    lq_label_set(g_row.time, clk);
    status_t s = status_now();
    if (memcmp(&s, &g_row.shown, sizeof s) == 0)
        return;
    lv_obj_t *root = lv_obj_get_parent(g_row.right);
    int32_t at = (int32_t)lv_obj_get_index(g_row.right);
    lv_obj_del(g_row.right);
    bool mine = lq_part_begin();
    status_right(root);
    lv_obj_move_to_index(g_row.right, at);
    lq_part_end(mine, g_row.right);
}

/* ================================================================
 * lq_composer — glass DARKER capsule at bottom
 * ================================================================ */

lv_obj_t *lq_composer(lv_obj_t *root, const char *text,
                      const char *placeholder, int bytes_left)
{
    lv_obj_t *c = lq_glass(root, LQ_GLASS_DARKER, LQ_R_CAPSULE);
    lv_obj_set_size(c, 320 - 2 * LQ_MARGIN_CHROME, LQ_COMPOSER_H);
    lv_obj_set_pos(c, LQ_MARGIN_CHROME,
                   240 - LQ_COMPOSER_BOTTOM - LQ_COMPOSER_H);

    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(c, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_left(c, 5, 0);
    lv_obj_set_style_pad_right(c, 5, 0);
    lv_obj_set_style_pad_column(c, 6, 0);

    /* emoji button (glass LIGHT circle) */
    lv_obj_t *plus = lq_obj(c);
    lv_obj_set_size(plus, 23, 23);
    lv_obj_set_style_radius(plus, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(plus, LQ_C_GLASS_LIGHT, 0);
    lv_obj_set_style_bg_opa(plus, LQ_OPA_GLASS_LIGHT, 0);
    lv_obj_set_style_border_color(plus, LQ_C_WHITE, 0);
    lv_obj_set_style_border_opa(plus, LQ_OPA_GLASS_EDGE, 0);
    lv_obj_set_style_border_width(plus, 1, 0);
    lv_obj_set_flex_flow(plus, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(plus, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    /* a box of just the picture: as a letter it has a gap to its right and sits
     * low in its line, which puts it off the middle of the circle */
    lv_obj_t *face = lq_label(plus, "\xF0\x9F\x99\x82", &lz_emoji_font, LQ_INK_PRIMARY);
    lv_label_set_long_mode(face, LV_LABEL_LONG_CLIP);
    lv_obj_set_size(face, LZ_EMOJI_SIZE, LZ_EMOJI_SIZE);

    /* Text or placeholder */
    lv_obj_t *txt;
    if (text && text[0])
        txt = lq_label(c, text, LQ_F_BODY, LQ_INK_PRIMARY);
    else
        txt = lq_label(c, placeholder ? placeholder : "", LQ_F_BODY, LQ_INK_MUTED);
    lv_obj_set_flex_grow(txt, 1);
    lv_obj_set_style_text_align(txt, LV_TEXT_ALIGN_LEFT, 0);
    lq_label_dots(txt);
    lv_obj_set_width(txt, lv_pct(100));

    /* "<n> left" pill */
    char leftbuf[16];
    snprintf(leftbuf, sizeof leftbuf, "%d left", bytes_left);

    lv_obj_t *left_pill = lq_obj(c);
    lv_obj_set_size(left_pill, LV_SIZE_CONTENT, 14);
    lv_obj_set_style_radius(left_pill, LQ_R_CAPSULE, 0);
    if (lq_look() == LQ_LOOK_OUTDOOR) {
        lv_obj_set_style_bg_color(left_pill, LQ_C_OUT_BG, 0);
        lv_obj_set_style_border_color(left_pill, LQ_C_OUT_TEXT, 0);
        lv_obj_set_style_border_width(left_pill, 1, 0);
        lv_obj_set_style_border_opa(left_pill, LV_OPA_COVER, 0);
    } else {
        lv_obj_set_style_bg_color(left_pill, LQ_C_MESH, 0);
        lv_obj_set_style_bg_opa(left_pill, 40, 0);
        lv_obj_set_style_border_color(left_pill, LQ_C_MESH, 0);
        lv_obj_set_style_border_opa(left_pill, 120, 0);
        lv_obj_set_style_border_width(left_pill, 1, 0);
    }
    lv_obj_set_style_pad_left(left_pill, 6, 0);
    lv_obj_set_style_pad_right(left_pill, 6, 0);

    lv_obj_center(lq_label(left_pill, leftbuf, LQ_F_LABEL, LQ_INK_MESH_SOFT));

    /* Send button (primary) */
    lq_circle_btn(c, LZ_I_SEND, true);

    return c;
}

/* ================================================================
 * lq_dock — glass LIGHT dock at bottom
 * ================================================================ */

lv_obj_t *lq_dock(lv_obj_t *root)
{
    lv_obj_t *dock = lq_glass(root, LQ_GLASS_LIGHT, LQ_R_CARD + 4);
    lv_obj_set_size(dock, 302, 54);
    lv_obj_align(dock, LV_ALIGN_BOTTOM_MID, 0, -7);

    lv_obj_set_flex_flow(dock, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(dock, LV_FLEX_ALIGN_SPACE_EVENLY,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_top(dock, 6, 0);
    lv_obj_set_style_pad_bottom(dock, 4, 0);

    return dock;
}

/* ================================================================
 * lq_hintbar — glass DARKER capsule with keycap + label pairs
 * ================================================================ */

extern lv_obj_t *lq_keycap(lv_obj_t *parent, const char *key);

lv_obj_t *lq_hintbar(lv_obj_t *root, const lq_hint_t *hints, int n)
{
    lv_obj_t *bar = lq_glass(root, LQ_GLASS_DARKER, LQ_R_CAPSULE);
    lv_obj_set_size(bar, LV_SIZE_CONTENT, 20);
    lv_obj_align(bar, LV_ALIGN_BOTTOM_MID, 0, -6);

    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_left(bar, 8, 0);
    lv_obj_set_style_pad_right(bar, 8, 0);
    lv_obj_set_style_pad_column(bar, 4, 0);

    for (int i = 0; i < n; i++) {
        /* Spacer before each pair except the first */
        if (i > 0) {
            lv_obj_t *spacer = lq_obj(bar);
            lv_obj_set_size(spacer, 8, LV_SIZE_CONTENT);
        }
        lq_keycap(bar, hints[i].key);
        lq_label(bar, hints[i].label, LQ_F_META, LQ_INK_MUTED);
    }

    return bar;
}

/* ================================================================
 * lq_sheet — scrim + centered glass DARKER card
 * ================================================================ */

lv_obj_t *lq_sheet(lv_obj_t *root, lv_coord_t w, lv_coord_t h)
{
    /* Scrim: full-screen overlay */
    lv_obj_t *scrim = lq_obj(root);
    lv_obj_set_size(scrim, 320, 240);
    lv_obj_set_pos(scrim, 0, 0);
    lv_obj_set_style_bg_color(scrim, LQ_C_SCRIM, 0);
    if (lq_look() == LQ_LOOK_OUTDOOR) {
        /* Outdoor: black @ 80% */
        lv_obj_set_style_bg_color(scrim, LQ_C_BLACK, 0);
        lv_obj_set_style_bg_opa(scrim, 204, 0); /* ~80% of 255 */
    } else {
        lv_obj_set_style_bg_opa(scrim, LQ_OPA_SCRIM, 0);
    }

    /* Card */
    lv_obj_t *card = lq_glass(root, LQ_GLASS_DARKER, LQ_R_SHEET);
    lv_obj_set_size(card, w, h);
    lv_obj_center(card);

    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(card, 10, 0);
    lv_obj_set_style_pad_row(card, 6, 0);

    return card;
}
