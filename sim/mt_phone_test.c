/* The phone app and this device: who may talk over Bluetooth (mt_pair.h), changes that belong
 * together (mt_admin.h), and what the user sees of it: the PIN, the note, the page "Phone app".
 * What the app itself gets to see is tested against the official package in tests/app_link. */
#include "../src/ui/ui.h"
#include "../src/ui/ui_debug.h"
#include "../src/ui/lq/lq.h"
#include "../src/ui/scroller.h"
#include "../src/services/debug_mirror.h"
#include "../src/services/debug_trace.h"
#include "../src/services/mesh.h"
#include "../src/services/mt_admin.h"
#include "../src/services/mt_channels.h"
#include "../src/services/mt_pair.h"
#include <stdio.h>
#include <string.h>

extern uint64_t sim_clock_us;
extern void sim_clock_set(bool own);
extern uint32_t sim_pair_pin;
extern bool sim_pair_wakes;
extern int sim_pair_phones, sim_pair_cancelled;

static int s_fails;
#define CHECK(cond, msg) do { bool ok_ = (cond); printf("%s: phone: %s\n", ok_ ? "ok  " : "FAIL", msg); if(!ok_) s_fails++; } while(0)

/* ---------- who may talk ---------- */
static void test_pair(void)
{
    mt_pair_t p;
    mt_pair_reset(&p);
    CHECK(!mt_pair_open(&p, 0) && !mt_pair_gone(&p, 0) && !mt_pair_done(&p, 0, true, true) && !mt_pair_late(&p, 999999), "nobody is there: nobody may talk");
    CHECK(mt_pair_connected(&p, 7, 1000) && !mt_pair_open(&p, 7) && !mt_pair_connected(&p, 8, 1000), "a new link may not talk yet, and a second one is turned away");
    bool six = true, differ = false;
    for(uint32_t r = 0; r < 3000000000u; r += 77777777u) { uint32_t pin = mt_pair_show(&p, r, 1000); six = six && pin >= 100000 && pin <= 999999 && p.pin == pin; differ = differ || pin != 100000; }
    CHECK(six && differ && !mt_pair_open(&p, 7), "the PIN has six digits, and showing it opens nothing");
    CHECK(!mt_pair_done(&p, 8, true, true) && !mt_pair_open(&p, 8) && p.pin, "another link's pairing does not count");
    CHECK(!mt_pair_done(&p, 7, true, false) && !mt_pair_open(&p, 7) && !p.pin && p.fails == 1, "encrypted but without the PIN: not enough");
    mt_pair_show(&p, 5, 2000);
    CHECK(!mt_pair_done(&p, 7, false, false) && !mt_pair_open(&p, 7) && p.fails == 2, "a wrong PIN: no");
    mt_pair_show(&p, 5, 3000);
    CHECK(mt_pair_wakes(&p) && mt_pair_gone(&p, 7) && !p.pin && p.fails == 3 && !mt_pair_wakes(&p), "gone while the PIN is shown: the PIN goes too, and after three failures it lights up nothing");
    CHECK(mt_pair_connected(&p, 9, 0xFFFFFF00u) && !mt_pair_late(&p, 0xFFFFFF00u + MT_PAIR_WAIT_MS) && mt_pair_late(&p, 0xFFFFFF01u + MT_PAIR_WAIT_MS), "a link without proof is cut after a minute, also when the clock wraps");
    mt_pair_show(&p, 5, 50000);
    CHECK(!mt_pair_late(&p, 50000 + MT_PAIR_WAIT_MS) && mt_pair_late(&p, 50001 + MT_PAIR_WAIT_MS), "a minute more to type the PIN");
    CHECK(mt_pair_done(&p, 9, true, true) && mt_pair_open(&p, 9) && !mt_pair_open(&p, 7) && !p.pin && mt_pair_wakes(&p) && !mt_pair_late(&p, 9999999), "paired: this one may talk, the failures are forgotten");
    mt_pair_show(&p, 5, 1);
    CHECK(!p.pin && mt_pair_open(&p, 9), "no PIN is shown for one that is paired");
    CHECK(!mt_pair_done(&p, 9, false, false) && !mt_pair_open(&p, 9), "a link that loses its encryption may not talk any more");
    mt_pair_done(&p, 9, true, true);
    CHECK(!mt_pair_gone(&p, 3) && mt_pair_open(&p, 9) && mt_pair_gone(&p, 9) && !mt_pair_open(&p, 9), "gone is gone, and only for the right one");
}

