/* App Store (install flow), Contacts directory, Contact detail,
 * Terminal, Files */
#include "../ui.h"
#include "../vlist.h"
#include "../lq/lq.h"
#include "../../services/app_permissions.h"
#include "../../services/debug_trace.h"
#include "../../services/cold_mem.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static void fmt_location(const lz_node_rt *n, char *out, size_t cap)
{
    if(n && (n->pos_flags & LZ_NODE_POS_VALID)) {
        snprintf(out, cap, "%.4f, %.4f",
                 (double)n->lat_i / 10000000.0,
                 (double)n->lon_i / 10000000.0);
    } else {
        snprintf(out, cap, "-");
    }
}

static void fmt_altitude(const lz_node_rt *n, char *out, size_t cap)
{
    if(n && (n->pos_flags & LZ_NODE_POS_ALT)) snprintf(out, cap, "%ld m", (long)n->alt_m);
    else snprintf(out, cap, "-");
}

static void fmt_telemetry(const lz_node_rt *n, char *out, size_t cap)
{
    if(!n || !n->telem_flags) { snprintf(out, cap, "-"); return; }
    if((n->telem_flags & LZ_NODE_TEL_TEMP) && (n->telem_flags & LZ_NODE_TEL_HUM)) {
        snprintf(out, cap, "%.1fC %.0f%%",
                 (double)n->temp_c10 / 10.0,
                 (double)n->humidity10 / 10.0);
    } else if(n->telem_flags & LZ_NODE_TEL_TEMP) {
        snprintf(out, cap, "%.1fC", (double)n->temp_c10 / 10.0);
    } else if(n->telem_flags & LZ_NODE_TEL_VOLT) {
        snprintf(out, cap, "%.2fV", (double)n->voltage_mv / 1000.0);
    } else if(n->telem_flags & LZ_NODE_TEL_PRESS) {
        snprintf(out, cap, "%.0fhPa", (double)n->pressure10 / 10.0);
    } else {
        snprintf(out, cap, "updated");
    }
}

/* ===== App Store ===== */

#define STORE_LOCAL_MAX LZ_MAX_LOCAL_APPS   /* match Home; was 4 — hid local apps 5..12 */
#define STORE_ISSUE_MAX LZ_MAX_LOCAL_APP_ISSUES

lz_app_lists_t *lz_app_lists(void)
{
    static lz_app_lists_t *l;
    if(!l) l = calloc(1, sizeof *l);     /* over 4 KB: lands in PSRAM on the T-Deck */
    LV_ASSERT_MALLOC(l);
    return l;
}

static int store_local_n;
static int store_issue_n;
static char local_app_note_id[24];
static char local_app_note[64];

static void local_app_note_clear(void)
{
    local_app_note_id[0] = 0;
    local_app_note[0] = 0;
}

static void local_app_note_set(const lz_local_app_t *app, const char *note)
{
    if(!app || !app->id[0] || !note || !note[0]) { local_app_note_clear(); return; }
    snprintf(local_app_note_id, sizeof local_app_note_id, "%s", app->id);
    snprintf(local_app_note, sizeof local_app_note, "%s", note);
}

static const char *local_app_note_for(const lz_local_app_t *app)
{
    if(!app || strcmp(local_app_note_id, app->id) != 0) return NULL;
    return local_app_note[0] ? local_app_note : NULL;
}

static int app_version_part(const char **p)
{
    int v = 0;
    while(**p >= '0' && **p <= '9') {
        if(v < 1000) v = v * 10 + (**p - '0');
        (*p)++;
    }
    if(**p == '.') (*p)++;
    return v;
}

static int app_version_cmp(const char *a, const char *b)
{
    if(!a) a = "";
    if(!b) b = "";
    const char *pa = a, *pb = b;
    for(int i = 0; i < 3; i++) {
        int av = app_version_part(&pa);
        int bv = app_version_part(&pb);
        if(av != bv) return av > bv ? 1 : -1;
    }
    return 0;
}

static bool catalog_matches_local(const lz_store_app_t *cat, const lz_local_app_t *app)
{
    if(!cat || !app || !cat->id || !app->id[0]) return false;
    char local_id[24];
    size_t n = 0;
    while(app->id[n] && app->id[n] != '.' && n + 1 < sizeof local_id) {
        local_id[n] = app->id[n];
        n++;
    }
    local_id[n] = 0;
    return local_id[0] && strcmp(cat->id, local_id) == 0;
}

static const lz_store_app_t *local_app_update_for(const lz_local_app_t *app)
{
    for(int i = 0; i < 8; i++) {
        if(catalog_matches_local(&LZ_STORE[i], app) &&
           app_version_cmp(LZ_STORE[i].version, app->version) > 0)
            return &LZ_STORE[i];
    }
    return NULL;
}

static void store_timer_cb(lv_timer_t *tm)
{
    int idx = (int)(intptr_t)tm->user_data;
    LZ_STORE[idx].state = LZ_ST_OPEN;
    if(S.view == LZ_V_APPSTORE) lz_rebuild();
}

static void store_activate(int idx)
{
    if(idx < 0) return;
    bool show_catalog = S.settings.app_source != LZ_APP_SOURCE_LOCAL_ONLY;
    if(idx < store_local_n) {
        lz_local_app_t *local = lz_app_lists()->apps;
        int n = lz_svc_scan_apps(local, STORE_LOCAL_MAX);
        if(idx < n) {
            S.local_app_sel = local[idx];
            local_app_note_clear();
            lz_go(LZ_V_LOCALAPP);
        }
        return;
    }
    idx -= store_local_n;
    if(!show_catalog) return;
    if(idx >= 8) return;
    if(LZ_STORE[idx].state == LZ_ST_OPEN || LZ_STORE[idx].state == LZ_ST_INSTALLING) return;
    LZ_STORE[idx].state = LZ_ST_INSTALLING;
    lv_timer_t *tm = lv_timer_create(store_timer_cb, 1100, (void *)(intptr_t)idx);
    lv_timer_set_repeat_count(tm, 1);
    lz_rebuild();
}

