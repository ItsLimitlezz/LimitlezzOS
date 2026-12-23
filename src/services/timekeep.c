#include "timekeep.h"
#include "debug_trace.h"
#include <stddef.h>
#include <string.h>

extern uint32_t lz_tick_ms(void);

#define SAVE_EVERY_S  (15u * 60u)     /* in flash */
#define KEEP_EVERY_S  10u             /* in RTC memory */
#define KEPT_MAX_S    (15u * 60u)     /* older than that: a deep sleep, or another firmware ran in between */
#define PACKETS       60u             /* between two saves, while the time is not known */
#define FIRST_EPOCH   1718200980u     /* June 2024: the trusted clock of a device that never knew the time */
#define LAST_EPOCH    4102444800u     /* 2100 */
#define DAY_S         86400u
#define VOTE_AGREE_S  120u            /* two nodes agree: at most this far apart */
#define VOTE_AHEAD_S  (366u * DAY_S)  /* a mesh time is at most this far after the earliest possible time */
#define VOTES         8

/* All bases are "epoch at uptime 0". */
static uint32_t g_shown = FIRST_EPOCH;
static uint32_t g_trust = FIRST_EPOCH;
static uint32_t g_ahead;              /* how far g_trust may be ahead of the real time, see lz_tk_start */
static uint32_t g_hold;               /* last time given out, while packets count and do not follow g_trust: see lz_tk_epoch */
static uint32_t g_upto;               /* the time is not known: packets carry times before this one */
static uint32_t g_at_start, g_saved_max = UINT32_MAX;
static uint32_t g_save_up;            /* uptime of the last save */
static lz_time_src_t g_src;
static bool     g_loaded;
static bool     g_kept;               /* the time came through the last restart */
static uint32_t g_keep_up;            /* uptime of the last entry in RTC memory */
static int64_t  g_ms;                 /* see up_ms() */
static uint32_t g_build;
static struct { bool used; uint8_t net, id[8]; uint32_t said, base, up; } g_vote[VOTES];

#ifdef LZ_TARGET_SIM
int64_t lz_tk_test_skip_ms;
#endif

/* since the start; goes on when the 32 bit of milliseconds are used up (49 days) */
static int64_t up_ms(void)
{
    static uint32_t last;
    uint32_t t = lz_tick_ms();
    g_ms += (int32_t)(t - last);
    last = t;
#ifdef LZ_TARGET_SIM
    return g_ms + lz_tk_test_skip_ms;
#else
    return g_ms;
#endif
}
static uint32_t up_s(void) { return (uint32_t)(up_ms() / 1000); }

/* the day before this file was compiled: it is never later than the real time */
static uint32_t build_date(void)
{
    static const char mon[] = "JanFebMarAprMayJunJulAugSepOctNovDec", d[] = __DATE__;   /* "Dec 22 2026" */
    int m = 0;
    while(m < 11 && (mon[m * 3] != d[0] || mon[m * 3 + 1] != d[1] || mon[m * 3 + 2] != d[2])) m++;
    int day = (d[4] == ' ' ? 0 : d[4] - '0') * 10 + d[5] - '0';
    int y = (d[7] - '0') * 1000 + (d[8] - '0') * 100 + (d[9] - '0') * 10 + d[10] - '0';
    static const int before[12] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };
    int days = (y - 1970) * 365 + (y - 1969) / 4 + before[m] + (m > 1 && y % 4 == 0) + day - 1;   /* until 2099 */
    return (uint32_t)(days - 1) * DAY_S;
}

/* ---- the saved time: 32 bit time, 16 bit "ahead", 16 bit check, in one flash entry ---- */

static uint32_t check16(uint32_t t, uint32_t ahead)
{
    uint32_t h = (t ^ 0x4C5A434Bu) * 2654435761u;
    h = (h ^ h >> 15 ^ ahead) * 2246822519u;
    return h >> 16;
}

static bool load(uint32_t *t, uint32_t *ahead)
{
    uint64_t v = 0;
    if(!lz_clock_flash_load(&v)) return false;
    *t = (uint32_t)v;
    *ahead = (uint32_t)(v >> 32) & 0xFFFF;
    return (uint32_t)(v >> 48) == check16(*t, *ahead) && *t >= FIRST_EPOCH && *t < LAST_EPOCH;
}

/* ---- the kept time: both clocks in RTC memory, for a restart ----
 * The RTC's oscillator is rough, so the clocks are written down every few seconds,
 * and it only measures the time since then. */

static uint32_t kept_check(const lz_clock_kept_t *k)
{
    uint32_t h = 2166136261u ^ sizeof *k;
    for(size_t i = 0; i < offsetof(lz_clock_kept_t, check); i++) h = (h ^ ((const uint8_t *)k)[i]) * 16777619u;
    return h;
}

