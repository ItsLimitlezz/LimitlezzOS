/* Messages (unified inbox: Direct/Channels tabs, network filter chips)
 * + Conversation (network-bound thread with tagged compose bar) */
#include "../../services/mt_channels.h"
#include "../ui.h"
#include "../lq/lq.h"
#include "../lq/lz_emoji.h"
#include <stdio.h>
#include <string.h>

static lz_thread_rt *vis_threads[LZ_MAX_THREADS];
static int vis_thread_count;
static lv_obj_t *g_draft_label;
static lv_obj_t *g_left_label;
static lz_thread_rt *g_draft_thread;
static const char *const QUICK[3] = { "Copy", "On my way", "Share position" };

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
    int maxw = 180;                       /* usable px inside the pill */
    lv_point_t sz;
    lv_txt_get_size(&sz, S.draft, LQ_F_BODY, 0, 0, LV_COORD_MAX, 0);
    if(sz.x <= maxw) return;

    uint32_t start = 0;
    int w = sz.x;
    while(S.draft[start] && w > maxw - 12) {  /* leave room for the ellipsis */
        uint32_t next = start, cp = _lv_txt_encoded_next(S.draft, &next);
        w -= lv_font_get_glyph_width(LQ_F_BODY, cp, _lv_txt_encoded_next(S.draft + next, NULL));
        start = next;
    }
    snprintf(out, cap, "...%s", S.draft + start);
}

void lz_quick_fill(int i)
{
    if(i < 0 || i > 2 || S.draft[0]) return;
    snprintf(S.draft, LZ_DRAFT_MAX, "%s", QUICK[i]);
    if(!lz_convo_draft_refresh()) lz_rebuild();
}
static void quick_cb(lv_event_t *e) { if(!lz_press_slid()) lz_quick_fill((int)(intptr_t)lv_event_get_user_data(e)); }

