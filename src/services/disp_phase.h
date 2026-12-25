#pragma once
/* Where is the panel in its refresh, and when may a frame begin so that the two never meet?
 *
 * The panel refreshes 340 lines per pass at 60 Hz (320 visible, 10 of porch on each
 * side: main_tdeck.cpp sets both registers). A visible line is one landscape COLUMN here.
 * Its clock has a tolerance and drifts, so only the panel can tell how long a line takes and
 * where the refresh is. One bit of what it says is enough, if it goes up and down once per
 * refresh. A line number has such a bit (its bit 8), but anything else will do.
 *
 * lz_beat_*: does a bit do that? Strictly, or nothing is built on it.
 * lz_lock_*: keeps in step with it, with a few questions every second or two.
 *
 * Pure maths, no hardware: the simulator's selftest runs it. Times are micros(). */
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#define LZ_PHASE_LINES   340     /* lines per pass */
#define LZ_PHASE_VISIBLE 320
#define LZ_PHASE_TOP     10      /* the porch before visible line 0; a line number counts from vsync */
#define LZ_PHASE_LINE_NS 49000   /* FRCTRL2 0Fh: (250 + 16 x 15) clocks at 10 MHz; the oscillator has a tolerance */

/* ---------------- a bit that follows the refresh? ---------------- */

#define LZ_BEAT_EDGES 16         /* as many as there can be in LZ_BEAT_US */
#define LZ_BEAT_US    215000     /* ask for so long: 12 refreshes, about twice per ms */

typedef struct {
    uint32_t t[LZ_BEAT_EDGES];       /* when it changed */
    uint16_t half[LZ_BEAT_EDGES];    /* or so much earlier or later: half the time between two questions */
    uint8_t  n;                      /* more than fit: noise */
} lz_edges_t;
typedef struct {
    lz_edges_t to[2];                /* went down, went up */
    uint32_t   first, last;          /* questions */
    bool       any, was;
} lz_beat_t;
typedef struct {
    uint32_t period_ns;              /* of the refresh */
    uint32_t rise;                   /* the last time it went up */
    uint8_t  every;                  /* it goes up in every refresh, or in every second */
    uint8_t  high;                   /* per cent of the time */
} lz_beat_found_t;

static inline void lz_beat_add(lz_beat_t *b, uint32_t t, bool v)
{
    const uint32_t gap = t - b->last;
    if(!b->any) b->first = t;
    else if(v != b->was && gap < 4000) {     /* longer: somebody else had the bus, and it may have been any time */
        lz_edges_t *e = &b->to[v];
        if(e->n < LZ_BEAT_EDGES) { e->t[e->n] = b->last + gap / 2; e->half[e->n] = (uint16_t)(gap / 2); }
        if(e->n <= LZ_BEAT_EDGES) e->n++;
    }
    b->any = true;
    b->was = v;
    b->last = t;
}

/* Do they come once in every `m` refreshes, for ten refreshes or more, all on one grid, and two
 * at most not seen? The grid's period is between *lo and *hi, us; at[]: the place of each in it. */
static inline bool lz_edges_fit(const lz_edges_t *e, int m, float *lo, float *hi, uint8_t *at)
{
    if(e->n < 8 / m || e->n > LZ_BEAT_EDGES) return false;
    at[0] = 0;
    for(int i = 1; i < e->n; i++) {
        const uint32_t d = (e->t[i] - e->t[i - 1]) / m, n = (d + 8500) / 17000;
        if(n < 1 || n > 3 || d < n * 14000 || d > n * 20000) return false;
        at[i] = (uint8_t)(at[i - 1] + n);
    }
    const int k = at[e->n - 1];
    if(k * m < 10 || k + 1 - e->n > 2) return false;
    for(int i = 1; i < e->n; i++) for(int j = 0; j < i; j++) {
        const float d = (float)(e->t[i] - e->t[j]), may = e->half[i] + e->half[j] + 100.0f, n = at[i] - at[j];
        if((d - may) / n > *lo) *lo = (d - may) / n;
        if((d + may) / n < *hi) *hi = (d + may) / n;
    }
    return *lo <= *hi;
}
/* the last of them, with that period */
static inline uint32_t lz_edges_last(const lz_edges_t *e, float p, const uint8_t *at)
{
    float lo = -1e9f, hi = 1e9f;
    for(int i = 0; i < e->n; i++) {
        const float x = (float)(e->t[i] - e->t[0]) - p * at[i];
        if(x - e->half[i] > lo) lo = x - e->half[i];
        if(x + e->half[i] < hi) hi = x + e->half[i];
    }
    return e->t[0] + (uint32_t)(int32_t)((lo + hi) / 2 + p * at[e->n - 1]);
}

