/* Meshtastic channels: the page of one (chat, QR code, key, who may see our position, leave;
 * the public one has only the chat and the position) and adding a private one. Keys and links are on
 * the screen only: their labels carry LZ_FLAG_SECRET, so that the screen dump leaves them out. */
#include "../ui.h"
#include "../lq/lq.h"
#include "../../services/mt_channels.h"
#include "../../services/mt_position.h"
#include "../../services/mt_preset.h"
#include "../../services/cold_mem.h"
#include "src/extra/libs/qrcode/qrcodegen.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static void wipe(void *p, size_t n)
{
    volatile char *b = (volatile char *)p;
    while(n--) *b++ = 0;
}

static lv_obj_t *text(lv_obj_t *parent, const char *t, lq_ink_t ink)
{
    lv_obj_t *l = lq_label(parent, t, LQ_F_BODY, ink);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, lv_pct(100));
    return l;
}

static void row(lv_obj_t *g, int idx, const char *icon, lq_tile_color_t color, const char *title, const char *sub, bool chevron)
{
    lv_obj_t *r = lq_row(g, title, sub, S.focus == idx, false);
    if(icon) lq_row_lead_tile(r, icon, color);
    if(chevron) lq_row_chevron(r);
    lz_nav_track_lens(r, idx, LQ_R_ROW);
}

/* ===== the page of one channel ===== */

typedef enum { P_PAGE, P_QR, P_KEY, P_WHERE, P_LEAVE, P_CHAT, P_THEIRS } page_t;
static struct {
    uint32_t id;                        /* 0 = the public channel */
    page_t at;
    const char *note;
    uint32_t had;
    bool away;
    int preset, slot;                   /* preset: that of the link it came with, -1 = ours */
    page_t row[6];                      /* where each row leads */
    int step[7];                        /* the precision each row stands for */
} P;

static void page_to(page_t at)
{
    P.at = at;
    P.note = NULL;
    lz_nav_forget_place();
    S.focus = 0;                        /* in the question: the one that changes nothing */
    lz_rebuild();
}

void lz_open_channel(uint32_t id, const char *note)
{
    P.id = id; P.at = P_PAGE; P.note = note; P.preset = -1;
    lz_go(LZ_V_CHANNEL);
}

static lz_thread_rt *page_thread(void) { return P.id ? lz_svc_chan_thread(P.id) : lz_svc_channel_thread(); }
/* its mesh uses another preset or slot, which we have too */
static bool elsewhere(void)
{
    if(P.preset < 0) return false;
    if(P.preset != mt_radio().p->num) return true;
    return (P.slot ? P.slot : mt_preset_auto_slot(mt_radio().p, "")) != mt_radio_slot();
}

static const char *page_name(void)
{
    const mt_channel_t *c = lz_chan_by_id(P.id);
    if(!P.id) return mt_radio_name();
    if(c) return lz_chan_name(c);
    lz_thread_rt *t = page_thread();
    return t ? t->name : "Channel";
}

static void leave(void)
{
    lz_chan_result_t r = lz_chan_leave(P.id);
    if(r != LZ_CHAN_OK && r != LZ_CHAN_NONE) {
        page_to(P_PAGE);
        P.note = lz_chan_result_text(r);
        lz_rebuild();
        return;
    }
    /* no way back into its chat */
    if(S.convo && S.convo->chan == P.id) {
        int n = 0;
        for(int i = 0; i < S.nav_depth; i++) if(S.nav_stack[i] != LZ_V_CONVO) S.nav_stack[n++] = S.nav_stack[i];
        S.nav_depth = n;
        S.convo = NULL;
        S.draft[0] = 0;
        lz_svc_chat_closed();
    }
    P.at = P_PAGE;
    lz_back();
}

static void where_set(int bits)
{
    lz_pos_result_t r = lz_pos_share_set(P.id, bits);
    if(r == LZ_POS_OK || r == LZ_POS_CARD_LATER) page_to(P_PAGE);
    if(r != LZ_POS_OK) { P.note = lz_pos_result_text(r); lz_rebuild(); }
}

static void page_activate(int idx)
{
    if(P.at == P_LEAVE) {
        if(idx == 1) leave();
        else page_to(P_PAGE);
        return;
    }
    if(P.at == P_WHERE) { where_set(P.step[idx]); return; }
    if(P.at != P_PAGE) { page_to(P_PAGE); return; }
    if(P.row[idx] == P_THEIRS) { lz_ask_mt_preset(P.preset, P.slot); return; }
    if(P.row[idx] == P_CHAT) { lz_thread_rt *t = page_thread(); if(t) lz_open_convo(t); }
    else page_to(P.row[idx]);
}

