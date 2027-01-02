/* Network stack managers: Meshtastic (cyan) and MeshCore (amber) */
#include "../ui.h"
#include "../lq/lq.h"
#include "../vlist.h"
#include "../../services/mt_channels.h"
#include "../../services/mt_position.h"
#include "../../services/mt_preset.h"
#include <stdio.h>
#include <string.h>

/* node list row metrics (fixed, for virtualization) */
#define MT_HEADER_ROWS 3
#define MT_HEADER_H    107  /* companion identity card, "Phone app" and the "NODES" section label */
#define MT_ROW_H       40
#define MT_STRIDE      40   /* flush rows inside one glass panel */

static lz_node_rt *vis_nodes[LZ_MAX_NODES];
static int vis_count;

static void open_contact(int idx)
{
    if(idx >= 0 && idx < vis_count) {
        S.contact_sel = vis_nodes[idx];
        lz_go(LZ_V_CONTACT);
    }
}

/* Channels: 0 = the public one, then the private ones, then "Add channel" */
static void channels_activate(int idx)
{
    const mt_channel_t *c = idx > 0 ? lz_chan_at(idx - 1) : NULL;
    if(idx == 0 || c) lz_open_channel(c ? c->id : 0, NULL);
    else lz_go(LZ_V_CHANNEL_ADD);
}

static uint32_t channels_look(void)
{
    uint32_t h = lz_chan_known() ? 1 : 2;
    for(int i = 0; lz_chan_at(i); i++) h = lz_hash(h, &lz_chan_at(i)->id, sizeof(uint32_t));
    return h;
}
static uint32_t g_channels_look;

/* Companion rows: idx 0 = USB serial companion, idx 1 = BLE companion, idx 2 = the
 * page about the phone app. Heard nodes follow at MT_HEADER_ROWS+. */
static void mt_nodes_activate(int idx)
{
    if(idx == 0) { lz_mtc_set_active(!lz_mtc_active()); lz_rebuild(); return; }
    if(idx == 1) { lz_ble_set_app(lz_ble_app() == LZ_BLE_MT ? LZ_BLE_OFF : LZ_BLE_MT); lz_rebuild(); return; }
    if(idx == 2) { S.phone_mc = false; lz_go(LZ_V_COMPANION); return; }
    open_contact(idx - MT_HEADER_ROWS);
}

/* MeshCore self-advertise (so other nodes discover us) and its phone app — only when
 * MeshCore is enabled. With it on, idx 0 = zero-hop, idx 1 = flood, idx 2 = the page about
 * the phone app, idx 3+ a heard node. With it off there are no such rows, so idx maps
 * straight to nodes. */
static const char *g_mc_note;   /* transient confirmation under the buttons */
static int mc_adv_rows(void) { return S.net_mc ? 3 : 0; }
static void mc_activate(int idx)
{
    int adv = mc_adv_rows();
    if(adv && (idx == 0 || idx == 1)) {
        bool flood = (idx == 1);
        bool ok = lz_backend_mc_advert_now(flood);
        g_mc_note = !ok ? "Advert failed (radio off?)"
                  : flood ? "Flood advert sent across the mesh"
                          : "Advert sent to neighbors";
        lz_rebuild();
        return;
    }
    if(adv && idx == 2) { S.phone_mc = true; lz_go(LZ_V_COMPANION); return; }
    open_contact(idx - adv);
}

static void tap_mt_nodes(void)    { if(S.mt_tab != 0) { S.mt_tab = 0; lz_nav_tab_changed(); } }
static void tap_mt_channels(void) { if(S.mt_tab != 1) { S.mt_tab = 1; lz_nav_tab_changed(); } }
static void tap_mc_contacts(void) { if(S.mc_tab != 0) { S.mc_tab = 0; lz_nav_tab_changed(); } }
static void tap_mc_rooms(void)    { if(S.mc_tab != 1) { S.mc_tab = 1; lz_nav_tab_changed(); } }

