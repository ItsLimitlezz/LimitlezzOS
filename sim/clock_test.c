/**
 * Clock tests (part of `--selftest`): the time kept in flash and over a restart, and
 * what it does to chats, node ages and the packets we send. "T" is the real time of
 * the test.
 */
#include "services/mesh.h"
#include "services/timekeep.h"
#include "sim_fs.h"
#include <stdio.h>
#include <string.h>

#define T      1790000000u            /* Sep 21 2026 14:13:20 UTC, a Monday */
#define BUILD  (T - 40u * 86400u)
#define DIR    "lzdata_clocktest"

/* the simulator's "flash" */
static uint64_t g_flash;
static int g_writes;
bool lz_clock_flash_load(uint64_t *v) { *v = g_flash; return g_flash != 0; }
void lz_clock_flash_save(uint64_t v) { g_flash = v; g_writes++; }

/* its RTC memory, and its counter: 2 % fast, starts again with the power */
static lz_clock_kept_t g_mem;
static int64_t g_power_ms;
extern uint32_t lz_tick_ms(void);
static int64_t real_ms(void) { return lz_tick_ms() + lz_tk_test_skip_ms; }
lz_clock_kept_t *lz_clock_kept(void) { return &g_mem; }
uint64_t lz_clock_rtc(void) { return (uint64_t)(real_ms() - g_power_ms) * 136 * 102 / 100; }
uint64_t lz_clock_rtc_ms(uint64_t ticks) { return ticks / 136; }

static int g_fails;
static void check(bool ok, const char *what)
{
    printf("%s: clock: %s\n", ok ? "ok  " : "FAIL", what);
    if(!ok) g_fails++;
}
static bool near_s(uint32_t a, uint32_t b, uint32_t within) { return a - b + within <= 2 * within; }
static void pass(uint32_t s) { lz_tk_test_skip_ms += s * 1000LL; }
static void run(uint32_t s) { while(s) { uint32_t n = s > 60 ? 60 : s; pass(n); lz_tk_poll(); s -= n; } }
static void start(const lz_clock_kept_t *mem, uint32_t ms)      /* what RTC memory holds; how long it takes */
{
    lz_tk_test_restart(BUILD);
    g_mem = *mem;
    lz_tk_test_skip_ms += ms;
    lz_svc_init(DIR, false);
}
static void power_cycle(void)
{
    lz_clock_kept_t noise;
    for(size_t i = 0; i < sizeof noise; i++) ((uint8_t *)&noise)[i] = (uint8_t)(i * i * 37 + 91);
    g_power_ms = real_ms();
    start(&noise, 0);
}
static void restart(uint32_t ms) { lz_clock_kept_t was = g_mem; start(&was, ms); }
static bool shows(const char *time, const char *date)
{
    char t[16], d[40];
    lz_fmt_now(t, sizeof t); lz_fmt_date(d, sizeof d);
    return strcmp(t, time) == 0 && strcmp(d, date) == 0;
}
static bool unset(void) { return shows("--:--", "Time not set"); }