/* what the page depends on */
static uint32_t page_look(void)
{
    lz_pos_t p;
    int v[7] = { lz_chan_by_id(P.id) != NULL, lz_pos_share(P.id), lz_pos_ready(), lz_pos_get(&p), elsewhere(), mt_radio().p->num, mt_radio_slot() };
    return lz_hash(0, v, sizeof v);
}
bool lz_channel_live(void) { return page_look() == P.had; }

/* Who may see where we are, and how precisely: one row for each step */
static int where(lv_obj_t *body, bool open)
{
    static const int STEP[] = { 0, 11, 13, 16, LZ_POS_EXACT };
    lz_pos_t p;
    int now = lz_pos_share(P.id), n = 0;
    if(P.note) text(body, P.note, LQ_INK_PRIMARY);
    if(open) text(body, "Everyone nearby can see your position here, and it may end up on public maps on the internet.", LQ_INK_DANGER);
    else text(body, "Everyone in this channel can see it, as precisely as you choose.", LQ_INK_MUTED);
    if(!lz_pos_ready() && !P.note) text(body, lz_pos_result_text(LZ_POS_HELD), LQ_INK_DANGER);
    lv_obj_t *g = lq_group(body);
    for(int i = 0; i < (int)(sizeof STEP / sizeof STEP[0]); i++) {
        /* the phone app can have set another one */
        if(now && now != STEP[i] && now < STEP[i] && (i == 0 || now > STEP[i - 1])) P.step[n++] = now;
        if(STEP[i] <= lz_pos_share_max(P.id)) P.step[n++] = STEP[i];
    }
    for(int i = 0; i < n; i++) {
        char b[24];
        lv_obj_t *r = lq_row(g, lz_pos_share_text(P.step[i], b, sizeof b), NULL, S.focus == i, false);
        if(P.step[i] == now) lq_label(r, LQ_G_CHECK, LQ_I_ROW, LQ_INK_MESH);
        lz_nav_track_lens(r, i, LQ_R_ROW);
    }
    if(!lz_pos_get(&p)) text(body, "No position yet. See Settings, My position.", LQ_INK_MUTED);
    return n;
}

