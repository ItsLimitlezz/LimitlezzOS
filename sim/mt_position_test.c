/* Our own position and who may know it (mt_position.c), and reading a GPS (nmea.c, gps.c).
 * The same rules on real radio frames: tests/radio_bus; against the official firmware:
 * tests/app_link. */
#include "../src/services/mesh.h"
#include "../src/services/gps.h"
#include "../src/services/mt_api.h"
#include "../src/services/mt_channels.h"
#include "../src/services/mt_position.h"
#include "../src/services/mt_preset.h"
#include "../src/services/nmea.h"
#include "card_fault.h"
#include "sim_fs.h"
#include "sim_radio.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DIR_ "lzdata_position"
#define FILE_ DIR_ "/mt_pos.cfg"
#define LAT 473769123
#define LON 85417456
extern lz_mt_packet_t sim_sent_pos;
extern int  sim_pos_sends, sim_pos_withdrawn[3], sim_busy_pct;
extern int  lz_store_test_cut;
extern void sim_skip_ms(uint32_t ms);
extern uint32_t sim_gps_speaks, sim_gps_baud(void);
extern char sim_gps_written[256];
extern int  sim_gps_written_n, sim_gps_opens;
extern void sim_gps_say(const char *text);

static int s_fails;
#define CHECK(cond, msg) do { bool ok_ = (cond); printf("%s: position: %s\n", ok_ ? "ok  " : "FAIL", msg); if(!ok_) s_fails++; } while(0)

static void fresh(void)
{
    cf_clear();
    lz_gps_set(false);
    sim_busy_pct = 0;
    sim_reset_dir(DIR_); sim_mkdirs(DIR_);
    lz_svc_init(DIR_, false);
    sim_set_auto_traffic(false);
    sim_pos_sends = 0;
}
static void restart(void) { lz_svc_flush(); lz_svc_init(DIR_, false); sim_pos_sends = 0; }
static void pass(uint32_t ms) { while(ms) { uint32_t k = ms < 6000 ? ms : 6000; sim_skip_ms(k); lz_svc_loop(); ms -= k; } }

/* ---- numbers ---- */

static void test_numbers(void)
{
    /* what 2.7.26 sends for these with that precision (tests/app_link compares with the running one) */
    static const struct { int32_t in; int bits; int32_t out; } V[] = {
        { 473769123, 16, 473792512 }, { 473769123, 13, 473694208 }, { 473769123, 11, 472907776 }, { 473769123, 32, 473769123 },
        { -338568000, 16, -338591744 }, { -338568000, 13, -338427904 }, { 85417456, 13, 85196800 }, { 1, 16, 32768 }, { -1, 16, -32768 },
    };
    bool same = true;
    for(unsigned i = 0; i < sizeof V / sizeof V[0]; i++) if(lz_pos_round(V[i].in, V[i].bits) != V[i].out) {
        same = false;
        printf("      %d at %d bits: %d, not %d\n", V[i].in, V[i].bits, lz_pos_round(V[i].in, V[i].bits), V[i].out);
    }
    CHECK(same, "rounded as in the official firmware");
    char b[24];
    CHECK(!strcmp(lz_pos_share_text(0, b, sizeof b), "Off") && !strcmp(lz_pos_share_text(16, b, sizeof b), "About 400 m") &&
          !strcmp(lz_pos_share_text(13, b, sizeof b), "About 3 km") && !strcmp(lz_pos_share_text(11, b, sizeof b), "About 12 km") &&
          !strcmp(lz_pos_share_text(32, b, sizeof b), "Exact"), "the steps have the names the user reads");
    bool off = true;
    for(int bits = 10; bits < 32; bits++) for(int i = 0; i < 2000; i++) {
        int32_t v = (int32_t)(i * 899999 - 899000000);
        off = off && abs(lz_pos_round(v, bits) - v) * 1e-7f * 111195.0f <= lz_pos_error_m(bits) * 1.001f + 0.02f;
    }
    CHECK(off, "a rounded position is off by what we say at most");

    float zh_ny = lz_pos_metres(473769000, 85417000, 407128000, -740060000);
    CHECK(fabsf(zh_ny - 6325000) < 15000 && fabsf(lz_pos_metres(473769000, 85417000, 473769000, 85550000) - 1001) < 5 &&
          lz_pos_metres(5, 5, 5, 5) == 0 && fabsf(lz_pos_metres(0, 1799999000, 0, -1799999000) - 22) < 3, "distances, also over the date line");

    static const struct { const char *t; bool ok; int32_t lat, lon; } T[] = {
        { "47.3769, 8.5417", true, 473769000, 85417000 }, { "47.3769123,8.5417456", true, LAT, LON }, { " 47.3769 8.5417 ", true, 473769000, 85417000 },
        { "-33.8568, 151.2153", true, -338568000, 1512153000 }, { "(47.37691234567, 8.54174561)", true, 473769123, 85417456 },
        { "47.3769\xC2\xB0 N, 8.5417\xC2\xB0 W", true, 473769000, -85417000 }, { "33.8S,151E", true, -338000000, 1510000000 }, { "47,8", true, 470000000, 80000000 },
        { "", false, 0, 0 }, { "47.3769", false, 0, 0 }, { "91, 8", false, 0, 0 }, { "47, 181", false, 0, 0 }, { "0, 0", false, 0, 0 }, { "47.1.2, 8", false, 0, 0 },
        { "47.3769, 8.5417, 400", false, 0, 0 }, { "Zurich", false, 0, 0 }, { "47..3, 8", false, 0, 0 }, { "-47S, 8E", false, 0, 0 }, { "9999999999999999999999, 1", false, 0, 0 },
        { "47,3769, 8,5417", false, 0, 0 }, { "47 22 37, 8 32 30", false, 0, 0 },
    };
    fresh();
    bool typed = true;
    for(unsigned i = 0; i < sizeof T / sizeof T[0]; i++) {
        lz_pos_forget();
        lz_pos_t p;
        bool ok = lz_pos_type(T[i].t) == LZ_POS_OK, has = lz_pos_get(&p);
        if(ok != T[i].ok || has != ok || (ok && (p.lat_i != T[i].lat || p.lon_i != T[i].lon || p.src != LZ_POS_TYPED))) { typed = false; printf("      \"%s\"\n", T[i].t); }
    }
    CHECK(typed, "typed places: as map apps copy them, and nothing else");
}

