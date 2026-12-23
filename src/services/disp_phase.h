#pragma once
/* When may a whole frame be written to the ST7789 without a tear?
 *
 * The panel refreshes 340 lines per pass at 60 Hz (320 visible, 10 of porch on
 * each side: main_tdeck.cpp sets both registers). A visible line is one landscape COLUMN here. If the frame
 * is written in that same order, the write and the refresh run the same way at
 * nearly the same speed, so they only cross when the write starts just as the
 * refresh is at the top. This header reads the refresh position out of raw GSCAN
 * (0x45) answers and says how long to wait to stay out of that window. Pure
 * maths, no hardware: the simulator's selftest runs it. */
#include <stdint.h>
#include <stdbool.h>

#define LZ_PHASE_LINES   340     /* lines per pass */
#define LZ_PHASE_VISIBLE 320
#define LZ_PHASE_TOP     10      /* the porch before visible line 0; GSCAN counts from vsync */
#define LZ_PHASE_LINE_NS 49000   /* FRCTRL2 0Fh: (250 + 16 x 15) clocks at 10 MHz; the oscillator has a tolerance */
#define LZ_PHASE_MARGIN  10      /* lines kept free on each side of a crossing */
#define LZ_PHASE_PASS_MIN 7000   /* us; a shorter pass is not believed */

typedef struct {
    int      shift;              /* dummy bits before the 16-bit answer */
    uint32_t period_us;          /* measured refresh period; 0 = no usable readback */
} lz_phase_cal_t;

/* raw: the 32 bits clocked out after the command, first bit on top. -1 = junk */
static inline int lz_phase_line(uint32_t raw, int shift)
{
    int v = (int)((raw >> (16 - shift)) & 0xFFFF);
    return v < LZ_PHASE_LINES + 16 ? v : -1;
}

/* Find the dummy-bit count (the datasheet shows one dummy byte; serial reads of
 * this chip family skip it or shorten it to one clock) for which the samples are
 * a sawtooth of the right height, and measure its period. Samples must be less
 * than half a pass apart, or a pass in between goes unnoticed: if somebody else had
 * the bus for so long, nothing is measured. */
static inline bool lz_phase_calibrate(const uint32_t *raw, const uint32_t *us, int n,
                                      lz_phase_cal_t *out)
{
    static const int8_t shifts[] = { 0, 1, 8, 9 };
    out->period_us = 0;
    for(int i = 1; i < n; i++) if(us[i] - us[i - 1] > LZ_PHASE_PASS_MIN / 2) return false;
    for(unsigned s = 0; s < sizeof shifts; s++) {
        int sh = shifts[s], steps = 0, good = 0, wraps = 0;
        uint32_t sum_dv = 0, sum_dt = 0;
        bool junk = false;
        for(int i = 0; i < n && !junk; i++) junk = lz_phase_line(raw[i], sh) < 0;
        if(junk) continue;
        for(int i = 1; i < n; i++) {
            int dv = lz_phase_line(raw[i], sh) - lz_phase_line(raw[i - 1], sh);
            if(dv < 0) continue;
            sum_dv += (uint32_t)dv; sum_dt += us[i] - us[i - 1];
        }
        if(!sum_dv || !sum_dt) continue;
        float rate = (float)sum_dv / (float)sum_dt;          /* lines per us */
        float first = 0, last = 0;
        for(int i = 1; i < n; i++) {
            int v = lz_phase_line(raw[i], sh), dv = v - lz_phase_line(raw[i - 1], sh);
            if(dv < 0) {
                last = (float)(us[i] - us[0]) - (float)v / rate;   /* when line 0 passed */
                if(!wraps++) first = last;
            } else {
                float off = (float)dv - rate * (float)(us[i] - us[i - 1]);
                steps++;
                if(off > -4 && off < 4) good++;
            }
        }
        if(wraps < 2 || good * 10 < steps * 9) continue;
        float period = (last - first) / (float)(wraps - 1), lines = period * rate;
        if(period < LZ_PHASE_PASS_MIN || period > 30000) continue;
        if(lines < LZ_PHASE_LINES - 20 || lines > LZ_PHASE_LINES + 20) continue;
        out->shift = sh;
        out->period_us = (uint32_t)period;
        return true;
    }
    return false;
}

/* us to wait before starting a write that takes write_us, with the refresh at
 * GSCAN line `line`. 0 almost always. */
static inline uint32_t lz_phase_wait_us(int line, uint32_t period_us, uint32_t write_us)
{
    if(line < 0 || !period_us) return 0;
    /* lines the refresh falls short of (+) or runs over (-) the write's 320: a
     * start with the refresh that far down, or that close to its next pass,
     * makes the two cross */
    int slack = LZ_PHASE_VISIBLE - (int)((uint64_t)write_us * LZ_PHASE_LINES / period_us);
    int lo = (slack < 0 ? slack : 0) - LZ_PHASE_MARGIN;
    int hi = (slack > 0 ? slack : 0) + LZ_PHASE_MARGIN;
    if(hi - lo >= LZ_PHASE_LINES) return 0;       /* write too slow: no free start exists */
    int x = (line - LZ_PHASE_TOP - lo) % LZ_PHASE_LINES;
    if(x < 0) x += LZ_PHASE_LINES;
    return x < hi - lo ? (uint32_t)((uint64_t)(hi - lo - x) * period_us / LZ_PHASE_LINES) : 0;
}