/* ---------- changes that belong together ---------- */
static uint32_t s_now;
static mt_admin_out_t s_out;
static mt_api_self_t s_self;

static void self_now(void)
{
    const lz_identity_t *me = lz_svc_identity();
    lz_phone_settings_t set;
    lz_phone_settings(&set);
    memset(&s_self, 0, sizeof s_self);
    s_self.num = me->num; s_self.long_name = me->long_name; s_self.short_name = me->short_name;
    s_self.batt = -1; s_self.nodeinfo_secs = 10800;
    s_self.tx_dbm = MT_ADMIN_TX_DBM[set.tx]; s_self.clock24 = set.clock24;
}
static int send_(const uint8_t *req, int n) { self_now(); mt_admin_set(&s_self, req, n, s_now, &s_out); return s_out.error; }
static int number(int field, uint32_t v)
{
    uint8_t b[12];
    int n = 0;
    for(uint32_t t = (uint32_t)field << 3; ; t >>= 7) { b[n++] = (uint8_t)((t & 127) | (t > 127 ? 128 : 0)); if(t <= 127) break; }
    for(; ; v >>= 7) { b[n++] = (uint8_t)((v & 127) | (v > 127 ? 128 : 0)); if(v <= 127) break; }
    return send_(b, n);
}
static int name(const char *l, const char *s)
{
    uint8_t b[80];
    int ln = (int)strlen(l), sn = (int)strlen(s);
    int n = snprintf((char *)b, sizeof b, "\x82\x02%c\x12%c%s\x1a%c%s", ln + sn + 4, ln, l, sn, s);
    return send_(b, n);
}
static int channel(int at, const char *nm)       /* with the key "AQ==" */
{
    uint8_t b[64];
    int nn = (int)strlen(nm);
    int n = snprintf((char *)b, sizeof b, "\x8a\x02%c\x08%c\x12%c\x12\x01\x01\x1a%c%s\x18\x02", nn + 11, at, nn + 5, nn, nm);
    return send_(b, n);
}
static bool is(const char *l) { return !strcmp(lz_svc_identity()->long_name, l); }

static void test_together(void)
{
    enum { BEGIN = 64, COMMIT = 65, RESET = 94 };
    lz_identity_t was = *lz_svc_identity();
    s_now = 0xFFFFF000u;                          /* the clock wraps in between */
    CHECK(name("Alone", "AL") == 0 && is("Alone") && !strcmp(s_out.note, "name"), "one change by itself is done at once");
    CHECK(number(BEGIN, 1) == 0 && name("Later", "LA") == 0 && is("Alone") && !s_out.note[0] && !s_out.show, "after begin nothing changes yet");
    s_now += 119000;
    CHECK(mt_admin_open(s_now) && channel(1, "Tour") == 0 && !lz_chan_count(), "neither do the channels");
    s_now += 119000;                              /* counted from the last message */
    CHECK(number(COMMIT, 1) == 0 && is("Later") && lz_chan_count() == 1 && !strcmp(s_out.note, "name, channels") && !mt_admin_open(s_now), "commit does all of it");

    number(BEGIN, 1); name("Slow", "SL");
    s_now += 120001;
    CHECK(!mt_admin_open(s_now) && channel(2, "Late") != 0 && s_out.why && number(COMMIT, 1) != 0 && is("Later") && lz_chan_count() == 1, "a change that stood still for two minutes: nothing is done, and the phone is told");
    number(BEGIN, 1); name("Slow", "SL");
    s_now += 120001;
    CHECK(number(COMMIT, 1) != 0 && s_out.why && is("Later"), "the same if only the commit is late");
    number(BEGIN, 1); name("Slow", "SL");
    s_now += 120001;
    CHECK(number(BEGIN, 1) == 0 && channel(2, "Two") == 0 && number(COMMIT, 1) == 0 && is("Later") && lz_chan_count() == 2, "after that a new begin starts afresh");

    number(BEGIN, 1); name("Half", "HA"); number(BEGIN, 1);
    CHECK(number(COMMIT, 1) == 0 && is("Half"), "a second begin goes on with the first");
    number(BEGIN, 1); name("Never", "NE");
    CHECK(number(RESET, 1) != 0 && s_out.why && name("Never2", "N2") != 0 && number(COMMIT, 1) != 0 && s_out.why && is("Half"), "one that is refused stops them all");
    number(BEGIN, 1); name("Never", "NE");
    mt_admin_drop();                              /* the link broke */
    CHECK(!mt_admin_open(s_now) && number(COMMIT, 1) != 0 && is("Half") && name("Then", "TH") == 0 && is("Then"), "the link breaks: forgotten, and the next change is not held up");
    CHECK(number(COMMIT, 1) != 0, "a commit without begin is an error");

    for(const mt_channel_t *c; (c = lz_chan_at(0)) != NULL; ) if(lz_chan_leave(c->id) != LZ_CHAN_OK) break;
    lz_svc_set_identity(was.long_name, was.short_name);
}