/* ---- who gets to know ---- */

/* Is the exact place anywhere in there? Also as text or in another field: looks for the
 * upper three bytes of each coordinate in any position. */
static bool leaks(const lz_mt_packet_t *p)
{
    uint32_t v[2] = { LAT, LON };
    for(int k = 0; k < 2; k++) for(int i = 0; i + 4 <= p->plen; i++) {
        uint32_t w = (uint32_t)p->payload[i] | (uint32_t)p->payload[i + 1] << 8 | (uint32_t)p->payload[i + 2] << 16 | (uint32_t)p->payload[i + 3] << 24;
        if(w == v[k]) return true;
    }
    return false;
}
static bool sent_as(uint32_t chan, int bits)
{
    mt_position_t m;
    return sim_sent_pos.chan == chan && mt_position_decode(sim_sent_pos.payload, sim_sent_pos.plen, &m) && m.has_lat && m.has_lon &&
           m.latitude_i == lz_pos_round(LAT, bits) && m.longitude_i == lz_pos_round(LON, bits) && m.precision_bits == bits &&
           m.has_alt == (bits == 32 && m.location_source != 1) && leaks(&sim_sent_pos) == (bits == 32);
}
static lz_mt_packet_t position(uint32_t chan, bool ask)          /* as the phone app would make it: exact */
{
    lz_mt_packet_t p;
    memset(&p, 0, sizeof p);
    p.to = 0xFFFFFFFFu; p.from = lz_svc_identity()->num; p.id = lz_svc_packet_id();
    p.portnum = 3; p.chan = chan; p.want_response = ask;
    static const uint8_t extra[] = { 0x58, 0x96, 0x01, 0x7A, 4, 'h', 'e', 'r', 'e' };       /* PDOP, and something unknown */
    int n = 0;
    p.payload[n++] = 0x0D; for(int i = 0; i < 4; i++) p.payload[n++] = (uint8_t)((uint32_t)LAT >> (8 * i));
    p.payload[n++] = 0x15; for(int i = 0; i < 4; i++) p.payload[n++] = (uint8_t)((uint32_t)LON >> (8 * i));
    p.payload[n++] = 0x18; p.payload[n++] = 0x99; p.payload[n++] = 3;                        /* height */
    memcpy(p.payload + n, extra, sizeof extra); n += (int)sizeof extra;
    p.payload[n++] = 0xB8; p.payload[n++] = 1; p.payload[n++] = 32;                          /* "exact" */
    p.plen = (uint8_t)n;
    return p;
}

static uint32_t channel(const char *name) { uint32_t id = 0; lz_chan_new(name, &id); return id; }

