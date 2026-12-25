/**
 * Finger tests (part of `program --selftest`): what lights up at touch-down,
 * what a drag does with it, that the focus lens moves in the first frame, and
 * that a slide is no tap.
 */
#include "lvgl.h"
#include "ui/ui.h"
#include "ui/lq/lq.h"
#include "services/wifi.h"
#include <SDL.h>
#include <stdio.h>
#include <string.h>

static const lv_color_t *g_fb;
static lv_indev_t *g_finger;
static int  g_x, g_y, g_fails;
static bool g_down;

static void read_cb(lv_indev_drv_t *drv, lv_indev_data_t *data)
{
    (void)drv;
    data->point.x = g_x; data->point.y = g_y;
    data->state = g_down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    lz_press_aim(g_finger, data);
}

/* only the finger's own report is handled: other timers would add noise */
static void finger(bool down, int x, int y)
{
    g_down = down; g_x = x; g_y = y;
    lv_indev_read_timer_cb(g_finger->driver->read_timer);
    lv_refr_now(NULL);
}
static void settle(void)        /* the tap's own work is deferred */
{
    for(int i = 0; i < 3; i++) { SDL_Delay(2); lv_timer_handler(); }
    lv_refr_now(NULL);
}

static void check(bool ok, const char *what)
{
    printf("%s: touch: %s\n", ok ? "ok  " : "FAIL", what);
    if(!ok) g_fails++;
}

static lv_color_t g_snap[LZ_W * LZ_H];
static void snap(void) { lv_refr_now(NULL); memcpy(g_snap, g_fb, sizeof g_snap); }
/* 0 = nothing changed since snap(), 1 = only inside obj, 2 = also elsewhere */
static int changed(lv_obj_t *obj)
{
    lv_area_t a; int r = 0;
    lv_obj_get_coords(obj, &a);
    for(int i = 0; i < LZ_W * LZ_H; i++) {
        if(g_snap[i].full == g_fb[i].full) continue;
        lv_point_t p = { (lv_coord_t)(i % LZ_W), (lv_coord_t)(i / LZ_W) };
        if(!_lv_area_is_point_on(&a, &p, 0)) return 2;
        r = 1;
    }
    return r;
}

/* the tappable object there, whatever lies on it */
static lv_obj_t *at(int x, int y)
{
    lv_point_t p = { (lv_coord_t)x, (lv_coord_t)y };
    lv_obj_t *o = lv_indev_search_obj(lv_scr_act(), &p);
    while(o && !lv_obj_has_flag(o, LZ_FLAG_TAPPABLE)) o = lv_obj_get_parent(o);
    return o;
}

/* ===== a slide is no tap =====
 * Where there is nothing to scroll, LVGL calls every touch a click. */

const char *focus_case_open(int c, int look);      /* focus_test.c */
void focus_case_close(int c);
void focus_ages(void);

/* down, on by dx, dy in three steps, a rest that is long enough for a long press, up */
static void touch(lv_point_t p, int dx, int dy, bool rest)
{
    for(int i = 0; i <= 3; i++) finger(true, p.x + dx * i / 3, p.y + dy * i / 3);
    if(rest) { SDL_Delay(450); finger(true, p.x + dx, p.y + dy); }
    finger(false, p.x + dx, p.y + dy); settle();
}
#define TAP(p)  touch(p, 0, 0, false)
#define HOLD(p) touch(p, 0, 0, true)

static void show(lz_view_t v)
{
    S.view = v; S.focus = 0; S.nav_depth = 0;
    lz_rebuild(); settle();
}
/* Messages with a single chat: that list fits on the screen */
static lv_obj_t *one_chat(void)
{
    S.msg_tab = LZ_TAB_DMS; S.msg_filter = LZ_FILT_MC;
    show(LZ_V_MESSAGES);
    return at(160, 90);
}
/* one of focus_test.c's long chats, at its beginning */
static void chat_in(int look, const char *want)
{
    const char *name;
    for(int c = 0; (name = focus_case_open(c, look)) != NULL && strcmp(name, want) != 0; c++) focus_case_close(c);
    settle();
}
static void chat(const char *want) { chat_in(0, want); }