static void keep(void)
{
    int64_t ms = up_ms();
    uint32_t up = (uint32_t)(ms / 1000);
    lz_clock_kept_t k = { .rtc = lz_clock_rtc(), .shown = g_shown + up, .trust = g_trust + up, .ms = (uint32_t)(ms % 1000),
                          .ahead = g_ahead, .hold = g_hold, .upto = g_upto, .src = g_src, .unsaved = up - g_save_up };
    k.check = kept_check(&k);
    *lz_clock_kept() = k;
    g_keep_up = up;
}

/* everything as it was before the restart; NULL, or why that is not possible */
static const char *restore(void)
{
    const lz_clock_kept_t k = *lz_clock_kept();
    uint64_t rtc = lz_clock_rtc();
    if(k.check != kept_check(&k) || k.src > LZ_TIME_MANUAL) return "no entry";
    if(rtc < k.rtc) return "the RTC started again";
    uint64_t ms = k.ms + lz_clock_rtc_ms(rtc - k.rtc);
    if(ms > KEPT_MAX_S * 1000u) return "too long ago";
    int64_t now = up_ms();
    g_ms += (ms % 1000 + 1000 - (uint64_t)now % 1000) % 1000;   /* a second begins when it did before */
    uint32_t up = up_s(), gone = (uint32_t)(ms / 1000);
    g_shown = k.shown + gone - up;
    g_trust = k.trust + gone - up;
    g_ahead = k.ahead + 1 + gone / 20;                          /* the RTC may be fast */
    g_hold = k.hold;
    g_upto = k.upto;
    g_src = (lz_time_src_t)k.src;
    g_save_up = up - gone - k.unsaved;
    g_saved_max = k.shown + gone;
    g_kept = g_src != LZ_TIME_UNSET;
    lz_dbg_log(LZ_DBG_SYS, NULL, "clock: kept over the restart, %u ms after the last entry", (unsigned)(ms - k.ms));
    return NULL;
}

void lz_tk_save(void)
{
    uint32_t up = up_s(), t = g_trust + up, ahead = g_ahead;
    if(g_hold > t) { ahead += g_hold - t; t = g_hold; }
    if(!lz_tk_trusted()) {            /* packets count on from here, and the next start after them: it adds SAVE_EVERY_S */
        g_hold = t;
        g_upto = t + PACKETS;
        t = g_upto - SAVE_EVERY_S;
        ahead += PACKETS - SAVE_EVERY_S;
    }
    if((g_loaded || lz_tk_trusted()) && t < LAST_EPOCH) {
        if(ahead > 0xFFFF) ahead = 0xFFFF;
        lz_clock_flash_save((uint64_t)check16(t, ahead) << 48 | (uint64_t)ahead << 32 | t);
        g_save_up = up;
    }
    keep();
}

void lz_tk_poll(void)
{
    uint32_t up = up_s();
    /* one that never knew the time is saved at the start, and when packets need it */
    if(up - g_save_up >= SAVE_EVERY_S && (lz_tk_trusted() || g_trust + up > g_build)) lz_tk_save();
    else if(up - g_keep_up >= KEEP_EVERY_S) keep();
}

/* ---- start and set ---- */

void lz_tk_start(uint32_t newest)
{
    if(!g_build) g_build = build_date();
    const char *lost = g_loaded || lz_tk_trusted() ? NULL : restore();
    uint32_t up = up_s(), t, ahead;
    g_loaded = true;
    if(lost) {
        lz_dbg_log(LZ_DBG_SYS, NULL, "clock: not kept, %s", lost);
        if(!load(&t, &ahead)) { t = FIRST_EPOCH; ahead = 0; }
        /* The switch cuts the power without warning, so up to one interval is
         * missing. Add it, and remember that the clock may be ahead by that much. */
        t += SAVE_EVERY_S;
        g_trust = t - up;
        g_ahead = ahead + SAVE_EVERY_S;
        if(t > g_build) g_saved_max = t + SAVE_EVERY_S;
        lz_tk_save();                 /* at once: the next start may come soon, and has to begin later than this one */
    }
    if(g_src == LZ_TIME_UNSET) {
        /* new messages must sort above the old ones, whatever clock those had */
        uint32_t floor = lz_tk_floor(), now = g_trust + up;
        if(now < g_shown + up) now = g_shown + up;
        if(now < floor) now = floor;
        if(newest >= now && newest < floor + VOTE_AHEAD_S) now = newest + 1;
        g_shown = now - up;
        g_at_start = now;
    }
    keep();                           /* in any case: an entry from before must not come back at the next restart */
}

