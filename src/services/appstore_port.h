/**
 * What the App Store needs from the platform. Two implementations:
 * src/appstore_port_tdeck.cpp (Wi-Fi, FreeRTOS, SD) and sim/appstore_port_sim.c.
 * All of it is called on the App Store's own background task unless noted.
 */
#ifndef LZ_APPSTORE_PORT_H
#define LZ_APPSTORE_PORT_H

#include <stdbool.h>
#include <stdint.h>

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
bool lz_port_free_space(uint64_t *bytes);

/* ---- network ---- */
enum { LZ_NET_WAIT = -2, LZ_NET_LOST = -1, LZ_NET_CLOSED = 0 };
enum { LZ_NET_OK, LZ_NET_UNREACHABLE, LZ_NET_UNTRUSTED };

bool  lz_net_online(void);
void *lz_net_open(const char *host, uint16_t port, bool tls, int *result);
bool  lz_net_send(void *net, const char *data, int len);
int   lz_net_recv(void *net, uint8_t *buf, int cap);    /* bytes, or LZ_NET_*; waits 200 ms at most */
void  lz_net_close(void *net);

#ifdef __cplusplus
}
#endif

#endif