static void saved_time(void)
{
    g_flash = 0; g_writes = 0;
    power_cycle();
    check(unset() && !lz_svc_time_synced(), "nothing saved: not set");
    check(near_s(lz_tk_now(), BUILD, 2), "nothing saved: messages are stamped from the build date on");
    check(lz_svc_epoch() < BUILD, "nothing saved: packets carry a time that no node takes for real");
    run(3600);
    check(g_writes == 1, "never set: saved at the start only");

    g_writes = 0;
    lz_svc_set_time(T);
    check(g_writes == 1, "saved when it is set");
    run(3600);
    check(g_writes == 5, "saved four times an hour");
    run(800);                                          /* not saved any more */
    uint32_t last = lz_svc_epoch();

    /* off for a day, no Wi-Fi */
    power_cycle();
    check(unset() && !lz_svc_time_synced(), "after a restart: not set");
    check(lz_svc_epoch() > last && lz_svc_epoch() <= last + 901, "after a restart: packets do not go back in time");
    check(lz_tk_floor() <= last && lz_tk_floor() >= last - 900, "after a restart: the earliest possible time has no margin in it");
    for(int i = 0; i < 5; i++) {
        run(7000);
        last = lz_svc_epoch();
        power_cycle();
        if(!(lz_svc_epoch() > last)) { last = 0; break; }
    }
    check(last != 0, "five starts without a time source: never back in time");
    check(lz_tk_floor() <= T + 3600 + 800 + 5 * 7000, "... and the earliest possible time stays true");

    /* started again at once: a little ahead, and the real time arrives */
    lz_svc_set_time(T);
    last = lz_svc_epoch();
    power_cycle();
    lz_svc_set_time(T + 5);
    uint32_t a = lz_svc_epoch(), b = lz_svc_epoch();
    check(a > last && b > a && b < T + 1000, "real time slightly behind: packets still count up");
    check(near_s(lz_tk_now(), T + 5, 2), "... while the screen shows the real time");
    run(1000);
    check(near_s(lz_svc_epoch(), T + 1005, 2), "... until it has caught up");

    /* damaged */
    uint64_t good = g_flash;
    int bad = 0;
    for(int i = 0; i < 64; i++) {
        g_flash = good ^ (1ull << i);
        lz_tk_test_restart(BUILD);
        lz_tk_start(0);
        if(lz_svc_epoch() > BUILD) bad++;
    }
    check(bad == 0, "damaged saved time: one wrong bit is noticed");
    g_flash = ~0ull;
    power_cycle();
    check(unset() && lz_svc_epoch() < BUILD, "damaged saved time: like a first start");
    check(g_flash != ~0ull, "... and it is replaced");
}

/* gives out a time for a packet; false = a peer would ignore it */
static uint32_t g_sent;
static bool packet(void) { uint32_t was = g_sent; g_sent = lz_svc_epoch(); return g_sent > was; }

/* switched on and off again and again, and nobody tells the time */
static void starts(void)
{
    lz_svc_set_time(T);
    g_sent = lz_svc_epoch();
    g_writes = 0;
    bool ok = true;
    for(int i = 0; i < 5; i++) {                       /* three minutes each */
        power_cycle();
        for(int k = 0; k < 12; k++) { ok &= packet(); pass(15); lz_tk_poll(); }
    }
    check(ok, "five times on and off in 15 minutes: every start begins after all packets of the one before");
    check(g_writes == 5, "... it is saved once each");
    check(g_sent < T + 900 + 5 * 60, "... and packets are minutes further ahead than after one start, not hours");
    g_writes = 0;
    for(int i = 0; i < 3; i++) { restart(2000); ok &= packet(); }
    check(ok && g_writes == 0, "... restarts in between save nothing");
    lz_svc_set_time(T + 910);
    check(near_s(lz_tk_now(), T + 910, 2), "... then the real time comes, and the screen shows it");
    for(int i = 0; i < 10; i++) { ok &= packet(); pass(60); lz_tk_poll(); }
    check(ok && near_s(lz_svc_epoch(), T + 1510, 2), "... packets still never go back, and follow it once it has caught up");

    power_cycle();
    g_writes = 0;
    for(int i = 0; i < 200; i++) ok &= packet();
    power_cycle();
    check(ok && packet() && g_writes <= 5, "200 packets in one start: the next one still begins after them");
    g_flash = 0;
    power_cycle();
    g_sent = lz_svc_epoch();
    for(int i = 0; i < 5; i++) { pass(20); power_cycle(); ok &= packet(); }
    check(ok && g_sent < BUILD, "the same if it never knew the time");

    /* no time for years */
    lz_svc_set_time(T);
    uint32_t floor = lz_tk_floor();
    g_sent = lz_svc_epoch();
    for(int i = 0; i < 3000; i++) { lz_tk_test_restart(BUILD); lz_tk_start(0); ok &= packet(); if(i == 999) floor = lz_tk_floor() - floor; }
    check(ok && floor < 5, "3000 starts: packets never go back; after 1000 the earliest possible time is still right");

    /* restarted by an update: the entry of the version before has no count */
    power_cycle();
    run(500);
    lz_tk_save();
    uint32_t was = g_mem.trust, h = 2166136261u ^ sizeof g_mem;
    g_mem.hold = 0;
    g_mem.upto = 1;
    for(size_t i = 0; i < offsetof(lz_clock_kept_t, check); i++) h = (h ^ ((uint8_t *)&g_mem)[i]) * 16777619u;
    g_mem.check = h;
    restart(2000);
    check(lz_svc_epoch() > was && lz_svc_epoch() < was + 10, "restart by an update: packets count on");
}

