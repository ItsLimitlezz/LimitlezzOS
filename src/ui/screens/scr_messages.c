/* Messages (unified inbox: Direct/Channels tabs, network filter chips)
 * + Conversation (network-bound thread with tagged compose bar) */
#include "../ui.h"
#include "../lq/lq.h"
#include <stdio.h>
#include <string.h>

static lz_thread_rt *vis_threads[LZ_MAX_THREADS];
static int vis_thread_count;
static lv_obj_t *g_draft_label;
static lz_thread_rt *g_draft_thread;

static bool net_on(lz_net_t n) { return n == LZ_NET_MT ? S.net_mt : S.net_mc; }

static void draft_label_text(const lz_thread_rt *t, char *out, size_t cap, bool *has_draft)
{
    bool has = S.draft[0] != 0;
    if(has_draft) *has_draft = has;
    if(!has) {
        snprintf(out, cap, "Message %s...", t ? t->name : "thread");
        return;
    }

    snprintf(out, cap, "%s", S.draft);
    int maxw = LZ_W - 80;                    /* usable px inside the pill */
    lv_point_t sz;
    lv_txt_get_size(&sz, S.draft, LZ_F_SMALL, 0, 0, LV_COORD_MAX, 0);
    if(sz.x <= maxw) return;

    int start = 0;
    while(S.draft[start]) {
        lv_txt_get_size(&sz, S.draft + start, LZ_F_SMALL, 0, 0, LV_COORD_MAX, 0);
        if(sz.x <= maxw - 12) break;          /* leave room for the ellipsis */
        start++;
    }
    snprintf(out, cap, "...%s", S.draft + start);
}

bool lz_convo_draft_refresh(void)
{
    if(S.view != LZ_V_CONVO || !g_draft_label || !g_draft_thread) return false;
    char shown[LZ_DRAFT_MAX + 16];
    bool has_draft = false;
    draft_label_text(g_draft_thread, shown, sizeof shown, &has_draft);
    lv_label_set_text(g_draft_label, shown);
    lv_obj_set_style_text_color(g_draft_label,
                                has_draft ? LZ_TEXT : lv_color_hex(0x6B727B), 0);
    return true;
}

static bool filter_match(lz_net_t n)
{
    return S.msg_filter == LZ_FILT_ALL ||
           (S.msg_filter == LZ_FILT_MT && n == LZ_NET_MT) ||
           (S.msg_filter == LZ_FILT_MC && n == LZ_NET_MC);
}

void lz_open_convo(lz_thread_rt *t)
{
    if(!t) return;                       /* thread table full: stay put */
    S.convo = t;
    S.draft[0] = 0;
    lz_svc_open_thread(t);
    lz_go(LZ_V_CONVO);
}

static void messages_activate(int idx)
{
    if(idx >= 0 && idx < vis_thread_count) lz_open_convo(vis_threads[idx]);
}

static void tap_tab_dms(void)      { if(S.msg_tab != LZ_TAB_DMS)      { S.msg_tab = LZ_TAB_DMS;      S.focus = 0; lz_rebuild(); } }
static void tap_tab_channels(void) { if(S.msg_tab != LZ_TAB_CHANNELS) { S.msg_tab = LZ_TAB_CHANNELS; S.focus = 0; lz_rebuild(); } }
static void tap_filter_all(void)   { S.msg_filter = LZ_FILT_ALL; S.focus = 0; lz_rebuild(); }
static void tap_filter_mt(void)    { S.msg_filter = LZ_FILT_MT;  S.focus = 0; lz_rebuild(); }
static void tap_filter_mc(void)    { S.msg_filter = LZ_FILT_MC;  S.focus = 0; lz_rebuild(); }
static void tap_compose(void)      { lz_go(LZ_V_CONTACTS); }
static void tap_send(void)         { lz_ui_key(LZ_K_ENTER, 0); }

/* open a node's profile (contact detail) — from there you can Message or
 * Add to contacts. Deferred so we don't navigate inside an LVGL event. */
