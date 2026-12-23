/**
 * Liquid UI control components — tile, group/row, toggle, segmented, chip,
 * keycap, button, avatar, bubble, progress, ring, widget.
 */
#include "lq.h"
#include "lq_fonts.h"
#include "../ui.h"
#include "../theme.h"
#include <string.h>
#include <stdio.h>

/* draw or remove a tile's focus ring; cell = what lq_tile() returned */
void lq_tile_set_focus(lv_obj_t *cell, bool focused)
{
    lv_obj_t *tile = lv_obj_get_child(cell, 0);
    if (!tile) return;
    if (lq_look() == LQ_LOOK_OUTDOOR) {
        lv_obj_set_style_border_width(tile, focused ? 3 : LQ_OUT_BORDER_W, 0);
        return;
    }
    lv_obj_set_style_border_color(tile, LQ_C_WHITE, 0);
    lv_obj_set_style_border_width(tile, focused ? 2 : 0, 0);
    lv_obj_set_style_border_opa(tile, LV_OPA_COVER, 0);
    lv_obj_set_style_shadow_color(tile, LQ_C_MESH, 0);
    lv_obj_set_style_shadow_width(tile, focused ? 12 : 0, 0);
    lv_obj_set_style_shadow_opa(tile, 140, 0);
}

/* ================================================================
 * lq_tile
 * ================================================================ */