bool lz_convo_draft_refresh(void)
{
    if(S.view != LZ_V_CONVO || !g_draft_label || !g_draft_thread) return false;
    char shown[LZ_DRAFT_MAX + 16];
    bool has_draft = false;
    draft_label_text(g_draft_thread, shown, sizeof shown, &has_draft);
    lv_label_set_text(g_draft_label, shown);
    lq_ink_t ink = has_draft ? LQ_INK_PRIMARY : LQ_INK_MUTED;
    lv_obj_set_style_text_color(g_draft_label, lq_ink(ink), 0);
    lv_obj_set_style_text_opa(g_draft_label, lq_ink_opa(ink), 0);
    if(g_left_label) lv_label_set_text_fmt(g_left_label, "%d left", (int)(LZ_DRAFT_MAX - 1 - strlen(S.draft)));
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

/* ---- emoji picker: over the quick replies, opened with the button left of the draft
 * or two rolls to the right ---- */
#define PICK_ROWS   (LZ_EMOJI_PICK_N / LZ_EMOJI_PICK_COLS)
#define PICK_CELL_W 30
#define PICK_CELL_H 27
static bool g_pick;
static int g_pick_at;            /* stays where it was: the same one again is one press */
static lv_obj_t *g_pick_panel;
static lv_obj_t *g_pick_cur;     /* what the lens is on */

void lz_convo_pick_close(void) { g_pick = false; }

static void pick_show(bool on)
{
    g_pick = on;
    lz_rebuild();
}
static void tap_pick(void) { pick_show(!g_pick); }

static void pick_insert(int i)
{
    char e[8];
    const size_t n = strlen(S.draft), add = (size_t)lz_emoji_pick_text(i, e);
    g_pick_at = i;
    if(n + add > LZ_DRAFT_MAX - 1) return;     /* no room: "N left" says why */
    memcpy(S.draft + n, e, add + 1);
    pick_show(false);
}

static void pick_place(void)
{
    const lv_coord_t in = 4 - lv_obj_get_style_border_width(g_pick_panel, 0);
    lv_obj_set_pos(g_pick_cur, in + g_pick_at % LZ_EMOJI_PICK_COLS * PICK_CELL_W, in + g_pick_at / LZ_EMOJI_PICK_COLS * PICK_CELL_H);
    lq_lens_target(g_pick_cur, LQ_R_ROW);
}
static void pick_move(int at)
{
    if(at == g_pick_at) return;
    g_pick_at = at;
    pick_place();
    lv_obj_update_layout(g_pick_panel);
    lq_lens_flush();
}

/* the lens goes to the finger, and lifting it there takes that one */
static void pick_cb(lv_event_t *e)
{
    lv_point_t p;
    lv_area_t a;
    lv_indev_get_point(lv_indev_get_act(), &p);
    lv_obj_get_coords(g_pick_panel, &a);
    const int x = p.x - a.x1 - 4, y = p.y - a.y1 - 4;
    if(x < 0 || y < 0 || x >= LZ_EMOJI_PICK_COLS * PICK_CELL_W || y >= PICK_ROWS * PICK_CELL_H) return;
    const int at = y / PICK_CELL_H * LZ_EMOJI_PICK_COLS + x / PICK_CELL_W;
    if(lv_event_get_code(e) == LV_EVENT_PRESSED) pick_move(at);
    else if(!lz_press_slid() && at == g_pick_at) pick_insert(at);
}

/* true = the key was for the picker */
bool lz_convo_pick_key(lz_key_t k)
{
    if(S.view != LZ_V_CONVO || !S.convo || !S.convo->messageable) return false;
    if(!g_pick) {
        static uint32_t last;            /* twice, as for going back: scrolling must not open it */
        if(k != LZ_K_RIGHT) { last = 0; return false; }
        const uint32_t now = lz_tick_ms() | 1;
        const bool twice = last && now - last < 550;
        last = twice ? 0 : now;
        if(twice) pick_show(true);
        return true;
    }
    int at = g_pick_at;
    switch(k) {
        case LZ_K_UP:    if(at >= LZ_EMOJI_PICK_COLS) at -= LZ_EMOJI_PICK_COLS; break;
        case LZ_K_DOWN:  if(at + LZ_EMOJI_PICK_COLS < LZ_EMOJI_PICK_N) at += LZ_EMOJI_PICK_COLS; break;
        case LZ_K_RIGHT: if((at + 1) % LZ_EMOJI_PICK_COLS) at++; break;
        case LZ_K_LEFT:  if(at % LZ_EMOJI_PICK_COLS) at--; break;
        case LZ_K_ENTER: pick_insert(at); return true;
        case LZ_K_DEL:
        case LZ_K_BACK:  pick_show(false); return true;
        default:         pick_show(false); return false;      /* a letter: typed as usual */
    }
    if(g_pick_panel) pick_move(at);
    return true;
}

static void pick_build(lv_obj_t *root)
{
    lv_obj_t *p = g_pick_panel = lq_glass(root, LQ_GLASS_DARKER, LQ_R_CARD);
    const int w = LZ_EMOJI_PICK_COLS * PICK_CELL_W + 8, h = PICK_ROWS * PICK_CELL_H + 8;
    lv_obj_set_size(p, w, h);
    lv_obj_set_pos(p, (LZ_W - w) / 2, 240 - 7 - 33 - 4 - h);
    lv_obj_add_flag(p, LV_OBJ_FLAG_CLICKABLE);       /* a tap between two must not reach the chat behind */
    lv_obj_add_event_cb(p, pick_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(p, pick_cb, LV_EVENT_CLICKED, NULL);
    g_pick_cur = lq_obj(p);
    lv_obj_clear_flag(g_pick_cur, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(g_pick_cur, PICK_CELL_W, PICK_CELL_H);

    /* one label for all: an object for each would not fit in LVGL's memory next to a full chat */
    char all[LZ_EMOJI_PICK_N * 8];
    int n = 0;
    for(int i = 0; i < LZ_EMOJI_PICK_N; i++) {
        if(i && i % LZ_EMOJI_PICK_COLS == 0) all[n++] = '\n';
        n += lz_emoji_pick_text(i, all + n);
    }
    lv_obj_t *l = lq_label(p, all, &lz_emoji_pick_font, LQ_INK_PRIMARY);
    lv_obj_set_style_text_letter_space(l, PICK_CELL_W - LZ_EMOJI_PICK_SIZE - 1, 0);
    lv_obj_set_style_text_line_space(l, PICK_CELL_H - LZ_EMOJI_PICK_SIZE, 0);
    const lv_coord_t in = 4 - lv_obj_get_style_border_width(p, 0);
    lv_obj_set_pos(l, in + (PICK_CELL_W - LZ_EMOJI_PICK_SIZE) / 2, in + (PICK_CELL_H - LZ_EMOJI_PICK_SIZE) / 2);
    pick_place();
}

static lz_thread_rt *g_opened;   /* chat opened from the list: focused again when coming back */

static void messages_activate(int idx)
{
    if(idx < 0 || idx >= vis_thread_count) return;
    g_opened = vis_threads[idx];
    lz_open_convo(g_opened);
}

static void tap_tab_dms(void)      { if(S.msg_tab != LZ_TAB_DMS)      { S.msg_tab = LZ_TAB_DMS;      lz_nav_tab_changed(); } }
static void tap_tab_channels(void) { if(S.msg_tab != LZ_TAB_CHANNELS) { S.msg_tab = LZ_TAB_CHANNELS; lz_nav_tab_changed(); } }
static void tap_filter_all(void)   { S.msg_filter = LZ_FILT_ALL; S.focus = 0; lz_nav_forget_place(); lz_rebuild(); }
static void tap_filter_mt(void)    { S.msg_filter = LZ_FILT_MT;  S.focus = 0; lz_nav_forget_place(); lz_rebuild(); }
static void tap_filter_mc(void)    { S.msg_filter = LZ_FILT_MC;  S.focus = 0; lz_nav_forget_place(); lz_rebuild(); }
static void tap_compose(void)      { lz_go(LZ_V_CONTACTS); }
static void tap_send(void)         { lz_ui_key(LZ_K_ENTER, 0); }

/* single-key shortcuts on Messages (shown as badges in '?' hint mode).
 * Returns true if the key was handled. */
bool lz_messages_key(char c)
{
    switch(c) {
        case 'd': tap_tab_dms();      return true;
        case 'c': tap_tab_channels(); return true;
        case 'a': tap_filter_all();   return true;
        case 't': tap_filter_mt();    return true;
        case 'k': if(LZ_MESHCORE_ENABLED) tap_filter_mc(); return true;
        case 'n': tap_compose();      return true;
        case 'r': messages_activate(S.focus); return true;
        case 'm':
            if(S.focus >= 0 && S.focus < vis_thread_count) {
                lz_svc_toggle_mute(vis_threads[S.focus]); lz_rebuild();
            }
            return true;
        default: break;
    }
    if(c >= '1' && c <= '9') {
        int i = c - '1';
        if(i < vis_thread_count) messages_activate(i);
        return true;
    }
    return false;
}

/* open a node's profile (contact detail) — from there you can Message or
 * Add to contacts. Deferred so we don't navigate inside an LVGL event. */
static void open_profile_async(void *p)
{
    lz_node_rt *n = (lz_node_rt *)p;
    if(n) { S.contact_sel = n; lz_go(LZ_V_CONTACT); }
}
/* long-press an incoming channel message -> open the sender's profile. The
 * bubble text is "SHORT: message"; we recover the sender by short code. */
static void channel_longpress_cb(lv_event_t *e)
{
    if(lz_press_slid()) return;
    lv_obj_t *bub = lv_event_get_target(e);
    lv_obj_t *lbl = lv_obj_get_child(bub, -1);     /* the text comes last: in the Solid look the tail is before it */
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
    if(lz_press_slid()) return;
    lz_node_rt *n = (lz_node_rt *)lv_event_get_user_data(e);
    if(n) lv_async_call(open_profile_async, n);
}
/* long-press a failed (red) sent bubble -> resend it */
static void resend_async(void *p) { if(lz_svc_resend((int)(intptr_t)p)) lz_rebuild(); }
static void resend_cb(lv_event_t *e)
{
    if(lz_press_slid()) return;
    lv_async_call(resend_async, lv_event_get_user_data(e));
}

/* long-press a chat row -> silence/unsilence it (no notification, no badge) */
static void mute_async(void *p) { lz_svc_toggle_mute((lz_thread_rt *)p); lz_rebuild(); }
static void mute_longpress_cb(lv_event_t *e)
{
    if(lz_press_slid()) return;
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
    lv_obj_set_size(wrap, 9, 9);
    lv_obj_t *full = lz_dot(wrap, 9, lq_ink(LQ_INK_MUTED));
    lv_obj_center(full);
    lv_obj_t *cut = lz_dot(wrap, 7, LQ_C_GLASS_DARK);
    lv_obj_align(cut, LV_ALIGN_TOP_RIGHT, 1, -2);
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

static lv_obj_t *g_rows;                    /* their card */
static uint32_t  g_look[LZ_MAX_THREADS];    /* thread_look() when a row was built */

static uint32_t thread_look(const lz_thread_rt *t)
{
    char ago[8] = { 0 };
    lz_fmt_ago(t->last_ts, ago, sizeof ago);
    return lz_hash(lz_hash(0, t, sizeof *t), ago, strlen(ago));
}

static lv_obj_t *thread_row(lv_obj_t *grp, int i)
{
    lz_thread_rt *t = vis_threads[i];
    g_look[i] = thread_look(t);
    char ago[8]; lz_fmt_ago(t->last_ts, ago, sizeof ago);
    lv_obj_t *row;
    if(!t->is_channel) {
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
    lz_nav_track_lens(row, i, LQ_R_ROW);
    return row;
}

/* the chats of this tab, newest first (DMs and channels live on separate tabs) */
static int visible_threads(lz_thread_rt **out)
{
    int n = 0, all = lz_svc_thread_count_all();
    for(int i = 0; i < all; i++) {
        lz_thread_rt *th = lz_svc_thread_at(i);
        if(th->is_channel == (S.msg_tab != LZ_TAB_DMS) && filter_match(th->net)) out[n++] = th;
    }
    return n;
}

bool lz_messages_live(void)
{
    lz_thread_rt *now[LZ_MAX_THREADS];
    int n = visible_threads(now);
    if(n != vis_thread_count) return false;
    bool order = false, any = false, news[LZ_MAX_THREADS];
    for(int i = 0; i < n; i++) {
        order |= now[i] != vis_threads[i];
        any |= news[i] = now[i] != vis_threads[i] || thread_look(now[i]) != g_look[i];
    }
    if(!any) return true;
    /* scrolled, and the order changes: the rows on the screen stay in their place, see lz_nav_follow() */
    if(S.hints || (order && lv_obj_get_scroll_y(lz_nav_scroll()) >= (LQ_ROW_H2 + LQ_ROW_GAP) / 2)) return false;
    memcpy(vis_threads, now, (size_t)n * sizeof *now);
    for(int i = 0; i < n; i++) if(news[i]) lz_lazy_again(g_rows, i, i, thread_row);
    if(lz_lazy_fill()) lq_lens_flush();
    return true;
}

void lz_scr_messages(lv_obj_t *root)
{
    lv_obj_t *body = lq_body(root, false);
    /* the list starts below the tab/chip strip, or its rows show through it */
    lv_obj_set_pos(body, 0, LQ_CONTENT_Y + 21);
    lv_obj_set_height(body, LZ_H - (LQ_CONTENT_Y + 21));
    lv_obj_set_style_pad_top(body, 5, 0);
    if(S.hints) lv_obj_set_style_pad_bottom(body, 36, 0);   /* and for the hint bar */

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
    lv_obj_t *all_chip = lq_chip(strip, "All", S.msg_filter == LZ_FILT_ALL, LQ_NET_NONE, NULL);
    lz_on_click(all_chip, tap_filter_all);
    lv_obj_t *mt_chip = lq_chip(strip, "Meshtastic", S.msg_filter == LZ_FILT_MT, LQ_NET_MT, NULL);
    lz_on_click(mt_chip, tap_filter_mt);
    lv_obj_t *mc_chip = lq_chip(strip, "MeshCore", S.msg_filter == LZ_FILT_MC, LQ_NET_MC, NULL);
    if(LZ_MESHCORE_ENABLED) lz_on_click(mc_chip, tap_filter_mc);
    else lv_obj_set_style_opa(mc_chip, LV_OPA_70, 0);   /* locked, but still legible */

    bool dms = (S.msg_tab == LZ_TAB_DMS);
    int was_n = vis_thread_count;
    lz_thread_rt *was[LZ_MAX_THREADS];
    memcpy(was, vis_threads, sizeof was);
    vis_thread_count = visible_threads(vis_threads);
    lz_nav_follow((void *const *)was, was_n, (void *const *)vis_threads, vis_thread_count, LQ_ROW_H2 + LQ_ROW_GAP);

    /* a reply moves the chat to the top: follow it instead of its old place */
    if(lz_nav_returning())
        for(int i = 0; i < vis_thread_count; i++) if(vis_threads[i] == g_opened) S.focus = i;
    g_opened = NULL;

    lv_obj_t *grp = g_rows = vis_thread_count > 0 ? lq_group(body) : NULL;
    lv_obj_t *rows[LZ_MAX_THREADS] = { NULL };
    for(int i = 0; i < vis_thread_count; i++) {
        if(S.hints) rows[i] = thread_row(grp, i);      /* the badges need the real rows */
        else lz_lazy_row(body, grp, LQ_ROW_H2, i, thread_row);
    }
    if(dms) net_note(body);
    lz_nav_set(1, vis_thread_count, messages_activate);

    /* header last so it draws over the scrolling body */
    lv_obj_t *hdr = lq_header(root, "Messages", NULL, true);
    lv_obj_t *hr = lq_header_right(hdr);
    lq_circle_btn(hr, LQ_G_SEARCH, false);
    lv_obj_t *compose_btn = lq_circle_btn(hr, LZ_I_EDIT, true);
    lz_on_click(compose_btn, tap_compose);

    /* hint mode ('?'): keycap badges on every shortcut target + hint bar */
    if(S.hints) {
        lq_hint_badge(lv_obj_get_child(seg, 0), "D", LV_ALIGN_CENTER);
        lq_hint_badge(lv_obj_get_child(seg, 1), "C", LV_ALIGN_CENTER);
        lq_hint_badge(all_chip, "A", LV_ALIGN_CENTER);
        lq_hint_badge(mt_chip, "T", LV_ALIGN_CENTER);
        if(LZ_MESHCORE_ENABLED) lq_hint_badge(mc_chip, "K", LV_ALIGN_CENTER);
        lq_hint_badge(compose_btn, "N", LV_ALIGN_CENTER);
        for(int i = 0; i < vis_thread_count && i < 9; i++) {
            char key[2] = { (char)('1' + i), 0 };
            lq_hint_badge(rows[i], key, LV_ALIGN_LEFT_MID);
        }
        static const lq_hint_t H[3] = { {"R","Reply"}, {"M","Mute"}, {"?","Hide"} };
        lq_hintbar(root, H, 3);
    }
}

/* ===== Conversation ===== */

/* DM header is tappable -> the contact's profile (Message / Add contact).
 * Channels have no single peer, so only wire it for direct threads. */
static lz_node_rt *convo_peer(const lz_thread_rt *t)
{
    return (!t->is_channel && t->node_num != LZ_BROADCAST) ? lz_svc_node_by_num(t->node_num) : NULL;
}

static void convo_channel_tap(void) { if(S.convo && S.convo->chan) lz_open_channel(S.convo->chan, NULL); }

static uint32_t convo_look(const lz_thread_rt *t, const lz_node_rt *peer)
{
    const lz_msg_rt *m;
    int n = lz_svc_tail(&m), heard = lz_svc_heard_count(t);
    uint32_t h = lz_hash(lz_hash(0, t, sizeof *t), m, (size_t)n * sizeof *m);
    h = lz_hash(lz_hash(h, &heard, sizeof heard), &peer, sizeof peer);
    if(t->chan) { bool key = lz_chan_by_id(t->chan) != NULL; h = lz_hash(h, &key, sizeof key); }
    return peer ? lz_hash(lz_hash(h, &peer->key_state, sizeof peer->key_state), peer->shortcode, sizeof peer->shortcode) : h;
}
static uint32_t g_convo_look;

/* what is new in this chat takes a rebuild; everything else shows nowhere in it */
bool lz_convo_live(void)
{
    lz_thread_rt *t = S.convo ? S.convo : lz_svc_thread_at(0);
    return t && convo_look(t, convo_peer(t)) == g_convo_look;
}

void lz_scr_convo(lv_obj_t *root)
{
    g_draft_label = NULL;
    g_left_label = NULL;
    g_pick_panel = NULL;
    g_draft_thread = NULL;
    lz_thread_rt *t = S.convo;
    if(!t) t = lz_svc_thread_at(0);
    if(!t) return;
    lz_node_rt *peer = convo_peer(t);
    g_convo_look = convo_look(t, peer);

    /* thread */
    lv_obj_t *body = lq_body(root, true);
    if(t->messageable) lv_obj_set_style_pad_bottom(body, lv_obj_get_style_pad_bottom(body, 0) + 22, 0);

    char cap[64];
    const mt_channel_t *chan = t->chan ? lz_chan_by_id(t->chan) : NULL;
    if(!t->chan) snprintf(cap, sizeof cap, "Encrypted \xC2\xB7 %s \xC2\xB7 %s", lz_net_name(t->net), t->addr);
    else snprintf(cap, sizeof cap, "%s", !chan ? "No key for this channel: nothing is sent" :
                  lz_chan_is_open(chan) ? "Not private: its key is public" : "Only people with the key can read this");
    bool asks = peer && peer->key_state == LZ_KEY_OFFERED;
    if(asks) snprintf(cap, sizeof cap, "Key changed? Check it on their page.");
    lv_obj_t *caption = lq_label(body, cap, LQ_F_META, asks ? LQ_INK_DANGER : LQ_INK_MUTED);
    lv_obj_set_width(caption, lv_pct(100));
    lv_obj_set_style_text_align(caption, LV_TEXT_ALIGN_CENTER, 0);

    const lz_msg_rt *msgs;
    int total = lz_svc_tail(&msgs);
    int heard = lz_svc_heard_count(t); int last_self = -1;
    for(int j = 0; j < total; j++) if(msgs[j].self) last_self = j;
    for(int i = 0; i < total; i++) {
        bool self = msgs[i].self;
        const char *txt = msgs[i].text;

        /* meta under the bubble: time + delivery status, or the hop path for
         * incoming DMs */
        char ts[16]; lz_fmt_hm(msgs[i].ts, ts, sizeof ts);
        char stbuf[24];
        const char *st = "";
        if(self) switch(msgs[i].status) {
            case LZ_MSG_SENDING:
                if(msgs[i].retries) {
                    snprintf(stbuf, sizeof stbuf, "retrying %u/%u",
                             (unsigned)msgs[i].retries,
                             (unsigned)LZ_MSG_RETRY_MAX);
                    st = stbuf;
                } else {
                    st = "sending";
                }
                break;
            case LZ_MSG_DELIVERED: st = "delivered"; break;
            case LZ_MSG_FAILED:
                st = msgs[i].fail_reason == LZ_FAIL_RADIO_SEND ? "not sent - hold to resend"
                   : msgs[i].fail_reason == LZ_FAIL_REFUSED ? "they can't decrypt it - hold to resend"
                   : "no answer - hold to resend";
                break;
            default: break;
        }
        char hbuf[32];
        if(self && i == last_self && heard >= 0) {
            if(heard == 0) snprintf(hbuf, sizeof hbuf, "sent");
            else if(heard == 1) snprintf(hbuf, sizeof hbuf, "heard by 1 node");
            else snprintf(hbuf, sizeof hbuf, "heard by %d nodes", heard);
        } else hbuf[0] = 0;
        char meta[80];
        if(!self && !t->is_channel) snprintf(meta, sizeof meta, "%s \xC2\xB7 %s", ts, t->path);
        else if(st[0] && hbuf[0]) {
            if(heard > 0) snprintf(meta, sizeof meta, "%s \xC2\xB7 %s \xC2\xB7 %s", ts, st, hbuf);
            else          snprintf(meta, sizeof meta, "%s \xC2\xB7 %s", ts, st);
        }
        else if(hbuf[0])            snprintf(meta, sizeof meta, "%s \xC2\xB7 %s", ts, hbuf);
        else                        snprintf(meta, sizeof meta, "%s", ts);

        /* delivery tick on sent DM bubbles */
        lq_tick_t tick = LQ_TICK_NONE;
        if(self) switch(msgs[i].status) {
            case LZ_MSG_SENDING:   tick = LQ_TICK_SENT;   break;
            case LZ_MSG_DELIVERED: tick = LQ_TICK_ACKED;  break;
            case LZ_MSG_FAILED:    tick = LQ_TICK_FAILED; break;
            default: break;
        }

        lv_obj_t *w = lq_bubble(body, txt, self, NULL, meta, tick);
        lv_obj_t *bub = lv_obj_get_child(w, 0);   /* the bubble (no sender label since sender is NULL) */

        /* in a channel, long-press an incoming message to DM that person */
        if(t->is_channel && !self) {
            lv_obj_add_flag(bub, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(bub, channel_longpress_cb, LV_EVENT_LONG_PRESSED, NULL);
        }
        /* long-press a failed (red) sent bubble to resend it */
        if(self && msgs[i].status == LZ_MSG_FAILED) {
            lv_obj_add_flag(bub, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(bub, resend_cb, LV_EVENT_LONG_PRESSED, (void *)(intptr_t)i);
        }
    }

    /* glass header over the body: title + net · path */
    char sub[40]; snprintf(sub, sizeof sub, "%s \xC2\xB7 %s", lz_net_name(t->net), !t->chan ? t->path :
                           !chan ? "No key" : lz_chan_is_open(chan) ? "Public key" : "Private");
    lv_obj_t *hdr = lq_header(root, t->name, sub, true);
    if(peer) {
        lq_avatar(lq_header_lead(hdr), peer->shortcode, t->net == LZ_NET_MC ? LQ_NET_MC : LQ_NET_MT, 22);
        lv_obj_t *info = lq_circle_btn(lq_header_right(hdr), "\xEE\xA2\x8E", false);   /* info glyph U+E88E */
        lv_obj_add_flag(info, LZ_FLAG_TAPPABLE);
        lv_obj_add_event_cb(info, convo_header_cb, LV_EVENT_CLICKED, peer);
    } else if(t->chan) {
        lz_on_click(lq_circle_btn(lq_header_right(hdr), "\xEE\xA2\x8E", false), convo_channel_tap);
    }

    /* read-only thread (MeshCore in Stage 1, infrastructure): no composer */
    if(!t->messageable) {
        lv_obj_t *ro = lq_glass(root, LQ_GLASS_DARKER, LQ_R_CAPSULE);
        lv_obj_set_size(ro, 308, 33);
        lv_obj_set_pos(ro, 6, 240 - 7 - 33);
        const char *msg = t->net == LZ_NET_MC
            ? "MeshCore replies arrive in a later update"
            : "This node can be observed, not messaged";
        lv_obj_t *rl = lq_label(ro, msg, LQ_F_META, LQ_INK_MUTED);
        lv_obj_center(rl);
        lz_nav_set(1, 0, NULL);
        return;
    }

    /* quick replies: three chips above the composer, keys 1/2/3 */
    if(g_pick) pick_build(root);
    else {
        lv_obj_t *qr = lq_obj(root);
        lv_obj_set_size(qr, 308, LQ_CHIP_H);
        lv_obj_set_pos(qr, 6, 240 - 7 - 33 - 5 - LQ_CHIP_H);
        lv_obj_set_flex_flow(qr, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(qr, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(qr, 5, 0);
        static const char *const KEYS[3] = { "1", "2", "3" };
        for(int i = 0; i < 3; i++) {
            lv_obj_t *ch = lq_chip(qr, QUICK[i], false, LQ_NET_NONE, KEYS[i]);
            lv_obj_add_flag(ch, LV_OBJ_FLAG_CLICKABLE | LZ_FLAG_TAPPABLE);
            lv_obj_add_event_cb(ch, quick_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        }
    }

    /* glass composer: emoji button, draft text, bytes-left pill, send */
    lv_obj_t *comp = lq_composer(root, NULL, "", (int)(LZ_DRAFT_MAX - 1 - strlen(S.draft)));
    g_draft_thread = t;
    g_draft_label = lv_obj_get_child(comp, 1);
    lv_label_set_long_mode(g_draft_label, LV_LABEL_LONG_CLIP);
    g_left_label = lv_obj_get_child(lv_obj_get_child(comp, 2), 0);
    lz_on_click(lv_obj_get_child(comp, 0), tap_pick);
    lz_on_click(lv_obj_get_child(comp, 3), tap_send);
    lz_convo_draft_refresh();

    lz_nav_set(1, 0, NULL);  /* no focusables: up/down scroll, Enter sends */
}