static void open_profile_async(void *p)
{
    lz_node_rt *n = (lz_node_rt *)p;
    if(n) { S.contact_sel = n; lz_go(LZ_V_CONTACT); lz_rebuild(); }
}
/* long-press an incoming channel message -> open the sender's profile. The
 * bubble text is "SHORT: message"; we recover the sender by short code. */
static void channel_longpress_cb(lv_event_t *e)
{
    lv_obj_t *bub = lv_event_get_target(e);
    lv_obj_t *lbl = lv_obj_get_child(bub, 0);
    if(!lbl) return;
    const char *txt = lv_label_get_text(lbl);
    char sc[8]; int i = 0;
    while(txt[i] && txt[i] != ':' && txt[i] != ' ' && i < (int)sizeof sc - 1) { sc[i] = txt[i]; i++; }
    sc[i] = 0;
    lz_node_rt *n = lz_svc_node_by_shortcode(sc);
    if(n) lv_async_call(open_profile_async, n);
}
/* tap the name in a DM's header -> open that contact's profile */
static void convo_header_cb(lv_event_t *e)
{
    lz_node_rt *n = (lz_node_rt *)lv_event_get_user_data(e);
    if(n) lv_async_call(open_profile_async, n);
}
/* long-press a failed (red) sent bubble -> resend it */
static void resend_async(void *p) { if(lz_svc_resend((int)(intptr_t)p)) lz_rebuild(); }
static void resend_cb(lv_event_t *e)
{
    lv_async_call(resend_async, lv_event_get_user_data(e));
}

/* long-press a chat row -> silence/unsilence it (no notification, no badge) */
static void mute_async(void *p) { lz_svc_toggle_mute((lz_thread_rt *)p); lz_rebuild(); }
static void mute_longpress_cb(lv_event_t *e)
{
    /* swallow the rest of this press so lifting the finger doesn't ALSO fire a
     * click and open the chat — you mute on hold, then tap again to enter */
    lv_indev_t *ind = lv_indev_get_act();
    if(ind) lv_indev_wait_release(ind);
    lv_async_call(mute_async, lv_event_get_user_data(e));
}

/* a small crescent "moon" = silenced (iOS cue): a muted disc with a
 * glass-dark cut-out offset to the top right */
static void mute_moon(lv_obj_t *parent)
{
    lv_obj_t *wrap = lz_box(parent);
    lv_obj_set_size(wrap, 10, 10);
    lv_obj_t *full = lz_dot(wrap, 9, lq_ink(LQ_INK_MUTED));
    lv_obj_center(full);
    lv_obj_t *cut = lz_dot(wrap, 7, LQ_C_GLASS_DARK);
    lv_obj_align(cut, LV_ALIGN_TOP_RIGHT, 1, -1);
}

