/* The Meshtastic preset everywhere but in the radio driver (that is tests/radio_bus): what a
 * link says, what the app is told, the console, the settings and the page to choose it. */
#include "../src/services/mesh.h"
#include "../src/services/mt_api.h"
#include "../src/services/mt_channels.h"
#include "../src/services/mt_preset.h"
#include "../src/services/mtproto.h"
#include "../src/ui/ui.h"
#include "mt_channel_vectors.h"
#include "sim_fs.h"
#include "sim_radio.h"
#include <stdio.h>
#include <string.h>

#define DIR_ "lzdata_presets"
static int s_fails;
#define CHECK(cond, msg) do { bool ok_ = (cond); printf("%s: presets: %s\n", ok_ ? "ok  " : "FAIL", msg); if(!ok_) s_fails++; } while(0)
enum { LONGFAST = 0, LONGSLOW = 1, MEDIUMSLOW = 3, MEDIUMFAST = 4, SHORTTURBO = 8, LONGTURBO = 9 };

static bool is(int preset, int slot) { return mt_radio().p->num == preset && mt_radio().slot == slot; }

static void test_links(void)
{
    static const struct { int preset, slot, uses; } HERE[] = {
        { LONGFAST, 0, 20 }, { LONGFAST, 7, 7 }, { LONGSLOW, 0, 27 }, { LONGSLOW, 208, 208 }, { MEDIUMFAST, 0, 45 }, { LONGTURBO, 0, 14 }, { LONGTURBO, 52, 52 } };
    enum { N = sizeof HERE / sizeof *HERE };
    char link[N][LZ_CHAN_LINK_MAX];
    uint32_t id;
    lz_mt_radio_set(LONGFAST, 0);
    CHECK(lz_chan_join("Key16", "QEFCQ0RFRkdISUpLTE1OTw==", &id) == LZ_CHAN_OK, "a private channel");
    bool made = true, all = true;
    for(int i = 0; i < N; i++) {
        made &= lz_mt_radio_set(HERE[i].preset, HERE[i].slot) && mt_radio_slot() == HERE[i].uses && lz_chan_link(id, link[i], sizeof link[i]);
        made &= lz_chan_by_id(id) != NULL;
    }
    CHECK(made, "its link can be had with every preset, and the slots are those of the official firmware");
    CHECK(!strcmp(strchr(link[0], '#'), "#ChkSEEBBQkNERUZHSElKS0xNTk8aBUtleTE2EgoIATgBQANIAVgU"), "with LongFast it is the same as ever");
    for(int me = 0; me < N; me++) for(int from = 0; from < N; from++) {
        lz_chan_added_t a;
        lz_mt_radio_set(HERE[me].preset, HERE[me].slot);
        all &= lz_chan_add_link(link[from], &a) == LZ_CHAN_THERE && a.other_radio == (me != from) && a.preset == HERE[from].preset && a.slot == HERE[from].slot;
        if(a.other_radio) all &= lz_mt_radio_set(a.preset, a.slot) && lz_chan_add_link(link[from], &a) == LZ_CHAN_THERE && !a.other_radio;
    }
    CHECK(all, "each link says which preset and slot it is for, and after changing to that it is ours");
    lz_chan_added_t a;
    lz_mt_radio_set(LONGFAST, 0);
    CHECK(lz_chan_add_link(MTC_LINK_EU, &a) == LZ_CHAN_OK && a.other_radio && a.preset == -1, "another region: nothing we could change to");
    lz_chan_add_link(MTC_LINK_SLOW, &a);
    CHECK(a.other_radio && a.preset == LONGSLOW && a.slot == 0, "a link of the official software for LongSlow");
    lz_chan_add_link(MTC_LINK_OTHER_NAME, &a);
    CHECK(a.other_radio && a.preset == LONGFAST && a.slot > 0 && a.slot != 20 && lz_mt_radio_set(a.preset, a.slot) &&
          lz_chan_add_link(MTC_LINK_OTHER_NAME, &a) == LZ_CHAN_THERE && !a.other_radio, "a mesh with another main channel: its slot is known");
    CHECK(lz_chan_add_link(MTC_LINK_PUBLIC, &a) == LZ_CHAN_PUBLIC && a.other_radio && a.slot == 0, "from there a link to the public channel is for another slot");
    lz_mt_radio_set(MEDIUMFAST, 0);
    CHECK(lz_chan_add_link(MTC_LINK_PUBLIC, &a) != LZ_CHAN_PUBLIC || a.other_radio, "the public channel of LongFast is not the one of MediumFast");
    CHECK(lz_chan_join("MediumFast", "AQ==", &id) == LZ_CHAN_PUBLIC && lz_chan_join("LongFast", "AQ==", &id) != LZ_CHAN_PUBLIC && lz_chan_is_open(lz_chan_by_id(id)),
          "the name of the preset with the public key is the public channel, that of another one is not");
}

