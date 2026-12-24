/* Traceroutes: which channel they go out on, repeats, what comes back, and the screens.
 * Against stock devices they are tested in tests/trace. */
#include "../src/ui/ui.h"
#include "../src/services/mt_channels.h"
#include "../src/services/mt_trace.h"
#include "../src/services/mt_preset.h"
#include "sim_fs.h"
#include "sim_radio.h"
#include <stdio.h>
#include <string.h>

#define DIR_ "lzdata_trace"
void sim_pass(uint32_t ms);                       /* main_sim.c: so much time goes by */
void sim_backend_mute(bool on);
int  sim_backend_sends(uint32_t *last_id);

static int s_fails;
#define CHECK(cond, msg) do { bool ok_ = (cond); printf("%s: trace: %s\n", ok_ ? "ok  " : "FAIL", msg); if(!ok_) s_fails++; } while(0)

static char s_seen[1200];
static void see(const char *l) { size_t n = strlen(s_seen); snprintf(s_seen + n, sizeof s_seen - n, "%s\n", l); }
static bool saw(const char *t) { return strstr(s_seen, t) != NULL; }
static void console(const char *cmd)
{
    char b[80];
    snprintf(b, sizeof b, "%s", cmd);
    s_seen[0] = 0;
    lz_chan_command(b, see);
}
static void pass(uint32_t ms) { while(ms) { uint32_t s = ms < 500 ? ms : 500; sim_pass(s); ms -= s; } }

/* the last frame that went out: its slot, -1 = nothing was sent, -2 = not to be read */
static mt_frame_t s_f;
static mt_data_t s_d;
static int air(void)
{
    uint8_t b[256];
    int n = sim_radio_last_air(b);
    if(!n) return -1;
    mt_header_read(b, n, &s_f);
    int s = mt_channel_open(&s_f, &s_d);
    return s < 0 ? -2 : s;
}
static void hear(uint32_t from, uint32_t to, int slot, int port, uint32_t request, const void *data, int len)
{
    static uint32_t id = 0x71000000;
    uint8_t b[256];
    mt_frame_t f;
    mt_data_t d;
    memset(&f, 0, sizeof f); memset(&d, 0, sizeof d);
    f.from = from; f.to = to; f.id = ++id; f.hop_limit = f.hop_start = 3; f.channel_hash = (uint8_t)mt_channel_hash_at(slot);
    d.portnum = (uint16_t)port; d.request_id = request; d.has_bitfield = true; d.plen = (uint8_t)len;
    memcpy(d.payload, data, (size_t)len);
    int n = mt_data_encode(b + MT_HEADER_LEN, sizeof b - MT_HEADER_LEN, &d);
    mt_crypt_at(slot, b + MT_HEADER_LEN, n, from, f.id);
    mt_header_write(b, &f);
    sim_radio_hear(b, MT_HEADER_LEN + n);
}
static void nodeinfo(uint32_t num, const char *name, int slot)
{
    uint8_t u[40] = { 2 << 3 | 2, (uint8_t)strlen(name) };
    memcpy(u + 2, name, strlen(name));
    hear(num, MT_BROADCAST, slot, MT_PORT_NODEINFO, 0, u, 2 + (int)strlen(name));
}
static lz_trace_state_t state(uint32_t num) { return lz_trace_get(num, NULL, NULL); }
/* starts a trace after the pause; which slot did it go out on? -3 = refused */
static int ask(uint32_t num)
{
    pass(31000);
    air();
    return lz_trace_start(lz_svc_node_by_num(num)) == LZ_TRACE_OK ? air() : -3;
}

enum { ANN = 0x5a000001, BOB, CID, DOT, EVE, FAY };

