/**
 * Battery level from a voltage that is never quiet.
 *
 * The T-Deck has no fuel gauge: all there is, is the battery's voltage on an ADC
 * pin. It is noisy, and it sags whenever the radio sends or the screen is bright.
 * This turns such readings into a level that is calm enough to show.
 *
 * On USB the pin carries the charger's 5 V, not the battery. The level is then an
 * estimate: the last measured one plus the time on the charger. Nothing measured on
 * USB may count after that.
 *
 * It learns this battery: what it reads when full (after a long charge, just off the
 * cable) and how fast it charges. Both are kept in lz_batt_keep_t, over restarts too.
 */
#ifndef LZ_BATTERY_H
#define LZ_BATTERY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LZ_BATT_WINDOW 5

/* What must outlive a restart. All 0 = nothing known yet. */
typedef struct {
    int      full_mv;               /* what this battery reads when full; 0 = not measured */
    int      rate;                  /* % per hour on the charger; 0 = not measured */
    int      pct1;                  /* last level off the cable, +1; 0 = none */
    uint32_t usb_s;                 /* seconds on the charger since then */
} lz_batt_keep_t;

typedef struct {
    int      win[LZ_BATT_WINDOW];   /* the latest readings, mV */
    int      n, next;
    float    mv;                    /* smoothed; 0 = nothing yet */
    uint32_t at;                    /* ms of the latest reading */
    int      seen;                  /* readings in mv, up to the full smoothing */
    int      pct;                   /* what is shown; -1 = unknown */
    bool     usb;
    bool     est;                   /* pct is an estimate (on USB) */
    lz_batt_keep_t keep;            /* load it with lz_batt_load */
    bool     save;                  /* keep is worth writing; the caller clears it */
    uint32_t usb_ms, usb_saved;     /* _saved: as last written */
    int      pct_saved;
    int      other;                 /* quick looks in a row that say the cable has changed */
    bool     flip, skip;
    bool     whole;                 /* this run saw all of the charge */
} lz_batt_t;

/* The middle of a burst of readings, without its extremes. Sorts v. */
int  lz_batt_burst(int *v, int n);
/* 0..100 for the resting voltage of one Li-ion cell */
float lz_batt_curve(float mv);
void lz_batt_init(lz_batt_t *b);
/* What was saved, after lz_batt_init; values that cannot be right are dropped. */
void lz_batt_load(lz_batt_t *b, const lz_batt_keep_t *k);
/* A quick look between readings: true when the cable was plugged in or out. Then feed
 * a reading at once. */
bool lz_batt_cable(lz_batt_t *b, int mv);
/* One reading (battery mV) taken at now_ms; updates mv, pct and usb. */
void lz_batt_feed(lz_batt_t *b, int mv, uint32_t now_ms);

#ifdef __cplusplus
}
#endif

#endif