static void test_names(void)
{
    static const struct { int preset; uint8_t hash; const char *name; } H[] = {      /* the hashes: the official firmware, tests/app_link */
        { LONGFAST, 0x08, "LongFast" }, { MEDIUMFAST, 0x1F, "MediumFast" }, { 7, 0, "LongModerate" } };
    lz_mt_radio_set(LONGFAST, 0);
    lz_thread_rt *t = lz_svc_channel_thread();
    lz_core_on_text(0x42, MT_BROADCAST, "said on LongFast", 0, -5.0f);
    uint8_t psk[16] = { 9, 8, 7 };
    mt_channel_t nameless = { 77, "", { 0 }, 16 }, named = { 78, "Named", { 0 }, 16 };
    memcpy(nameless.psk, psk, 16); memcpy(named.psk, psk, 16);
    mt_channel_set(6, &nameless); mt_channel_set(7, &named);
    int was6 = mt_channel_hash_at(6), was7 = mt_channel_hash_at(7);
    bool names = true;
    for(int i = 0; i < 3; i++) {
        lz_mt_radio_set(H[i].preset, 0);
        names &= t == lz_svc_channel_thread() && !strcmp(t->name, H[i].name) && !strcmp(t->addr, "longfast") && strstr(t->last_text, "said on LongFast");
        if(H[i].hash) names &= mt_channel_hash() == H[i].hash;
    }
    printf("      \"%s\" \"%s\" 0x%02x\n", t->name, t->last_text, mt_channel_hash());
    CHECK(names, "the public chat is called like the preset, and is still the same chat");
    CHECK(mt_channel_hash_at(6) != was6 && mt_channel_hash_at(7) == was7, "on the air a channel without a name follows the preset, one with a name does not");
    mt_channel_set(6, NULL); mt_channel_set(7, NULL);
    lz_mt_radio_set(LONGFAST, 0);
    lz_chan_added_t in, again;
    static const char LINK[] = "https://meshtastic.org/e/#ChISEHdpdGhvdXQgYSBuYW1lISE";     /* a private channel without a name */
    bool same = lz_chan_add_link(LINK, &in) == LZ_CHAN_OK && in.id;
    for(int i = 1; i < 3; i++) {
        lz_mt_radio_set(H[i].preset, 0);
        same &= lz_chan_add_link(LINK, &again) == LZ_CHAN_THERE && again.id == in.id;
        lz_chan_load();                         /* as after a restart */
        same &= lz_chan_by_id(in.id) != NULL;
    }
    CHECK(same, "a private channel without a name is the same one, with the same messages, on every preset");
    lz_svc_flush();
    static uint8_t b[8192];
    int n = sim_read_file(DIR_ "/threads.idx", b, sizeof b - 1);
    b[n > 0 ? n : 0] = 0;
    CHECK(strstr((char *)b, "|LongFast|") && !strstr((char *)b, "LongModerate"), "in the file the chat has the name an older version uses");
}

static bool config(const uint8_t *want, int n)              /* the LoRaConfig in the sync of the app */
{
    uint8_t o[MT_API_FRAME_MAX];
    mt_api_self_t self;
    mt_api_sync_t s;
    memset(&self, 0, sizeof self);
    self.long_name = "x"; self.short_name = "y"; self.num = 5; self.batt = -1;
    mt_api_sync_start(&s, MT_API_NONCE_CONFIG);
    bool found = false;
    for(int k; (k = mt_api_sync_next(&s, 1, &self, NULL, 0, o, sizeof o)) > 0;)
        for(int i = 0; i + n <= k; i++) found |= !memcmp(o + i, want, (size_t)n);
    return found;
}

