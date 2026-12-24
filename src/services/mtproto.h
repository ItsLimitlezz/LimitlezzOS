/**
 * Meshtastic wire protocol codec — header framing, channel hashing, AES-CTR
 * payload crypto, and the minimal protobuf needed for text + node info.
 *
 * Constants (header layout, default PSK, modem preset, channel hash) follow
 * the Meshtastic firmware so LimitlezzOS interoperates with stock devices on
 * the default LongFast channel. See mtproto.c for the authoritative values
 * and the firmware source lines they came from.
 */
#ifndef LZ_MTPROTO_H
#define LZ_MTPROTO_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Meshtastic PortNum (portnums.proto) */
enum {
    MT_PORT_TEXT      = 1,    /* TEXT_MESSAGE_APP   */
    MT_PORT_POSITION  = 3,    /* POSITION_APP       */
    MT_PORT_NODEINFO  = 4,    /* NODEINFO_APP       */
    MT_PORT_ROUTING   = 5,    /* ROUTING_APP (acks) */
    MT_PORT_ADMIN     = 6,    /* ADMIN_APP          */
    MT_PORT_TELEMETRY = 67,   /* TELEMETRY_APP      */
    MT_PORT_TRACEROUTE = 70,  /* TRACEROUTE_APP     */
    MT_PORT_PRIVATE   = 256,  /* PRIVATE_APP: ports go up to 511, never store in 8 bits */
};

/* Routing.Error (mesh.proto) */
enum {
    MT_ROUTE_NONE             = 0,    /* ACK */
    MT_ROUTE_NO_INTERFACE     = 4,
    MT_ROUTE_MAX_RETRANSMIT   = 5,
    MT_ROUTE_NO_CHANNEL       = 6,
    MT_ROUTE_TOO_LARGE        = 7,
    MT_ROUTE_NO_RESPONSE      = 8,
    MT_ROUTE_BAD_REQUEST      = 32,
    MT_ROUTE_NOT_AUTHORIZED   = 33,
    MT_ROUTE_PKI_FAILED       = 34,
    MT_ROUTE_PKI_UNKNOWN_PUBKEY = 35,   /* receiver lacks the sender's key */
    MT_ROUTE_PKI_SEND_NO_KEY  = 39,   /* PKI_SEND_FAIL_PUBLIC_KEY: we lack theirs */
};

#define MT_BROADCAST   0xFFFFFFFFu
#define MT_HEADER_LEN  16
#define MT_LORA_MAX    255        /* largest LoRa frame incl. header */
#define MT_DATA_PAYLOAD_MAX 233   /* Constants.DATA_PAYLOAD_LEN: stock nodes reject longer */
#define MT_HOP_DEFAULT 3
#define MT_NODEINFO_SECS 10800u    /* NodeInfo broadcast period, stock default */

/* Decoded radio frame (header + still-encrypted or already-plain payload) */
typedef struct {
    uint32_t to, from, id;
    uint8_t  flags;          /* raw flags byte */
    uint8_t  channel_hash;
    uint8_t  next_hop, relay_node;
    uint8_t  hop_limit, hop_start;
    bool     want_ack, via_mqtt;
    uint8_t  payload[251];
    uint8_t  plen;
} mt_frame_t;

/* Decoded Data submessage (after decrypt) */
typedef struct {
    uint16_t portnum;
    uint8_t  payload[237];
    uint8_t  plen;
    bool     want_response;  /* decode also honours the bitfield copy of this flag */
    uint32_t dest, source;
    uint32_t request_id;
    uint32_t reply_id, emoji;
    bool     has_bitfield;   /* always sent by firmware >= 2.5; proves hop_start is valid */
    uint8_t  bitfield;       /* bit 0 ok_to_mqtt, bit 1 want_response */
} mt_data_t;

typedef struct {
    bool     has_lat, has_lon, has_alt;
    int32_t  latitude_i, longitude_i;
    int32_t  altitude_m;
    uint32_t time;
    uint8_t  precision_bits, location_source, sats;
} mt_position_t;

