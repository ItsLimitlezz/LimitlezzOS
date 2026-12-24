/**
 * Meshtastic client API messages (FromRadio / ToRadio / AdminMessage).
 *
 * Portable half of the companion bridge: builds and parses the protobufs the
 * phone apps exchange with a radio, with no transport or hardware access, so the
 * simulator selftest can check it against the official definitions.
 * mt_companion.cpp adds USB/BLE framing and talks to the radio.
 *
 * Written from meshtastic/protobufs (the revision used by firmware 2.7.26).
 */
#ifndef LZ_MT_API_H
#define LZ_MT_API_H

#include "mesh.h"
#include "mtproto.h"
#include "mt_position.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Firmware line whose client API behaviour we implement. The last part is ours,
 * not an official build hash. Before raising this, check what the apps switch on
 * at the new version (Android Capabilities.kt, iOS checkIsVersionSupported). */
#define MT_API_FW_VERSION      "2.7.26.limitlezz"
#define MT_API_MIN_APP_VERSION 30200u     /* same value stock 2.7.26 sends */
#define MT_API_PIO_ENV         "tdeck"    /* not stock "t-deck": apps must not offer that image */
#define MT_API_HW_TDECK        50
#define MT_API_FRAME_MAX       512        /* largest FromRadio / ToRadio */
#define MT_API_QUEUE_LEN       12         /* transmit queue size in backend_sx1262.cpp */

/* want_config_id values with a special meaning; anything else = everything */
#define MT_API_NONCE_CONFIG    69420u     /* all but the other nodes */
#define MT_API_NONCE_NODES     69421u     /* only the node database  */

typedef struct {
    uint32_t       num;
    const char    *long_name, *short_name;
    const uint8_t *pubkey;                /* 32 bytes, or NULL */
    uint32_t       now;                   /* epoch seconds */
    int            batt;                  /* percent, -1 = unknown, 101 = on external power */
    float          voltage;               /* 0 = unknown */
    uint32_t       uptime_s;
    uint32_t       nodeinfo_secs;         /* our NodeInfo broadcast period */
    bool           tell_position;         /* this app may see where we are */
    uint8_t        session_key[8];        /* echoed by apps in later admin messages */
} mt_api_self_t;

/* ---- config sync: call until it returns 0, one FromRadio per call ---- */
typedef struct { uint32_t nonce; int step; int node; } mt_api_sync_t;
void mt_api_sync_start(mt_api_sync_t *s, uint32_t nonce);
int  mt_api_sync_next(mt_api_sync_t *s, uint32_t frame_id, const mt_api_self_t *self,
                      const lz_node_rt *nodes, int node_count,
                      uint8_t *out, int cap);          /* length, 0 = finished, -1 = error */

/* ---- MeshPacket ---- */
typedef struct {
    uint32_t from, to, id;
    uint8_t  channel, hop_limit, hop_start, next_hop, relay_node;
    bool     want_ack, via_mqtt, pki;
    bool     over_lora;
    uint32_t rx_time;
    float    snr;
    int      rssi;
    const uint8_t *pubkey;                /* sender key of a PKI packet, or NULL */
    bool     has_data;                    /* decoded Data present */
    mt_data_t data;
} mt_api_packet_t;

/* Which channel does the app mean by this number? false = none, or not the one it was told
 * about: do not send. id 0 = LongFast. */
bool mt_api_channel(int index, uint32_t *id);
bool mt_api_channels_changed(void);       /* since the last call: the app has to read them again */
/* The app writes channel `index` with this position precision (0 = off). Changes the sharing
 * only if it differs from what the app was told, so that an app that writes back an old copy,
 * or a channel that is new to it, never turns anything on. Limits as in lz_pos_share_set(). */
lz_pos_result_t mt_api_channel_position(int index, uint32_t bits);

int mt_api_packet(uint32_t frame_id, const mt_api_packet_t *p, uint8_t *out, int cap);
int mt_api_queue_status(uint32_t frame_id, int res, int free_slots, uint32_t packet_id,
                        uint8_t *out, int cap);
int mt_api_rebooted(uint32_t frame_id, uint8_t *out, int cap);

/* ---- ToRadio ---- */
enum { MT_TORADIO_NONE = 0, MT_TORADIO_PACKET, MT_TORADIO_WANT_CONFIG,
       MT_TORADIO_DISCONNECT, MT_TORADIO_HEARTBEAT };
typedef struct {
    int             kind;                 /* MT_TORADIO_* */
    uint32_t        nonce;                /* want_config_id or heartbeat nonce */
    mt_api_packet_t packet;
} mt_api_toradio_t;
bool mt_api_toradio(const uint8_t *buf, int len, mt_api_toradio_t *out);  /* false = malformed */

/* ---- requests the app addresses to this radio itself ---- */
typedef struct {
    int      error;                       /* Routing.Error for the request's ack */
    bool     has_reply;                   /* reply holds the answer */
    mt_data_t reply;
    uint32_t set_time;                    /* non-zero: set the clock */
    uint32_t favorite;                    /* non-zero: node to mark as contact */
    uint32_t toggle_mute;                 /* non-zero: node whose chat to (un)mute */
} mt_api_local_t;
void mt_api_local_request(const mt_api_self_t *self, const mt_data_t *req, mt_api_local_t *out);

#ifdef __cplusplus
}
#endif
#endif
