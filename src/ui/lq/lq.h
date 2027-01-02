/**
 * Liquid UI component kit (spec: limitlezzOS-liquid-UI-spec.md §3-§5).
 *
 * Everything here builds plain LVGL objects inside the normal rebuild-per-
 * change screen model (ui.c): a screen function creates components, marks the
 * focused one with lq_lens_target(), and lz_rebuild() calls lq_lens_commit().
 *
 * Paint depends on the current look (Glass / Solid / Outdoor). Layout and
 * sizes never depend on the look. Components never hard-code text colors:
 * they use lq_label() inks, which resolve per look.
 *
 * Files: lq_core.c (looks, glass, backdrop, lens, labels, palette),
 *        lq_chrome.c (header, pill, composer, dock, hint bar, sheet, body),
 *        lq_controls.c (tile, group/row, toggle, segmented, chip, keycap,
 *                       button, avatar, bubble, progress, ring, widget).
 */
#ifndef LQ_H
#define LQ_H

#include "lvgl.h"
#include "lq_tokens.h"
#include "lq_fonts.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ===================== core (lq_core.c) ===================== */

typedef enum { LQ_LOOK_GLASS = 0, LQ_LOOK_SOLID = 1, LQ_LOOK_OUTDOOR = 2 } lq_look_t;
lq_look_t lq_look(void);
void      lq_set_look(lq_look_t look);       /* takes effect on the next rebuild */
bool      lq_reduce_motion(void);            /* true for Solid and Outdoor: animations jump */

/* inks: semantic text colors, resolved per look (Outdoor maps all to black,
 * except DANGER which stays red-ish dark) */
typedef enum {
    LQ_INK_PRIMARY,     /* text.primary */
    LQ_INK_MUTED,       /* text.muted (68%) */
    LQ_INK_MESH,        /* accent.mesh */
    LQ_INK_MESH_SOFT,   /* accent.mesh.soft: sender tags, header subtitles */
    LQ_INK_CORE,        /* accent.core */
    LQ_INK_DANGER,      /* danger.text */
} lq_ink_t;
lv_color_t lq_ink(lq_ink_t ink);
lv_opa_t   lq_ink_opa(lq_ink_t ink);         /* MUTED -> 68%, else cover */
lv_obj_t  *lq_label(lv_obj_t *parent, const char *text, const lv_font_t *font, lq_ink_t ink);
lv_obj_t  *lq_icon(lv_obj_t *parent, const char *glyph, const lv_font_t *icon_font, lq_ink_t ink);

/* plain object without styles that never scrolls, and a bare label: use these
 * instead of lv_obj_create() and lv_label_create(), they are cheaper to draw */
lv_obj_t  *lq_obj(lv_obj_t *parent);
lv_obj_t  *lq_label_create(lv_obj_t *parent);
lv_obj_t  *lq_label_text(lv_obj_t *parent, const char *text);
bool       lq_plain(const lv_obj_t *obj);     /* an lq_obj() that draws nothing outside itself */
void       lq_label_dots(lv_obj_t *label);    /* long mode "..." for a new label */

/* Building many objects at once (lq_layout.c). Between begin and end style changes
 * have no effect on sizes yet; then lq_build_lay() every new tree, and
 * lv_obj_update_layout() as usual. */
void       lq_build_begin(void);
void       lq_build_lay(lv_obj_t *tree);
void       lq_build_end(void);
bool       lq_building(void);
/* one tree outside of lz_rebuild(), which does all this for the whole screen: laid
 * out in one pass too, and redrawn as a whole. Pass on what begin() returned. */
bool       lq_part_begin(void);
void       lq_part_end(bool mine, lv_obj_t *tree);
#define LQ_NO_DOTS 0xFFFFFFFFu                /* lv_label_t.dot_end, LV_LABEL_DOT_END_INV in lv_label.c */

/* networks, for dots / chips / avatars */
typedef enum { LQ_NET_NONE = -1, LQ_NET_MT = 0, LQ_NET_MC = 1 } lq_net_t;
lv_color_t lq_net_color(lq_net_t net);       /* teal / amber */

/* backdrop: paints the screen root. Glass -> wallpaper image; Solid -> bg.base;
 * Outdoor -> white. Also selects which blurred copy glass panels sample. */
typedef enum { LQ_WP_HOME = 0, LQ_WP_APP = 1 } lq_wp_t;
void lq_paint_root(lv_obj_t *root, lq_wp_t wp);
/* prepares fast copies of the wallpapers, a bit per call; false when done */
bool lq_wallpaper_step(void);

/* glass panel (§3.3): blurred-wallpaper backdrop clipped to the object and its
 * radius, then the tint, 1px edge and 1px top highlight. Solid look: opaque
 * tint pre-blended on bg.base. Outdoor: white fill + 2px black border. */
