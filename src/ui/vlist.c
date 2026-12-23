/* Virtualized list — see vlist.h. Only the rows in the viewport (+2 buffer
 * above/below) exist as LVGL objects; the rest of the scroll height is held by
 * a tall, empty content panel so scrolling and momentum feel normal. */
#include "vlist.h"
#include "lq/lq.h"
#include "ui.h"
#include "scroller.h"
#include "theme.h"
#include <string.h>

#define VL_BUFFER 2          /* rows kept above and below the viewport */
#define VL_MAX    256        /* >= LZ_MAX_NODES; tracked rows */
#define PART_PX   8100       /* LVGL takes a place or a size above 8191 px for a percentage */
#define PART_OVER 40         /* the panel goes on for so long where the list is cut: its round end is not seen */

static struct {
    lv_obj_t       *body;     /* scroll container */
    lv_obj_t       *part[2];  /* tall inner panel (absolute-positioned rows); the second holds the end of a very long list */
    int             cut, cut_row;     /* where the second begins, and its first row */
    int             header_h;
    int             count;
    int             stride;
    int             focus_base;
    lz_vlist_row_cb cb;
    void           *ctx;
    uint32_t      (*look)(int index);
    uint32_t        seen[32];       /* look() of the rows that exist, at i % 32 */
    lv_obj_t       *rows[VL_MAX];   /* rows[i] = object for item i, or NULL */
    int             win_first, win_last;  /* instantiated range, -1 = none */
} VL;

static bool g_pending = false;   /* a reconcile is queued (coalesces scroll bursts) */

/* called by lz_rebuild() before it wipes the screen: the body (and its scroll
 * handler) is about to be deleted, so drop our pointers and don't touch them. */
void lz_vlist_invalidate(void) { VL.body = VL.part[0] = VL.part[1] = NULL; }

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* window of items to keep alive for a given scroll offset */
static void compute_window(int scroll_y, int *out_first, int *out_last)
{
    int view_h = lq_building() ? lv_obj_get_style_height(VL.body, 0) : lv_obj_get_height(VL.body);
    if(view_h <= 0) view_h = 200;
    int first = (scroll_y - VL.header_h) / VL.stride - VL_BUFFER;
    int last  = (scroll_y + view_h - VL.header_h) / VL.stride + VL_BUFFER;
    first = clampi(first, 0, VL.count - 1);
    last  = clampi(last,  0, VL.count - 1);
    if(last < first) last = first;
    *out_first = first;
    *out_last  = last;
}

static void build_row(int i)
{
    if(i < 0 || i >= VL.count || i >= VL_MAX) return;
    if(VL.rows[i]) return;
    int p = i >= VL.cut_row, y = VL.header_h + i * VL.stride - (p ? VL.cut : 0);
    bool focused = (S.focus == VL.focus_base + i);
    bool screen = lq_building();       /* the whole screen is being built: laid out at its end */
    if(!screen) lq_build_begin();
    VL.rows[i] = VL.cb(VL.part[p], i, y, focused, VL.ctx);
    VL.seen[i % 32] = VL.look(i);
    if(!screen) { lq_build_lay(VL.rows[i]); lq_build_end(); }
}

/* delete rows that left the window, create rows that entered it — in place,
 * without touching the scroll container (so touch momentum is preserved) */
static void reconcile(int nf, int nl)
{
    lv_obj_update_layout(VL.body);      /* what waited for it is no part of this */
    lz_sc_building(true);
    for(int i = VL.win_first; i <= VL.win_last; i++) {
        if(i < 0 || i >= VL_MAX) continue;
        if((i < nf || i > nl) && VL.rows[i]) {
            lz_nav_untrack(VL.rows[i]);
            lv_obj_del(VL.rows[i]);
            VL.rows[i] = NULL;
        }
    }
    /* Without this, every style set on every new object and every step of its
     * layout works out which area to redraw. Anything else that waits for the
     * layout goes first, and the new rows are invalidated once, in place. */
    uint32_t old = 0;
    for(int i = nf; i <= nl; i++) if(VL.rows[i]) old |= 1u << (i - nf);
    lv_obj_update_layout(VL.body);
    lv_disp_enable_invalidation(NULL, false);
    for(int i = nf; i <= nl; i++) build_row(i);
    lv_obj_update_layout(VL.body);
    lv_disp_enable_invalidation(NULL, true);
    for(int i = nf; i <= nl; i++) if(VL.rows[i] && !(old >> (i - nf) & 1)) lv_obj_invalidate(VL.rows[i]);
    VL.win_first = nf;
    VL.win_last  = nl;
    lz_sc_building(false);
}

/* Reconcile runs deferred (lv_async_call): doing it inside the scroll event
 * could delete the row the input device is mid-gesture on. By the time this
 * fires the gesture state has settled, and reading the live scroll position
 * means a burst of scroll events collapses into one reconcile to the latest. */
static bool catch_up(void)
{
    g_pending = false;
    if(!VL.body) return false;    /* screen was rebuilt out from under us */
    int sy = lv_obj_get_scroll_y(VL.body);
    int nf, nl;
    compute_window(sy, &nf, &nl);
    if(nf == VL.win_first && nl == VL.win_last) return false;
    reconcile(nf, nl);
    lq_lens_flush();   /* the focused row may have been rebuilt */
    return true;
}
static void vl_reconcile_async(void *p) { (void)p; catch_up(); }

