/* Wi-Fi setup: enable toggle, scanned network list, and password login.
 * Settings > Connectivity > Wi-Fi opens this. Drives the App Store / OTA
 * connectivity later. */
#include "../ui.h"
#include "../lq/lq.h"
#include <stdio.h>
#include <string.h>

static void wifi_toggle(void) { lz_wifi_set_enabled(!lz_wifi_enabled()); S.focus = 0; lz_rebuild(); }
static void wifi_connect_tap(void)
{
    lz_wifi_connect(S.wifi_pw_ssid, S.draft);
    S.wifi_pw_mode = false; S.draft[0] = 0; S.focus = 0; lz_rebuild();
}
static void wifi_cancel_tap(void) { S.wifi_pw_mode = false; S.draft[0] = 0; lz_rebuild(); }

/* long-press a saved network to forget it (clears the stored password).
 * Deferred via lv_async_call so the rebuild doesn't free the row mid-event. */
static void wifi_forget_async(void *p) { (void)p; lz_wifi_forget(); lz_rebuild(); }
static void wifi_forget_cb(lv_event_t *e)
{
    lv_obj_t *row = lv_event_get_target(e);
    /* lq_row layout: child 0 = the text column, its child 0 = the SSID label */
    lv_obj_t *col = lv_obj_get_child(row, 0);
    lv_obj_t *lbl = col ? lv_obj_get_child(col, 0) : NULL;
    if(lbl && lz_wifi_is_saved(lv_label_get_text(lbl)))
        lv_async_call(wifi_forget_async, NULL);
}

/* focus 0 = Wi-Fi toggle; 1 = auto-connect toggle; 2.. = network rows */
static void wifi_activate(int idx)
{
    if(idx == 0) { wifi_toggle(); return; }
    if(idx == 1) { lz_wifi_set_autoconnect(!lz_wifi_autoconnect()); lz_rebuild(); return; }
    const lz_wifi_net *nets;
    int n = lz_wifi_results(&nets);
    int ni = idx - 2;
    if(ni < 0 || ni >= n) return;
    const char *ssid = nets[ni].ssid;
    const char *cur = lz_wifi_connected();
    if(cur && strcmp(cur, ssid) == 0) { lz_wifi_disconnect(); lz_rebuild(); return; } /* drop, keep saved */
    if(lz_wifi_is_saved(ssid)) { lz_wifi_connect(ssid, ""); lz_rebuild(); return; }   /* rejoin w/ stored pw */
    if(nets[ni].secure) {
        S.wifi_pw_mode = true;
        snprintf(S.wifi_pw_ssid, sizeof S.wifi_pw_ssid, "%s", ssid);
        S.draft[0] = 0;
        lz_rebuild();
    } else {
        lz_wifi_connect(ssid, "");
        lz_rebuild();
    }
}

