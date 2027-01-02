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

void lz_backend_keys_again(void) {}                      /* no keys in the sim */

static bool g_sim_companion;
bool lz_mtc_active(void) { return g_sim_companion; }     /* no real bridge in the sim */
void lz_mtc_set_active(bool on) { g_sim_companion = on; }
bool lz_mtc_any_active(void) { return g_sim_companion; }
void lz_mtc_ble_begin(void) {}
void lz_mtc_ble_poll(void) {}
static bool g_sim_ble;
bool lz_mtc_ble_enabled(void) { return g_sim_ble; }
bool lz_mtc_ble_connected(void) { return false; }
void lz_mtc_ble_set_enabled(bool on) { g_sim_ble = on; }
uint32_t sim_pair_pin;                                   /* a phone is being paired, for the tests */
bool sim_pair_wakes = true;
int  sim_pair_phones, sim_pair_cancelled;
uint32_t lz_mtc_pair_pin(void) { return sim_pair_pin; }
bool lz_mtc_pair_wakes(void) { return sim_pair_wakes; }
void lz_mtc_pair_cancel(void) { sim_pair_pin = 0; sim_pair_cancelled++; }
const char *lz_mtc_ble_name(void) { static char t[24]; snprintf(t, sizeof t, "Limitlezz-%.8s", lz_svc_identity()->short_name); return t; }
int  lz_mtc_ble_phones(void) { return sim_pair_phones; }
bool lz_mtc_ble_forget(void) { sim_pair_phones = 0; return true; }
int  lz_mtc_ble_status(char *buf, int n) { return snprintf(buf, n, "BLE companion: unavailable in simulator"); }

/* a made-up key of our own */
bool lz_backend_own_key(uint8_t out[32])
{
    for(int i = 0; i < 32; i++) out[i] = (uint8_t)(i * 29 + 11);
    return true;
}