static void test_sharing(void)
{
    fresh();
    uint32_t a = channel("Family"), b = channel("Hiking");
    lz_pos_from_gps(LAT, LON, true, 409, 9);
    pass(4 * 3600000u);
    lz_mt_packet_t p = position(0, false), q = position(a, false), r = position(a, true);
    CHECK(sim_pos_sends == 0 && !lz_pos_shared() && !lz_pos_share(0) && !lz_pos_share(a), "nobody turned it on: nothing goes out in four hours");
    CHECK(lz_pos_asked(5, 1, 0, 3) == -1 && lz_pos_asked(5, 1, a, 3) == -1 && sim_pos_sends == 0, "...nor when another node asks");
    CHECK(!lz_backend_send(&p) && !lz_backend_send(&q) && sim_pos_sends == 0, "...nor when the phone app wants to");
    CHECK(lz_backend_send(&r) && sim_sent_pos.plen == 0 && sim_sent_pos.want_response, "...but the app can ask where somebody is, without our own place in it");
    bool atak = true;
    static const uint16_t PORT[] = { 72, 73, 78, 257 };
    for(int i = 0; i < 4; i++) { p = position(a, false); p.portnum = PORT[i]; atak = atak && !lz_backend_send(&p); }
    CHECK(atak, "...nor inside messages of other kinds that have a place in them");

    fresh();
    a = channel("Family"); b = channel("Hiking");
    CHECK(lz_pos_share_set(b, 13) == LZ_POS_OK && lz_pos_share(b) == 13 && !lz_pos_share(a) && !lz_pos_share(0), "turned on for one channel: the others stay off");
    pass(60000);
    CHECK(sim_pos_sends == 0, "on, but we do not know where we are: nothing goes out");
    lz_pos_from_gps(LAT, LON, true, 409, 9);
    pass(12000);
    CHECK(sim_pos_sends == 1 && sent_as(b, 13), "the timer sends it there, as precise as chosen, and the exact place is not in it");
    CHECK(sim_sent_pos.bg && sim_sent_pos.to == 0xFFFFFFFFu && !sim_sent_pos.want_response && !sim_sent_pos.want_ack && sim_sent_pos.hop_limit == 3, "...to all, asking for nothing");
    CHECK(lz_pos_asked(5, 77, b, 2) == 1 && sim_pos_sends == 2 && sent_as(b, 13) && sim_sent_pos.to == 5 && sim_sent_pos.request_id == 77, "who asks there gets the same");
    CHECK(lz_pos_asked(6, 78, b, 2) == 0 && lz_pos_asked(6, 78, a, 2) == -1 && lz_pos_asked(6, 78, 0, 2) == -1 && sim_pos_sends == 2, "not twice in 3 minutes, and not on another channel");
    pass(181000);
    CHECK(lz_pos_asked(6, 79, b, 2) == 1, "...then again");
    p = position(b, false);
    CHECK(lz_backend_send(&p) && sent_as(b, 13) && sim_sent_pos.plen < 25, "the phone app sends an exact one: it goes out like ours, with nothing else in it");
    p = position(a, false); q = position(0, false);
    CHECK(!lz_backend_send(&p) && !lz_backend_send(&q), "...and not at all where sharing is off");

    CHECK(lz_pos_share_set(0, 32) == LZ_POS_OK && lz_pos_share(0) == 16, "never exact on LongFast");
    uint32_t o = 0;
    lz_chan_join("Open", "AQ==", &o);
    CHECK(o && lz_pos_share_set(o, 32) == LZ_POS_OK && lz_pos_share(o) == 16, "...nor on another channel with the public key");
    CHECK(lz_pos_share_set(b, 32) == LZ_POS_OK, "exact on a private one");
    p = position(b, false);
    CHECK(lz_backend_send(&p) && sim_sent_pos.plen && leaks(&sim_sent_pos), "...is exact");
    p = position(b, false); p.portnum = 72;
    CHECK(lz_backend_send(&p), "...and then messages of other kinds may go there, too");

    int w = sim_pos_withdrawn[0];
    CHECK(lz_pos_share_set(b, 0) == LZ_POS_OK && sim_pos_withdrawn[0] == w + 1 && !lz_pos_share(b), "off: what still waits to be sent is taken back");
    p = position(b, false);
    CHECK(!lz_backend_send(&p), "...and nothing more goes out");
    CHECK(lz_pos_share_set(12345, 13) == LZ_POS_NO_CHANNEL && !lz_pos_share(12345), "a channel that does not exist cannot be turned on");

    /* our NodeInfo and the text of a message hold no place */
    lz_pos_share_set(b, 13);
    restart();
    CHECK(lz_pos_share(b) == 13 && lz_pos_share(0) == 16 && !lz_pos_share(a), "all of it is the same after a restart");
    pass(3 * 3600000u);
    lz_pos_t at;
    CHECK(lz_pos_get(&at) && at.old && at.lat_i == LAT && sim_pos_sends == 0 && lz_pos_asked(5, 1, b, 3) == -1, "a place from before the restart is shown, but not sent");

    char link[200];
    CHECK(lz_chan_link(b, link, sizeof link) && lz_chan_leave(b) == LZ_CHAN_OK && !lz_pos_share(b), "left the channel");
    lz_chan_added_t got;
    CHECK(lz_chan_add_link(link, &got) == LZ_CHAN_OK && got.added == 1 && !lz_pos_share(got.id), "joined again: sharing is off");
}