static char s_out[1500];
static void out(const char *l) { snprintf(s_out + strlen(s_out), sizeof s_out - strlen(s_out), "%s\n", l); }
static bool con(const char *cmd, int airtime, const char *want) { s_out[0] = 0; return lz_mt_radio_command(cmd, airtime, out) && strstr(s_out, want); }

static void test_app_and_console(void)
{
    static const uint8_t LF[] = { 0x32, 10, 0x08, 1, 0x38, 1, 0x40, 3, 0x48, 1, 0x68, 1 }, LT[] = { 0x32, 12, 0x08, 1, 0x10, 9, 0x38, 1, 0x40, 3, 0x48, 1, 0x68, 1 },
                         LS[] = { 0x32, 15, 0x08, 1, 0x10, 1, 0x38, 1, 0x40, 3, 0x48, 1, 0x58, 0xD0, 1, 0x68, 1 };
    lz_mt_radio_set(LONGFAST, 0);  bool a = config(LF, sizeof LF);
    lz_mt_radio_set(LONGTURBO, 0); bool b = config(LT, sizeof LT);
    lz_mt_radio_set(LONGSLOW, 208); bool c = config(LS, sizeof LS);
    CHECK(a && b && c, "the app is told preset and slot");
    CHECK(!lz_mt_radio_set(2, 0) && !lz_mt_radio_set(10, 0) && !lz_mt_radio_set(-1, 0) && !lz_mt_radio_set(LONGFAST, 105) && !lz_mt_radio_set(LONGTURBO, 53) &&
          !lz_mt_radio_set(LONGFAST, -1) && is(LONGSLOW, 208), "what does not exist is refused and changes nothing");

    CHECK(con("preset medium_fast", -1, "[ok]") && is(MEDIUMFAST, 0) && strstr(s_out, "MediumFast, frequency slot 45 (automatic), 913.1250 MHz") && !strstr(s_out, "missed"), "console: another preset");
    CHECK(con("slot 7", -1, "[ok]") && is(MEDIUMFAST, 7) && con("preset MediumFast", -1, "[ok]") && is(MEDIUMFAST, 7), "console: a slot; the preset in use once more keeps it");
    CHECK(con("preset LongMod", 0, "1 in 3 MeshCore messages") && is(7, 0), "console: another preset sets the slot back to automatic, and says what is missed with both networks on");
    CHECK(con("slot 0", 0, "[ok]") && con("slot", 0, "(automatic)") && con("preset", 0, "ShortTurbo") && is(7, 0), "console: shows it, and the list");
    CHECK(con("slot 209", 0, "[err]") && con("slot x", 0, "[err]") && con("slot 3x", 0, "[err]") && con("slot -1", 0, "[err]") && con("preset VeryLongSlow", 0, "[err]") &&
          con("preset Long", 0, "[err]") && is(7, 0), "console: wrong input changes nothing");
    CHECK(!lz_mt_radio_command("channel", 0, out) && !lz_mt_radio_command("presets", 0, out) && !lz_mt_radio_command("", 0, out), "console: other commands are left alone");
    lz_mt_radio_set(LONGFAST, 0);
    CHECK(mt_answer_ms(8200, 1) == 8200 && mt_answer_ms(20000, 2) == 20000, "with LongFast an answer is waited for as long as ever");
    lz_mt_radio_set(LONGSLOW, 0);
    uint32_t slow = mt_answer_ms(8200, 1);
    lz_mt_radio_set(SHORTTURBO, 0);
    CHECK(slow > 14000 && slow < 30000 && mt_answer_ms(8200, 1) < 6000 && mt_answer_ms(8200, 1) > 4500, "longer with LongSlow, shorter with ShortTurbo");
    lz_mt_radio_set(LONGFAST, 0);
}

int mt_preset_selftest(void)
{
    s_fails = 0;
    sim_reset_dir(DIR_); sim_mkdirs(DIR_);
    lz_svc_init(DIR_, false);
    sim_set_auto_traffic(false);
    test_links();
    test_names();
    test_app_and_console();
    sim_reset_dir(DIR_);
    lz_svc_init(NULL, false);
    sim_set_auto_traffic(true);
    return s_fails;
}

/* ---- the page, by key ---- */

