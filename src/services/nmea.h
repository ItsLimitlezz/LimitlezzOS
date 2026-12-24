/** Reads what a GPS sends (NMEA 0183), byte by byte. Knows nothing about ports or time. */
#ifndef LZ_NMEA_H
#define LZ_NMEA_H
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool    fix;
    int32_t lat_i, lon_i;                /* degrees * 1e7 */
    bool    has_alt;
    int32_t alt_m;                       /* above sea level */
    int     sats;                        /* used */
} nmea_fix_t;

typedef struct {
    char     line[100];                  /* a sentence has 82 characters at most; some modules send a few more */
    uint8_t  n;
    bool     in;
    bool     gga;                        /* there are GGA sentences: then RMC adds nothing */
    uint32_t good;                       /* sentences with a right checksum */
    nmea_fix_t now;
} nmea_t;

void nmea_init(nmea_t *p);
bool nmea_byte(nmea_t *p, uint8_t c);    /* true: p->now is news (also that there is no fix) */

#ifdef __cplusplus
}
#endif
#endif