static inline bool lz_beat_ok(const lz_beat_t *b, lz_beat_found_t *f)
{
    for(int m = 1; m <= 2; m++) {
        float lo = 0, hi = 1e6f;             /* one period for both ways */
        uint8_t up[LZ_BEAT_EDGES], down[LZ_BEAT_EDGES];
        if(!lz_edges_fit(&b->to[1], m, &lo, &hi, up) || !lz_edges_fit(&b->to[0], m, &lo, &hi, down)) continue;
        const float p = (lo + hi) / 2;
        const uint32_t us = (uint32_t)p, fall = lz_edges_last(&b->to[0], p, down);
        f->rise = lz_edges_last(&b->to[1], p, up);
        f->period_ns = (uint32_t)(p * 1000 / m);
        f->every = (uint8_t)m;
        f->high = (uint8_t)(((fall - f->rise + 4 * us) % us * 100 + us / 2) / us);
        return true;
    }
    return false;
}

/* The answers are numbers that count the lines, and the bit is their bit 8? Bit 0 of an answer
 * is the first that came, the top one of the 64. In the porch the count may rest. */
static inline bool lz_beat_counts(const uint64_t *v, const uint32_t *t, int n, int bit, const lz_beat_found_t *f)
{
    if(bit < 7 || bit > 55 || f->every != 1) return false;
    int good = 0;
    for(int i = 0; i < n; i++) {
        const int is = (int)(v[i] >> (55 - bit) & 0xFFFF);
        int off = is - 256 - (int)((int64_t)(int32_t)(t[i] - f->rise) * 1000 * LZ_PHASE_LINES / f->period_ns);
        off %= LZ_PHASE_LINES;
        if(off < 0) off += LZ_PHASE_LINES;
        good += is < LZ_PHASE_LINES + 16 && (off < 10 || off > LZ_PHASE_LINES - 10);
    }
    return good * 100 > n * 85;
}

/* ---------------- in step with it ---------------- */

enum { LZ_LOCK_OFF, LZ_LOCK_SEARCH, LZ_LOCK_ON };
/* A frame begins 5 ms after the refresh, or up to 6 ms later. Its blocks may go 0.7 ms ahead of
 * their place, so they stay 4.3 ms behind this refresh and, on time, 5.6 ms before the next one. */
#define LZ_LOCK_BEHIND_US 5000
#define LZ_LOCK_LATE_US   6000
#define LZ_LOCK_LOOK_US   1000   /* it asks from so long before the bit should go up */
#define LZ_LOCK_LOOK_MAX  64     /* refreshes between two looks: 1 s */
#define LZ_LOCK_FAR_US    2000   /* twice in a row so far off is no drift */
#define LZ_LOCK_BLIND_US  4000000        /* so long without the bus when the bit goes up, and nothing is sure any more */

typedef struct {
    uint8_t   state;
    uint8_t   every, high;           /* refreshes from one rise of the bit to the next; per cent of the time it is high */
    uint8_t   missed, tries;         /* looks and searches in a row that found nothing */
    bool      low, blind;            /* this look has seen the bit low, at low_at; somebody else had the bus for a while */
    bool      far;                   /* the last look found it LZ_LOCK_FAR_US off */
    uint16_t  look;                  /* rises from `rise` to the one it looks for */
    uint16_t  quick;                 /* the quickest answer so far, us after `next` */
    int16_t   place;                 /* lines from a rise to visible line 0; -1: not known */
    uint32_t  period_ns;             /* of the refresh; 0: never measured */
    uint32_t  rise;                  /* a moment when the bit went up */
    uint32_t  next;                  /* when to ask */
    uint32_t  low_at;
    int32_t   by;                    /* the last correction, us */
    uint32_t  fixes, asked, lost;
    lz_beat_t beat;
} lz_lock_t;

static inline void lz_lock_search(lz_lock_t *l, uint32_t at)
{
    memset(&l->beat, 0, sizeof l->beat);
    l->quick = UINT16_MAX;
    l->state = LZ_LOCK_SEARCH;
    l->next = at;
}
static inline uint32_t lz_lock_wide(const lz_lock_t *l) { return LZ_LOCK_LOOK_US << l->missed; }
static inline uint32_t lz_lock_want(const lz_lock_t *l)
{
    return l->rise + (uint32_t)((uint64_t)l->look * l->every * l->period_ns / 1000);
}
static inline void lz_lock_look(lz_lock_t *l, uint32_t now, uint32_t look)       /* so many rises ahead, or the first that can still be seen coming */
{
    const uint32_t least = (now + lz_lock_wide(l) - l->rise) / (l->period_ns / 1000 * l->every) + 1;
    l->look = (uint16_t)(look < least ? least : look);
    l->low = l->blind = false;
    l->next = lz_lock_want(l) - lz_lock_wide(l);
}

