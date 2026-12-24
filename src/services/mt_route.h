/**
 * What a Meshtastic traceroute packet carries (RouteDiscovery in mesh.proto): the devices it
 * passed and the signal each one heard, on the way there and on the way back.
 * Behaviour as in firmware 2.7.26, independent implementation.
 */
#ifndef LZ_MT_ROUTE_H
#define LZ_MT_ROUTE_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MT_ROUTE_MAX     8               /* devices per direction */
#define MT_ROUTE_UNKNOWN 0xFFFFFFFFu     /* a device that relayed it without adding itself */
#define MT_SNR_UNKNOWN   (-128)
#define MT_ROUTE_BYTES   232             /* longest encoded form */

typedef struct {
    uint32_t node[MT_ROUTE_MAX];
    int8_t   snr[MT_ROUTE_MAX];          /* dB * 4, heard by node[i]; the last one by the device at the end */
    uint8_t  nodes, snrs;
} mt_way_t;
typedef struct { mt_way_t there, back; } mt_route_t;

bool mt_route_decode(const uint8_t *b, int len, mt_route_t *r);      /* false = not to be touched */
int  mt_route_encode(uint8_t *b, int cap, const mt_route_t *r);      /* -1 = no room */

/* The packet reached us after `hops` relays (-1 = unknown): fill up those that did not add
 * themselves, then the signal we heard, and us (`me`, 0 = the way ends here). */
void mt_way_add(mt_way_t *w, int hops, float snr, uint32_t me);

bool mt_route_selftest(void);

#ifdef __cplusplus
}
#endif
#endif