/* The code as large as fits, on white with the border readers need */
static void qr(lv_obj_t *body)
{
    char link[LZ_CHAN_LINK_MAX];
    bool ok = lz_chan_link(P.id, link, sizeof link);
    int ver = ok ? qrcodegen_getMinFitVersion(qrcodegen_Ecc_MEDIUM, strlen(link)) : 0;
    int room = LZ_H - LQ_CONTENT_Y - 6;
    int modules = ver > 0 ? qrcodegen_version2size(ver) : 0;
    int scale = modules ? room / (modules + 6) : 0;
    if(scale) {
        lv_obj_t *card = lq_obj(body);
        lv_obj_set_size(card, room, room);
        lv_obj_set_style_bg_color(card, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(card, 6, 0);
        lv_obj_t *q = lv_qrcode_create(card, modules * scale, lv_color_black(), lv_color_white());
        lv_qrcode_update(q, link, strlen(link));
        lv_obj_center(q);
        lv_obj_t *l = lq_label(body, "Scan this with the Meshtastic app, or another device.\n\nWhoever has the code can read and "
                                     "write in this channel.", LQ_F_BODY, LQ_INK_MUTED);
        lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
        lv_obj_set_flex_grow(l, 1);
    } else text(body, "This channel cannot be shown as a QR code", LQ_INK_MUTED);
    wipe(link, sizeof link);
}

void lz_scr_channel(lv_obj_t *root)
{
    static unsigned visit;
    if(visit != lz_nav_visit()) {               /* back from the chat, or from the lock screen */
        if(lz_nav_returning()) { P.at = P_PAGE; P.note = NULL; }
        visit = lz_nav_visit();
    }
    const mt_channel_t *c = lz_chan_by_id(P.id);
    lz_thread_rt *t = page_thread();
    bool fast = !P.id;
    P.had = page_look();
    P.away = elsewhere();
    if(!c && P.at != P_LEAVE && !(fast && P.at == P_WHERE)) P.at = P_PAGE;
    bool open = fast || (c && lz_chan_is_open(c));
    lv_obj_t *body = lq_body(root, false);
    int count = 1;

    if(P.at == P_QR) {
        lv_obj_set_flex_flow(body, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(body, 10, 0);
        lv_obj_set_style_pad_bottom(body, 6, 0);
        qr(body);
    } else if(P.at == P_KEY) {
        char key[LZ_CHAN_KEY_TEXT];
        text(body, open ? "Anyone can know this key." : "Whoever has the name and the key can read and write in this channel.", LQ_INK_MUTED);
        lv_obj_t *box = lq_group(body);
        lv_obj_set_style_pad_all(box, 10, 0);
        lq_label(box, "NAME", LQ_F_LABEL, LQ_INK_MUTED);
        text(box, c->name[0] ? c->name : "(no name)", LQ_INK_PRIMARY);
        lq_label(box, "KEY", LQ_F_LABEL, LQ_INK_MUTED);
        bool ok = lz_chan_key_text(P.id, key, sizeof key);
        lv_obj_t *l = text(box, ok && key[0] ? key : "No key", LQ_INK_PRIMARY);
        lv_obj_set_style_text_font(l, LZ_F_MONO, 0);
        lv_obj_add_flag(l, LZ_FLAG_SECRET);
        wipe(key, sizeof key);
        lv_obj_t *g = lq_group(body);
        row(g, 0, NULL, LQ_TILE_SLATE, "Hide key", NULL, false);
    } else if(P.at == P_WHERE) {
        count = where(body, open);
    } else if(P.at == P_LEAVE) {
        text(body, c ? "You no longer get messages from this channel, and its key is deleted from this device. To come back you need "
                       "the link or the key again. The messages so far stay on the card."
                     : "The chat is removed from your list.", LQ_INK_PRIMARY);
        lv_obj_t *g = lq_group(body);
        row(g, 0, NULL, LQ_TILE_SLATE, c ? "Stay" : "Keep it", NULL, false);
        row(g, 1, NULL, LQ_TILE_SLATE, c ? "Leave channel" : "Remove chat", NULL, false);
        count = 2;
    } else {
        if(c && P.away) {
            char where[24] = "", say[150];
            if(P.preset == mt_radio().p->num) snprintf(where, sizeof where, "frequency slot %d", P.slot ? P.slot : mt_preset_auto_slot(mt_radio().p, ""));
            else snprintf(where, sizeof where, "%s", mt_preset_by(P.preset)->name);
            snprintf(say, sizeof say, "The people in this channel use %s. This device is on %s and does not hear them.", where, mt_radio_name());
            if(P.preset == mt_radio().p->num) snprintf(say, sizeof say, "The people in this channel use %s. This device is on slot %d and does not hear them.", where, mt_radio_slot());
            text(body, say, LQ_INK_PRIMARY);
        } else if(P.note) text(body, P.note, LQ_INK_PRIMARY);
        if(fast) text(body, "The public channel: anyone nearby can read it.", LQ_INK_MUTED);
        else if(open) text(body, "Not private: its key is public, so anyone can read this channel.", LQ_INK_DANGER);
        else if(!c) text(body, !lz_chan_known() ? "The keys on the SD card cannot be read. Until then nothing is sent or received here."
                               : t ? "This device no longer has the key. You can read the chat, but not send."
                                   : "You are no longer in this channel.", LQ_INK_MUTED);
        lv_obj_t *g = t || c || fast ? lq_group(body) : NULL;
        count = 0;
        char b[24];
        #define ROW(to, ...) do { P.row[count] = to; row(g, count++, __VA_ARGS__, true); } while(0)
        if(c && P.away) ROW(P_THEIRS, LZ_I_HUB, LQ_TILE_CYAN, "Change to theirs", "Asks first");
        if(g) ROW(P_CHAT, LZ_I_CHAT, LQ_TILE_TEAL, "Open chat", t && t->muted ? "Muted" : NULL);
        if(c) {
            ROW(P_QR, LZ_I_GROUP, LQ_TILE_BLUE, "Share", "Shows a QR code");
            ROW(P_KEY, LZ_I_KEY, LQ_TILE_AMBER, "Show key", NULL);
        }
        if(c || fast) ROW(P_WHERE, LZ_I_LOCATION, LQ_TILE_GREEN, "Share my position", lz_pos_share_text(lz_pos_share(P.id), b, sizeof b));
        if(g && !fast && (c || lz_chan_known())) ROW(P_LEAVE, LZ_I_LOCK, LQ_TILE_RED, c ? "Leave channel" : "Remove chat", NULL);
        #undef ROW
    }
    lq_header(root, page_name(), P.at == P_LEAVE ? "Leave this channel?" : P.at == P_QR ? "Share" : P.at == P_KEY ? "Key"
                                 : P.at == P_WHERE ? "Share my position" : fast ? "Public channel" : !c ? "No key" : open ? "Public key" : "Private channel", true);
    lz_nav_set(1, count, count ? page_activate : NULL);
}

/* ===== adding one ===== */

typedef enum { A_MENU, A_NEW, A_NAME, A_KEY, A_LINK } add_t;
static struct {
    add_t at;
    char  name[MT_CHAN_NAME_MAX + 1];
    char *buf;                          /* what is typed, LZ_CHAN_INPUT_MAX, in PSRAM */
    const char *error;
    char  other[130];                   /* what `error` may point to */
    lv_obj_t *box, *label, *err;
} A;

static const struct { const char *title, *say, *hint, *go; } STEP[] = {
    [A_NEW]  = { "New channel", "Give it a name of up to 11 characters. This device makes the key.", "Name", "Create" },
    [A_NAME] = { "Join with a key", "The name exactly as the others have it.", "Name", "Next" },
    [A_KEY]  = { "Join with a key", "The key the others use. Capital letters matter.", "Key", "Join" },
    [A_LINK] = { "Join with a link", "The channel link, or only the part after the #.", "Link", "Join" },
};

/* Called at each screen build: what was typed or shown does not outlive its screen */
void lz_channels_tidy(void)
{
    if(S.view != LZ_V_CHANNEL) P.at = P_PAGE;
    static unsigned visit;
    if(S.view == LZ_V_CHANNEL_ADD && visit == lz_nav_visit()) return;
    visit = lz_nav_visit();
    if(A.buf) { wipe(A.buf, LZ_CHAN_INPUT_MAX); free(A.buf); }
    memset(&A, 0, sizeof A);
}

bool lz_channel_typing(void) { return S.view == LZ_V_CHANNEL_ADD && A.at != A_MENU; }

static void add_to(add_t at)
{
    if(A.buf) wipe(A.buf, LZ_CHAN_INPUT_MAX);
    if(at != A_MENU && !A.buf && !(A.buf = (char *)lz_cold_calloc(1, LZ_CHAN_INPUT_MAX))) return;
    int was = A.at;
    A.at = at;
    if(at == A_NAME && was == A_KEY) snprintf(A.buf, LZ_CHAN_INPUT_MAX, "%s", A.name);
    A.error = NULL;
    lz_nav_forget_place();
    S.focus = at == A_MENU && was ? (was == A_NEW ? 0 : was == A_LINK ? 2 : 1) : 0;
    lz_rebuild();
}

/* the long texts show their end */
static void field_place(void)
{
    lv_obj_update_layout(A.label);
    lv_obj_align(A.label, lv_obj_get_height(A.label) > lv_obj_get_content_height(A.box) ? LV_ALIGN_BOTTOM_LEFT : LV_ALIGN_TOP_LEFT, 0, 0);
}

static void field_show(void)
{
    if(!A.buf[0]) { lz_rebuild(); return; }             /* the placeholder has another ink */
    lv_label_set_text(A.label, A.buf);
    if(A.error) { A.error = NULL; lv_label_set_text(A.err, ""); }
    field_place();
}

static void done(uint32_t id, const char *note)
{
    /* the channel's page takes the place of this one, so that Back leads to the list */
    if(S.nav_depth > 0) S.view = S.nav_stack[--S.nav_depth];
    lz_nav_forget_place();
    if(id) lz_open_channel(id, note);
    else { S.nav_stack[S.nav_depth++] = S.view; lz_back(); }
}

static void add_submit(void)
{
    if(!lz_channel_typing()) return;
    uint32_t id = 0;
    lz_chan_result_t r = LZ_CHAN_OK;
    if(!A.buf[0]) return;
    switch(A.at) {
        case A_NEW:
            r = lz_chan_new(A.buf, &id);
            if(r == LZ_CHAN_OK) { done(id, "The channel is ready. Share it so that others can join."); return; }
            break;
        case A_NAME:
            snprintf(A.name, sizeof A.name, "%s", A.buf);
            add_to(A_KEY);
            return;
        case A_KEY:
            r = lz_chan_join(A.name, A.buf, &id);
            if(r == LZ_CHAN_OK) { done(id, "You joined. If nothing arrives, compare the name and the key with the others."); return; }
            break;
        case A_LINK: {
            lz_chan_added_t got;
            r = lz_chan_add_link(A.buf, &got);
            if(r == LZ_CHAN_OK || (r == LZ_CHAN_THERE && got.other_radio)) {
                done(got.added + got.there > 1 && !got.other_radio ? 0 : got.id, !got.other_radio ? "You joined."
                     : "You joined, but the people in this channel use radio settings this device does not have. It does not hear them.");
                if(got.other_radio && got.preset >= 0) { P.preset = got.preset; P.slot = got.slot; lz_rebuild(); }
                return;
            }
            if(r == LZ_CHAN_PUBLIC && got.other_radio) {
                if(got.preset < 0) A.error = "This link is for radio settings this device does not have";
                else {
                    snprintf(A.other, sizeof A.other, "This is the public channel of %s. You can change to it in Settings, Meshtastic preset", mt_preset_by(got.preset)->name);
                    if(got.preset == mt_radio().p->num)
                        snprintf(A.other, sizeof A.other, "This is the public channel on frequency slot %d. You can change to it in Settings, Meshtastic preset",
                                 got.slot ? got.slot : mt_preset_auto_slot(mt_radio().p, ""));
                    A.error = A.other;
                }
                lz_rebuild();
                return;
            }
            break;
        }
        default: return;
    }
    if(r == LZ_CHAN_THERE && id) { done(id, lz_chan_result_text(r)); return; }
    A.error = lz_chan_result_text(r);
    lz_rebuild();
}

/* Back within the steps. False: leave the screen */
bool lz_channel_back(void)
{
    if(S.view == LZ_V_CHANNEL && P.at != P_PAGE) { page_to(P_PAGE); return true; }
    if(!lz_channel_typing()) return false;
    add_to(A.at == A_KEY ? A_NAME : A_MENU);
    return true;
}
static void add_cancel(void) { lz_channel_back(); }

void lz_channel_key(lz_key_t k, char c)
{
    size_t n = strlen(A.buf);
    size_t cap = A.at == A_NEW || A.at == A_NAME ? MT_CHAN_NAME_MAX : A.at == A_KEY ? LZ_CHAN_KEY_TEXT - 1 : LZ_CHAN_INPUT_MAX - 1;
    if(k == LZ_K_ENTER) add_submit();
    else if(k == LZ_K_BACK || (k == LZ_K_DEL && !n)) lz_channel_back();
    else if(k == LZ_K_DEL) { A.buf[n - 1] = 0; field_show(); }
    else if(k == LZ_K_CHAR && c >= 32 && c < 127 && n < cap) {
        A.buf[n] = c;
        A.buf[n + 1] = 0;
        if(n) field_show(); else lz_rebuild();
    }
}

static void menu_activate(int idx) { add_to(idx == 0 ? A_NEW : idx == 1 ? A_NAME : A_LINK); }

void lz_scr_channel_add(lv_obj_t *root)
{
    lv_obj_t *body = lq_body(root, false);
    if(A.at == A_MENU) {
        lv_obj_t *g = lq_group(body);
        row(g, 0, LZ_I_TAG, LQ_TILE_TEAL, "New channel", "Makes a key that you share", true);
        row(g, 1, LZ_I_KEY, LQ_TILE_AMBER, "Join with a key", "Name and key", true);
        row(g, 2, LZ_I_PUBLIC, LQ_TILE_BLUE, "Join with a link", "From the Meshtastic app", true);
        lq_header(root, "Add channel", NULL, true);
        lz_nav_set(1, 3, menu_activate);
        return;
    }
    text(body, STEP[A.at].say, LQ_INK_MUTED);
    A.box = lq_glass(body, LQ_GLASS_DARKER, LQ_R_ROW);
    lv_obj_set_size(A.box, lv_pct(100), A.at == A_LINK ? 80 : A.at == A_KEY ? 42 : 28);
    lv_obj_set_style_border_width(A.box, 2, 0);
    lv_obj_set_style_border_color(A.box, lq_ink(LQ_INK_MESH), 0);
    lv_obj_set_style_border_opa(A.box, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_hor(A.box, 8, 0);
    lv_obj_set_style_pad_ver(A.box, 5, 0);
    A.label = text(A.box, A.buf[0] ? A.buf : STEP[A.at].hint, A.buf[0] ? LQ_INK_PRIMARY : LQ_INK_MUTED);
    lv_obj_add_flag(A.label, LZ_FLAG_SECRET);
    field_place();
    A.err = text(body, A.error ? A.error : "", LQ_INK_DANGER);

    lv_obj_t *btns = lq_obj(body);
    lv_obj_set_size(btns, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(btns, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(btns, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(btns, 8, 0);
    lz_on_click(lq_button(btns, "Back", false, NULL, NULL), add_cancel);
    lz_on_click(lq_button(btns, STEP[A.at].go, true, NULL, "Enter"), add_submit);
    lq_header(root, STEP[A.at].title, NULL, true);
    lz_nav_set(1, 0, NULL);             /* keys: lz_channel_key() */
}