bool lz_networks_key(char c)
{
    if(S.view == LZ_V_MESHTASTIC) {
        if(c == 'n') { tap_mt_nodes(); return true; }
        if(c == 'c') { tap_mt_channels(); return true; }
    } else if(S.view == LZ_V_MESHCORE) {
        if(c == 'c') { tap_mc_contacts(); return true; }
        if(c == 'r') { tap_mc_rooms(); return true; }
    }
    return false;
}

/* one virtualized node row (built on demand by lz_vlist as it scrolls) */
static lv_obj_t *mt_node_row_cb(lv_obj_t *content, int index, int y, bool focused, void *ctx)
{
    (void)ctx;
    lz_node_rt *n = vis_nodes[index];
    char ago[8], meta[64], snrs[16];
    lz_fmt_ago(n->last_heard, ago, sizeof ago);
    snprintf(meta, sizeof meta, "%s \xC2\xB7 %s \xC2\xB7 %s", n->role,
             n->hw[0] ? n->hw : "-", ago);
    snprintf(snrs, sizeof snrs, "%+.1f SNR", (double)n->snr);

    lv_obj_t *row = lq_row(content, n->name, meta, focused, false);
    lv_obj_set_height(row, MT_ROW_H);
    lv_obj_set_y(row, y);
    lq_row_lead_avatar(row, n->shortcode, LQ_NET_MT);

    lv_obj_t *right = lq_obj(row);
    lv_obj_set_size(right, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(right, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(right, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    lq_label(right, snrs, LQ_F_ROW, LQ_INK_PRIMARY);
    char far[16];
    lq_label(right, lz_pos_to_short(n, far, sizeof far) ? far : n->dist, LQ_F_META, LQ_INK_MUTED);

    lq_row_chevron(row);
    lz_nav_track_lens(row, index + MT_HEADER_ROWS, LQ_R_ROW);   /* focus 0-2 are the companion rows */
    return row;
}

/* companion-mode header, drawn into the vlist content panel at the top:
 * focus 0 = USB serial companion, focus 1 = BLE companion, focus 2 = the page
 * about pairing, then the "NODES" section label above the heard-node list */
static void mt_companion_header(lv_obj_t *content)
{
    const lz_identity_t *me = lz_svc_identity();

    /* identity glass card: avatar + name line + USB/BLE toggle capsules */
    lv_obj_t *card = lq_glass(content, LQ_GLASS_DARK, LQ_R_CARD);
    lv_obj_add_flag(card, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_set_pos(card, 0, 0);
    lv_obj_set_width(card, lv_pct(100));
    lv_obj_set_height(card, 46);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_hor(card, 8, 0);
    lv_obj_set_style_pad_column(card, 6, 0);

    lq_avatar(card, me->short_name, LQ_NET_MT, 30);

    lv_obj_t *col = lq_obj(card);
    lv_obj_set_flex_grow(col, 1);
    lv_obj_set_height(col, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    char nm[56];
    snprintf(nm, sizeof nm, "%s \xC2\xB7 %s", me->long_name, me->short_name);
    lq_label(col, nm, LQ_F_ROW, LQ_INK_PRIMARY);
    char idline[48];
    snprintf(idline, sizeof idline, "%s \xC2\xB7 US \xC2\xB7 %s", me->id, mt_radio_name());
    lq_label(col, idline, LQ_F_META, LQ_INK_MUTED);

    /* two small glass capsules: companion toggles (focus 0 = USB, 1 = BLE) */
    lv_obj_t *usb = lq_glass(card, LQ_GLASS_DARKER, 13);
    lv_obj_set_size(usb, LV_SIZE_CONTENT, 24);
    lv_obj_set_flex_flow(usb, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(usb, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_hor(usb, 6, 0);
    lv_obj_set_style_pad_column(usb, 4, 0);
    lq_label(usb, "USB", LQ_F_META, LQ_INK_PRIMARY);
    lq_toggle(usb, lz_mtc_active(), false);
    lz_nav_track_lens(usb, 0, 13);

    lv_obj_t *ble = lq_glass(card, LQ_GLASS_DARKER, 13);
    lv_obj_set_size(ble, LV_SIZE_CONTENT, 24);
    lv_obj_set_flex_flow(ble, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ble, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_hor(ble, 6, 0);
    lv_obj_set_style_pad_column(ble, 4, 0);
    lq_label(ble, "BLE", LQ_F_META, LQ_INK_PRIMARY);
    lq_toggle(ble, lz_ble_app() == LZ_BLE_MT, false);
    lz_nav_track_lens(ble, 1, 13);

    if(S.focus == 0) lq_lens_target(usb, 13);
    if(S.focus == 1) lq_lens_target(ble, 13);

    lv_obj_t *app = lq_group(content);
    lv_obj_add_flag(app, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_set_pos(app, 0, 50);
    lv_obj_t *r = lq_row(app, "Phone app", NULL, S.focus == 2, false);
    lq_row_value(r, lz_companion_phones());
    lq_row_chevron(r);
    lz_nav_track_lens(r, 2, LQ_R_ROW);

    /* section label above the heard-node list */
    char heard_str[16];
    snprintf(heard_str, sizeof heard_str, "%d HEARD", vis_count);
    lv_obj_t *sec = lq_section(content, "NODES", heard_str, LQ_INK_MUTED);
    lv_obj_add_flag(sec, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_set_pos(sec, 0, 85);
}

/* ===== the nodes of the list that is open ===== */

static bool listed(const lz_node_rt *n)
{
    if(S.view == LZ_V_MESHTASTIC) return n->net == LZ_NET_MT && n->num != lz_svc_identity()->num;
    return n->net == LZ_NET_MC && (strcmp(n->role, "Room") == 0) == (S.mc_tab == 1);
}

static void find_nodes(void)
{
    const lz_node_rt *nodes;
    int nn = lz_svc_nodes(&nodes);
    vis_count = 0;
    for(int i = 0; i < nn; i++) if(listed(&nodes[i])) vis_nodes[vis_count++] = (lz_node_rt *)&nodes[i];
}

static uint32_t node_look(int index) { return lz_node_look(vis_nodes[index]); }

static int g_total;                  /* nodes of this network, a number in the header */

bool lz_networks_live(void)
{
    bool mt = S.view == LZ_V_MESHTASTIC;
    if(!mt && !LZ_MESHCORE_ENABLED) return true;
    if(lz_svc_node_count(mt ? LZ_NET_MT : LZ_NET_MC) != g_total) return false;
    if(mt && S.mt_tab == 1) return channels_look() == g_channels_look;
    const lz_node_rt *nodes;
    int nn = lz_svc_nodes(&nodes), k = 0;
    for(int i = 0; i < nn; i++)
        if(listed(&nodes[i]) && (k >= vis_count || vis_nodes[k++] != &nodes[i])) return false;
    if(k != vis_count) return false;
    lz_vlist_refresh();
    return true;
}

/* ===== Meshtastic ===== */

void lz_scr_meshtastic(lv_obj_t *root)
{
    lv_obj_t *body = lq_body(root, false);
    g_total = lz_svc_node_count(LZ_NET_MT);

    if(S.mt_tab == 0) {
        find_nodes();

        /* Virtualized: only the on-screen rows (+2 buffer above/below) are ever
         * built as LVGL objects, recycled in place as the list scrolls — so a
         * large mesh can't exhaust the object pool. focus 0-2 = companion rows. */
        lv_obj_t *content = lz_vlist(body, MT_HEADER_H + 2, vis_count, MT_STRIDE,
                                     MT_HEADER_ROWS, mt_node_row_cb, NULL, node_look);

        if(vis_count > 0) lz_vlist_panel(MT_HEADER_H, vis_count * MT_STRIDE + 4);

        mt_companion_header(content);
        lz_nav_set(1, vis_count + MT_HEADER_ROWS, mt_nodes_activate);
    } else {
        g_channels_look = channels_look();
        lv_obj_t *grp = lq_group(body);
        lv_obj_t *row = lq_row(grp, mt_radio_name(), "Public - everyone nearby can read it", S.focus == 0, false);
        lq_row_lead_tile(row, LZ_I_TAG, LQ_TILE_TEAL);
        lq_row_pill(row, "PRIMARY", LQ_INK_MESH);
        lq_row_chevron(row);
        lz_nav_track_lens(row, 0, LQ_R_ROW);
        int n = 1;
        const mt_channel_t *c;
        for(; (c = lz_chan_at(n - 1)) != NULL; n++) {
            bool open = lz_chan_is_open(c);
            row = lq_row(grp, lz_chan_name(c), open ? "Not private - its key is public" : "Private", S.focus == n, false);
            lq_row_lead_tile(row, open ? LZ_I_PUBLIC : LZ_I_KEY, open ? LQ_TILE_SLATE : LQ_TILE_CYAN);
            lq_row_chevron(row);
            lz_nav_track_lens(row, n, LQ_R_ROW);
        }
        if(lz_chan_known()) {
            bool full = n > MT_CHANNELS - 1;
            row = lq_row(grp, "Add channel", full ? "No room: 7 private channels at most" : "New, or join one", !full && S.focus == n, full);
            lq_row_lead_tile(row, LZ_I_EDIT, LQ_TILE_BLUE);
            lq_row_chevron(row);
            if(!full) lz_nav_track_lens(row, n++, LQ_R_ROW);
        } else lq_label(body, "Private channels need the SD card, and it cannot be read.", LQ_F_META, LQ_INK_MUTED);
        lz_nav_set(1, n, channels_activate);
    }

    /* header last so it draws over the scrolling body */
    int mt_n = (S.mt_tab == 0) ? vis_count : g_total;
    char sub[32];
    snprintf(sub, sizeof sub, "%s \xC2\xB7 %d nodes", S.net_mt ? "Online" : "Off", mt_n);
    lv_obj_t *hdr = lq_header(root, "Meshtastic", sub, true);
    lv_obj_t *hr = lq_header_right(hdr);
    static const char *const tabs[2] = { "Nodes", "Channels" };
    lv_obj_t *seg = lq_segmented(hr, tabs, 2, S.mt_tab, NULL);
    lz_on_click(lv_obj_get_child(seg, 0), tap_mt_nodes);   /* segments are seg's children */
    lz_on_click(lv_obj_get_child(seg, 1), tap_mt_channels);

    if(S.hints) { lq_hint_badge(lv_obj_get_child(seg, 0), "N", LV_ALIGN_CENTER); lq_hint_badge(lv_obj_get_child(seg, 1), "C", LV_ALIGN_CENTER); }
}

/* ===== MeshCore ===== */

/* "Coming soon" state: the single button lands on the Airtime split in Settings. */
static void mc_soon_activate(int idx) { (void)idx; lz_go_focus(LZ_V_SETTINGS, LZ_SET_AIRTIME); }

static int g_mc_inset;

/* one virtualized contact/room row; ctx = number of rows above the list */
static lv_obj_t *mc_node_row_cb(lv_obj_t *content, int index, int y, bool focused, void *ctx)
{
    lz_node_rt *n = vis_nodes[index];
    char ago[8]; lz_fmt_ago(n->last_heard, ago, sizeof ago);
    char meta[56], far[16];
    snprintf(meta, sizeof meta, "%s \xC2\xB7 %s \xC2\xB7 %s", n->role, lz_pos_to_short(n, far, sizeof far) ? far : n->dist, ago);
    lv_obj_t *row = lq_row(content, n->name, meta, focused, false);
    lv_obj_set_pos(row, g_mc_inset, y);
    lv_obj_set_width(row, LZ_W - 2 * (LQ_MARGIN_CONTENT + g_mc_inset));
    const char *ic = strcmp(n->role, "Repeater") == 0 ? LZ_I_ROUTER
                   : strcmp(n->role, "Room") == 0     ? LZ_I_FORUM
                   : strcmp(n->role, "Sensor") == 0   ? LZ_I_SENSORS
                                                      : LZ_I_PERSON;
    lq_row_lead_tile(row, ic, LQ_TILE_AMBER);
    bool online = strcmp(ago, "now") == 0 || strchr(ago, 'm') != NULL;
    lq_row_value(row, online ? "online" : ago);
    lz_nav_track_lens(row, index + (int)(intptr_t)ctx, LQ_R_ROW);   /* advert rows (if any) come first */
    return row;
}

void lz_scr_meshcore(lv_obj_t *root)
{
    if(!LZ_MESHCORE_ENABLED) {                 /* not receive-ready yet — Alpha */
        lv_obj_t *col = lq_obj(root);
        lv_obj_set_size(col, 320, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(col, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_row(col, 6, 0);
        lv_obj_align(col, LV_ALIGN_CENTER, 0, 14);

        lq_tile(col, 52, LZ_I_HUB, LQ_TILE_AMBER, NULL, false, 0, false);
        lq_label(col, "MeshCore is on the way", LQ_F_TITLE, LQ_INK_PRIMARY);
        lv_obj_t *body = lq_label(col,
            "Run MeshCore beside Meshtastic. The airtime scheduler will share "
            "the radio between both networks.", LQ_F_META, LQ_INK_MUTED);
        lv_obj_set_width(body, 260);
        lv_label_set_long_mode(body, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(body, LV_TEXT_ALIGN_CENTER, 0);

        lv_obj_t *b = lq_button(col, "Airtime settings", false, LZ_I_GRAPHIC_EQ, NULL);
        lz_nav_track_lens(b, 0, 13);
        if(S.focus == 0) lq_lens_target(b, 13);

        /* header last so it draws over the centered column */
        lq_header(root, "MeshCore", "In development", true);

        lz_nav_set(1, 1, mc_soon_activate);
        return;
    }

    lv_obj_t *body = lq_body(root, false);

    /* everything above the list; moves into the list's panel when there is one */
    lv_obj_t *head = lz_box(body);
    lv_obj_set_size(head, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(head, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(head, 5, 0);

    /* identity glass card: key tile + name/address column + node count */
    lv_obj_t *card = lq_glass(head, LQ_GLASS_DARK, LQ_R_CARD);
    lv_obj_set_width(card, lv_pct(100));
    lv_obj_set_height(card, 46);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_hor(card, 8, 0);
    lv_obj_set_style_pad_column(card, 6, 0);

    lq_tile(card, 30, LZ_I_KEY, LQ_TILE_AMBER, NULL, false, 0, false);

    lv_obj_t *colm = lq_obj(card);
    lv_obj_set_flex_grow(colm, 1);
    lv_obj_set_height(colm, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(colm, LV_FLEX_FLOW_COLUMN);
    char nm[56];
    snprintf(nm, sizeof nm, "%s \xC2\xB7 Companion", lz_svc_identity()->long_name);
    lq_label(colm, nm, LQ_F_ROW, LQ_INK_PRIMARY);
    char mcaddr[24]; lz_backend_mc_addr(mcaddr, sizeof mcaddr);
    lq_label(colm, mcaddr, LQ_F_META, LQ_INK_MUTED);

    g_total = lz_svc_node_count(LZ_NET_MC);
    char mcn[16]; snprintf(mcn, sizeof mcn, "%d contacts", g_total);
    lq_label(card, mcn, LQ_F_HEAD, LQ_INK_CORE);

    /* --- self-advertise and the phone app (only when MeshCore is enabled) --- */
    int adv = mc_adv_rows();
    if(adv) {
        const char *labels[2] = { "Advertise to neighbors", "Flood advert (whole mesh)" };
        const char *ics[2]    = { LZ_I_HUB, LZ_I_LAN };
        lv_obj_t *grp = lq_group(head);
        for(int b = 0; b < 2; b++) {
            lv_obj_t *row = lq_row(grp, labels[b], NULL, b == S.focus, false);
            lq_row_lead_tile(row, ics[b], LQ_TILE_AMBER);
            lz_nav_track_lens(row, b, LQ_R_ROW);
        }
        lv_obj_t *row = lq_row(grp, "Phone app", NULL, S.focus == 2, false);
        lq_row_lead_tile(row, LZ_I_CELL_TOWER, LQ_TILE_BLUE);
        lq_row_value(row, lz_companion_phones());
        lq_row_chevron(row);
        lz_nav_track_lens(row, 2, LQ_R_ROW);
        if(g_mc_note) lq_label(head, g_mc_note, LQ_F_META, LQ_INK_CORE);
    }

    find_nodes();

    lq_section(head, S.mc_tab == 1 ? "ROOMS" : "CONTACTS", NULL, LQ_INK_MUTED);

    /* Virtualized like the Meshtastic nodes: a busy mesh would otherwise build
     * hundreds of rows on every focus step and exhaust the object pool. */
    if(vis_count > 0) {
        /* rows sit in one panel, inset like in an lq_group() */
        const int stride = LQ_ROW_H2 + LQ_ROW_GAP;
        g_mc_inset = LQ_GROUP_PAD + lv_obj_get_style_border_width(card, 0);
        /* `head`: the card, the advert group, the note and the section label, 5 px apart */
        int top = 46 + 5 + 3 + lv_font_get_line_height(LQ_F_LABEL) + 5;
        if(adv) top += adv * LQ_ROW_H1 + (adv - 1) * LQ_ROW_GAP + 2 * g_mc_inset + 5;
        if(adv && g_mc_note) top += lv_font_get_line_height(LQ_F_META) + 5;
        int panel_h = vis_count * stride - LQ_ROW_GAP + 2 * g_mc_inset;
        lv_obj_add_flag(head, LV_OBJ_FLAG_HIDDEN);

        lv_obj_t *content = lz_vlist(body, top + g_mc_inset, vis_count, stride, adv,
                                     mc_node_row_cb, (void *)(intptr_t)adv, node_look);
        lz_vlist_panel(top, panel_h);

        lv_obj_set_parent(head, content);
        lv_obj_set_pos(head, 0, 0);
        lv_obj_clear_flag(head, LV_OBJ_FLAG_HIDDEN);
    }
    if(vis_count == 0) {
        const char *msg = !S.net_mc ? "MeshCore is off — enable it in Settings."
                        : S.mc_tab == 1 ? "No MeshCore rooms heard yet."
                        : "No MeshCore nodes heard yet — advertise to announce yourself.";
        lq_label(body, msg, LQ_F_META, LQ_INK_MUTED);
    }

    /* header last so it draws over the scrolling body */
    char sub[24];
    snprintf(sub, sizeof sub, "%s", S.net_mc ? "Online" : "Off");
    lv_obj_t *hdr = lq_header(root, "MeshCore", sub, true);
    lv_obj_t *hr = lq_header_right(hdr);
    static const char *const tabs[2] = { "Contacts", "Rooms" };
    lv_obj_t *seg = lq_segmented(hr, tabs, 2, S.mc_tab, NULL);
    lz_on_click(lv_obj_get_child(seg, 0), tap_mc_contacts);   /* segments are seg's children */
    lz_on_click(lv_obj_get_child(seg, 1), tap_mc_rooms);

    if(S.hints) { lq_hint_badge(lv_obj_get_child(seg, 0), "C", LV_ALIGN_CENTER); lq_hint_badge(lv_obj_get_child(seg, 1), "R", LV_ALIGN_CENTER); }

    lz_nav_set(1, vis_count + adv, mc_activate);
}
