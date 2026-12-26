#include "battery.h"
#include <math.h>
#include <string.h>

#define NONE_MV     2500     /* below: no battery on the pin */
#define USB_ON_MV   4300     /* only a charger lifts it this high */
#define USB_OFF_MV  4220     /* apart, so that the bolt does not flicker */
#define SMOOTH_MS   30000.0f
#define GAP_MS      60000    /* older readings say nothing about now */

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

void lz_batt_feed(lz_batt_t *b, int mv, uint32_t now_ms)
{
    uint32_t dt = now_ms - b->at;
    b->at = now_ms;
    if(b->n && dt > GAP_MS) { b->n = b->next = 0; }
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
        b->usb = true;                          /* it runs, so on USB */
        return;
    }
    if(mid > USB_ON_MV) b->usb = true;
    else if(mid < USB_OFF_MV && b->usb) {       /* unplugged: start over with the battery alone */
        b->usb = false;
        b->win[0] = mid;
        b->n = b->next = 1;
        b->seen = 0;
    }
    if(b->usb) {                                /* the charger's voltage, not the battery's */
        b->mv = (float)mid;
        b->pct = -1;
        return;
    }

    /* the first ones count evenly, so that one odd reading does not stay for long */
    if(b->seen < 1000) b->seen++;
    float part = (float)dt / ((float)dt + SMOOTH_MS), even = 1.0f / (float)b->seen;
    if(b->seen == 1) b->mv = (float)mid;
    else b->mv += ((float)mid - b->mv) * (part > even ? part : even);

    /* a whole percent away before the number moves: it never flips between two */
    float p = lz_batt_curve(b->mv);
    if(b->pct < 0 || fabsf(p - (float)b->pct) >= 1.0f) b->pct = (int)(p + 0.5f);
}
