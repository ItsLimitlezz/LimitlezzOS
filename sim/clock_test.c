/**
 * Clock tests (part of `--selftest`): the time kept in flash and what it does to
 * chats, node ages and the packets we send. "T" is the real time of the test.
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

static int g_fails;
static void check(bool ok, const char *what)
{
    printf("%s: clock: %s\n", ok ? "ok  " : "FAIL", what);
    if(!ok) g_fails++;
}
static bool near_s(uint32_t a, uint32_t b, uint32_t within) { return a - b + within <= 2 * within; }
static void pass(uint32_t s) { lz_tk_test_skip_s += s; }
static void run(uint32_t s) { while(s) { uint32_t n = s > 60 ? 60 : s; pass(n); lz_tk_poll(); s -= n; } }
static void power_cycle(void) { lz_tk_test_restart(BUILD); lz_svc_init(DIR, false); }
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
    check(g_writes == 0, "never set: nothing is saved");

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
    run(3600);
    check(g_flash == ~0ull, "... and nothing is saved until the time is set");
    lz_svc_set_time(T);
    check(g_flash != ~0ull, "... then it is replaced");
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

int clock_selftest(void)
{
    uint64_t flash = g_flash;
    uint32_t skip = lz_tk_test_skip_s;
    bool h24 = lz_svc_clock24();
    g_fails = 0;
    sim_reset_dir(DIR);
    saved_time();
    zones();
    chats();
    mesh_time();
    lz_svc_set_clock24(h24);
    g_flash = flash;
    lz_tk_test_skip_s = skip;
    lz_tk_test_restart(0);
    return g_fails;
}
