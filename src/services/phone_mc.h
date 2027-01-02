/**
 * The official MeshCore app on a phone: its "companion protocol", as in MeshCore's own
 * companion firmware v1.19.0 (examples/companion_radio, docs/companion_protocol.md there).
 * One Bluetooth packet is one message: [code:1][fields, little-endian]. The app asks, we
 * answer once; what happens in the meantime is pushed (codes from 0x80 on).
 *
 * This is the conversation only. The link, with the pairing, is in mt_companion.cpp, and
 * what goes on the air in backend_sx1262.cpp. Main loop only, all of it.
 *
 * What the T-Deck does not have (private MeshCore channels, routes the user sets, another
 * frequency, region scopes...) is refused, never accepted and ignored.
 */
#ifndef LZ_PHONE_MC_H
#define LZ_PHONE_MC_H

#include <stdbool.h>
#include <stdint.h>
#include "mcproto.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LZ_MCP_FRAME   176        /* the longest message, either way (MAX_FRAME_SIZE) */
#define LZ_MCP_VERSION 12         /* FIRMWARE_VER_CODE: what we can do up to there, or refuse */

/* ---- called by the link ---- */
bool lz_mcp_start(void);          /* Bluetooth is for this app now: from here on messages are kept for it. false = no memory */
void lz_mcp_link(bool up);        /* a paired phone is there, or gone */
bool lz_mcp_frame(const uint8_t *b, int len);     /* from the app. false = not yet, a key is being worked out: the same again in the next pass */
void lz_mcp_poll(void);           /* each pass: the contact list, in pieces */
int  lz_mcp_waiting(void);        /* messages the app has not fetched */

/* ---- the link's side ---- */
int  lz_mc_link_room(void);       /* so many messages it still takes, 0 = also when nobody is there */
bool lz_mc_link_send(const uint8_t *b, int len);

/* ---- called by the radio ---- */
void lz_mcp_on_dm(const uint8_t pub[32], const mc_dm_msg_t *m, const mc_pkt_t *p, float snr);
void lz_mcp_on_public(const mc_group_msg_t *m, const mc_pkt_t *p, float snr);
void lz_mcp_on_ack(const uint8_t ack4[4], uint32_t trip_ms);
void lz_mcp_on_response(const uint8_t pub[32], uint32_t tag, const uint8_t *data, int len);
void lz_mcp_on_advert(const uint8_t pub[32]);
void lz_mcp_on_raw(const uint8_t *b, int len, float snr, int rssi);      /* everything we hear, for its packet log */

#ifdef __cplusplus
}
#endif
#endif
