/**
 * In-place update tests (part of `program --selftest`): moving the focus or
 * typing without lz_rebuild() must draw exactly what a rebuild draws.
 *
 * Every screen is driven with real keys three times in each look:
 *   1. with every step rebuilding (lz_nav_set_fast(false)): reference frames
 *   2. in place: each frame must equal the reference, without any rebuild
 *   3. in place, with an extra lz_rebuild() after each step that must change
 *      nothing: same scroll offset, same focus, same pixels
 * A rebuild starts from the scroll position the screen had, in all three.
 * place_tests() checks the rules for that position themselves.
 * Frames are compared after the partial redraw and again after a forced full
 * one, so an area that was not invalidated shows up too.
 */
#include "lvgl.h"
#include "ui/ui.h"
#include "ui/ui_debug.h"
#include "ui/scroller.h"
#include "ui/lq/lq.h"
#include "services/mt_channels.h"
#include "services/mt_position.h"
#include "services/mesh.h"
#include "services/wifi.h"
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NPX (LZ_W * LZ_H)
#define MAX_KEYS 200

static const lv_color_t    *g_fb;
static const unsigned long *g_flushed;

static void render(void)
{
    lv_timer_handler();      /* deferred list recycling */
    lz_sc_run();
    lv_refr_now(NULL);
}

/* the scrolling container of the screen, or NULL */
static lv_obj_t *scroller(void)
{
    lv_obj_t *root = lz_ui_root();
    for(uint32_t i = 0; i < lv_obj_get_child_cnt(root); i++) {
        lv_obj_t *c = lv_obj_get_child(root, (int32_t)i);
        if(lv_obj_has_flag(c, LV_OBJ_FLAG_SCROLLABLE)) return c;
    }
    return NULL;
}

/* u/d/l/r = trackball, < = Del, [ ] = swipe the list by hand, others = typed */
static bool g_typing;
#define TEST_TIME 1781274180u
static uint32_t mid_minute(uint32_t ts) { return ts ? ts + (TEST_TIME - ts) % 60 - 30 : 0; }
static void same_time(void) { lz_svc_set_time(TEST_TIME); }   /* ages on screen must not tick between runs */
static void press(char k)
{
    same_time();
    lz_note_activity();
    if(g_typing && k != '<') { lz_ui_key(LZ_K_CHAR, k); return; }
    switch(k) {
        case 'u': lz_ui_key(LZ_K_UP, 0); break;
        case 'd': lz_ui_key(LZ_K_DOWN, 0); break;
        case 'l': lz_ui_key(LZ_K_LEFT, 0); break;
        case 'r': lz_ui_key(LZ_K_RIGHT, 0); break;
        case '<': lz_ui_key(LZ_K_DEL, 0); break;
        case '\n': lz_ui_key(LZ_K_ENTER, 0); break;
        case '[': case ']': {
            lv_obj_t *s = scroller();
            int room = k == ']' ? lv_obj_get_scroll_bottom(s) : lv_obj_get_scroll_top(s);
            int by = room < 130 ? room : 130;
            lv_obj_scroll_by(s, 0, k == ']' ? -by : by, LV_ANIM_OFF);
            break;
        }
        default: lz_ui_key(LZ_K_CHAR, k); break;
    }
}