/* the power fails after the channel was left, but before our file heard of it */
static void test_left(void)
{
    fresh();
    uint32_t a = channel("Family");
    char link[200], old[256] = "";
    lz_chan_link(a, link, sizeof link);
    lz_pos_share_set(a, 13);
    FILE *f = fopen(FILE_, "rb");
    size_t n = f ? fread(old, 1, sizeof old, f) : 0;
    if(f) fclose(f);
    lz_chan_leave(a);
    lz_svc_flush();
    f = fopen(FILE_, "wb"); fwrite(old, 1, n, f); fclose(f);
    remove(FILE_ ".old"); remove(FILE_ ".bak"); remove(FILE_ ".tmp");
    lz_svc_init(DIR_, false);
    lz_chan_added_t got;
    CHECK(n > 10 && lz_chan_add_link(link, &got) == LZ_CHAN_OK && !lz_pos_share(got.id), "power failed while leaving a channel: joined again, sharing is off");
}

static void test_timer(void)
{
    fresh();
    uint32_t a = channel("Family"), b = channel("Hiking");
    lz_pos_share_set(a, 16);
    lz_pos_type("47.3769123, 8.5417456");
    pass(12000);
    CHECK(sim_pos_sends == 0, "not in the first 30 seconds");
    pass(30000);
    CHECK(sim_pos_sends == 1 && sent_as(a, 16), "a typed place goes out once");
    pass(3540000);
    CHECK(sim_pos_sends == 1, "...not again for an hour");
    pass(60000);
    CHECK(sim_pos_sends == 2, "...then again");
    lz_pos_share_set(b, 13);
    pass(280000);
    CHECK(sim_pos_sends == 2, "another channel turned on: not before 5 minutes have passed");
    pass(30000);
    CHECK(sim_pos_sends == 3 && sim_sent_pos.chan == b, "...then it goes there, without waiting for the hour");
    pass(3 * 3600000u);
    CHECK(sim_pos_sends == 6, "two channels: still one message an hour for all together");
    int before = sim_pos_sends;
    restart();
    pass(120000);
    CHECK(before == 6 && sim_pos_sends == 0, "a restart is no reason to send again");
    pass(3600000u);
    CHECK(sim_pos_sends == 1 && lz_pos_share(sim_sent_pos.chan), "...the hour goes on, and a typed place is still sent after a restart");

    fresh();
    a = channel("Family");
    lz_pos_share_set(a, 32);
    lz_pos_from_gps(LAT, LON, true, 409, 9);
    pass(42000);
    int n = sim_pos_sends;
    lz_pos_from_gps(LAT + 5000, LON, true, 409, 9);              /* 55 m */
    pass(400000);
    CHECK(n == 1 && sim_pos_sends == 1, "moved 55 m: not worth a message");
    lz_pos_from_gps(LAT + 10000, LON, true, 409, 9);             /* 111 m */
    pass(6000);
    CHECK(sim_pos_sends == 2, "moved 111 m, and 5 minutes have passed: it goes out");
    lz_pos_from_gps(LAT + 100000, LON, true, 409, 9);
    pass(240000);
    CHECK(sim_pos_sends == 2, "...never more often than every 5 minutes");
    pass(66000);
    CHECK(sim_pos_sends == 3, "...then again");
    lz_pos_share_set(a, 13);
    lz_pos_from_gps(LAT + 100000, LON, true, 409, 9);
    pass(400000);
    n = sim_pos_sends;
    lz_pos_from_gps(LAT + 120000, LON, true, 409, 9);
    pass(400000);
    CHECK(sim_pos_sends == n, "moved within the square that is shared: nothing new to tell");

    fresh();
    a = channel("Family");
    lz_pos_share_set(a, 16);
    lz_pos_type("47.3769123, 8.5417456");
    sim_busy_pct = 25;
    pass(120000);
    CHECK(sim_pos_sends == 0, "waits while the channel is busy");
    sim_busy_pct = 24;
    pass(6000);
    CHECK(sim_pos_sends == 1, "...and goes when it no longer is");
    for(int i = 0; i < 79; i++) lz_core_on_position(0x5000u + (uint32_t)i, 1000, 1000, false, 0, 0, 0, 5);
    pass(3600000u);
    CHECK(sim_pos_sends == 1, "many nodes around: longer than an hour, as in the official firmware");
    pass(3600000u * 3);
    CHECK(sim_pos_sends > 1, "...but not for ever");
    /* 80 there: 1.2 times an hour with ShortFast, 4.3 with LongFast, 14 with LongSlow */
    uint32_t took[2];
    for(int i = 0; i < 2; i++) {
        lz_mt_radio_set(i ? 1 : 6, 0);
        CHECK(lz_pos_share(a) == 16, "the precision stays when the preset changes");
        n = sim_pos_sends;
        while(sim_pos_sends == n) pass(60000);                   /* from one to the next */
        n = sim_pos_sends;
        for(took[i] = 0; sim_pos_sends == n && took[i] < 40 * 3600000u; took[i] += 60000) {
            pass(60000);
            if(took[i] % 1800000 == 0) for(int k = 0; k < 79; k++) lz_core_on_position(0x5000u + (uint32_t)k, 1000, 1000, false, 0, 0, 0, 5);
        }
    }
    printf("      %u min with ShortFast, %u min with LongSlow\n", (unsigned)(took[0] / 60000), (unsigned)(took[1] / 60000));
    CHECK(took[0] > 3600000u && took[1] > 2 * took[0], "...and the longer a frame takes, the longer the interval");
    lz_mt_radio_set(0, 0);
}

