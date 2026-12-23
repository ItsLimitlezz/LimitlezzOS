#include "timekeep.h"

extern uint32_t lz_tick_ms(void);

#define SAVE_EVERY_S  (15u * 60u)
#define FIRST_EPOCH   1718200980u     /* June 2024: the trusted clock of a device that never knew the time */
#define LAST_EPOCH    4102444800u     /* 2100 */
#define DAY_S         86400u

/* All bases are "epoch at uptime 0". */
static uint32_t g_shown = FIRST_EPOCH;
static uint32_t g_trust = FIRST_EPOCH;
static uint32_t g_ahead;              /* how far g_trust may be ahead of the real time, see lz_tk_start */
static uint32_t g_hold;               /* a correction backwards by less than g_ahead: last time given out */
static uint32_t g_at_start, g_saved_max = UINT32_MAX;
static uint32_t g_save_up;            /* uptime of the last save */
static bool     g_known;              /* g_trust comes from a real time, of this start or an earlier one */
static bool     g_trusted;            /* ... of this start */
static bool     g_loaded;
static uint32_t g_build;

#ifdef LZ_TARGET_SIM
uint32_t lz_tk_test_skip_s;
#endif

/* seconds since the start; goes on when the 32 bit of milliseconds are used up (49 days) */
static uint32_t up_s(void)
{
    static uint32_t last;
    static int64_t ms;
    uint32_t t = lz_tick_ms();
    ms += (int32_t)(t - last);
    last = t;
    uint32_t s = (uint32_t)(ms / 1000);
#ifdef LZ_TARGET_SIM
    s += lz_tk_test_skip_s;
#endif
    return s;
}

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

void lz_tk_save(void)
{
    uint32_t up = up_s(), t = g_trust + up, ahead = g_ahead;
    if(!g_known || t >= LAST_EPOCH) return;
    if(g_hold > t) { ahead += g_hold - t; t = g_hold; }
    if(ahead > 0xFFFF) ahead = 0xFFFF;
    lz_clock_flash_save((uint64_t)check16(t, ahead) << 48 | (uint64_t)ahead << 32 | t);
    g_save_up = up;
}

void lz_tk_poll(void)
{
    if(g_known && up_s() - g_save_up >= SAVE_EVERY_S) lz_tk_save();
}

/* ---- start and set ---- */

void lz_tk_start(uint32_t newest)
{
    if(!g_build) g_build = build_date();
    uint32_t up = up_s(), t, ahead;
    if(!g_loaded && !g_trusted && load(&t, &ahead)) {
        /* The switch cuts the power without warning, so up to one interval is
         * missing. Add it, and remember that the clock may be ahead by that much. */
        if(ahead + SAVE_EVERY_S <= 0xFFFF) { t += SAVE_EVERY_S; ahead += SAVE_EVERY_S; }
        g_trust = t - up;
        g_ahead = ahead;
        g_saved_max = t;
        g_save_up = up;
        g_known = true;
    }
    g_loaded = true;
    if(g_trusted) return;
    /* new messages must sort above the old ones, whatever clock those had */
    uint32_t floor = lz_tk_floor(), now = g_trust + up;
    if(now < floor) now = floor;
    if(newest >= now && newest < floor + 366 * DAY_S) now = newest + 1;
    g_shown = now - up;
    g_at_start = now;
}

void lz_tk_set(uint32_t epoch)
{
    uint32_t up = up_s(), was = lz_tk_epoch();
    bool first = !g_trusted;
    g_hold = first && was > epoch && was - epoch <= g_ahead ? was : 0;
    g_trust = g_shown = epoch - up;
    g_ahead = 0;
    g_known = g_trusted = true;
    lz_tk_save();
}

bool lz_tk_trusted(void) { return g_trusted; }
uint32_t lz_tk_now(void) { return g_shown + up_s(); }
uint32_t lz_tk_start_time(void) { return g_trusted ? 0 : g_at_start; }
uint32_t lz_tk_saved_max(void) { return g_saved_max; }

uint32_t lz_tk_epoch(void)
{
    uint32_t t = g_trust + up_s();
    if(!g_hold) return t;
    if(t > g_hold) { g_hold = 0; return t; }
    return ++g_hold;                  /* peers ignore a packet that is not newer than the last */
}

uint32_t lz_tk_floor(void)
{
    uint32_t t = g_trust + up_s() - g_ahead;
    return g_known && t > g_build ? t : g_build;
}

#ifdef LZ_TARGET_SIM
void lz_tk_test_restart(uint32_t build)
{
    g_shown = g_trust = FIRST_EPOCH - up_s();
    g_ahead = g_hold = g_at_start = 0;
    g_saved_max = UINT32_MAX;
    g_known = g_trusted = g_loaded = false;
    g_build = build;
}
#endif
