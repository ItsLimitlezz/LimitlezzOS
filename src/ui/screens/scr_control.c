/* Control Center (Space from Home): six quick-toggle tiles in a 2-column grid
 * + airtime / brightness / look cards in the right column. */
#include "../ui.h"
#include "../lq/lq.h"
#include "../../services/wifi.h"
#include <stdio.h>
#include <string.h>

static void control_activate(int f)
{
    switch(f) {
        case 0: S.net_mt = !S.net_mt; lz_apply_networks(); break;
        case 1: if(!LZ_MESHCORE_ENABLED) return;   /* MeshCore locked */
                S.net_mc = !S.net_mc; lz_apply_networks(); break;
        case 2: lz_wifi_set_enabled(!lz_wifi_enabled()); break;
        case 3: S.settings.gps = !S.settings.gps; break;
        case 4: S.settings.kb_light = (S.settings.kb_light + 1) % 3; break;
        case 5: S.settings.save = !S.settings.save; break;
        case 6: S.settings.bright = S.settings.bright < 25  ? 25
                                  : S.settings.bright < 50  ? 50
                                  : S.settings.bright < 75  ? 75
                                  : S.settings.bright < 100 ? 100 : 25;
                lz_apply_brightness(); break;
        case 7: S.settings.look = (S.settings.look + 1) % 3;
                lq_set_look((lq_look_t)S.settings.look); break;
        default: break;
    }
    lz_settings_save();
    lz_rebuild();
}

static void bright_drag(void) { S.focus = 6; control_activate(6); }

/* focus skips the MeshCore tile while it's locked (Stage 1) */
static bool control_skip(int f) { return f == 1 && !LZ_MESHCORE_ENABLED; }

static const char *const TILE_GLYPH[6] = {
    LZ_I_HUB, LZ_I_LAN, LZ_I_WIFI, LZ_I_LOCATION, LZ_I_KEY, LZ_I_BOLT,
};
static const char *const TILE_NAME[6] = {
    "Meshtastic", "MeshCore", "Wi-Fi", "GPS", "Key light", "Power save",
};