/* ---- screens ---- */
static void at(lz_view_t v) { S.view = v; }
static lz_local_app_t find_app(const char *id)
{
    lz_local_app_t a[LZ_MAX_LOCAL_APPS], none;
    memset(&none, 0, sizeof none);
    int n = lz_svc_scan_apps(a, LZ_MAX_LOCAL_APPS);
    for(int i = 0; i < n; i++) if(!strcmp(a[i].id, id)) return a[i];
    return none;
}
static void s_home(void)     { at(LZ_V_HOME); S.home_page = 0; S.focus = 5; }
static void s_home_edit(void)
{
    remove("lzdata_shots/home.cfg");
    lz_home_storage_ready();
    s_home(); lz_rebuild();
    lz_ui_key(LZ_K_CHAR, '2');
}
static void s_dms(void)      { at(LZ_V_MESSAGES); S.msg_tab = LZ_TAB_DMS; }
static void s_dms_hint(void) { s_dms(); S.hints = true; }
static void s_chans(void)    { at(LZ_V_MESSAGES); S.msg_tab = LZ_TAB_CHANNELS; }
static void s_mt(void)       { at(LZ_V_MESHTASTIC); S.mt_tab = 0; }
static uint32_t g_chan;
static void s_channels(void)
{
    at(LZ_V_MESHTASTIC); S.mt_tab = 1;
    if(!lz_chan_count()) { lz_chan_new("Family", &g_chan); for(int i = 0; i < 5; i++) { char n[8]; uint32_t id; snprintf(n, sizeof n, "Trail%d", i); lz_chan_new(n, &id); } }
}
static void s_channel(void)      { s_channels(); lz_open_channel(g_chan, NULL); }
static void s_channel_name(void) { s_channels(); lz_go(LZ_V_CHANNEL_ADD); lz_ui_key(LZ_K_ENTER, 0); }
static void s_channel_link(void) { s_channels(); lz_go(LZ_V_CHANNEL_ADD); S.focus = 2; lz_ui_key(LZ_K_ENTER, 0); }
static void s_settings(void);
static void s_where(void)        { s_channel(); S.focus = 3; lz_ui_key(LZ_K_ENTER, 0); }
static void s_longfast(void)     { s_channels(); lz_open_channel(0, NULL); }
static void s_position(void)     { at(LZ_V_POSITION); if(!S.focus) lz_pos_type("47.3769, 8.5417"); }
static void s_place(void)        { s_settings(); lz_go(LZ_V_POSITION); lz_ui_key(LZ_K_ENTER, 0); }
static void s_mc(void)       { at(LZ_V_MESHCORE); S.mc_tab = 0; }
static void s_store(void)    { at(LZ_V_APPSTORE); }
static void s_store_dev(void){ at(LZ_V_APPSTORE); S.settings.developer = true; }
static void s_store_app(void){ at(LZ_V_APPSTORE); lz_rebuild(); lz_store_open("weather.mesh"); }
static void s_app(void)      { at(LZ_V_LOCALAPP); S.local_app_sel = find_app("weather.mesh"); }
static void s_app_run(void)
{
    at(LZ_V_LOCALAPP_RUN);
    S.local_app_sel = find_app("weather.mesh");
    lz_svc_start_local_app(&S.local_app_sel, &S.local_app_run);
    S.local_app_run.action_count = LZ_LOCAL_APP_ACTION_MAX;            /* enough rows to scroll */
    for(int i = 0; i < LZ_LOCAL_APP_ACTION_MAX; i++) snprintf(S.local_app_run.actions[i].label, sizeof S.local_app_run.actions[i].label, "Action %d", i);
}
static void s_contacts(void) { at(LZ_V_CONTACTS); }
static void s_contacts_hint(void) { at(LZ_V_CONTACTS); S.hints = true; }
static void s_contact(void)  { at(LZ_V_CONTACT); S.contact_sel = lz_svc_node_by_name("Ava Reyes"); }
static void s_settings(void) { at(LZ_V_SETTINGS); }
static void s_set_hint(void) { at(LZ_V_SETTINGS); S.hints = true; }
static void s_files(void)    { at(LZ_V_FILES); }
static void s_files_dir(void)     /* open volume 1; there is no way back to the list, so only once */
{
    static bool open;
    at(LZ_V_FILES); lz_rebuild();
    if(!open) lz_ui_key(LZ_K_ENTER, 0);
    open = true;
}
static void s_wifi(void)     { at(LZ_V_WIFI); }
static void s_tz(void)       { at(LZ_V_TZPICK); S.focus = 9; }
static void s_preset(void)   { at(LZ_V_MTPRESET); }
static void s_control(void)  { at(LZ_V_CONTROL); }
static void s_search(void)   { at(LZ_V_SEARCH); snprintf(S.search_q, sizeof S.search_q, "e"); }
static void s_onboard(void)  { at(LZ_V_ONBOARD); S.ob_step = 2; S.focus = 2; snprintf(S.ob_long, sizeof S.ob_long, "Jess"); }
static void s_name(void)     { at(LZ_V_ONBOARD); S.ob_step = 0; }
static void s_wifi_pw(void)  { at(LZ_V_WIFI); S.wifi_pw_mode = true; snprintf(S.wifi_pw_ssid, sizeof S.wifi_pw_ssid, "TrailNet"); }
static void s_term(void)     { at(LZ_V_TERMINAL); }