/* ---------- on the screen ---------- */
static char s_seen[40000];
static size_t s_seen_n;
static void see(const char *line)
{
    int n = snprintf(s_seen + s_seen_n, sizeof s_seen - s_seen_n, "%s\n", line);
    if(n > 0 && s_seen_n + (size_t)n < sizeof s_seen) s_seen_n += (size_t)n;
}
static void see_text(void *ctx, int x, int y, int w, int h, const char *t) { (void)ctx; (void)x; (void)y; (void)w; (void)h; see(t); }
static void look(void)
{
    static char b[2048];
    b[lz_mirror_ui_state(b, sizeof b - 1)] = 0;
    see(b);
    lz_dbg_walk_texts(see_text, NULL);
    for(int y = 30; y < 230; y += 20) { lz_dbg_describe_point(160, y, b, sizeof b); see(b); }
}
static void forget(void) { s_seen_n = 0; s_seen[0] = 0; }
static bool saw(const char *t) { return strstr(s_seen, t) != NULL; }
static bool now(const char *t) { forget(); look(); return saw(t); }

static lv_obj_t *label(lv_obj_t *o, const char *t)            /* with exactly this on it, really on the screen */
{
    if(lv_obj_has_class(o, &lv_label_class) && lv_obj_is_visible(o) && !strcmp(lv_label_get_text(o), t)) return o;
    for(uint32_t i = 0; i < lv_obj_get_child_cnt(o); i++) { lv_obj_t *l = label(lv_obj_get_child(o, (int32_t)i), t); if(l) return l; }
    return NULL;
}
static bool shown(const char *t)                              /* in the middle, and all of it */
{
    lv_obj_t *l = label(lv_layer_sys(), t);
    lv_area_t a, all;
    if(!l) return false;
    lv_obj_get_coords(l, &a);
    all = a;
    return lv_obj_area_is_visible(l, &all) && _lv_area_is_in(&a, &all, 0) && LV_ABS(a.x1 + a.x2 + 1 - LZ_W) <= 2 && a.y1 >= 0 && a.y2 < LZ_H;
}
static void pass(int ms)
{
    for(; ms > 0; ms -= 10) { sim_clock_us += 10000; lv_timer_handler(); lz_sc_run(); lz_idle_tick(); lz_svc_ui_poll(LZ_UI_IDLE); }
}
static int s_light;
static void light(int pct) { s_light = pct; }
static void to(lz_view_t v, int focus) { S.nav_depth = 0; S.view = LZ_V_HOME; lz_go_focus(v, focus); }
static void sleep_(void) { S.settings.timeout = 0; lz_note_activity(); pass(200); pass(16000); }

