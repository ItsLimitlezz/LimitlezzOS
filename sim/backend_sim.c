/**
 * Simulated radio backend for the desktop simulator.
 *
 * This is the thin firmware<->backend contract layer (mesh.h). All the real
 * work — a virtual mesh of Meshtastic + MeshCore peers, REAL frame building
 * and decoding through the same path as the SX1262 driver, loopback ACKs,
 * auto-replies, ambient traffic and the TDM gate — lives in sim_radio.c.
 *
 * No real RF: outbound text is routed to the addressed virtual peer, ACKed and
 * sometimes answered, so the UI exercises the full receive pipeline (decode,
 * store append, unread bump, thread reorder, dedup, self-echo, delivery status)
 * exactly as it will on hardware.
 */
#include "../src/services/mt_preset.h"
#include "../src/services/mesh.h"
#include "../src/services/mt_position.h"
#include "sim_radio.h"
#include <stdio.h>
#include <stdint.h>
#include <string.h>

void lz_backend_init(void) { sim_radio_init(); }

void lz_backend_loop(void) { sim_radio_loop(); }

static bool g_sim_mute;                          /* tests: sent, but nobody answers */
static int  g_sim_sends;
static uint32_t g_sim_last_id;
void sim_backend_mute(bool on) { g_sim_mute = on; g_sim_sends = 0; }
int  sim_backend_sends(uint32_t *last_id) { if(last_id) *last_id = g_sim_last_id; return g_sim_sends; }
lz_mt_packet_t sim_sent_pos;                     /* the last position that went out, for tests */
int sim_pos_sends, sim_pos_withdrawn[3], sim_busy_pct;
bool lz_backend_send(lz_mt_packet_t *p)
{
    if(!lz_pos_gate(p)) return false;
    if(p->portnum == 3) { sim_sent_pos = *p; sim_pos_sends++; }
    g_sim_sends++; g_sim_last_id = p->id;
    lz_core_on_tx_sent(p->id);
    return g_sim_mute ? true : sim_radio_send(p);
}

int  lz_backend_withdraw_position(uint32_t chan, int what) { (void)chan; sim_pos_withdrawn[what]++; return 0; }
int  lz_backend_mt_busy_pct(void) { return sim_busy_pct; }
void lz_backend_mt_speed(int *sf, float *bw_khz) { *sf = mt_radio().p->sf; *bw_khz = mt_radio().p->khz; }
void lz_mtc_own_position(const lz_mt_packet_t *p) { (void)p; }
void lz_mtc_radio_moved(void) {}

void lz_backend_stats(lz_radio_stats_t *out) { sim_radio_stats(out); }

void lz_backend_set_tx_power(int dbm) { (void)dbm; }   /* no real radio in the sim */
int sim_mc_path = -1;                                  /* what Settings told the radio */
void lz_backend_set_mc_path(int mode) { sim_mc_path = mode; }
void lz_backend_set_mt_radio(void) { mt_air_name_use(mt_radio().p); }      /* the device's does it between two frames */

void lz_backend_set_networks(bool mt, bool mc) { sim_radio_set_networks(mt, mc); }

void lz_backend_set_airtime(int mode) { sim_radio_set_airtime(mode); }

void lz_backend_request_nodeinfo(uint32_t to) { (void)to; }   /* no radio in the sim */
void lz_backend_nodeinfo_ping(void) {}

bool lz_backend_mc_advert_now(bool flood) { return sim_radio_mc_advert_now(flood); }

void lz_backend_mc_addr(char *buf, int n) { snprintf(buf, n, "MC-1ec77175"); }

/* MeshCore outbound API. sim_radio models inbound MeshCore (sim_inject_mc_*);
 * the outbound contract still needs these symbols defined or the native build
 * fails to link on macOS (weak externs in mesh_core.c don't resolve to NULL). */
bool lz_backend_mc_send_public(const char *text) { (void)text; return true; }
bool lz_backend_mc_dm(const char *name, const char *text) { (void)name; (void)text; return true; }
void lz_backend_mc_open(const char *name) { (void)name; }
int  lz_backend_mc_peers(char *buf, int n) { snprintf(buf, n, "no MeshCore peers (sim)\n"); return 0; }
bool lz_backend_mc_login(const char *name, const char *password) { (void)name; (void)password; return true; }
bool lz_backend_mc_cli(const char *name, const char *command) { (void)name; (void)command; return true; }
int  lz_backend_mc_cli_pop(char *buf, int n) { (void)buf; (void)n; return 0; }
int  lz_backend_mc_sessions(char *buf, int n) { snprintf(buf, n, "no MeshCore logins (sim)\n"); return 0; }

/* For the MeshCore app on a phone (phone_mc.c). What it had us send last is in sim_mc_did; the
 * keys and signatures take a moment, as on the device. */