/* everything in any order: no packet is ever older than one before */
static void any_order(void)
{
    int64_t t0 = real_ms();
    uint32_t rnd = 1, n = 0, bad = 0, before = 0;
    lz_tk_set(T, LZ_TIME_WIFI);
    g_sent = 0;
    for(int i = 0; i < 20000; i++) {
        rnd = rnd * 1103515245u + 12345u;
        uint32_t r = rnd >> 16 & 0x7FFF, k = r >> 3;
        lz_clock_kept_t mem = g_mem;
        switch(r % 8) {
        case 0:                                        /* off, for up to 4 hours or a moment */
            pass(k % 4 ? k % 5 : k * 4);
            lz_tk_test_restart(BUILD);
            g_power_ms = real_ms();
            pass(1);
            lz_tk_start(0);
            before = 0;
            break;
        case 1:
            lz_tk_test_restart(BUILD);
            g_mem = mem;
            pass(1 + k % 100);
            lz_tk_start(0);
            lz_tk_poll();                              /* as the main loop: a save may be due */
            before = 0;
            break;
        case 2: if(k % 16 == 0) lz_tk_set(T + (uint32_t)((real_ms() - t0) / 1000), LZ_TIME_WIFI); break;
        case 3: run(k % 2000); break;
        default: {
            uint32_t e = lz_tk_epoch();
            if(e < g_sent || (e == g_sent && !before)) bad++;      /* the same second twice: only without a start in between */
            before = g_sent = e;
            n++;
        } }
    }
    check(n > 9000 && bad == 0, "on, off, restarts, packets and Wi-Fi in any order: packets never go back");
}

static void zones(void)
{
    lz_svc_set_clock24(true);
    lz_svc_set_tz_zone(-300, LZ_DST_US, "EST", "EDT");
    lz_svc_set_time(T);
    check(shows("10:13", "Monday, Sep 21") && lz_svc_tz() == -240, "Eastern in September: daylight time");
    pass(60u * 86400u);
    check(shows("09:13", "Friday, Nov 20") && lz_svc_tz() == -300, "60 days on: standard time");
    lz_svc_set_tz_zone(60, LZ_DST_EU, "CET", "CEST");
    check(shows("15:13", "Friday, Nov 20"), "Central Europe in winter");
    uint32_t e = lz_svc_epoch();
    power_cycle();
    lz_svc_set_clock(2026, 7, 1, 0, 30);
    check(shows("00:30", "Wednesday, Jul  1") && near_s(lz_svc_epoch(), 1782858600u, 2), "set by hand: local daylight time becomes UTC");
    check(e > lz_svc_epoch(), "set by hand: may also go back");
    lz_svc_set_tz_zone(0, LZ_DST_NONE, "UTC", "UTC");
}

static lz_thread_rt *chat(uint32_t num) { return lz_svc_thread_for_node(lz_svc_node_by_num(num)); }