int mt_trace_selftest(void)
{
    s_fails = 0;
    CHECK(mt_route_selftest(), "the content, against bytes of the official software");
    sim_reset_dir(DIR_); sim_mkdirs(DIR_);
    lz_svc_init(DIR_, false);
    sim_set_auto_traffic(false);
    lz_backend_set_networks(true, false);
    uint32_t hike, club, me = lz_svc_identity()->num;
    CHECK(lz_chan_new("Hike", &hike) == LZ_CHAN_OK && lz_chan_new("Club", &club) == LZ_CHAN_OK, "(two private channels)");

    nodeinfo(ANN, "Ann", 0);
    nodeinfo(BOB, "Bob", 1);
    nodeinfo(CID, "Cid", 1); nodeinfo(CID, "Cid", 0);
    nodeinfo(DOT, "Dot", 0); nodeinfo(DOT, "Dot", 2);
    hear(EVE, MT_BROADCAST, 1, MT_PORT_TEXT, 0, "hi", 2);
    hear(FAY, MT_BROADCAST, 0, MT_PORT_TEXT, 0, "hi", 2); hear(FAY, MT_BROADCAST, 1, MT_PORT_TEXT, 0, "hi", 2);
    CHECK(ask(ANN) == 0 && s_f.to == ANN && s_f.want_ack && s_d.want_response && !s_d.plen && s_f.hop_limit == 3 && s_f.hop_start == 3 && !s_f.next_hop &&
          s_d.portnum == MT_PORT_TRACEROUTE, "a request looks like the one of stock firmware");
    CHECK(ask(BOB) == 1, "a node known from a private channel is asked there");
    CHECK(ask(CID) == 0, "...until it introduces itself on the public one");
    CHECK(ask(DOT) == 2, "the last NodeInfo decides");
    CHECK(ask(EVE) == 1, "a node without NodeInfo, heard on a private channel: not on the public one");
    CHECK(ask(FAY) == 0, "...heard on both: on the public one");
    lz_svc_flush();
    lz_svc_init(DIR_, false);
    sim_set_auto_traffic(false);
    lz_backend_set_networks(true, false);
    CHECK(ask(BOB) == 1 && ask(ANN) == 0 && ask(DOT) == 2 && ask(EVE) == 1, "the same after a restart");
    lz_chan_leave(hike); lz_chan_leave(club);
    CHECK(ask(BOB) == -3 && air() == -1 && ask(EVE) == -3 && air() == -1, "that channel is gone: nothing is sent");
    CHECK(ask(DOT) == 0, "...unless the node was on the public one as well");
    pass(31000);
    air();
    console("trace Bob");
    CHECK(saw("private channel") && air() == -1, "console: says why");

    /* repeats */
    pass(31000);
    sim_backend_mute(true);
    CHECK(lz_trace_start(lz_svc_node_by_num(ANN)) == LZ_TRACE_OK && lz_trace_start(lz_svc_node_by_num(FAY)) == LZ_TRACE_WAIT && lz_trace_wait_s() == 30, "30 s between two");
    pass(5000);
    CHECK(sim_backend_sends(NULL) == 1 && lz_trace_wait_s() == 25, "(it counts down)");
    pass(25000);
    CHECK(sim_backend_sends(NULL) == 3 && state(ANN) == LZ_TRACE_ASKING, "no answer: sent three times");
    pass(20000);
    CHECK(sim_backend_sends(NULL) == 3 && state(ANN) == LZ_TRACE_SILENT, "...then given up");
    uint32_t id;
    sim_backend_mute(true);
    lz_trace_start(lz_svc_node_by_num(ANN));
    sim_backend_sends(&id);
    lz_core_on_echo(id, 0x33);
    pass(25000);
    CHECK(sim_backend_sends(NULL) == 1 && state(ANN) == LZ_TRACE_ASKING, "a neighbour passed it on: no repeats, but we wait");
    pass(10000);
    CHECK(state(ANN) == LZ_TRACE_SILENT, "...not forever");

    /* answers */
    mt_route_t r = { { { BOB, MT_ROUTE_UNKNOWN }, { 26, MT_SNR_UNKNOWN, -43 }, 2, 3 }, { { 0x99 }, { -67 }, 1, 1 } }, got;
    uint8_t p[MT_ROUTE_BYTES], bad[2] = { 3 << 3, MT_ROUTE_NO_RESPONSE };
    int n = mt_route_encode(p, sizeof p, &r);
    hear(FAY, me, 0, MT_PORT_TRACEROUTE, id, p, n);
    hear(ANN, me, 0, MT_PORT_TRACEROUTE, id + 1, p, n);
    hear(ANN, FAY, 0, MT_PORT_TRACEROUTE, id, p, n);
    CHECK(lz_chan_new("Side", &club) == LZ_CHAN_OK, "(another channel)");
    hear(ANN, me, 1, MT_PORT_TRACEROUTE, id, p, n);
    CHECK(state(ANN) == LZ_TRACE_SILENT, "answers of others, to something else, or on another channel, do not count");
    hear(ANN, me, 0, MT_PORT_TRACEROUTE, id, p, n);
    CHECK(lz_trace_get(ANN, &got, NULL) == LZ_TRACE_DONE && got.there.nodes == 2 && got.back.snrs == 2 && got.back.snr[1] == -20, "a late answer still counts, with the signal we heard");
    CHECK(lz_trace_next_hop(ANN) == 2 && !lz_trace_next_hop(DOT), "the first device on the way is the next hop from now on");
    lz_trace_start(lz_svc_node_by_num(ANN));
    sim_backend_sends(&id);
    pass(30000);
    CHECK(!lz_trace_next_hop(ANN), "...until nobody answers over it");
    lz_trace_start(lz_svc_node_by_num(ANN));
    sim_backend_sends(&id);
    hear(ANN, me, 0, MT_PORT_ROUTING, id, bad, 2);
    CHECK(state(ANN) == LZ_TRACE_REFUSED, "a refusal is one");

    /* presets: 1 = LongSlow */
    CHECK(!lz_trace_takes_long() && lz_mt_radio_set(1, 0) && lz_trace_takes_long(), "a slow preset takes longer");
    pass(31000);
    sim_backend_mute(true);
    lz_trace_start(lz_svc_node_by_num(ANN));
    printf("      LongSlow: %u s to the first repeat, %u s for the answer\n", (unsigned)mt_answer_ms(6000, 1) / 1000, (unsigned)mt_answer_ms(30000, 4) / 1000);
    pass(12000);
    CHECK(sim_backend_sends(NULL) == 1, "...the question is not repeated while the answer may still be on its way");
    pass(60000);
    CHECK(sim_backend_sends(NULL) == 3, "...but later");
    pass(25000);
    CHECK(state(ANN) == LZ_TRACE_ASKING, "...and it is not given up too early");
    pass(60000);
    CHECK(state(ANN) == LZ_TRACE_SILENT, "...but in the end");
    sim_backend_mute(true);
    lz_trace_start(lz_svc_node_by_num(ANN));
    pass(3000);
    lz_mt_radio_set(0, 0);
    pass(60000);
    CHECK(state(ANN) == LZ_TRACE_MOVED && sim_backend_sends(NULL) == 1, "another preset ends it, and it is not sent there");
    sim_backend_mute(true);
    lz_trace_start(lz_svc_node_by_num(ANN));
    sim_backend_sends(&id);
    hear(ANN, me, 0, MT_PORT_TRACEROUTE, id, p, n);
    CHECK(lz_trace_next_hop(ANN) == 2 && lz_mt_radio_set(0, 5), "(a next hop)");
    pass(1000);
    CHECK(!lz_trace_next_hop(ANN), "...is forgotten there");
    lz_mt_radio_set(0, 0);
    sim_backend_mute(false);
    pass(31000);
    lz_backend_set_networks(false, true);
    CHECK(lz_trace_start(lz_svc_node_by_num(ANN)) == LZ_TRACE_NO_RADIO && !lz_trace_wait_s(), "Meshtastic is off: not sent, and no pause");
    lz_backend_set_networks(true, false);
    static const uint8_t KEY[32] = { 0x5b, 1 };
    lz_core_on_mc_node(KEY, "Core", 1, 0);
    CHECK(lz_trace_start(lz_svc_node_by_name("Core")) == LZ_TRACE_NO_NODE, "not for MeshCore");

    console("trace"); CHECK(saw("usage") && saw("on the air"), "console: help");
    console("trace Nobody"); CHECK(saw("no such device"), "console: a wrong name");
    console("trace !5a00zz"); CHECK(saw("no such device"), "console: a wrong id");
    console("trace !5a000001"); CHECK(saw("asking Ann"), "console: by id");
    air();
    hear(ANN, me, 0, MT_PORT_TRACEROUTE, s_f.id, p, n);
    CHECK(saw("  > Bob (7 dB, good)\n  > Unknown device (signal unknown)\n  > Ann (-11 dB, fair)\n") && saw("  Ann\n  > !00000099 (-17 dB, weak)\n  > This T-Deck (-5 dB, good)"), "console: the result");
    if(s_fails) puts(s_seen);
    printf("%s\n", s_fails ? "TRACE: FAILED" : "TRACE: all passed");
    return s_fails;
}