static lv_point_t mid(const lv_obj_t *o)
{
    return (lv_point_t){ (lv_coord_t)((o->coords.x1 + o->coords.x2) / 2), (lv_coord_t)((o->coords.y1 + o->coords.y2) / 2) };
}
static lv_obj_t *label(lv_obj_t *in, const char *text)
{
    if(lv_obj_has_class(in, &lv_label_class) && strcmp(lv_label_get_text(in), text) == 0) return in;
    lv_obj_t *l = NULL;
    for(uint32_t i = 0; !l && i < lv_obj_get_child_cnt(in); i++) l = label(lv_obj_get_child(in, (int32_t)i), text);
    return l;
}
static lv_point_t says(const char *text)           /* the middle of the row or button that says so */
{
    lv_obj_t *o = label(lz_ui_root(), text);
    while(o && !lv_obj_has_flag(o, LZ_FLAG_TAPPABLE)) o = lv_obj_get_parent(o);
    if(!o) { printf("info: nothing says %s\n", text); check(false, "there is something to tap"); }
    return o ? mid(o) : (lv_point_t){ 0, 0 };
}
static lv_point_t bubble(int msg)
{
    lv_obj_t *w = lv_obj_get_child(lz_nav_scroll(), msg + 1);          /* after the caption */
    lv_obj_scroll_to_view(w, LV_ANIM_OFF); settle();
    return mid(lv_obj_get_child(w, 0));
}