static void test_pin(void)
{
    to(LZ_V_SETTINGS, 2);
    sim_pair_pin = 100042;
    pass(300);
    CHECK(shown("100 042") && now("Pair a phone") && saw("(hidden)") && saw("the phone's PIN") && !saw("100 042") && !saw("100042"), "the PIN is on the screen, but not in the dump, the trace or the mirror's state");
    lz_ui_key(LZ_K_ENTER, 0); lz_ui_key(LZ_K_DOWN, 0); lz_ui_key(LZ_K_CHAR, 'x');
    CHECK(S.view == LZ_V_SETTINGS && S.focus == 2 && sim_pair_pin, "keys do nothing underneath");
    lz_go(LZ_V_HOME); lz_rebuild(); pass(300);
    CHECK(shown("100 042"), "it stays when the screen below changes");
    sim_pair_pin = 654321; pass(300);
    CHECK(shown("654 321") && !shown("100 042"), "another try shows the new one only");
    int n = sim_pair_cancelled;
    lz_ui_key(LZ_K_BACK, 0);
    CHECK(sim_pair_cancelled == n + 1, "Back cancels the pairing");
    pass(300);
    CHECK(!shown("654 321") && lv_obj_get_child_cnt(lv_layer_sys()) == 0, "and the card is gone");
    sim_pair_pin = 123456; pass(300);
    lv_obj_t *b = label(lv_layer_sys(), "Cancel");
    while(b && !lv_obj_has_flag(b, LV_OBJ_FLAG_CLICKABLE)) b = lv_obj_get_parent(b);
    if(b) lv_event_send(b, LV_EVENT_CLICKED, NULL);
    pass(20);
    CHECK(b && sim_pair_cancelled == n + 2, "so does a tap on Cancel");
    pass(300);
    CHECK(!shown("123 456"), "and that card is gone too");

    sleep_();
    CHECK(lz_is_dimmed() && !s_light, "(asleep)");
    sim_pair_pin = 222333; pass(300);
    CHECK(!lz_is_dimmed() && s_light && S.view == LZ_V_LOCK && shown("222 333"), "asleep and locked: the screen lights up with the PIN");
    pass(40000);
    CHECK(!lz_is_dimmed() && s_light, "and stays on while it is needed");
    sim_pair_pin = 0; pass(300);
    CHECK(!shown("222 333") && S.view == LZ_V_LOCK, "paired: it is gone, and the device is still locked");
    pass(17000);
    CHECK(lz_is_dimmed(), "then it sleeps again");
    sim_pair_wakes = false; sim_pair_pin = 444555; pass(1000);
    CHECK(lz_is_dimmed() && !s_light, "after several failures it does not light up any more");
    lz_ui_key(LZ_K_ENTER, 0); pass(300);
    CHECK(!lz_is_dimmed() && sim_pair_pin && shown("444 555"), "but who wakes it finds the PIN");
    sim_pair_pin = 0; sim_pair_wakes = true; pass(300);
    S.settings.timeout = 4;
}

static void test_note(void)
{
    to(LZ_V_HOME, 0);
    lz_phone_note("name");
    lz_phone_note("channels, name");
    CHECK(shown("Changed from the phone") && shown("channels, name") && lv_obj_get_child_cnt(lv_layer_sys()) == 1, "the note: one for changes that come one by one");
    lz_ui_key(LZ_K_ENTER, 0);
    CHECK(S.view != LZ_V_HOME, "it is in nobody's way");
    pass(5000);
    CHECK(shown("channels, name"), "it stays for some seconds");
    pass(1500);
    CHECK(!shown("channels, name") && !lv_obj_get_child_cnt(lv_layer_sys()), "then it goes");
    lz_phone_note("preset LongSlow, frequency slot 200"); lz_phone_note("preset ShortFast, frequency slot automatic");
    CHECK(shown("preset ShortFast, frequency slot automatic"), "of two presets it names the last");
    lz_phone_note("a, b, c, d, e, f, g, h, i, j, k, l, m, n, o, p, q, r, s, t, u, v, w, x, y, z, aa, bb, cc, dd, ee, ff, gg, hh, ii");
    pass(7000);
    sleep_();
    lz_phone_note("time");
    pass(20000);
    CHECK(lz_is_dimmed() && shown("time"), "asleep: it does not wake the device, and waits");
    lz_ui_key(LZ_K_ENTER, 0); pass(1000);
    CHECK(!lz_is_dimmed() && shown("time"), "whoever wakes it still sees it");
    pass(6000);
    CHECK(!shown("time"), "and then it goes");
    S.settings.timeout = 4;
}

