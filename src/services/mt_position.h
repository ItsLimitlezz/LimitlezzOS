/**
 * Where we are, and who may know it: the own position (from a GPS, the phone app, or typed
 * in), and for each Meshtastic channel how precisely it is shared there. Off until the user
 * turns it on. File on the card: mt_pos.cfg.
 *
 * lz_pos_gate() is the one place that decides whether a position leaves the device: every
 * Meshtastic packet we write goes through it as the last step, whoever made it. Intervals
 * and rounding are those of firmware 2.7.26.
 *
 * Coordinates must not get into the log, the debug trace or the console, except with the
 * command `mt position`.
 */
#ifndef LZ_MT_POSITION_H
#define LZ_MT_POSITION_H

#include "mesh.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { LZ_POS_NONE, LZ_POS_GPS, LZ_POS_PHONE, LZ_POS_TYPED } lz_pos_src_t;

typedef struct {
    lz_pos_src_t src;
    int32_t  lat_i, lon_i;               /* degrees * 1e7 */
    bool     has_alt;
    int32_t  alt_m;                      /* above sea level */
    uint8_t  sats;                       /* GPS: satellites used */
    bool     old;                        /* from before the last restart: only shown, never sent */
    uint32_t at_ms;                      /* lz_tick_ms(), if not old */
    uint32_t epoch;                      /* 0 = the clock was not set */
} lz_pos_t;

typedef enum {
    LZ_POS_OK,
    LZ_POS_BAD_TEXT,                     /* not "latitude, longitude" */
    LZ_POS_NO_CHANNEL,
    LZ_POS_HELD,                         /* the file cannot be read, or there is no card: nothing is shared */
    LZ_POS_CARD,                         /* could not be saved: nothing was turned on */
    LZ_POS_CARD_LATER,                   /* done, but not saved yet: it is tried again */
} lz_pos_result_t;
const char *lz_pos_result_text(lz_pos_result_t r);

/* ---- the own position ---- */
void lz_pos_load(bool start);            /* at the start (after the channels), and when the card can be read again */
bool lz_pos_ready(void);                 /* false: what is shared is not known (card trouble), so nothing is */
bool lz_pos_get(lz_pos_t *out);          /* the one in use. A typed place comes first, as a fixed position does in 2.7.26 */
void lz_pos_from_gps(int32_t lat_i, int32_t lon_i, bool has_alt, int32_t alt_m, int sats);
void lz_pos_gps_off(void);               /* switched off: what it said is forgotten */
void lz_pos_from_phone(int32_t lat_i, int32_t lon_i, bool has_alt, int32_t alt_m);
lz_pos_result_t lz_pos_type(const char *text);           /* "47.3769, 8.5417", as map apps copy it */
lz_pos_result_t lz_pos_forget(void);     /* all of it; the sharing settings stay */
const char *lz_pos_age(const lz_pos_t *p, char *buf, size_t n);     /* "now", "12 min ago" */

/* ---- sharing ----
 * chan: mt_channel_t.id, 0 = the public one. bits: precision_bits of the protocol, 0 = off, 32 = exact. */
#define LZ_POS_EXACT 32
int  lz_pos_share(uint32_t chan);        /* what goes out there now */
int  lz_pos_share_max(uint32_t chan);    /* 0 = no such channel. Never exact where anyone can have the key */
lz_pos_result_t lz_pos_share_set(uint32_t chan, int bits);          /* only when the user asks for it. More than allowed: the most */
bool lz_pos_shared(void);                /* on any channel */
const char *lz_pos_share_text(int bits, char *buf, size_t n);       /* "Off", "About 3 km", "Exact" */

/* ---- for the phone app (mt_companion.cpp, mt_api.c, mt_admin.c) ---- */
lz_pos_result_t lz_pos_fix(int32_t lat_i, int32_t lon_i, bool has_alt, int32_t alt_m);     /* set_fixed_position: same as typed in */
bool lz_pos_place_ok(int64_t lat_i, int64_t lon_i);
lz_pos_result_t lz_pos_unfix(void);      /* remove_fixed_position */
/* Several settings at once, all or none: keep how it is, and go back to it if the rest fails */
typedef struct { struct { uint32_t id; uint8_t bits; } share[8]; int n; lz_pos_t typed; } lz_pos_undo_t;
void lz_pos_keep(lz_pos_undo_t *u);
void lz_pos_undo(const lz_pos_undo_t *u);
int  lz_pos_packet(uint8_t *buf, int cap, int bits);     /* a Position message; 0 = none */

/* ---- sending ---- */
void lz_pos_poll(void);
void lz_pos_flush(void);                 /* before a restart */
/* The last step before a packet of ours goes out. Changes the position in it to what this
 * channel may know. false = it must not be sent. */
bool lz_pos_gate(lz_mt_packet_t *p);
bool lz_pos_kept(const lz_mt_packet_t *p);               /* the gate refused it */
bool lz_pos_inside(const lz_mt_packet_t *p);             /* after the gate: there is one in it, or can be */
/* Another node asks where we are. 1 = answered, 0 = not again so soon, -1 = we do not say */
int  lz_pos_asked(uint32_t from, uint32_t id, uint32_t chan, int hops);
void lz_pos_chan_changed(void);          /* the table of channels changed: who is gone gets nothing if it comes back */

int32_t lz_pos_round(int32_t coord, int bits);
float    lz_pos_error_m(int bits);       /* a rounded position is off by this much at most, each way */

/* ---- the others ---- */
float lz_pos_metres(int32_t lat1, int32_t lon1, int32_t lat2, int32_t lon2);
/* "4.2 km, north-east". False: they or we have no position */
bool  lz_pos_to(const lz_node_rt *n, char *buf, size_t cap);
bool  lz_pos_to_short(const lz_node_rt *n, char *buf, size_t cap);      /* "4.2 km", for lists */
const char *lz_pos_within(const lz_node_rt *n, char *buf, size_t cap);  /* "within about 3 km", "exact", "" = not known */

void lz_pos_command(void (*print)(const char *line));    /* `mt position` */

/* in the backend */
enum { LZ_WITHDRAW_CHANNEL, LZ_WITHDRAW_REGULAR, LZ_WITHDRAW_ALL };
int  lz_backend_withdraw_position(uint32_t chan, int what);  /* positions not sent yet are dropped: those on this channel,
                                                              * our regular ones on any, or all */
int  lz_backend_mt_busy_pct(void);       /* how much of the last minute the channel was in use */
void lz_backend_mt_speed(int *sf, float *bw_khz);
void lz_mtc_own_position(const lz_mt_packet_t *p);           /* it was sent: the phone app shows it, too */

#ifdef __cplusplus
}
#endif
#endif
