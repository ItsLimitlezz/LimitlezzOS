/**
 * Minimal MeshCore wire codec — enough to recognize MeshCore packets on the
 * air and decode ADVERT packets (which are signed but NOT encrypted, so they
 * carry a node's public key, type, and name in the clear).
 *
 * Constants + layout verified against meshcore-dev/MeshCore (src/Packet.cpp,
 * src/Mesh.h, src/helpers/AdvertDataHelpers.cpp), 2026-06; re-synced with
 * companion/repeater v1.19.0 (2026-12): UTF-8 text/padding validation, UTF-8
 * safe advert names, group-text type check, TXT_TYPE_CLI_COMMAND, encrypted
 * PATH decode, block-aligned MAC-then-decrypt, null-key sink guard.
 *   on-air: [header][transport_codes(4 if route 0/3)][path_len][path][payload]
 *   header: route(bits0-1) | payload_type(bits2-5) | version(bits6-7)
 *   ADVERT payload: pubkey[32] timestamp[4 LE] signature[64] app_data[<=32]
 *   app_data: flags[1] [latlon 8 if 0x10] [feat1 2 if 0x20] [feat2 2 if 0x40]
 *             [name rest if 0x80];  type = flags & 0x0F
 */
#ifndef LZ_MCPROTO_H
#define LZ_MCPROTO_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MC_ROUTE_MASK             0x03
#define MC_TYPE_SHIFT             2
#define MC_TYPE_MASK              0x0F
#define MC_VER_SHIFT              6

#define MC_ROUTE_TRANSPORT_FLOOD  0x00
#define MC_ROUTE_FLOOD            0x01
#define MC_ROUTE_DIRECT           0x02
#define MC_ROUTE_TRANSPORT_DIRECT 0x03

#define MC_PAYLOAD_REQ            0x00
#define MC_PAYLOAD_RESPONSE       0x01
#define MC_PAYLOAD_TXT_MSG        0x02
#define MC_PAYLOAD_ACK            0x03
#define MC_PAYLOAD_ADVERT         0x04
#define MC_PAYLOAD_GRP_TXT        0x05
#define MC_PAYLOAD_GRP_DATA       0x06
#define MC_PAYLOAD_ANON_REQ       0x07
#define MC_PAYLOAD_PATH           0x08
#define MC_PAYLOAD_TRACE          0x09
#define MC_PAYLOAD_MULTIPART      0x0A
#define MC_PAYLOAD_CONTROL        0x0B
#define MC_PAYLOAD_RAW_CUSTOM     0x0F

#define MC_MAX_PATH_SIZE          64
#define MC_MAX_ADVERT_DATA_SIZE   32

#define MC_ADV_TYPE_CHAT          1
#define MC_ADV_TYPE_REPEATER      2
#define MC_ADV_TYPE_ROOM          3
#define MC_ADV_TYPE_SENSOR        4

typedef struct {
    uint8_t        route_type;
    uint8_t        payload_type;
    uint8_t        version;
    uint32_t       relay;       /* flooded: the repeater we have this copy from, its ID = the first 1-3 bytes of its key; 0 = the sender itself */
    uint8_t        path_len;    /* as sent: bits0-5 hash count, bits6-7 (hash size - 1) */
    const uint8_t *payload;
    int            payload_len;
} mc_pkt_t;

typedef struct {
    uint8_t  pubkey[32];
    uint32_t timestamp;
    int      adv_type;          /* MC_ADV_TYPE_* */
    bool     has_name;
    char     name[32];
} mc_advert_t;

/* a decoded group/channel text message (GRP_TXT) */
typedef struct {
    uint32_t timestamp;
    uint8_t  flags;
    char     sender[32];        /* parsed from "sender: text"; empty if absent */
    char     text[176];
} mc_group_msg_t;

/* The default "Public" channel: 16-byte AES-128 secret (PSK izOH6cXN6mrJ5e26oRXNcg==)
 * and its packet channel-hash = SHA256(secret)[0]. */
extern const uint8_t MC_PUBLIC_SECRET[16];
#define MC_PUBLIC_CHANNEL_HASH 0x11

/* a decoded direct message (TXT_MSG). Unlike GRP_TXT, the plaintext carries no
 * sender name — the sender is identified by src_hash + the matched contact. */