void lz_tk_newest(uint32_t newest)
{
    uint32_t now = g_shown + up_s();
    if(g_src != LZ_TIME_UNSET || newest < now || newest >= lz_tk_floor() + VOTE_AHEAD_S) return;
    g_shown += newest + 1 - now;
    g_at_start += newest + 1 - now;
    keep();
}

void lz_tk_set(uint32_t epoch, lz_time_src_t src)
{
    uint32_t up = up_s(), t = g_trust + up, was = lz_tk_trusted() && t > g_hold ? t : g_hold;
    g_hold = was > epoch && t <= epoch + g_ahead ? was : 0;   /* packets go back only if the clock was wrong */
    g_trust = g_shown = epoch - up;
    g_ahead = 0;
    g_src = src;
    g_kept = false;
    lz_tk_save();
}

/* ---- the mesh ---- */

static int voters(uint32_t latest)    /* nodes whose clock is this one or up to VOTE_AGREE_S behind */
{
    int n = 0;
    for(int i = 0; i < VOTES; i++) n += g_vote[i].used && latest - g_vote[i].base <= VOTE_AGREE_S;
    return n;
}

bool lz_tk_vote(lz_net_t net, const uint8_t id[8], uint32_t epoch)
{
    if(lz_tk_trusted()) return false;
    uint32_t up = up_s(), floor = lz_tk_floor();
    if(epoch < floor || epoch - floor > VOTE_AHEAD_S) return false;

    int s = 0;                        /* this node's entry, or a free one, or the oldest */
    for(int i = 0; i < VOTES; i++) {
        if(g_vote[i].used && g_vote[i].net == net && !memcmp(g_vote[i].id, id, 8)) {
            if(epoch <= g_vote[i].said) return false;       /* the same packet again, or an older one */
            s = i;
            break;
        }
        if(g_vote[s].used && (!g_vote[i].used || up - g_vote[i].up > up - g_vote[s].up)) s = i;
    }
    g_vote[s].used = true;
    g_vote[s].net = (uint8_t)net;
    memcpy(g_vote[s].id, id, 8);
    g_vote[s].said = epoch;
    g_vote[s].base = epoch - up;
    g_vote[s].up = up;

    /* packets only ever arrive late, so the latest of those who agree is nearest */
    int best = 0, most = 0;
    for(int i = 0; i < VOTES; i++) {
        int n = g_vote[i].used ? voters(g_vote[i].base) : 0;
        if(n > most) { most = n; best = i; }
    }
    if(most < 2) return false;
    /* already set by the mesh: only more nodes than those who still agree with it change it */
    if(g_src == LZ_TIME_MESH && most <= voters(g_shown)) return false;
    g_shown = g_vote[best].base;
    g_src = LZ_TIME_MESH;
    g_kept = false;
    keep();
    return true;
}

lz_time_src_t lz_tk_source(void) { return g_src; }
bool lz_tk_kept(void) { return g_kept; }
bool lz_tk_trusted(void) { return g_src >= LZ_TIME_WIFI; }
uint32_t lz_tk_now(void) { return g_shown + up_s(); }
uint32_t lz_tk_start_time(void) { return g_src != LZ_TIME_UNSET ? 0 : g_at_start; }
uint32_t lz_tk_saved_max(void) { return g_saved_max; }

/* Peers ignore a packet that is not newer than the last. So packets only count, a
 * second each, while the trusted clock is behind the last one, and while the time is
 * not known: then a start uses up as many seconds as it sent packets, not as many as
 * it may have lasted, and the clock does not run far ahead when there are many. */
uint32_t lz_tk_epoch(void)
{
    uint32_t t = g_trust + up_s();
    if(lz_tk_trusted() && t > g_hold) { g_hold = 0; return t; }
    if(!lz_tk_trusted() && g_hold + 1 >= g_upto) lz_tk_save();
    g_hold++;
    keep();
    return g_hold;
}

uint32_t lz_tk_floor(void)
{
    uint32_t t = g_trust + up_s() - g_ahead;
    return t > g_build ? t : g_build;
}

#ifdef LZ_TARGET_SIM
void lz_tk_test_restart(uint32_t build)
{
    up_ms();
    g_ms = -lz_tk_test_skip_ms;       /* the uptime starts at zero, as on the device */
    memset(lz_clock_kept(), 0, sizeof(lz_clock_kept_t));
    g_shown = g_trust = FIRST_EPOCH;
    g_ahead = g_hold = g_upto = g_at_start = g_save_up = g_keep_up = 0;
    g_saved_max = UINT32_MAX;
    g_loaded = g_kept = false;
    g_src = LZ_TIME_UNSET;
    memset(g_vote, 0, sizeof g_vote);
    g_build = build;
}
#endif
