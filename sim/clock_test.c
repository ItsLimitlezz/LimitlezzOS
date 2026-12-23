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
    lz_svc_set_clock24(h24);
    g_flash = flash;
    lz_tk_test_skip_s = skip;
    lz_tk_test_restart(0);
    return g_fails;
}
