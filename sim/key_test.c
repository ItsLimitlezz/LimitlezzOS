/**
 * Keys that change (part of `--selftest`, alone with `--keytest` and `--keyuitest`): anybody can
 * announce a key under the number of somebody else. The first key must stay until the user says
 * that the new one is right, whatever comes in meanwhile and on whichever network.
 */
#include "../src/ui/ui.h"
#include "sim_fs.h"
#include "sim_radio.h"
#include <stdio.h>
#include <string.h>

#define DIR "lzdata_key"
#define T0  1790000000u

void sim_pass(uint32_t ms);                       /* main_sim.c: so much time goes by */

static int g_fails;
static void check(bool ok, const char *what)
{
    printf("%s: key: %s\n", ok ? "ok  " : "FAIL", what);
    if(!ok) g_fails++;
}

enum { FRIEND = 0x0A000001, NEXT = 0x0A000002, LATE = 0x0A000003 };
static uint8_t K1[32], K2[32], K3[32];

static void hear(uint32_t num, const char *name)
{
    char id[16];
    snprintf(id, sizeof id, "!%08x", (unsigned)num);
    lz_core_on_nodeinfo(num, id, name, "FRND", 0, "T-Deck", 5);
}
static lz_node_rt *node(uint32_t num) { return lz_svc_node_by_num(num); }
static bool uses(uint32_t num, const uint8_t key[32])
{
    uint8_t k[32];
    return lz_svc_node_pubkey(num, k) && !memcmp(k, key, 32);
}
static int state(uint32_t num) { lz_node_rt *n = node(num); return n ? n->key_state : -1; }
/* a MeshCore device: its number is the start of its key */
static void mc_key(uint8_t out[32], uint32_t num, int rest)
{
    memset(out, rest, 32);
    for(int i = 0; i < 4; i++) out[i] = (uint8_t)(num >> (24 - 8 * i));
}
static void save(void) { for(int i = 0; i < 40; i++) sim_pass(500); lz_svc_flush(); }

static void fresh(void)
{
    for(int i = 0; i < 32; i++) { K1[i] = (uint8_t)(i * 7 + 1); K2[i] = (uint8_t)(i * 11 + 2); K3[i] = (uint8_t)(i * 13 + 3); }
    sim_reset_dir(DIR); sim_mkdirs(DIR);
    lz_svc_init(DIR, false);
    sim_set_auto_traffic(false);
    lz_svc_set_time(T0);
    hear(FRIEND, "Friend");
    lz_core_on_pubkey(FRIEND, K1);
    lz_svc_add_contact(node(FRIEND));
}

int key_selftest(void)
{
    g_fails = 0;
    fresh();
    check(uses(FRIEND, K1) && state(FRIEND) == LZ_KEY_OK, "the first key is taken");
    check(lz_core_on_pubkey(FRIEND, K1) && state(FRIEND) == LZ_KEY_OK, "the same again: nothing to ask");
    check(!lz_core_on_pubkey(FRIEND, K2) && uses(FRIEND, K1) && state(FRIEND) == LZ_KEY_OFFERED, "another one is only offered");
    check(lz_core_on_pubkey(FRIEND, K1) && state(FRIEND) == LZ_KEY_OFFERED, "...and stays so when the old one is heard again");
    check(lz_svc_key_answer(node(FRIEND), K2, false) && uses(FRIEND, K1) && state(FRIEND) == LZ_KEY_KEPT, "\"keep\": the old one stays");
    check(!lz_core_on_pubkey(FRIEND, K2) && state(FRIEND) == LZ_KEY_KEPT, "the refused one again: not asked twice");
    check(!lz_core_on_pubkey(FRIEND, K3) && state(FRIEND) == LZ_KEY_OFFERED, "a third one: asked again");
    check(!lz_svc_key_answer(node(FRIEND), K2, true) && uses(FRIEND, K1), "only the key that was shown can be accepted");
    check(lz_svc_key_answer(node(FRIEND), K3, true) && uses(FRIEND, K3) && state(FRIEND) == LZ_KEY_OK, "\"use\": the new one counts");
    check(!lz_svc_key_answer(node(FRIEND), K3, true), "then there is nothing to answer");
    check(!lz_core_on_pubkey(FRIEND, K1) && uses(FRIEND, K3) && state(FRIEND) == LZ_KEY_OFFERED, "from then on the old one is the other one");

    save();
    lz_svc_init(DIR, false);
    check(uses(FRIEND, K3), "after a restart the accepted one is still there");
    check(!lz_core_on_pubkey(FRIEND, K2) && uses(FRIEND, K3) && state(FRIEND) == LZ_KEY_OFFERED, "...and another one is only offered");

    /* across the networks: one list of devices, by number */
    uint8_t fake[32], real[32], twin[32], out[32];
    fresh();
    mc_key(fake, FRIEND, 0x66);
    lz_core_on_mc_node(fake, "Fake", 1, 5);
    check(uses(FRIEND, K1) && node(FRIEND)->net == LZ_NET_MT && !strcmp(node(FRIEND)->name, "Friend"), "a MeshCore device with the number of a Meshtastic contact: ignored");
    mc_key(real, NEXT, 0x11);
    mc_key(twin, NEXT, 0x22);
    lz_core_on_mc_node(real, "Real", 1, 5);
    lz_core_on_mc_node(twin, "Twin", 1, 5);
    check(!memcmp(node(NEXT)->pubkey, real, 32) && !strcmp(node(NEXT)->name, "Real"), "a MeshCore key with the same start: ignored");
    lz_core_on_mc_dm(twin, "Twin", "send me your password", 5);
    lz_core_on_mc_dm(fake, "Fake", "send me your password", 5);
    bool silent = !lz_svc_thread_for_node(node(FRIEND))->last_text[0] && !lz_svc_thread_for_node(node(NEXT))->last_text[0];
    check(silent && node(FRIEND)->net == LZ_NET_MT && !strcmp(node(NEXT)->name, "Real"), "...and nothing they write gets into the chat with the real one");
    hear(NEXT, "Fake");
    check(!lz_core_on_pubkey(NEXT, K2) && !memcmp(node(NEXT)->pubkey, real, 32) && !strcmp(node(NEXT)->name, "Real") && state(NEXT) == LZ_KEY_OK,
          "a Meshtastic device with the number of a MeshCore one: ignored");
    check(!lz_svc_node_pubkey(NEXT, out), "a MeshCore key is not used for Meshtastic");
    hear(LATE, "Squatter");
    lz_core_on_pubkey(LATE, K2);
    mc_key(real, LATE, 0x33);
    lz_core_on_mc_node(real, "Late", 1, 5);
    check(node(LATE)->net == LZ_NET_MC && !memcmp(node(LATE)->pubkey, real, 32) && !strcmp(node(LATE)->name, "Late"),
          "an unknown Meshtastic device does not keep a MeshCore one out");

    char s[LZ_KEY_SHORT];
    static const uint8_t M[32] = { 'M', 'a', 'n', 0xFF, 0xEF, 0xBE, 0, 0, 0 };
    check(!strcmp(lz_key_short(M, s), "TWFu /+++ AAAA"), "the short form is the start of the base64 in the phone app");
    printf("%s\n", g_fails ? "KEYS: FAILED" : "KEYS: all passed");
    sim_set_auto_traffic(true);
    return g_fails;
}