static void test_sources(void)
{
    fresh();
    lz_pos_t p;
    CHECK(!lz_pos_get(&p), "at first we have no position");
    lz_pos_from_phone(100000000, 200000000, false, 0);
    CHECK(lz_pos_get(&p) && p.src == LZ_POS_PHONE, "from the phone");
    lz_pos_from_gps(LAT, LON, true, 409, 9);
    lz_pos_from_phone(100000001, 200000000, false, 0);
    CHECK(lz_pos_get(&p) && p.src == LZ_POS_GPS && p.lat_i == LAT && p.sats == 9, "a GPS comes before the phone");
    pass(16 * 60000u);
    lz_pos_from_phone(100000002, 200000000, false, 0);
    CHECK(lz_pos_get(&p) && p.src == LZ_POS_PHONE, "...unless it has been silent for a while");
    lz_pos_from_gps(LAT, LON, true, 409, 9);
    lz_pos_type("1, 2");
    lz_pos_from_gps(LAT, LON, true, 409, 9);
    CHECK(lz_pos_get(&p) && p.src == LZ_POS_TYPED && p.lat_i == 10000000, "a typed place stays until it is forgotten");
    CHECK(lz_pos_forget() == LZ_POS_OK && !lz_pos_get(&p), "forget my position: it is gone");
    restart();
    char raw[256] = "";
    FILE *f = fopen(FILE_, "rb");
    if(f) { raw[fread(raw, 1, sizeof raw - 1, f)] = 0; fclose(f); }
    CHECK(!lz_pos_get(&p) && !strstr(raw, "473769") && !strstr(raw, "10000000"), "...from the card as well");
    lz_pos_from_gps(LAT, LON, true, 409, 9);
    lz_pos_gps_off();
    CHECK(!lz_pos_get(&p), "GPS switched off: what it said is gone");
    lz_pos_from_gps(0, 0, false, 0, 0);
    lz_pos_from_phone(950000000, 0, false, 0);
    CHECK(!lz_pos_get(&p), "0, 0 and places that do not exist are not taken");

    /* the others */
    lz_core_on_position(0x77, LAT + 300000, LON + 300000, false, 0, 0, 13, 5);
    lz_node_rt *n = lz_svc_node_by_num(0x77);
    char b[48];
    CHECK(n && !lz_pos_to(n, b, sizeof b) && !strcmp(lz_pos_within(n, b, sizeof b), "within about 3 km"), "without an own position there is no distance");
    lz_pos_from_gps(LAT, LON, true, 409, 9);
    CHECK(lz_pos_to(n, b, sizeof b) && !strcmp(b, "4.0 km, north-east") && lz_pos_to_short(n, b, sizeof b) && !strcmp(b, "4.0 km"), "distance and direction");
    printf("      %s\n", b);
    lz_core_on_position(0x77, LAT - 100000, LON, false, 0, 0, 13, 5);
    CHECK(lz_pos_to(n, b, sizeof b) && !strcmp(b, "less than 3 km"), "closer than their position is precise: no direction");
    lz_core_on_position(0x77, LAT - 100000, LON, false, 0, 0, 0, 5);
    CHECK(lz_pos_to(n, b, sizeof b) && !strcmp(b, "1.1 km, south") && !lz_pos_within(n, b, sizeof b)[0], "precision no longer told: none shown");
}

/* ---- the phone app ---- */

static bool app_sees(const mt_api_self_t *self)          /* in all it reads when it connects */
{
    static uint8_t b[MT_API_FRAME_MAX];
    mt_api_sync_t s;
    mt_api_sync_start(&s, 1);
    bool seen = false;
    for(int n; (n = mt_api_sync_next(&s, 1, self, NULL, 0, b, sizeof b)) > 0;)
        for(int i = 0; i + 4 <= n; i++) seen |= ((uint32_t)b[i] | (uint32_t)b[i + 1] << 8 | (uint32_t)b[i + 2] << 16 | (uint32_t)b[i + 3] << 24) == LAT;
    return seen;
}

