/**
 * Liquid UI component gallery for the simulator: `program --gallery <dir>`
 * renders four pages of components in each look (Glass, Solid, Outdoor) as
 * BMPs, so component work can be checked against the mockups without the
 * screens being migrated yet.
 */
#include "../src/ui/ui.h"
#include "../src/ui/lq/lq.h"
#include <stdio.h>

static void page_home(lv_obj_t *root)
{
    lq_paint_root(root, LQ_WP_HOME);
    lq_status_row(root);

    lv_obj_t *w1 = lq_widget(root, 148, 66);
    lv_obj_set_pos(w1, 9, 31);
    lq_label(w1, "MESHTASTIC · LONGFAST", LQ_F_LABEL, LQ_INK_MESH_SOFT);
    lv_obj_t *hero = lv_obj_create(w1);
    lv_obj_remove_style_all(hero);
    lv_obj_set_size(hero, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(hero, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(hero, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    lv_obj_set_style_pad_column(hero, 4, 0);
    lq_label(hero, "5", LQ_F_HERO, LQ_INK_PRIMARY);
    lq_label(hero, "nodes nearby", LQ_F_BODY, LQ_INK_PRIMARY);
    lq_label(w1, "Best -7 SNR · Ava Reyes", LQ_F_META, LQ_INK_MUTED);

    lv_obj_t *w2 = lq_widget(root, 148, 66);
    lv_obj_set_pos(w2, 163, 31);
    lq_label(w2, "# LONGFAST", LQ_F_LABEL, LQ_INK_MESH_SOFT);
    lv_obj_t *msg = lq_label(w2, "9d4f anyone copy on the public channel?", LQ_F_BODY, LQ_INK_PRIMARY);
    lv_label_set_long_mode(msg, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(msg, lv_pct(100));
    lq_label(w2, "+2 more unread", LQ_F_META, LQ_INK_MUTED);

    lv_obj_t *apps = lv_obj_create(root);
    lv_obj_remove_style_all(apps);
    lv_obj_set_size(apps, 302, 64);
    lv_obj_set_pos(apps, 9, 104);
    lv_obj_set_flex_flow(apps, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(apps, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lq_tile(apps, LQ_TILE_GRID, LZ_I_STOREFRONT, LQ_TILE_PURPLE, "App Store", false, 0, false);
    lq_tile(apps, LQ_TILE_GRID, LZ_I_FOLDER, LQ_TILE_BLUE, "Files", false, 0, false);
    lq_tile(apps, LQ_TILE_GRID, LZ_I_THERMOSTAT, LQ_TILE_ORANGE, "Weather Mesh", false, 0, false);
    lq_tile(apps, LQ_TILE_GRID, LZ_I_LAN, LQ_TILE_AMBER, "MeshCore", false, 0, true);

    lv_obj_t *dock = lq_dock(root);
    lq_tile(dock, LQ_TILE_DOCK, LZ_I_FORUM, LQ_TILE_TEAL, "Messages", true, 2, false);
    lq_tile(dock, LQ_TILE_DOCK, LZ_I_HUB, LQ_TILE_CYAN, "Meshtastic", false, 0, false);
    lq_tile(dock, LQ_TILE_DOCK, LZ_I_GROUP, LQ_TILE_VIOLET, "Contacts", false, 0, false);
    lq_tile(dock, LQ_TILE_DOCK, LZ_I_SETTINGS, LQ_TILE_SLATE, "Settings", false, 0, false);
}

static void page_list(lv_obj_t *root)
{
    lq_paint_root(root, LQ_WP_APP);
    lv_obj_t *body = lq_body(root, false);

    lv_obj_t *bar = lv_obj_create(body);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(bar, 4, 0);
    static const char *const tabs[] = { "Direct", "Channels" };
    lq_segmented(bar, tabs, 2, 0, NULL);
    lq_chip(bar, "All", true, LQ_NET_NONE, NULL);
    lq_chip(bar, "Meshtastic", false, LQ_NET_MT, NULL);

    lq_section(body, "NETWORKS", "MESHTASTIC 100%", LQ_INK_MESH);
    lv_obj_t *g = lq_group(body);
    lv_obj_t *r = lq_row(g, "Meshtastic", "Node JESS · US · LongFast", true, false);
    lq_row_lead_tile(r, LZ_I_HUB, LQ_TILE_CYAN);
    lq_row_toggle(r, true, false);
    r = lq_row(g, "MeshCore", "Coming soon", false, true);
    lq_row_lead_tile(r, LZ_I_LAN, LQ_TILE_AMBER);
    lq_row_toggle(r, false, true);

    lq_section(body, "CONVERSATIONS", NULL, LQ_INK_MUTED);
    g = lq_group(body);
    r = lq_row(g, "Limitlezz", "hey - testing MeshCore DM, you read me?", false, false);
    lq_row_lead_avatar(r, "L", LQ_NET_MC);
    lq_row_time_badge(r, "now", 1);
    r = lq_row(g, "Wi-Fi", NULL, false, false);
    lq_row_lead_tile(r, LZ_I_WIFI, LQ_TILE_BLUE);
    lq_row_value(r, "Basecamp-2G");
    lq_row_chevron(r);

    lv_obj_t *h = lq_header(root, "Settings", NULL, false);
    lq_circle_btn(lq_header_right(h), LZ_I_SEARCH, false);
}

static void page_chat(lv_obj_t *root)
{
    lq_paint_root(root, LQ_WP_APP);
    lv_obj_t *body = lq_body(root, true);
    lq_bubble(body, "will do. radio check?", true, NULL, "10:00 AM", LQ_TICK_SENT);
    lq_bubble(body, "5 by 9, -7 SNR. see you at the ridge in 20", false, "AVA",
              "10:01 AM · 2 hops · -7 SNR", LQ_TICK_NONE);
    lq_bubble(body, "on my way up now", true, NULL, "10:23 AM · Acked via 2 hops", LQ_TICK_ACKED);

    lv_obj_t *qr = lv_obj_create(body);
    lv_obj_remove_style_all(qr);
    lv_obj_set_size(qr, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(qr, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(qr, 4, 0);
    lq_chip(qr, "Copy", false, LQ_NET_NONE, "1");
    lq_chip(qr, "On my way", false, LQ_NET_NONE, "2");
    lq_chip(qr, "Share position", false, LQ_NET_NONE, "3");

    lv_obj_t *h = lq_header(root, "Ava Reyes", "Meshtastic · 2 hops · -7 SNR", true);
    lq_avatar(lq_header_lead(h), "AVA", LQ_NET_MT, LQ_AVATAR);
    lq_circle_btn(lq_header_right(h), LZ_I_DESCRIPTION, false);
    lq_composer(root, "", "Message Ava Reyes...", 228);
}

static void page_controls(lv_obj_t *root)
{
    lq_paint_root(root, LQ_WP_APP);
    lv_obj_t *body = lq_body(root, false);
    lv_obj_t *row = lv_obj_create(body);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 6, 0);
    lv_obj_set_style_pad_row(row, 6, 0);
    lq_button(row, "Continue", true, NULL, "Ent");
    lq_button(row, "Back", false, LZ_I_CHEV_L, NULL);
    lq_keycap(row, "S");
    lq_toggle(row, true, false);
    lq_toggle(row, false, false);
    lq_ring(row, 40, 87, 5);
    lq_progress(body, 200, 62);
    lq_header(root, "Controls", "gallery", true);
    static const lq_hint_t hints[] = { { "R", "Reply" }, { "N", "New" }, { "Esc", "Back" } };
    lq_hintbar(root, hints, 3);
}

static void page_sheet(lv_obj_t *root)
{
    page_list(root);
    lq_lens_hide();                       /* focus belongs to the sheet */
    lv_obj_t *card = lq_sheet(root, 240, 120);
    lq_label(card, "Join Basecamp-2G", LQ_F_HEAD, LQ_INK_PRIMARY);
    lq_label(card, "Password", LQ_F_META, LQ_INK_MUTED);
    lv_obj_t *btns = lv_obj_create(card);
    lv_obj_remove_style_all(btns);
    lv_obj_set_size(btns, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(btns, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(btns, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(btns, 6, 0);
    lq_button(btns, "Cancel", false, NULL, "Esc");
    lq_button(btns, "Join", true, NULL, NULL);
}

typedef void (*page_fn)(lv_obj_t *);

int lq_gallery_shots(const char *dir, void (*write_bmp)(const char *))
{
    static const page_fn PAGES[] = { page_home, page_list, page_chat, page_controls, page_sheet };
    static const char *const NAMES[] = { "home", "list", "chat", "controls", "sheet" };
    static const char *const LOOKS[] = { "glass", "solid", "outdoor" };
    lv_obj_t *scr = lv_scr_act();
    char path[256];
    for(int look = 0; look < 3; look++) {
        for(unsigned p = 0; p < sizeof(PAGES) / sizeof(PAGES[0]); p++) {
            lq_lens_hide();
            lv_obj_clean(scr);
            lv_obj_remove_style_all(scr);
            lv_obj_set_size(scr, LZ_W, LZ_H);
            lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
            lq_set_look((lq_look_t)look);
            PAGES[p](scr);
            lv_obj_update_layout(scr);
            lq_lens_commit();
            snprintf(path, sizeof path, "%s/lq-%s-%s.bmp", dir, NAMES[p], LOOKS[look]);
            write_bmp(path);
            printf("wrote %s\n", path);
        }
    }
    lq_set_look(LQ_LOOK_GLASS);
    return 0;
}
