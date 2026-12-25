/** SD bus speeds, and which one each attempt at the start uses. No hardware in here. */
#pragma once
#include <stdint.h>

#define LZ_SD_N_SPEEDS 3
static const uint8_t LZ_SD_SPEEDS[LZ_SD_N_SPEEDS] = { 20, 10, 4 };     /* MHz */

static inline int lz_sd_speed_index(uint32_t mhz)       /* unknown = the fastest */
{
    for(int i = 0; i < LZ_SD_N_SPEEDS; i++) if(LZ_SD_SPEEDS[i] == mhz) return i;
    return 0;
}

/* The n-th attempt (0, 1, ...), starting with speed `first`: MHz, 0 = give up.
 * Two goes at the first speed, as a card can still be powering up this early, and one
 * at the next. The slowest is the last hope and worked for every card so far: three
 * goes, or four if there is nothing faster to try. */
static inline uint32_t lz_sd_try(uint32_t first, int n)
{
    const int last = LZ_SD_N_SPEEDS - 1, f = lz_sd_speed_index(first);
    for(int k = f; k <= last; k++) {
        int goes = k == last ? (k == f ? 4 : 3) : k == f ? 2 : 1;
        if(n < goes) return LZ_SD_SPEEDS[k];
        n -= goes;
    }
    return 0;
}