/* The answer to a question that was asked once l->next had come. It also says when to ask again. */
static inline void lz_lock_answer(lz_lock_t *l, uint32_t t, bool v)
{
    const uint32_t took = t - l->next;
    if(took < l->quick) l->quick = (uint16_t)took;
    l->asked++;
    if(l->state == LZ_LOCK_SEARCH) {
        lz_beat_found_t f;
        lz_beat_add(&l->beat, t, v);
        l->next = t + 400 + (t & 127);       /* not in step with anything */
        if(t - l->beat.first < LZ_BEAT_US) return;
        if(!lz_beat_ok(&l->beat, &f)) {      /* once more, later and later: up to 50 s */
            lz_lock_search(l, t + (50000u << l->tries));
            if(l->tries < 10) l->tries++;
            return;
        }
        l->state = LZ_LOCK_ON;
        l->rise = f.rise; l->period_ns = f.period_ns; l->every = f.every; l->high = f.high;
        l->missed = l->tries = 0;
        lz_lock_look(l, t, 8);
        return;
    }
    const uint32_t want = lz_lock_want(l);
    const int32_t at = (int32_t)(t - want), wide = (int32_t)lz_lock_wide(l);
    if(took > l->quick + 700u) l->blind = true;          /* more than waiting for one block of pixels */
    if(v && l->low && t - l->low_at < 3000) {            /* it went up between the last two answers */
        const int32_t low = (int32_t)(l->low_at - want), out = low > 0 ? low : at < 0 ? -at : 0;     /* so far from there we thought it would */
        const bool far = out >= LZ_LOCK_FAR_US;
        if(!far || !l->far) {
            const int most = LZ_LOCK_LOOK_MAX / l->every;
            int look = l->look;
            l->by = (low + at) / (out ? 2 : 6);          /* to the middle; a third of the way if we may as well be right */
            l->rise = want + (uint32_t)l->by;
            l->period_ns += (uint32_t)(l->by * 1000 / ((look + 16) * l->every));         /* the longer the look, the surer it is the period */
            l->fixes++;
            if(far || l->blind) look = 4;        /* nothing sure yet */
            else if(out > 300) look /= 2;
            else if(!out) look *= 2;
            l->far = far;
            l->missed = 0;
            lz_lock_look(l, t, look < 4 ? 4 : look > most ? most : look);
            return;
        }
        l->missed = 2;
    } else {
        if(!v) { l->low = true; l->low_at = t; }
        if(at < wide && !(v && l->blind && at > 0)) { l->next = t + 350; return; }
        if(l->blind && t - l->rise < LZ_LOCK_BLIND_US) { lz_lock_look(l, t, l->look + 1); return; }     /* no miss, but nothing learnt */
    }
    if(++l->missed < 3) { lz_lock_look(l, t, l->look + 1); return; }      /* the next one, twice as wide */
    l->lost++;
    l->missed = 0;
    l->far = false;
    lz_lock_search(l, t);
}

/* When may a frame begin that is ready now, with column x? The refreshes of the panel, moved by
 * `place` and LZ_LOCK_BEHIND_US, are the grid. *last: the last frame's place in it. */
static inline uint32_t lz_lock_start(const lz_lock_t *l, int x, uint32_t now, uint32_t *last)
{
    const int64_t p = l->period_ns;
    const uint32_t zero = l->rise + (uint32_t)(p * (l->place + x) / LZ_PHASE_LINES / 1000) + LZ_LOCK_BEHIND_US;
    const uint32_t due = *last + (uint32_t)(p / 1000) - 2000;        /* the grid may have moved a little */
    uint32_t from = now - LZ_LOCK_LATE_US;
    if((int32_t)(due - from) > 0 && (int32_t)(due - from) < (int32_t)(p / 200)) from = due;      /* further ahead is a clock that has gone round */
    const int64_t ns = (int64_t)(int32_t)(from - zero) * 1000, k = ns > 0 ? (ns + p - 1) / p : -(-ns / p);
    *last = zero + (uint32_t)(k * p / 1000);
    return (int32_t)(*last - now) < 0 ? now : *last;
}