static void chats(void)
{
    char ago[16];
    uint32_t me = lz_svc_identity()->num;
    sim_reset_dir(DIR);
    g_flash = 0;
    power_cycle();
    lz_svc_set_time(T);
    lz_core_on_text(0x51, me, "before", 0, 1.0f);
    lz_svc_flush();
    pass(60);

    power_cycle();
    check(strcmp(lz_fmt_ago(chat(0x51)->last_ts, ago, sizeof ago), "-") == 0, "not set: no age for an old chat");
    lz_core_on_text(0x52, me, "after", 0, 1.0f);
    check(chat(0x52)->last_ts > chat(0x51)->last_ts, "not set: a new message sorts above the old chat");
    check(strcmp(lz_fmt_ago(chat(0x52)->last_ts, ago, sizeof ago), "now") == 0, "not set: its own age is known");

    pass(300);
    lz_svc_set_time(T + 3 * 86400);                    /* it was off for three days */
    check(strcmp(lz_fmt_ago(chat(0x52)->last_ts, ago, sizeof ago), "5m") == 0, "set later: the new message is five minutes old");
    check(strcmp(lz_fmt_ago(lz_svc_node_by_num(0x52)->last_heard, ago, sizeof ago), "5m") == 0, "set later: so is its node");
    check(strcmp(lz_fmt_ago(chat(0x51)->last_ts, ago, sizeof ago), "2d") == 0 ||
          strcmp(lz_fmt_ago(chat(0x51)->last_ts, ago, sizeof ago), "3d") == 0, "set later: the old chat is days old");

    /* saved time lost, but the chats still know better than the build date */
    lz_svc_flush();
    g_flash = 0;
    power_cycle();
    lz_core_on_text(0x51, me, "again", 0, 1.0f);
    check(chat(0x51)->last_ts > chat(0x52)->last_ts, "no saved time: the newest chat is the start");

    /* the card gave them only later, and at the next start not again */
    sim_reset_dir(DIR);
    g_flash = 0;
    power_cycle();
    lz_tk_newest(T);
    uint32_t was = lz_tk_now();
    restart(2000);
    check(unset() && was > T && lz_tk_now() >= was, "no saved time: a chat that was read later is the start too, also after a restart");
}

/* a MeshCore advert / a Meshtastic position from node n that says it is `t` */
static void advert(uint8_t n, uint32_t t) { uint8_t key[32] = { n, 1, 2, 3 }; lz_core_on_mesh_time(LZ_NET_MC, key, t); }
static void position(uint32_t n, uint32_t t) { lz_core_on_position(n, 1, 1, false, 0, t, 0, 1.0f); }
static bool mesh(uint32_t t) { return lz_svc_time_source() == LZ_TIME_MESH && near_s(lz_tk_now(), t, 2); }
static void saved_restart(void) { lz_svc_set_time(T); power_cycle(); }      /* real time from here on: T + D */
#define D (2u * 86400u)

