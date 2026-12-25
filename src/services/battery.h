/**
 * Battery level from a voltage that is never quiet.
 *
 * The T-Deck has no fuel gauge: all there is, is the battery's voltage on an ADC
 * pin. It is noisy, and it sags whenever the radio sends or the screen is bright.
 * This turns such readings into a level that is calm enough to show.
 */
#ifndef LZ_BATTERY_H
#define LZ_BATTERY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LZ_BATT_WINDOW 5

typedef struct {
    int      win[LZ_BATT_WINDOW];   /* the latest readings, mV */
    int      n, next;
    float    mv;                    /* smoothed; 0 = nothing yet */
    uint32_t at;                    /* ms of the latest reading */
    int      pct;                   /* what is shown; -1 = unknown */
    bool     usb;
} lz_batt_t;

/* The middle of a burst of readings, without its extremes. Sorts v. */
int  lz_batt_burst(int *v, int n);
/* 0..100 for the resting voltage of one Li-ion cell */
float lz_batt_curve(float mv);
void lz_batt_init(lz_batt_t *b);
/* One reading (battery mV) taken at now_ms; updates mv, pct and usb. */
void lz_batt_feed(lz_batt_t *b, int mv, uint32_t now_ms);

#ifdef __cplusplus
}
#endif

#endif
