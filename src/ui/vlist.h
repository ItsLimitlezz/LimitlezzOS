/**
 * LimitlezzOS virtualized list — render only what's on screen.
 *
 * A long list (e.g. 250 heard nodes) would create thousands of LVGL objects
 * and exhaust the 96KB object pool, crashing the app. lz_vlist instead builds
 * only the rows in the viewport plus a small buffer (2 above / 2 below) and
 * recycles them as the list scrolls — rows that leave the window are deleted,
 * rows that enter are created. The full scroll height is preserved by a tall
 * content panel, so the scrollbar and touch momentum behave normally. LVGL's
 * coordinates end at 8191 px: the rows beyond (from the 201st node on, say) are
 * in a second panel below the first.
 *
 * Rows are recycled in place for touch-drag/momentum (so a fling is never
 * interrupted by destroying the container under the finger) and for
 * trackball focus steps (lz_vlist_need_row/settle, called by ui.c).
 */
#ifndef LZ_VLIST_H
#define LZ_VLIST_H

#include "lvgl.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Build one row for `index` as a child of `content`. The callback must create
 * the row (parent = content), give it a fixed height, position it with
 * lv_obj_set_y(row, y), and RETURN it (so it can be recycled). `focused` = this
 * item currently holds the nav focus. */
typedef lv_obj_t *(*lz_vlist_row_cb)(lv_obj_t *content, int index, int y, bool focused, void *ctx);

/* Create a virtualized list inside scroll container `body`.
 *   header_h   : px reserved above item 0 for caller-drawn header rows
 *   count      : number of list items
 *   stride     : per-item vertical step in px (row height incl. the gap)
 *   focus_base : nav focus index of item 0 (header rows occupy 0..focus_base-1)
 *   cb, ctx    : row builder + opaque context
 *   look       : what an item shows, as a number (see lz_vlist_refresh)
 * Returns the content panel; the caller draws header rows into it at y<header_h
 * (and calls lz_nav_track on them). */
lv_obj_t *lz_vlist(lv_obj_t *body, int header_h, int count, int stride,
                   int focus_base, lz_vlist_row_cb cb, void *ctx, uint32_t (*look)(int index));

/* the glass panel behind the rows, h px from y on; the list ends where it ends */
void lz_vlist_panel(int y, int h);

/* news: build the rows again whose look() is another one than when they were built */
void lz_vlist_refresh(void);

/* Drop references to the scroll container — call right before the screen is
 * wiped (lz_rebuild), so a deferred reconcile can't touch a deleted body. */
void lz_vlist_invalidate(void);

/* For ui.c, which decides where the list scrolls to (lz_vlist starts at
 * lz_nav_kept_scroll): lz_vlist_active says if `body` holds a virtual list,
 * need_row builds the row of a nav index if it is off screen, settle recycles
 * rows for the scroll position reached. */
bool lz_vlist_active(const lv_obj_t *body);
void lz_vlist_need_row(int focus);
void lz_vlist_settle(void);

#ifdef __cplusplus
}
#endif

#endif