/* Conversations of 32 messages, from "ok" to six lines; in a channel only others
 * talk. No other screen lists them. */
void lz_store_append(const char *addr, const lz_msg_rt *m);
static void chat(lz_thread_rt *t, const char *addr, const char *name)
{
    static const char *const SAY[] = {
        "ok", "On my way", "Copy that, see you at the trailhead in about twenty minutes", "\U0001F989", "10-4",
        "Does anyone have a repeater on the north ridge? I can hear two nodes but neither answers when I ask for a route, so maybe the battery is empty again.",
        "Yes, all good here", "The weather station says 12 degrees and light wind from the west, no rain before the evening.",
        "Signal is weak at the lake, move up a bit", "lol", "Testing the new antenna: 5.5 dB better than the old one, and it hears the hill now" };
    static const uint8_t STATUS[] = { LZ_MSG_DELIVERED, LZ_MSG_DELIVERED, LZ_MSG_FAILED };
    if(!t->addr[0]) {
        const lz_msg_rt *have;
        snprintf(t->addr, sizeof t->addr, "%s", addr);
        snprintf(t->name, sizeof t->name, "%s", name);
        snprintf(t->path, sizeof t->path, t->is_channel ? "broadcast" : "2 hops");
        lz_svc_open_thread(t);
        for(int i = lz_svc_tail(&have); i < 32; i++) {
            lz_msg_rt m = { .self = !t->is_channel && t->messageable && (i % 5 == 1 || i % 7 == 3), .ts = TEST_TIME - 3600 + (uint32_t)i * 60 };
            if(m.self) m.status = STATUS[i % 3];
            snprintf(m.text, sizeof m.text, "%s%s", t->is_channel ? "T07: " : "", SAY[(i * 7 + i / 11) % 11]);
            lz_store_append(addr, &m);
        }
    }
    at(LZ_V_CONVO);
    S.convo = t;
    lz_svc_open_thread(t);
}
static void s_chat_channel(void)
{
    static lz_thread_rt t = { .net = LZ_NET_MT, .node_num = LZ_BROADCAST, .messageable = true, .is_channel = true };
    chat(&t, "tchannel", "LongFast");
}
static void s_chat_direct(void)
{
    static lz_thread_rt t = { .net = LZ_NET_MT, .node_num = 0x7e570001u, .messageable = true };
    chat(&t, "tdirect", "Test_node 01");
}
static void s_chat_readonly(void)
{
    static lz_thread_rt t = { .net = LZ_NET_MC, .node_num = 0x7e570002u };
    chat(&t, "treadonly", "Repeater");
}
static void s_chat_typing(void) { s_chat_direct(); }
static void s_chat_emoji(void)
{
    s_chat_direct();
    lz_convo_pick_close();
    lz_rebuild();
    lz_ui_key(LZ_K_RIGHT, 0); lz_ui_key(LZ_K_RIGHT, 0);
    for(int i = 0; i < 10; i++) { lz_ui_key(LZ_K_UP, 0); lz_ui_key(LZ_K_LEFT, 0); }
}