lv_obj_t *lq_tile(lv_obj_t *parent, lv_coord_t size, const char *glyph,
                  lq_tile_color_t color, const char *label,
                  bool focused, int badge, bool soon)
{
    lv_obj_t *cell = lv_obj_create(parent);
    lv_obj_remove_style_all(cell);
    lv_obj_clear_flag(cell, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(cell, LV_OBJ_FLAG_OVERFLOW_VISIBLE);   /* or the cell cuts the badge off */
    if (label) {
        lv_obj_set_size(cell, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_style_min_width(cell, size, 0);
        lv_obj_set_flex_flow(cell, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(cell, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_row(cell, 3, 0);
    } else {
        lv_obj_set_size(cell, size, size);       /* known: saves the layout passes to find it */
    }

    /* tile box */
    lv_obj_t *tile = lv_obj_create(cell);
    lv_obj_remove_style_all(tile);
    lv_obj_clear_flag(tile, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(tile, size, size);
    lv_coord_t r = (size >= 36) ? LQ_R_TILE_GRID : (size >= 30 ? LQ_R_TILE_DOCK : LQ_R_TILE_ROW);
    lv_obj_set_style_radius(tile, r, 0);
    lv_obj_add_flag(tile, LV_OBJ_FLAG_OVERFLOW_VISIBLE);   /* badges sit past the corner */

    bool outdoor = (lq_look() == LQ_LOOK_OUTDOOR);
    if (outdoor) {
        lv_obj_set_style_bg_color(tile, lq_tile_pastel(color), 0);
        lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(tile, LQ_C_OUT_TEXT, 0);
        lv_obj_set_style_border_width(tile, LQ_OUT_BORDER_W, 0);
        lv_obj_set_style_border_opa(tile, LV_OPA_COVER, 0);
    } else {
        lv_color_t top, bot;
        lq_tile_colors(color, &top, &bot);
        lv_obj_set_style_bg_color(tile, top, 0);
        lv_obj_set_style_bg_grad_color(tile, bot, 0);
        lv_obj_set_style_bg_grad_dir(tile, LV_GRAD_DIR_VER, 0);
        lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);

        /* Glass: 1px top highlight */
        if (lq_look() == LQ_LOOK_GLASS) {
            lv_obj_t *hl = lv_obj_create(tile);
            lv_obj_remove_style_all(hl);
            lv_obj_clear_flag(hl, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_set_size(hl, size - 2 * r, 1);
            lv_obj_set_style_bg_color(hl, LQ_C_WHITE, 0);
            lv_obj_set_style_bg_opa(hl, 48, 0);          /* 19% */
            lv_obj_align(hl, LV_ALIGN_TOP_MID, 0, 1);
        }
    }

    /* glyph */
    lv_obj_t *gl = lq_icon(tile, glyph, (size >= 30) ? LQ_I_TILE : LQ_I_ROW, LQ_INK_PRIMARY);
    lv_obj_center(gl);
    if (soon) {
        lv_obj_set_style_bg_opa(tile, 115, 0);             /* 45%: the tile, not its badge */
        lv_obj_set_style_text_opa(gl, 115, 0);
    }

    if (focused) lq_tile_set_focus(cell, true);

    /* badge */
    if (badge > 0) {
        lv_obj_t *b = lv_obj_create(tile);
        lv_obj_remove_style_all(b);
        lv_obj_clear_flag(b, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(b, 11, 11);
        lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(b, LQ_C_BADGE, 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(b, LQ_C_WHITE, 0);
        lv_obj_set_style_border_width(b, 1, 0);
        lv_obj_set_style_border_opa(b, LV_OPA_COVER, 0);
        lv_obj_align(b, LV_ALIGN_TOP_RIGHT, 4, -4);

        char buf[12];
        snprintf(buf, sizeof buf, "%d", badge);
        lv_obj_t *bl = lq_label(b, buf, LQ_F_LABEL, LQ_INK_PRIMARY);
        lv_obj_set_style_text_color(bl, lv_color_white(), 0);   /* white on red in every look */
        lv_obj_center(bl);
    }

    /* soon */
    if (soon) {
        lv_obj_t *cap = lv_obj_create(tile);
        lv_obj_remove_style_all(cap);
        lv_obj_clear_flag(cap, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(cap, LV_SIZE_CONTENT, 10);
        if (lq_look() == LQ_LOOK_OUTDOOR) {
            /* Outdoor: light-yellow capsule + black border (the amber fill on a
             * white tile would wash out); label stays black (LQ_INK_PRIMARY). */
            lv_obj_set_style_bg_color(cap, lv_color_hex(0xFFE7B0), 0);
            lv_obj_set_style_bg_opa(cap, LV_OPA_COVER, 0);
            lv_obj_set_style_border_color(cap, LQ_C_OUT_TEXT, 0);
            lv_obj_set_style_border_width(cap, 1, 0);
            lv_obj_set_style_border_opa(cap, LV_OPA_COVER, 0);
        } else {
            lv_obj_set_style_bg_color(cap, lq_ink(LQ_INK_CORE), 0);
            lv_obj_set_style_bg_opa(cap, 200, 0);
        }
        lv_obj_set_style_radius(cap, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_pad_left(cap, 4, 0);
        lv_obj_set_style_pad_right(cap, 4, 0);
        lv_obj_align(cap, LV_ALIGN_TOP_RIGHT, 6, -5);
        lv_obj_center(lq_label(cap, "SOON", LQ_F_LABEL, LQ_INK_PRIMARY));
    }

    /* label */
    if (label) {
        lq_label(cell, label, (size >= 36) ? LQ_F_ROW : LQ_F_LABEL, soon ? LQ_INK_MUTED : LQ_INK_PRIMARY);
    }

    return cell;
}

/* ================================================================
 * lq_section
 * ================================================================ */
lv_obj_t *lq_section(lv_obj_t *parent, const char *label, const char *right, lq_ink_t right_ink)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_remove_style_all(row);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(row, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_END);
    lv_obj_set_style_pad_left(row, 2, 0);
    lv_obj_set_style_pad_right(row, 2, 0);
    lv_obj_set_style_pad_top(row, 3, 0);

    lv_obj_t *l = lq_label(row, label, LQ_F_LABEL, LQ_INK_MUTED);
    lv_obj_set_style_text_letter_space(l, 1, 0);
    lv_obj_set_flex_grow(l, 1);                   /* pushes the right text to the edge */

    if (right) {
        lv_obj_t *rl = lq_label(row, right, LQ_F_LABEL, right_ink);
        lv_obj_set_style_text_letter_space(rl, 1, 0);
    }

    return row;
}

/* ================================================================
 * lq_group
 * ================================================================ */
lv_obj_t *lq_group(lv_obj_t *parent)
{
    lv_obj_t *g = lq_glass(parent, LQ_GLASS_DARK, LQ_R_CARD);
    lv_obj_set_size(g, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(g, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(g, LQ_GROUP_PAD, 0);
    lv_obj_set_style_pad_row(g, LQ_ROW_GAP, 0);
    return g;
}

/* ================================================================
 * lq_row
 * ================================================================ */
lv_obj_t *lq_row(lv_obj_t *group, const char *title, const char *subtitle, bool focused, bool disabled)
{
    lv_obj_t *row = lv_obj_create(group);
    lv_obj_remove_style_all(row);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(row, lv_pct(100), subtitle ? LQ_ROW_H2 : LQ_ROW_H1);
    lv_obj_set_style_radius(row, LQ_R_ROW, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_left(row, 6, 0);
    lv_obj_set_style_pad_right(row, 7, 0);
    lv_obj_set_style_pad_column(row, 7, 0);

    /* text column */
    lv_obj_t *col = lv_obj_create(row);
    lv_obj_remove_style_all(col);
    lv_obj_clear_flag(col, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(col, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_flex_grow(col, 1, 0);
    lv_obj_set_style_pad_row(col, 0, 0);

    lv_obj_t *tl = lq_label(col, title ? title : "", LQ_F_ROW, LQ_INK_PRIMARY);
    lv_obj_set_style_width(tl, lv_pct(100), 0);
    lv_label_set_long_mode(tl, LV_LABEL_LONG_DOT);

    if (subtitle) {
        lv_obj_t *sl = lq_label(col, subtitle, LQ_F_META, LQ_INK_MUTED);
        lv_obj_set_style_width(sl, lv_pct(100), 0);
        lv_label_set_long_mode(sl, LV_LABEL_LONG_DOT);
    }

    if (focused)
        lq_lens_target(row, LQ_R_ROW);
    if (disabled)
        lv_obj_set_style_opa(row, 115, 0);

    return row;
}

/* ================================================================
 * row helpers
 * ================================================================ */
void lq_row_lead_tile(lv_obj_t *row, const char *glyph, lq_tile_color_t color)
{
    lv_obj_t *cell = lq_tile(row, LQ_TILE_ROW, glyph, color, NULL, false, 0, false);
    lv_obj_move_to_index(cell, 0);
}

void lq_row_lead_avatar(lv_obj_t *row, const char *tag, lq_net_t net)
{
    lv_obj_t *av = lq_avatar(row, tag, net, LQ_AVATAR);
    lv_obj_move_to_index(av, 0);
}

void lq_row_value(lv_obj_t *row, const char *text)
{
    if (!text) return;
    lq_label(row, text, LQ_F_META, LQ_INK_MUTED);
}

void lq_row_chevron(lv_obj_t *row)
{
    lq_icon(row, LZ_I_CHEV_R, LQ_I_ROW, LQ_INK_MUTED);
}

lv_obj_t *lq_row_toggle(lv_obj_t *row, bool on, bool disabled)
{
    return lq_toggle(row, on, disabled);
}

void lq_row_pill(lv_obj_t *row, const char *text, lq_ink_t ink)
{
    if (!text) return;
    lv_obj_t *p = lv_obj_create(row);
    lv_obj_remove_style_all(p);
    lv_obj_clear_flag(p, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(p, LV_SIZE_CONTENT, 13);
    lv_obj_set_style_radius(p, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_pad_left(p, 6, 0);
    lv_obj_set_style_pad_right(p, 6, 0);
    lv_obj_set_style_bg_color(p, lq_ink(ink), 0);
    lv_obj_set_style_bg_opa(p, lq_ink_opa(ink) / 3 * 100 / 100, 0);  /* 40% */
    if (lq_ink_opa(ink) == LV_OPA_COVER)
        lv_obj_set_style_bg_opa(p, 40 * 255 / 100, 0);
    lv_obj_set_style_border_color(p, lq_ink(ink), 0);
    lv_obj_set_style_border_width(p, 1, 0);
    lv_obj_set_style_border_opa(p, 120 * 255 / 255, 0);

    lq_label(p, text, LQ_F_LABEL, ink);
}

void lq_row_time_badge(lv_obj_t *row, const char *time, int unread)
{
    lv_obj_t *tc = lv_obj_create(row);
    lv_obj_remove_style_all(tc);
    lv_obj_clear_flag(tc, LV_OBJ_FLAG_SCROLLABLE);
    /* explicit height: LVGL 8.3 under-measures this content-sized column */
    lv_obj_set_size(tc, LV_SIZE_CONTENT, unread > 0 ? 23 : LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(tc, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(tc, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    lv_obj_set_style_pad_row(tc, 2, 0);

    lq_label(tc, time ? time : "", LQ_F_META, LQ_INK_MUTED);

    if (unread > 0) {
        lv_obj_t *ub = lv_obj_create(tc);
        lv_obj_remove_style_all(ub);
        lv_obj_clear_flag(ub, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_min_width(ub, 11, 0);
        lv_obj_set_size(ub, LV_SIZE_CONTENT, 11);
        lv_obj_set_style_radius(ub, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(ub, LQ_C_MESH, 0);
        lv_obj_set_style_bg_opa(ub, LV_OPA_COVER, 0);
        lv_obj_set_style_pad_hor(ub, 3, 0);
        lv_obj_set_flex_flow(ub, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(ub, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        if (lq_look() == LQ_LOOK_OUTDOOR) lv_obj_set_style_bg_color(ub, LQ_C_OUT_TEXT, 0);

        char ubuf[12];
        snprintf(ubuf, sizeof ubuf, "%d", unread);
        lv_obj_t *ul = lq_label(ub, ubuf, LQ_F_LABEL, LQ_INK_PRIMARY);
        lv_obj_set_style_text_color(ul, lq_look() == LQ_LOOK_OUTDOOR ? LQ_C_WHITE : LQ_C_ON_MESH, 0);
    }
}

void lq_row_keycap(lv_obj_t *row, const char *key)
{
    lq_keycap(row, key);
}

/* ================================================================
 * lq_toggle
 * ================================================================ */
lv_obj_t *lq_toggle(lv_obj_t *parent, bool on, bool disabled)
{
    lv_obj_t *track = lv_obj_create(parent);
    lv_obj_remove_style_all(track);
    lv_obj_clear_flag(track, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(track, LQ_TOGGLE_W, LQ_TOGGLE_H);
    lv_obj_set_style_radius(track, LV_RADIUS_CIRCLE, 0);

    bool outdoor = (lq_look() == LQ_LOOK_OUTDOOR);
    if (outdoor) {
        if (on) {
            lv_obj_set_style_bg_color(track, LQ_C_BLACK, 0);
            lv_obj_set_style_bg_opa(track, LV_OPA_COVER, 0);
        } else {
            lv_obj_set_style_bg_color(track, LQ_C_WHITE, 0);
            lv_obj_set_style_bg_opa(track, LV_OPA_COVER, 0);
            lv_obj_set_style_border_color(track, LQ_C_OUT_TEXT, 0);
            lv_obj_set_style_border_width(track, 2, 0);
        }
    } else {
        if (on) {
            /* mesh -> action gradient */
            lv_obj_set_style_bg_color(track, LQ_C_MESH, 0);
            lv_obj_set_style_bg_grad_color(track, LQ_C_ACTION_A, 0);
            lv_obj_set_style_bg_grad_dir(track, LV_GRAD_DIR_VER, 0);
            lv_obj_set_style_bg_opa(track, LV_OPA_COVER, 0);
        } else {
            lv_obj_set_style_bg_color(track, LQ_C_WHITE, 0);
            lv_obj_set_style_bg_opa(track, 121, 0);   /* 46% */
        }
    }

    lv_obj_t *knob = lv_obj_create(track);
    lv_obj_remove_style_all(knob);
    lv_obj_clear_flag(knob, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(knob, 12, 12);
    lv_obj_set_style_radius(knob, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(knob, LQ_C_WHITE, 0);
    lv_obj_set_style_bg_opa(knob, LV_OPA_COVER, 0);

    if (on)
        lv_obj_align(knob, LV_ALIGN_RIGHT_MID, -2, 0);
    else
        lv_obj_align(knob, LV_ALIGN_LEFT_MID, 2, 0);

    if (outdoor && on) {
        lv_obj_set_style_border_color(knob, LQ_C_BLACK, 0);
        lv_obj_set_style_border_width(knob, 1, 0);
    }

    if (disabled) {
        lv_obj_set_style_opa(track, 115, 0);
        lv_obj_set_style_opa(knob, 115, 0);
    }

    return knob;
}

/* ================================================================
 * lq_segmented
 * ================================================================ */
lv_obj_t *lq_segmented(lv_obj_t *parent, const char *const *labels, int n, int active,
                       const char *const *keys)
{
    lv_obj_t *seg = lq_glass(parent, LQ_GLASS_LIGHT, LV_RADIUS_CIRCLE);
    lv_obj_set_size(seg, LV_SIZE_CONTENT, 20);
    lv_obj_set_flex_flow(seg, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(seg, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_all(seg, 2, 0);
    lv_obj_set_style_pad_column(seg, 2, 0);

    for (int i = 0; i < n; i++) {
        lv_obj_t *s = lv_obj_create(seg);
        lv_obj_remove_style_all(s);
        lv_obj_clear_flag(s, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(s, LV_SIZE_CONTENT, 16);
        lv_obj_set_style_radius(s, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_pad_left(s, 10, 0);
        lv_obj_set_style_pad_right(s, 10, 0);
        lv_obj_set_flex_flow(s, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(s, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(s, 3, 0);

        if (i == active) {
            bool outdoor = (lq_look() == LQ_LOOK_OUTDOOR);
            if (outdoor) {
                lv_obj_set_style_bg_color(s, LQ_C_BLACK, 0);
                lv_obj_set_style_bg_opa(s, LV_OPA_COVER, 0);
            } else {
                lv_obj_set_style_bg_color(s, LQ_C_WHITE, 0);
                lv_obj_set_style_bg_opa(s, 143, 0);   /* 56% */
                /* 1px top highlight */
                lv_obj_t *hs = lv_obj_create(s);
                lv_obj_remove_style_all(hs);
                lv_obj_clear_flag(hs, LV_OBJ_FLAG_SCROLLABLE);
                lv_obj_add_flag(hs, LV_OBJ_FLAG_IGNORE_LAYOUT);   /* not a flex item */
                lv_obj_set_size(hs, lv_pct(100), 1);
                lv_obj_set_style_bg_color(hs, LQ_C_WHITE, 0);
                lv_obj_set_style_bg_opa(hs, LQ_OPA_GLASS_HILITE, 0);
                lv_obj_align(hs, LV_ALIGN_TOP_MID, 0, 0);
            }
        }

        if (keys && keys[i]) {
            lq_keycap(s, keys[i]);
        }

        lq_ink_t sl_ink = LQ_INK_PRIMARY;
        if (i != active)
            sl_ink = LQ_INK_MUTED;
        lv_obj_t *sl = lq_label(s, labels[i] ? labels[i] : "", LQ_F_ROW, sl_ink);
        if (i == active) {
            bool outdoor = (lq_look() == LQ_LOOK_OUTDOOR);
            if (outdoor)
                lv_obj_set_style_text_color(sl, lv_color_white(), 0);
        }
    }

    return seg;
}

/* ================================================================
 * lq_chip
 * ================================================================ */
lv_obj_t *lq_chip(lv_obj_t *parent, const char *label, bool active, lq_net_t net, const char *key)
{
    lv_obj_t *c = lq_glass(parent, LQ_GLASS_LIGHT, LV_RADIUS_CIRCLE);
    lv_obj_set_size(c, LV_SIZE_CONTENT, LQ_CHIP_H);
    lv_obj_set_style_pad_left(c, 8, 0);
    lv_obj_set_style_pad_right(c, 8, 0);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(c, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(c, 4, 0);

    bool outdoor = (lq_look() == LQ_LOOK_OUTDOOR);
    if (!active) {
        if (outdoor) {
            lv_obj_set_style_bg_color(c, LQ_C_WHITE, 0);
            lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
            lv_obj_set_style_border_color(c, LQ_C_OUT_TEXT, 0);
            lv_obj_set_style_border_width(c, 1, 0);
            lv_obj_set_style_border_opa(c, LV_OPA_COVER, 0);
        } else {
            lv_obj_set_style_bg_color(c, LQ_C_WHITE, 0);
            lv_obj_set_style_bg_opa(c, 117, 0);    /* 46% */
            lv_obj_set_style_border_color(c, LQ_C_WHITE, 0);
            lv_obj_set_style_border_width(c, 1, 0);
            lv_obj_set_style_border_opa(c, 102, 0);  /* 40% */
        }
    } else {
        if (outdoor) {
            lv_obj_set_style_bg_color(c, LQ_C_BLACK, 0);
            lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
        } else {
            lv_obj_set_style_bg_color(c, LQ_C_MESH, 0);
            lv_obj_set_style_bg_opa(c, 130, 0);    /* 51% */
            lv_obj_set_style_border_color(c, LQ_C_MESH, 0);
            lv_obj_set_style_border_width(c, 1, 0);
        }
    }

    if (key) {
        lv_obj_t *kc = lq_keycap(c, key);
        lv_obj_move_to_index(kc, 0);
    }

    if (net != LQ_NET_NONE) {
        lv_obj_t *dot = lv_obj_create(c);
        lv_obj_remove_style_all(dot);
        lv_obj_clear_flag(dot, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(dot, 5, 5);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(dot, lq_net_color(net), 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
    }

    lv_obj_t *cl = lq_label(c, label ? label : "", LQ_F_META, LQ_INK_PRIMARY);
    if (active && outdoor)
        lv_obj_set_style_text_color(cl, LQ_C_WHITE, 0);

    return c;
}

/* ================================================================
 * lq_keycap
 * ================================================================ */
lv_obj_t *lq_keycap(lv_obj_t *parent, const char *key)
{
    lv_obj_t *k = lv_obj_create(parent);
    lv_obj_remove_style_all(k);
    lv_obj_clear_flag(k, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(k, LV_SIZE_CONTENT, LQ_KEYCAP_MIN + 2);   /* default obj size is ~100px */
    lv_obj_set_style_min_width(k, LQ_KEYCAP_MIN, 0);
    lv_obj_set_style_min_height(k, LQ_KEYCAP_MIN, 0);
    lv_obj_set_style_pad_left(k, 2, 0);
    lv_obj_set_style_pad_right(k, 2, 0);
    lv_obj_set_style_radius(k, 3, 0);

    bool outdoor = (lq_look() == LQ_LOOK_OUTDOOR);
    if (outdoor) {
        lv_obj_set_style_bg_color(k, LQ_C_WHITE, 0);
        lv_obj_set_style_bg_opa(k, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(k, LQ_C_OUT_TEXT, 0);
        lv_obj_set_style_border_width(k, 1, 0);
        lv_obj_set_style_border_opa(k, LV_OPA_COVER, 0);
    } else {
        lv_obj_set_style_bg_color(k, LQ_C_WHITE, 0);
        lv_obj_set_style_bg_opa(k, 117, 0);    /* 46% */
        lv_obj_set_style_border_color(k, LQ_C_WHITE, 0);
        lv_obj_set_style_border_width(k, 1, 0);
        lv_obj_set_style_border_opa(k, 179, 0);  /* 70% */
    }

    /* darker bottom edge */
    lv_obj_t *be = lv_obj_create(k);
    lv_obj_remove_style_all(be);
    lv_obj_clear_flag(be, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(be, lv_pct(100), 1);
    lv_obj_set_style_bg_color(be, LQ_C_BLACK, 0);
    lv_obj_set_style_bg_opa(be, 23, 0);        /* 9% */
    lv_obj_align(be, LV_ALIGN_BOTTOM_MID, 0, 0);

    lv_obj_t *kl = lq_label(k, key ? key : "", LQ_F_LABEL, LQ_INK_PRIMARY);
    lv_obj_set_style_text_align(kl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(kl);

    return k;
}

/* ================================================================
 * lq_hint_badge
 * ================================================================ */
static void hint_badge_owner_deleted(lv_event_t *e)
{
    lv_obj_t *badge = (lv_obj_t *)lv_event_get_user_data(e);
    if(badge) lv_obj_del_async(badge);
}

lv_obj_t *lq_hint_badge(lv_obj_t *target, const char *key, lv_align_t align)
{
    /* rows (LEFT_MID): badge lives inside the row over its lead, so it scrolls
     * with the list. Everything else (tabs, chips, buttons): badge sits on the
     * target's top-right corner on the top layer, so it neither covers the
     * label nor gets clipped by a small target; it dies with the target. */
    bool inside = (align == LV_ALIGN_LEFT_MID);
    lv_obj_t *k = lq_keycap(inside ? target : lv_layer_top(), key);
    lv_obj_add_flag(k, LV_OBJ_FLAG_IGNORE_LAYOUT | LV_OBJ_FLAG_FLOATING);
    lv_obj_clear_flag(k, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(k, lv_color_hex(0x3FE6C8), 0);
    lv_obj_set_style_bg_opa(k, LV_OPA_COVER, 0);
    lv_obj_set_style_border_opa(k, 0, 0);
    /* dark ink on teal: recolor the keycap's label */
    for(uint32_t i = 0; i < lv_obj_get_child_cnt(k); i++) {
        lv_obj_t *ch = lv_obj_get_child(k, i);
        if(lv_obj_check_type(ch, &lv_label_class))
            lv_obj_set_style_text_color(ch, lv_color_hex(0x06201C), 0);
    }
    if(inside) {
        lv_obj_align(k, LV_ALIGN_TOP_LEFT, 1, 1);   /* corner tag on the lead icon */
    } else {
        lv_obj_update_layout(lv_obj_get_screen(target));
        lv_area_t a; lv_obj_get_coords(target, &a);
        lv_obj_update_layout(k);
        lv_coord_t w = lv_obj_get_width(k), h = lv_obj_get_height(k);
        lv_coord_t x = a.x2 - w + 3, y = a.y1 - h / 2;
        if(x > LV_HOR_RES - w) x = LV_HOR_RES - w;
        if(y < 0) y = 0;
        lv_obj_set_pos(k, x, y);
        lv_obj_add_event_cb(target, hint_badge_owner_deleted, LV_EVENT_DELETE, k);
    }
    return k;
}

/* ================================================================
 * lq_button
 * ================================================================ */
lv_obj_t *lq_button(lv_obj_t *parent, const char *label, bool primary,
                    const char *glyph, const char *key)
{
    lv_obj_t *b = lq_glass(parent, LQ_GLASS_LIGHT, LV_RADIUS_CIRCLE);
    lv_obj_set_size(b, LV_SIZE_CONTENT, LQ_BUTTON_H);
    lv_obj_set_style_pad_left(b, 12, 0);
    lv_obj_set_style_pad_right(b, 12, 0);
    lv_obj_set_flex_flow(b, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(b, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(b, 5, 0);

    bool outdoor_primary = primary && lq_look() == LQ_LOOK_OUTDOOR;
    if (outdoor_primary) {
        lv_obj_set_style_bg_color(b, LQ_C_OUT_TEXT, 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    } else if (primary) {
        lv_obj_set_style_bg_color(b, LQ_C_MESH, 0);
        lv_obj_set_style_bg_grad_color(b, LQ_C_ACTION_A, 0);
        lv_obj_set_style_bg_grad_dir(b, LV_GRAD_DIR_VER, 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    }

    if (glyph) {
        lv_obj_t *ic = lq_icon(b, glyph, LQ_I_ROW, LQ_INK_PRIMARY);
        if (outdoor_primary) lv_obj_set_style_text_color(ic, LQ_C_WHITE, 0);
    }

    lv_obj_t *bl = lq_label(b, label ? label : "", LQ_F_ROW, LQ_INK_PRIMARY);
    if (outdoor_primary) lv_obj_set_style_text_color(bl, LQ_C_WHITE, 0);

    if (key) {
        lq_keycap(b, key);
    }

    return b;
}

/* ================================================================
 * lq_avatar
 * ================================================================ */
static const uint32_t AVATAR_GRADS[6][2] = {
    { 0x2C6E8F, 0x15384D },
    { 0xB4572A, 0x6B2E14 },
    { 0x4E5872, 0x262C3D },
    { 0x5B3FC4, 0x34237A },
    { 0x1F8A70, 0x0F4A3C },
    { 0x8A3A6E, 0x4A1E3B },
};

static uint8_t tag_hash(const char *tag)
{
    uint8_t h = 0;
    while (*tag) h += (uint8_t)*tag++;
    return h % 6;
}

lv_obj_t *lq_avatar(lv_obj_t *parent, const char *tag, lq_net_t net, lv_coord_t size)
{
    lv_obj_t *outer = lv_obj_create(parent);
    lv_obj_remove_style_all(outer);
    lv_obj_clear_flag(outer, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(outer, size, size);
    /* no clip */

    lv_obj_t *circle = lv_obj_create(outer);
    lv_obj_remove_style_all(circle);
    lv_obj_clear_flag(circle, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(circle, size, size);
    lv_obj_set_style_radius(circle, LV_RADIUS_CIRCLE, 0);
    uint8_t idx = tag_hash(tag);
    lv_obj_set_style_bg_color(circle, lv_color_hex(AVATAR_GRADS[idx][0]), 0);
    lv_obj_set_style_bg_grad_color(circle, lv_color_hex(AVATAR_GRADS[idx][1]), 0);
    lv_obj_set_style_bg_grad_dir(circle, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_opa(circle, LV_OPA_COVER, 0);
    lv_obj_center(circle);

    /* tag label */
    size_t tlen = strlen(tag ? tag : "");
    lv_obj_t *tl = lq_label(outer, tag ? tag : "", (tlen > 2) ? LQ_F_LABEL : LQ_F_ROW, LQ_INK_PRIMARY);
    lv_obj_set_style_text_color(tl, lv_color_white(), 0);
    lv_obj_set_style_text_align(tl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_width(tl, lv_pct(100), 0);
    lv_obj_center(tl);

    /* net dot */
    if (net != LQ_NET_NONE) {
        lv_obj_t *dot = lv_obj_create(outer);
        lv_obj_remove_style_all(dot);
        lv_obj_clear_flag(dot, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(dot, 7, 7);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(dot, lq_net_color(net), 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(dot, LQ_C_GLASS_DARK, 0);
        lv_obj_set_style_border_width(dot, 1, 0);
        lv_obj_align(dot, LV_ALIGN_BOTTOM_RIGHT, 1, 1);
    }

    return outer;
}

/* ================================================================
 * lq_bubble
 * ================================================================ */
lv_obj_t *lq_bubble(lv_obj_t *parent, const char *text, bool outgoing,
                    const char *sender, const char *meta, lq_tick_t tick)
{
    bool outdoor = (lq_look() == LQ_LOOK_OUTDOOR);
    if (!text) text = "";

    /* wrapper: full width column; the bubble hugs the left or right edge */
    lv_obj_t *w = lv_obj_create(parent);
    lv_obj_remove_style_all(w);
    lv_obj_clear_flag(w, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(w, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(w, LV_FLEX_FLOW_COLUMN);
    lv_flex_align_t side = outgoing ? LV_FLEX_ALIGN_END : LV_FLEX_ALIGN_START;
    lv_obj_set_flex_align(w, LV_FLEX_ALIGN_START, side, side);   /* track too, or it stays left */
    lv_obj_set_style_pad_row(w, 2, 0);

    if (!outgoing && sender && sender[0]) {
        lv_obj_t *sl = lq_label(w, sender, LQ_F_LABEL, LQ_INK_MESH_SOFT);
        lv_obj_set_style_pad_left(sl, 4, 0);
    }

    /* bubble */
    lv_obj_t *b = lv_obj_create(w);
    lv_obj_remove_style_all(b);
    lv_obj_clear_flag(b, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(b, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_hor(b, 9, 0);
    lv_obj_set_style_pad_ver(b, 6, 0);
    lv_obj_set_style_radius(b, LQ_R_BUBBLE, 0);
    lv_color_t fill_a = LQ_C_BUBBLE_OUT_A, fill_b = LQ_C_BUBBLE_OUT_B;
    bool opaque = true;
    if (outgoing) {
        if (outdoor) {
            fill_a = fill_b = LQ_C_OUT_TEXT;
        }
        lv_obj_set_style_bg_color(b, fill_a, 0);
        lv_obj_set_style_bg_grad_color(b, fill_b, 0);
        lv_obj_set_style_bg_grad_dir(b, LV_GRAD_DIR_VER, 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    } else {
        lq_glass_apply(b, LQ_GLASS_LIGHT, LQ_R_BUBBLE);
        if (lq_look() == LQ_LOOK_GLASS) {
            lv_obj_set_style_bg_opa(b, 33, 0);              /* white 13% */
            opaque = false;
        }
    }

    /* tail: square off one bottom corner to a 4px radius. Only on opaque
     * fills: on translucent glass a second layer would show as a darker patch. */
    if (opaque && !(outdoor && !outgoing)) {
        lv_obj_t *tail = lv_obj_create(b);
        lv_obj_remove_style_all(tail);
        lv_obj_add_flag(tail, LV_OBJ_FLAG_IGNORE_LAYOUT);
        lv_obj_set_size(tail, LQ_R_BUBBLE, LQ_R_BUBBLE);
        lv_obj_set_style_radius(tail, LQ_R_BUBBLE_TAIL, 0);
        lv_obj_set_style_bg_color(tail, outgoing ? fill_b : lv_obj_get_style_bg_color(b, 0), 0);
        lv_obj_set_style_bg_opa(tail, LV_OPA_COVER, 0);
        /* the bubble's padding would push an aligned child inward: undo it */
        lv_obj_align(tail, outgoing ? LV_ALIGN_BOTTOM_RIGHT : LV_ALIGN_BOTTOM_LEFT,
                     outgoing ? 9 : -9, 6);
    }

    /* text: wrap at 208px, but hug short messages */
    lv_obj_t *tl = lq_label(b, text, LQ_F_BODY, LQ_INK_PRIMARY);
    if (outgoing && outdoor) lv_obj_set_style_text_color(tl, lv_color_white(), 0);
    lv_point_t sz;
    lv_txt_get_size(&sz, text, LQ_F_BODY, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_label_set_long_mode(tl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(tl, sz.x < 208 ? sz.x + 1 : 208);

    /* meta row */
    if (meta) {
        lv_obj_t *mr = lv_obj_create(w);
        lv_obj_remove_style_all(mr);
        lv_obj_clear_flag(mr, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(mr, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(mr, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(mr, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_left(mr, 4, 0);
        lv_obj_set_style_pad_right(mr, 4, 0);
        lv_obj_set_style_pad_column(mr, 3, 0);

        lv_obj_t *ml = lq_label(mr, meta, LQ_F_META, LQ_INK_MUTED);

        /* tick indicator */
        if (tick != LQ_TICK_NONE) {
            if (tick == LQ_TICK_SENT) {
                lv_obj_t *tc = lv_obj_create(mr);
                lv_obj_remove_style_all(tc);
                lv_obj_clear_flag(tc, LV_OBJ_FLAG_SCROLLABLE);
                lv_obj_set_size(tc, 6, 6);
                lv_obj_set_style_radius(tc, LV_RADIUS_CIRCLE, 0);
                lv_obj_set_style_bg_color(tc, LQ_C_WHITE, 0);
                lv_obj_set_style_bg_opa(tc, 44, 0);
            } else if (tick == LQ_TICK_ACKED) {
                lv_obj_t *t1 = lv_obj_create(mr);
                lv_obj_remove_style_all(t1);
                lv_obj_clear_flag(t1, LV_OBJ_FLAG_SCROLLABLE);
                lv_obj_set_size(t1, 5, 5);
                lv_obj_set_style_radius(t1, LV_RADIUS_CIRCLE, 0);
                lv_obj_set_style_bg_color(t1, LQ_C_MESH, 0);
                lv_obj_set_style_bg_opa(t1, LV_OPA_COVER, 0);
                lv_obj_t *t2 = lv_obj_create(mr);
                lv_obj_remove_style_all(t2);
                lv_obj_clear_flag(t2, LV_OBJ_FLAG_SCROLLABLE);
                lv_obj_set_size(t2, 5, 5);
                lv_obj_set_style_radius(t2, LV_RADIUS_CIRCLE, 0);
                lv_obj_set_style_bg_color(t2, LQ_C_MESH, 0);
                lv_obj_set_style_bg_opa(t2, LV_OPA_COVER, 0);
                lv_obj_align(t2, LV_ALIGN_LEFT_MID, 2, 0);
            } else if (tick == LQ_TICK_FAILED) {
                lv_obj_t *fc = lv_obj_create(mr);
                lv_obj_remove_style_all(fc);
                lv_obj_clear_flag(fc, LV_OBJ_FLAG_SCROLLABLE);
                lv_obj_set_size(fc, 6, 6);
                lv_obj_set_style_radius(fc, LV_RADIUS_CIRCLE, 0);
                lv_obj_set_style_bg_color(fc, LQ_C_BADGE, 0);
                lv_obj_set_style_bg_opa(fc, LV_OPA_COVER, 0);
            }
        }
    }

    return w;
}

/* ================================================================
 * lq_progress
 * ================================================================ */
lv_obj_t *lq_progress(lv_obj_t *parent, lv_coord_t w, int pct)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;

    lv_obj_t *track = lv_obj_create(parent);
    lv_obj_remove_style_all(track);
    lv_obj_clear_flag(track, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(track, w, 4);
    lv_obj_set_style_radius(track, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(track, LQ_C_WHITE, 0);
    lv_obj_set_style_bg_opa(track, 92, 0);    /* 36% */

    lv_coord_t fw = lv_pct(pct);   /* of the track, so w may be px or lv_pct() */
    lv_obj_t *fill = lv_obj_create(track);
    lv_obj_remove_style_all(fill);
    lv_obj_clear_flag(fill, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(fill, fw, 4);
    lv_obj_set_style_radius(fill, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(fill, LQ_C_MESH, 0);
    lv_obj_set_style_bg_grad_color(fill, LQ_C_ACTION_A, 0);
    lv_obj_set_style_bg_grad_dir(fill, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_opa(fill, LV_OPA_COVER, 0);

    bool outdoor = (lq_look() == LQ_LOOK_OUTDOOR);
    if (outdoor) {
        lv_obj_set_style_bg_color(track, LQ_C_WHITE, 0);
        lv_obj_set_style_bg_opa(track, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(track, LQ_C_OUT_TEXT, 0);
        lv_obj_set_style_border_width(track, 1, 0);
        lv_obj_set_style_bg_color(fill, LQ_C_BLACK, 0);
        lv_obj_set_style_bg_grad_color(fill, LQ_C_BLACK, 0);
    }

    lv_obj_align(fill, LV_ALIGN_LEFT_MID, 0, 0);
    return track;
}

/* ================================================================
 * lq_ring
 * ================================================================ */
lv_obj_t *lq_ring(lv_obj_t *parent, lv_coord_t size, int pct, lv_coord_t width)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;

    lv_obj_t *arc = lv_arc_create(parent);
    lv_obj_set_size(arc, size, size);
    lv_arc_set_rotation(arc, 270);
    lv_arc_set_bg_angles(arc, 0, 360);
    lv_arc_set_range(arc, 0, 100);
    lv_arc_set_value(arc, pct);
    lv_obj_remove_style(arc, NULL, LV_PART_KNOB);
    lv_obj_clear_flag(arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(arc, width, LV_PART_MAIN);
    lv_obj_set_style_arc_width(arc, width, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(arc, true, LV_PART_INDICATOR);

    bool outdoor = (lq_look() == LQ_LOOK_OUTDOOR);
    if (outdoor) {
        lv_obj_set_style_arc_color(arc, LQ_C_BLACK, LV_PART_MAIN);
        lv_obj_set_style_arc_opa(arc, 102, LV_PART_MAIN);  /* 40% */
        lv_obj_set_style_arc_color(arc, LQ_C_BLACK, LV_PART_INDICATOR);
    } else {
        lv_obj_set_style_arc_color(arc, LQ_C_WHITE, LV_PART_MAIN);
        lv_obj_set_style_arc_opa(arc, 92, LV_PART_MAIN);   /* 36% */
        lv_obj_set_style_arc_color(arc, LQ_C_MESH, LV_PART_INDICATOR);
    }

    return arc;
}

/* ================================================================
 * lq_widget
 * ================================================================ */
lv_obj_t *lq_widget(lv_obj_t *parent, lv_coord_t w, lv_coord_t h)
{
    lv_obj_t *wgt = lq_glass(parent, LQ_GLASS_DARK, 13);
    lv_obj_set_size(wgt, w, h);
    lv_obj_set_style_pad_left(wgt, 9, 0);
    lv_obj_set_style_pad_right(wgt, 9, 0);
    lv_obj_set_style_pad_top(wgt, 7, 0);
    lv_obj_set_style_pad_bottom(wgt, 7, 0);
    lv_obj_set_flex_flow(wgt, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(wgt, 2, 0);
    return wgt;
}