typedef enum { LQ_GLASS_LIGHT, LQ_GLASS_DARK, LQ_GLASS_DARKER } lq_tint_t;
lv_obj_t *lq_glass(lv_obj_t *parent, lq_tint_t tint, lv_coord_t radius);
void      lq_glass_apply(lv_obj_t *obj, lq_tint_t tint, lv_coord_t radius);  /* make an existing obj glass */

/* focus lens (§5.2, idea 02): one lens on the top layer glides between targets.
 * Call lq_lens_target() for the focused object while building a screen;
 * lz_rebuild() calls lq_lens_commit() after layout + scroll. No target in a
 * build -> the lens hides. tile = true: tiles are focused by their own ring,
 * the lens only hides. */
void lq_lens_target(lv_obj_t *obj, lv_coord_t radius);
void lq_lens_commit(void);
void lq_lens_hide(void);
void lq_lens_detach(void);  /* call before deleting the screen (lz_rebuild does) */
void lq_lens_sync(void);    /* snap the lens to its target after a scroll */
void lq_lens_flush(void);   /* commit a target set outside lz_rebuild (virtual lists) */
void lq_lens_set_animate(bool on);   /* sim screenshots turn the glide off */

/* app tile palette (§6 idea 09) */
typedef enum {
    LQ_TILE_TEAL, LQ_TILE_CYAN, LQ_TILE_PURPLE, LQ_TILE_VIOLET, LQ_TILE_BLUE,
    LQ_TILE_ORANGE, LQ_TILE_RED, LQ_TILE_SLATE, LQ_TILE_GLASS, LQ_TILE_AMBER,
    LQ_TILE_GREEN, LQ_TILE_PINK, LQ_TILE__COUNT
} lq_tile_color_t;
void lq_tile_colors(lq_tile_color_t c, lv_color_t *top, lv_color_t *bottom);  /* gradient pair */
lv_color_t lq_tile_pastel(lq_tile_color_t c);                                  /* Outdoor fill */
lq_tile_color_t lq_tile_for_hue(int hue);   /* app hue (0-359, <0 = none) -> nearest tile color */

/* ===================== chrome (lq_chrome.c) ===================== */

/* full-screen scroll body for app screens: transparent, pad_top = 45 (under the
 * header), pad_bottom = 14 or composer height + 14, side pad 9, flex column,
 * row gap 5. Registers itself with lz_nav_set_scroll(). */
lv_obj_t *lq_body(lv_obj_t *root, bool has_composer);

/* floating header capsule at (6,6) size 308x33, glass DARKER. back = true adds
 * the 23px circle back button (calls lz_back). subtitle may be NULL (ink
 * MESH_SOFT). Returns the header; use the slots to add more. */
lv_obj_t *lq_header(lv_obj_t *root, const char *title, const char *subtitle, bool back);
lv_obj_t *lq_header_lead(lv_obj_t *header);   /* slot before the title (avatar or tile, 22px) */
lv_obj_t *lq_header_right(lv_obj_t *header);  /* right slot: flex row, gap 5 */

/* 23px circle button: glass LIGHT, or the action gradient when primary */
lv_obj_t *lq_circle_btn(lv_obj_t *parent, const char *glyph, bool primary);

/* status row for Home/Lock: time (TITLE font, left at x=10) + status pill (right).
 * The pill (§5.1): capsule h18, glass LIGHT: Meshtastic dot + node count, MeshCore
 * ring (hollow amber when off), signal bars, battery % + glyph. */
void lq_status_row(lv_obj_t *root);
void lq_status_live(void);                    /* bring it up to date in place, if there is one */
void lq_status_pill_pulse(bool tx);           /* idea 05: 150ms teal (rx) / violet (tx) flash */
void lq_label_set(lv_obj_t *label, const char *text);       /* only if it is another text */

/* composer capsule at bottom (y = 240-7-33), glass DARKER: emoji button, text or
 * placeholder, "<n> left" pill, primary send circle. */
lv_obj_t *lq_composer(lv_obj_t *root, const char *text, const char *placeholder, int bytes_left);

/* dock: glass capsule at the bottom (sides 9, bottom 7), 4 equal cells; add
 * tiles with lq_tile(dock, LQ_TILE_DOCK, ...). */
lv_obj_t *lq_dock(lv_obj_t *root);

/* hint bar: small glass capsule at bottom center with keycap + label pairs */
typedef struct { const char *key; const char *label; } lq_hint_t;
lv_obj_t *lq_hintbar(lv_obj_t *root, const lq_hint_t *hints, int n);

/* sheet/modal: full-screen scrim, then a centered glass DARKER card (radius 16)
 * of w x h. Returns the card (flex column, pad 10, gap 6). */
lv_obj_t *lq_sheet(lv_obj_t *root, lv_coord_t w, lv_coord_t h);

/* ===================== controls (lq_controls.c) ===================== */

/* app tile: gradient rounded square (size 36 grid / 32 dock / 21 row) with a
 * white glyph (LQ_I_TILE for >= 30, LQ_I_ROW for row tiles), optional
 * label under it (ROW font for grid, LABEL for dock), badge (>0 = red count),
 * soon = amber "SOON" badge + 45% opacity. focused = white 1.5px ring + teal
 * glow (tiles do not use the lens). Returns the outer cell (tile + label). */