char sim_mc_did[320];
static bool sim_mc_wait(void) { static bool there; there = !there; return !there; }
static void sim_mc_note(const char *what, const uint8_t *pub, const char *rest) { snprintf(sim_mc_did, sizeof sim_mc_did, "%s %02x%02x %s", what, pub[0], pub[1], rest); }
const uint8_t *lz_backend_mc_key(void) { static const uint8_t k[32] = { 0x1e, 0xc7, 0x71, 0x75, 1, 2, 3, 4, 5, 6, 7, 8 }; return k; }
void lz_backend_mc_radio(lz_mc_radio_t *out) { *out = (lz_mc_radio_t){ 910525, 62500, 7, 5 }; }
bool lz_backend_mc_ready(const uint8_t pub[32]) { (void)pub; return !sim_mc_wait(); }
bool lz_backend_mc_text(const uint8_t pub[32], const lz_mc_text_t *t, uint8_t ack4[4], uint32_t *wait_ms)
{
    char r[260];
    snprintf(r, sizeof r, "type=%d try=%d show=%d %s", t->type, t->attempt, t->show, t->text);
    sim_mc_note("text", pub, r);
    const lz_node_rt *n = lz_svc_node_by_num((uint32_t)pub[0] << 24 | pub[1] << 16 | pub[2] << 8 | pub[3]);
    if(t->show && n) lz_core_on_mc_dm_self(pub, n->name, t->text);
    ack4[0] = 0xA0; ack4[1] = 1; ack4[2] = 2; ack4[3] = t->attempt;
    *wait_ms = 5000;
    return true;
}
bool lz_backend_mc_public_at(uint32_t ts, const char *text)
{
    snprintf(sim_mc_did, sizeof sim_mc_did, "public %u %s", (unsigned)ts, text);
    lz_core_on_mc_channel_self(text, 1);
    return true;
}
bool lz_backend_mc_login_to(const uint8_t pub[32], uint32_t since, const char *password, uint32_t *wait_ms) { (void)since; sim_mc_note("login", pub, password); *wait_ms = 5000; return true; }
bool lz_backend_mc_request(const uint8_t pub[32], const uint8_t *data, int len, uint32_t *tag, uint32_t *wait_ms)
{
    char r[40];
    snprintf(r, sizeof r, "what=%d len=%d", data[0], len);
    sim_mc_note("request", pub, r);
    *tag = 0x11223344; *wait_ms = 5000;
    return true;
}
int  lz_backend_mc_self_advert(uint8_t *out, int cap) { if(cap < 102 || sim_mc_wait()) return 0; memset(out, 0, 102); out[0] = 0x11; memcpy(out + 2, lz_backend_mc_key(), 32); return 102; }
int  lz_backend_mc_import(const uint8_t *frame, int len)
{
    if(len < 102 || frame[0] != 0x11) return -1;
    if(sim_mc_wait()) return 0;
    lz_core_on_mc_node(frame + 2, "Imported", 1, 0);
    return 1;
}
int  lz_mc_link_room(void) { return 0; }                 /* no phone */
bool lz_mc_link_send(const uint8_t *b, int len) { (void)b; (void)len; return false; }

void lz_backend_keys_again(void) {}                      /* no keys in the sim */

static bool g_sim_companion;
bool lz_mtc_active(void) { return g_sim_companion; }     /* no real bridge in the sim */
void lz_mtc_set_active(bool on) { g_sim_companion = on; }
bool lz_mtc_any_active(void) { return g_sim_companion; }
void lz_mtc_ble_begin(void) {}
void lz_mtc_ble_poll(void) {}
static lz_ble_app_t g_sim_ble;
lz_ble_app_t lz_ble_app(void) { return g_sim_ble; }
void lz_ble_set_app(lz_ble_app_t app) { g_sim_ble = app; }
bool lz_ble_connected(void) { return false; }
const char *lz_ble_name(lz_ble_app_t app)
{
    static char t[48];
    if(app == LZ_BLE_MC) snprintf(t, sizeof t, "MeshCore-%.20s", lz_svc_identity()->long_name);
    else snprintf(t, sizeof t, "Limitlezz-%.8s", lz_svc_identity()->short_name);
    return t;
}
bool lz_mtc_ble_enabled(void) { return g_sim_ble != LZ_BLE_OFF; }
bool lz_mtc_ble_connected(void) { return false; }
void lz_mtc_ble_set_enabled(bool on) { g_sim_ble = on ? LZ_BLE_MT : LZ_BLE_OFF; }
uint32_t sim_pair_pin;                                   /* a phone is being paired, for the tests */
bool sim_pair_wakes = true;
int  sim_pair_phones, sim_pair_cancelled;
uint32_t lz_mtc_pair_pin(void) { return sim_pair_pin; }
bool lz_mtc_pair_wakes(void) { return sim_pair_wakes; }
void lz_mtc_pair_cancel(void) { sim_pair_pin = 0; sim_pair_cancelled++; }
int  lz_mtc_ble_phones(void) { return sim_pair_phones; }
bool lz_mtc_ble_forget(void) { sim_pair_phones = 0; return true; }
int  lz_mtc_ble_status(char *buf, int n) { return snprintf(buf, n, "BLE companion: unavailable in simulator"); }