/* signal strength bars: lit = primary ink, unlit = muted ink at 90% */
static void signal_bars(lv_obj_t *parent, int rssi)
{
    int strength = rssi >= -55 ? 4 : rssi >= -67 ? 3 : rssi >= -78 ? 2 : 1;
    lv_obj_t *box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(box, 4 * 3 + 3 * 2, 11);
    static const int hs[4] = { 4, 6, 8, 11 };
    for(int i = 0; i < 4; i++) {
        lv_obj_t *b = lv_obj_create(box);
        lv_obj_remove_style_all(b);
        lv_obj_clear_flag(b, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(b, 3, hs[i]);
        lv_obj_set_style_radius(b, 1, 0);
        lv_obj_set_style_bg_color(b, i < strength ? lq_ink(LQ_INK_PRIMARY) : lq_ink(LQ_INK_MUTED), 0);
        lv_obj_set_style_bg_opa(b, i < strength ? LV_OPA_COVER : 90, 0);
        lv_obj_align(b, LV_ALIGN_BOTTOM_LEFT, i * 5, 0);
    }
}

static lv_obj_t *g_pw_label;   /* masked password, NULL while it shows the placeholder */

static void pw_mask(char *out, size_t cap)
{
    size_t n = strlen(S.draft);
    if(n > cap - 1) n = cap - 1;
    memset(out, '*', n);
    out[n] = 0;
}

bool lz_wifi_pw_refresh(void)
{
    if(S.view != LZ_V_WIFI || !S.wifi_pw_mode || !g_pw_label || !S.draft[0]) return false;
    char mask[33]; pw_mask(mask, sizeof mask);
    lv_label_set_text(g_pw_label, mask);
    return true;
}

void lz_scr_wifi(lv_obj_t *root)
{
    g_pw_label = NULL;
    bool on = lz_wifi_enabled();
    bool pw = S.wifi_pw_mode;          /* while the dialog is open no row shows focus */
    int st = lz_wifi_status();
    const char *cur = lz_wifi_connected();
    char sub[48];
    if(!on) snprintf(sub, sizeof sub, "Off");
    else if(cur) snprintf(sub, sizeof sub, "Connected \xC2\xB7 %s", cur);
    else snprintf(sub, sizeof sub, "%s",
                  st == LZ_WIFI_SCANNING ? "Scanning..."
                  : st == LZ_WIFI_CONNECTING ? "Connecting..."
                  : st == LZ_WIFI_FAILED ? "Couldn't connect"
                  : "Select a network");

    lv_obj_t *body = lq_body(root, false);
    lq_header(root, "Wi-Fi", sub, true);   /* created right after the body so it draws on top of it */

    /* --- toggles: Wi-Fi (focus 0) + auto-connect (focus 1) --- */
    lv_obj_t *tg = lq_group(body);
    lv_obj_t *row = lq_row(tg, "Wi-Fi", NULL, !pw && S.focus == 0, false);
    lq_row_lead_tile(row, LZ_I_WIFI, LQ_TILE_BLUE);
    lq_row_toggle(row, on, false);
    lz_nav_track_lens(row, 0, LQ_R_ROW);

    row = lq_row(tg, "Auto-connect", NULL, !pw && S.focus == 1, false);
    lq_row_lead_tile(row, LZ_I_BOLT, LQ_TILE_AMBER);
    lq_row_toggle(row, lz_wifi_autoconnect(), false);
    lz_nav_track_lens(row, 1, LQ_R_ROW);

    if(!on) {
        const char *sv = lz_wifi_saved_ssid();
        char msg[80];
        if(sv) snprintf(msg, sizeof msg, "Saved: %s. Turn on Wi-Fi to connect.", sv);
        else   snprintf(msg, sizeof msg, "Turn on Wi-Fi to find networks.");
        lq_label(body, msg, LQ_F_META, LQ_INK_MUTED);
        lz_nav_set(1, 2, wifi_activate);
        return;
    }

    /* --- scanned networks --- */
    if(st == LZ_WIFI_FAILED)
        lq_label(body, "Couldn't connect - check the password", LQ_F_META, LQ_INK_DANGER);
    lq_section(body, "NETWORKS", NULL, LQ_INK_MUTED);
    lv_obj_t *ng = lq_group(body);
    const lz_wifi_net *nets;
    int n = lz_wifi_results(&nets);
    bool any_saved = false;
    for(int i = 0; i < n; i++) {
        bool isconn = cur && strcmp(cur, nets[i].ssid) == 0;
        bool saved  = lz_wifi_is_saved(nets[i].ssid);
        row = lq_row(ng, nets[i].ssid, NULL, !pw && S.focus == i + 2, false);
        lq_row_lead_tile(row, LZ_I_WIFI, isconn ? LQ_TILE_BLUE : LQ_TILE_SLATE);
        if(isconn)           lq_row_pill(row, "Connected", LQ_INK_MESH);
        else if(saved)       lq_row_value(row, "Saved");
        /* lock glyph lives in the 16px filled font, not the row tile set */
        if(nets[i].secure) { lv_obj_t *lk = lz_icon(row, LZ_I_LOCK, &lz_icons_16f, lq_ink(LQ_INK_MUTED)); lv_obj_set_style_text_opa(lk, lq_ink_opa(LQ_INK_MUTED), 0); }
        signal_bars(row, nets[i].rssi);
        /* long-press a remembered network to forget it (then re-tap to set a new password) */
        if(saved) { lv_obj_add_event_cb(row, wifi_forget_cb, LV_EVENT_LONG_PRESSED, NULL); any_saved = true; }
        lz_nav_track_lens(row, i + 2, LQ_R_ROW);
    }
    if(any_saved) lq_label(body, "Hold a saved network to forget it.", LQ_F_META, LQ_INK_MUTED);

    /* --- password dialog on top of the list (last, so it draws over everything) --- */
    if(pw) {
        lv_obj_t *card = lq_sheet(root, 240, 150);
        lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lq_tile(card, 26, LZ_I_WIFI, LQ_TILE_BLUE, NULL, false, 0, false);

        char title[48]; snprintf(title, sizeof title, "Join \"%s\"", S.wifi_pw_ssid);
        lq_label(card, title, LQ_F_HEAD, LQ_INK_PRIMARY);

        /* password field (masked) */
        lv_obj_t *field = lq_glass(card, LQ_GLASS_DARKER, LQ_R_CAPSULE);
        lv_obj_set_size(field, 210, 28);
        lv_obj_set_style_border_width(field, 2, 0);
        lv_obj_set_style_border_color(field, lq_ink(LQ_INK_MESH), 0);
        lv_obj_set_style_border_opa(field, LV_OPA_COVER, 0);
        lv_obj_set_flex_flow(field, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(field, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_left(field, 12, 0);
        lv_obj_set_style_pad_column(field, 2, 0);
        char mask[33]; pw_mask(mask, sizeof mask);
        bool empty = !S.draft[0];
        lv_obj_t *txt = lq_label(field, empty ? "Password" : mask, LQ_F_BODY,
                                 empty ? LQ_INK_MUTED : LQ_INK_PRIMARY);
        if(!empty) {
            g_pw_label = txt;
            lv_obj_t *caret = lv_obj_create(field);
            lv_obj_remove_style_all(caret);
            lv_obj_clear_flag(caret, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_set_size(caret, 2, 16);
            lv_obj_set_style_bg_color(caret, lq_ink(LQ_INK_MESH), 0);
            lv_obj_set_style_bg_opa(caret, LV_OPA_COVER, 0);
        }

        lq_label(card, "Type the password, then press Enter", LQ_F_META, LQ_INK_MUTED);

        /* Cancel / Join buttons (tappable) */
        lv_obj_t *btns = lv_obj_create(card);
        lv_obj_remove_style_all(btns);
        lv_obj_clear_flag(btns, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_width(btns, lv_pct(100));
        lv_obj_set_height(btns, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(btns, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(btns, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(btns, 8, 0);
        lv_obj_t *cancel = lq_button(btns, "Cancel", false, NULL, "Esc");
        lz_on_click(cancel, wifi_cancel_tap);
        lv_obj_t *join = lq_button(btns, "Join", true, NULL, "Enter");
        lz_on_click(join, wifi_connect_tap);

        lz_nav_set(1, 0, NULL);     /* keys handled by wifi_pw_key */
        return;
    }

    lz_nav_set(1, n + 2, wifi_activate);
}