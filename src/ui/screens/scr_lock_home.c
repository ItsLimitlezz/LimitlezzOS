/* Lock screen + Home launcher (paged iOS-style 4x2 grid per design) */
#include "../ui.h"
#include "../lq/lq.h"
#include "../lq/lq_fonts.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

/* ===== Lock ===== */

static void lock_tap(void) { lz_ui_key(LZ_K_ENTER, 0); }  /* tap anywhere unlocks */

/* lock-screen notification: tapping it opens the conversation directly (which
 * clears its unread, so the notification goes away after you view it) */
static lz_thread_rt *g_notif_t;
static void notif_tap(void) { if(g_notif_t) lz_open_convo(g_notif_t); }

/* small "#" tile or avatar for a thread (lock notification, widgets) */
static void thread_lead(lv_obj_t *parent, const lz_thread_rt *t, lv_coord_t size)
{
    if(t->is_channel) {
        lv_obj_t *cell = lq_tile(parent, size, "", LQ_TILE_TEAL, NULL, false, 0, false);
        lv_obj_t *hash = lq_label(lv_obj_get_child(cell, 0), "#", LQ_F_TITLE, LQ_INK_PRIMARY);
        lv_obj_set_style_text_color(hash, lv_color_white(), 0);
        lv_obj_center(hash);
    } else {
        char tag[3] = { t->name[0] ? t->name[0] : '?', t->name[1] && t->name[1] != ' ' ? t->name[1] : 0, 0 };
        lq_avatar(parent, tag, t->net == LZ_NET_MC ? LQ_NET_MC : LQ_NET_MT, size);
    }
}