#define D8 "dddddddd"
#define U8 "uuuuuuuu"
static const struct {
    const char *name;
    void (*setup)(void);
    const char *keys;
    int max_rebuilds;        /* of the in-place run */
    int steps;               /* the focus must really move this often */
} CASES[] = {
    { "Home",                  s_home,      "rrldduurruull", 0, 5 },   /* 2 page flips */
    { "Home, all pages",       s_home,      "uuuulldddrrruurrrrrrrrdduuullllllllllldddllll", 0, 20 },
    { "Home, editing",         s_home_edit, "uuulrddddlluurrrrrruull", 0, 12 },
    { "Home, moving an app",   s_home_edit, "\nrrd\nu\nrrrrr\n\nlllluu<\nddd\n\nrrrrrrrrrr\nllll", 0, 20 },
    { "Home, moving a widget", s_home_edit, "u\nrrd\n\nrrr\n\nlld\n", 0, 5 },
    { "Home, removing",        s_home_edit, "xxd\nuuuu\nddxx\nuuuu\ndxxxx", 0, 3 },
    { "Home, picker",          s_home_edit, "xux+dddduuu\n+d\n", 4, 6 },   /* it opens and closes */
    { "Messages, direct",      s_dms,       D8 D8 D8 "uuu" U8 U8 U8 "dd]d]u[u", 0, 20 },
    { "Messages, hints",       s_dms_hint,  D8 D8 U8 U8, 0, 15 },
    { "Messages, channels",    s_chans,     "ddduuu", 0, 0 },
    { "Meshtastic nodes",      s_mt,        D8 D8 D8 D8 D8 "uuuu" U8 U8 U8 U8 U8 "ddd]d]]u[[d[[[[uu", 0, 70 },
    { "Meshtastic channels",   s_channels,  D8 U8 "dduu]d]u[[d", 0, 14 },
    { "One channel",           s_channel,   "dddduuuu", 0, 6 },
    { "Who sees where we are", s_where,     "dddduuuu", 0, 6 },
    { "LongFast",              s_longfast,  "du", 0, 2 },
    { "My position",           s_position,  "du", 0, 2 },
    { "Meshtastic preset",     s_preset,    D8 "ddduuuu" U8, 0, 16 },
    { "MeshCore contacts",     s_mc,        D8 D8 U8 U8 "dd", 0, LZ_MESHCORE_ENABLED ? 10 : 0 },
    { "App Store",             s_store,     D8 "dddd" U8 "uuuudd]u", 0, 20 },
    { "App Store, developer",  s_store_dev, D8 "dddd" U8 "uuuu", 0, 20 },
    { "App Store, one app",    s_store_app, D8 "dd" U8 "uu", 0, 8 },
    { "Local app details",     s_app,       "dddduudduuuu", 2, 8 },   /* OPEN has its own ring: rebuilds */
    { "Local app running",     s_app_run,   "ddddduuuuu", 0, 4 },
    { "Contacts",              s_contacts,  D8 D8 D8 D8 "uuuu" U8 U8 U8 U8 "dd]]u[[[d", 0, 50 },
    { "Contacts, hints",       s_contacts_hint, D8 D8 U8 U8, 0, 30 },
    { "Contact detail",        s_contact,   "duddu", 0, 5 },
    { "Settings",              s_settings,  D8 D8 "dduuu" U8 U8 "ddd]d[[u", 0, 34 },
    { "Settings, hints",       s_set_hint,  D8 D8 "dd" U8 U8, 0, 32 },
    { "Files, volumes",        s_files,     "rlrl", 0, 3 },
    { "Files, folder",         s_files_dir, D8 D8 D8 U8 U8 U8 "dd", 0, 6 },
    { "Wi-Fi",                 s_wifi,      D8 "u" U8 "dd", 0, 10 },
    { "Time zone",             s_tz,        "dddddd" U8 U8 "dddd", 0, 20 },
    { "Control centre",        s_control,   "drldrldrluuudd", 0, 11 },
    { "Search",                s_search,    D8 D8 U8 U8 "dd", 0, 8 },
    { "Onboarding networks",   s_onboard,   "uuuddduu", 0, 5 },
    /* typing: only the first letter and the last delete change the layout */
    { "Onboarding name",       s_name,      "Jessica Longname of the ridge<<<<<<", 1, 0 },
    { "Wi-Fi password",        s_wifi_pw,   "trailpass 1234 that is quite a long one<<<<", 1, 0 },
    { "Channel name",          s_channel_name, "Hike 12 and more<<<<<<<<<<<", 2, 0 },
    { "Place",                 s_place,     "47.3769, 8.5417<<<<<<<<", 2, 0 },
    { "Channel link",          s_channel_link, "https://meshtastic.org/e/?add=true#CjESIFx0N2l5c2x5dGhpcyBpcyBub3QgYSByZWFsIGtleSBvZiBhbnlib2R5IGhlcmUgYXQgYWxsLiBub3Qgb25lLCBub3QgdHdvLCBub3QgdGhyZWU<<<<<<", 1, 0 },
    { "Terminal input",        s_term,      "mc login base secret and more<<<<<<<<<<<<<<<<<<<", 1, 0 },
    { "Chat, channel",         s_chat_channel,  "dddd]]u[[d[ud", 0, 0 },
    { "Chat, direct",          s_chat_direct,   "dddd]]u[[d[ud", 0, 0 },
    { "Chat, read-only",       s_chat_readonly, "dddd]]u[[d[ud", 0, 0 },
    { "Chat, typing",          s_chat_typing,   "On my way to the north ridge, wait there<<<<<<<<", 1, 0 },
    { "Chat, emoji picker",    s_chat_emoji,    "ddrrrrrrrrrrdduuulllllllllld", 0, 0 },
};
#define NCASES (int)(sizeof CASES / sizeof CASES[0])