typedef struct {
    uint32_t timestamp;
    uint8_t  txt_type;          /* 0 PLAIN, 1 CLI_DATA, 2 SIGNED_PLAIN, 3 CLI_COMMAND */
    uint8_t  attempt;
    uint8_t  src_hash;          /* first byte of sender's pubkey */
    uint8_t  sender_prefix[4];  /* SIGNED_PLAIN only: first 4 bytes of the signer pubkey */
    char     text[176];
} mc_dm_msg_t;

#define MC_TXT_TYPE_PLAIN        0
#define MC_TXT_TYPE_CLI_DATA     1
#define MC_TXT_TYPE_SIGNED_PLAIN 2
#define MC_TXT_TYPE_CLI_COMMAND  3   /* v1.18+: explicit remote CLI command (no ack, not chat) */

/* a decoded returned-path packet (PATH). Sent by a peer that received our FLOOD
 * DM: it carries the route back to them, and usually our ACK as 'extra'. */
typedef struct {
    uint8_t  dest_hash;
    uint8_t  src_hash;
    uint8_t  path_len;          /* encoded: bits0-5 hash count, bits6-7 (hash size - 1) */
    uint8_t  path[MC_MAX_PATH_SIZE];
    int      path_bytes;        /* hash_count * hash_size */
    uint8_t  extra_type;        /* MC_PAYLOAD_ACK when it carries an ACK; 0xFF = none (dummy) */
    uint8_t  extra[176];        /* an answer to a flooded request is as long as a RESPONSE */
    int      extra_len;
} mc_path_msg_t;

/* parse the on-air framing; false if the header/path are malformed */
bool mc_parse(const uint8_t *buf, int len, mc_pkt_t *out);
/* how long the IDs are that repeaters add to the path of this flood of ours: mode + 1 bytes, as in
 * MeshCore's path.hash.mode. Leaves other frames alone, as a direct one without a path goes no further. */
void mc_set_path_mode(uint8_t *frame, int mode);
/* tells packets apart and is the same for every copy of one, whatever way it came; never 0 */
uint32_t mc_payload_hash(const mc_pkt_t *p);
/* decode an ADVERT packet's identity + name; false if not an advert/too short */
bool mc_advert_decode(const mc_pkt_t *p, mc_advert_t *out);
/* the channel-hash byte a GRP_TXT/GRP_DATA payload is tagged with (payload[0]) */
uint8_t mc_group_channel_hash(const mc_pkt_t *p);
/* decode a GRP_TXT payload with a 16-byte channel secret: verify the MAC and
 * AES-128-ECB decrypt. false if not a group text, malformed, or MAC mismatch. */
bool mc_group_decode(const mc_pkt_t *p, const uint8_t secret16[16], mc_group_msg_t *out);
/* build a GRP_TXT on-air frame (FLOOD route, path_len 0). Returns length or -1. */
int  mc_group_encode(uint8_t *frame, int cap, const uint8_t secret16[16],
                     uint32_t timestamp, const char *sender, const char *text);

/* ---- direct messages (TXT_MSG). shared32 = X25519 ECDH secret (mc_ed25519_dh).
 * AES-128 key = shared32[0..15]; HMAC key = the full 32B (NOT zero-padded). ---- */
/* the 4-byte delivery checksum = SHA256( [ts:4][typebyte:1][text, no NUL] || sender_pub[32] )[:4] */
void mc_dm_ack4(uint8_t out4[4], uint32_t timestamp, uint8_t type_byte,
                const char *text, const uint8_t sender_pub[32]);
/* ACK for a SIGNED_PLAIN DM: SHA256([ts:4][typebyte][prefix:4][text] || self_pub[32])[:4] */
void mc_dm_ack4_signed(uint8_t out4[4], uint32_t timestamp, uint8_t type_byte,
                       const uint8_t prefix4[4], const char *text, const uint8_t self_pub[32]);
/* decode a TXT_MSG payload: verify MAC + AES-128-ECB decrypt. false if not a DM,
 * malformed, wrong payload version, or MAC mismatch (=> wrong peer/channel). */
bool mc_dm_decode(const mc_pkt_t *p, const uint8_t shared32[32], mc_dm_msg_t *out);
/* build a TXT_MSG frame (FLOOD route, path_len 0). Returns length or -1, and
 * writes the 4-byte expected-ACK so the sender can match the peer's reply.
 * attempt: only 2 bits of it fit in the type byte; from 4 on it also follows the text, so that
 * each try is another packet for the repeaters. */
int  mc_dm_encode(uint8_t *frame, int cap, const uint8_t shared32[32],
                  uint8_t dest_hash, uint8_t src_hash, uint32_t timestamp,
                  uint8_t txt_type, uint8_t attempt, const char *text,
                  const uint8_t sender_pub[32], uint8_t out_ack4[4]);