lv_obj_t *lq_tile(lv_obj_t *parent, lv_coord_t size, const char *glyph, lq_tile_color_t color,
                  const char *label, bool focused, int badge, bool soon);
void lq_tile_set_focus(lv_obj_t *cell, bool focused);   /* move the ring without a rebuild */

/* section label above a group: "NETWORKS" style (LABEL font, muted, tracked),
 * optional right text in an ink (e.g. "MESHTASTIC 100%" in MESH). */
lv_obj_t *lq_section(lv_obj_t *parent, const char *label, const char *right, lq_ink_t right_ink);
lv_obj_t *lq_logo_img(lv_obj_t *parent);     /* the LimitlezzOS logo, 72 px wide; black in the Outdoor look */

/* list group: glass DARK, radius 12, pad 3, rows stacked with 1px gap, full width */
lv_obj_t *lq_group(lv_obj_t *parent);

/* row inside a group: radius 9, height 32 if subtitle else 27, full width.
 * Layout: [lead slot][title / subtitle column, grows][trailing slot].
 * focused -> calls lq_lens_target(row, LQ_R_ROW). disabled -> 45% opacity. */
lv_obj_t *lq_row(lv_obj_t *group, const char *title, const char *subtitle, bool focused, bool disabled);
void lq_row_lead_tile(lv_obj_t *row, const char *glyph, lq_tile_color_t color);
void lq_row_lead_avatar(lv_obj_t *row, const char *tag, lq_net_t net);
void lq_row_value(lv_obj_t *row, const char *text);            /* muted value text */
void lq_row_chevron(lv_obj_t *row);
lv_obj_t *lq_row_toggle(lv_obj_t *row, bool on, bool disabled);
void lq_row_pill(lv_obj_t *row, const char *text, lq_ink_t ink);
void lq_row_time_badge(lv_obj_t *row, const char *time, int unread); /* conversation rows */
void lq_row_keycap(lv_obj_t *row, const char *key);

/* toggle 27x16: on = mesh gradient, off = white 18%, 12px white knob */
lv_obj_t *lq_toggle(lv_obj_t *parent, bool on, bool disabled);

/* segmented control (<= 3 segments): glass capsule, active segment knob.
 * keys may be NULL, or an array of n keycap labels (hint mode). */
lv_obj_t *lq_segmented(lv_obj_t *parent, const char *const *labels, int n, int active,
                       const char *const *keys);

/* chip h17 capsule: active = mesh 20% fill + mesh border; optional net dot and keycap */
lv_obj_t *lq_chip(lv_obj_t *parent, const char *label, bool active, lq_net_t net, const char *key);

/* keycap: min 10x10, radius 3, white 18%, 1px border, darker bottom edge */
lv_obj_t *lq_keycap(lv_obj_t *parent, const char *key);

/* shortcut hint badge: floating teal keycap on `target`, aligned per `align`
 * (LV_ALIGN_LEFT_MID gets a 3px inset). Appended last, so the target's
 * existing child indexes don't change. Returns the badge. */
lv_obj_t *lq_hint_badge(lv_obj_t *target, const char *key, lv_align_t align);

/* button h25 capsule: primary = action gradient, else glass LIGHT. glyph/key optional. */
lv_obj_t *lq_button(lv_obj_t *parent, const char *label, bool primary, const char *glyph,
                    const char *key);

/* avatar: circle with a dark gradient picked from the tag hash, 2-4 letter tag,
 * net dot at bottom right */
lv_obj_t *lq_avatar(lv_obj_t *parent, const char *tag, lq_net_t net, lv_coord_t size);

/* chat bubble: incoming = white 13% glass, tail bottom-left, optional sender
 * tag above; outgoing = action gradient, right aligned, tail bottom-right.
 * meta under it ("10:23 AM · Acked via 2 hops"). Max width 75% of parent. */
typedef enum { LQ_TICK_NONE, LQ_TICK_SENT, LQ_TICK_ACKED, LQ_TICK_FAILED } lq_tick_t;
lv_obj_t *lq_bubble(lv_obj_t *parent, const char *text, bool outgoing, const char *sender,
                    const char *meta, lq_tick_t tick);

/* progress bar (h4, track white 14%, mesh gradient fill) and ring (lv_arc) */
lv_obj_t *lq_progress(lv_obj_t *parent, lv_coord_t w, int pct);
lv_obj_t *lq_ring(lv_obj_t *parent, lv_coord_t size, int pct, lv_coord_t width);

/* widget card: glass DARK, radius 13, pad 7x9, flex column gap 2. Add labels. */
lv_obj_t *lq_widget(lv_obj_t *parent, lv_coord_t w, lv_coord_t h);

#ifdef __cplusplus
}
#endif
#endif
