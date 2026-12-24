/**
 * Meshtastic traceroute: asking for the path to a device, answering when somebody asks for
 * the path to us, and adding ourselves to the traces we relay. As firmware 2.7.26 does it,
 * apart from the channel: see lz_trace_channel(). Nothing of this is kept on the card.
 *
 * All of it runs on the main loop. Used by the radio backend and by the simulator.
 */
#ifndef LZ_MT_TRACE_H
#define LZ_MT_TRACE_H

#include "mesh.h"
#include "mt_route.h"
#include "mtproto.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LZ_TRACE_GAP_MS 30000u           /* between two traces, as in stock */

typedef enum {
    LZ_TRACE_NEVER,                      /* not asked since the start */
    LZ_TRACE_ASKING, LZ_TRACE_DONE, LZ_TRACE_SILENT,
    LZ_TRACE_NOT_SENT, LZ_TRACE_REFUSED, /* it answered, but not with a path */
    LZ_TRACE_MOVED                       /* ended: the preset or the frequency was changed */
} lz_trace_state_t;

typedef enum {
    LZ_TRACE_OK, LZ_TRACE_WAIT,          /* too soon, see lz_trace_wait_s() */
    LZ_TRACE_NO_NODE, LZ_TRACE_NO_CHANNEL, LZ_TRACE_NO_RADIO
} lz_trace_start_t;

/* ---- for the screens and the console ---- */
lz_trace_start_t lz_trace_start(const lz_node_rt *n);
const char *lz_trace_start_text(lz_trace_start_t r);      /* "" for OK */
bool lz_trace_takes_long(void);          /* more than a minute, with a slow preset */
int  lz_trace_wait_s(void);              /* seconds until the next one may start, 0 = now */
lz_trace_state_t lz_trace_get(uint32_t num, mt_route_t *r, uint32_t *when);    /* r, when (epoch): only if DONE; may be NULL */
void lz_trace_name(uint32_t num, char *buf, int n);       /* the name, else the id, else "Unknown device" */
void lz_trace_signal(int8_t snr, char *buf, int n);       /* "6 dB, good" */
void lz_trace_command(char *args, void (*print)(const char *line));            /* "mt trace <args>" */

/* Which channel does a trace of this device go out on? The one its last NodeInfo came on, as in
 * stock. A device we only know from a private channel is asked there and nowhere else: false =
 * that channel is gone, do not send. */
bool lz_trace_channel(const lz_node_rt *n, uint32_t *chan);

/* ---- for the radio backend and the phone link ---- */
uint8_t lz_trace_next_hop(uint32_t to);  /* the neighbour a trace has shown for this device, 0 = none */
void    lz_trace_forget_hop(uint32_t to);

/* A packet that was opened on channel `slot` (not one with the keys). Adds the signal and
 * us to a trace in `d`, before anybody else looks at it. true = d has changed. */
bool lz_trace_on_packet(const mt_frame_t *f, mt_data_t *d, int slot, float snr);
/* Somebody traces us: send the answer (d as lz_trace_on_packet() left it). false = it is no such request, or a broken one. */
bool lz_trace_answer(const mt_frame_t *f, const mt_data_t *d, uint32_t chan);
/* The packet we relay, with d in place of what it carried. Returns the new length; `len` and
 * an untouched frame if that is not possible. */
int  lz_trace_rewrite(uint8_t *frame, int len, int cap, const mt_frame_t *f, const mt_data_t *d, int slot);

void lz_trace_on_tx(uint32_t id, bool sent);
void lz_trace_on_echo(uint32_t id);
void lz_trace_loop(void);

#ifdef __cplusplus
}
#endif
#endif