static int case_of(const char *name)
{
    int c = 0;
    while(strcmp(CASES[c].name, name) != 0) c++;
    return c;
}

static void begin(int c, int look)
{
    same_time();
    S.focus = 0; S.hints = false; S.wifi_pw_mode = false; S.draft[0] = 0; S.search_q[0] = 0;
    S.nav_depth = 0; S.settings.developer = false; S.msg_filter = LZ_FILT_ALL;
    S.settings.look = look; lq_set_look((lq_look_t)look);
    CASES[c].setup();
    g_typing = CASES[c].setup == s_name || CASES[c].setup == s_wifi_pw || CASES[c].setup == s_channel_name || CASES[c].setup == s_channel_link || CASES[c].setup == s_place || CASES[c].setup == s_term || CASES[c].setup == s_chat_typing;
    lz_nav_forget_place();
    lz_rebuild();
    if(S.view == LZ_V_CONVO) lv_obj_scroll_to_y(scroller(), 0, LV_ANIM_OFF);     /* it opens at its end */
    render();
}

static void end(int c)
{
    lz_convo_pick_close();
    if(CASES[c].setup == s_home_edit) lz_home_storage_ready();
    if(CASES[c].setup == s_term) { while(S.view == LZ_V_TERMINAL) lz_ui_key(LZ_K_DEL, 0); }
}

static bool full_redraw_matches(void)
{
    static lv_color_t snap[NPX];
    memcpy(snap, g_fb, sizeof snap);
    lv_obj_invalidate(lv_scr_act());
    lv_refr_now(NULL);
    return memcmp(snap, g_fb, sizeof snap) == 0;
}

/* where two frames differ, for the failure message */
static void print_diff(const lv_color_t *a, const lv_color_t *b)
{
    int x1 = LZ_W, y1 = LZ_H, x2 = -1, y2 = -1;
    for(int i = 0; i < NPX; i++) {
        if(a[i].full == b[i].full) continue;
        int x = i % LZ_W, y = i / LZ_W;
        if(x < x1) x1 = x;
        if(x > x2) x2 = x;
        if(y < y1) y1 = y;
        if(y > y2) y2 = y;
    }
    printf("    pixels differ in %d,%d..%d,%d\n", x1, y1, x2, y2);
}