typedef struct {
    bool     has_battery, has_voltage, has_uptime;
    uint8_t  battery_level;
    float    voltage;
    uint32_t uptime_s;
    bool     has_temperature, has_humidity, has_pressure;
    float    temperature_c;
    float    humidity_pct;
    float    pressure_hpa;
} mt_telemetry_t;

/* ---- channels ----
 * Slot 0 is the public one (LongFast), 1..7 are private ones the user added. All are on the
 * frequency of slot 0. Whoever wants to send on a private channel keeps its `id`, never its
 * slot: a slot can be given to another channel, and a channel that is gone must not turn
 * into the public one. */
#define MT_CHANNELS      8
#define MT_CHAN_NAME_MAX 11
typedef struct {
    uint32_t id;                         /* 0 = slot is free (slot 0: always 0 and never free) */
    char     name[MT_CHAN_NAME_MAX + 1];
    uint8_t  psk[32];                    /* as given: may be short or empty, see mt_key_expand() */
    uint8_t  psk_len;
} mt_channel_t;

void    mt_set_channel(const char *name, const uint8_t *psk, int psk_len);   /* slot 0 */
uint8_t mt_channel_hash(void);           /* hash of slot 0 */
bool    mt_channel_set(int slot, const mt_channel_t *c);     /* slots 1..7; NULL = free it */
const mt_channel_t *mt_channel_get(int slot);                /* NULL = free or no such slot */
int     mt_channel_slot(uint32_t id);    /* 0 for id 0; -1 = there is no such channel: do not send */
int     mt_channel_hash_at(int slot);    /* -1 = free */
int     mt_key_expand(const uint8_t *psk, int len, uint8_t out[32]);  /* 0 (not encrypted), 16 or 32 */
/* what a channel without a name is called, on the air as well */
#define MT_CHAN_DEFAULT_NAME "LongFast"

/* ---- header (de)serialize ---- */
int  mt_header_write(uint8_t *buf, const mt_frame_t *f);   /* returns bytes written */
bool mt_header_read(const uint8_t *buf, int len, mt_frame_t *f);

/* ---- payload crypto (AES-CTR over the Data protobuf) ---- */
void mt_crypt(uint8_t *data, int len, uint32_t from, uint32_t packet_id);      /* slot 0 */
bool mt_crypt_at(int slot, uint8_t *data, int len, uint32_t from, uint32_t packet_id);  /* false = free slot, data untouched */

/* ---- protobuf Data ---- */
int  mt_data_encode(uint8_t *buf, int cap, const mt_data_t *d);
bool mt_data_decode(const uint8_t *buf, int len, mt_data_t *d);
bool mt_position_decode(const uint8_t *buf, int len, mt_position_t *p);
bool mt_telemetry_decode(const uint8_t *buf, int len, mt_telemetry_t *t);

/* Try every channel with the packet's hash until the content makes sense (two can have the
 * same hash). Returns the slot, -1 = none of ours. `f` stays as it is. */
int  mt_channel_open(const mt_frame_t *f, mt_data_t *d);

/* ---- routing rules shared by the radio backend and the companion ---- */
uint8_t mt_relay_id(uint32_t node_num);   /* header relay/next-hop byte for a node (never 0) */
bool    mt_should_relay(const mt_frame_t *f, uint32_t me);
int     mt_hops_away(const mt_frame_t *f, bool has_bitfield);        /* -1 = unknown */
uint8_t mt_reply_hop_limit(const mt_frame_t *f, bool has_bitfield);  /* hop limit for an ack/reply */
bool    mt_port_uses_pki(uint16_t portnum);  /* may a DM on this port be PKI encrypted? */
int     mt_routing_encode(uint8_t *buf, int cap, int error);         /* Routing{error_reason} */
int     mt_routing_error(const uint8_t *buf, int len);  /* error_reason; 0 = ACK, -1 = malformed */

/* convenience: build a full TX frame for a text message */
int  mt_build_text(uint8_t *out, int cap, uint32_t from, uint32_t to,
                   uint32_t id, uint8_t hop_limit, bool want_ack, const char *text);
int  mt_build_text_at(int slot, uint8_t *out, int cap, uint32_t from, uint32_t to,
                      uint32_t id, uint8_t hop_limit, bool want_ack, const char *text);

#ifdef __cplusplus
}
#endif

#endif