void lz_scr_lock(lv_obj_t *root)
{
    lq_paint_root(root, LQ_WP_HOME);

    /* Full-screen "tap to unlock" layer as the BOTTOM child (a fresh object
     * each rebuild). Everything below is drawn on top of it, so the
     * notification card captures its own taps while a tap anywhere else
     * falls through to unlock. */
    lv_obj_t *unlock_layer = lz_box(root);
    lv_obj_set_size(unlock_layer, LZ_W, LZ_H);
    lv_obj_set_pos(unlock_layer, 0, 0);
    lz_on_click(unlock_layer, lock_tap);

    lq_status_row(root);

    /* big clock + date (real time once synced, otherwise --:--) */
    char clk[12]; lz_fmt_now(clk, sizeof clk);
    char *sp = strchr(clk, ' ');
    if(sp) *sp = 0;                                  /* "10:23 AM" -> "10:23" */
    lv_obj_t *clock = lq_label(root, clk, LQ_F_CLOCK, LQ_INK_PRIMARY);
    lv_obj_align(clock, LV_ALIGN_TOP_MID, 0, 40);
    char dbuf[28]; lz_fmt_date(dbuf, sizeof dbuf);
    lv_obj_t *date = lq_label(root, dbuf, LQ_F_BODY, LQ_INK_PRIMARY);
    lv_obj_set_style_text_opa(date, 220, 0);
    lv_obj_align(date, LV_ALIGN_TOP_MID, 0, 100);

    /* newest unread as a glass notification; tap opens it (clears unread) */
    g_notif_t = lz_svc_top_unread();
    if(g_notif_t) {
        int more = lz_svc_unread_count() - 1;
        /* stacked cards peeking out underneath when more are waiting */
        for(int i = (more > 1 ? 2 : more); i >= 1; i--) {
            lv_obj_t *peek = lq_glass(root, LQ_GLASS_DARK, LQ_R_CARD);
            lv_obj_set_size(peek, 234 - 12 * i, 36);
            lv_obj_align(peek, LV_ALIGN_TOP_MID, 0, 127 + 6 * i);
        }
        lv_obj_t *card = lq_glass(root, LQ_GLASS_DARK, LQ_R_CARD);
        lv_obj_set_size(card, 234, 36);
        lv_obj_align(card, LV_ALIGN_TOP_MID, 0, 127);
        lv_obj_set_style_pad_hor(card, 9, 0);
        lv_obj_set_flex_flow(card, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(card, 8, 0);
        thread_lead(card, g_notif_t, 22);
        lv_obj_t *col = lz_box(card);
        lv_obj_set_height(col, LV_SIZE_CONTENT);
        lv_obj_set_flex_grow(col, 1);
        lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
        lv_obj_t *top = lz_box(col);
        lv_obj_set_size(top, lv_pct(100), LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(top, LV_FLEX_FLOW_ROW);
        lv_obj_t *nm = lq_label(top, g_notif_t->name, LQ_F_HEAD, LQ_INK_PRIMARY);
        lv_obj_set_flex_grow(nm, 1);
        lv_label_set_long_mode(nm, LV_LABEL_LONG_DOT);
        if(g_notif_t->unread > 1) {
            char cnt[12]; snprintf(cnt, sizeof cnt, "%d", g_notif_t->unread);
            lq_label(top, cnt, LQ_F_META, LQ_INK_MESH);
        } else {
            lq_label(top, "now", LQ_F_META, LQ_INK_MUTED);
        }
        lv_obj_t *snip = lq_label(col, g_notif_t->last_text, LQ_F_BODY, LQ_INK_PRIMARY);
        lv_obj_set_width(snip, lv_pct(100));
        lv_label_set_long_mode(snip, LV_LABEL_LONG_DOT);
        lv_obj_set_height(snip, lv_font_get_line_height(LQ_F_BODY));   /* one line */
        lz_on_click(card, notif_tap);

        if(more > 0) {
            char mb[20]; snprintf(mb, sizeof mb, "+%d more", more);
            lv_obj_t *ml = lq_label(root, mb, LQ_F_META, LQ_INK_MUTED);
            lv_obj_align(ml, LV_ALIGN_TOP_MID, 0, 185);
        }
    }

    /* unlock hint capsule: trackball dot + text */
    lv_obj_t *pill = lq_glass(root, LQ_GLASS_DARKER, LQ_R_CAPSULE);
    lv_obj_set_size(pill, LV_SIZE_CONTENT, 19);
    lv_obj_set_style_pad_hor(pill, 9, 0);
    lv_obj_set_flex_flow(pill, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(pill, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(pill, 6, 0);
    lv_obj_t *ball = lq_keycap(pill, "");
    lv_obj_t *dot = lz_box(ball);
    lv_obj_set_size(dot, 4, 4);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(dot, lq_ink(LQ_INK_PRIMARY), 0);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
    lv_obj_center(dot);
    lq_label(pill, "Roll or press any key to unlock", LQ_F_META, LQ_INK_PRIMARY);
    lv_obj_align(pill, LV_ALIGN_BOTTOM_MID, 0, -8);

    lz_nav_set(1, 1, NULL);  /* Enter unlocks (handled in engine) */
}

/* ===== Home =====
 * Page 1: two widgets, one row of 4 app tiles, dock. Page 2+: search pill,
 * up to 2 rows of 4 tiles, dock. The dock (Messages, Meshtastic, Contacts,
 * Settings) is fixed and shown on every page. Focus indices: grid cells
 * 0..n-1, then the dock starting at the next multiple of 4 (empty grid slots
 * in between are skipped), so up/down moves straight between grid and dock. */

#define HOME_COLS       4
#define HOME_P1_CELLS   4
#define HOME_PN_CELLS   8
#define HOME_LOCAL_MAX  LZ_MAX_LOCAL_APPS
#define HOME_ITEMS_MAX  (8 + HOME_LOCAL_MAX + 1)

static const char *const DOCK_IDS[4] = { "messages", "meshtastic", "contacts", "settings" };

/* a grid item: built-in app, local (SD) app, or the "Get apps" tile */
typedef struct { int builtin; int local; } home_item_t;   /* -1 = unused; both -1 = Get apps */

static home_item_t g_items[HOME_ITEMS_MAX];
static int g_item_n;
static int g_page_n;
static int g_grid_n;          /* grid cells on the current page */
static int g_dock_start;      /* focus index of the first dock tile */
static lv_obj_t *g_cells[HOME_PN_CELLS + 4];   /* tile per focus index, NULL = padding */

static bool app_visible(const char *id)
{
    return strcmp(id, "terminal") != 0 || S.settings.developer;
}

/* apps not usable in this beta are grayed out and inert */
static bool app_enabled(const char *id)
{
    if(strcmp(id, "meshcore") == 0) return LZ_MESHCORE_ENABLED;
    return true;
}

static bool in_dock(const char *id)
{
    for(int i = 0; i < 4; i++) if(strcmp(id, DOCK_IDS[i]) == 0) return true;
    return false;
}

static int builtin_by_id(const char *id)
{
    for(int i = 0; i < 8; i++) if(strcmp(LZ_APPS[i].id, id) == 0) return i;
    return -1;
}

static int page_first(int page) { return page == 0 ? 0 : HOME_P1_CELLS + (page - 1) * HOME_PN_CELLS; }
static int page_cap(int page)   { return page == 0 ? HOME_P1_CELLS : HOME_PN_CELLS; }

static int page_cells(int page)
{
    int n = g_item_n - page_first(page);
    if(n < 0) n = 0;
    if(n > page_cap(page)) n = page_cap(page);
    return n;
}

static void home_prepare(lz_local_app_t *local, int local_cap, int *local_n)
{
    g_item_n = 0;
    for(int i = 0; i < 8; i++) {
        if(!app_visible(LZ_APPS[i].id) || in_dock(LZ_APPS[i].id)) continue;
        g_items[g_item_n++] = (home_item_t){ i, -1 };
    }
    *local_n = local_cap > 0 ? lz_svc_scan_apps(local, local_cap) : 0;
    for(int i = 0; i < *local_n && g_item_n < HOME_ITEMS_MAX - 1; i++)
        g_items[g_item_n++] = (home_item_t){ -1, i };
    g_items[g_item_n++] = (home_item_t){ -1, -1 };          /* Get apps */

    g_page_n = (g_item_n <= HOME_P1_CELLS) ? 1
             : 1 + (g_item_n - HOME_P1_CELLS + HOME_PN_CELLS - 1) / HOME_PN_CELLS;
    if(S.home_page < 0) S.home_page = 0;
    if(S.home_page >= g_page_n) S.home_page = g_page_n - 1;
    g_grid_n = page_cells(S.home_page);
    g_dock_start = ((g_grid_n + HOME_COLS - 1) / HOME_COLS) * HOME_COLS;
}

static lz_view_t app_view(const char *id)
{
    if(strcmp(id, "messages") == 0) return LZ_V_MESSAGES;
    if(strcmp(id, "meshtastic") == 0) return LZ_V_MESHTASTIC;
    if(strcmp(id, "meshcore") == 0) return LZ_V_MESHCORE;
    if(strcmp(id, "contacts") == 0) return LZ_V_CONTACTS;
    if(strcmp(id, "appstore") == 0) return LZ_V_APPSTORE;
    if(strcmp(id, "terminal") == 0) return LZ_V_TERMINAL;
    if(strcmp(id, "files") == 0) return LZ_V_FILES;
    return LZ_V_SETTINGS;
}

static void home_activate(int idx)
{
    if(idx >= g_dock_start) {
        lz_go(app_view(DOCK_IDS[idx - g_dock_start]));
        return;
    }
    if(idx >= g_grid_n) return;
    home_item_t it = g_items[page_first(S.home_page) + idx];
    if(it.local >= 0) {
        lz_local_app_t *local = lz_app_lists()->apps;
        int n = lz_svc_scan_apps(local, HOME_LOCAL_MAX);
        if(it.local < n) lz_open_local_app(&local[it.local]);
    } else if(it.builtin >= 0) {
        if(app_enabled(LZ_APPS[it.builtin].id)) lz_go(app_view(LZ_APPS[it.builtin].id));
    } else {
        lz_go(LZ_V_APPSTORE);                                /* Get apps */
    }
}

static bool home_disabled(int idx)
{
    if(idx >= g_dock_start) return false;
    if(idx >= g_grid_n) return true;                         /* padding slot */
    home_item_t it = g_items[page_first(S.home_page) + idx];
    return it.builtin >= 0 && !app_enabled(LZ_APPS[it.builtin].id);
}

/* left/right at the grid edges flips pages (dock keys never flip) */
bool lz_home_page_key(lz_key_t dir)
{
    if(g_page_n <= 1 || S.focus >= g_grid_n) return false;
    int row = S.focus / HOME_COLS;
    int col = S.focus % HOME_COLS;
    int np = S.home_page;
    if(dir == LZ_K_RIGHT && np + 1 < g_page_n && (col == HOME_COLS - 1 || S.focus == g_grid_n - 1)) np++;
    else if(dir == LZ_K_LEFT && np > 0 && col == 0) np--;
    else return false;
    int cells = page_cells(np);
    int nf = row * HOME_COLS + (np < S.home_page ? HOME_COLS - 1 : 0);
    if(nf >= cells) nf = cells > 0 ? cells - 1 : 0;
    S.home_page = np;
    S.focus = nf;
    lz_rebuild();
    return true;
}

/* move the ring between two tiles of the page on screen; a full rebuild here
 * costs a whole-screen redraw plus an SD scan per trackball step */
bool lz_home_move_focus(int from, int to)
{
    const int n = (int)(sizeof g_cells / sizeof g_cells[0]);
    if(from < 0 || to < 0 || from >= n || to >= n || !g_cells[from] || !g_cells[to]) return false;
    lq_tile_set_focus(g_cells[from], false);
    lq_tile_set_focus(g_cells[to], true);
    return true;
}

static void home_widgets(lv_obj_t *root)
{
    /* Meshtastic widget: nodes heard + best signal */
    lv_obj_t *w1 = lq_widget(root, 148, 62);
    lv_obj_set_pos(w1, 9, 30);
    lv_obj_set_style_pad_row(w1, 1, 0);
    lv_obj_set_style_pad_top(w1, 5, 0);
    lv_obj_set_style_pad_bottom(w1, 3, 0);
    lq_label(w1, "MESHTASTIC \xC2\xB7 LONGFAST", LQ_F_LABEL, LQ_INK_MESH_SOFT);
    const lz_node_rt *nodes;
    int nn = lz_svc_nodes(&nodes), heard = 0;
    const lz_node_rt *best = NULL;
    for(int i = 0; i < nn; i++) {
        if(nodes[i].net != LZ_NET_MT) continue;
        heard++;
        if(!isnan(nodes[i].snr) && (!best || nodes[i].snr > best->snr)) best = &nodes[i];
    }
    lv_obj_t *hero = lz_box(w1);
    lv_obj_set_size(hero, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(hero, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(hero, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    lv_obj_set_style_pad_column(hero, 4, 0);
    char nb[8]; snprintf(nb, sizeof nb, "%d", heard);
    lq_label(hero, nb, LQ_F_HERO, LQ_INK_PRIMARY);
    lv_obj_t *nl = lq_label(hero, heard == 1 ? "node nearby" : "nodes nearby", LQ_F_BODY, LQ_INK_PRIMARY);
    lv_obj_set_style_pad_bottom(nl, 3, 0);
    char sub[48];
    if(best) snprintf(sub, sizeof sub, "Best %+.0f SNR \xC2\xB7 %s", best->snr, best->name);
    else     snprintf(sub, sizeof sub, S.net_mt ? "Listening\xE2\x80\xA6" : "Meshtastic is off");
    lv_obj_t *sl = lq_label(w1, sub, LQ_F_META, LQ_INK_MUTED);
    lv_obj_set_width(sl, lv_pct(100));
    lv_label_set_long_mode(sl, LV_LABEL_LONG_DOT);

    /* newest unread conversation */
    lv_obj_t *w2 = lq_widget(root, 148, 62);
    lv_obj_set_pos(w2, 163, 30);
    lv_obj_set_style_pad_row(w2, 1, 0);
    lv_obj_set_style_pad_top(w2, 5, 0);
    lv_obj_set_style_pad_bottom(w2, 3, 0);
    if(lq_look() == LQ_LOOK_OUTDOOR) {          /* Outdoor: yellow highlight card */
        lv_obj_set_style_bg_color(w2, lv_color_hex(0xFFE27A), 0);
        lv_obj_set_style_bg_opa(w2, LV_OPA_COVER, 0);
    }
    lz_thread_rt *t = lz_svc_top_unread();
    char head[40];
    if(t) snprintf(head, sizeof head, "%s%s", t->is_channel ? "# " : "", t->name);
    else  snprintf(head, sizeof head, "MESSAGES");
    lv_obj_t *hl = lq_label(w2, head, LQ_F_LABEL, LQ_INK_MESH_SOFT);
    lv_obj_set_width(hl, lv_pct(100));
    lv_label_set_long_mode(hl, LV_LABEL_LONG_DOT);
    lv_obj_t *msg = lq_label(w2, t ? t->last_text : "No new messages", LQ_F_BODY,
                             t ? LQ_INK_PRIMARY : LQ_INK_MUTED);
    lv_obj_set_width(msg, lv_pct(100));
    lv_obj_set_height(msg, 2 * lv_font_get_line_height(LQ_F_BODY));   /* two lines max */
    lv_label_set_long_mode(msg, LV_LABEL_LONG_DOT);
    int more = lz_svc_unread_total() - (t ? t->unread : 0);
    if(more > 0) {
        char mb[24]; snprintf(mb, sizeof mb, "+%d more unread", more);
        lq_label(w2, mb, LQ_F_META, LQ_INK_MUTED);
    }
}

static void home_search_pill(lv_obj_t *root)
{
    lv_obj_t *p = lq_glass(root, LQ_GLASS_DARK, LQ_R_CAPSULE);
    lv_obj_set_size(p, 302, 22);
    lv_obj_set_pos(p, 9, 30);
    lv_obj_set_style_pad_hor(p, 9, 0);
    lv_obj_set_flex_flow(p, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(p, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(p, 6, 0);
    lq_icon(p, LQ_G_SEARCH, LQ_I_ROW, LQ_INK_MUTED);
    lv_obj_t *ph = lq_label(p, "Just start typing to search", LQ_F_BODY, LQ_INK_MUTED);
    lv_obj_set_flex_grow(ph, 1);
    lq_label(p, "apps \xC2\xB7 people \xC2\xB7 channels", LQ_F_META, LQ_INK_MUTED);
}

void lz_scr_home(lv_obj_t *root)
{
    lq_paint_root(root, LQ_WP_HOME);
    lq_status_row(root);
    lz_local_app_t *local = lz_app_lists()->apps;
    int local_n;
    home_prepare(local, HOME_LOCAL_MAX, &local_n);
    int count = g_dock_start + 4;
    if(S.focus >= count || home_disabled(S.focus)) S.focus = g_dock_start;

    memset(g_cells, 0, sizeof g_cells);

    bool p1 = (S.home_page == 0);
    if(p1) home_widgets(root);
    else   home_search_pill(root);

    /* grid: 4 columns, cell pitch 75, rows 55 apart */
    int first = page_first(S.home_page);
    int grid_y = p1 ? 99 : 59;
    for(int i = 0; i < g_grid_n; i++) {
        home_item_t it = g_items[first + i];
        const char *name, *glyph;
        lq_tile_color_t color;
        bool soon = false;
        if(it.builtin >= 0) {
            const lz_app_t *a = &LZ_APPS[it.builtin];
            name = a->name; glyph = a->icon; color = lq_tile_for_hue(a->hue);
            soon = !app_enabled(a->id);
        } else if(it.local >= 0) {
            const lz_local_app_t *la = &local[it.local];
            name = la->name; glyph = lz_app_icon_glyph(la->icon); color = lq_tile_for_hue(la->hue);
        } else {
            name = "Get apps"; glyph = LQ_G_ADD; color = LQ_TILE_GLASS;
        }
        lv_obj_t *cell = lq_tile(root, LQ_TILE_GRID, glyph, color, name, i == S.focus, 0, soon);
        lz_nav_track(cell, i);
        g_cells[i] = cell;
    }
    /* centered on their column: one layout for all of them, not one each */
    lv_obj_update_layout(root);
    for(int i = 0; i < g_grid_n; i++) {
        int cx = 9 + (i % HOME_COLS) * 75 + 75 / 2;
        lv_obj_set_pos(g_cells[i], cx - lv_obj_get_width(g_cells[i]) / 2, grid_y + (i / HOME_COLS) * 55);
    }

    if(g_page_n > 1) {
        const int dot = 4, wide = 9, gap = 4;
        int total_w = (g_page_n - 1) * (dot + gap) + wide;
        int x = (LZ_W - total_w) / 2;
        for(int p = 0; p < g_page_n; p++) {
            bool on = (p == S.home_page);
            lv_obj_t *d = lz_box(root);
            lv_obj_set_size(d, on ? wide : dot, dot);
            lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(d, lq_ink(LQ_INK_PRIMARY), 0);
            lv_obj_set_style_bg_opa(d, on ? LV_OPA_COVER : 110, 0);
            lv_obj_set_pos(d, x, 164);
            x += (on ? wide : dot) + gap;
        }
    }

    lv_obj_t *dock = lq_dock(root);
    int unread = lz_svc_unread_total();
    for(int i = 0; i < 4; i++) {
        const lz_app_t *a = &LZ_APPS[builtin_by_id(DOCK_IDS[i])];
        lv_obj_t *cell = lq_tile(dock, LQ_TILE_DOCK, a->icon, lq_tile_for_hue(a->hue), a->name,
                                 S.focus == g_dock_start + i, i == 0 ? unread : 0, false);
        lz_nav_track(cell, g_dock_start + i);
        g_cells[g_dock_start + i] = cell;
    }

    lz_nav_set(HOME_COLS, count, home_activate);
    lz_nav_set_skip(home_disabled);
}