static void test_app(void)
{
    fresh();
    uint32_t a = channel("Family"), b = channel("Hiking");
    mt_api_self_t me = { .num = 0x1234, .long_name = "x", .short_name = "x", .batt = -1 };
    lz_pos_from_gps(LAT, LON, true, 409, 9);
    CHECK(app_sees(&me), "our own position is told to the app. Only a paired one: tests/app_link/bluetooth_test.py");
    static mt_api_local_t r;
    mt_data_t ask = { .portnum = MT_PORT_POSITION, .want_response = true };
    mt_position_t m;
    mt_api_local_request(&me, &ask, &r);
    bool told = r.has_reply && mt_position_decode(r.reply.payload, r.reply.plen, &m) && m.latitude_i == LAT;
    lz_pos_forget();
    mt_api_local_request(&me, &ask, &r);
    CHECK(told && !r.has_reply && r.error == MT_ROUTE_NO_RESPONSE, "...also when it asks, if there is one");
    lz_pos_from_gps(LAT, LON, true, 409, 9);

    /* What the app asks for a channel, by what it was told. The rest: tests/app_link/position_test.py */
    app_sees(&me);
    CHECK(mt_api_channel_position(a, 0) == MT_POS_KEEP && mt_api_channel_position(a, 13) == 13, "the app writes what it was told: no change");
    CHECK(mt_api_channel_position(a, 77) == LZ_POS_EXACT, "...more than exact there is not");
    CHECK(mt_api_channel_position(0, 0) == MT_POS_KEEP && mt_api_channel_position(0, 13) == 13, "...the same on LongFast");
    CHECK(mt_api_channel_position(0x77, 13) == MT_POS_UNKNOWN, "a channel it was never told of");
    lz_pos_share_set(a, 32);
    mt_api_channels_changed();
    app_sees(&me);
    lz_pos_share_set(a, 0);
    CHECK(mt_api_channels_changed(), "turned off on the device: the app reads the channels again");
    CHECK(mt_api_channel_position(a, 32) == MT_POS_KEEP && !lz_pos_share(a), "an app with an old copy writes it back: it stays off");
    app_sees(&me);
    mt_api_channel_written(1, a, 32, true);
    CHECK(mt_api_channels_wrong(), "it believes a precision that is not in force: it has to read them again");
    mt_api_channel_written(1, a, 0, true);
    CHECK(!mt_api_channels_wrong(), "...otherwise not");

    /* all or none */
    lz_pos_undo_t before;
    lz_pos_t at;
    lz_pos_share_set(b, 14);
    lz_pos_keep(&before);
    lz_pos_share_set(a, 32); lz_pos_share_set(b, 16); lz_pos_fix(LAT + 5000000, LON, false, 0);
    lz_pos_undo(&before);
    CHECK(!lz_pos_share(a) && lz_pos_share(b) == 14 && lz_pos_get(&at) && at.src == LZ_POS_GPS, "back to how it was: channels and place");
    lz_pos_load(false);
    CHECK(!lz_pos_share(a) && lz_pos_share(b) == 14 && lz_pos_get(&at) && at.src != LZ_POS_TYPED, "...on the card, too");

    lz_pos_type("1, 2");
    lz_pos_share_set(b, 32);
    lz_mt_packet_t p = position(b, false);
    CHECK(lz_backend_send(&p) && !leaks(&sim_sent_pos) && mt_position_decode(sim_sent_pos.payload, sim_sent_pos.plen, &m) && m.latitude_i == 10000000, "a place is typed in, and the phone sends where it is: the typed one goes out");
}

/* ---- the card ---- */