static int run_case(int c, int look)
{
    static lv_color_t snap[NPX];
    static int ref_focus[MAX_KEYS];
    const char *keys = CASES[c].keys;
    int n = (int)strlen(keys), bad = 0, moved = 0;
    if(n > MAX_KEYS) n = MAX_KEYS;
    lv_color_t *ref = malloc((size_t)n * sizeof snap);
    unsigned long px_ref = 0, px_fast = 0;

    lz_nav_set_fast(false);
    begin(c, look);
    for(int i = 0; i < n; i++) {
        unsigned long p = *g_flushed;
        press(keys[i]);
        if(g_typing || CASES[c].setup == s_chat_emoji) { same_time(); lz_rebuild(); }        /* lz_nav_set_fast is about focus only */
        render();
        px_ref += *g_flushed - p;
        memcpy(ref + (size_t)i * NPX, g_fb, sizeof snap);
        ref_focus[i] = S.focus;
    }
    end(c);

    lz_nav_set_fast(true);
    begin(c, look);
    unsigned rb = lz_rebuild_count();
    for(int i = 0, f = S.focus; i < n; i++) {
        unsigned long p = *g_flushed;
        press(keys[i]); render();
        px_fast += *g_flushed - p;
        if(S.focus != f) moved++;
        f = S.focus;
        bool same = memcmp(ref + (size_t)i * NPX, g_fb, sizeof snap) == 0;
        if(S.focus != ref_focus[i] || !same) { if(!bad++) printf("  %s: step %d '%c' differs from a rebuild (focus %d/%d)\n", CASES[c].name, i, keys[i], S.focus, ref_focus[i]), print_diff(ref + (size_t)i * NPX, g_fb); }
        else if(!full_redraw_matches()) { if(!bad++) printf("  %s: step %d '%c' left a stale area\n", CASES[c].name, i, keys[i]); }
    }
    rb = lz_rebuild_count() - rb;
    if((int)rb > CASES[c].max_rebuilds) { bad++; printf("  %s: %u rebuilds\n", CASES[c].name, rb); }
    if(moved < CASES[c].steps) { bad++; printf("  %s: focus moved only %d times\n", CASES[c].name, moved); }
    end(c);

    begin(c, look);
    for(int i = 0; i < n; i++) {
        press(keys[i]); render();
        if(keys[i] == '[' || keys[i] == ']') continue;   /* a swipe is not a focus step */
        lv_obj_t *s = scroller();
        int f = S.focus, y = s ? lv_obj_get_scroll_y(s) : 0;
        memcpy(snap, g_fb, sizeof snap);
        same_time(); lz_rebuild(); render();
        s = scroller();
        int y2 = s ? lv_obj_get_scroll_y(s) : 0;
        if(S.focus != f || y2 != y || memcmp(snap, g_fb, sizeof snap)) {
            if(!bad++) {
                printf("  %s: step %d '%c': a rebuild moves it (focus %d->%d scroll %d->%d)\n",
                       CASES[c].name, i, keys[i], f, S.focus, y, y2);
                print_diff(snap, g_fb);
            }
        }
    }
    end(c);
    free(ref);
    if(look == 0) printf("info: %-22s %3d steps, %2u rebuilds, %5.1f%% of the pixels of rebuilding\n", CASES[c].name, n, rb,
                         px_ref ? 100.0 * (double)px_fast / (double)px_ref : 0.0);
    return bad;
}