static void slide_tests(void)
{
    focus_ages();                                  /* or a row could be built again meanwhile */
    lz_thread_rt *t = NULL;
    for(int i = 0; i < lz_svc_thread_count_all(); i++) if(lz_svc_thread_at(i)->net == LZ_NET_MC) t = lz_svc_thread_at(i);
    lv_obj_t *row = one_chat(), *list = lz_nav_scroll();
    if(!t || !row || !list) { check(false, "there is a list with one chat"); return; }
    const int unread = t->unread;
    const lv_point_t p = { 160, 90 };              /* on that chat */
    check(lv_obj_get_scroll_top(list) <= 0 && lv_obj_get_scroll_bottom(list) <= 0, "in a list that fits on the screen");

    static const struct { int dx, dy; const char *what; } WAY[] = {
        { 0, 60, "a slide down opens nothing" }, { 0, -60, "nor one up" }, { 60, 0, "nor one to the right" }, { -60, 0, "nor one to the left" } };
    for(int i = 0; i < 4; i++) {
        row = one_chat(); snap();
        finger(true, p.x, p.y);
        bool lit = lz_press_lit() == row;
        finger(true, p.x + WAY[i].dx / 3, p.y + WAY[i].dy / 3);
        check(lit && !lz_press_lit() && changed(row) == 0, "a slide puts the light out");
        touch(p, WAY[i].dx, WAY[i].dy, false);
        check(S.view == LZ_V_MESSAGES && !lz_press_lit() && changed(row) == 0, WAY[i].what);
    }
    one_chat(); finger(true, p.x, p.y); finger(true, p.x, p.y + 60); finger(true, p.x, p.y); finger(false, p.x, p.y); settle();
    check(S.view == LZ_V_MESSAGES, "nor one that comes back");
    one_chat(); finger(true, p.x, p.y); finger(false, p.x, p.y + 60); settle();
    check(S.view == LZ_V_MESSAGES && !lz_press_lit(), "nor one so fast that only its two ends are seen");

    /* news from the radio meanwhile: LVGL presses the new row then, if the finger is not on its text */
    row = one_chat();
    lv_point_t q = { p.x, (lv_coord_t)(row->coords.y1 + 1) };
    finger(true, q.x, q.y); finger(true, q.x + 30, q.y);
    lz_rebuild(); settle();
    finger(true, q.x + 30, q.y);
    bool pressed = g_finger->proc.types.pointer.act_obj == at(q.x, q.y), lit = lz_press_lit() != NULL;
    finger(false, q.x + 30, q.y); settle();
    check(pressed && !lit && S.view == LZ_V_MESSAGES, "nor one while the list is built again");

    static const int PX[] = { 10, 15, 16 };
    for(int i = 0; i < 3; i++) {
        char what[40]; snprintf(what, sizeof what, "%d px are %s tap", PX[i], PX[i] > 15 ? "no" : "still a");
        one_chat(); touch(p, 0, PX[i], false);
        check(S.view == (PX[i] > 15 ? LZ_V_MESSAGES : LZ_V_CONVO), what);
    }
    one_chat(); touch(p, 0, 60, false); TAP(p);
    check(S.view == LZ_V_CONVO && S.convo == t, "a tap right after a slide opens the chat");
    one_chat(); touch(p, 0, 60, false); lz_ui_key(LZ_K_ENTER, 0); settle();
    check(S.view == LZ_V_CONVO, "so does Enter");
    row = one_chat(); touch(p, 0, 60, false);
    if(S.view == LZ_V_MESSAGES) { lv_event_send(row, LV_EVENT_SHORT_CLICKED, NULL); settle(); }
    check(S.view == LZ_V_CONVO, "and code that sends the event");

    t->muted = false; one_chat(); touch(p, 60, 0, true);
    check(!t->muted && S.view == LZ_V_MESSAGES, "a slide that comes to rest silences no chat");
    t->muted = false; one_chat(); HOLD(p);
    check(t->muted && S.view == LZ_V_MESSAGES, "a long press does");
    t->muted = false; t->unread = unread;

    one_chat(); q = says("Channels"); touch(q, -40, 0, false);
    check(S.msg_tab == LZ_TAB_DMS, "a slide from a tab does not change to it");
    one_chat(); TAP(q);
    check(S.msg_tab == LZ_TAB_CHANNELS, "a tap does");

    S.msg_tab = LZ_TAB_DMS; S.msg_filter = LZ_FILT_ALL;
    show(LZ_V_MESSAGES);
    check(lv_obj_get_scroll_bottom(lz_nav_scroll()) > 60, "in a list that scrolls");
    touch(p, 60, 0, false);
    check(S.view == LZ_V_MESSAGES, "a slide to the side opens nothing");
    show(LZ_V_MESSAGES); touch(p, 0, 60, false);
    check(S.view == LZ_V_MESSAGES, "nor one down when it is at its top");
    show(LZ_V_MESSAGES); finger(true, 160, 180); finger(true, 190, 180); finger(true, 190, 160); finger(true, 190, 130);
    check(lv_obj_get_scroll_y(lz_nav_scroll()) > 0, "one that begins to the side still scrolls");
    finger(false, 190, 130); settle();
    check(S.view == LZ_V_MESSAGES, "and opens nothing");

    lz_wifi_connect("Basecamp-2G", "trailpass"); show(LZ_V_WIFI);
    touch(says("Basecamp-2G"), 60, 0, true);
    check(lz_wifi_is_saved("Basecamp-2G"), "a slide that comes to rest forgets no network");
    show(LZ_V_WIFI); HOLD(says("TrailNet"));
    check(lz_wifi_is_saved("Basecamp-2G") && S.view == LZ_V_WIFI && !S.wifi_pw_mode, "nor does a long press on one that is not saved");
    show(LZ_V_WIFI); HOLD(says("Basecamp-2G"));
    check(!lz_wifi_saved_ssid() && S.view == LZ_V_WIFI, "one on the saved network does");
    lz_wifi_forget();

    chat("Chat, channel"); touch(bubble(0), 60, 0, true);
    check(S.view == LZ_V_CONVO, "a slide that comes to rest on a message does not open who wrote it");
    for(int look = 0; look < 3; look++) {          /* the bubble is put together differently */
        const lz_msg_rt *m;
        chat_in(look, "Chat, channel"); S.contact_sel = NULL; HOLD(bubble(0));
        lz_node_rt *who = lz_svc_tail(&m) ? lz_svc_node_by_shortcode("T07") : NULL;
        check(who && !strncmp(m[0].text, "T07:", 4) && S.view == LZ_V_CONTACT && S.contact_sel == who, "a long press does");
    }

    chat("Chat, direct");
    const lz_msg_rt *m; int n = lz_svc_tail(&m);
    while(n > 1 && m[n - 1].status != LZ_MSG_FAILED) n--;
    lz_msg_rt *failed = (lz_msg_rt *)&m[n - 1], was = *failed;
    S.net_mt = false; lz_apply_networks();         /* so it fails again, and nothing waits for an answer */
    touch(bubble(n - 1), -60, 0, true);
    check(failed->pkt_id == was.pkt_id, "a slide that comes to rest sends no message again");
    *failed = was; HOLD(bubble(n - 1));
    check(failed->pkt_id != was.pkt_id, "a long press does");
    *failed = was; S.net_mt = true; lz_apply_networks();

    chat("Chat, direct"); q = says("Copy"); touch(q, 60, 0, false);
    check(!S.draft[0], "a slide from a quick reply writes nothing");
    chat("Chat, direct"); TAP(q);
    check(strcmp(S.draft, "Copy") == 0, "a tap does");
    chat("Chat, direct"); q = says("\xEE\xA2\x8E"); touch(q, 0, 60, false);
    check(S.view == LZ_V_CONVO, "a slide from the info button opens nothing");
    chat("Chat, direct"); TAP(q);
    check(S.view == LZ_V_CONTACT, "a tap does");

    /* where a swipe is meant */
    const lv_point_t empty = { 20, 200 }, card = { 160, 145 }, status = { 255, 12 };
    show(LZ_V_LOCK); TAP(empty);
    check(S.view == LZ_V_HOME, "a tap unlocks");
    show(LZ_V_LOCK); touch(empty, 0, -60, false);
    check(S.view == LZ_V_HOME, "so does a swipe");
    show(LZ_V_LOCK); touch(empty, 60, 0, true);
    check(S.view == LZ_V_HOME, "also a slow one");
    show(LZ_V_LOCK); touch(card, 0, -60, false);
    check(S.view == LZ_V_HOME, "and one that starts on the message");
    static const lv_point_t ON[] = { { 160, 222 }, { 97, 222 }, { 160, 172 } };       /* the hint, its ball, the cards behind the message */
    for(int look = 0; look < 3; look++) {
        S.settings.look = look; lq_set_look((lq_look_t)look); show(LZ_V_LOCK);
        int dead = 0, open = 0;
        for(int i = 0; i < LZ_W * LZ_H; i++) dead += !at(i % LZ_W, i / LZ_W);
        for(int i = 0; i < 6; i++) {
            show(LZ_V_LOCK); touch(ON[i / 2], 0, i % 2 ? -60 : 0, false);
            open += S.view == LZ_V_HOME;
        }
        if(dead || open < 6) printf("info: look %d: %d px do nothing, %d of 6 touches unlock\n", look, dead, open);
        check(lz_svc_unread_count() > 2 && open == 6, "a tap and a swipe on the hint and on the cards behind the message, too");
        check(!dead, "there is no spot that does nothing");
    }
    S.settings.look = 0; lq_set_look(LQ_LOOK_GLASS);
    t = lz_svc_top_unread(); const int news = t->unread;
    show(LZ_V_LOCK); TAP(card);
    check(S.view == LZ_V_CONVO && S.convo == t, "a tap on the message opens its chat");
    t->unread = news;
    show(LZ_V_HOME); TAP(status);
    check(S.view == LZ_V_CONTROL, "a tap on the status opens the Control Center");
    show(LZ_V_HOME); touch(status, 0, 60, false);
    check(S.view == LZ_V_CONTROL, "so does pulling it down");
    const int bright = S.settings.bright; const bool gps = S.settings.gps;
    show(LZ_V_CONTROL); touch(says("Brightness"), 60, 0, false);
    check(S.settings.bright != bright, "a drag along the brightness is a step");
    show(LZ_V_CONTROL); touch(says("GPS"), 60, 0, false);
    check(S.settings.gps == gps, "a slide from a switch there switches nothing");
    S.settings.bright = bright; S.settings.gps = gps; lz_apply_brightness(); lz_settings_save();

    const lv_point_t widget = { 40, 60 };
    show(LZ_V_HOME); finger(true, widget.x, widget.y); finger(false, widget.x, widget.y + 60); settle();
    check(S.view == LZ_V_HOME, "on Home a finger so fast that only its two ends are seen opens nothing");
    show(LZ_V_HOME); TAP(widget);
    check(S.view == LZ_V_MESHTASTIC, "a tap does");
    show(LZ_V_HOME);
}

