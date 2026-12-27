#include "battery.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define NONE_MV     2500     /* below: no battery on the pin */
#define USB_ON_MV   4300     /* only a charger lifts it this high */
#define USB_OFF_MV  4220     /* apart, so that the bolt does not flicker */
#define SMOOTH_MS   30000.0f
#define GAP_MS      60000    /* older readings say nothing about now */

/* learning */
#define FULL_MV     4190     /* a full cell, until this one has been measured */
#define FULL_LOW    4030     /* a long charge that ends below this did not fill it */
#define FULL_HIGH   4250
#define FULL_AFTER  (3 * 3600)  /* s on the charger that fill it */
#define HALF_MV     3720     /* the curve is stretched above this only */
#define CALM        5        /* readings off the cable before a number: a cell sags at first */
#define SETTLED     10       /* readings off the cable before it learns: 20 s */
#define RATE        20       /* % per hour, until it has been measured */
#define SAVE_S      900
#define FULL_DROP   30       /* mV a known full voltage may fall per charge: cells age slowly */

static void sort(int *v, int n)
{
    for(int i = 1; i < n; i++) {
        int x = v[i], j = i;
        for(; j > 0 && v[j - 1] > x; j--) v[j] = v[j - 1];
        v[j] = x;
    }
}

int lz_batt_burst(int *v, int n)
{
    if(n <= 0) return 0;
    sort(v, n);
    int cut = n / 4, sum = 0;
    for(int i = cut; i < n - cut; i++) sum += v[i];
    return sum / (n - 2 * cut);
}

float lz_batt_curve(float mv)
{
    /* every 10 %, from full to empty: the curve Meshtastic uses. A straight line
     * is wrong in the flat middle, where a cell spends most of its time. */
    static const float ocv[11] = { 4190, 4050, 3990, 3890, 3800, 3720, 3630, 3530, 3420, 3300, 3100 };
    if(mv >= ocv[0]) return 100.0f;
    for(int i = 1; i < 11; i++)
        if(mv >= ocv[i]) return 100.0f - 10.0f * (float)i + 10.0f * (mv - ocv[i]) / (ocv[i - 1] - ocv[i]);
    return 0.0f;
}

void lz_batt_init(lz_batt_t *b)
{
    memset(b, 0, sizeof *b);
    b->pct = -1;
}

void lz_batt_load(lz_batt_t *b, const lz_batt_keep_t *k)
{
    b->keep = *k;
    if(k->full_mv < FULL_LOW || k->full_mv > FULL_HIGH) b->keep.full_mv = 0;
    if(k->rate < 5 || k->rate > 100) b->keep.rate = 0;
    if(k->pct1 < 1 || k->pct1 > 101) b->keep.pct1 = 0;
    if(k->usb_s > 365u * 86400u) b->keep.usb_s = 0;
    b->usb_saved = b->keep.usb_s;
    b->pct_saved = b->keep.pct1;
}

/* a measured level; written only when it is worth it */
static void keep_level(lz_batt_t *b, int pct, bool now)
{
    b->keep.pct1 = pct + 1;
    if(now || !b->pct_saved || abs(b->keep.pct1 - b->pct_saved) >= 5) {
        b->pct_saved = b->keep.pct1;
        b->save = true;
    }
}

/* the level of this battery: the curve's upper half ends at its own full voltage */
static float level(const lz_batt_t *b, float mv)
{
    int full = b->keep.full_mv ? b->keep.full_mv : FULL_MV;
    if(mv > HALF_MV) mv = HALF_MV + (mv - HALF_MV) * (FULL_MV - HALF_MV) / (float)(full - HALF_MV);
    return lz_batt_curve(mv);
}

/* the last measured level plus the time on the charger; the last 20 % take twice as long */
static int estimate(const lz_batt_t *b)
{
    if(!b->keep.pct1) return b->keep.usb_s >= 2 * FULL_AFTER ? 100 : -1;
    float from = (float)(b->keep.pct1 - 1);
    float add = (float)(b->keep.rate ? b->keep.rate : RATE) * (float)b->keep.usb_s / 3600.0f;
    float p = from + add;
    if(p > 80.0f) p = from >= 80.0f ? from + add / 2 : 80.0f + (p - 80.0f) / 2;
    return p > 100.0f ? 100 : (int)p;
}