/* ---- where a list stays, scrolls to and comes back to ---- */
static int g_place_fails;
static void check(bool ok, const char *what)
{
    printf("%s: ui: %s (focus %d, scroll %d)\n", ok ? "ok  " : "FAIL", what, S.focus, scroller() ? lv_obj_get_scroll_y(scroller()) : -1);
    if(!ok) g_place_fails++;
}
static int  sy(void)            { return lv_obj_get_scroll_y(scroller()); }
static void keys(const char *k) { for(; *k; k++) press(*k); render(); }
static void go(lz_view_t v)     { lz_go(v); render(); }
static void back(void)          { lz_back(); render(); }
static void again(void)         { lz_rebuild(); render(); }

static int place_tests(void)
{
    int y, f;
    g_place_fails = 0;
    g_typing = false;
    begin(case_of("Messages, direct"), 0); S.view = LZ_V_HOME; again();

    static const lz_view_t LISTS[] = { LZ_V_SETTINGS, LZ_V_MESSAGES, LZ_V_CONTACTS };   /* plain, plain, virtual */
    for(int i = 0; i < 3; i++) {
        printf("info: %s\n", lz_view_name(LISTS[i]));
        go(LISTS[i]);
        for(int n = 0; n < 40 && sy() == 0; n++) keys("d");
        y = sy(); f = S.focus;
        check(y > 0, "rolling down scrolls in the end");
        keys("d"); check(sy() == y, "the step after a scroll needs none");
        keys("u"); check(sy() == y && S.focus == f, "nor does rolling back up inside the view");
        again();   check(sy() == y && S.focus == f, "a rebuild keeps the position");
        keys("]]"); y = sy(); again();
        check(sy() == y && S.focus == f, "also after a swipe away from the focused row");
        keys("d");  check(S.focus > f && sy() != y, "the next step goes back to the focus");
        y = sy(); f = S.focus;
        go(LZ_V_CONTROL); back();
        check(sy() == y && S.focus == f, "going back restores row and position");
        back(); go(LISTS[i]);
        check(sy() == 0 && S.focus == 0, "opening it again starts at the top");
        for(int n = 0; n < 80; n++) press('d');
        render(); check(lv_obj_get_scroll_bottom(scroller()) <= 0, "the last row shows the end");
        for(int n = 0; n < 80; n++) press('u');
        render(); check(sy() == 0, "the first row shows the top");
        back();
    }

    go(LZ_V_MESHTASTIC); S.mt_tab = 0; again();
    keys("dddddddd"); y = sy(); f = S.focus;
    keys("r"); check(S.mt_tab == 1 && S.focus == 0 && sy() == 0, "the other tab has its own position");
    keys("l"); check(S.mt_tab == 0 && S.focus == f && sy() == y && y > 0, "the first tab keeps its");
    back();

    S.settings.developer = true; go(LZ_V_APPSTORE);         /* a row fewer than without */
    for(int n = 0; n < 60; n++) press('d');
    render(); f = S.focus;
    S.settings.developer = false; again();
    check(S.focus <= f && lv_obj_get_scroll_bottom(scroller()) >= 0 && lz_nav_focus_obj(), "a list that changed length stays inside its content");
    back();

    go(LZ_V_SEARCH); snprintf(S.search_q, sizeof S.search_q, "e"); again();
    keys("dddddddddd"); y = sy(); f = S.focus;
    snprintf(S.search_q, sizeof S.search_q, "Ava"); again();         /* same screen, few results left */
    check(y > 0 && S.focus < f && sy() == 0 && lz_nav_focus_obj(), "a list that got shorter focuses its last row, scrolled back");
    S.search_q[0] = 0; back();
    return g_place_fails;
}

/* long lists for the tests, also those in scroll_test.c and draw_count.c */
/* half a minute away from the next change of any age on screen */
void focus_ages(void)
{
    same_time();
    const lz_node_rt *nds; int nn = lz_svc_nodes(&nds);
    for(int i = 0; i < nn; i++) ((lz_node_rt *)nds)[i].last_heard = mid_minute(nds[i].last_heard);
    for(int i = 0; i < lz_svc_thread_count_all(); i++) lz_svc_thread_at(i)->last_ts = mid_minute(lz_svc_thread_at(i)->last_ts);
}