void lz_scr_appstore(lv_obj_t *root)
{
    lz_local_app_t *local = lz_app_lists()->apps;
    store_local_n = lz_svc_scan_apps(local, STORE_LOCAL_MAX);
    lz_local_app_issue_t *issues = lz_app_lists()->issues;
    store_issue_n = S.settings.developer ? lz_svc_scan_app_issues(issues, STORE_ISSUE_MAX) : 0;

    lv_obj_set_flex_flow(root, LV_FLEX_FLOW_COLUMN);
    lv_obj_t *bar = lz_navbar(root, "App Store", NULL);
    lv_obj_t *srch = lz_icon(bar, LZ_I_SEARCH, &lz_icons_14, LZ_TEXT_DIMLBL);
    lv_obj_align(srch, LV_ALIGN_RIGHT_MID, -9, 0);

    lv_obj_t *body = lz_vflex(root);
    lv_obj_set_style_pad_top(body, 8, 0);
    lv_obj_set_style_pad_hor(body, 8, 0);
    lv_obj_set_style_pad_bottom(body, 10, 0);
    lv_obj_set_style_pad_row(body, 3, 0);
    lz_nav_set_scroll(body);

    bool show_catalog = S.settings.app_source != LZ_APP_SOURCE_LOCAL_ONLY;
    char source_line[48];
    snprintf(source_line, sizeof source_line, "Source: %s", lz_app_source_label(S.settings.app_source));
    lv_obj_t *src = lz_text(body, source_line, LZ_F_SMALL, LZ_TEXT_META);
    lv_obj_set_style_pad_left(src, 4, 0);
    lv_obj_set_style_pad_bottom(src, 3, 0);

    if(show_catalog) {
        /* featured card (flattened to solid fill per rendering constraints) */
        lv_obj_t *feat = lz_box(body);
        lv_obj_set_width(feat, lv_pct(100));
        lv_obj_set_height(feat, LV_SIZE_CONTENT);
        lv_obj_set_style_radius(feat, 13, 0);
        lv_obj_set_style_bg_color(feat, LZ_FEATURED, 0);
        lv_obj_set_style_bg_opa(feat, LV_OPA_COVER, 0);
        lv_obj_set_style_pad_all(feat, 11, 0);
        lv_obj_set_flex_flow(feat, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(feat, 7, 0);
        lz_text(feat, "FEATURED", LZ_F_SMALL, lv_color_hex(0xC9CBE8));
        lv_obj_t *frow = lz_box(feat);
        lv_obj_set_width(frow, lv_pct(100));
        lv_obj_set_height(frow, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(frow, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(frow, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(frow, 10, 0);
        lv_obj_t *ftile = lz_box(frow);
        lv_obj_set_size(ftile, 42, 42);
        lv_obj_set_style_radius(ftile, 11, 0);
        lv_obj_set_style_bg_color(ftile, lz_tile_color(150), 0);
        lv_obj_set_style_bg_opa(ftile, LV_OPA_COVER, 0);
        lv_obj_t *fic = lz_icon(ftile, LZ_I_MAP, LQ_I_TILE, lv_color_white());
        lv_obj_center(fic);
        lv_obj_t *fcol = lz_box(frow);
        lv_obj_set_flex_grow(fcol, 1);
        lv_obj_set_height(fcol, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(fcol, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(fcol, 1, 0);
        lz_text(fcol, "Node Mapper", LZ_F_HEAD, lv_color_white());
        lv_obj_t *fd = lz_text(fcol, "Live mesh topology & GPS positions on an offline map",
                               LZ_F_SMALL, lv_color_hex(0xCFD0E4));
        lv_label_set_long_mode(fd, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(fd, lv_pct(100));
    }

    if(store_local_n > 0) {
        lv_obj_t *lh = lz_text(body, "Installed locally", LZ_F_BODY, lv_color_hex(0xCFD4DA));
        lv_obj_set_style_pad_top(lh, 3, 0);
        lv_obj_set_style_pad_bottom(lh, 3, 0);

        for(int i = 0; i < store_local_n; i++) {
            lz_local_app_t *a = &local[i];
            const lz_store_app_t *update = local_app_update_for(a);
            lv_obj_t *row = lz_row(body, i == S.focus);
            lv_obj_set_style_radius(row, 11, 0);

            lv_obj_t *tile = lz_box(row);
            lv_obj_set_size(tile, 36, 36);
            lv_obj_set_style_radius(tile, 10, 0);
            lv_obj_set_style_bg_color(tile, lz_tile_color(a->hue), 0);
            lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
            lv_obj_t *ic = lz_icon(tile, lz_app_icon_glyph(a->icon), &lz_icons_18, lv_color_white());
            lv_obj_center(ic);

            lv_obj_t *cl = lz_box(row);
            lv_obj_set_flex_grow(cl, 1);
            lv_obj_set_height(cl, LV_SIZE_CONTENT);
            lv_obj_set_flex_flow(cl, LV_FLEX_FLOW_COLUMN);
            lv_obj_set_style_pad_row(cl, 1, 0);
            lv_obj_t *nm = lz_text(cl, a->name, LZ_F_BODY, LZ_TEXT);
            lv_obj_set_width(nm, 156);
            lv_label_set_long_mode(nm, LV_LABEL_LONG_DOT);
            lv_obj_t *meta = lz_box(cl);
            lv_obj_set_size(meta, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
            lv_obj_set_flex_flow(meta, LV_FLEX_FLOW_ROW);
            lv_obj_set_flex_align(meta, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
            lv_obj_set_style_pad_column(meta, 4, 0);
            lz_icon(meta, LZ_I_FOLDER, LQ_I_SMALL, LZ_TEXT_3);
            char cs[56];
            if(update) snprintf(cs, sizeof cs, "v%s -> %s - %s", a->version, update->version, a->author);
            else snprintf(cs, sizeof cs, "v%s - %s", a->version, a->author);
            lz_text(meta, cs, LZ_F_SMALL, LZ_TEXT_3);

            lv_obj_t *btn = lz_box(row);
            lv_obj_set_size(btn, LV_SIZE_CONTENT, 21);
            lv_obj_set_style_min_width(btn, update ? 66 : 52, 0);
            lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(btn, update ? LZ_STORE_BTN : lv_color_hex(0x222A33), 0);
            lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
            if(!update) {
                lv_obj_set_style_border_width(btn, 1, 0);
                lv_obj_set_style_border_color(btn, lv_color_hex(0x3A414B), 0);
            }
            lv_obj_set_style_pad_hor(btn, 11, 0);
            lv_obj_t *bl = lz_text(btn, update ? "UPDATE" : "INFO", LZ_F_SMALL,
                                   update ? LZ_ON_MINT : lv_color_hex(0xCFD4DA));
            lv_obj_center(bl);
            lz_nav_track_lens(row, i, LQ_R_ROW);
        }
    }

    if(store_issue_n > 0) {
        lv_obj_t *ih = lz_text(body, "Rejected local apps", LZ_F_BODY, lv_color_hex(0xE9B05F));
        lv_obj_set_style_pad_top(ih, 3, 0);
        lv_obj_set_style_pad_bottom(ih, 3, 0);

        for(int i = 0; i < store_issue_n; i++) {
            lz_local_app_issue_t *it = &issues[i];
            lv_obj_t *row = lz_row(body, false);
            lv_obj_set_style_radius(row, 11, 0);
            lv_obj_set_style_border_color(row, lv_color_hex(0x4B3320), 0);

            lv_obj_t *tile = lz_box(row);
            lv_obj_set_size(tile, 36, 36);
            lv_obj_set_style_radius(tile, 10, 0);
            lv_obj_set_style_bg_color(tile, lv_color_hex(0x4B3320), 0);
            lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
            lv_obj_t *bang = lz_text(tile, "!", LZ_F_BODY, lv_color_hex(0xE9B05F));
            lv_obj_center(bang);

            lv_obj_t *cl = lz_box(row);
            lv_obj_set_flex_grow(cl, 1);
            lv_obj_set_height(cl, LV_SIZE_CONTENT);
            lv_obj_set_flex_flow(cl, LV_FLEX_FLOW_COLUMN);
            lv_obj_set_style_pad_row(cl, 1, 0);
            lv_obj_t *pkg = lz_text(cl, it->package, LZ_F_BODY, LZ_TEXT);
            lv_obj_set_width(pkg, 190);
            lv_label_set_long_mode(pkg, LV_LABEL_LONG_DOT);
            lv_obj_t *why = lz_text(cl, it->reason, LZ_F_SMALL, lv_color_hex(0xC98E54));
            lv_obj_set_width(why, 190);
            lv_label_set_long_mode(why, LV_LABEL_LONG_DOT);
        }
    }

    if(show_catalog) {
        lv_obj_t *hd = lz_text(body, store_local_n > 0 ? "Catalog examples" : "Apps & utilities",
                               LZ_F_BODY, lv_color_hex(0xCFD4DA));
        lv_obj_set_style_pad_bottom(hd, 3, 0);

        for(int i = 0; i < 8; i++) {
            int nav_idx = store_local_n + i;
            lz_store_app_t *a = &LZ_STORE[i];
            lv_obj_t *row = lz_row(body, nav_idx == S.focus);
            lv_obj_set_style_radius(row, 11, 0);

            lv_obj_t *tile = lz_box(row);
            lv_obj_set_size(tile, 36, 36);
            lv_obj_set_style_radius(tile, 10, 0);
            lv_obj_set_style_bg_color(tile, lz_tile_color(a->hue), 0);
            lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
            lv_obj_t *ic = lz_icon(tile, a->icon, &lz_icons_18, lv_color_white());
            lv_obj_center(ic);

            lv_obj_t *cl = lz_box(row);
            lv_obj_set_flex_grow(cl, 1);
            lv_obj_set_height(cl, LV_SIZE_CONTENT);
            lv_obj_set_flex_flow(cl, LV_FLEX_FLOW_COLUMN);
            lv_obj_set_style_pad_row(cl, 1, 0);
            lz_text(cl, a->name, LZ_F_BODY, LZ_TEXT);
            lv_obj_t *meta = lz_box(cl);
            lv_obj_set_size(meta, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
            lv_obj_set_flex_flow(meta, LV_FLEX_FLOW_ROW);
            lv_obj_set_flex_align(meta, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
            lv_obj_set_style_pad_column(meta, 4, 0);
            lz_icon(meta, LZ_I_STAR, &lz_icons_14, LZ_SNR_MID);
            lz_text(meta, a->rating, LZ_F_SMALL, LZ_TEXT_VALUE);
            char cs[44]; snprintf(cs, sizeof cs, "- v%s - %s - %s", a->version, a->cat, a->size);
            lz_text(meta, cs, LZ_F_SMALL, LZ_TEXT_3);

            const char *lbl = a->state == LZ_ST_INSTALLING ? "..."
                            : a->state == LZ_ST_OPEN       ? "OPEN"
                            : a->state == LZ_ST_UPDATE     ? "UPDATE" : "GET";
            bool open = a->state == LZ_ST_OPEN;
            lv_obj_t *btn = lz_box(row);
            lv_obj_set_size(btn, LV_SIZE_CONTENT, 21);
            lv_obj_set_style_min_width(btn, 52, 0);
            lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(btn, open ? lv_color_hex(0x222A33) : LZ_STORE_BTN, 0);
            lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
            if(open) {
                lv_obj_set_style_border_width(btn, 1, 0);
                lv_obj_set_style_border_color(btn, lv_color_hex(0x3A414B), 0);
            }
            lv_obj_set_style_pad_hor(btn, 11, 0);
            lv_obj_t *bl = lz_text(btn, lbl, LZ_F_SMALL,
                                   open ? lv_color_hex(0xCFD4DA) : LZ_ON_MINT);
            lv_obj_center(bl);
            lz_nav_track_lens(row, nav_idx, LQ_R_ROW);
        }
    }
    lz_nav_set(1, store_local_n + (show_catalog ? 8 : 0), store_activate);
}

static void app_data_quota_label(uint32_t used, uint32_t quota, char *out, size_t cap)
{
    if(!out || cap == 0) return;
    uint32_t uk = (used + 1023u) / 1024u;
    uint32_t qk = quota ? (quota + 1023u) / 1024u : 0;
    if(quota && used > quota)
        snprintf(out, cap, "over quota: %lu / %lu KB", (unsigned long)uk, (unsigned long)qk);
    else if(quota)
        snprintf(out, cap, "data/ %lu / %lu KB", (unsigned long)uk, (unsigned long)qk);
    else
        snprintf(out, cap, "data/ ready");
}

void lz_start_local_app(void)
{
    bool ok = lz_svc_start_local_app(&S.local_app_sel, &S.local_app_run);
    lz_dbg_log(ok ? LZ_DBG_UI : LZ_DBG_ERR, NULL,
               ok ? "app start %s" : "app failed %.40s",
               ok ? S.local_app_sel.id : S.local_app_run.error);
    lz_go(LZ_V_LOCALAPP_RUN);
}

void lz_stop_local_app(void)
{
    if(S.local_app_run.title[0])
        lz_dbg_log(LZ_DBG_UI, NULL, "app stop %s", S.local_app_run.title);
    lz_svc_stop_local_app(&S.local_app_run);
}

void lz_open_local_app(const lz_local_app_t *app)
{
    if(!app) return;
    lz_dbg_log(LZ_DBG_UI, NULL, "app open %s", app->id);
    S.local_app_sel = *app;
    local_app_note_clear();
    lz_start_local_app();
}

static bool g_usage_stale;   /* the open app's data changed: measure it again */

static void local_app_detail_activate(int idx)
{
    lz_local_app_t *a = &S.local_app_sel;
    bool can_clear = a->permissions & LZ_APP_PERM_STORAGE;
    int clear_idx = can_clear ? 1 : -1;
    int keep_idx = can_clear ? 2 : -1;
    int delete_idx = can_clear ? 3 : 1;
    if(idx == 0) {
        lz_start_local_app();
    } else if(idx == clear_idx) {
        char err[48];
        g_usage_stale = true;
        if(lz_svc_clear_app_data(a, err, sizeof err))
            local_app_note_set(a, "Local app data cleared");
        else {
            char note[64];
            snprintf(note, sizeof note, "Clear failed: %s", err[0] ? err : "unknown");
            local_app_note_set(a, note);
        }
        lz_rebuild();
    } else if(idx == keep_idx || idx == delete_idx) {
        bool keep_data = idx == keep_idx;
        g_usage_stale = true;
        char err[48];
        if(lz_svc_uninstall_local_app(a, keep_data, err, sizeof err)) {
            local_app_note_clear();
            memset(&S.local_app_sel, 0, sizeof S.local_app_sel);
            lz_go(LZ_V_APPSTORE);
        } else {
            char note[64];
            snprintf(note, sizeof note, "Remove failed: %s", err[0] ? err : "unknown");
            local_app_note_set(a, note);
            lz_rebuild();
        }
    }
}

static void local_app_action_row(lv_obj_t *body, int idx, const char *title,
                                 const char *subtitle, const char *icon,
                                 lv_color_t icon_color)
{
    lv_obj_t *row = lz_row(body, S.focus == idx);
    lv_obj_set_style_radius(row, 11, 0);
    lz_icon(row, icon, &lz_icons_18, icon_color);
    lv_obj_t *cl = lz_box(row);
    lv_obj_set_flex_grow(cl, 1);
    lv_obj_set_height(cl, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(cl, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(cl, 1, 0);
    lz_text(cl, title, LZ_F_BODY, LZ_TEXT);
    lz_text(cl, subtitle, LZ_F_SMALL, LZ_TEXT_META);
    lz_nav_track_lens(row, idx, LQ_R_ROW);
}

void lz_scr_local_app(lv_obj_t *root)
{
    lz_local_app_t *a = &S.local_app_sel;
    if(!a->id[0]) { lz_back(); return; }

    lv_obj_set_flex_flow(root, LV_FLEX_FLOW_COLUMN);
    lz_navbar(root, NULL, "Back");

    lv_obj_t *body = lz_vflex(root);
    lv_obj_set_style_pad_top(body, 10, 0);
    lv_obj_set_style_pad_hor(body, 12, 0);
    lv_obj_set_style_pad_bottom(body, 10, 0);
    lv_obj_set_style_pad_row(body, 8, 0);
    lv_obj_set_flex_align(body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START);
    lz_nav_set_scroll(body);

    lv_obj_t *tile = lz_box(body);
    lv_obj_set_size(tile, 54, 54);
    lv_obj_set_style_radius(tile, 13, 0);
    lv_obj_set_style_bg_color(tile, lz_tile_color(a->hue), 0);
    lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
    lv_obj_t *ic = lz_icon(tile, lz_app_icon_glyph(a->icon), &lz_icons_18, lv_color_white());
    lv_obj_center(ic);

    lv_obj_t *name = lz_text(body, a->name, LZ_F_TITLE, LZ_TEXT);
    lv_obj_set_width(name, lv_pct(100));
    lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(name, LV_TEXT_ALIGN_CENTER, 0);

    char sub[56];
    snprintf(sub, sizeof sub, "v%s - %s", a->version, a->author);
    lv_obj_t *sv = lz_text(body, sub, LZ_F_SMALL, LZ_TEXT_META);
    lv_obj_set_width(sv, lv_pct(100));
    lv_label_set_long_mode(sv, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(sv, LV_TEXT_ALIGN_CENTER, 0);

    if(a->summary[0]) {
        lv_obj_t *sum = lz_text(body, a->summary, LZ_F_SMALL, lv_color_hex(0xCFD4DA));
        lv_obj_set_width(sum, lv_pct(100));
        lv_label_set_long_mode(sum, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(sum, LV_TEXT_ALIGN_CENTER, 0);
    }

    lv_obj_t *open = lz_box(body);
    lv_obj_set_size(open, LV_SIZE_CONTENT, 26);
    lv_obj_set_style_min_width(open, 92, 0);
    lv_obj_set_style_radius(open, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(open, LZ_STORE_BTN, 0);
    lv_obj_set_style_bg_opa(open, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(open, S.focus == 0 ? LZ_FOCUS_RING_W : 0, 0);
    lv_obj_set_style_border_color(open, LZ_FOCUS, 0);
    lv_obj_set_style_pad_hor(open, 16, 0);
    lv_obj_t *ol = lz_text(open, "OPEN", LZ_F_SMALL, LZ_ON_MINT);
    lv_obj_center(ol);
    lz_nav_track(open, 0);

    const char *note = local_app_note_for(a);
    int action_idx = 1;
    if(a->permissions & LZ_APP_PERM_STORAGE) {
        const char *clear_note = note && strncmp(note, "Clear", 5) == 0 ? note : NULL;
        bool note_fail = clear_note && strncmp(clear_note, "Clear failed", 12) == 0;
        local_app_action_row(body, action_idx++, "Clear local data",
                             clear_note ? clear_note : "remove files in this app's data folder",
                             LZ_I_FOLDER, note_fail ? lv_color_hex(0xE9B05F) : LZ_TEXT_META);
        local_app_action_row(body, action_idx++, "Remove app, keep data",
                             "save data for a future reinstall",
                             LZ_I_FOLDER, LZ_TEXT_META);
    }
    local_app_action_row(body, action_idx++, "Remove app and data",
                         "delete package and scoped data",
                         LZ_I_DESCRIPTION, lv_color_hex(0xE9B05F));

    if(note) {
        lv_color_t c = strstr(note, "failed") ? lv_color_hex(0xE9B05F) : LZ_STORE_BTN;
        lv_obj_t *nl = lz_text(body, note, LZ_F_SMALL, c);
        lv_obj_set_width(nl, lv_pct(100));
        lv_label_set_long_mode(nl, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_align(nl, LV_TEXT_ALIGN_CENTER, 0);
    }

    lv_obj_t *card = lz_card(body);
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);

    char api[28];
    char perms[104];
    char access[220];
    char storage[80];
    char status[48];
    char data_path[112];
    char data_err[48];
    snprintf(api, sizeof api, "SDK %s", a->api_version);
    lz_app_permissions_list(a->permissions, perms, sizeof perms);
    lz_app_permissions_summary(a->permissions, access, sizeof access);
    const lz_store_app_t *update = local_app_update_for(a);
    if(update) snprintf(status, sizeof status, "Update available: v%s", update->version);
    else snprintf(status, sizeof status, "Manifest ready");
    /* measuring walks the app's data folder on the card: once per visit, not
     * on every focus step (each one rebuilds this screen) */
    static char     known[80], known_path[sizeof a->path];
    static unsigned known_visit;
    if((a->permissions & LZ_APP_PERM_STORAGE) && !g_usage_stale &&
       known_visit == lz_nav_visit() && strcmp(known_path, a->path) == 0) {
        snprintf(storage, sizeof storage, "%s", known);
    } else if(a->permissions & LZ_APP_PERM_STORAGE) {
        if(lz_svc_prepare_app_data(a, data_path, sizeof data_path, data_err, sizeof data_err)) {
            uint32_t used = 0, quota = 0;
            if(lz_svc_app_data_usage(a, &used, &quota, data_err, sizeof data_err))
                app_data_quota_label(used, quota, storage, sizeof storage);
            else
                snprintf(storage, sizeof storage, "unavailable: %s", data_err[0] ? data_err : "unknown");
        } else {
            snprintf(storage, sizeof storage, "unavailable: %s", data_err[0] ? data_err : "unknown");
        }
        snprintf(known, sizeof known, "%s", storage);
        snprintf(known_path, sizeof known_path, "%s", a->path);
        known_visit = lz_nav_visit();
        g_usage_stale = false;
    } else {
        snprintf(storage, sizeof storage, "not requested");
    }

    const char *ks[8] = { "Status", "API", "Permissions", "Access", "Storage", "App ID", "Entry", "Folder" };
    const char *vs[8] = { status, api, perms, access, storage, a->id, a->entry, a->path };
    for(int i = 0; i < 8; i++) {
        lv_obj_t *r = lz_box(card);
        lv_obj_set_width(r, lv_pct(100));
        lv_obj_set_height(r, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(r, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_hor(r, 11, 0);
        lv_obj_set_style_pad_ver(r, 7, 0);
        if(i < 7) {
            lv_obj_set_style_border_side(r, LV_BORDER_SIDE_BOTTOM, 0);
            lv_obj_set_style_border_width(r, 1, 0);
            lv_obj_set_style_border_color(r, lv_color_hex(0x21262D), 0);
        }
        lz_text(r, ks[i], LZ_F_SMALL, lv_color_hex(0x8B939C));
        lv_obj_t *v = lz_text(r, vs[i], LZ_F_SMALL, LZ_TEXT_STRONG);
        lv_obj_set_width(v, lv_pct(100));
        lv_label_set_long_mode(v, strcmp(ks[i], "Access") == 0 ? LV_LABEL_LONG_WRAP : LV_LABEL_LONG_DOT);
    }

    lz_nav_set(1, action_idx, local_app_detail_activate);
}

static void local_app_run_activate(int idx)
{
    lz_local_app_session_t *r = &S.local_app_run;
    int actions = (!r->error[0]) ? r->action_count : 0;
    if(idx >= 0 && idx < actions) {
        if(lz_svc_local_app_action(r, idx)) lz_rebuild();
        return;
    }
    if(idx == actions) {
        lz_stop_local_app();
        lz_back();
    }
}

void lz_scr_local_app_run(lv_obj_t *root)
{
    lz_local_app_t *a = &S.local_app_sel;
    lz_local_app_session_t *r = &S.local_app_run;
    if(!a->id[0]) { lz_back(); return; }

    lv_obj_set_flex_flow(root, LV_FLEX_FLOW_COLUMN);
    lz_navbar(root, r->title[0] ? r->title : a->name, "Close");

    lv_obj_t *body = lz_vflex(root);
    lv_obj_set_style_pad_top(body, 10, 0);
    lv_obj_set_style_pad_hor(body, 12, 0);
    lv_obj_set_style_pad_bottom(body, 10, 0);
    lv_obj_set_style_pad_row(body, 8, 0);
    lz_nav_set_scroll(body);

    lv_obj_t *head = lz_box(body);
    lv_obj_set_width(head, lv_pct(100));
    lv_obj_set_height(head, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(head, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(head, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(head, 10, 0);

    lv_obj_t *tile = lz_box(head);
    lv_obj_set_size(tile, 42, 42);
    lv_obj_set_style_radius(tile, 11, 0);
    lv_obj_set_style_bg_color(tile, lz_tile_color(a->hue), 0);
    lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
    lv_obj_t *ic = lz_icon(tile, lz_app_icon_glyph(a->icon), &lz_icons_18, lv_color_white());
    lv_obj_center(ic);

    lv_obj_t *hcol = lz_box(head);
    lv_obj_set_flex_grow(hcol, 1);
    lv_obj_set_height(hcol, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(hcol, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(hcol, 2, 0);
    lv_obj_t *title = lz_text(hcol, r->title[0] ? r->title : a->name, LZ_F_HEAD, LZ_TEXT);
    lv_obj_set_width(title, 220);
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    lv_obj_t *status = lz_text(hcol, r->status[0] ? r->status : "Foreground sandbox",
                               LZ_F_SMALL, r->error[0] ? lv_color_hex(0xE9B05F) : LZ_TEXT_META);
    lv_obj_set_width(status, 220);
    lv_label_set_long_mode(status, LV_LABEL_LONG_DOT);

    lv_obj_t *card = lz_card(body);
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(card, 11, 0);
    lv_obj_set_style_pad_row(card, 7, 0);

    if(r->error[0]) {
        lz_text(card, "Launch blocked", LZ_F_BODY, lv_color_hex(0xE9B05F));
        lv_obj_t *err = lz_text(card, r->error, LZ_F_SMALL, LZ_TEXT);
        lv_obj_set_width(err, lv_pct(100));
        lv_label_set_long_mode(err, LV_LABEL_LONG_WRAP);
    } else {
        if(r->fault[0]) {
            lz_text(card, "Runtime fault", LZ_F_BODY, lv_color_hex(0xE9B05F));
            lv_obj_t *fault = lz_text(card, r->fault, LZ_F_SMALL, LZ_TEXT);
            lv_obj_set_width(fault, lv_pct(100));
            lv_label_set_long_mode(fault, LV_LABEL_LONG_WRAP);
        }
        lv_obj_t *body_txt = lz_text(card, r->body, LZ_F_BODY, LZ_TEXT);
        lv_obj_set_width(body_txt, lv_pct(100));
        lv_label_set_long_mode(body_txt, LV_LABEL_LONG_WRAP);
    }

    int action_count = (!r->error[0]) ? r->action_count : 0;
    for(int i = 0; i < action_count; i++) {
        lz_local_app_action_t *act = &r->actions[i];
        lv_obj_t *row = lz_row(body, i == S.focus);
        lv_obj_set_style_radius(row, 11, 0);

        lv_obj_t *icbox = lz_box(row);
        lv_obj_set_size(icbox, 32, 32);
        lv_obj_set_style_radius(icbox, 9, 0);
        lv_obj_set_style_bg_color(icbox, lv_color_hex(0x1E2B33), 0);
        lv_obj_set_style_bg_opa(icbox, LV_OPA_COVER, 0);
        lv_obj_t *ai = lz_icon(icbox, LZ_I_SEND, &lz_icons_18, LZ_STORE_BTN);
        lv_obj_center(ai);

        lv_obj_t *cl = lz_box(row);
        lv_obj_set_flex_grow(cl, 1);
        lv_obj_set_height(cl, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(cl, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(cl, 1, 0);
        lv_obj_t *lbl = lz_text(cl, act->label, LZ_F_BODY, LZ_TEXT);
        lv_obj_set_width(lbl, 220);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
        lz_text(cl, "SDK foreground action", LZ_F_SMALL, LZ_TEXT_META);
        lz_nav_track_lens(row, i, LQ_R_ROW);
    }

    char perms[104];
    char access[220];
    char storage[80];
    char runtime[48];
    char memory[48];
    lz_app_permissions_list(a->permissions, perms, sizeof perms);
    lz_app_permissions_summary(a->permissions, access, sizeof access);
    if(a->permissions & LZ_APP_PERM_STORAGE) {
        if(r->storage_ready)
            app_data_quota_label(r->data_used_bytes, r->data_quota_bytes, storage, sizeof storage);
        else
            snprintf(storage, sizeof storage, "storage unavailable");
    } else {
        snprintf(storage, sizeof storage, "not requested");
    }
    if(r->fault[0])
        snprintf(runtime, sizeof runtime, "%s", r->fault);
    else if(r->action_last > 0 && r->action_last <= r->action_count)
        snprintf(runtime, sizeof runtime, "action: %s", r->actions[r->action_last - 1].label);
    else if(r->action_count > 0)
        snprintf(runtime, sizeof runtime, "%u action%s",
                 (unsigned)r->action_count, r->action_count == 1 ? "" : "s");
    else
        snprintf(runtime, sizeof runtime, "%s", r->entry_loaded ? "foreground only" : "not loaded");
    if(r->runtime_budget_bytes)
        snprintf(memory, sizeof memory, "%lu / %lu B",
                 (unsigned long)r->runtime_used_bytes,
                 (unsigned long)r->runtime_budget_bytes);
    else
        snprintf(memory, sizeof memory, "not measured");
    const char *ks[6] = { "Permissions", "Access", "Storage", "Entry", "Runtime", "Memory" };
    const char *vs[6] = { perms, access, storage, a->entry, runtime, memory };
    lv_obj_t *meta = lz_card(body);
    lv_obj_set_height(meta, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(meta, LV_FLEX_FLOW_COLUMN);
    for(int i = 0; i < 6; i++) {
        lv_obj_t *row = lz_box(meta);
        lv_obj_set_width(row, lv_pct(100));
        lv_obj_set_height(row, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_hor(row, 11, 0);
        lv_obj_set_style_pad_ver(row, 7, 0);
        if(i < 5) {
            lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
            lv_obj_set_style_border_width(row, 1, 0);
            lv_obj_set_style_border_color(row, lv_color_hex(0x21262D), 0);
        }
        lz_text(row, ks[i], LZ_F_SMALL, lv_color_hex(0x8B939C));
        lv_obj_t *v = lz_text(row, vs[i], LZ_F_SMALL, LZ_TEXT_STRONG);
        lv_obj_set_width(v, lv_pct(100));
        lv_label_set_long_mode(v, strcmp(ks[i], "Access") == 0 ? LV_LABEL_LONG_WRAP : LV_LABEL_LONG_DOT);
    }

    lv_obj_t *close = lz_row(body, action_count == S.focus);
    lv_obj_set_style_radius(close, 11, 0);
    lz_text(close, "Close app", LZ_F_BODY, LZ_TEXT);
    lz_nav_track_lens(close, action_count, LQ_R_ROW);
    lz_nav_set(1, action_count + 1, local_app_run_activate);
}

/* ===== Contacts =====
 * Only people the user purposely added; not every node ever heard. Add a
 * contact from its detail page (reached via the network managers). */

static lz_node_rt *contact_list[LZ_MAX_NODES];
static int contact_n;
static char contact_trace_id[16];
static char contact_trace_note[112];

#define CONTACT_STRIDE 32   /* LQ_ROW_H2: rows sit flush inside one glass group */

static void contact_trace_clear(void)
{
    contact_trace_id[0] = 0;
    contact_trace_note[0] = 0;
}

static void contact_trace_set(lz_node_rt *n)
{
    if(!n) { contact_trace_clear(); return; }
    snprintf(contact_trace_id, sizeof contact_trace_id, "%s", n->id);
    lz_svc_node_trace(n, contact_trace_note, sizeof contact_trace_note);
}

static const char *contact_trace_for(const lz_node_rt *n)
{
    if(!n || !contact_trace_note[0] || strcmp(contact_trace_id, n->id) != 0)
        return NULL;
    return contact_trace_note;
}

static bool contact_locked(int idx)   /* MeshCore contacts inert until Stage 2 */
{
    return idx >= 0 && idx < contact_n &&
           !LZ_MESHCORE_ENABLED && contact_list[idx]->net == LZ_NET_MC;
}

static void contacts_activate(int idx)
{
    if(idx >= 0 && idx < contact_n && !contact_locked(idx)) {
        S.contact_sel = contact_list[idx];
        lz_go(LZ_V_CONTACT);
    }
}

bool lz_contacts_key(char c)
{
    if(c >= '1' && c <= '9') { contacts_activate(c - '1'); return true; }
    return false;
}

static lv_obj_t *contact_row_cb(lv_obj_t *content, int index, int y, bool focused, void *ctx)
{
    (void)ctx;
    lz_node_rt *n = contact_list[index];
    bool locked = contact_locked(index);

    char meta[64];
    if(locked)   /* MeshCore locked: Stage 2 */
        snprintf(meta, sizeof meta, "MeshCore \xC2\xB7 %s \xC2\xB7 waits for MeshCore", n->id);
    else
        snprintf(meta, sizeof meta, "%s \xC2\xB7 %s", n->id, n->role);

    lv_obj_t *row = lq_row(content, n->name, meta, focused, locked);
    lv_obj_set_y(row, y + 2);
    lv_obj_set_x(row, 2);
    lv_obj_set_width(row, LZ_W - 2 * LQ_MARGIN_CONTENT - 4);

    lq_row_lead_avatar(row, n->shortcode, n->net == LZ_NET_MC ? LQ_NET_MC : LQ_NET_MT);

    /* right side: SNR / distance on top, last-heard (or "MeshCore") below */
    lv_obj_t *r = lq_obj(row);
    lv_obj_set_size(r, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    lv_obj_set_style_pad_row(r, 0, 0);
    if(n->net == LZ_NET_MT) {
        char snr[16];
        snprintf(snr, sizeof snr, "%+.1f SNR", (double)n->snr);
        lq_label(r, snr, LQ_F_ROW, LQ_INK_PRIMARY);
        char ago[8];
        lz_fmt_ago(n->last_heard, ago, sizeof ago);
        lq_label(r, ago, LQ_F_META, LQ_INK_MUTED);
    } else {
        lq_label(r, n->dist, LQ_F_ROW, LQ_INK_PRIMARY);
        lq_label(r, "MeshCore", LQ_F_META, LQ_INK_MUTED);
    }

    lz_nav_track_lens(row, index, LQ_R_ROW);
    if(S.hints && index >= 0 && index < 9) {   /* '?' mode: 1-9 badge (also on rows built while scrolling) */
        char key[2] = { (char)('1' + index), 0 };
        lq_hint_badge(row, key, LV_ALIGN_LEFT_MID);
    }
    return row;
}

static uint32_t contact_look(int index) { return lz_node_look(contact_list[index]); }
static int contact_heard;            /* all nodes, a number in the header */

bool lz_contacts_live(void)
{
    const lz_node_rt *nodes;
    int nn = lz_svc_nodes(&nodes), k = 0;
    if(nn != contact_heard) return false;
    for(int i = 0; i < nn; i++)
        if(nodes[i].contact && (k >= contact_n || contact_list[k++] != &nodes[i])) return false;
    if(k != contact_n) return false;
    lz_vlist_refresh();
    return true;
}

void lz_scr_contacts(lv_obj_t *root)
{
    const lz_node_rt *nodes;
    int nn = contact_heard = lz_svc_nodes(&nodes);
    contact_n = 0;
    for(int i = 0; i < nn; i++)
        if(nodes[i].contact) contact_list[contact_n++] = (lz_node_rt *)&nodes[i];

    char sub[48];
    snprintf(sub, sizeof sub, "%d saved \xC2\xB7 %d heard", contact_n, nn);

    lv_obj_t *body = lq_body(root, false);

    if(contact_n == 0) {
        lv_obj_t *empty = lq_label(body,
            "No contacts yet.\nOpen a node in Meshtastic or MeshCore\nand tap Add contact.",
            LQ_F_META, LQ_INK_MUTED);
        lv_obj_set_width(empty, lv_pct(100));
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_pad_top(empty, 60, 0);
        lz_nav_set(1, 0, NULL);

        lv_obj_t *hdr = lq_header(root, "Contacts", sub, true);
        lv_obj_t *hr = lq_header_right(hdr);
        lq_circle_btn(hr, LQ_G_SEARCH, false);
        lq_circle_btn(hr, LQ_G_ADD, true);
        return;
    }

    lv_obj_t *content = lz_vlist(body, 0, contact_n, CONTACT_STRIDE, 0, contact_row_cb, NULL, contact_look);

    /* one glass panel behind the rows */
    lv_obj_t *panel = lq_glass(content, LQ_GLASS_DARK, 12);
    lv_obj_add_flag(panel, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(panel, 0, 0);
    lv_obj_set_size(panel, lv_pct(100), contact_n * CONTACT_STRIDE + 4);
    lv_obj_set_height(content, contact_n * CONTACT_STRIDE + 4);   /* or it cuts off the rounded end */
    lv_obj_move_background(panel);

    lz_nav_set(1, contact_n, contacts_activate);
    lz_nav_set_skip(contact_locked);

    /* header last so it draws on top of the body */
    lv_obj_t *hdr = lq_header(root, "Contacts", sub, true);
    lv_obj_t *hr = lq_header_right(hdr);
    lq_circle_btn(hr, LQ_G_SEARCH, false);
    lq_circle_btn(hr, LQ_G_ADD, true);
}

/* ===== Contact detail ===== */

static void contact_activate(int idx)
{
    lz_node_rt *n = S.contact_sel;
    if(!n) return;
    bool messageable = lz_node_messageable(n);
    if(idx == 0) {
        if(messageable) {
            lz_thread_rt *t = lz_svc_thread_for_node(n);
            lz_open_convo(t);
        } else if(!n->contact) {
            contact_trace_clear();
            lz_svc_add_contact(n);
            lz_rebuild();
        }
        return;
    }
    /* Add-contact / Trace button */
    if(idx == 1) {
        if(messageable && !n->contact) {
            contact_trace_clear();
            lz_svc_add_contact(n);
            lz_rebuild();
        } else if(messageable) {
            lz_rebuild();
        } else {
            contact_trace_set(n);
            lz_rebuild();
        }
    }
}

static uint32_t contact_shown;
bool lz_contact_live(void) { return S.contact_sel && lz_node_look(S.contact_sel) == contact_shown; }

void lz_scr_contact(lv_obj_t *root)
{
    lz_node_rt *n = S.contact_sel;
    if(!n) { lz_back(); return; }
    contact_shown = lz_node_look(n);
    bool messageable = lz_node_messageable(n);
    char ago[8], snrs[8];
    lz_fmt_ago(n->last_heard, ago, sizeof ago);
    snprintf(snrs, sizeof snrs, "%+.1f", (double)n->snr);

    lv_obj_t *body = lq_body(root, false);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_column(body, 8, 0);

    /* ---- LEFT: avatar, name, tag, the two focusable buttons ---- */
    lv_obj_t *left = lq_obj(body);
    lv_obj_set_size(left, 116, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(left, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(left, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(left, 4, 0);
    lv_obj_set_style_pad_top(left, 4, 0);

    lq_avatar(left, n->shortcode, n->net == LZ_NET_MC ? LQ_NET_MC : LQ_NET_MT, 50);

    lv_obj_t *name = lq_label(left, n->name, LQ_F_HEAD, LQ_INK_PRIMARY);
    lv_obj_set_width(name, lv_pct(100));
    lv_obj_set_style_text_align(name, LV_TEXT_ALIGN_CENTER, 0);
    lq_label_dots(name);

    char tagbuf[48];
    snprintf(tagbuf, sizeof tagbuf, "%s \xC2\xB7 %s", lz_net_name(n->net), n->role);
    lv_obj_t *tag = lq_label(left, tagbuf, LQ_F_META,
                             n->net == LZ_NET_MC ? LQ_INK_CORE : LQ_INK_MESH_SOFT);
    lv_obj_set_width(tag, lv_pct(100));
    lv_obj_set_style_text_align(tag, LV_TEXT_ALIGN_CENTER, 0);
    lq_label_dots(tag);

    /* Messageable people get a Message button + Add/Saved;
     * infrastructure (Router/Repeater/Sensor/Room) gets Add/Saved + Trace,
     * never a Message button. */
    lv_obj_t *b0, *b1;
    if(messageable) {
        b0 = lq_button(left, "Message", true, LZ_I_CHAT, NULL);
        b1 = lq_button(left, n->contact ? "Saved" : "Add", false,
                       n->contact ? LQ_G_CHECK : LZ_I_PERSON, NULL);
    } else {
        b0 = lq_button(left, n->contact ? "Contact saved" : "Add contact", true,
                       n->contact ? LQ_G_CHECK : LZ_I_PERSON, NULL);
        b1 = lq_button(left, "Trace route", false, LZ_I_ROUTE, NULL);
    }
    lv_obj_set_width(b0, lv_pct(100));
    lv_obj_set_width(b1, lv_pct(100));
    lz_nav_track_lens(b0, 0, 13);
    lz_nav_track_lens(b1, 1, 13);
    if(S.focus == 0) lq_lens_target(b0, 13);
    if(S.focus == 1) lq_lens_target(b1, 13);

    /* ---- RIGHT: trace note card + spec table ---- */
    lv_obj_t *right = lq_obj(body);
    lv_obj_set_flex_grow(right, 1);
    lv_obj_set_height(right, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(right, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(right, 5, 0);

    const char *trace_note = contact_trace_for(n);
    if(trace_note) {
        lv_obj_t *card = lq_glass(right, LQ_GLASS_DARK, LQ_R_CARD);
        lv_obj_set_width(card, lv_pct(100));
        lv_obj_set_height(card, LV_SIZE_CONTENT);
        lv_obj_set_style_pad_hor(card, 9, 0);
        lv_obj_set_style_pad_ver(card, 6, 0);
        lv_obj_t *tl = lq_label(card, trace_note, LQ_F_META, LQ_INK_PRIMARY);
        lv_obj_set_width(tl, lv_pct(100));
        lv_label_set_long_mode(tl, LV_LABEL_LONG_WRAP);
    }

    /* spec table */
    char batt[8];
    if(n->batt >= 0) snprintf(batt, sizeof batt, "%d%%", n->batt);
    else snprintf(batt, sizeof batt, "-");
    char loc[32], alt[16], telem[24];
    fmt_location(n, loc, sizeof loc);
    fmt_altitude(n, alt, sizeof alt);
    fmt_telemetry(n, telem, sizeof telem);
    const char *ks[8] = { "Node ID", "Hardware", "Location", "Altitude",
                          "SNR", "Battery", "Telemetry", "Last heard" };
    const char *vs[8] = { n->id, n->hw, loc, alt, snrs, batt, telem, ago };
    static const char *const ICON[8] = { LZ_I_TAG, LZ_I_ROUTER, LZ_I_LOCATION,
                                         LZ_I_LOCATION, LZ_I_MONITORING, LZ_I_BOLT,
                                         LZ_I_MONITORING, LZ_I_SCHEDULE };
    static const lq_tile_color_t TILE[8] = { LQ_TILE_SLATE, LQ_TILE_SLATE, LQ_TILE_BLUE,
                                             LQ_TILE_CYAN, LQ_TILE_GREEN, LQ_TILE_AMBER,
                                             LQ_TILE_TEAL, LQ_TILE_BLUE };
    lv_obj_t *grp = lq_group(right);
    for(int i = 0; i < 8; i++) {
        lv_obj_t *r = lq_row(grp, ks[i], NULL, false, false);
        lq_row_lead_tile(r, ICON[i], TILE[i]);
        lq_row_value(r, vs[i]);
    }

    /* header last so it draws on top of the body */
    lq_header(root, n->name, "Contact", true);

    lz_nav_set(2, 2, contact_activate);
}

/* ===== Terminal ===== */

static void blink_cb(lv_timer_t *tm)
{
    lv_obj_t *cur = tm->user_data;
    lv_obj_set_style_opa(cur, lv_obj_get_style_opa(cur, 0) == LV_OPA_COVER
                              ? LV_OPA_TRANSP : LV_OPA_COVER, 0);
}

static void blink_del_cb(lv_event_t *e)
{
    lv_timer_del(lv_event_get_user_data(e));
}

/* ---- interactive serial console ----
 * A real shell over the mesh service: type a command, Enter runs it, output
 * appends to the scrollback. Same commands work over USB serial on hardware. */
#define TERM_MAX   80
#define TERM_COLS  44
static char  (*g_term)[64];             /* TERM_MAX lines, from the first use on */
static uint8_t g_term_kind[TERM_MAX];   /* 0 dim, 1 cmd, 2 out, 3 err */
static int     g_term_n;
static char    g_term_in[TERM_COLS];
static bool    g_term_seeded;

static void term_put(uint8_t kind, const char *s)
{
    if(!g_term && !(g_term = (char (*)[64])lz_cold_calloc(TERM_MAX, sizeof *g_term))) return;
    if(g_term_n >= TERM_MAX) {           /* scroll the ring up by one */
        memmove(g_term[0], g_term[1], sizeof(g_term[0]) * (TERM_MAX - 1));
        memmove(g_term_kind, g_term_kind + 1, TERM_MAX - 1);
        g_term_n = TERM_MAX - 1;
    }
    snprintf(g_term[g_term_n], sizeof g_term[0], "%s", s);
    g_term_kind[g_term_n] = kind;
    g_term_n++;
}

static void term_seed(void)
{
    g_term_n = 0;
    term_put(0, "LimitlezzOS Beta 0.6  -  serial console");
    term_put(0, "type 'help' for commands");
    g_term_seeded = true;
}

#if LZ_MESHCORE_ENABLED
static void term_put_lines(const char *b)        /* put each '\n'-separated line */
{
    char l[64]; int k = 0;
    for(const char *p = b; ; p++) {
        if(*p == '\n' || *p == 0) {
            l[k] = 0;
            if(k) term_put(2, l);
            k = 0;
            if(*p == 0) break;
        } else if(k < (int)sizeof l - 1) {
            l[k++] = *p;
        }
    }
}

static void term_mc(const char *args)
{
    char a[TERM_COLS + 8];
    snprintf(a, sizeof a, "%s", args);
    char *sp = strchr(a, ' ');
    char *rest = NULL;
    if(sp) { *sp = 0; rest = sp + 1; }
    if(strcmp(a, "peers") == 0) {
        char b[700]; lz_backend_mc_peers(b, sizeof b); term_put_lines(b);
    } else if(strcmp(a, "sessions") == 0) {
        char b[300]; lz_backend_mc_sessions(b, sizeof b); term_put_lines(b);
    } else if(strcmp(a, "login") == 0 || strcmp(a, "cmd") == 0) {
        char *sp2 = rest ? strchr(rest, ' ') : NULL;
        if(!sp2 || !sp2[1]) {
            term_put(3, a[0] == 'l' ? "usage: mc login <peer> <password>" : "usage: mc cmd <peer> <command>");
            return;
        }
        *sp2 = 0;
        if(a[0] == 'l') {
            if(lz_backend_mc_login(rest, sp2 + 1)) term_put(2, "login sent, waiting for reply...");
            else term_put(3, "login not sent (unknown peer? try 'mc peers')");
        } else {
            if(lz_backend_mc_cli(rest, sp2 + 1)) term_put(2, "sent");
            else term_put(3, "not sent (log in first: mc login)");
        }
    } else {
        term_put(3, "mc: peers | sessions | login | cmd");
    }
}
#endif

/* "mc login <peer> <password>": copy in -> out with every password character as '*' */
void lz_term_mask_login(const char *in, char *out, size_t cap)
{
    size_t n = strlen(in);
    if(n >= cap) n = cap - 1;
    memcpy(out, in, n);
    out[n] = '\0';

    size_t lead = strspn(in, " ");                     /* term_run trims these too */
    if(n > lead + 9 && strncmp(in + lead, "mc login ", 9) == 0) {
        const char *sp = memchr(in + lead + 9, ' ', n - lead - 9);   /* space after the peer name */
        if(sp) {
            size_t start = (size_t)(sp - in) + 1;
            for(size_t i = start; i < n; i++) out[i] = '*';
        }
    }
}

static void term_run(const char *cmd)
{
    char echo[64];
    while(*cmd == ' ') cmd++;   /* trim leading spaces first, so the login mask below always applies */
    if(strncmp(cmd, "mc login ", 9) == 0) {
        char *sp = strchr(cmd + 9, ' ');
        if(sp) {
            int n = (int)(sp - cmd);
            if(n >= (int)sizeof echo - 10) n = sizeof echo - 11;
            snprintf(echo, sizeof echo, "limitlezz:~$ %.*s ****", n, cmd);
        } else {
            snprintf(echo, sizeof echo, "limitlezz:~$ %s", cmd);
        }
    } else {
        snprintf(echo, sizeof echo, "limitlezz:~$ %s", cmd);
    }
    term_put(1, echo);

    if(cmd[0] == 0) {
        /* blank line */
    } else if(strcmp(cmd, "help") == 0) {
        term_put(2, "commands:");
        term_put(2, "  info     owner, networks, region");
        term_put(2, "  nodes    heard nodes + SNR");
        term_put(2, "  airtime  tx / rx / utilization");
        term_put(2, "  whoami   this node's identity");
#if LZ_MESHCORE_ENABLED
        term_put(2, "  mc peers | mc sessions");
        term_put(2, "  mc login <peer> <password>");
        term_put(2, "  mc cmd <peer> <command>");
#endif
        term_put(2, "  clear    wipe the screen");
    } else if(strcmp(cmd, "info") == 0 || strcmp(cmd, "mesh --info") == 0) {
        const lz_identity_t *id = lz_svc_identity();
        char l[64];
        snprintf(l, sizeof l, "owner : %s (%s)", id->long_name, id->short_name); term_put(2, l);
        snprintf(l, sizeof l, "nets  : meshtastic[on] meshcore[%s]",
                 LZ_MESHCORE_ENABLED ? "on" : "soon"); term_put(2, l);
        snprintf(l, sizeof l, "nodes : %d reachable", lz_svc_node_count(LZ_NET_MT)); term_put(2, l);
        term_put(2, "region: US   preset: LONG_FAST");
    } else if(strcmp(cmd, "nodes") == 0 || strcmp(cmd, "mesh --nodes") == 0) {
        const lz_node_rt *ns; int n = lz_svc_nodes(&ns);
        const lz_identity_t *me = lz_svc_identity();
        int shown = 0;
        for(int i = 0; i < n; i++) {
            if(ns[i].net != LZ_NET_MT || ns[i].num == me->num) continue;
            char l[64];
            snprintf(l, sizeof l, "%-4s %+5.1f  %-7s %s",
                     ns[i].shortcode, (double)ns[i].snr, ns[i].role, ns[i].name);
            term_put(2, l); shown++;
        }
        if(!shown) term_put(2, "no nodes heard yet");
    } else if(strcmp(cmd, "airtime") == 0 || strcmp(cmd, "mesh --airtime") == 0) {
        lz_radio_stats_t st; lz_svc_radio_stats(&st);
        int mt_pct, mc_pct;
        lz_airtime_split_pct(S.settings.airtime, &mt_pct, &mc_pct);
        char l[64];
        snprintf(l, sizeof l, "split %d/%d  %s", mt_pct, mc_pct,
                 lz_airtime_mode_label(S.settings.airtime));
        term_put(2, l);
        snprintf(l, sizeof l, "tx %u  rx %u  util %.1f%%",
                 (unsigned)st.tx_count, (unsigned)st.rx_count, (double)st.util_pct);
        term_put(2, l);
    } else if(strcmp(cmd, "whoami") == 0) {
        const lz_identity_t *id = lz_svc_identity();
        char l[64];
        snprintf(l, sizeof l, "%s / %s / %s", id->long_name, id->short_name, id->id);
        term_put(2, l);
    } else if(strcmp(cmd, "clear") == 0) {
        g_term_n = 0;
#if LZ_MESHCORE_ENABLED
    } else if(strncmp(cmd, "mc ", 3) == 0) {
        term_mc(cmd + 3);
#endif
    } else {
        char l[64];
        snprintf(l, sizeof l, "%s: command not found (try 'help')", cmd);
        term_put(3, l);
    }
}

/* typed text, updated in place: rebuilding lays out up to 80 lines per letter */
static lv_obj_t   *g_term_body, *g_term_typed, *g_term_cur;
static lv_timer_t *g_term_blink;
static void term_input_show(void)
{
    char shown[TERM_COLS] = "";
    if(g_term_in[0]) {
        lz_term_mask_login(g_term_in, shown, sizeof shown);
        lv_obj_clear_flag(g_term_typed, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(g_term_typed, LV_OBJ_FLAG_HIDDEN);
    }
    lv_label_set_text(g_term_typed, shown);
    lv_obj_set_style_opa(g_term_cur, LV_OPA_COVER, 0);     /* cursor stays lit while typing */
    lv_timer_reset(g_term_blink);
    lv_obj_update_layout(g_term_body);
    lv_obj_scroll_to_y(g_term_body, LV_COORD_MAX, LV_ANIM_OFF);
}

void lz_term_key(lz_key_t k, char c)
{
    if(k == LZ_K_ENTER) {
        term_run(g_term_in);
        g_term_in[0] = 0;
        lz_rebuild();
    } else if(k == LZ_K_DEL) {               /* backspace: delete a char, else back */
        if(g_term_in[0]) { g_term_in[strlen(g_term_in) - 1] = 0; term_input_show(); }
        else lz_back();
    } else if(k == LZ_K_BACK) {
        lz_back();
    } else if(k == LZ_K_CHAR && c >= 32 && c < 127) {
        size_t len = strlen(g_term_in);
        if(len < TERM_COLS - 1) { g_term_in[len] = c; g_term_in[len + 1] = 0; term_input_show(); }
    }
}

#if LZ_MESHCORE_ENABLED
static void term_poll_cb(lv_timer_t *t)
{
    (void)t;
    char l[64]; bool got = false;
    while(lz_backend_mc_cli_pop(l, sizeof l) > 0) { term_put(2, l); got = true; }
    if(got) lz_svc_ui_later();
}
#endif

void lz_scr_terminal(lv_obj_t *root)
{
    if(!g_term_seeded) term_seed();

    lv_obj_t *body = lq_body(root, false);
    g_term_body = body;
    lv_obj_set_style_pad_bottom(body, lv_obj_get_style_pad_bottom(body, 0) + 22, 0);

    /* glass card holding the whole scrollback + live input line */
    lv_obj_t *card = lq_glass(body, LQ_GLASS_DARK, LQ_R_CARD);
    lv_obj_set_width(card, lv_pct(100));
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(card, 8, 0);
    lv_obj_set_style_pad_row(card, 2, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);

    for(int i = 0; i < g_term_n; i++) {
        lq_ink_t ink = g_term_kind[i] == 0 ? LQ_INK_MUTED
                     : g_term_kind[i] == 1 ? LQ_INK_MESH
                     : g_term_kind[i] == 3 ? LQ_INK_DANGER : LQ_INK_PRIMARY;
        lv_obj_t *ln = lq_label(card, g_term[i], LZ_F_MONO, ink);
        lv_label_set_long_mode(ln, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(ln, lv_pct(100));
    }

    /* live input line: prompt + typed text + blinking block cursor */
    lv_obj_t *prompt = lq_obj(card);
    lv_obj_set_width(prompt, lv_pct(100));
    lv_obj_set_height(prompt, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(prompt, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(prompt, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(prompt, 1, 0);
    lq_label(prompt, "limitlezz:~$", LZ_F_MONO, LQ_INK_MESH);
    g_term_typed = lq_label(prompt, "", LZ_F_MONO, LQ_INK_PRIMARY);
    lv_obj_t *cur = lv_obj_create(prompt);
    lv_obj_remove_style_all(cur);
    lv_obj_set_size(cur, 6, 12);
    lv_obj_set_style_bg_color(cur, lq_ink(LQ_INK_MESH), 0);
    lv_obj_set_style_bg_opa(cur, LV_OPA_COVER, 0);
    lv_timer_t *tm = lv_timer_create(blink_cb, 530, cur);
    g_term_cur = cur;
    g_term_blink = tm;
    term_input_show();
    lv_obj_add_event_cb(cur, blink_del_cb, LV_EVENT_DELETE, tm);
#if LZ_MESHCORE_ENABLED
    lv_timer_t *pt = lv_timer_create(term_poll_cb, 500, NULL);
    lv_obj_add_event_cb(card, blink_del_cb, LV_EVENT_DELETE, pt);   /* root is reused across rebuilds; card is not */
#endif

    /* header after the body so it draws on top */
    lv_obj_t *hdr = lq_header(root, "Terminal", "Serial \xC2\xB7 115200 baud", true);
    lq_chip(lq_header_right(hdr), "115200", false, LQ_NET_NONE, NULL);

    static const lq_hint_t HINTS[3] = { { "Enter", "Run" }, { "Del", "Erase" }, { "Esc", "Close" } };
    lq_hintbar(root, HINTS, 3);

    lz_nav_set(1, 0, NULL);  /* typing handled by lz_term_key; up/down scroll */
}

/* ===== Files ===== */

#if !defined(S_IFMT) && defined(_S_IFMT)
#define S_IFMT _S_IFMT
#endif
#if !defined(S_IFDIR) && defined(_S_IFDIR)
#define S_IFDIR _S_IFDIR
#endif
#ifndef S_ISDIR
#define S_ISDIR(m) (((m) & S_IFMT) == S_IFDIR)
#endif

#define FILE_ROW_MAX 24

typedef struct {
    char name[40];
    char meta[16];
    char path[112];
    bool dir;
    bool parent;
    bool storage_root;
} file_row_t;

static file_row_t *file_rows;           /* FILE_ROW_MAX, from the first use on */
static int file_n;
static bool file_more;
static char file_root[96];
static char file_path[112];
static const char *file_roots[3];
static int file_root_n;

static bool path_under_root(const char *root, const char *path)
{
    size_t n = strlen(root);
    return strcmp(root, path) == 0 ||
           (strncmp(path, root, n) == 0 && path[n] == '/');
}

static int files_root_index(const char *path)
{
    if(!path || !path[0]) return -1;
    for(int i = 0; i < file_root_n; i++)
        if(file_roots[i] && path_under_root(file_roots[i], path)) return i;
    return -1;
}

static bool files_at_storage_picker(void)
{
    return file_root_n > 1 && !file_path[0];
}

static const char *files_prepare_root(void)
{
    file_root_n = lz_svc_file_roots(file_roots, (int)(sizeof file_roots / sizeof file_roots[0]));
    if(file_root_n <= 0) {
        file_root[0] = 0;
        file_path[0] = 0;
        return NULL;
    }

    if(file_root_n > 1) {
        int idx = files_root_index(file_path);
        if(idx >= 0) {
            snprintf(file_root, sizeof file_root, "%s", file_roots[idx]);
            return file_root;
        }
        if(file_path[0]) S.focus = 0;      /* that volume is gone; already on the picker: keep the focus */
        file_root[0] = 0;
        file_path[0] = 0;
        return "Storage";
    }

    const char *root = file_roots[0];
    if(strcmp(file_root, root) != 0 || !file_path[0] || !path_under_root(root, file_path)) {
        snprintf(file_root, sizeof file_root, "%s", root);
        snprintf(file_path, sizeof file_path, "%s", root);
        S.focus = 0;
    }
    return file_root;
}

static bool files_at_root(void)
{
    if(files_at_storage_picker()) return true;
    return file_root[0] && strcmp(file_path, file_root) == 0;
}

static void files_parent(void)
{
    if(files_at_storage_picker()) return;
    if(files_at_root() && file_root_n > 1) {
        file_root[0] = 0;
        file_path[0] = 0;
        return;
    }
    if(files_at_root()) return;
    char *slash = strrchr(file_path, '/');
    if(slash && slash > file_path) *slash = 0;
    else snprintf(file_path, sizeof file_path, "%s", file_root);
    if(!path_under_root(file_root, file_path))
        snprintf(file_path, sizeof file_path, "%s", file_root);
}

static void files_join(char *out, size_t n, const char *base, const char *name)
{
    size_t bl = strlen(base);
    snprintf(out, n, "%s%s%s", base, (bl && base[bl - 1] == '/') ? "" : "/", name);
}

static void files_size_meta(char *out, size_t n, const struct stat *st, bool dir)
{
    if(dir) { snprintf(out, n, "dir"); return; }
    unsigned long sz = st->st_size < 0 ? 0 : (unsigned long)st->st_size;
    if(sz < 1024UL) {
        snprintf(out, n, "%lu B", sz);
    } else if(sz < 1024UL * 1024UL) {
        unsigned long kb10 = (sz * 10UL + 512UL) / 1024UL;
        if(kb10 < 100UL) snprintf(out, n, "%lu.%lu KB", kb10 / 10UL, kb10 % 10UL);
        else             snprintf(out, n, "%lu KB", (sz + 512UL) / 1024UL);
    } else {
        unsigned long mb10 = (sz * 10UL + 524288UL) / (1024UL * 1024UL);
        snprintf(out, n, "%lu.%lu MB", mb10 / 10UL, mb10 % 10UL);
    }
}

static int files_cmp(const file_row_t *a, const file_row_t *b)
{
    if(a->parent != b->parent) return a->parent ? -1 : 1;
    if(a->dir != b->dir) return a->dir ? -1 : 1;
    return strcmp(a->name, b->name);
}

static void files_sort(void)
{
    for(int i = 1; i < file_n; i++) {
        file_row_t key = file_rows[i];
        int j = i - 1;
        while(j >= 0 && files_cmp(&key, &file_rows[j]) < 0) {
            file_rows[j + 1] = file_rows[j];
            j--;
        }
        file_rows[j + 1] = key;
    }
}

static bool files_read(void);

/* The folder is read when it is opened, not on every rebuild: moving the focus
 * rebuilds the screen, and each entry costs a stat() (a walk from the root of
 * the card). Re-read after 10 s in case the card changed meanwhile. */
static bool files_load(void)
{
    static char     path[sizeof file_path];
    static unsigned visit;
    static uint32_t at;
    static int      roots;
    static bool     ok;
    if(!ok || visit != lz_nav_visit() || roots != file_root_n ||
       strcmp(path, file_path) != 0 || lv_tick_elaps(at) > 10000) {
        ok = files_read();
        visit = lz_nav_visit();
        roots = file_root_n;
        snprintf(path, sizeof path, "%s", file_path);
        at = lv_tick_get();
    }
    return ok;
}

static bool files_read(void)
{
    file_n = 0;
    file_more = false;
    if(!file_rows && !(file_rows = (file_row_t *)lz_cold_calloc(FILE_ROW_MAX, sizeof *file_rows))) return false;
    if(files_at_storage_picker()) {
        for(int i = 0; i < file_root_n && file_n < FILE_ROW_MAX; i++) {
            file_row_t *r = &file_rows[file_n++];
            memset(r, 0, sizeof *r);
            const char *root = file_roots[i];
            snprintf(r->name, sizeof r->name, "%s",
                     strstr(root, "appfs") ? "App flash" : "SD / local store");
            snprintf(r->meta, sizeof r->meta, "%s", strstr(root, "appfs") ? "appfs" : "store");
            snprintf(r->path, sizeof r->path, "%s", root);
            r->dir = true;
            r->storage_root = true;
        }
        return file_n > 0;
    }

    DIR *d = opendir(file_path);
    if(!d) return false;

    if(!files_at_root() && file_n < FILE_ROW_MAX) {
        file_row_t *r = &file_rows[file_n++];
        memset(r, 0, sizeof *r);
        snprintf(r->name, sizeof r->name, "..");
        snprintf(r->meta, sizeof r->meta, "up");
        r->dir = true;
        r->parent = true;
    }

    struct dirent *e;
    while((e = readdir(d)) != NULL) {
        if(strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        if(file_n >= FILE_ROW_MAX) { file_more = true; break; }

        char full[112];
        files_join(full, sizeof full, file_path, e->d_name);

        struct stat st;
        if(stat(full, &st) != 0) continue;

        file_row_t *r = &file_rows[file_n++];
        memset(r, 0, sizeof *r);
        snprintf(r->name, sizeof r->name, "%s", e->d_name);
        snprintf(r->path, sizeof r->path, "%s", full);
        r->dir = S_ISDIR(st.st_mode);
        files_size_meta(r->meta, sizeof r->meta, &st, r->dir);
    }
    closedir(d);
    files_sort();
    if(S.focus >= file_n) S.focus = file_n > 0 ? file_n - 1 : 0;
    return true;
}

static void files_activate(int idx)
{
    if(idx < 0 || idx >= file_n) return;
    file_row_t *r = &file_rows[idx];
    if(r->parent) files_parent();
    else if(r->dir) {
        snprintf(file_path, sizeof file_path, "%s", r->path);
        int idx = files_root_index(file_path);
        if(idx >= 0) snprintf(file_root, sizeof file_root, "%s", file_roots[idx]);
    }
    else return;
    S.focus = 0;
    lz_nav_forget_place();
    lz_rebuild();
}

static lv_obj_t *file_row(lv_obj_t *g, int i)
{
    file_row_t *f = &file_rows[i];
    lv_obj_t *row = lq_row(g, f->name, NULL, i == S.focus, false);
    lq_row_lead_tile(row, f->dir ? LZ_I_FOLDER : LZ_I_DESCRIPTION,
                     f->parent ? LQ_TILE_GLASS : f->dir ? LQ_TILE_BLUE : LQ_TILE_ORANGE);
    lq_row_value(row, f->meta);
    lz_nav_track_lens(row, i, LQ_R_ROW);
    return row;
}

void lz_scr_files(lv_obj_t *root)
{
    const char *root_path = files_prepare_root();
    bool have_root = root_path != NULL;
    bool opened = have_root && files_load();

    lv_obj_t *body = lq_body(root, false);

    char volsub[24];
    snprintf(volsub, sizeof volsub, "%d volumes", file_root_n);
    const char *sub = !have_root ? "No storage"
                    : files_at_storage_picker() ? volsub
                    : file_path;

    /* header right after the body so it draws on top */
    lv_obj_t *hdr = lq_header(root, "Files", sub, true);
    lq_circle_btn(lq_header_right(hdr), LQ_G_SEARCH, false);

    if(!have_root || !opened || file_n == 0) {
        const char *msg = !have_root ? "No SD/appfs mounted.\nFiles is read-only once storage is available."
                        : !opened    ? "Cannot read this folder."
                                     : "Folder is empty.";
        lv_obj_t *empty = lq_label(body, msg, LQ_F_META, LQ_INK_MUTED);
        lv_obj_set_width(empty, lv_pct(100));
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_pad_top(empty, 50, 0);
        lz_nav_set(1, 0, NULL);
        return;
    }

    if(files_at_storage_picker()) {
        /* two volume cards side by side */
        lv_obj_t *cards = lq_obj(body);
        lv_obj_set_width(cards, lv_pct(100));
        lv_obj_set_height(cards, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(cards, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(cards, 7, 0);
        for(int i = 0; i < file_n; i++) {
            lv_obj_t *c = lq_glass(cards, LQ_GLASS_DARK, LQ_R_CARD);
            lv_obj_set_flex_grow(c, 1);
            lv_obj_set_height(c, 64);
            lv_obj_set_style_pad_all(c, 8, 0);
            lv_obj_set_style_pad_row(c, 3, 0);
            lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
            lv_obj_t *top = lq_obj(c);
            lv_obj_set_size(top, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
            lv_obj_set_flex_flow(top, LV_FLEX_FLOW_ROW);
            lv_obj_set_flex_align(top, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
            lv_obj_set_style_pad_column(top, 6, 0);
            lq_tile(top, 24, strstr(file_rows[i].path, "appfs") ? LZ_I_DESCRIPTION : LZ_I_FOLDER,
                    strstr(file_rows[i].path, "appfs") ? LQ_TILE_SLATE : LQ_TILE_BLUE, NULL, false, 0, false);
            lq_label(top, file_rows[i].name, LQ_F_HEAD, LQ_INK_PRIMARY);
            lv_obj_t *pl = lq_label(c, file_rows[i].path, LZ_F_MONO, LQ_INK_MUTED);
            lv_obj_set_width(pl, lv_pct(100));
            lq_label_dots(pl);
            if(i == S.focus) lq_lens_target(c, LQ_R_CARD);
            lz_nav_track_lens(c, i, LQ_R_CARD);
        }
        lz_nav_set(2, file_n, files_activate);
        return;
    }

    /* folder listing */
    lv_obj_t *g = lq_group(body);
    for(int i = 0; i < file_n; i++) lz_lazy_row(body, g, LQ_ROW_H1, i, file_row);

    if(file_more)
        lq_label(body, "Showing first 24 entries", LQ_F_META, LQ_INK_MUTED);

    lz_nav_set(1, file_n, files_activate);
}
