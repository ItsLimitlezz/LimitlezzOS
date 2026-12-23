/* Universal search (liquid UI idea 03): a letter typed on Home starts a
 * query, every keystroke re-runs lz_search(), Enter opens the focused
 * result. Focus model is the normal engine: up/down move, Enter activates,
 * Esc goes back. */
#include "../ui.h"
#include "../lq/lq.h"
#include "../search.h"
#include "../data.h"
#include <stdio.h>
#include <string.h>

static lz_search_result_t g_res[LZ_SEARCH_MAX];
static int g_res_n;

static void search_activate(int idx)
{
    if(idx >= 0 && idx < g_res_n) lz_search_open(&g_res[idx]);
}

bool lz_search_key(lz_key_t k, char c)
{
    if(k == LZ_K_CHAR && c >= 32 && c < 127) {
        size_t len = strlen(S.search_q);
        if(len < sizeof S.search_q - 1) {
            S.search_q[len] = c;
            S.search_q[len + 1] = 0;
        }
        S.focus = 0; lz_nav_forget_place();
        lz_rebuild();
        return true;
    }
    if(k == LZ_K_DEL) {
        if(S.search_q[0]) {                    /* backspace edits the query */
            S.search_q[strlen(S.search_q) - 1] = 0;
            S.focus = 0; lz_nav_forget_place();
            lz_rebuild();
        } else {
            lz_back();                         /* empty query: leave the screen */
        }
        return true;
    }
    return false;   /* the normal engine moves focus, Enter activates, Esc goes back */
}

/* Title label with the match recolored (lv recolor markup). The title label
 * is child 0 of child 0 of the row (lq_row layout). '#' inside the title is
 * replaced with a space so it can't break the markup. */
static void hl_title(lv_obj_t *row, const lz_search_result_t *r)
{
    lv_obj_t *col = lv_obj_get_child(row, 0);
    lv_obj_t *label = col ? lv_obj_get_child(col, 0) : NULL;
    if(!label) return;
    if(r->hl_len == 0 || r->hl_at < 0) {       /* no highlight: plain title */
        lv_label_set_text(label, r->title);
        return;
    }
    int tl = (int)strlen(r->title);
    int at = r->hl_at, len = r->hl_len;
    if(at > tl) at = tl;
    if(at + len > tl) len = tl - at;

    char pre[41], mid[41], rest[41];
    int n = 0;
    for(int i = 0; i < at; i++)              { pre[n++] = r->title[i] == '#' ? ' ' : r->title[i]; }
    pre[n] = 0; n = 0;
    for(int i = at; i < at + len; i++)       { mid[n++] = r->title[i] == '#' ? ' ' : r->title[i]; }
    mid[n] = 0; n = 0;
    for(int i = at + len; i < tl; i++)       { rest[n++] = r->title[i] == '#' ? ' ' : r->title[i]; }
    rest[n] = 0;

    char out[144];
    snprintf(out, sizeof out, "%s#3FE6C8 %s#%s", pre, mid, rest);
    lv_label_set_recolor(label, true);
    lv_label_set_text(label, out);
}

/* leading glyph per result kind: node avatar / chat tile / app tile /
 * settings icon (Wi-Fi, Battery special-cased) */
static void lead(lv_obj_t *row, const lz_search_result_t *r)
{
    switch(r->kind) {
        case LZ_SR_NODE: {
            const lz_node_rt *ns;
            int n = lz_svc_nodes(&ns);
            if(r->ival >= 0 && r->ival < n)
                lq_row_lead_avatar(row, ns[r->ival].shortcode,
                                   ns[r->ival].net == LZ_NET_MC ? LQ_NET_MC : LQ_NET_MT);
            break;
        }
        case LZ_SR_THREAD:
            lq_row_lead_tile(row, LZ_I_CHAT, LQ_TILE_TEAL);
            break;
        case LZ_SR_APP:
            lq_row_lead_tile(row, LZ_APPS[r->ival].icon, lq_tile_for_hue(LZ_APPS[r->ival].hue));
            break;
        case LZ_SR_LOCAL: {
            const lz_local_app_t *a = &lz_app_lists()->apps[r->ival];
            lq_row_lead_tile(row, lz_app_icon_glyph(a->icon), lq_tile_for_hue(a->hue));
            break;
        }
        case LZ_SR_SETTING:
            if(!strcmp(r->title, "Wi-Fi"))         lq_row_lead_tile(row, LZ_I_WIFI, LQ_TILE_BLUE);
            else if(!strcmp(r->title, "Battery")) lq_row_lead_tile(row, LZ_I_BOLT, LQ_TILE_GREEN);
            else                                   lq_row_lead_tile(row, LZ_I_SETTINGS, LQ_TILE_SLATE);
            break;
    }
}