static bool says(const lv_obj_t *o, const char *text)
{
    if(o && lv_obj_has_class(o, &lv_label_class) && strstr(lv_label_get_text(o), text)) return true;
    for(uint32_t i = 0; o && i < lv_obj_get_child_cnt(o); i++) if(says(lv_obj_get_child(o, (int32_t)i), text)) return true;
    return false;
}
static bool shown(const char *t) { return says(lz_ui_root(), t); }
static bool on(const char *t) { return lz_nav_focus_obj() && says(lz_nav_focus_obj(), t); }
static void press(lz_key_t k, int times) { while(times--) lz_ui_key(k, 0); }

int mt_preset_ui_test(void)
{
    s_fails = 0;
    __typeof__(S.settings) mine = S.settings;
    bool net_mt = S.net_mt, net_mc = S.net_mc;
    lz_note_activity();
    S.net_mt = true; S.net_mc = false;
    lz_apply_networks();
    lz_mt_radio_set(LONGFAST, 0);
    lz_settings_save();
    S.nav_depth = 0; S.view = LZ_V_HOME;
    lz_go_focus(LZ_V_SETTINGS, LZ_SET_MT_PRESET);
    CHECK(on("Meshtastic preset") && on("LongFast"), "the row says which one it is");
    press(LZ_K_ENTER, 1);
    CHECK(S.view == LZ_V_MTPRESET && on("LongFast") && lz_nav_count() == MT_PRESETS + 1 && shown("Automatic (20)") && shown("you hear nobody") && !shown("missed"), "the page opens on the one in use");
    press(LZ_K_DOWN, 3);
    CHECK(on("MediumFast"), "down to MediumFast");
    press(LZ_K_ENTER, 1);
    CHECK(S.focus == 0 && on("Stay on LongFast") && is(LONGFAST, 0) && lz_nav_count() == 2, "a question first, on the one that changes nothing");
    press(LZ_K_ENTER, 1);
    CHECK(S.view == LZ_V_MTPRESET && on("MediumFast") && is(LONGFAST, 0), "no: back in the list");
    press(LZ_K_ENTER, 1); press(LZ_K_BACK, 1);
    CHECK(S.view == LZ_V_MTPRESET && on("MediumFast") && is(LONGFAST, 0), "Back is a no");
    press(LZ_K_ENTER, 1); press(LZ_K_DOWN, 1); press(LZ_K_ENTER, 1);
    CHECK(is(MEDIUMFAST, 0) && S.view == LZ_V_SETTINGS && on("Meshtastic preset") && on("MediumFast") && S.settings.mt_preset == MEDIUMFAST, "yes: in use, and Settings says so");
    CHECK(shown("MediumFast") && !strcmp(lz_svc_channel_thread()->name, "MediumFast"), "the chat has its name");

    /* the slot */
    lz_go(LZ_V_MTPRESET);
    S.focus = MT_PRESETS; lz_rebuild();
    CHECK(on("Automatic (45)"), "the slot row");
    press(LZ_K_ENTER, 1);
    CHECK(on("Use slot 45") && shown("913.125 MHz") && shown("Automatic (45)"), "the page of the slot begins with the one in use");
    press(LZ_K_DOWN, 1); press(LZ_K_ENTER, 1);
    CHECK(shown("Use slot 46") && on("One higher"), "one higher");
    press(LZ_K_DOWN, 3); press(LZ_K_ENTER, 6);
    CHECK(shown("Use slot 1") && on("Ten lower") && is(MEDIUMFAST, 0), "ten lower, and not below 1; nothing is changed yet");
    lz_ui_key(LZ_K_CHAR, '2'); lz_ui_key(LZ_K_CHAR, '7');
    CHECK(on("Use slot 27"), "or typed");
    lz_ui_key(LZ_K_CHAR, '9');
    CHECK(on("Use slot 27"), "there is no slot 279");
    press(LZ_K_DEL, 2);
    CHECK(shown("Type a number from 1 to 104") && on("Change nothing"), "deleted: says what is possible");
    lz_ui_key(LZ_K_CHAR, '0');
    lz_ui_key(LZ_K_CHAR, '7'); press(LZ_K_ENTER, 1);
    CHECK(is(MEDIUMFAST, 7) && S.view == LZ_V_SETTINGS, "used");
    lz_go(LZ_V_MTPRESET); S.focus = MT_PRESETS; lz_rebuild(); press(LZ_K_ENTER, 1);
    press(LZ_K_BACK, 1);
    CHECK(S.view == LZ_V_MTPRESET && on("Frequency slot") && is(MEDIUMFAST, 7), "Back leads to the list");
    press(LZ_K_ENTER, 1); S.focus = 5; lz_rebuild(); press(LZ_K_ENTER, 1);
    CHECK(is(MEDIUMFAST, 0), "automatic again");
    lz_ui_ready();                                          /* as after a restart */
    CHECK(is(MEDIUMFAST, 0) && S.settings.mt_preset == MEDIUMFAST, "kept over a restart");

    /* with both networks on */
    if(LZ_MESHCORE_ENABLED) {
        S.net_mc = true;
        S.nav_depth = 0; S.view = LZ_V_HOME;
        lz_ask_mt_preset(7, 0);
        CHECK(shown("1 in 3 MeshCore messages is missed"), "what is missed is said before one decides");
        lz_back();
        bool all = true;
        for(int i = 0; i < MT_PRESETS; i++) {
            int h[2];
            lz_ask_mt_preset(mt_preset_at(i)->num, 0);
            mt_preset_heard(mt_preset_at(i), S.settings.airtime, &h[0], &h[1]);
            if(mt_preset_at(i)->num != MEDIUMFAST) all &= shown(" missed.") == (h[0] < 81 || h[1] < 81);
            lz_back();
        }
        CHECK(all, "with every preset that loses a fifth or more");
        S.net_mc = false;
    }

    /* the link of a mesh with another preset */
    uint32_t id;
    char link[LZ_CHAN_LINK_MAX] = "", chat[] = "#CgMSAQESDAgBEAE4AUADSAFYGw";       /* public, LongSlow */
    lz_mt_radio_set(LONGTURBO, 0);
    lz_chan_new("Elsewhere", &id);
    lz_chan_link(id, link, sizeof link);
    lz_chan_leave(id);
    lz_mt_radio_set(LONGFAST, 0);
    S.nav_depth = 0; S.view = LZ_V_HOME; S.mt_tab = 1; S.convo = NULL;
    lz_go(LZ_V_MESHTASTIC);
    lz_go(LZ_V_CHANNEL_ADD);
    S.focus = 2; press(LZ_K_ENTER, 1);
    for(const char *c = chat; *c; c++) lz_ui_key(LZ_K_CHAR, *c);
    press(LZ_K_ENTER, 1);
    CHECK(shown("the public channel of LongSlow") && S.view == LZ_V_CHANNEL_ADD, "a link to the public channel of another preset: says which");
    for(const char *c = chat; *c; c++) lz_ui_key(LZ_K_DEL, 0);
    for(const char *c = link; *c; c++) lz_ui_key(LZ_K_CHAR, *c);
    press(LZ_K_ENTER, 1);
    CHECK(S.view == LZ_V_CHANNEL && shown("use LongTurbo. This device is on LongFast") && on("Change to theirs") && lz_nav_count() == 5, "a private channel from there: the page says so and offers to change");
    press(LZ_K_DOWN, 1); press(LZ_K_ENTER, 1);
    CHECK(S.view == LZ_V_CONVO, "the other rows do what they say");
    press(LZ_K_BACK, 1);
    S.focus = 0; lz_rebuild(); press(LZ_K_ENTER, 1);
    CHECK(S.view == LZ_V_MTPRESET && on("Stay on LongFast") && is(LONGFAST, 0), "it asks first");
    press(LZ_K_BACK, 1);
    CHECK(S.view == LZ_V_CHANNEL && is(LONGFAST, 0) && shown("Change to theirs"), "Back leads to the channel");
    S.focus = 0; lz_rebuild(); press(LZ_K_ENTER, 1); press(LZ_K_DOWN, 1); press(LZ_K_ENTER, 1);
    CHECK(S.view == LZ_V_CHANNEL && is(LONGTURBO, 0) && !shown("Change to theirs") && lz_nav_count() == 4, "changed: nothing to offer any more");
    lz_chan_leave(id);

    S.settings = mine; S.net_mt = net_mt; S.net_mc = net_mc;
    lz_mt_radio_set(mine.mt_preset, mine.mt_slot);
    lz_apply_networks();
    S.nav_depth = 0; S.view = LZ_V_HOME; S.mt_tab = 0; S.convo = NULL;
    lz_svc_chat_closed();
    lz_rebuild();
    printf("%s\n", s_fails ? "PRESET SCREENS: FAILED" : "PRESET SCREENS: all passed");
    return s_fails;
}