static void mesh_time(void)
{
    uint32_t me = lz_svc_identity()->num;
    lz_svc_set_clock24(true);

    saved_restart();
    uint32_t sent = lz_svc_epoch();
    uint64_t flash = g_flash;
    position(0x61, T + D);
    check(unset(), "mesh: one node is not enough");
    for(int i = 1; i < 6; i++) { pass(60); position(0x61, T + D + i * 60); }
    check(unset(), "mesh: one node that keeps saying it is still one");
    position(me, T + D + 300);
    check(unset(), "mesh: our own packets do not count");
    advert(0xA1, T + D + 300 - 90);
    check(mesh(T + D + 300), "mesh: two nodes within two minutes set it, to the later one");
    check(shows("14:18", "Wednesday, Sep 23"), "mesh: the screen shows it");
    check(!lz_svc_time_synced(), "mesh: Wi-Fi still gets the time");
    check(lz_svc_epoch() >= sent && lz_svc_epoch() < sent + 310, "mesh: packets do not carry it");
    check(g_flash == flash, "mesh: flash does not keep it");
    run(1000);
    check((uint32_t)g_flash < T + D, "mesh: ... later neither");
    lz_svc_set_time(T + D + 1500);
    check(lz_svc_time_source() == LZ_TIME_WIFI && near_s(lz_svc_epoch(), T + D + 1500, 2), "Wi-Fi replaces the mesh time");
    advert(0xA2, T + 9 * D); advert(0xA3, T + 9 * D); advert(0xA4, T + 9 * D);
    check(near_s(lz_tk_now(), T + D + 1500, 2), "mesh: cannot change what Wi-Fi has set");
    power_cycle();
    lz_svc_set_clock(2026, 9, 25, 12, 0);
    advert(0xA2, T + 9 * D); advert(0xA3, T + 9 * D);
    check(shows("12:00", "Friday, Sep 25") && lz_svc_time_source() == LZ_TIME_MANUAL, "mesh: cannot change what the user has set");

    saved_restart();
    advert(0xA1, T + D); position(0x61, T + D + 200);
    check(unset(), "mesh: two nodes that disagree set nothing");
    advert(0xA2, T + D + 10);
    check(mesh(T + D + 10), "mesh: a third one decides");

    /* liars first; the honest ones are more in the end */
    saved_restart();
    advert(0xB1, T + 20 * D); advert(0xB2, T + 20 * D);
    check(mesh(T + 20 * D), "mesh: two liars that agree are believed");
    advert(0xA1, T + D); advert(0xA2, T + D);
    check(mesh(T + 20 * D), "mesh: ... as long as they are not outnumbered");
    advert(0xA3, T + D);
    check(mesh(T + D), "mesh: ... then the majority counts");

    saved_restart();
    advert(0xB1, T - 3600); advert(0xB2, T - 3600);
    check(unset(), "mesh: not before the saved time");
    advert(0xB1, T + 367u * 86400u); advert(0xB2, T + 367u * 86400u);
    check(unset(), "mesh: not more than a year after it");
    advert(0xB1, 0xFFFFFFFFu); advert(0xB2, 0xFFFFFFFFu); advert(0xB1, 0); advert(0xB2, 0);
    check(unset(), "mesh: nonsense is ignored");
    g_flash = 0; power_cycle();
    advert(0xB1, 1715770351u); advert(0xB2, 1715770351u);       /* what MeshCore starts with, May 2024 */
    advert(0xB3, lz_svc_epoch()); advert(0xB4, lz_svc_epoch()); /* and LimitlezzOS */
    check(unset(), "mesh: nodes that do not know the time do not count");
    lz_core_on_mesh_time(LZ_NET_MT, (const uint8_t[8]){ 1 }, T); lz_core_on_mesh_time(LZ_NET_MC, (const uint8_t[8]){ 2 }, T);
    check(mesh(T), "mesh: works without a saved time, from the build date on");

    /* packets recorded earlier and sent again */
    saved_restart();
    position(0x61, T + D);
    pass(3600);
    for(int i = 0; i < 3; i++) position(0x61, T + D);
    check(unset(), "mesh: a repeated packet does not count again");
    saved_restart();
    pass(3600);
    position(0x61, T + D);
    advert(0xA2, T + D + 3600);
    check(unset(), "mesh: an hour-old packet does not agree with a fresh one");
    position(0x61, T + D + 3600);
    check(mesh(T + D + 3600), "mesh: ... but the same node counts with a new packet");
    saved_restart();
    pass(3600);
    position(0x61, T + D); advert(0xA1, T + D);
    check(mesh(T + D), "mesh: known gap: two packets recorded together put the clock behind");

    /* many made-up nodes do not lock the honest ones out */
    saved_restart();
    for(int i = 0; i < 30; i++) { pass(1); advert((uint8_t)i, T + D + i * 5000); }
    check(unset(), "mesh: thirty nodes that disagree set nothing");
    advert(0xA1, T + D); advert(0xA2, T + D);
    check(mesh(T + D), "mesh: ... and two that agree still do");

    /* what came in under a false mesh time moves back when the real one arrives */
    sim_reset_dir(DIR); g_flash = 0; power_cycle();
    saved_restart();
    lz_core_on_text(0x71, me, "one", 0, 1.0f);
    advert(0xB1, T + 100 * D); advert(0xB2, T + 100 * D);
    lz_core_on_text(0x72, me, "two", 0, 1.0f);
    pass(120);
    lz_svc_set_time(T + D);
    char ago[16];
    check(strcmp(lz_fmt_ago(chat(0x72)->last_ts, ago, sizeof ago), "2m") == 0 && chat(0x72)->last_ts <= T + D,
          "false mesh time: a message gets its real age back with Wi-Fi");
    lz_core_on_text(0x71, me, "three", 0, 1.0f);
    check(chat(0x71)->last_ts > chat(0x72)->last_ts, "false mesh time: new messages sort on top again");
    lz_svc_flush();
    power_cycle();
    check(chat(0x72)->unread == 1 && chat(0x72)->last_ts <= T + D, "false mesh time: gone after a restart too");
}