static void test_page(void)
{
    S.mt_tab = 0;
    to(LZ_V_MESHTASTIC, 2);
    CHECK(now("Phone app") && saw("No phone paired"), "the Meshtastic screen has a row for it");
    lz_ui_key(LZ_K_ENTER, 0);
    CHECK(S.view == LZ_V_COMPANION && lz_nav_count() == 2 && now("If a phone cannot connect: remove the T-Deck"), "its page, with what to do if a phone cannot connect");
    S.focus = 0; lz_ui_key(LZ_K_ENTER, 0);
    CHECK(lz_mtc_ble_enabled() && now("Waiting for a phone"), "Bluetooth on");
    sim_pair_phones = 2; pass(1500);
    CHECK(now("2 phones paired") && lz_nav_count() == 3, "a phone that was paired meanwhile appears by itself");
    S.focus = 2; lz_ui_key(LZ_K_ENTER, 0);
    CHECK(now("Forget all of them?") && S.focus == 0 && sim_pair_phones == 2, "forgetting asks first, on the safe answer");
    lz_ui_key(LZ_K_BACK, 0);
    CHECK(S.view == LZ_V_COMPANION && sim_pair_phones == 2 && lz_nav_count() == 3, "Back: they stay");
    S.focus = 2; lz_ui_key(LZ_K_ENTER, 0); lz_ui_key(LZ_K_ENTER, 0);
    CHECK(sim_pair_phones == 2, "Keep them: they stay");
    S.focus = 2; lz_ui_key(LZ_K_ENTER, 0); S.focus = 1; lz_ui_key(LZ_K_ENTER, 0);
    CHECK(sim_pair_phones == 0 && now("Forgotten.") && lz_nav_count() == 2, "forgotten, and what to do on the phones");
    sim_pair_phones = 1; lz_rebuild();
    CHECK(now("1 phone paired") && !saw("Six phones"), "one");
    sim_pair_phones = 6; lz_rebuild();
    CHECK((lv_obj_scroll_to_y(lv_obj_get_child(lz_ui_root(), 0), LV_COORD_MAX, LV_ANIM_OFF), lv_obj_update_layout(lz_ui_root()), now("Six phones are remembered.")), "the list is full: what happens then");
    sim_pair_phones = 0;
    lz_mtc_ble_set_enabled(false);
    lz_ui_key(LZ_K_BACK, 0);
    CHECK(S.view == LZ_V_MESHTASTIC, "Back leads to the Meshtastic screen");
}

static void test_mc_page(void)
{
    bool was = S.net_mc;
    S.net_mc = true;
#if LZ_MESHCORE_ENABLED
    to(LZ_V_MESHCORE, 2);
    CHECK(now("Phone app") && saw("No phone paired"), "the MeshCore screen has a row for it");
    lz_ui_key(LZ_K_ENTER, 0);
    CHECK(S.view == LZ_V_COMPANION && S.phone_mc, "it opens the page for the MeshCore app");
#else
    S.phone_mc = true;
    to(LZ_V_COMPANION, 0);
#endif
    CHECK(lz_nav_count() == 1 && now("choose MeshCore-") && !saw("USB cable"), "MeshCore: Bluetooth only, and the name to look for");
    S.focus = 0; lz_ui_key(LZ_K_ENTER, 0);
    CHECK(lz_ble_app() == LZ_BLE_MC && now("Waiting for a phone"), "MeshCore: on");
    sim_pair_phones = 1; pass(1500);
    S.focus = 1; lz_ui_key(LZ_K_ENTER, 0);
    CHECK(now("Forget all of them?") && lz_nav_count() == 2, "MeshCore: forgetting asks first");
    lz_ui_key(LZ_K_BACK, 0);
    CHECK(S.focus == 1 && lz_ble_app() == LZ_BLE_MC, "MeshCore: back on its row");
    S.phone_mc = false; S.focus = 0; lz_rebuild();
    CHECK(now("Now on for the MeshCore app") && lz_nav_count() == 3, "Meshtastic: the other app has Bluetooth");
    lz_ui_key(LZ_K_ENTER, 0);
    CHECK(lz_ble_app() == LZ_BLE_MT && now("Waiting for a phone"), "Meshtastic: switching it on takes it over");
    S.phone_mc = true; lz_rebuild();
    CHECK(now("Now on for the Meshtastic app"), "and the MeshCore page says so");
    lz_ble_set_app(LZ_BLE_OFF);
    sim_pair_phones = 0;
    S.phone_mc = false;
    S.net_mc = was;
}

int mt_phone_ui_test(void)
{
    s_fails = 0;
    int timeout = S.settings.timeout;
    lz_note_activity();
    S.settings.timeout = 4;
    test_pair();
    test_together();
    sim_clock_set(true);
    lz_set_backlight_cb(light);
    lz_phone_start();
    lz_dbg_set_tap(see);
    test_pin();
    test_note();
    test_page();
    test_mc_page();
    lz_dbg_set_tap(NULL);
    lz_set_backlight_cb(NULL);
    lz_note_activity(); pass(100);
    sim_clock_set(false);
    lz_note_activity();
    S.settings.timeout = timeout;
    S.nav_depth = 0; S.view = LZ_V_HOME; S.focus = 0;
    lz_rebuild();
    printf("%s\n", s_fails ? "PHONE: FAILED" : "PHONE: all passed");
    return s_fails;
}