/* ---- screens ---- */
static bool shows(const char *t)
{
    s_seen[0] = 0;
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
static void contact(const char *name)
{
    S.nav_depth = 0; S.view = LZ_V_CONTACTS;
    S.contact_sel = lz_svc_node_by_name(name);
    lz_go(LZ_V_CONTACT);
}

int mt_trace_ui_test(void)
{
    s_fails = 0;
    lz_note_activity();
    S.contact_sel = NULL;
    sim_reset_dir(DIR_); sim_mkdirs(DIR_);
    lz_svc_init(DIR_, false);
    S.net_mt = true;
    lz_apply_networks();
    sim_set_auto_traffic(false);
    pass(31000);
    static const uint8_t KEY[32] = { 0x5c, 1 };
    nodeinfo(0x7c3a91d0, "Ava Reyes", 0);
    lz_core_on_mc_node(KEY, "Core", 1, 0);
    lz_node_rt *ava = lz_svc_node_by_name("Ava Reyes"), *mc = NULL;
    const lz_node_rt *all;
    for(int i = lz_svc_nodes(&all); i--;) if(all[i].net == LZ_NET_MC) mc = (lz_node_rt *)&all[i];
    CHECK(ava != NULL && mc != NULL, "(the people of the simulator)");
    if(!ava || !mc) return s_fails;
    contact(mc->name);
    CHECK(!shows("Trace route") && lz_nav_count() <= 2, "screen: no row for MeshCore contacts");
    contact("Ava Reyes");
    CHECK(shows("Trace route") && shows("The way to this device") && lz_nav_count() == 3, "screen: a row on the contact page");
    air();
    S.focus = 2; lz_ui_key(LZ_K_ENTER, 0);
    CHECK(S.view == LZ_V_TRACE && air() == 0 && shows("Asking Ava Reyes"), "screen: it asks");
    lz_ui_key(LZ_K_BACK, 0);
    CHECK(S.view == LZ_V_CONTACT && shows("Asking..."), "screen: back on the contact page, it goes on");
    pass(4000);
    lz_ui_refresh();
    CHECK(state(ava->num) == LZ_TRACE_DONE && shows("Again in 2"), "screen: then the row says how long to wait");
    S.focus = 2; lz_ui_key(LZ_K_ENTER, 0);
    CHECK(S.view == LZ_V_TRACE && air() == -1 && shows("FROM YOU TO") && shows("7 dB, good") && shows("Unknown device") && shows("This T-Deck") && lz_nav_count() == 6,
          "screen: the result is there, nothing is sent");
    S.focus = 0; lz_ui_key(LZ_K_ENTER, 0);
    CHECK(air() == -1 && shows("Possible in 2"), "screen: not again before the pause is over");
    pass(31000);
    CHECK(lz_trace_live() && shows("Sends a question"), "screen: the row changes without a rebuild");
    sim_backend_mute(true);
    S.focus = 0; lz_ui_key(LZ_K_ENTER, 0);
    CHECK(shows("Asking Ava"), "screen: once more");
    pass(60000);
    CHECK(!lz_trace_live(), "screen: there is something new to show");
    lz_ui_refresh();
    CHECK(shows("No answer. The path may be broken, or the device is off."), "screen: no answer");
    sim_backend_mute(false);
    S.nav_depth = 0; S.view = LZ_V_HOME; S.contact_sel = NULL;
    lz_rebuild();
    sim_set_auto_traffic(true);
    printf("%s\n", s_fails ? "TRACE SCREENS: FAILED" : "TRACE SCREENS: all passed");
    return s_fails;
}