void lz_scr_search(lv_obj_t *root)
{
    g_res_n = lz_search(S.search_q, g_res, LZ_SEARCH_MAX);

    lv_obj_t *body = lq_body(root, false);

    /* --- search field: created right after the body so it draws on top --- */
    lv_obj_t *f = lq_glass(root, LQ_GLASS_DARKER, LQ_R_CAPSULE);
    lv_obj_set_pos(f, 6, 6);
    lv_obj_set_size(f, 308, 33);
    lv_obj_set_style_border_width(f, 1, 0);
    lv_obj_set_style_border_color(f, lq_ink(LQ_INK_MESH), 0);
    lv_obj_set_style_border_opa(f, 160, 0);
    lv_obj_set_flex_flow(f, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(f, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_left(f, 10, 0);
    lv_obj_set_style_pad_right(f, 6, 0);
    lv_obj_set_style_pad_column(f, 5, 0);

    lq_icon(f, LQ_G_SEARCH, LQ_I_ROW, LQ_INK_PRIMARY);
    bool empty = !S.search_q[0];
    lq_label(f, empty ? "Search" : S.search_q, LQ_F_HEAD,
             empty ? LQ_INK_MUTED : LQ_INK_PRIMARY);

    lv_obj_t *caret = lv_obj_create(f);
    lv_obj_remove_style_all(caret);
    lv_obj_clear_flag(caret, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(caret, 2, 16);
    lv_obj_set_style_bg_color(caret, lq_ink(LQ_INK_MESH), 0);
    lv_obj_set_style_bg_opa(caret, LV_OPA_COVER, 0);

    lv_obj_t *spacer = lv_obj_create(f);
    lv_obj_remove_style_all(spacer);
    lv_obj_clear_flag(spacer, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_grow(spacer, 1);
    lv_obj_set_height(spacer, 1);

    if(!empty) {                               /* result count (skip when empty) */
        char cnt[24];
        if(g_res_n == 1) snprintf(cnt, sizeof cnt, "1 result");
        else             snprintf(cnt, sizeof cnt, "%d results", g_res_n);
        lq_label(f, cnt, LQ_F_META, LQ_INK_MUTED);
    }
    lq_keycap(f, "Esc");

    /* --- empty query / no results: hint line, no focusables --- */
    if(empty || g_res_n == 0) {
        char msg[80];
        if(empty) snprintf(msg, sizeof msg, "Type to search people, chats, apps and settings");
        else      snprintf(msg, sizeof msg, "No results for \"%s\"", S.search_q);
        lv_obj_t *hint = lq_label(body, msg, LQ_F_META, LQ_INK_MUTED);
        lv_obj_set_width(hint, lv_pct(100));
        lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_pad_top(hint, 40, 0);
        lz_nav_set(1, 0, NULL);
        return;
    }

    /* --- top hit --- */
    lq_section(body, "TOP HIT", NULL, LQ_INK_MUTED);
    lv_obj_t *g = lq_group(body);
    lv_obj_t *row = lq_row(g, g_res[0].title, g_res[0].sub, S.focus == 0, false);
    hl_title(row, &g_res[0]);   /* before lead(): the lead goes in at child 0 */
    lead(row, &g_res[0]);
    lq_row_keycap(row, "Enter");
    lz_nav_track_lens(row, 0, LQ_R_ROW);

    /* --- more results --- */
    if(g_res_n > 1) {
        lq_section(body, "MORE", NULL, LQ_INK_MUTED);
        lv_obj_t *g2 = lq_group(body);
        for(int i = 1; i < g_res_n; i++) {
            row = lq_row(g2, g_res[i].title, g_res[i].sub, S.focus == i, false);
            hl_title(row, &g_res[i]);
            lead(row, &g_res[i]);
            if(g_res[i].kind == LZ_SR_APP || g_res[i].kind == LZ_SR_LOCAL || g_res[i].kind == LZ_SR_SETTING)
                lq_row_chevron(row);
            lz_nav_track_lens(row, i, LQ_R_ROW);
        }
    }

    lz_nav_set(1, g_res_n, search_activate);
}