/* the scroll compositor calls this when it has time, or must have the rows */
bool lz_vlist_pump(void)
{
    if(!g_pending || !catch_up()) return false;
    lv_obj_update_layout(VL.body);
    return true;
}

bool lz_vlist_has(int y0, int y1)
{
    if(!VL.body) return true;
    int top = lv_obj_get_style_pad_top(VL.body, 0) + VL.header_h;
    int a = y0 < top ? 0 : (y0 - top) / VL.stride, b = y1 < top ? 0 : (y1 - top) / VL.stride;
    if(y1 < top || a >= VL.count) return true;      /* no rows there */
    if(b >= VL.count) b = VL.count - 1;
    return a >= VL.win_first && b <= VL.win_last;
}

bool lz_vlist_active(const lv_obj_t *body) { return body && VL.body == body; }

void lz_vlist_need_row(int focus)
{
    int i = focus - VL.focus_base;
    if(i < 0 || i >= VL.count || i >= VL_MAX) return;   /* a header row: always there */
    if(!VL.rows[i]) {                              /* see reconcile() */
        lv_obj_update_layout(VL.body);
        lv_disp_enable_invalidation(NULL, false);
        build_row(i);
        lv_obj_update_layout(VL.body);
        lv_disp_enable_invalidation(NULL, true);
        lv_obj_invalidate(VL.rows[i]);
    }
    if(i < VL.win_first) VL.win_first = i;         /* so the next reconcile sees it */
    if(i > VL.win_last)  VL.win_last = i;
}

void lz_vlist_refresh(void)
{
    if(!VL.body) return;
    bool any = false;
    for(int i = VL.win_first; i <= VL.win_last && i < VL_MAX; i++) {
        if(!VL.rows[i] || VL.look(i) == VL.seen[i % 32]) continue;
        lz_nav_untrack(VL.rows[i]);
        lv_obj_del(VL.rows[i]);
        VL.rows[i] = NULL;
        lz_vlist_need_row(VL.focus_base + i);
        lz_sc_dirty(VL.rows[i]);        /* LVGL reports no change while it is off screen */
        any = true;
    }
    if(any) lq_lens_flush();            /* the focused row may be among them */
}

/* no lens flush: the caller commits the lens once, at the end */
void lz_vlist_settle(void)
{
    int nf, nl;
    compute_window(lv_obj_get_scroll_y(VL.body), &nf, &nl);
    if(nf != VL.win_first || nl != VL.win_last) reconcile(nf, nl);
}

static void vl_scroll_cb(lv_event_t *e)
{
    (void)e;
    if(g_pending) return;
    g_pending = true;
    if(!lz_sc_defers()) lv_async_call(vl_reconcile_async, NULL);
}

lv_obj_t *lz_vlist(lv_obj_t *body, int header_h, int count, int stride,
                   int focus_base, lz_vlist_row_cb cb, void *ctx, uint32_t (*look)(int index))
{
    memset(&VL, 0, sizeof VL);
    g_pending = false;
    VL.body = body;
    VL.header_h = header_h;
    VL.count = count;
    VL.stride = stride;
    VL.focus_base = focus_base;
    VL.cb = cb;
    VL.ctx = ctx;
    VL.look = look;
    VL.win_first = 0;
    VL.win_last = -1;

    int content_h = header_h + (count > 0 ? count * stride : 0);
    VL.cut_row = content_h > PART_PX ? (PART_PX - header_h) / stride : count;
    VL.cut = header_h + VL.cut_row * stride;
    for(int p = 0; p < 2 && (!p || VL.cut_row < count); p++) {
        lv_obj_t *o = VL.part[p] = lz_box(body);
        lv_obj_set_width(o, lv_pct(100));
        lv_obj_set_height(o, p ? content_h - VL.cut : VL.cut);
        if(!p) continue;
        lv_obj_add_flag(o, LV_OBJ_FLAG_IGNORE_LAYOUT);
        lv_obj_set_y(o, VL.cut);
    }

    /* where the list was: the content is as tall as it will be, but nothing is
     * laid out yet, and laying out a half-built screen costs as much as building it */
    int max = lv_obj_get_style_pad_top(body, 0) + content_h + lv_obj_get_style_pad_bottom(body, 0)
              - lv_obj_get_style_height(body, 0);
    int sc = clampi(lz_nav_kept_scroll(), 0, max > 0 ? max : 0);

    int nf, nl;
    compute_window(sc, &nf, &nl);
    for(int i = nf; i <= nl; i++) build_row(i);
    VL.win_first = nf;
    VL.win_last  = nl;

    lv_obj_add_event_cb(body, vl_scroll_cb, LV_EVENT_SCROLL, NULL);

    return VL.part[0];
}

void lz_vlist_panel(int y, int h)
{
    for(int p = 0; p < 2 && VL.part[p]; p++) {
        const bool goes_on = !p && VL.part[1];
        const int top = p ? -PART_OVER : y, end = goes_on ? VL.cut + PART_OVER : y + h - (p ? VL.cut : 0);
        lv_obj_t *o = lq_glass(VL.part[p], LQ_GLASS_DARK, LQ_R_CARD);
        lv_obj_clear_flag(o, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_pos(o, 0, top);
        lv_obj_set_size(o, lv_pct(100), end - top);
        lv_obj_move_background(o);                         /* the rows are there already */
        if(!goes_on) lv_obj_set_height(VL.part[p], end);   /* or it cuts off the rounded end */
    }
}