/* decode a PATH payload ([dest_hash:1][src_hash:1][mac:2][ciphertext]) with
 * the per-peer shared secret: verify MAC + decrypt, then parse
 * [path_len:1][path:hash_size*count][extra_type:1][extra...]. false if not a
 * PATH, malformed, MAC mismatch, or path_len invalid (mc_path_len_valid). */
bool mc_path_decode(const mc_pkt_t *p, const uint8_t shared32[32], mc_path_msg_t *out);

/* MeshCore Packet::isValidPathLen: hash size 4 is reserved, count*size <= 64 */
bool mc_path_len_valid(uint8_t path_len);

/* UTF8Helpers::validUtf8PrefixLength: the longest prefix of `text` (stopping
 * at NUL) that is complete, well-formed UTF-8 and at most max_bytes long. */
int  mc_utf8_prefix_len(const char *text, int max_bytes);

/* UTF8Helpers::isValidUtf8TextAndPadding: data[0..len) is well-formed UTF-8
 * text (no control chars except \t \n \r), optionally followed by a NUL, at
 * most one "extended attempt" byte (>=4, !=0xFF) right after the NUL, then
 * only zero padding. */
bool mc_utf8_text_valid(const uint8_t *data, int len);

/* true if all n bytes are zero (an all-zero pubkey/secret is a null-key sink) */
bool mc_is_zeroes(const uint8_t *buf, int n);

/* ---- remote admin: log in to a repeater / room server, then send CLI text ----
 * Login is an ANON_REQ (the server doesn't know us yet, so our full pubkey
 * travels in clear):  [dest_hash:1][sender_pub:32][mac:2][ciphertext]
 * plaintext = [ts:4 LE] (room only: [sync_since:4 LE]) [password, <=15 bytes],
 * zero-padded to 16. The server answers with a RESPONSE (or a PATH whose extra
 * is a RESPONSE):  [dest_hash:1][src_hash:1][mac:2][ciphertext], plaintext =
 * [tag:4 LE][data...]. A login reply's data = [code][keepalive][is_admin][perms]...
 * Commands go as a TXT_MSG with txt_type CLI_DATA; the reply comes back the same way. */
#define MC_RESP_SERVER_LOGIN_OK  0
#define MC_MAX_PASSWORD          15

typedef struct {
    uint8_t  dest_hash;
    uint8_t  src_hash;
    uint32_t tag;               /* first 4 plaintext bytes (server timestamp / request tag) */
    uint8_t  data[176];         /* plaintext after the tag, zero padding included */
    int      data_len;
} mc_response_t;

/* build an ANON_REQ login frame (FLOOD route, path_len 0). password is cut to
 * 15 bytes. Returns frame length or -1. */
int  mc_login_encode(uint8_t *frame, int cap, const uint8_t shared32[32],
                     uint8_t dest_hash, const uint8_t sender_pub[32], uint32_t ts,
                     bool room, uint32_t sync_since, const char *password);
/* build a REQ frame (FLOOD route, path_len 0): data = [type][...], answered by a RESPONSE with our tag. Returns length or -1. */
int  mc_request_encode(uint8_t *frame, int cap, const uint8_t shared32[32],
                       uint8_t dest_hash, uint8_t src_hash, uint32_t tag,
                       const uint8_t *data, int data_len);
/* build a RESPONSE frame (FLOOD route, path_len 0) — used by tests/sim. Returns length or -1. */
int  mc_response_encode(uint8_t *frame, int cap, const uint8_t shared32[32],
                        uint8_t dest_hash, uint8_t src_hash, uint32_t tag,
                        const uint8_t *data, int data_len);
/* decode a RESPONSE payload: MAC check, then decrypt. false if not a RESPONSE,
 * ciphertext not a non-zero multiple of 16 or > 176 bytes, or MAC mismatch. */
bool mc_response_decode(const mc_pkt_t *p, const uint8_t shared32[32], mc_response_t *out);
/* data = response bytes AFTER the 4-byte tag. true if it is a login success;
 * fills is_admin / perms when given (false / 0 if the reply is too short). */
bool mc_login_reply_ok(const uint8_t *data, int len, bool *is_admin, uint8_t *perms);

/* human label for a payload type (for diagnostics) */
const char *mc_type_name(uint8_t payload_type);

#ifdef __cplusplus
}
#endif

#endif
