/**
 * What the App Store needs from the platform. Two implementations:
 * src/appstore_port_tdeck.cpp (Wi-Fi, FreeRTOS, SD) and sim/appstore_port_sim.c.
 * All of it is called on the App Store's own background task unless noted.
 */
#ifndef LZ_APPSTORE_PORT_H
#define LZ_APPSTORE_PORT_H

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif
#ifdef LZ_TARGET_SIM
#define CF_REPLACE
#include "../../sim/card_fault.h"      /* a card that fails on demand, for the tests */
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---- task (called on the UI task) ---- */
bool lz_port_run(void (*fn)(void *), void *arg);        /* one at a time */
bool lz_port_memory_ok(void);                           /* room for the task and TLS? */

/* ---- on the task ---- */
void lz_port_breathe(void);         /* after every card access: lets display and radio at the bus */
void lz_port_sleep(uint32_t ms);
void lz_port_stats(uint32_t *stack_left, uint32_t *heap_min);
/* LZ_ROOM_UNKNOWN when only counting would tell: that locks the card for seconds. */
enum { LZ_ROOM_NO_CARD, LZ_ROOM_UNKNOWN, LZ_ROOM_KNOWN };
int  lz_port_room(uint64_t *bytes);

/* FatFs reports a full card as a short write. Afterwards lz_card_full() says why. */
static inline bool lz_port_write(int fd, const void *p, int n)
{
    int k = (int)write(fd, p, (unsigned)n);
    if(k >= 0 && k < n) errno = ENOSPC;
    return k == n;
}
/* EACCES: no room for a new file or folder; EFBIG: how the simulator plays it */
static inline bool lz_card_full(void) { return errno == ENOSPC || errno == EACCES || errno == EFBIG; }

/* ---- network ---- */
enum { LZ_NET_WAIT = -2, LZ_NET_LOST = -1, LZ_NET_CLOSED = 0 };
enum { LZ_NET_OK, LZ_NET_UNREACHABLE, LZ_NET_UNTRUSTED };

bool  lz_net_online(void);
void *lz_net_open(const char *host, uint16_t port, bool tls, int *result);
bool  lz_net_send(void *net, const char *data, int len);
int   lz_net_recv(void *net, uint8_t *buf, int cap);    /* bytes, or LZ_NET_*; waits 200 ms at most */
void  lz_net_close(void *net);

#ifdef LZ_TARGET_SIM
/* a made-up server inside the program, for the tests */
typedef struct {
    void *(*dial)(const char *host, uint16_t port, bool tls, int *result);
    bool  (*say)(void *net, const char *data, int len);
    int   (*hear)(void *net, uint8_t *buf, int cap);
} sim_net_t;
extern const sim_net_t *sim_net;
#endif

#ifdef __cplusplus
}
#endif

#endif
