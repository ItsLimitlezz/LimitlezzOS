/**
 * Which phone may talk to the companion over Bluetooth. A link counts for nothing until the
 * phone was paired with the PIN from our screen, or proves that it was before. Only the
 * rules, no Bluetooth: mt_companion.cpp calls these from the NimBLE task and the main loop,
 * under its lock.
 */
#ifndef LZ_MT_PAIR_H
#define LZ_MT_PAIR_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MT_PAIR_WAIT_MS  60000u   /* so long a phone may stay without proof, and again once the PIN is shown */
#define MT_PAIR_QUIET_AT 3        /* after so many failures in a row the PIN no longer wakes the screen */

typedef enum { MT_PAIR_NONE, MT_PAIR_PHONE, MT_PAIR_PIN, MT_PAIR_OPEN } mt_pair_at_t;
typedef struct {
    mt_pair_at_t at;              /* no phone / one is there / the PIN is on the screen / it may talk */
    uint16_t conn;
    uint32_t since;
    uint32_t pin;                 /* 100000-999999 while it is to be shown, else 0 */
    uint8_t  fails;               /* in a row */
} mt_pair_t;

void     mt_pair_reset(mt_pair_t *p);                                        /* Bluetooth is switched on or off */
bool     mt_pair_connected(mt_pair_t *p, uint16_t conn, uint32_t now);       /* false: there is one already, hang up */
uint32_t mt_pair_show(mt_pair_t *p, uint32_t random, uint32_t now);          /* the PIN for this pairing */
bool     mt_pair_done(mt_pair_t *p, uint16_t conn, bool encrypted, bool authenticated);     /* false: hang up */
bool     mt_pair_gone(mt_pair_t *p, uint16_t conn);                          /* false: it was not the one we serve */
bool     mt_pair_late(const mt_pair_t *p, uint32_t now);                     /* hang up */
bool     mt_pair_open(const mt_pair_t *p, uint16_t conn);                    /* may this one read and write? */
bool     mt_pair_wakes(const mt_pair_t *p);

#ifdef __cplusplus
}
#endif
#endif
