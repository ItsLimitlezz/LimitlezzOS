/* the battery level stays calm with a noisy pin, a sending radio and a charger */
#include "services/battery.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

static int fails;
static void check(bool ok, const char *what)
{
    if(!ok) { printf("  FAIL battery: %s\n", what); fails++; }
}

static uint32_t g_seed = 7;
static int noise(int amp) { g_seed = g_seed * 1103515245u + 12345u; return (int)((g_seed >> 16) % (unsigned)(2 * amp + 1)) - amp; }

typedef struct { int lo, hi, changes; } seen_t;
/* n readings, 2 s apart, around mv; every sag_every-th one 180 mV lower */
static seen_t run(lz_batt_t *b, uint32_t *t, int n, int mv, int amp, int sag_every)
{
    seen_t s = { 101, -2, 0 };
    int last = b->pct;
    for(int i = 0; i < n; i++) {
        *t += 2000;
        lz_batt_feed(b, mv + noise(amp) - (sag_every && i % sag_every == 1 ? 180 : 0), *t);
        if(b->pct < s.lo) s.lo = b->pct;
        if(b->pct > s.hi) s.hi = b->pct;
        if(last >= 0 && b->pct != last) s.changes++;
        last = b->pct;
    }
    return s;
}

int battery_selftest(void)
{
    fails = 0;
    int v[8] = { 1900, 1905, 0, 1895, 1900, 3100, 1902, 1898 };
    int m = lz_batt_burst(v, 8);
    check(m >= 1895 && m <= 1905, "a burst drops its extremes");
    int one = 1234;
    check(lz_batt_burst(&one, 1) == 1234, "a burst of one");

    check(lz_batt_curve(4300) == 100 && lz_batt_curve(4190) == 100, "full");
    check(lz_batt_curve(3100) == 0 && lz_batt_curve(2600) == 0, "empty");
    check(fabsf(lz_batt_curve(3720) - 50) < 0.01f, "half");
    bool rising = true;
    for(int mv = 3000; mv < 4300; mv++) if(lz_batt_curve((float)mv + 1) < lz_batt_curve((float)mv)) rising = false;
    check(rising, "more voltage is never less charge");

    lz_batt_t b;
    uint32_t t = 1000;
    lz_batt_init(&b);
    check(b.pct == -1, "unknown before the first reading");
    run(&b, &t, 5, 3720, 0, 0);
    check(b.pct == 50 && !b.usb, "a level after 10 s");

    seen_t s = run(&b, &t, 900, 3720, 25, 4);           /* half an hour, sending every 8 s */
    if(s.hi - s.lo > 2) printf("  level went %d..%d\n", s.lo, s.hi);
    check(s.hi - s.lo <= 2, "noise and a sending radio move it by 2 % at most");
    check(s.changes <= 20, "and hardly ever");

    int up = 0, last;                                   /* 3 h from 4.1 V to 3.5 V */
    lz_batt_init(&b);
    for(int i = 0; i < 5400; i++) {
        last = b.pct;
        t += 2000;
        lz_batt_feed(&b, 4100 - i / 9 + noise(15), t);
        if(last >= 0 && b.pct > last) up += b.pct - last;
    }
    check(up <= 5, "while it empties, it does not climb");
    check(abs(b.pct - (int)lz_batt_curve(3500)) <= 2, "and it ends at the right level");

    lz_batt_init(&b);
    run(&b, &t, 10, 4360, 10, 0);
    check(b.usb && b.pct == -1, "a charger is seen, and its voltage is no level");
    int flips = 0;
    for(int i = 0; i < 300; i++) { bool u = b.usb; t += 2000; lz_batt_feed(&b, 4295 + noise(25), t); flips += u != b.usb; }
    check(flips == 0, "the bolt does not flicker at the limit");
    run(&b, &t, 10, 4100, 10, 0);
    check(!b.usb, "unplugged is seen");

    /* unplugged from 5.13 V: the level of the battery at once, not a slide down to it */
    static const int cell[3] = { 3900, 3600, 3150 };
    for(int c = 0; c < 3; c++) {
        lz_batt_init(&b);
        run(&b, &t, 30, 5130, 10, 0);
        check(b.usb && b.pct == -1, "on USB the level is unknown");
        int want = (int)(lz_batt_curve((float)cell[c]) + 0.5f), n = 0;
        while((b.pct < 0 || b.est) && n++ < 12) { t += 2000; lz_batt_feed(&b, cell[c] + noise(10), t); }
        check(n <= 9, "a level soon after unplugging");
        check(abs(b.pct - want) <= 3, "and it is the battery's");
        s = run(&b, &t, 150, cell[c], 10, 4);
        check(s.hi <= want + 3 && s.lo >= want - 3, "and it stays there");
    }

    /* looked at four times a second, the plug shows at once */
    lz_batt_init(&b);
    run(&b, &t, 30, 3600, 5, 0);
    check(!lz_batt_cable(&b, 4800) && !lz_batt_cable(&b, 3600) && !lz_batt_cable(&b, 4800), "one odd look is not a plug");
    check(lz_batt_cable(&b, 4800), "two are: plugged in");
    t += 300; lz_batt_feed(&b, 4800, t);
    check(b.usb && b.est && b.pct == b.keep.pct1 - 1, "the bolt at once, and the number goes on");
    run(&b, &t, 30, 4800, 20, 0);
    lz_batt_cable(&b, 4100);
    check(lz_batt_cable(&b, 4000), "unplugged");
    t += 300; lz_batt_feed(&b, 3950, t);                /* still falling */
    check(!b.usb && b.pct >= 0, "the bolt goes at once");
    static const int sag[5] = { 3648, 3560, 3464, 3360, 3348 };      /* as seen on a T-Deck Plus */
    int steps = 0, was = b.pct;
    for(int i = 0; i < 5; i++) { t += 2000; lz_batt_feed(&b, sag[i], t); steps += b.pct != was; was = b.pct; }
    check(steps == 1 && !b.est, "a cell that sags moves the number once");
    s = run(&b, &t, 30, 3345, 5, 0);
    check(s.lo >= 13 && s.hi - s.lo <= 12 && !b.usb, "and it does not jump after that");

    /* it learns what this battery reads when full, over a restart too */
    lz_batt_init(&b);
    run(&b, &t, 30, 3420, 5, 0);
    check(b.keep.pct1 == 21, "the level is kept");
    run(&b, &t, 3600, 4800, 20, 0);                     /* 2 h */
    check(b.usb && b.est && b.pct >= 58 && b.pct <= 62, "on USB the level is an estimate that climbs");
    check(b.save, "and is worth keeping");
    lz_batt_keep_t k = b.keep;
    lz_batt_init(&b);                                   /* restarted on the charger */
    lz_batt_load(&b, &k);
    s = run(&b, &t, 3600, 4800, 20, 0);
    check(b.est && b.pct >= 88 && b.pct <= 92, "a restart goes on from there");
    k = b.keep;
    lz_batt_init(&b);                                   /* restarted by unplugging */
    lz_batt_load(&b, &k);
    run(&b, &t, 60, 4090, 5, 0);
    check(!b.est && b.keep.full_mv >= 4080 && b.keep.full_mv <= 4100, "4 h of charging: this is full");
    check(b.pct >= 99, "and full is 100 %");
    check(b.keep.usb_s == 0, "it counts anew");
    run(&b, &t, 300, 3720, 5, 0);
    check(b.pct >= 49 && b.pct <= 51, "the lower half stays as it was");

    int full = b.keep.full_mv;
    run(&b, &t, 1800, 4800, 20, 0);                     /* 1 h from 50 % */
    run(&b, &t, 60, 3850, 5, 0);
    check(b.keep.full_mv == full, "a short charge says nothing about full");
    check(b.keep.rate >= 15 && b.keep.rate <= 22, "but how fast it charges");
    run(&b, &t, 6000, 4800, 20, 0);
    run(&b, &t, 60, 3700, 5, 0);
    check(b.keep.full_mv == full, "a battery that did not fill up is not called full");

    k = (lz_batt_keep_t){ .pct1 = 21, .usb_s = 900 };   /* it charged while switched off */
    lz_batt_init(&b);
    lz_batt_load(&b, &k);
    run(&b, &t, 1800, 4800, 20, 0);
    run(&b, &t, 60, 3780, 5, 0);
    check(b.keep.rate == 0, "a charge it saw only a part of teaches no speed");

    lz_batt_init(&b);                                   /* 5 h with a loose plug, then a restart */
    run(&b, &t, 30, 3420, 5, 0);
    for(int i = 0; i < 30; i++) {
        run(&b, &t, 294, 4800, 20, 0);
        if(b.save) { b.save = false; k = b.keep; }
        run(&b, &t, 6, 3900, 5, 0);
        if(b.save) { b.save = false; k = b.keep; }
    }
    check(k.usb_s >= 4 * 3600, "a loose plug does not lose the charge");

    lz_batt_init(&b);
    run(&b, &t, 30, 3800, 5, 0);
    b.save = false;
    int saves = 0;
    for(int i = 0; i < 120; i++) {
        run(&b, &t, 15, i % 2 ? 3800 : 4800, 5, 0);
        saves += b.save;
        b.save = false;
    }
    check(saves <= 5, "plugging in and out all the time hardly writes");

    k = (lz_batt_keep_t){ .full_mv = 3720, .rate = -2000, .pct1 = -50 };
    lz_batt_init(&b);
    lz_batt_load(&b, &k);
    check(!b.keep.full_mv && !b.keep.rate && !b.keep.pct1, "nonsense that was saved is dropped");

    lz_batt_init(&b);
    run(&b, &t, 10, 300, 10, 0);
    check(b.pct == -1 && b.usb, "no battery: unknown");
    run(&b, &t, 10, 3800, 5, 0);
    check(b.pct >= 59 && b.pct <= 61, "a battery that is back counts at once");

    t += 3600000;                                       /* asleep for an hour */
    lz_batt_feed(&b, 3630, t);
    check(b.pct >= 39 && b.pct <= 42, "after a long pause the old readings do not count");

    lz_batt_init(&b);
    t = UINT32_MAX - 5000;
    run(&b, &t, 20, 3720, 5, 0);
    check(b.pct >= 49 && b.pct <= 51, "the clock may wrap around");

    printf("battery test: %s\n", fails ? "FAIL" : "PASS");
    return fails;
}