void lz_scr_control(lv_obj_t *root)
{
    lq_paint_root(root, LQ_WP_HOME);

    lv_obj_t *card = lq_glass(root, LQ_GLASS_DARKER, LQ_R_SHEET);
    lv_obj_set_pos(card, 6, 6);
    lv_obj_set_size(card, 308, 228);

    /* --- six toggle tiles (2-column grid, absolute placement) --- */
    for(int i = 0; i < 6; i++) {
        bool locked = (i == 1 && !LZ_MESHCORE_ENABLED);
        bool on;
        char state[48];
        switch(i) {
            case 0: on = S.net_mt;
                    if(on) snprintf(state, sizeof state, "%d nodes \xC2\xB7 on",
                                    lz_svc_node_count(LZ_NET_MT));
                    else   snprintf(state, sizeof state, "Off");
                    break;
            case 1: on = S.net_mc;
                    snprintf(state, sizeof state, "%s",
                             LZ_MESHCORE_ENABLED ? (on ? "On" : "Off") : "Coming soon");
                    break;
            case 2: on = lz_wifi_enabled();
                    snprintf(state, sizeof state, "%s",
                             lz_wifi_connected() ? lz_wifi_connected()
                                                 : (on ? "On" : "Off"));
                    break;
            case 3: on = S.settings.gps;
                    snprintf(state, sizeof state, "%s", on ? "On" : "Off");
                    break;
            case 4: on = S.settings.kb_light != 2;
                    snprintf(state, sizeof state, "%s",
                             S.settings.kb_light == 0 ? "Auto"
                             : S.settings.kb_light == 1 ? "On" : "Off");
                    break;
            default: on = S.settings.save;
                     snprintf(state, sizeof state, "%s", on ? "On" : "Off");
                     break;
        }

        lv_obj_t *tile;
        if(on && !locked) {
            tile = lq_obj(card);
            lv_obj_set_style_bg_color(tile, LQ_C_MESH, 0);
            lv_obj_set_style_bg_grad_color(tile, LQ_C_ACTION_A, 0);
            lv_obj_set_style_bg_grad_dir(tile, LV_GRAD_DIR_VER, 0);
            lv_obj_set_style_bg_opa(tile, 210, 0);
            lv_obj_set_style_border_width(tile, 1, 0);
            lv_obj_set_style_border_color(tile, LQ_C_WHITE, 0);
            lv_obj_set_style_border_opa(tile, 60, 0);
            lv_obj_set_style_radius(tile, LQ_R_CARD, 0);
        } else {
            tile = lq_glass(card, LQ_GLASS_LIGHT, LQ_R_CARD);
        }
        lv_obj_set_size(tile, 76, 56);
        lv_obj_set_pos(tile, 8 + (i % 2) * 82, 8 + (i / 2) * 62);
        if(locked) lv_obj_set_style_opa(tile, 115, 0);

        lv_obj_t *ic = lq_icon(tile, TILE_GLYPH[i], LQ_I_ROW, LQ_INK_PRIMARY);
        lv_obj_set_pos(ic, 8, 7);
        lv_obj_t *nm = lq_label(tile, TILE_NAME[i], LQ_F_HEAD, LQ_INK_PRIMARY);
        lv_obj_set_pos(nm, 8, 24);
        lv_obj_t *st = lq_label(tile, state, LQ_F_META, on ? LQ_INK_PRIMARY : LQ_INK_MUTED);
        lv_obj_set_pos(st, 8, 39);
        if(i == 2) {   /* SSIDs can be long: ellipsize instead of overflowing */
            lq_label_dots(st);
            lv_obj_set_width(st, 64);
        }
        if(S.focus == i) lq_lens_target(tile, LQ_R_CARD);
        lz_nav_track_lens(tile, i, LQ_R_CARD);
    }

    /* --- right column: airtime / brightness / look (x = 172, width 128) --- */

    /* airtime card: RX/TX split of the radio's airtime */
    lz_radio_stats_t rs;
    lz_svc_radio_stats(&rs);
    uint32_t total = rs.rx_count + rs.tx_count;
    int rx_pct = total ? (int)(rs.rx_count * 100 / total) : 0;
    int tx_pct = total ? 100 - rx_pct : 0;
    lv_obj_t *air = lq_glass(card, LQ_GLASS_DARK, LQ_R_CARD);
    lv_obj_set_size(air, 128, 52);
    lv_obj_set_pos(air, 172, 8);
    lv_obj_t *airt = lq_label(air, "AIRTIME", LQ_F_LABEL, LQ_INK_MUTED);
    lv_obj_set_pos(airt, 8, 6);
    lv_obj_t *livet = lq_label(air, "LIVE", LQ_F_LABEL, LQ_INK_MESH);
    lv_obj_align(livet, LV_ALIGN_TOP_RIGHT, -8, 6);

    char uv[16];
    lv_obj_t *rxl = lq_label(air, "RX", LQ_F_META, LQ_INK_PRIMARY);
    lv_obj_set_pos(rxl, 8, 20);
    lv_obj_t *rxp = lq_progress(air, 60, rx_pct);
    lv_obj_set_pos(rxp, 30, 25);
    snprintf(uv, sizeof uv, "%.1f%%", (double)rs.util_pct * rx_pct / 100.0);
    lv_obj_t *rxv = lq_label(air, uv, LQ_F_META, LQ_INK_MUTED);
    lv_obj_align(rxv, LV_ALIGN_TOP_RIGHT, -8, 20);

    lv_obj_t *txl = lq_label(air, "TX", LQ_F_META, LQ_INK_PRIMARY);
    lv_obj_set_pos(txl, 8, 34);
    lv_obj_t *txp = lq_progress(air, 60, tx_pct);
    lv_obj_set_pos(txp, 30, 39);
    snprintf(uv, sizeof uv, "%.1f%%", (double)rs.util_pct * tx_pct / 100.0);
    lv_obj_t *txv = lq_label(air, uv, LQ_F_META, LQ_INK_MUTED);
    lv_obj_align(txv, LV_ALIGN_TOP_RIGHT, -8, 34);

    /* brightness card */
    lv_obj_t *bc = lq_glass(card, LQ_GLASS_DARK, LQ_R_CARD);
    lv_obj_set_size(bc, 128, 40);
    lv_obj_set_pos(bc, 172, 66);
    lv_obj_t *bic = lq_icon(bc, LZ_I_BRIGHTNESS, LQ_I_ROW, LQ_INK_PRIMARY);
    lv_obj_set_pos(bic, 8, 5);
    lv_obj_t *bil = lq_label(bc, "Brightness", LQ_F_ROW, LQ_INK_PRIMARY);
    lv_obj_set_pos(bil, 26, 5);
    lv_obj_t *bpr = lq_progress(bc, 112, S.settings.bright);
    lv_obj_set_pos(bpr, 8, 27);
    if(S.focus == 6) lq_lens_target(bc, LQ_R_CARD);
    lz_nav_track_lens(bc, 6, LQ_R_CARD);
    lz_on_swipe(bc, bright_drag);            /* it looks like a slider: a drag is one step, like a tap */

    /* look card */
    lv_obj_t *lc = lq_glass(card, LQ_GLASS_DARK, LQ_R_CARD);
    lv_obj_set_size(lc, 128, 52);
    lv_obj_set_pos(lc, 172, 112);
    lv_obj_t *lkl = lq_label(lc, "Look", LQ_F_ROW, LQ_INK_PRIMARY);
    lv_obj_set_pos(lkl, 8, 5);
    static const char *const LOOKS[3] = { "Glass", "Solid", "Outdoor" };
    lv_obj_t *seg = lq_segmented(lc, LOOKS, 3, S.settings.look, NULL);
    lv_obj_set_pos(seg, 6, 24);
    lv_obj_set_width(seg, 116);
    for(uint32_t k = 0; k < lv_obj_get_child_cnt(seg); k++) {   /* 3 segments in 116 px */
        lv_obj_t *s = lv_obj_get_child(seg, k);
        lv_obj_set_style_pad_left(s, 3, 0);
        lv_obj_set_style_pad_right(s, 3, 0);
        lv_obj_set_flex_grow(s, 1);
    }
    if(S.focus == 7) lq_lens_target(lc, LQ_R_CARD);
    lz_nav_track_lens(lc, 7, LQ_R_CARD);

    /* hint bar on top of everything, created last */
    static const lq_hint_t H[2] = { { "Space", "Toggle" }, { "Esc", "Close" } };
    lq_hintbar(root, H, 2);

    lz_nav_set(2, 8, control_activate);
    lz_nav_set_skip(control_skip);
}