/* First-boot onboarding (master spec §5): three screens, under a minute, zero
 * jargon. Screen 1 captures the Meshtastic long name, screen 2 the short tag,
 * screen 3 the networks — then it drops into the unified inbox. The name is
 * used on both networks; on hardware it's broadcast as the node's User info.
 * Painted with the liquid-glass kit (lq.h). */
#include "../ui.h"
#include "../lq/lq.h"
#include <stdio.h>
#include <string.h>

static void net_toggle_mt(void) { S.net_mt = !S.net_mt; lz_apply_networks(); lz_settings_save(); lz_rebuild(); }
static void net_toggle_mc(void)
{
    if(!LZ_MESHCORE_ENABLED) return;
    S.net_mc = !S.net_mc;
    lz_apply_networks();
    lz_settings_save();
    lz_rebuild();
}
static void step_continue(void) { lz_onboard_advance(); }

/* step-2 focus engine: Enter on a network row toggles it, Enter on Continue advances */
static void onboard_net_activate(int idx)
{
    if(idx == 0) net_toggle_mt();
    else if(idx == 1) net_toggle_mc();
    else step_continue();
}

static void onboard_back_tap(void) { lz_ui_key(LZ_K_BACK, 0); }

/* transparent, size-content flex row; the kit's building block */
static lv_obj_t *plain_row(lv_obj_t *parent)
{
    lv_obj_t *r = lv_obj_create(parent);
    lv_obj_remove_style_all(r);
    lv_obj_clear_flag(r, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(r, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(r, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(r, 7, 0);
    return r;
}

/* progress dots: wide pill = current, mesh dot = done, faint dot = upcoming */
static void onboard_dots(lv_obj_t *col)
{
    lv_obj_t *dots = plain_row(col);
    lv_obj_set_style_pad_column(dots, 4, 0);
    for(int i = 0; i < 4; i++) {
        lv_obj_t *d = lv_obj_create(dots);
        lv_obj_remove_style_all(d);
        lv_obj_clear_flag(d, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
        if(i == S.ob_step) {
            lv_obj_set_size(d, 14, 4);
            lv_obj_set_style_bg_color(d, lq_ink(LQ_INK_PRIMARY), 0);
            lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
        } else {
            lv_obj_set_size(d, 4, 4);
            lv_obj_set_style_bg_color(d, i < S.ob_step ? lq_ink(LQ_INK_MESH) : lq_ink(LQ_INK_MUTED), 0);
            lv_obj_set_style_bg_opa(d, i < S.ob_step ? LV_OPA_COVER : 90, 0);
        }
    }
}

static void onboard_title(lv_obj_t *col, const char *txt)
{
    lq_label(col, txt, LQ_F_TITLE, LQ_INK_PRIMARY);
}

static void onboard_sub(lv_obj_t *col, const char *txt)
{
    lv_obj_t *l = lq_label(col, txt, LQ_F_META, LQ_INK_MUTED);
    lv_obj_set_width(l, lv_pct(100));
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
}

/* a glass capsule text field: draft (or placeholder) + mesh caret when filled */
static lv_obj_t *text_field(lv_obj_t *parent, const char *value, const char *placeholder, int w)
{
    lv_obj_t *field = lq_glass(parent, LQ_GLASS_DARKER, LQ_R_CAPSULE);
    lv_obj_set_size(field, w, 30);
    lv_obj_set_style_border_width(field, 2, 0);
    lv_obj_set_style_border_color(field, lq_ink(LQ_INK_MESH), 0);
    lv_obj_set_style_border_opa(field, LV_OPA_COVER, 0);
    lv_obj_set_flex_flow(field, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(field, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(field, 2, 0);
    bool empty = !value[0];
    lv_obj_t *txt = lq_label(field, empty ? placeholder : value, LQ_F_HEAD,
                             empty ? LQ_INK_MUTED : LQ_INK_PRIMARY);
    if(!empty) {
        lv_obj_t *caret = lv_obj_create(field);
        lv_obj_remove_style_all(caret);
        lv_obj_clear_flag(caret, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(caret, 2, 18);
        lv_obj_set_style_bg_color(caret, lq_ink(LQ_INK_MESH), 0);
        lv_obj_set_style_bg_opa(caret, LV_OPA_COVER, 0);
    }
    return txt;
}

static lv_obj_t *g_name_label;   /* typed name on step 0, NULL while it shows the placeholder */

bool lz_onboard_name_refresh(void)
{
    if(S.view != LZ_V_ONBOARD || S.ob_step != 0 || !g_name_label || !S.draft[0]) return false;
    lv_label_set_text(g_name_label, S.draft);
    return true;
}

void lz_scr_onboard(lv_obj_t *root)
{
    g_name_label = NULL;
    /* root is shared with other screens (the hint bar aligns to its bottom),
     * so all step content goes in its own centered column here. */
    lv_obj_t *col = lv_obj_create(root);
    lv_obj_remove_style_all(col);
    lv_obj_clear_flag(col, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(col, 320, 214);
    lv_obj_set_pos(col, 0, 0);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(col, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_hor(col, 16, 0);
    lv_obj_set_style_pad_row(col, 7, 0);

    if(S.ob_step == 0) {
        static const lq_hint_t HINTS[2] = { { "Enter", "Next" }, { "Esc", "Back" } };
        onboard_dots(col);
        onboard_title(col, "What should people call you?");
        onboard_sub(col, "Your name on the mesh, shown to everyone nearby.");
        lv_obj_t *txt = text_field(col, S.draft, "Type your name", 190);
        if(S.draft[0]) g_name_label = txt;
        lv_obj_t *b = lq_button(col, "Continue", true, NULL, "Enter");
        lz_on_click(b, step_continue);
        lq_hintbar(root, HINTS, 2);
        lz_nav_set(1, 0, NULL);
    } else if(S.ob_step == 1) {
        static const lq_hint_t HINTS[2] = { { "Enter", "Next" }, { "Esc", "Back" } };
        onboard_dots(col);
        onboard_title(col, "Pick a short tag");
        onboard_sub(col, "Up to 4 letters. Your callsign on the map.");

        lv_obj_t *r = plain_row(col);
        text_field(r, S.draft, "TAG", 100);
        /* identity pill: avatar + how the name will appear on the mesh */
        lv_obj_t *p = lq_glass(r, LQ_GLASS_LIGHT, LQ_R_CAPSULE);
        lv_obj_set_size(p, LV_SIZE_CONTENT, 30);
        lv_obj_set_flex_flow(p, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(p, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_left(p, 4, 0);
        lv_obj_set_style_pad_right(p, 10, 0);
        lv_obj_set_style_pad_column(p, 5, 0);
        lq_avatar(p, S.draft[0] ? S.draft : "?", LQ_NET_MT, 22);
        lv_obj_t *c = lv_obj_create(p);
        lv_obj_remove_style_all(c);
        lv_obj_clear_flag(c, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_width(c, LV_SIZE_CONTENT);
        lv_obj_set_height(c, LV_SIZE_CONTENT);
        lq_label(c, S.ob_long, LQ_F_ROW, LQ_INK_PRIMARY);
        lq_label(c, "How you appear", LQ_F_META, LQ_INK_MUTED);

        lv_obj_t *btns = plain_row(col);
        lv_obj_t *back = lq_button(btns, "Back", false, NULL, NULL);
        lz_on_click(back, onboard_back_tap);
        lv_obj_t *cont = lq_button(btns, "Continue", true, NULL, "Enter");
        lz_on_click(cont, step_continue);

        lq_hintbar(root, HINTS, 2);
        lz_nav_set(1, 0, NULL);
    } else if(S.ob_step == 2) {
        static const lq_hint_t HINTS[2] = { { "Enter", "Select" }, { "Esc", "Back" } };
        onboard_dots(col);
        onboard_title(col, "Which networks?");
        onboard_sub(col, "Leave both on unless you know otherwise.");

        lv_obj_t *g = lq_group(col);
        lv_obj_set_width(g, 250);
        lv_obj_t *row = lq_row(g, "Meshtastic", "US \xC2\xB7 LongFast \xC2\xB7 ready", S.focus == 0, false);
        lq_row_lead_tile(row, LZ_I_HUB, LQ_TILE_TEAL);
        lq_row_toggle(row, S.net_mt, false);
        lz_nav_track_lens(row, 0, LQ_R_ROW);

        bool locked = !LZ_MESHCORE_ENABLED;
        row = lq_row(g, "MeshCore", locked ? "Coming soon" : "Ready", S.focus == 1, locked);
        lq_row_lead_tile(row, LZ_I_LAN, LQ_TILE_AMBER);
        lq_row_toggle(row, S.net_mc, locked);
        lz_nav_track_lens(row, 1, LQ_R_ROW);

        lv_obj_t *b = lq_button(col, "Continue", true, NULL, "Enter");
        lz_on_click(b, step_continue);
        lz_nav_track_lens(b, 2, LQ_R_CAPSULE);
        if(S.focus == 2) lq_lens_target(b, LQ_R_CAPSULE);

        lq_hintbar(root, HINTS, 2);
        lz_nav_set(1, 3, onboard_net_activate);
    } else {
        static const lq_hint_t HINTS[2] = { { "Enter", "Start" }, { "Esc", "Back" } };
        onboard_dots(col);

        /* radar: concentric mesh rings, bright hub, three nearby-node blips */
        lv_obj_t *radar = lv_obj_create(col);
        lv_obj_remove_style_all(radar);
        lv_obj_clear_flag(radar, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(radar, 64, 64);
        static const lv_coord_t ring[3] = { 64, 42, 20 };
        for(int i = 0; i < 3; i++) {
            lv_obj_t *c = lv_obj_create(radar);
            lv_obj_remove_style_all(c);
            lv_obj_clear_flag(c, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_set_size(c, ring[i], ring[i]);
            lv_obj_set_style_radius(c, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_opa(c, 0, 0);
            lv_obj_set_style_border_width(c, 1, 0);
            lv_obj_set_style_border_color(c, lq_ink(LQ_INK_MESH), 0);
            lv_obj_set_style_border_opa(c, 70, 0);
            lv_obj_center(c);
        }
        lv_obj_t *hub = lv_obj_create(radar);
        lv_obj_remove_style_all(hub);
        lv_obj_clear_flag(hub, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(hub, 6, 6);
        lv_obj_set_style_radius(hub, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(hub, lq_ink(LQ_INK_PRIMARY), 0);
        lv_obj_set_style_bg_opa(hub, LV_OPA_COVER, 0);
        lv_obj_center(hub);
        static const lv_coord_t blip[3][2] = { { 8, 14 }, { 50, 20 }, { 40, 52 } };
        for(int i = 0; i < 3; i++) {
            lv_obj_t *d = lv_obj_create(radar);
            lv_obj_remove_style_all(d);
            lv_obj_clear_flag(d, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_set_size(d, 4, 4);
            lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(d, lq_ink(LQ_INK_MESH), 0);
            lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
            lv_obj_set_pos(d, blip[i][0], blip[i][1]);
        }

        onboard_title(col, "You're on the mesh.");
        char who[48]; snprintf(who, sizeof who, "%s \xC2\xB7 %s", S.ob_long, S.ob_short);
        lv_obj_t *r = plain_row(col);
        lq_label(r, who, LQ_F_BODY, LQ_INK_MUTED);
        int peers = lz_svc_node_count(LZ_NET_MT) + lz_svc_node_count(LZ_NET_MC);
        if(peers > 0) {
            char near[40]; snprintf(near, sizeof near, "%d node%s nearby",
                                    peers, peers == 1 ? "" : "s");
            lq_chip(r, near, false, LQ_NET_MT, NULL);
        } else {
            lq_label(r, "Listening for nearby nodes...", LQ_F_META, LQ_INK_MUTED);
        }

        lv_obj_t *b = lq_button(col, "Start messaging", true, LZ_I_CHAT, "Enter");
        lz_on_click(b, step_continue);

        lq_hintbar(root, HINTS, 2);
        lz_nav_set(1, 0, NULL);   /* Enter handled by onboard_key -> advance/finish */
    }
}