/* the shown clock before the real one, in ms: waits until its next second begins */
static int64_t lead_ms(void)
{
    uint32_t s = lz_tk_now();
    while(lz_tk_now() == s) lz_tk_test_skip_ms++;
    return (s + 1) * 1000LL - real_ms();
}
static bool same_lead(int64_t lead) { int64_t d = lead_ms() - lead; return d > -1000 && d < 1000; }

static void restarts(void)
{
    uint32_t me = lz_svc_identity()->num;
    char ago[16];
    lz_svc_set_clock24(true);
    sim_reset_dir(DIR); g_flash = 0; power_cycle();
    restart(2000);
    check(unset() && !lz_svc_time_kept() && lz_svc_time_wants_ntp(), "restart: a time that is not set stays not set");

    lz_svc_set_time(T);
    check(!lz_svc_time_wants_ntp(), "restart: before it, Wi-Fi is not asked again");
    run(3600);                                         /* an hour after the last set */
    lz_core_on_text(0x81, me, "before", 0, 1.0f);
    lz_svc_flush();
    int64_t lead = lead_ms();
    pass(9);                                           /* since the last entry */
    restart(2600);
    check(shows("15:13", "Monday, Sep 21") && lz_svc_time_kept(), "restart: the time is there again");
    check(lz_svc_time_source() == LZ_TIME_WIFI && lz_svc_time_synced(), "restart: ... with its source");
    check(same_lead(lead), "restart: ... right to a second");
    lz_core_on_text(0x82, me, "after", 0, 1.0f);
    check(chat(0x82)->last_ts > chat(0x81)->last_ts && strcmp(lz_fmt_ago(chat(0x81)->last_ts, ago, sizeof ago), "now") == 0,
          "restart: messages from before are older, and their age is known");
    bool back = false;
    for(int i = 0; i < 3; i++) {
        lz_tk_test_skip_ms += 700;                     /* in the middle of a second */
        uint32_t sent = lz_svc_epoch(), shown = lz_tk_now();
        restart(1000 + i * 1000);
        if(lz_svc_epoch() < sent || lz_tk_now() < shown) back = true;
    }
    check(same_lead(lead) && !back && lz_svc_time_synced(), "three restarts in a row: still right to a second, never back in time");
    check(lz_svc_time_wants_ntp(), "restart: Wi-Fi is asked again");
    lz_svc_set_time(lz_tk_now());
    check(!lz_svc_time_kept() && !lz_svc_time_wants_ntp(), "restart: ... until it has answered");

    g_writes = 0;
    for(int i = 0; i < 12; i++) { run(298); restart(2000); }
    check(g_writes == 3 || g_writes == 4, "a restart every five minutes: saved in flash as often as without");

    /* not over a loss of power */
    power_cycle();
    check(unset() && !lz_svc_time_kept(), "power off: not kept");
    pass(3);
    lz_svc_set_time(T);
    g_power_ms = real_ms();
    restart(2000);
    check(unset(), "power off, but the memory is still good: the counter has started again");
    restart(2000);                                     /* now it is past the old entry */
    check(unset(), "... nor does the old entry come back at the next restart");
    uint32_t sent = lz_svc_epoch();
    for(int i = 0; i < 3; i++) restart(2000);
    check(lz_svc_epoch() > sent && lz_svc_epoch() < sent + 10, "restarts without the time: packets count on, nothing is added");

    lz_svc_set_time(T);
    pass(5);
    lz_clock_kept_t good = g_mem;
    int n = (int)(offsetof(lz_clock_kept_t, check) + sizeof good.check) * 8, bad = 0;
    for(int i = 0; i <= n + 2; i++) {
        lz_tk_test_restart(BUILD);
        g_mem = good;
        if(i < n) ((uint8_t *)&g_mem)[i / 8] ^= (uint8_t)(1u << i % 8);
        else if(i < n + 2) memset(&g_mem, i == n ? 0 : 0xFF, sizeof g_mem);
        lz_tk_start(0);
        if(lz_tk_kept() != (i == n + 2)) bad++;        /* the last one is not damaged */
    }
    check(bad == 0, "damaged entry: one wrong bit is noticed");
    lz_svc_set_time_from(T, (lz_time_src_t)(LZ_TIME_MANUAL + 1));
    restart(2000);
    check(unset(), "a source this firmware does not know: not kept");

    saved_restart();                                   /* packets are 15 minutes ahead */
    lz_svc_set_time(T + 5);
    sent = lz_svc_epoch();
    restart(2000);
    lz_svc_set_time(T + 8);
    check(lz_svc_epoch() > sent && near_s(lz_tk_now(), T + 8, 2), "restart while packets wait for the real time: they still count up");

    /* the main loop was stuck, or it was being flashed */
    lz_svc_set_time(T);
    pass(14 * 60);
    restart(2000);
    sent = lz_svc_epoch();
    check(lz_svc_time_kept() && near_s(lz_tk_now(), T + 842, 20) && lz_tk_floor() <= T + 842, "14 minutes since the last entry: kept, a little off");
    lz_svc_set_time(T + 843);
    check(near_s(lz_tk_now(), T + 843, 2) && lz_svc_epoch() > sent, "... when the real time is behind it, packets still count up");
    sent = lz_svc_epoch();
    restart(2000);
    check(lz_svc_epoch() > sent, "... over a restart too");
    pass(16 * 60);
    restart(2000);
    check(unset(), "16 minutes: not kept");

    /* the other sources */
    saved_restart();
    sent = lz_svc_epoch();
    advert(0xA1, T + D); advert(0xA2, T + D);
    restart(2000);
    check(mesh(T + D + 2) && lz_svc_time_kept(), "restart: a time from the mesh is kept");
    check(!lz_svc_time_synced() && lz_svc_time_wants_ntp() && lz_svc_epoch() < sent + 10, "restart: ... and still not trusted, not in packets");
    lz_svc_set_time(T + D + 60);
    restart(2000);
    advert(0xB1, T + 9 * D); advert(0xB2, T + 9 * D); advert(0xB3, T + 9 * D);
    check(lz_svc_time_source() == LZ_TIME_WIFI && near_s(lz_tk_now(), T + D + 62, 2), "restart: the mesh still cannot change what Wi-Fi has set");
    lz_svc_set_clock(2026, 9, 25, 12, 0);
    restart(2000);
    advert(0xB1, T + 10 * D); advert(0xB2, T + 10 * D);
    check(shows("12:00", "Friday, Sep 25") && lz_svc_time_source() == LZ_TIME_MANUAL && !lz_svc_time_wants_ntp(),
          "restart: nor does anything change what the user has set");
}

int clock_selftest(void)
{
    uint64_t flash = g_flash;
    int64_t skip = lz_tk_test_skip_ms;
    bool h24 = lz_svc_clock24();
    g_fails = 0;
    sim_reset_dir(DIR);
    saved_time();
    starts();
    any_order();
    zones();
    chats();
    mesh_time();
    restarts();
    lz_svc_set_clock24(h24);
    g_flash = flash;
    g_power_ms = 0;
    lz_tk_test_skip_ms = skip;
    lz_tk_test_restart(0);
    return g_fails;
}