static void net_note(lv_obj_t *body)
{
    if(S.msg_filter != LZ_FILT_ALL || (S.net_mt && S.net_mc)) return;
    char note[96];
    if(!LZ_MESHCORE_ENABLED && S.net_mt) {
        snprintf(note, sizeof note, "MeshCore is coming soon - Meshtastic only for now.");
    } else {
        const char *who = (!S.net_mt && !S.net_mc) ? "Meshtastic & MeshCore"
                          : !S.net_mt ? "Meshtastic" : "MeshCore";
        snprintf(note, sizeof note,
                 "%s disabled in Settings - conversations hidden, history kept.", who);
    }
    lv_obj_t *nb = lq_glass(body, LQ_GLASS_DARK, LQ_R_CARD);
    lv_obj_clear_flag(nb, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_width(nb, lv_pct(100));
    lv_obj_set_height(nb, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(nb, 8, 0);
    lv_obj_t *nl = lq_label(nb, note, LQ_F_META, LQ_INK_MUTED);
    lv_label_set_long_mode(nl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(nl, lv_pct(100));
}

void lz_scr_messages(lv_obj_t *root)
{
    lv_obj_t *body = lq_body(root, false);
    lv_obj_set_style_pad_top(body, LQ_CONTENT_Y + 26, 0);   /* room for the tab/chip strip */

    /* tab + chip strip, fixed under the header */
    lv_obj_t *strip = lz_box(root);
    lv_obj_set_size(strip, LZ_W - 2 * LQ_MARGIN_CONTENT, 20);
    lv_obj_set_pos(strip, LQ_MARGIN_CONTENT, LQ_CONTENT_Y);
    lv_obj_set_flex_flow(strip, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(strip, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(strip, 4, 0);
    static const char *const TABS[2] = { "Direct", "Channels" };
    lv_obj_t *seg = lq_segmented(strip, TABS, 2, S.msg_tab == LZ_TAB_DMS ? 0 : 1, NULL);
    lz_on_click(lv_obj_get_child(seg, 0), tap_tab_dms);       /* segments are seg's children */
    lz_on_click(lv_obj_get_child(seg, 1), tap_tab_channels);
    lv_obj_t *gap = lz_box(strip);
    lv_obj_set_size(gap, 1, 1);
    lv_obj_set_flex_grow(gap, 1);
    lz_on_click(lq_chip(strip, "All", S.msg_filter == LZ_FILT_ALL, LQ_NET_NONE, NULL), tap_filter_all);
    lz_on_click(lq_chip(strip, "Meshtastic", S.msg_filter == LZ_FILT_MT, LQ_NET_MT, NULL), tap_filter_mt);
    lv_obj_t *mc_chip = lq_chip(strip, "MeshCore", S.msg_filter == LZ_FILT_MC, LQ_NET_MC, NULL);
    if(LZ_MESHCORE_ENABLED) lz_on_click(mc_chip, tap_filter_mc);
    else lv_obj_set_style_opa(mc_chip, LV_OPA_70, 0);   /* locked, but still legible */

    bool dms = (S.msg_tab == LZ_TAB_DMS);
    int tn = lz_svc_thread_count_all();
    vis_thread_count = 0;
    for(int i = 0; i < tn; i++) {
        lz_thread_rt *th = lz_svc_thread_at(i);   /* newest-first */
        if(th->is_channel != !dms) continue;      /* DMs and channels live on separate tabs */
        if(filter_match(th->net)) vis_threads[vis_thread_count++] = th;
    }

    lv_obj_t *grp = vis_thread_count > 0 ? lq_group(body) : NULL;
    for(int i = 0; i < vis_thread_count; i++) {
        lz_thread_rt *t = vis_threads[i];
        char ago[8]; lz_fmt_ago(t->last_ts, ago, sizeof ago);
        lv_obj_t *row;
        if(dms) {
            row = lq_row(grp, t->name, t->last_text, i == S.focus, !net_on(t->net));
            char tag[2] = { t->name[0] ? t->name[0] : '?', 0 };
            lq_row_lead_avatar(row, tag, t->net == LZ_NET_MC ? LQ_NET_MC : LQ_NET_MT);
        } else {
            row = lq_row(grp, t->name, t->last_text[0] ? t->last_text : "Tap to open the channel",
                         i == S.focus, !net_on(t->net));
            lq_row_lead_tile(row, LZ_I_TAG, t->net == LZ_NET_MC ? LQ_TILE_AMBER : LQ_TILE_TEAL);
        }
        if(t->muted) mute_moon(row);   /* silenced: a crescent instead of the unread badge */
        lq_row_time_badge(row, t->last_ts ? ago : "", t->muted ? 0 : t->unread);
        lv_obj_add_event_cb(row, mute_longpress_cb, LV_EVENT_LONG_PRESSED, t); /* hold = silence */
        lz_nav_track(row, i);
    }
    if(dms) net_note(body);
    lz_nav_set(1, vis_thread_count, messages_activate);

    /* header last so it draws over the scrolling body */
    lv_obj_t *hdr = lq_header(root, "Messages", NULL, true);
    lv_obj_t *hr = lq_header_right(hdr);
    lq_circle_btn(hr, LQ_G_SEARCH, false);
    lz_on_click(lq_circle_btn(hr, LZ_I_EDIT, true), tap_compose);
}

/* ===== Conversation ===== */

void lz_scr_convo(lv_obj_t *root)
{
    g_draft_label = NULL;
    g_draft_thread = NULL;
    lz_thread_rt *t = S.convo;
    if(!t) t = lz_svc_thread_at(0);
    if(!t) return;
    lv_color_t net = lz_net_color(t->net);
    lv_obj_set_flex_flow(root, LV_FLEX_FLOW_COLUMN);

    /* nav bar: name + network tag */
    lv_obj_t *bar = lz_box(root);
    lv_obj_set_size(bar, LZ_W, LZ_NAVBAR_H);
    lv_obj_set_style_bg_color(bar, LZ_NAVBAR_BG, 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(bar, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(bar, 1, 0);
    lv_obj_set_style_border_color(bar, LZ_HAIRLINE, 0);
    lv_obj_t *chev = lz_icon(bar, LZ_I_CHEV_L, &lz_icons_18, LZ_TEXT_NAV);
    lv_obj_align(chev, LV_ALIGN_LEFT_MID, 5, 0);
    lv_obj_t *backhit = lz_box(bar);
    lv_obj_set_size(backhit, 64, LZ_NAVBAR_H);
    lv_obj_set_pos(backhit, 0, 0);
    lz_on_click(backhit, lz_back);
    lv_obj_t *name = lz_text(bar, t->name, LZ_F_BODY, lv_color_hex(0xF2F4F6));
    lv_obj_align(name, LV_ALIGN_TOP_MID, 0, 3);
    lv_obj_t *sub = lz_box(bar);
    lv_obj_set_size(sub, LV_SIZE_CONTENT, 10);
    lv_obj_set_flex_flow(sub, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(sub, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(sub, 4, 0);
    lz_dot(sub, 5, net);
    lz_text(sub, lz_net_name(t->net), LZ_F_SMALL, net);
    char pathb[24]; snprintf(pathb, sizeof pathb, "- %s", t->path);
    lz_text(sub, pathb, LZ_F_SMALL, LZ_TEXT_META);
    lv_obj_align(sub, LV_ALIGN_BOTTOM_MID, 0, -1);

    /* DM header is tappable -> the contact's profile (Message / Add contact).
     * Channels have no single peer, so only wire it for direct threads. */
    lz_node_rt *peer = (!t->is_channel && t->node_num != LZ_BROADCAST)
                       ? lz_svc_node_by_num(t->node_num) : NULL;
    if(peer) {
        lv_obj_t *hit = lz_box(bar);          /* transparent tap target over the name */
        lv_obj_set_size(hit, 184, LZ_NAVBAR_H);
        lv_obj_align(hit, LV_ALIGN_TOP_MID, 0, 0);
        lv_obj_add_flag(hit, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(hit, convo_header_cb, LV_EVENT_CLICKED, peer);
    }

    /* thread */
    lv_obj_t *body = lz_vflex(root);
    lv_obj_set_style_pad_all(body, 9, 0);
    lv_obj_set_style_pad_row(body, 6, 0);
    lz_nav_set_scroll(body);

    char cap[64];
    snprintf(cap, sizeof cap, "Encrypted - %s - %s", lz_net_name(t->net), t->addr);
    lv_obj_t *caption = lz_text(body, cap, LZ_F_SMALL, lv_color_hex(0x5E656E));
    lv_obj_set_width(caption, lv_pct(100));
    lv_obj_set_style_text_align(caption, LV_TEXT_ALIGN_CENTER, 0);

    const lz_msg_rt *msgs;
    int total = lz_svc_tail(&msgs);
    for(int i = 0; i < total; i++) {
        bool self = msgs[i].self;
        const char *txt = msgs[i].text;

        /* row spanning the width; justify the bubble cluster right for self
         * (outgoing) and left for incoming — the standard messenger layout */
        lv_obj_t *line = lz_box(body);
        lv_obj_set_width(line, lv_pct(100));
        lv_obj_set_height(line, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(line, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(line, self ? LV_FLEX_ALIGN_END : LV_FLEX_ALIGN_START,
                              LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

        lv_obj_t *col = lz_box(line);
        lv_obj_set_width(col, LV_SIZE_CONTENT);
        lv_obj_set_height(col, LV_SIZE_CONTENT);
        lv_obj_set_style_max_width(col, (LZ_W * 74) / 100, 0);
        lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(col, LV_FLEX_ALIGN_START,
                              self ? LV_FLEX_ALIGN_END : LV_FLEX_ALIGN_START,
                              LV_FLEX_ALIGN_START);
        lv_obj_set_style_pad_row(col, 2, 0);

        lv_obj_t *bub = lz_box(col);
        lv_obj_set_height(bub, LV_SIZE_CONTENT);
        lv_obj_set_width(bub, LV_SIZE_CONTENT);
        lv_obj_set_style_max_width(bub, (LZ_W * 74) / 100, 0);
        lv_obj_set_style_radius(bub, 13, 0);
        /* delivery status colors a sent DM bubble: green=sending, blue=delivered,
         * red=failed; channel/historical sent stay the default teal */
        lv_color_t bg = self ? LZ_SELF_BUBBLE : LZ_BUBBLE_IN;
        bool status_color = false;
        if(self) switch(msgs[i].status) {
            case LZ_MSG_SENDING:   bg = lv_color_hex(0x2E8B43); status_color = true; break;  /* green */
            case LZ_MSG_DELIVERED: bg = lv_color_hex(0x1E6FD0); status_color = true; break;  /* blue */
            case LZ_MSG_FAILED:    bg = lv_color_hex(0xC9402F); status_color = true; break;  /* red */
            default: break;
        }
        lv_obj_set_style_bg_color(bub, bg, 0);
        lv_obj_set_style_bg_opa(bub, LV_OPA_COVER, 0);
        lv_obj_set_style_pad_hor(bub, 9, 0);
        lv_obj_set_style_pad_ver(bub, 6, 0);
        lv_obj_t *bl = lz_text(bub, txt, LZ_F_BODY,
                               (self && status_color) ? lv_color_white()
                               : self ? LZ_ON_MINT : lv_color_hex(0xE3E7EC));
        /* LVGL 8 labels only wrap at a fixed width: measure, clamp, wrap */
        lv_point_t tsz;
        lv_txt_get_size(&tsz, txt, LZ_F_BODY, 0, 0, LV_COORD_MAX, 0);
        int maxw = (LZ_W * 74) / 100 - 18;
        if(tsz.x > maxw) {
            lv_label_set_long_mode(bl, LV_LABEL_LONG_WRAP);
            lv_obj_set_width(bl, maxw);
        }
        /* in a channel, long-press an incoming message to DM that person */
        if(t->is_channel && !self) {
            lv_obj_add_flag(bub, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(bub, channel_longpress_cb, LV_EVENT_LONG_PRESSED, NULL);
        }
        /* long-press a failed (red) sent bubble to resend it */
        if(self && msgs[i].status == LZ_MSG_FAILED &&
           msgs[i].retries < LZ_MSG_RETRY_MAX) {
            lv_obj_add_flag(bub, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(bub, resend_cb, LV_EVENT_LONG_PRESSED, (void *)(intptr_t)i);
        }

        /* status line under a sent DM bubble */
        char ts[16]; lz_fmt_hm(msgs[i].ts, ts, sizeof ts);
        char stbuf[24];
        const char *st = "";
        if(self) switch(msgs[i].status) {
            case LZ_MSG_SENDING:
                if(msgs[i].retries) {
                    snprintf(stbuf, sizeof stbuf, "  retrying %u/%u",
                             (unsigned)msgs[i].retries,
                             (unsigned)LZ_MSG_RETRY_MAX);
                    st = stbuf;
                } else {
                    st = "  sending";
                }
                break;
            case LZ_MSG_DELIVERED: st = "  delivered"; break;
            case LZ_MSG_FAILED:
                st = msgs[i].retries >= LZ_MSG_RETRY_MAX
                   ? "  failed - retry limit"
                   : msgs[i].fail_reason == LZ_FAIL_RADIO_SEND
                   ? "  failed - radio send"
                   : msgs[i].fail_reason == LZ_FAIL_ACK_TIMEOUT
                   ? "  failed - ack timeout"
                   : "  failed - hold to resend";
                break;
            default: break;
        }
        char tl[40]; snprintf(tl, sizeof tl, "%s%s", ts, st);
        lz_text(col, tl, LZ_F_SMALL, lv_color_hex(0x6B727B));
    }

    /* read-only thread (MeshCore in Stage 1, infrastructure): no composer */
    if(!t->messageable) {
        lv_obj_t *ro = lz_box(root);
        lv_obj_set_size(ro, LZ_W, 35);
        lv_obj_set_style_bg_color(ro, lv_color_hex(0x0F141B), 0);
        lv_obj_set_style_bg_opa(ro, LV_OPA_COVER, 0);
        lv_obj_set_style_border_side(ro, LV_BORDER_SIDE_TOP, 0);
        lv_obj_set_style_border_width(ro, 1, 0);
        lv_obj_set_style_border_color(ro, lv_color_hex(0x1A212A), 0);
        const char *msg = t->net == LZ_NET_MC
            ? "MeshCore replies arrive in a later update"
            : "This node can be observed, not messaged";
        lv_obj_t *rl = lz_text(ro, msg, LZ_F_SMALL, lv_color_hex(0x6B727B));
        lv_obj_center(rl);
        lz_nav_set(1, 0, NULL);
        return;
    }

    /* compose bar: a single iMessage-style pill with the send button inside it */
    lv_obj_t *compose = lz_box(root);
    lv_obj_set_size(compose, LZ_W, 42);
    lv_obj_set_style_bg_color(compose, lv_color_hex(0x0F141B), 0);
    lv_obj_set_style_bg_opa(compose, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(compose, LV_BORDER_SIDE_TOP, 0);
    lv_obj_set_style_border_width(compose, 1, 0);
    lv_obj_set_style_border_color(compose, lv_color_hex(0x1A212A), 0);

    /* the rounded text pill fills the bar with a small side margin */
    lv_obj_t *input = lz_box(compose);
    lv_obj_set_size(input, LZ_W - 16, 32);
    lv_obj_center(input);
    lv_obj_set_style_radius(input, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(input, lv_color_hex(0x191D24), 0);
    lv_obj_set_style_bg_opa(input, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(input, 1, 0);
    lv_obj_set_style_border_color(input, lv_color_hex(0x2A2F37), 0);

    g_draft_thread = t;
    g_draft_label = lz_text(input, "", LZ_F_SMALL, LZ_TEXT);
    lv_label_set_long_mode(g_draft_label, LV_LABEL_LONG_CLIP);
    lv_obj_set_width(g_draft_label, LZ_W - 16 - 44);   /* leave room for the send button */
    lv_obj_align(g_draft_label, LV_ALIGN_LEFT_MID, 13, 0);
    lz_convo_draft_refresh();

    /* send: a circular button INSIDE the pill at the right edge, with an up-arrow.
     * (The icon font has no up-arrow glyph, so draw it from two white lines.) */
    lv_obj_t *send = lz_box(input);
    lv_obj_set_size(send, 26, 26);
    lv_obj_set_style_radius(send, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(send, t->net == LZ_NET_MT ? LZ_SEND_MT : LZ_SEND_MC, 0);
    lv_obj_set_style_bg_opa(send, LV_OPA_COVER, 0);
    lv_obj_align(send, LV_ALIGN_RIGHT_MID, -3, 0);
    static lv_point_t arr_shaft[] = {{13, 19}, {13, 8}};         /* vertical stroke */
    static lv_point_t arr_head[]  = {{8, 13}, {13, 8}, {18, 13}}; /* chevron head   */
    lv_obj_t *shaft = lv_line_create(send);
    lv_line_set_points(shaft, arr_shaft, 2);
    lv_obj_set_style_line_width(shaft, 2, 0);
    lv_obj_set_style_line_color(shaft, lv_color_white(), 0);
    lv_obj_set_style_line_rounded(shaft, true, 0);
    lv_obj_t *head = lv_line_create(send);
    lv_line_set_points(head, arr_head, 3);
    lv_obj_set_style_line_width(head, 2, 0);
    lv_obj_set_style_line_color(head, lv_color_white(), 0);
    lv_obj_set_style_line_rounded(head, true, 0);
    lz_on_click(send, tap_send);

    lz_nav_set(1, 0, NULL);  /* no focusables: up/down scroll, Enter sends */
}
