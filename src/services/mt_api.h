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
    uint8_t        tx_dbm;                /* transmit power */
    bool           clock24;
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
/* The app wrote this channel, so that is what it believes now; `ok` false: something we did not take. */
void mt_api_channel_written(int index, uint32_t id, bool ok);
bool mt_api_channels_wrong(void);         /* it wrote some, and believes something else than what is there */
/* The app writes channel `index` with this position precision (0 = off). Changes the sharing
 * only if it differs from what the app was told, so that an app that writes back an old copy,
 * or a channel that is new to it, never turns anything on. Limits as in lz_pos_share_set(). */
lz_pos_result_t mt_api_channel_position(int index, uint32_t bits);

int mt_api_packet(uint32_t frame_id, const mt_api_packet_t *p, uint8_t *out, int cap);
int mt_api_queue_status(uint32_t frame_id, int res, int free_slots, uint32_t packet_id,
                        uint8_t *out, int cap);
/* a short warning the app shows to its user, about its packet `packet_id` */
int mt_api_warning(uint32_t frame_id, uint32_t packet_id, uint32_t now, const char *message, uint8_t *out, int cap);
int mt_api_rebooted(uint32_t frame_id, uint8_t *out, int cap);
int mt_api_notice(uint32_t frame_id, uint32_t reply_id, uint32_t now, const char *text, uint8_t *out, int cap);  /* the app shows it */

/* One part of the config sync by itself, to tell the app what is in force now */
#define MT_API_CONFIGS       10           /* sections of Config, 1.. */
#define MT_API_MODULES       13
#define MT_SHOW_OWNER        (1ull)
#define MT_SHOW_CONFIG(n)    (1ull << (n))
#define MT_SHOW_MODULE(n)    (1ull << (32 + (n)))
int mt_api_show(uint32_t frame_id, uint64_t one, const mt_api_self_t *self, uint8_t *out, int cap);  /* 0 = there is no such part */
int mt_api_section(int which, const mt_api_self_t *self, uint8_t *out, int cap);     /* 0 = our User, 1.. = the content of a Config section */

/* ---- reading a message field by field ---- */
typedef struct { int field, wire; uint64_t v; const uint8_t *p; } mt_api_field_t;    /* v = the number, or p + v bytes for wire 2 */
bool mt_api_field(const uint8_t *b, int len, int *pos, mt_api_field_t *f);           /* false = malformed */
bool mt_api_text_ok(const uint8_t *s, int len);                                      /* valid UTF-8 without control characters */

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
    bool     change;                      /* no question: the request is one for mt_admin.c */
} mt_api_local_t;
void mt_api_local_request(const mt_api_self_t *self, const mt_data_t *req, mt_api_local_t *out);

#ifdef __cplusplus
}
#endif
#endif
