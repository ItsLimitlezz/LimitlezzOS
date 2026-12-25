/* Rows of a long, non-virtualized screen, built only near the viewport.
 *
 * An off-screen row is one empty object of the right height; creating the real
 * one (tile, labels, value: about ten objects, several layout passes) waits
 * until it is about to be seen. Unlike lz_vlist the rows may sit in any
 * container, between headings and cards, and stay once built. */
#include "ui.h"
#include "scroller.h"
#include "lq/lq.h"

#define LAZY_MAX    104        /* App Store: 64 in the list, 32 on the card, the rest */
#define LAZY_MARGIN 40         /* px above and below the viewport that are built too */

static struct { lv_obj_t *ph; int idx; lz_lazy_cb cb; } g_wait[LAZY_MAX];
static int       g_wait_n;
static lv_obj_t *g_body;
static bool      g_queued;
static bool      g_reach;       /* scrolled; the compositor will ask for new rows */

void lz_lazy_reset(void) { g_wait_n = 0; g_body = NULL; g_reach = false; }

bool lz_lazy_fill(void)
{
    if(!g_wait_n) return false;
    lv_area_t v, a;
    lv_obj_update_layout(g_body);
    lv_obj_get_coords(g_body, &v);
    int keep = 0, made = 0;
    static lv_obj_t *rows[LAZY_MAX];
    lv_disp_enable_invalidation(NULL, false);      /* see reconcile() in vlist.c */
    lq_build_begin();
    for(int i = 0; i < g_wait_n; i++) {
        lv_obj_t *ph = g_wait[i].ph;
        lv_obj_get_coords(ph, &a);
        if(a.y2 < v.y1 - LAZY_MARGIN || a.y1 > v.y2 + LAZY_MARGIN) { g_wait[keep++] = g_wait[i]; continue; }
        lz_nav_untrack(ph);                    /* the row takes its place in the focus table */
        lv_obj_t *row = g_wait[i].cb(lv_obj_get_parent(ph), g_wait[i].idx);
        lv_obj_move_to_index(row, (int32_t)lv_obj_get_index(ph));
        lv_obj_del(ph);
        rows[made++] = row;
        lq_build_lay(row);
    }
    bool built = keep != g_wait_n;
    g_wait_n = keep;
    lq_build_end();
    if(built) lv_obj_update_layout(g_body);
    lv_disp_enable_invalidation(NULL, true);
    lz_sc_building(true);
    for(int i = 0; i < made; i++) lv_obj_invalidate(rows[i]);
    lz_sc_building(false);
    for(int i = 0; i < made; i++) lz_sc_dirty(rows[i]);       /* those off screen as well */
    return built;
}

/* deferred: the finger may be on the object that gets replaced */
static void fill_async(void *p)
{
    (void)p;
    g_queued = false;
    lz_lazy_fill();
    lq_lens_flush();           /* the focused row may be among them */
}

static void scroll_cb(lv_event_t *e)
{
    (void)e;
    if(lz_sc_defers()) { g_reach = true; return; }
    if(g_wait_n && !g_queued) { g_queued = true; lv_async_call(fill_async, NULL); }
}

bool lz_lazy_pump(void)
{
    if(!g_reach) return false;
    g_reach = false;
    if(!lz_lazy_fill()) return false;
    lq_lens_flush();
    return true;
}

void lz_lazy_again(lv_obj_t *parent, int child, int idx, lz_lazy_cb cb)
{
    lv_obj_t *row = lv_obj_get_child(parent, child);
    if(!row || !lv_obj_get_child_cnt(row)) return;      /* not built yet */
    int h = lv_obj_get_height(row);
    lz_nav_untrack(row);
    lv_obj_del(row);
    lz_lazy_row(g_body, parent, h, idx, cb);
    lv_obj_move_to_index(lv_obj_get_child(parent, -1), child);
}

void lz_lazy_row(lv_obj_t *body, lv_obj_t *parent, int height, int idx, lz_lazy_cb cb)
{
    if(g_wait_n >= LAZY_MAX) { cb(parent, idx); return; }
    if(g_body != body) {
        g_body = body;
        lv_obj_add_event_cb(body, scroll_cb, LV_EVENT_SCROLL, NULL);
    }
    lv_obj_t *ph = lz_box(parent);
    lv_obj_set_size(ph, lv_pct(100), height);
    /* a focus step may scroll to it, but fills it before it aims the lens */
    lz_nav_track_lens(ph, idx, LQ_R_ROW);
    g_wait[g_wait_n].ph = ph;
    g_wait[g_wait_n].idx = idx;
    g_wait[g_wait_n].cb = cb;
    g_wait_n++;
}