/* off the cable and settled: what did the charge show about this battery? */
static void learn(lz_batt_t *b)
{
    lz_batt_keep_t *k = &b->keep, was = *k;
    int mv = (int)(b->mv + 0.5f);
    if(mv >= FULL_LOW && mv <= FULL_HIGH && k->usb_s >= FULL_AFTER)
        k->full_mv = k->full_mv && mv < k->full_mv - FULL_DROP ? k->full_mv - FULL_DROP : mv;
    int now = (int)(level(b, b->mv) + 0.5f), from = k->pct1 - 1;
    if(b->whole && k->pct1 && k->usb_s >= 1800 && now <= 80 && now >= from + 10) {
        int r = (int)((uint32_t)(now - from) * 3600u / k->usb_s);
        r = r < 5 ? 5 : r > 100 ? 100 : r;
        k->rate = k->rate ? (k->rate + r) / 2 : r;
    }
    keep_level(b, now, k->full_mv != was.full_mv || k->rate != was.rate || b->usb_saved);
    k->usb_s = 0;
    b->usb_ms = b->usb_saved = 0;
    b->whole = false;
}

bool lz_batt_cable(lz_batt_t *b, int mv)
{
    if(!b->n || mv < NONE_MV) return false;
    bool other = b->usb ? mv < USB_OFF_MV : mv > USB_ON_MV;
    b->other = other ? b->other + 1 : 0;
    if(b->other < 2) return false;
    b->other = 0;
    b->flip = true;
    return true;
}

void lz_batt_feed(lz_batt_t *b, int mv, uint32_t now_ms)
{
    uint32_t dt = now_ms - b->at;
    b->at = now_ms;
    if((b->n && dt > GAP_MS) || b->flip) { b->n = b->next = 0; }     /* what was before the cable is over */
    b->flip = false;
    b->win[b->next] = mv;
    b->next = (b->next + 1) % LZ_BATT_WINDOW;
    if(b->n < LZ_BATT_WINDOW) b->n++;

    /* the middle one of the latest: a dip while the radio sends does not count */
    int s[LZ_BATT_WINDOW];
    memcpy(s, b->win, sizeof(int) * (size_t)b->n);
    sort(s, b->n);
    int mid = s[b->n / 2];

    if(mid < NONE_MV) {
        b->mv = (float)mid;
        b->pct = -1;
        b->est = false;
        b->usb = true;                          /* it runs, so on USB */
        return;
    }
    if(mid > USB_ON_MV && !b->usb) {            /* plugged in: from here on it is counted */
        b->usb = true;
        if(b->pct >= 0 && b->seen >= SETTLED) {
            keep_level(b, b->pct, b->usb_saved != 0);
            b->keep.usb_s = b->usb_saved = 0;
            b->whole = true;
        }
        b->usb_ms = 0;
        dt = 0;
    }
    else if(mid < USB_OFF_MV && b->usb) {       /* unplugged: start over with the battery alone */
        b->usb = false;
        b->win[0] = mid;
        b->n = b->next = 1;
        b->seen = 0;
        b->skip = true;
        return;                                 /* the voltage may still be falling */
    }
    if(b->usb) {                                /* the charger's voltage, not the battery's */
        b->mv = (float)mid;
        b->usb_ms += dt;
        b->keep.usb_s += b->usb_ms / 1000;
        b->usb_ms %= 1000;
        if(b->keep.usb_s - b->usb_saved >= SAVE_S) { b->usb_saved = b->keep.usb_s; b->save = true; }
        b->pct = estimate(b);
        b->est = b->pct >= 0;
        return;
    }
    if(b->skip) {
        b->skip = false;
        b->win[0] = mid = mv;
        b->n = b->next = 1;
    }

    /* the first ones count evenly, so that one odd reading does not stay for long */
    if(b->seen < 1000) b->seen++;
    float part = (float)dt / ((float)dt + SMOOTH_MS), even = 1.0f / (float)b->seen;
    if(b->seen == 1) b->mv = (float)mid;
    else b->mv += ((float)mid - b->mv) * (part > even ? part : even);

    /* until it is calm, the last number stays (with a ~), then one step to the real one */
    if(b->seen < CALM) {
        if(b->pct < 0 && b->keep.pct1) { b->pct = b->keep.pct1 - 1; b->est = true; }
        return;
    }
    if(b->seen == CALM) { b->mv = (float)mid; b->est = false; b->pct = -1; }

    /* a whole percent away before the number moves: it never flips between two */
    if(b->seen == SETTLED && b->keep.usb_s) learn(b);
    float p = level(b, b->mv);
    if(b->pct < 0 || fabsf(p - (float)b->pct) >= 1.0f) b->pct = (int)(p + 0.5f);

    /* a restart on the charger goes on from here */
    if(b->seen > SETTLED) keep_level(b, b->pct, false);
}
