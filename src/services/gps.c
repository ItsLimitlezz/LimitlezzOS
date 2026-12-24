/** GPS on the serial port — see gps.h. No coordinates in the log here. */
#include "gps.h"
#include "nmea.h"
#include "mt_position.h"
#include "debug_trace.h"
#include <stdio.h>
#include <string.h>

extern uint32_t lz_tick_ms(void);

#define TRY_MS    2200u                  /* a GPS speaks once a second */
#define AGAIN_MS  600000u                /* nothing found: look again */
#define SILENT_MS 10000u
#define FIX_MS    10000u                 /* so long the last place counts as current on the screen */
#define FEED_MS   1000u

/* The usual ones first: T-Deck Plus (38400, or 9600 in the first ones), then what else is sold */
static const uint32_t BAUD[] = { 38400, 9600, 115200, 4800, 57600 };
#define BAUDS (int)(sizeof BAUD / sizeof BAUD[0])

static bool g_on, g_open;
static lz_gps_state_t g_state;
static nmea_t g_nmea;
static int g_try;                        /* 0..2*BAUDS-1; the second time round it is asked to speak */
static uint32_t g_since, g_heard, g_fix_ms, g_fed;

static void state(lz_gps_state_t s)
{
    if(s == g_state) return;
    g_state = s;
    lz_svc_ui_later();
    if(s == LZ_GPS_NONE) lz_dbg_log(LZ_DBG_SYS, NULL, "gps: none found");
}

/* Some modules are quiet, or were told by another firmware to speak UBX only. These ask for the
 * two sentences we read, once a second; a module that does not know one ignores it. */
static void ask(void)
{
    static const char CASIC[] = "PCAS03,1,0,0,0,1,0,0,0,0,0,,,0,0";
    static const uint8_t WANT[] = { 0x00, 0x04 };           /* u-blox: GGA, RMC */
    char line[48];
    uint8_t sum = 0;
    for(const char *c = CASIC; *c; c++) sum ^= (uint8_t)*c;
    int n = snprintf(line, sizeof line, "$%s*%02X\r\n", CASIC, sum);
    lz_gps_port_write((const uint8_t *)line, n);
    for(unsigned i = 0; i < sizeof WANT; i++) {
        uint8_t m[11] = { 0xB5, 0x62, 0x06, 0x01, 3, 0, 0xF0, WANT[i], 1 }, a = 0, b = 0;
        for(int k = 2; k < 9; k++) { a = (uint8_t)(a + m[k]); b = (uint8_t)(b + a); }
        m[9] = a; m[10] = b;
        lz_gps_port_write(m, sizeof m);
    }
}

static void try_next(int t)
{
    g_try = t;
    g_since = lz_tick_ms();
    nmea_init(&g_nmea);
    g_open = lz_gps_port_open(BAUD[t % BAUDS]);
    if(g_open && t >= BAUDS) ask();
}

static void closed(void)
{
    if(g_open) lz_gps_port_close();
    g_open = false;
    nmea_init(&g_nmea);
}

void lz_gps_set(bool on)
{
    if(on == g_on) return;
    g_on = on;
    if(on) {
        state(LZ_GPS_LOOKING);
        try_next(0);
    } else {
        closed();
        state(LZ_GPS_OFF);
        lz_pos_gps_off();
    }
}

lz_gps_state_t lz_gps_state(void) { return g_state; }

static void news(uint32_t now)
{
    const nmea_fix_t *f = &g_nmea.now;
    static int sats;
    if(!f->fix) { if(g_state == LZ_GPS_FIX) state(LZ_GPS_SEARCHING); return; }
    if(g_state == LZ_GPS_LOOKING) return;                   /* one more sentence, then it is surely one */
    g_fix_ms = now;
    if(g_state != LZ_GPS_FIX || now - g_fed >= FEED_MS - 100) {
        g_fed = now;
        lz_pos_from_gps(f->lat_i, f->lon_i, f->has_alt, f->alt_m, f->sats);
    }
    if(g_state == LZ_GPS_FIX && sats != f->sats) lz_svc_ui_later();
    sats = f->sats;
    state(LZ_GPS_FIX);
}

void lz_gps_poll(void)
{
    if(!g_on) return;
    uint32_t now = lz_tick_ms();
    if(g_state == LZ_GPS_NONE) {
        if(now - g_since >= AGAIN_MS) { state(LZ_GPS_LOOKING); try_next(0); }
        return;
    }
    uint8_t buf[128];
    for(int k = 0; k < 2; k++) {                            /* 115200 brings 60 bytes in 5 ms */
        int n = g_open ? lz_gps_port_read(buf, sizeof buf) : 0;
        for(int i = 0; i < n; i++) {
            uint32_t good = g_nmea.good;
            if(nmea_byte(&g_nmea, buf[i])) news(now);
            if(g_nmea.good == good) continue;
            g_heard = now;
            if(g_state == LZ_GPS_LOOKING && g_nmea.good >= 2) {     /* two, so that noise is not one */
                state(LZ_GPS_SEARCHING);
                lz_dbg_log(LZ_DBG_SYS, NULL, "gps: found at %u baud", (unsigned)BAUD[g_try % BAUDS]);
            }
        }
        memset(buf, 0, sizeof buf);
        if(n < (int)sizeof buf) break;
    }
    if(g_state == LZ_GPS_LOOKING) {
        if(now - g_since < TRY_MS) return;
        if(g_try + 1 < 2 * BAUDS) { try_next(g_try + 1); return; }
        closed();
        g_since = now;
        state(LZ_GPS_NONE);
        return;
    }
    if(g_state == LZ_GPS_FIX && now - g_fix_ms >= FIX_MS) state(LZ_GPS_SEARCHING);
    if(now - g_heard >= SILENT_MS) { state(LZ_GPS_LOOKING); try_next(0); }       /* unplugged */
}

const char *lz_gps_text(char *buf, size_t n)
{
    switch(g_state) {
        case LZ_GPS_OFF:       snprintf(buf, n, "Off"); break;
        case LZ_GPS_LOOKING:   snprintf(buf, n, "Looking for a GPS"); break;
        case LZ_GPS_NONE:      snprintf(buf, n, "No GPS found"); break;
        case LZ_GPS_SEARCHING: snprintf(buf, n, "Searching"); break;
        case LZ_GPS_FIX:
            if(g_nmea.now.sats > 0) snprintf(buf, n, "%d satellite%s", g_nmea.now.sats, g_nmea.now.sats == 1 ? "" : "s");
            else snprintf(buf, n, "Position found");
            break;
    }
    return buf;
}