static void test_card(void)
{
    fresh();
    uint32_t a = channel("Family");
    lz_pos_share_set(a, 13);
    lz_pos_type("47.3769123, 8.5417456");
    lz_svc_flush();
    cf_set("mt_pos.cfg", 0, 0);
    lz_svc_init(DIR_, false);
    sim_pos_sends = 0;
    pass(60000);
    CHECK((lz_store_held() & LZ_FILE_POSITION) && !lz_pos_ready() && !lz_pos_share(a) && !lz_pos_shared(), "the file cannot be read: nothing is shared");
    lz_pos_from_gps(LAT, LON, true, 409, 9);
    pass(3600000u);
    CHECK(sim_pos_sends == 0 && lz_pos_asked(5, 1, a, 3) == -1 && lz_pos_share_set(a, 13) == LZ_POS_HELD && !lz_pos_share(a), "...whoever asks, and it cannot be turned on");
    cf_clear();
    pass(660000);
    lz_pos_t p;
    CHECK(!lz_store_held() && lz_pos_share(a) == 13 && lz_pos_get(&p) && p.src == LZ_POS_TYPED, "the card works again: as it was before");

    lz_svc_flush();
    FILE *f = fopen(FILE_, "wb"); fputs("1|3|473769123|85417456|-|0|0|0:32|#12345678\n", f); fclose(f);
    remove(FILE_ ".old"); remove(FILE_ ".bak"); remove(FILE_ ".tmp");
    lz_svc_init(DIR_, false);
    CHECK(!lz_pos_shared() && !lz_pos_get(&p), "a damaged file shares nothing");

    fresh();
    a = channel("Family");
    lz_pos_share_set(a, 13);
    cf_full = true;
    CHECK(lz_pos_share_set(a, 32) == LZ_POS_CARD && lz_pos_share(a) == 13 && lz_pos_share_set(0, 13) == LZ_POS_CARD && !lz_pos_share(0), "not saved: nothing is turned on, or up");
    CHECK(lz_pos_share_set(a, 0) == LZ_POS_CARD_LATER && !lz_pos_share(a), "...but turning it off works at once");
    cf_full = false;
    pass(70000);
    restart();
    CHECK(!lz_pos_share(a), "...and is saved as soon as the card takes it");

    /* the power fails, or the card does, at every step of each change */
    int steps = 0;
    bool ok = true;
    for(int what = 0; what < 4; what++) for(int k = 1; k < 100; k++) {
        fresh();
        a = channel("Family");
        lz_pos_share_set(a, 13);
        cf_plan(what & 1 ? CF_WRITE : CF_PULL, k);
        lz_pos_result_t r = lz_pos_share_set(a, what & 2 ? 0 : 16);
        if(!cf_plan_hit()) break;
        steps++;
        int now = lz_pos_share(a);
        if(what & 1) cf_clear(); else cf_insert();
        ok = ok && (what & 2 ? now == 0 : now == (r == LZ_POS_OK ? 16 : 13));
        lz_svc_init(DIR_, false);
        int then = lz_pos_share(a);
        ok = ok && (then == 13 || then == (what & 2 ? 0 : 16)) && (r != LZ_POS_OK || then == (what & 2 ? 0 : 16)) && !lz_pos_share(0);
    }
    cf_clear();
    printf("      %d steps\n", steps);
    CHECK(steps > 20 && ok, "power or card fails at any step: the old setting or the new one, never another");
    ok = true;
    for(int c = 1; c < 80; c++) {
        fresh();
        a = channel("Family");
        lz_pos_share_set(a, 13);
        lz_store_test_cut = c;
        lz_pos_share_set(a, 0);
        lz_store_test_cut = 0;
        lz_svc_init(DIR_, false);
        ok = ok && (lz_pos_share(a) == 13 || !lz_pos_share(a)) && lz_pos_ready();
    }
    CHECK(ok, "power fails in the middle of the line: the same");

    char all[4096] = "";
    fresh();
    lz_svc_flush();
    f = fopen(FILE_, "rb");
    CHECK(!f, "who never uses it has no such file");
    if(f) fclose(f);
    (void)all;
    lz_svc_init(NULL, false);
    CHECK(lz_pos_share_set(0, 13) == LZ_POS_HELD && !lz_pos_shared(), "without a card nothing can be turned on");
}

/* ---- GPS ---- */

static char g_said[400];
static const char *said(const char *body)               /* adds $, checksum and line end */
{
    uint8_t sum = 0;
    for(const char *c = body; *c; c++) sum ^= (uint8_t)*c;
    snprintf(g_said, sizeof g_said, "$%s*%02X\r\n", body, sum);
    return g_said;
}
static int feed(nmea_t *n, const char *s) { int news = 0; for(; *s; s++) news += nmea_byte(n, (uint8_t)*s); return news; }

static void test_nmea(void)
{
    nmea_t n;
    nmea_init(&n);
    int k = feed(&n, "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*47\r\n");       /* the example in every manual */
    CHECK(k == 1 && n.now.fix && n.now.lat_i == 481173000 && n.now.lon_i == 115166667 && n.now.alt_m == 545 && n.now.sats == 8, "GGA");
    k = feed(&n, said("GNGGA,092725.00,3351.40800,S,15112.91800,W,2,12,0.6,-3.6,M,20.1,M,,0000"));
    CHECK(k == 1 && n.now.lat_i == -338568000 && n.now.lon_i == -1512153000 && n.now.alt_m == -4 && n.now.sats == 12, "...south, west, below the sea");
    k = feed(&n, said("GNRMC,092725.00,A,4807.038,N,01131.000,E,0.0,,230394,,,A"));
    CHECK(k == 0 && n.now.lat_i == -338568000, "RMC says nothing new next to GGA");
    k = feed(&n, said("GNGGA,092726.00,,,,,0,00,99.99,,,,,,"));
    CHECK(k == 1 && !n.now.fix && !n.now.lat_i, "no fix");
    nmea_fix_t was = n.now;
    k = feed(&n, "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*48\r\n") + feed(&n, "$GPGGA,123519,4807.038,N,01131.000,E,1\r\n") +
        feed(&n, "$GPGGA,123519,4807.038,N,$\xB5\x62\x01\x07$$$") + feed(&n, "\r\n*47\r\n") +
        feed(&n, "$AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA*00\r\n");
    CHECK(k == 0 && !memcmp(&was, &n.now, sizeof was), "wrong checksum, cut off, binary, too long: ignored");
    k = feed(&n, "$GPGG") + feed(&n, "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*47\r\n");
    CHECK(k == 1 && n.now.fix, "a new sentence starts in the middle of another");
    static const char *const BAD[] = { "GPGGA,1,4860.0,N,01131.0,E,1,08,0.9,5,M,4,M,,", "GPGGA,1,9900.1,N,01131.0,E,1,08,0.9,5,M,4,M,,", "GPGGA,1,4807.0,X,01131.0,E,1,08,0.9,5,M,4,M,,",
                                       "GPGGA,1,4807.0,N,01131.0,E,6,08,0.9,5,M,4,M,,", "GPGGA,1,4807.0,N,01131.0,E,8,08,0.9,5,M,4,M,,", "GPGGA,1,0000.0,N,00000.0,E,1,08,0.9,5,M,4,M,,", "GPGGA,1,48a7.0,N,01131.0,E,1", "GPGGA" };
    bool none = true;
    for(unsigned i = 0; i < sizeof BAD / sizeof BAD[0]; i++) { feed(&n, said(BAD[i])); none = none && (!n.now.fix || i == 7); }
    CHECK(none, "impossible, estimated and made up places are not taken");
    nmea_init(&n);
    k = feed(&n, said("GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W"));
    CHECK(k == 1 && n.now.fix && n.now.lat_i == 481173000 && !n.now.has_alt, "RMC alone is enough");
    k = feed(&n, said("GPRMC,123519,V,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W"));
    CHECK(k == 1 && !n.now.fix, "...unless it says the place is not valid");
    uint32_t seed = 7;
    for(int i = 0; i < 300000; i++) { seed = seed * 1664525u + 1013904223u; nmea_byte(&n, i % 60 == 0 ? '$' : (uint8_t)(seed >> 24)); }
    CHECK(n.good < 20, "noise does no harm");
}