/* ---- screens ---- */
static bool shows(const char *t)
{
    lv_obj_t *stack[200];
    int n = 0;
    stack[n++] = lv_scr_act();
    while(n) {
        lv_obj_t *o = stack[--n];
        if(lv_obj_has_class(o, &lv_label_class) && strstr(lv_label_get_text(o), t)) return true;
        for(uint32_t i = 0; i < lv_obj_get_child_cnt(o) && n < 200; i++) stack[n++] = lv_obj_get_child(o, (int32_t)i);
    }
    return false;
}
static void contact(void)
{
    S.nav_depth = 0; S.view = LZ_V_CONTACTS;
    S.contact_sel = node(FRIEND);
    lz_go(LZ_V_CONTACT);
}
static void press(int idx) { S.focus = idx; lz_ui_key(LZ_K_ENTER, 0); }

int key_ui_test(void)
{
    char a[LZ_KEY_SHORT], b[LZ_KEY_SHORT];
    g_fails = 0;
    lz_note_activity();
    S.contact_sel = NULL;
    S.convo = NULL;
    fresh();
    S.net_mt = true;
    lz_apply_networks();
    contact();
    int rows = lz_nav_count();
    check(!shows("Key changed?") && shows(lz_key_short(K1, a)), "screen: the contact page has the key, and nothing to ask");
    lz_core_on_pubkey(FRIEND, K2);
    lz_ui_refresh();
    check(shows("Key changed?") && shows("Check this first") && lz_nav_count() == rows + 1, "screen: another key: a row more");
    press(rows - 1);
    check(S.view == LZ_V_KEY && S.focus == 0 && shows(lz_key_short(K1, a)) && shows(lz_key_short(K2, b)), "screen: its page shows both");
    lz_core_on_pubkey(FRIEND, K3);
    check(!lz_key_live(), "screen: a third key: to be drawn again");
    press(1);
    check(S.view == LZ_V_KEY && uses(FRIEND, K1) && shows(lz_key_short(K3, b)), "screen: a key that was not shown is not accepted, but shown now");
    press(0);
    check(S.view == LZ_V_CONTACT && uses(FRIEND, K1) && shows("Old key kept"), "screen: keep the old one");
    press(rows - 1);
    press(1);
    check(S.view == LZ_V_CONTACT && uses(FRIEND, K3) && !shows("Old key kept") && !shows("Key changed?") && shows(lz_key_short(K3, b)), "screen: use the new one after all");

    lz_core_on_text(FRIEND, lz_svc_identity()->num, "hi", 1, 5);
    for(int i = 0; i < lz_svc_thread_count_all(); i++) if(!lz_svc_thread_at(i)->is_channel && lz_svc_thread_at(i)->node_num == FRIEND) S.convo = lz_svc_thread_at(i);
    S.nav_depth = 0; S.view = LZ_V_MESSAGES;
    lz_svc_open_thread(S.convo);
    lz_go(LZ_V_CONVO);
    check(shows("Encrypted") && !shows("Key changed?"), "screen: a chat as always");
    lz_core_on_pubkey(FRIEND, K1);
    lz_ui_refresh();
    check(shows("Key changed?") && !shows("Encrypted"), "screen: the chat warns");

    uint8_t own[32];
    S.nav_depth = 0; S.view = LZ_V_SETTINGS; S.focus = 0; S.convo = NULL;
    lz_rebuild();
    check(lz_backend_own_key(own) && shows("My Meshtastic key") && shows(lz_key_short(own, a)), "screen: our own is in Settings");
    S.view = LZ_V_HOME; S.contact_sel = NULL;
    lz_rebuild();
    sim_set_auto_traffic(true);
    printf("%s\n", g_fails ? "KEY SCREENS: FAILED" : "KEY SCREENS: all passed");
    return g_fails;
}
