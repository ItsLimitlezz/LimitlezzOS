/* Lock screen (Home is in scr_home.c) */
#include "../ui.h"
#include "../lq/lq.h"
#include "../lq/lq_fonts.h"
#include <stdio.h>
#include <string.h>

/* ===== Lock ===== */

static void lock_tap(void) { lz_ui_key(LZ_K_ENTER, 0); }  /* a tap or swipe anywhere unlocks */

/* lock-screen notification: tapping it opens the conversation directly (which
 * clears its unread, so the notification goes away after you view it) */
static lz_thread_rt *g_notif_t;
static void notif_tap(void) { if(g_notif_t) lz_open_convo(g_notif_t); }

/* small "#" tile or avatar for a thread (lock notification) */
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

static struct { lv_obj_t *clock, *date; uint32_t card; } L;

static void clock_text(char *out, size_t cap)        /* real time once synced, otherwise --:-- */
{
    lz_fmt_now(out, cap);
    out[strcspn(out, " ")] = 0;                      /* "10:23 AM" -> "10:23" */
}
static void date_text(char *out, size_t cap)
{
    lz_fmt_date(out, cap);
    if(!lz_svc_time_source()) snprintf(out, cap, "Time not set. Join Wi-Fi or use Settings");
    if(lz_svc_storage_note()) snprintf(out, cap, "%s", lz_svc_storage_note());
}
static uint32_t card_look(void)                      /* the notification and what is behind it */
{
    lz_thread_rt *t = lz_svc_top_unread();
    int n = lz_svc_unread_count();
    return lz_hash(t ? lz_hash(0, t, sizeof *t) : 0, &n, sizeof n);
}

bool lz_lock_live(void)
{
    if(card_look() != L.card) return false;
    char s[48];
    clock_text(s, sizeof s);
    lq_label_set(L.clock, s);
    date_text(s, sizeof s);
    lq_label_set(L.date, s);
    lq_status_live();
    return true;
}

void lz_scr_lock(lv_obj_t *root)
{
    lq_paint_root(root, LQ_WP_HOME);

    /* Full-screen "tap to unlock" layer as the BOTTOM child (a fresh object
     * each rebuild). Everything below is drawn on top of it, so the
     * notification card captures its own taps while a tap anywhere else
     * falls through to unlock: what only lies there must not be clickable. */
    lv_obj_t *unlock_layer = lz_box(root);
    lv_obj_set_size(unlock_layer, LZ_W, LZ_H);
    lv_obj_set_pos(unlock_layer, 0, 0);
    lz_on_click(unlock_layer, lock_tap);
    lz_on_swipe(unlock_layer, lock_tap);

    lq_status_row(root);

    /* big clock + date */
    char buf[48];
    clock_text(buf, sizeof buf);
    L.clock = lq_label(root, buf, LQ_F_CLOCK, LQ_INK_PRIMARY);
    lv_obj_align(L.clock, LV_ALIGN_TOP_MID, 0, 40);
    date_text(buf, sizeof buf);
    L.date = lq_label(root, buf, LQ_F_BODY, LQ_INK_PRIMARY);
    lv_obj_set_style_text_opa(L.date, 220, 0);
    lv_obj_align(L.date, LV_ALIGN_TOP_MID, 0, 100);

    /* newest unread as a glass notification; tap opens it (clears unread) */
    L.card = card_look();
    g_notif_t = lz_svc_top_unread();
    if(g_notif_t) {
        int more = lz_svc_unread_count() - 1;
        /* stacked cards peeking out underneath when more are waiting */
        for(int i = (more > 1 ? 2 : more); i >= 1; i--) {
            lv_obj_t *peek = lq_glass(root, LQ_GLASS_DARK, LQ_R_CARD);
            lv_obj_clear_flag(peek, LV_OBJ_FLAG_CLICKABLE);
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
        lz_on_swipe(card, lock_tap);

        if(more > 0) {
            char mb[20]; snprintf(mb, sizeof mb, "+%d more", more);
            lv_obj_t *ml = lq_label(root, mb, LQ_F_META, LQ_INK_MUTED);
            lv_obj_align(ml, LV_ALIGN_TOP_MID, 0, 185);
        }
    }

    /* unlock hint capsule: trackball dot + text */
    lv_obj_t *pill = lq_glass(root, LQ_GLASS_DARKER, LQ_R_CAPSULE);
    lv_obj_clear_flag(pill, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(pill, LV_SIZE_CONTENT, 19);
    lv_obj_set_style_pad_hor(pill, 9, 0);
    lv_obj_set_flex_flow(pill, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(pill, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(pill, 6, 0);
    lv_obj_t *ball = lq_keycap(pill, "");
    lv_obj_clear_flag(ball, LV_OBJ_FLAG_CLICKABLE);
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