int press_tests(const lv_color_t *fb)
{
    static lv_indev_drv_t drv;
    g_fb = fb;
    lv_indev_drv_init(&drv);
    drv.type = LV_INDEV_TYPE_POINTER;
    drv.read_cb = read_cb;
    drv.feedback_cb = lz_press_feedback;
    drv.scroll_limit = 6;
    g_finger = lv_indev_drv_register(&drv);
    lv_timer_pause(drv.read_timer);
    lq_lens_set_animate(false);

    for(int look = 0; look < 3; look++) {
        printf("info: look %d\n", look);
        S.settings.look = look; lq_set_look((lq_look_t)look);
        S.view = LZ_V_HOME; S.focus = 0; S.nav_depth = 0; lz_rebuild(); settle();
        lz_go(LZ_V_SETTINGS); settle();
        lv_obj_t *row = at(100, 150);
        check(row != NULL, "there is a row to press");
        if(!row) break;
        lv_obj_t *list = lv_obj_get_parent(row);
        while(list && !(lv_obj_has_flag(list, LV_OBJ_FLAG_SCROLLABLE) && lv_obj_get_scroll_bottom(list) > 0)) list = lv_obj_get_parent(list);
        if(!list) { check(false, "the list scrolls"); break; }
        snap();
        finger(true, 100, 150);
        check(changed(row) == 0, "a row in a list does not flash at once");
        SDL_Delay(45); finger(true, 101, 151);
        check(changed(row) == 1, "it lights up when the finger rests, and only it");
        finger(true, 100, 155);
        check(changed(row) == 1 && lv_obj_get_scroll_y(list) == 0, "5 px are still a tap");
        finger(true, 100, 143);
        check(g_finger->proc.types.pointer.scroll_obj == list, "7 px are a drag");
        lv_obj_scroll_to_y(list, 0, LV_ANIM_OFF); lv_refr_now(NULL);
        check(changed(row) == 0, "which puts the light out");
        finger(false, 100, 143); settle();
        lv_obj_scroll_to_y(list, 0, LV_ANIM_OFF); settle();

        row = at(100, 150);
        finger(true, 100, 150); finger(true, 100, 130); SDL_Delay(45); snap();
        finger(true, 100, 130);
        check(changed(row) == 0, "a swipe lights nothing");
        finger(false, 100, 130); settle();
        check(S.view == LZ_V_SETTINGS, "and opens nothing");

        lv_obj_scroll_to_y(list, 0, LV_ANIM_OFF); settle();
        row = at(100, 150);
        finger(true, 100, 150); SDL_Delay(45); finger(true, 100, 150);
        lz_rebuild(); settle();           /* the lit row is deleted under the finger */
        finger(false, 100, 150); settle();
        check(at(100, 150) != NULL, "a rebuild under the finger is harmless");
    }

    for(int x = 30; x <= 290; x += 65) {            /* icon, text, gap, value: all of a row is the row */
        S.view = LZ_V_HOME; S.nav_depth = 0; lz_go(LZ_V_SETTINGS); S.focus = 0; lz_rebuild(); settle();
        bool was = S.net_mt;                        /* that row is the Meshtastic switch */
        finger(true, x, 150); finger(false, x, 150); settle();
        char what[40]; snprintf(what, sizeof what, "a tap at x %d acts on the row", x);
        check(S.net_mt != was, what);
    }

    S.net_mt = true;
    static const lz_view_t WITH_BACK[] = { LZ_V_SETTINGS, LZ_V_CONTACTS, LZ_V_SYSTEM };
    for(int i = 0; i < 3; i++) {
        S.view = LZ_V_HOME; S.nav_depth = 0; lz_rebuild(); settle();
        lz_go(WITH_BACK[i]); settle();
        finger(true, 22, 24); settle();
        check(S.view == LZ_V_HOME, "the back button acts at touch-down");
        unsigned n = lz_rebuild_count();
        SDL_Delay(450); finger(true, 22, 24); finger(true, 60, 90); finger(false, 60, 90); settle();
        check(S.view == LZ_V_HOME && lz_rebuild_count() == n && lz_press_lit() == NULL, "and the same touch does nothing more");
    }

    S.settings.look = 0; lq_set_look(LQ_LOOK_GLASS);
    S.view = LZ_V_HOME; S.nav_depth = 0; lz_go(LZ_V_SETTINGS); S.focus = 0; lz_rebuild(); settle();
    lv_obj_scroll_to_y(lz_nav_focus_obj() ? lv_obj_get_parent(lv_obj_get_parent(lz_nav_focus_obj())) : lv_scr_act(), 0, LV_ANIM_OFF); settle();
    lz_ui_key(LZ_K_DOWN, 0); settle();
    lq_lens_set_animate(true);
    lv_obj_t *lens = NULL;
    for(uint32_t i = 0; i < lv_obj_get_child_cnt(lv_layer_top()); i++) {
        lv_obj_t *c = lv_obj_get_child(lv_layer_top(), (int32_t)i);
        if(!lv_obj_has_flag(c, LV_OBJ_FLAG_HIDDEN)) lens = c;
    }
    int y0 = lens ? lens->coords.y1 : 0;
    lz_ui_key(LZ_K_DOWN, 0);
    lv_obj_update_layout(lv_layer_top());
    lv_obj_t *to = lz_nav_focus_obj();
    int moved = lens ? lens->coords.y1 - y0 : 0, way = to ? to->coords.y1 - y0 : 0;
    if(way < 0) { way = -way; moved = -moved; }       /* the list can have scrolled up under it */
    printf("info: %d of %d px\n", moved, way);
    check(moved > 0 && moved < way, "the lens is on its way before the first frame");
    lq_lens_set_animate(false);      /* the scroll tests compare pictures of a lens at rest */
    slide_tests();
    return g_fails;
}