void sim_store_demo(void);     /* appstore_test.c */

void focus_seed(void)
{
    sim_store_demo();
    /* long lists (not longer: 64-bit objects fill the 96 KB LVGL heap sooner): more heard nodes, contacts and chats than fit on screen */
    same_time();
    S.net_mc = true;
    for(int i = 0; i < 32; i++) {
        char id[12], name[24], sc[5];
        uint32_t num = 0x7e570000u + (uint32_t)i;
        snprintf(id, sizeof id, "!%08x", (unsigned)num);
        snprintf(name, sizeof name, "Test_node %02d \U0001F989", i);
        snprintf(sc, sizeof sc, "T%02d", i);
        lz_core_on_nodeinfo(num, id, name, sc, 0, "T-Deck", 5.5f);
        lz_node_rt *nd = lz_svc_node_by_num(num);
        if(nd && i < 28) lz_svc_add_contact(nd);
        if(i < 6) lz_core_on_text(num, lz_svc_identity()->num, "low_line \U0001F989 gjy_", 1, 5.5f);
        uint8_t pub[32] = { (uint8_t)(i + 1), 0x57 };
        if(i < 6) lz_core_on_mc_node(pub, name, 1, 4.0f);
    }
    focus_ages();
    lz_wifi_set_enabled(true);            /* the scan finishes by itself */
    for(int i = 0; i < 100 && lz_wifi_status() == LZ_WIFI_SCANNING; i++) { lz_wifi_loop(); lv_timer_handler(); SDL_Delay(20); }
}

/* the same screens for scroll_test.c; NULL = no more */
const char *focus_case_open(int c, int look)
{
    if(c >= NCASES) return NULL;
    begin(c, look);
    return CASES[c].name;
}
void focus_case_close(int c) { end(c); }
void focus_case_key(char k)  { press(k); }

int press_tests(const lv_color_t *fb);     /* press_test.c */

int focus_selftest(const lv_color_t *fb, const unsigned long *flushed)
{
    static const char *const LOOKS[3] = { "Glass", "Solid", "Outdoor" };
    int fails = 0;
    g_fb = fb; g_flushed = flushed;
    setvbuf(stdout, NULL, _IOLBF, 0);
    lz_note_activity();
    focus_seed();
    lz_sc_enable(false);          /* LVGL's own drawing; scroll_test.c compares the compositor with it */

    for(int c = 0; c < NCASES; c++) {
        int bad = 0;
        for(int look = 0; look < 3; look++) {
            int b = run_case(c, look);
            if(b) printf("  ^ look %s\n", LOOKS[look]);
            bad += b;
        }
        printf("%s: ui: %s in place == rebuild\n", bad ? "FAIL" : "ok  ", CASES[c].name);
        if(bad) fails++;
    }

    /* going back and forth for long must not pile anything up on the objects
     * (an LVGL object holds at most 63 event callbacks) */
    begin(case_of("Settings"), 0);
    unsigned rb = lz_rebuild_count();
    for(int i = 0; i < 300; i++) press(i & 1 ? 'u' : 'd');
    render();
    lv_obj_t *f = lz_nav_focus_obj();
    bool ok = f && f->spec_attr->event_dsc_cnt < 8 && lz_rebuild_count() == rb;
    printf("%s: ui: 300 focus steps leave the row's callbacks alone\n", ok ? "ok  " : "FAIL");
    if(!ok) fails++;

    /* the trackball scrolls the terminal (it once called itself forever) */
    g_typing = false; at(LZ_V_TERMINAL); lz_rebuild();
    press('u'); press('d');
    printf("ok  : ui: trackball in the Terminal returns\n");

    fails += place_tests();
    fails += press_tests(fb);

    lz_sc_enable(true);
    printf(fails ? "\nUI SELFTEST: %d FAILURE(S)\n" : "\nUI SELFTEST: all passed\n", fails);
    return fails;
}