static void gps_run(uint32_t ms, const char *line)
{
    for(uint32_t t = 0; t < ms; t += 200) { if(t % 1000 == 0 && line) sim_gps_say(line); sim_skip_ms(200); lz_gps_poll(); }
}
static const char *row(void) { static char b[40]; return lz_gps_text(b, sizeof b); }

static void test_gps(void)
{
    fresh();
    char fix[200], no[200];
    snprintf(fix, sizeof fix, "%s", said("GNGGA,092725.00,4722.61474,N,00832.50474,E,1,12,0.6,409.0,M,47,M,,0000"));
    snprintf(no, sizeof no, "%s", said("GNGGA,092726.00,,,,,0,00,99.99,,,,,,"));
    int opens = sim_gps_opens;
    gps_run(5000, fix);
    CHECK(sim_gps_opens == opens && !strcmp(row(), "Off"), "switched off: the port is not touched");
    sim_gps_speaks = 9600;
    lz_gps_set(true);
    CHECK(sim_gps_baud() == 38400 && !strcmp(row(), "Looking for a GPS"), "switched on: it looks for one");
    gps_run(6000, no);
    CHECK(sim_gps_baud() == 9600 && !strcmp(row(), "Searching") && !sim_gps_written_n, "found at another speed, without a command to it");
    gps_run(3000, fix);
    lz_pos_t p;
    CHECK(!strcmp(row(), "12 satellites") && lz_pos_get(&p) && p.src == LZ_POS_GPS && p.sats == 12 && p.alt_m == 409 &&
          abs(p.lat_i - LAT) < 3 && abs(p.lon_i - LON) < 3, "12 satellites, and we know where we are");
    gps_run(2000, no);
    CHECK(!strcmp(row(), "Searching") && lz_pos_get(&p), "in a tunnel: the last place stays");
    gps_run(14000, NULL);
    CHECK(lz_gps_state() == LZ_GPS_LOOKING, "unplugged: it looks again");
    gps_run(30000, NULL);
    CHECK(!strcmp(row(), "No GPS found") && !sim_gps_baud(), "nothing there: it says so, and closes the port");
    CHECK(sim_gps_written_n > 40 && !memcmp(sim_gps_written, "$PCAS03,1,0,0,0,1,0,0,0,0,0,,,0,0*02\r\n\xB5\x62\x06\x01\x03\x00\xF0\x00\x01\xFB\x10", 49), "...after it asked the silent ones to speak");
    opens = sim_gps_opens;
    gps_run(500000, NULL);
    bool quiet = sim_gps_opens == opens;
    gps_run(110000, NULL);
    CHECK(quiet && sim_gps_opens > opens, "...and looks again after 10 minutes");
    lz_gps_set(false);
    CHECK(!sim_gps_baud() && !strcmp(row(), "Off") && !lz_pos_get(&p), "switched off: port closed, position gone");
}

int mt_position_selftest(void)
{
    s_fails = 0;
    test_numbers();
    test_sharing();
    test_left();
    test_timer();
    test_sources();
    test_app();
    test_card();
    test_nmea();
    test_gps();
    lz_gps_set(false);
    lz_svc_init(NULL, false);
    sim_reset_dir(DIR_);
    sim_set_auto_traffic(true);
    return s_fails;
}
