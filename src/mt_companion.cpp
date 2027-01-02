/**
 * Meshtastic companion bridge (USB serial Stream API + Bluetooth LE), and the Bluetooth link
 * of the MeshCore app.
 *
 * When companion mode is on, the radio speaks the Meshtastic client API so the
 * official phone / desktop apps can drive it. Over USB each protobuf is framed:
 *
 *   frame = 0x94 0xC3 <len_hi> <len_lo> <protobuf>      (app -> radio: ToRadio,
 *                                                        radio -> app: FromRadio)
 * Over BLE the same protobufs go through the three Meshtastic characteristics, only for
 * a phone that was paired with the PIN from our screen (services/mt_pair.c).
 *
 * The messages themselves are built and parsed in services/mt_api.c, which also
 * documents the firmware version whose behaviour we follow. This file adds the
 * transports and the conversation:
 *   - want_config_id starts the config sync (whole, config only or nodes only);
 *   - every heartbeat and every packet from the app gets a queueStatus back:
 *     since 2.7.4 the iOS app drops a link that stays silent after a heartbeat;
 *   - packets for the mesh are sent with the app's own id, repeated until they
 *     are acknowledged, and answered with a Routing ACK / error for that id;
 *   - packets addressed to this radio (settings, telemetry) never go on the air;
 *     what they may change is decided in services/mt_admin.c.
 *
 * Bluetooth serves the app of one network at a time (lz_ble_set_app): two services do not
 * fit into one advertisement, and there is one phone at most. Both are always there, as
 * phones remember what a paired device has, but only the one in use answers. What the
 * MeshCore app says and hears is in services/phone_mc.c.
 */
#ifdef LZ_TARGET_TDECK

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <nimble/nimble/host/include/host/ble_hs.h>      /* ble_hs_cfg */
#include <Preferences.h>
#include <esp_heap_caps.h>
#include <stdlib.h>
#include "loop_watchdog.h"
#include "services/mesh.h"
#include "services/mtproto.h"
#include "services/mt_api.h"
#include "services/mt_admin.h"
#include "services/mt_pair.h"
#include "services/mt_trace.h"
#include "services/mt_preset.h"
#include "services/phone_mc.h"
#include "mtpki.h"
#include "services/debug_trace.h"
#include "services/wifi.h"   /* BLE<->WiFi are mutually exclusive (shared internal RAM) */

static bool g_companion;          /* USB serial companion mode */

extern "C" bool lz_mtc_active(void) { return g_companion; }

/* Meshtastic BLE API UUIDs:
 * service   6ba1b218-15a8-461f-9fa8-5dcae273eafd
 * FromRadio 2c55e69e-4993-11ed-b878-0242ac120002
 * ToRadio   f75c76d2-129e-4dad-a1dd-7866124401e7
 * FromNum   ed9da18c-a800-4f66-a670-aa7547e34453
 */
#define MTC_BLE_SERVICE_UUID   "6ba1b218-15a8-461f-9fa8-5dcae273eafd"
#define MTC_BLE_FROM_UUID      "2c55e69e-4993-11ed-b878-0242ac120002"
#define MTC_BLE_TO_UUID        "f75c76d2-129e-4dad-a1dd-7866124401e7"
#define MTC_BLE_FROMNUM_UUID   "ed9da18c-a800-4f66-a670-aa7547e34453"

/* MeshCore's, which are those of the Nordic UART: RX from the app, TX to it (notified) */
#define MCC_BLE_SERVICE_UUID   "6e400001-b5a3-f393-e0a9-e50e24dcca9e"
#define MCC_BLE_RX_UUID        "6e400002-b5a3-f393-e0a9-e50e24dcca9e"
#define MCC_BLE_TX_UUID        "6e400003-b5a3-f393-e0a9-e50e24dcca9e"

#define MTC_BLE_PAIRED_READ  (NIMBLE_PROPERTY::READ_ENC | NIMBLE_PROPERTY::READ_AUTHEN)
#define MTC_BLE_PAIRED_WRITE (NIMBLE_PROPERTY::WRITE_ENC | NIMBLE_PROPERTY::WRITE_AUTHEN)
#define MTC_BLE_MAX_PACKET 512
#define MTC_BLE_ATT_MTU    517
/* Deep enough to hold a full want_config burst (my_info + metadata + channel +
 * configs + several NodeInfo frames) while the app is reading. The config burst
 * is paced from the main loop and consumed reads are popped from the FIFO, so
 * larger meshes no longer require the whole NodeDB to fit in one immediate
 * queue spike. PSRAM-backed, so depth is cheap. */
#define MTC_BLE_QUEUE_N    64
#define MTC_BLE_CFG_PER_POLL 2
#define MTC_BLE_CFG_GAP_MS 20
#define MTC_BLE_NOTIFY_DELAY_MS 100

extern "C" int lz_backend_tx_free(void);      /* backend_sx1262.cpp */

static NimBLEServer *g_ble_server;
static NimBLECharacteristic *g_ble_fromradio;
static NimBLECharacteristic *g_ble_toradio;
static NimBLECharacteristic *g_ble_fromnum;
/* set on the main loop, read in the NimBLE task (and vice versa) — volatile so
 * neither side caches a stale value in a register across the task boundary */
static volatile bool g_ble_ready;
static volatile bool g_ble_enabled;
static volatile bool g_ble_mc;            /* for the MeshCore app. Changed only while Bluetooth is off */
static volatile bool g_ble_connected;     /* the Meshtastic app on a phone that is paired: only then anything is sent or taken */
static volatile bool g_mc_connected;      /* the same for the MeshCore app */
static mt_pair_t g_pair;                  /* under g_ble_mux */
static volatile int g_ble_phones = -1;    /* how many are paired, -1 = count them */
static volatile uint32_t g_ble_connect_count;
static volatile uint32_t g_ble_disconnect_count;
static volatile uint32_t g_ble_connected_since_ms;
static volatile uint32_t g_ble_last_disconnect_ms;
static volatile uint32_t g_ble_last_io_ms;
static volatile int g_ble_last_disconnect_reason = -1;
static volatile uint16_t g_ble_last_mtu;
static volatile uint16_t g_ble_last_to_len;
static volatile uint32_t g_ble_to_write_count;
static volatile uint32_t g_ble_from_read_count;
static volatile uint32_t g_ble_fromnum_read_count;
static volatile uint32_t g_ble_fromnum_write_count;

typedef struct {
    uint32_t num;
    uint16_t len;
    uint8_t  data[MTC_BLE_MAX_PACKET];
} ble_from_t;

static ble_from_t *g_ble_q;
static int g_ble_head, g_ble_count;
static uint32_t g_ble_next_num = 1;
static uint32_t g_ble_read_num = 1;
static bool g_ble_notify_pending;
static uint32_t g_ble_notify_value;
static uint32_t g_ble_notify_due_ms;

/* The NimBLE host runs in its own FreeRTOS task: GATT onRead/onWrite callbacks
 * fire there, while FromRadio packets are produced — and the SX1262 is driven —
 * on the main loop. Two rules keep that safe:
 *   1. The radio (shared SPI bus) is touched ONLY on the main loop. A phone's
 *      ToRadio write is copied into g_ble_to_q here and replayed from
 *      lz_mtc_ble_poll(), so handle_toradio()/lz_backend_send() never run in the
 *      BLE task alongside the TDM scheduler (that corrupts the SPI transaction).
 *   2. The FromRadio/ToRadio rings are shared across both tasks, so every index
 *      manipulation is done under g_ble_mux. NimBLE calls (notify/setValue) are
 *      made OUTSIDE the critical section — they must not run with IRQs masked. */
static portMUX_TYPE g_ble_mux = portMUX_INITIALIZER_UNLOCKED;

typedef struct {
    uint16_t len;
    uint8_t  data[MTC_BLE_MAX_PACKET];
} ble_to_t;

static ble_to_t *g_ble_to_q;          /* phone -> radio, drained on the main loop */
static int g_ble_to_head, g_ble_to_count;

static uint32_t g_fromradio_id = 1;

static volatile bool g_ble_cfg_active;
static mt_api_sync_t g_ble_cfg;
static uint32_t g_ble_cfg_next_ms;

extern "C" bool btStarted(void);   /* Arduino core: true while the BT controller is enabled */

extern "C" bool lz_mtc_ble_enabled(void) { return g_ble_enabled; }
extern "C" bool lz_mtc_ble_connected(void) { return g_ble_connected; }
extern "C" bool lz_ble_connected(void) { return g_ble_connected || g_mc_connected; }
extern "C" lz_ble_app_t lz_ble_app(void) { return !g_ble_enabled ? LZ_BLE_OFF : g_ble_mc ? LZ_BLE_MC : LZ_BLE_MT; }
extern "C" bool lz_mtc_any_active(void) { return g_companion || g_ble_connected; }

static void reset_fromradio_ids(void)
{
    g_fromradio_id = 1;
}

static uint32_t next_fromradio_id(void)
{
    uint32_t id = g_fromradio_id++;
    if(!g_fromradio_id) g_fromradio_id = 1;
    return id;
}

/* ---------- stream framing ---------- */
/* self-test capture: when capturing, frames go to a buffer instead of the wire */
static uint8_t *g_cap; static int g_caplen, g_capcap; static bool g_capturing, g_cap_overflow;

static bool cap_reserve(int need)
{
    const int CAP_MAX = 24 * 1024;
    if(need <= g_capcap) return true;
    if(need > CAP_MAX) { g_cap_overflow = true; return false; }
    int next_cap = g_capcap ? g_capcap : 1024;
    while(next_cap < need) next_cap *= 2;
    if(next_cap > CAP_MAX) next_cap = CAP_MAX;
    uint8_t *next = (uint8_t *)realloc(g_cap, next_cap);
    if(!next) { g_cap_overflow = true; return false; }
    g_cap = next;
    g_capcap = next_cap;
    return true;
}

static void send_usb_frame(const uint8_t *pb, int len)
{
    uint8_t hdr[4] = { 0x94, 0xC3, (uint8_t)(len >> 8), (uint8_t)(len & 0xFF) };
    if(g_capturing) {
        if(cap_reserve(g_caplen + 4 + len)) {
            memcpy(g_cap + g_caplen, hdr, 4); g_caplen += 4;
            memcpy(g_cap + g_caplen, pb, len); g_caplen += len;
        }
        return;
    }
    lz_wdt_feed();                       /* a stalled host makes each write slow */
    Serial.write(hdr, 4);
    Serial.write(pb, len);
    Serial.flush();
}

static void ble_set_fromnum(uint32_t v, bool notify)
{
    if(!g_ble_fromnum) return;
    uint8_t le[4] = {
        (uint8_t)(v & 0xFF),
        (uint8_t)((v >> 8) & 0xFF),
        (uint8_t)((v >> 16) & 0xFF),
        (uint8_t)((v >> 24) & 0xFF),
    };
    g_ble_fromnum->setValue(le, sizeof le);
    uint16_t conn = g_pair.conn;
    if(notify && g_ble_connected) g_ble_fromnum->notify(le, sizeof le, conn);
}

static void ble_schedule_fromnum(uint32_t v)
{
    if(!g_ble_connected) return;
    uint32_t due = millis() + MTC_BLE_NOTIFY_DELAY_MS;
    taskENTER_CRITICAL(&g_ble_mux);
    g_ble_notify_value = v;
    g_ble_notify_due_ms = due;
    g_ble_notify_pending = true;
    taskEXIT_CRITICAL(&g_ble_mux);
}

static void ble_notify_poll(void)
{
    uint32_t value = 0;
    uint32_t now = millis();
    bool send = false;
    taskENTER_CRITICAL(&g_ble_mux);
    if(g_ble_notify_pending && (int32_t)(now - g_ble_notify_due_ms) >= 0) {
        value = g_ble_notify_value;
        g_ble_notify_pending = false;
        send = true;
    }
    taskEXIT_CRITICAL(&g_ble_mux);
    if(send) ble_set_fromnum(value, true);
}

/* rings are allocated once in lz_mtc_ble_begin() (single-threaded setup), never
 * lazily — concurrent lazy alloc from two tasks would race on the pointer. */
static bool ble_queue_ready(void) { return g_ble_q != NULL; }

static void ble_enqueue_fromradio(const uint8_t *pb, int len)
{
    if(!g_ble_ready || !g_ble_enabled || !g_ble_connected || len < 0) return;
    if(!ble_queue_ready()) return;
    if(len > MTC_BLE_MAX_PACKET) return;
    uint32_t num;
    taskENTER_CRITICAL(&g_ble_mux);
    if(g_ble_count >= MTC_BLE_QUEUE_N) {
        g_ble_head = (g_ble_head + 1) % MTC_BLE_QUEUE_N;
        g_ble_count--;
    }
    int idx = (g_ble_head + g_ble_count) % MTC_BLE_QUEUE_N;
    num = g_ble_next_num++;
    g_ble_q[idx].num = num;
    g_ble_q[idx].len = (uint16_t)len;
    if(len) memcpy(g_ble_q[idx].data, pb, len);
    g_ble_count++;
    taskEXIT_CRITICAL(&g_ble_mux);
    ble_schedule_fromnum(num);          /* coalesced NimBLE notify: outside the lock */
}

static void ble_prepare_fromradio_value(void)
{
    if(!g_ble_fromradio) return;
    static uint8_t tmp[MTC_BLE_MAX_PACKET];   /* onRead is single-task (BLE host) */
    int tlen = -1;
    taskENTER_CRITICAL(&g_ble_mux);
    if(g_ble_q) {
        int best = -1;
        for(int i = 0; i < g_ble_count; i++) {
            int idx = (g_ble_head + i) % MTC_BLE_QUEUE_N;
            if(g_ble_q[idx].num >= g_ble_read_num) { best = idx; break; }
        }
        if(best >= 0) {
            tlen = g_ble_q[best].len;
            if(tlen) memcpy(tmp, g_ble_q[best].data, tlen);
            g_ble_read_num = g_ble_q[best].num + 1;
        }
        while(g_ble_count > 0 && g_ble_q[g_ble_head].num < g_ble_read_num) {
            g_ble_head = (g_ble_head + 1) % MTC_BLE_QUEUE_N;
            g_ble_count--;
        }
    }
    taskEXIT_CRITICAL(&g_ble_mux);
    if(tlen < 0) g_ble_fromradio->setValue((const uint8_t *)NULL, 0);
    else         g_ble_fromradio->setValue(tmp, tlen);   /* setValue: outside the lock */
}

/* ---------- FromRadio output ---------- */
static mt_api_self_t g_self;                    /* refreshed by self_update() */

static void *psram_calloc(size_t n, size_t size)
{
    void *p = heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : calloc(n, size);
}

/* Message buffers, main loop only. In PSRAM and allocated once: internal RAM is
 * what BLE and WiFi are already short of. */
typedef struct {
    uint8_t          pb[MT_API_FRAME_MAX];      /* FromRadio being built */
    mt_api_toradio_t rx;                        /* ToRadio being handled */
    mt_api_packet_t  tx;
    mt_data_t        data;
    mt_api_local_t   local;
    lz_mt_packet_t   out;
    mt_admin_out_t   admin;
    uint8_t          enc[300];
} work_t;
static work_t *g_w;

static bool work_ready(void)
{
    if(!g_w) g_w = (work_t *)psram_calloc(1, sizeof *g_w);
    return g_w != NULL;
}

/* Packets that arrive during a BLE config sync wait here: the app only expects
 * them after config_complete_id. */
#define MTC_HOLD_N 8
typedef struct { uint16_t len; uint8_t data[MT_API_FRAME_MAX]; } held_t;
static held_t *g_hold;
static int g_hold_count;

/* send g_w->pb[0..len) to whichever app is connected */
static void emit(int len)
{
    if(len <= 0) return;
    if(g_capturing || g_companion) send_usb_frame(g_w->pb, len);
    if(!g_ble_connected) return;
    if(!g_ble_cfg_active) { ble_enqueue_fromradio(g_w->pb, len); return; }
    if(!g_hold) g_hold = (held_t *)psram_calloc(MTC_HOLD_N, sizeof *g_hold);
    if(!g_hold) return;
    if(g_hold_count == MTC_HOLD_N) {                 /* full: drop the oldest */
        memmove(g_hold, g_hold + 1, (MTC_HOLD_N - 1) * sizeof *g_hold);
        g_hold_count--;
    }
    g_hold[g_hold_count].len = (uint16_t)len;
    memcpy(g_hold[g_hold_count].data, g_w->pb, (size_t)len);
    g_hold_count++;
}

static void self_update(void)
{
    static uint8_t key[8];
    static bool have_key;
    if(!have_key) { esp_fill_random(key, sizeof key); have_key = true; }
    const lz_identity_t *id = lz_svc_identity();
    lz_sysinfo_t si;
    memset(&si, 0, sizeof si);
    lz_svc_sysinfo(&si);
    memset(&g_self, 0, sizeof g_self);
    g_self.num = id->num;
    g_self.long_name = id->long_name;
    g_self.short_name = id->short_name;
    g_self.pubkey = lz_mtpki_ready() ? lz_mtpki_pubkey() : NULL;
    g_self.now = lz_svc_epoch();
    g_self.batt = si.usb ? 101 : si.battery_pct > 100 ? 100 : si.battery_pct;
    g_self.voltage = si.battery_v;
    g_self.uptime_s = si.uptime_s;
    g_self.nodeinfo_secs = MT_NODEINFO_SECS;
    memcpy(g_self.session_key, key, sizeof key);
    lz_phone_settings_t set;
    lz_phone_settings(&set);
    g_self.tx_dbm = MT_ADMIN_TX_DBM[set.tx & 3];
    g_self.clock24 = set.clock24;
}

static void send_queue_status(int res, uint32_t packet_id)
{
    emit(mt_api_queue_status(next_fromradio_id(), res, lz_backend_tx_free(), packet_id,
                             g_w->pb, sizeof g_w->pb));
}

/* a packet this radio itself addresses to the app: an answer or a delivery report */
static void send_local_packet(const mt_data_t *d)
{
    mt_api_packet_t &p = g_w->tx;
    memset(&p, 0, sizeof p);
    p.from = p.to = g_self.num;
    p.id = lz_svc_packet_id();
    p.rx_time = lz_svc_epoch();
    p.data = *d;
    emit(mt_api_packet(next_fromradio_id(), &p, g_w->pb, sizeof g_w->pb));
}

/* tell the app what became of its packet: MT_ROUTE_NONE = acknowledged */
static void send_routing(uint32_t request_id, int error)
{
    mt_data_t &d = g_w->data;
    memset(&d, 0, sizeof d);
    d.portnum = MT_PORT_ROUTING;
    d.request_id = request_id;
    d.plen = (uint8_t)mt_routing_encode(d.payload, sizeof d.payload, error);
    send_local_packet(&d);
}

/* ---------- config sync ---------- */
static void usb_config_sync(uint32_t nonce)
{
    const lz_node_rt *nodes;
    mt_api_sync_t s;
    self_update();
    mt_api_sync_start(&s, nonce);
    for(;;) {
        int nn = lz_svc_nodes(&nodes);
        int n = mt_api_sync_next(&s, next_fromradio_id(), &g_self, nodes, nn, g_w->pb, sizeof g_w->pb);
        if(n == 0) break;
        if(n > 0) send_usb_frame(g_w->pb, n);
    }
}

static void ble_config_start(uint32_t nonce)
{
    if(!g_ble_ready || !g_ble_enabled || !g_ble_connected) return;
    self_update();
    mt_api_sync_start(&g_ble_cfg, nonce);
    taskENTER_CRITICAL(&g_ble_mux);
    g_ble_head = g_ble_count = 0;
    g_ble_read_num = g_ble_next_num;
    g_ble_notify_pending = false;
    g_ble_cfg_active = true;
    taskEXIT_CRITICAL(&g_ble_mux);
    g_ble_cfg_next_ms = millis() + MTC_BLE_CFG_GAP_MS;
}

static void ble_config_poll(void)
{
    if(!g_ble_cfg_active) return;
    uint32_t now = millis();
    if((int32_t)(now - g_ble_cfg_next_ms) < 0) return;
    for(int i = 0; i < MTC_BLE_CFG_PER_POLL; i++) {
        /* wait for the app to read: a full ring would drop the oldest frames */
        if(g_ble_count > MTC_BLE_QUEUE_N - MTC_HOLD_N - 1) break;
        const lz_node_rt *nodes;
        int nn = lz_svc_nodes(&nodes);
        int n = mt_api_sync_next(&g_ble_cfg, next_fromradio_id(), &g_self, nodes, nn,
                                 g_w->pb, sizeof g_w->pb);
        if(n > 0) ble_enqueue_fromradio(g_w->pb, n);
        if(n == 0) {
            g_ble_cfg_active = false;
            for(int k = 0; k < g_hold_count; k++)
                ble_enqueue_fromradio(g_hold[k].data, g_hold[k].len);
            g_hold_count = 0;
            break;
        }
    }
    g_ble_cfg_next_ms = millis() + MTC_BLE_CFG_GAP_MS;
}

/* ---------- packets from the app: delivery tracking ----------
 * lz_backend_send() only queues a packet; lz_mtc_note_tx() tells when it really
 * went out or failed, and only then does the wait for an ack start. A packet the
 * app wants acknowledged is repeated (same id, so receivers drop the copies)
 * until the ack arrives or a neighbour is heard relaying it, which stock firmware
 * also counts as acknowledged. The app learns the outcome from the Routing packets
 * we return for its id. */
#define MTC_PEND_N        16
#define MTC_MAX_SENDS     3
#define MTC_QUEUED_MAX_MS 200000u     /* still not sent: give up (the backend looks for a missing key for 3 min) */
static const uint32_t ACK_WAIT_MS[MTC_MAX_SENDS] = { 6000, 8000, 10000 };   /* after each send, with LongFast */

typedef struct {
    bool     used;
    bool     want_ack;
    bool     queued;                  /* in the backend, not on the air yet */
    uint8_t  sends;                   /* times it really was transmitted */
    uint32_t since;                   /* queued: since then; else: time of the last send or try */
    lz_mt_packet_t pkt;
} mtc_pend_t;
static mtc_pend_t *g_pend;

#define MTC_RECENT_N 16
static uint32_t g_recent[MTC_RECENT_N];   /* ids already taken from the app */
static int g_recent_head;

static bool recent_seen(uint32_t id)
{
    for(int i = 0; i < MTC_RECENT_N; i++) if(g_recent[i] == id) return true;
    g_recent[g_recent_head] = id;
    g_recent_head = (g_recent_head + 1) % MTC_RECENT_N;
    return false;
}

static void recent_forget(uint32_t id)    /* it failed: let the app try again */
{
    for(int i = 0; i < MTC_RECENT_N; i++) if(g_recent[i] == id) g_recent[i] = 0;
}

static mtc_pend_t *pend_find(uint32_t id)
{
    for(int i = 0; g_pend && i < MTC_PEND_N; i++)
        if(g_pend[i].used && g_pend[i].pkt.id == id) return &g_pend[i];
    return NULL;
}

static void pend_fail(mtc_pend_t *e, int error)
{
    e->used = false;
    recent_forget(e->pkt.id);
    send_routing(e->pkt.id, error);
}

static void pend_add(const lz_mt_packet_t *p, bool want_ack)
{
    if(!g_pend) g_pend = (mtc_pend_t *)psram_calloc(MTC_PEND_N, sizeof *g_pend);
    if(!g_pend) return;
    mtc_pend_t *e = NULL;
    for(int i = 0; i < MTC_PEND_N && !e; i++) if(!g_pend[i].used) e = &g_pend[i];
    if(!e) {                                             /* full: give up on the oldest */
        e = &g_pend[0];
        for(int i = 1; i < MTC_PEND_N; i++)
            if((int32_t)(g_pend[i].since - e->since) < 0) e = &g_pend[i];
        if(e->want_ack) pend_fail(e, MT_ROUTE_MAX_RETRANSMIT);
    }
    e->pkt = *p;
    e->want_ack = want_ack;
    e->queued = true;
    e->sends = 0;
    e->since = millis();
    e->used = true;
}

/* why a packet never left the radio */
static int not_sent_reason(const lz_mt_packet_t *p)
{
    uint8_t k[32];
    bool no_key = p->to != LZ_BROADCAST && mt_port_uses_pki(p->portnum) &&
                  lz_mtpki_ready() && !lz_svc_node_pubkey(p->to, k);
    return no_key ? MT_ROUTE_PKI_SEND_NO_KEY : MT_ROUTE_NO_INTERFACE;
}

/* the backend is done with a queued packet: it was transmitted, or it never will be */
extern "C" void lz_mtc_note_tx(uint32_t id, bool sent)
{
    mtc_pend_t *e = pend_find(id);
    if(!e || !e->queued) return;
    if(!sent) { pend_fail(e, not_sent_reason(&e->pkt)); return; }
    e->queued = false;
    e->sends++;
    e->since = millis();
    if(!e->want_ack) e->used = false;                    /* nothing more to wait for */
}

static void pend_poll(void)
{
    uint32_t now = millis();
    for(int i = 0; g_pend && i < MTC_PEND_N; i++) {
        mtc_pend_t *e = &g_pend[i];
        if(!e->used) continue;
        uint32_t age = now - e->since;
        if(e->queued) {
            if(age > MTC_QUEUED_MAX_MS) pend_fail(e, not_sent_reason(&e->pkt));
        } else if(age > mt_answer_ms(ACK_WAIT_MS[e->sends - 1], 1)) {
            if(e->sends >= MTC_MAX_SENDS) { pend_fail(e, MT_ROUTE_MAX_RETRANSMIT); continue; }
            if(e->sends == MTC_MAX_SENDS - 1 && e->pkt.next_hop) { e->pkt.next_hop = 0; lz_trace_forget_hop(e->pkt.to); }
            lz_mt_packet_t again = e->pkt;
            if(lz_backend_send(&again)) { e->queued = true; e->since = now; }
            else if(lz_backend_tx_free() == 0) e->since += 1000;         /* queue full: a bit later */
            else pend_fail(e, not_sent_reason(&e->pkt));
        }
    }
}

/* Another preset or frequency: who was to answer does not hear us any more, and what was meant
 * for them is not repeated to others. */
extern "C" void lz_mtc_radio_moved(void)
{
    for(int i = 0; g_pend && i < MTC_PEND_N; i++)
        if(g_pend[i].used && g_pend[i].want_ack) pend_fail(&g_pend[i], MT_ROUTE_MAX_RETRANSMIT);
}

/* the radio heard a neighbour relay one of our packets */
extern "C" void lz_mtc_note_echo(uint32_t id)
{
    mtc_pend_t *e = pend_find(id);
    if(!e) return;
    e->used = false;
    send_routing(id, MT_ROUTE_NONE);
}

/* A received, decrypted packet. d->want_response already includes the bitfield. */
extern "C" void lz_mtc_on_packet(const mt_frame_t *f, const mt_data_t *d, float snr, int rssi, bool pki, int slot)
{
    if(d->portnum == MT_PORT_ROUTING && d->request_id && f->to == lz_svc_identity()->num) {
        mtc_pend_t *e = pend_find(d->request_id);        /* ack or error: stop repeating */
        if(e && (e->pkt.to == f->from || e->pkt.to == MT_BROADCAST)) {      /* not somebody else's */
            e->used = false;
            if(mt_routing_error(d->payload, d->plen) != MT_ROUTE_NONE) recent_forget(d->request_id);
        }
    }
    if(d->portnum == MT_PORT_TRACEROUTE && d->request_id && f->to == lz_svc_identity()->num) {
        mtc_pend_t *e = pend_find(d->request_id);        /* the path itself is the answer */
        if(e && e->pkt.to == f->from) e->used = false;
    }
    if((!g_companion && !g_ble_connected) || !work_ready()) return;
    mt_api_packet_t &p = g_w->tx;
    uint8_t pub[32];
    memset(&p, 0, sizeof p);
    p.from = f->from; p.to = f->to; p.id = f->id;
    p.hop_limit = f->hop_limit; p.hop_start = f->hop_start;
    p.next_hop = f->next_hop; p.relay_node = f->relay_node;
    p.want_ack = f->want_ack; p.via_mqtt = f->via_mqtt;
    p.pki = pki;
    p.channel = (uint8_t)slot;
    p.pubkey = pki && lz_svc_node_pubkey(f->from, pub) ? pub : NULL;
    p.over_lora = true;
    p.rx_time = lz_svc_epoch();
    p.snr = snr; p.rssi = rssi;
    p.data = *d;
    if(p.data.plen == 0 && d->portnum == MT_PORT_ROUTING) /* older LimitlezzOS acks are empty */
        p.data.plen = (uint8_t)mt_routing_encode(p.data.payload, sizeof p.data.payload, MT_ROUTE_NONE);
    emit(mt_api_packet(next_fromradio_id(), &p, g_w->pb, sizeof g_w->pb));
}

/* our position went out: the app shows it, too, as the others get it */
extern "C" void lz_mtc_own_position(const lz_mt_packet_t *o)
{
    int slot = mt_channel_slot(o->chan);
    if((!g_companion && !g_ble_connected) || slot < 0 || !work_ready()) return;
    mt_api_packet_t &p = g_w->tx;
    memset(&p, 0, sizeof p);
    p.from = o->from; p.to = o->to; p.id = o->id;
    p.channel = (uint8_t)slot;
    p.hop_limit = o->hop_limit; p.hop_start = o->hop_start;
    p.rx_time = lz_svc_epoch();
    p.data.portnum = o->portnum;
    p.data.request_id = o->request_id;
    p.data.plen = o->plen;
    memcpy(p.data.payload, o->payload, o->plen);
    emit(mt_api_packet(next_fromradio_id(), &p, g_w->pb, sizeof g_w->pb));
}

/* The app tells its radio where the phone is. */
static void app_position(const mt_data_t *d)
{
    mt_position_t m;
    if(d->portnum == MT_PORT_POSITION && !d->request_id && mt_position_decode(d->payload, d->plen, &m) && m.has_lat && m.has_lon)
        lz_pos_from_phone(m.latitude_i, m.longitude_i, m.has_alt, m.altitude_m);
}

/* ---------- ToRadio handling ---------- */
#define QUEUE_NO_INTERFACE 33                            /* queueStatus.res of stock firmware */

static void app_packet_failed(const mt_api_packet_t *p, int queue_res, int error)
{
    recent_forget(p->id);
    send_queue_status(queue_res, p->id);
    if(p->want_ack || p->data.want_response) send_routing(p->id, error);
}

static uint32_t g_reread_ms;                             /* 0, or since when we expect the app to read everything again */
static void tell_rebooted(void) { g_reread_ms = millis() | 1; emit(mt_api_rebooted(next_fromradio_id(), g_w->pb, sizeof g_w->pb)); }
static uint32_t g_changed_ms;                            /* the app's last change */
static bool g_look;                                      /* does it know the channels as they are? */

/* A channel it wrote was not taken, or another one gave way to it: then it has to read them
 * again. Not at once, because apps move channels one after the other. */
static void app_channels_poll(void)
{
    if(!g_look || millis() - g_changed_ms < 2000 || mt_admin_open(millis())) return;
    g_look = false;
    if(mt_api_channels_wrong()) tell_rebooted();
}

/* Name, fixed position, GPS, clock and LoRa can also be changed on the device: a connected app is told at once. */
static const uint8_t PART[] = { 0, 2, 5, 6 };             /* as for mt_api_section() */
static uint32_t g_part[sizeof PART];                     /* what it was told, as a hash */

static uint32_t part_hash(int i)
{
    uint32_t h = 2166136261u;
    int n = mt_api_section(PART[i], &g_self, g_w->pb, sizeof g_w->pb);
    for(int k = 0; k < n; k++) h = (h ^ g_w->pb[k]) * 16777619u;
    return h;
}

static void app_settings_poll(void)
{
    static uint32_t s_ms;
    static bool s_known;
    if(!g_companion && !g_ble_connected) { s_known = false; return; }
    if((s_known && millis() - s_ms < 500) || !work_ready()) return;
    s_ms = millis();
    self_update();
    for(unsigned i = 0; i < sizeof PART; i++) {
        uint32_t h = part_hash(i);
        if(s_known && h != g_part[i])
            emit(mt_api_show(next_fromradio_id(), PART[i] ? MT_SHOW_CONFIG(PART[i]) : MT_SHOW_OWNER, &g_self, g_w->pb, sizeof g_w->pb));
        g_part[i] = h;
    }
    s_known = true;
}

/* The app changes a setting. It always gets an answer, a refusal with its reason, and then
 * what is in force now: its own copy may say something else. */
static void app_change(const mt_api_packet_t *p)
{
    mt_admin_out_t &a = g_w->admin;
    bool ours = mt_api_channels_changed();               /* on the device, just before: the app must still hear of that */
    mt_admin_set(&g_self, p->data.payload, p->data.plen, millis(), &a);
    mt_api_channels_changed();                           /* the app knows its own changes */
    g_changed_ms = millis();
    g_look = true;
    if(a.note[0]) {
        lz_dbg_log(LZ_DBG_SYS, NULL, "changed by the phone app: %s", a.note);
        lz_phone_note(a.note);
        self_update();
    }
    send_queue_status(0, p->id);
    send_routing(p->id, a.error);
    if(a.why) emit(mt_api_notice(next_fromradio_id(), p->id, lz_svc_epoch(), a.why, g_w->pb, sizeof g_w->pb));
    for(int i = 0; i < 64; i++)
        if(a.show >> i & 1) emit(mt_api_show(next_fromradio_id(), 1ull << i, &g_self, g_w->pb, sizeof g_w->pb));
    for(unsigned i = 0; i < sizeof PART; i++) if(a.show >> PART[i] & 1) g_part[i] = part_hash(i);
    if(ours) tell_rebooted();
}

/* the app addresses this radio itself: answer here, nothing goes on the air */
static void app_local_packet(const mt_api_packet_t *p)
{
    mt_api_local_t &r = g_w->local;
    app_position(&p->data);
    self_update();
    mt_api_local_request(&g_self, &p->data, &r);
    if(r.change) { app_change(p); return; }
    send_queue_status(0, p->id);
    if(r.has_reply) {
        r.reply.request_id = p->id;
        send_local_packet(&r.reply);
    }
    if(p->want_ack || r.error != MT_ROUTE_NONE) send_routing(p->id, r.error);
}

/* A trace the app asks for: false = refused, the app has been told. Limits as in stock. */
static bool app_trace_ok(mt_api_packet_t *p)
{
    static uint32_t last;
    uint32_t now = millis();
    const char *why = last && now - last < LZ_TRACE_GAP_MS ? "Not sent. Please wait 30 seconds between two traces."
                    : p->to == LZ_BROADCAST && p->hop_limit ? "Not sent. A trace to everybody only works without hops." : NULL;
    if(why) {
        emit(mt_api_notice(next_fromradio_id(), p->id, lz_svc_epoch(), why, g_w->pb, sizeof g_w->pb));
        send_queue_status(0, p->id);
        return false;
    }
    last = now ? now : 1;
    if(p->to != LZ_BROADCAST) p->want_ack = true;
    return true;
}

static void app_packet(mt_api_packet_t *p)
{
    if(!p->has_data) return;                             /* already encrypted: not supported */
    if(!p->id) p->id = lz_svc_packet_id();
    g_self.num = lz_svc_identity()->num;
    if(recent_seen(p->id)) { send_queue_status(0, p->id); return; }
    if(p->to == g_self.num) { app_local_packet(p); return; }
    if(p->to == 0) { app_packet_failed(p, 0, MT_ROUTE_BAD_REQUEST); return; }
    /* a DM with the keys needs no channel; everything else goes on the one the app names, or not at all */
    uint32_t chan = 0;
    bool with_keys = p->pki && p->to != LZ_BROADCAST && mt_port_uses_pki(p->data.portnum);
    if(!with_keys && !mt_api_channel(p->channel, &chan)) {
        app_packet_failed(p, 0, MT_ROUTE_NO_CHANNEL);
        return;
    }

    bool trace = p->data.portnum == MT_PORT_TRACEROUTE;
    if(trace && !app_trace_ok(p)) return;
    /* the app leaves the channel to us: the one we know that device from */
    if(trace && !chan && p->to != LZ_BROADCAST && !lz_trace_channel(lz_svc_node_by_num(p->to), &chan)) {
        app_packet_failed(p, 0, MT_ROUTE_NO_CHANNEL);
        return;
    }
    if(p->data.portnum == MT_PORT_POSITION) {            /* not more often than every 10 s, as in 2.7.26 */
        static uint32_t last;
        if(last && (uint32_t)(millis() - last) < 10000u) { send_queue_status(0, p->id); return; }
        last = millis() | 1u;
        app_position(&p->data);
    }

    lz_mt_packet_t &out = g_w->out;
    memset(&out, 0, sizeof out);
    out.next_hop = trace && p->to != LZ_BROADCAST ? lz_trace_next_hop(p->to) : 0;
    out.to = p->to;
    out.chan = chan;
    out.from = g_self.num;
    out.id = p->id;
    out.hop_limit = p->hop_limit || !p->want_ack ? p->hop_limit : MT_HOP_DEFAULT;
    out.hop_start = out.hop_limit;
    out.want_ack = p->want_ack && p->to != LZ_BROADCAST; /* nobody acks a broadcast */
    out.want_response = p->data.want_response;
    out.portnum = p->data.portnum;
    out.request_id = p->data.request_id;
    out.reply_id = p->data.reply_id;
    out.emoji = p->data.emoji;
    memcpy(out.payload, p->data.payload, p->data.plen);
    out.plen = p->data.plen;

    p->data.has_bitfield = true;                         /* as the backend will send it */
    int n = mt_data_encode(g_w->enc, sizeof g_w->enc, &p->data);
    int crypt = out.to != LZ_BROADCAST && mt_port_uses_pki(out.portnum) ? 12 : 0;
    if(n < 0 || out.plen > MT_DATA_PAYLOAD_MAX || MT_HEADER_LEN + n + crypt > MT_LORA_MAX) {
        app_packet_failed(p, 0, MT_ROUTE_TOO_LARGE);
        return;
    }
    pend_add(&out, p->want_ack);                         /* before sending: the result may come at once */
    if(!lz_backend_send(&out)) {
        mtc_pend_t *e = pend_find(out.id);
        if(e) e->used = false;
        bool kept = lz_pos_kept(&out);                   /* we do not say there where we are */
        app_packet_failed(p, kept ? 0 : QUEUE_NO_INTERFACE, kept ? MT_ROUTE_NOT_AUTHORIZED : MT_ROUTE_NO_INTERFACE);
        return;
    }
    send_queue_status(0, p->id);                         /* accepted; the outcome follows */
}

static void handle_toradio(const uint8_t *b, int len, bool from_ble)
{
    if(!b || len <= 0 || len > MTC_BLE_MAX_PACKET || !work_ready()) return;
    mt_api_toradio_t &m = g_w->rx;
    if(!mt_api_toradio(b, len, &m)) return;
    switch(m.kind) {
        case MT_TORADIO_WANT_CONFIG:
            /* A new start: what it had begun before is void. Over USB nobody tells us that an app
             * is gone. If we did not ask for it just now, it can be another one. */
            if(from_ble || m.nonce == MT_API_NONCE_NODES || (g_reread_ms && millis() - g_reread_ms < 15000)) mt_admin_drop();
            else mt_admin_link_gone();
            if(m.nonce != MT_API_NONCE_NODES) g_reread_ms = 0;
            if(from_ble) ble_config_start(m.nonce);
            else         usb_config_sync(m.nonce);
            break;
        case MT_TORADIO_HEARTBEAT:
            send_queue_status(0, 0);
            if(m.nonce == 1) lz_backend_nodeinfo_ping();
            break;
        case MT_TORADIO_PACKET: app_packet(&m.packet); break;
        case MT_TORADIO_DISCONNECT:
            mt_admin_link_gone();
            if(from_ble) { g_ble_cfg_active = false; g_hold_count = 0; }
            break;
        default: break;
    }
}

/* ---------- BLE GATT transport ---------- */
class MtcBleServerCallbacks : public NimBLEServerCallbacks {
    void onConnect(NimBLEServer *server, NimBLEConnInfo &connInfo) override
    {
        uint32_t now = millis();
        taskENTER_CRITICAL(&g_ble_mux);
        bool ok = mt_pair_connected(&g_pair, connInfo.getConnHandle(), now);
        if(ok) {
            g_ble_connect_count++;
            g_ble_connected_since_ms = now;
            g_ble_last_io_ms = 0;
            g_ble_last_mtu = 0;
            g_ble_last_to_len = 0;
            g_ble_to_write_count = 0;
            g_ble_from_read_count = 0;
            g_ble_fromnum_read_count = 0;
            g_ble_fromnum_write_count = 0;
        }
        taskEXIT_CRITICAL(&g_ble_mux);
        if(!ok) { server->disconnect(connInfo.getConnHandle()); return; }
        server->updateConnParams(connInfo.getConnHandle(), 24, 48, 0, 180);
        server->setDataLen(connInfo.getConnHandle(), 251);
    }
    /* The library asks for the PIN of this pairing. The screen shows it: src/ui/phone.c */
    uint32_t onPassKeyDisplay() override
    {
        uint32_t now = millis(), random = esp_random();
        taskENTER_CRITICAL(&g_ble_mux);
        uint32_t pin = mt_pair_show(&g_pair, random, now);
        taskEXIT_CRITICAL(&g_ble_mux);
        return pin;
    }
    /* The link was encrypted, after pairing or with the keys from before, or that failed. */
    void onAuthenticationComplete(NimBLEConnInfo &connInfo) override
    {
        taskENTER_CRITICAL(&g_ble_mux);
        bool ok = mt_pair_done(&g_pair, connInfo.getConnHandle(), connInfo.isEncrypted(), connInfo.isAuthenticated());
        bool first = ok && !g_ble_connected && !g_mc_connected;
        if(first) {
            g_ble_head = g_ble_count = 0;
            g_ble_to_head = g_ble_to_count = 0;
            g_ble_next_num = 1;
            g_ble_read_num = 1;
            g_ble_notify_pending = false;
            g_ble_cfg_active = false;
        }
        g_ble_connected = ok && !g_ble_mc;
        g_mc_connected = ok && g_ble_mc;
        g_ble_phones = -1;
        taskEXIT_CRITICAL(&g_ble_mux);
        if(first) {
            reset_fromradio_ids();
            ble_set_fromnum(0, false);
        }
        if(!ok && g_ble_server) g_ble_server->disconnect(connInfo.getConnHandle());
    }
    void onDisconnect(NimBLEServer *server, NimBLEConnInfo &connInfo, int reason) override
    {
        (void)server;
        uint32_t now = millis();
        taskENTER_CRITICAL(&g_ble_mux);
        bool ours = mt_pair_gone(&g_pair, connInfo.getConnHandle());
        if(ours) {
            g_ble_connected = g_mc_connected = false;
            g_ble_head = g_ble_count = 0;
            g_ble_to_head = g_ble_to_count = 0;
            g_ble_notify_pending = false;
            g_ble_cfg_active = false;
            g_ble_disconnect_count++;
            g_ble_last_disconnect_reason = reason;
            g_ble_last_disconnect_ms = now;
            g_ble_connected_since_ms = 0;
        }
        taskEXIT_CRITICAL(&g_ble_mux);
        if(ours && g_ble_enabled) NimBLEDevice::startAdvertising();
    }
    void onMTUChange(uint16_t mtu, NimBLEConnInfo &connInfo) override
    {
        (void)connInfo;
        taskENTER_CRITICAL(&g_ble_mux);
        g_ble_last_mtu = mtu;
        taskEXIT_CRITICAL(&g_ble_mux);
    }
};

/* The library only lets a paired phone read and write. Asked here again, it costs nothing.
 * mc: it is a characteristic of the MeshCore app. The other app's are dead. */
static bool ble_may(NimBLEConnInfo &connInfo, bool mc = false)
{
    if(mc != g_ble_mc) return false;
    taskENTER_CRITICAL(&g_ble_mux);
    bool ok = mt_pair_open(&g_pair, connInfo.getConnHandle());
    taskEXIT_CRITICAL(&g_ble_mux);
    return ok;
}

/* Runs in the NimBLE host task. Copy the frame into the ring and let lz_mtc_ble_poll() replay
 * it on the main loop: what it leads to drives the radio, which must never be touched from
 * this task. */
static void ble_take(NimBLECharacteristic *chr)
{
    std::string v = chr->getValue();
    size_t vlen = v.size();
    if(v.empty() || vlen > MTC_BLE_MAX_PACKET || !g_ble_to_q) return;
    uint32_t now = millis();
    taskENTER_CRITICAL(&g_ble_mux);
    if(g_ble_to_count >= MTC_BLE_QUEUE_N) {     /* drop oldest on overflow */
        g_ble_to_head = (g_ble_to_head + 1) % MTC_BLE_QUEUE_N;
        g_ble_to_count--;
    }
    int idx = (g_ble_to_head + g_ble_to_count) % MTC_BLE_QUEUE_N;
    g_ble_to_q[idx].len = (uint16_t)vlen;
    memcpy(g_ble_to_q[idx].data, v.data(), vlen);
    g_ble_to_count++;
    g_ble_to_write_count++;
    g_ble_last_to_len = (uint16_t)vlen;
    g_ble_last_io_ms = now;
    taskEXIT_CRITICAL(&g_ble_mux);
}

class MtcBleToRadioCallbacks : public NimBLECharacteristicCallbacks {
    void onWrite(NimBLECharacteristic *chr, NimBLEConnInfo &connInfo) override { if(ble_may(connInfo)) ble_take(chr); }
};
class MccBleRxCallbacks : public NimBLECharacteristicCallbacks {
    void onWrite(NimBLECharacteristic *chr, NimBLEConnInfo &connInfo) override { if(ble_may(connInfo, true)) ble_take(chr); }
};
/* What was notified last is its value, for whoever reads it. Nobody has to. */
class MccBleTxCallbacks : public NimBLECharacteristicCallbacks {
    void onRead(NimBLECharacteristic *chr, NimBLEConnInfo &) override { chr->setValue((const uint8_t *)NULL, 0); }
};

class MtcBleFromRadioCallbacks : public NimBLECharacteristicCallbacks {
    void onRead(NimBLECharacteristic *chr, NimBLEConnInfo &connInfo) override
    {
        if(!ble_may(connInfo)) { chr->setValue((const uint8_t *)NULL, 0); return; }
        uint32_t now = millis();
        taskENTER_CRITICAL(&g_ble_mux);
        g_ble_from_read_count++;
        g_ble_last_io_ms = now;
        taskEXIT_CRITICAL(&g_ble_mux);
        ble_prepare_fromradio_value();
    }
};

class MtcBleFromNumCallbacks : public NimBLECharacteristicCallbacks {
    void onRead(NimBLECharacteristic *chr, NimBLEConnInfo &connInfo) override
    {
        if(!ble_may(connInfo)) { chr->setValue((const uint8_t *)NULL, 0); return; }
        uint32_t now = millis();
        taskENTER_CRITICAL(&g_ble_mux);
        g_ble_fromnum_read_count++;
        g_ble_last_io_ms = now;
        taskEXIT_CRITICAL(&g_ble_mux);
        ble_set_fromnum(g_ble_next_num ? g_ble_next_num - 1 : 0, false);
    }
    void onWrite(NimBLECharacteristic *chr, NimBLEConnInfo &connInfo) override
    {
        std::string v = chr->getValue();
        if(ble_may(connInfo) && v.size() >= 4) {
            uint32_t want = (uint32_t)(uint8_t)v[0]
                          | ((uint32_t)(uint8_t)v[1] << 8)
                          | ((uint32_t)(uint8_t)v[2] << 16)
                          | ((uint32_t)(uint8_t)v[3] << 24);
            uint32_t now = millis();
            taskENTER_CRITICAL(&g_ble_mux);
            g_ble_read_num = want;
            g_ble_fromnum_write_count++;
            g_ble_last_io_ms = now;
            taskEXIT_CRITICAL(&g_ble_mux);
        }
    }
};

static MtcBleServerCallbacks g_ble_server_cb;
static MtcBleToRadioCallbacks g_ble_to_cb;
static MtcBleFromRadioCallbacks g_ble_from_cb;
static MtcBleFromNumCallbacks g_ble_num_cb;
static MccBleRxCallbacks g_mc_rx_cb;
static MccBleTxCallbacks g_mc_tx_cb;

/* What phones see. Made when Bluetooth is switched on: after a change of the name the old one
 * stays until it is switched off. MeshCore's app looks for its own prefix, and shows the name
 * that the mesh knows, too. 29 bytes fit in the packet. */
extern "C" const char *lz_ble_name(lz_ble_app_t app)
{
    static char names[2][32];
    const lz_identity_t *me = lz_svc_identity();
    bool mc = app == LZ_BLE_MC;
    char *name = names[mc];
    if(g_ble_ready && mc == g_ble_mc) return name;
    if(mc) snprintf(name, sizeof names[0], "MeshCore-%.*s", mc_utf8_prefix_len(me->long_name, 20), me->long_name);
    else snprintf(name, sizeof names[0], "Limitlezz-%s", me->short_name[0] ? me->short_name : "TDeck");
    return name;
}

/* ---------- the link of the MeshCore app: one message, one notification ---------- */
#define MCC_OUT_N      24
#define MCC_GAP_MS     12                       /* faster than a connection event there is no point */
typedef struct { uint8_t len, b[LZ_MCP_FRAME]; } mcc_out_t;
static mcc_out_t *g_mc_out;                     /* main loop only, as all of this but g_mc_connected */
static int g_mc_out_at, g_mc_out_n;
static bool g_mc_up;
static NimBLECharacteristic *g_mc_tx;
static uint32_t g_mc_sent, g_mc_lost;

extern "C" int lz_mc_link_room(void) { return g_mc_up && g_mc_out ? MCC_OUT_N - g_mc_out_n : 0; }

extern "C" bool lz_mc_link_send(const uint8_t *b, int len)
{
    if(!g_mc_up || !g_mc_out || len < 1 || len > LZ_MCP_FRAME) return false;
    if(g_mc_out_n == MCC_OUT_N) { g_mc_lost++; return false; }
    mcc_out_t *o = &g_mc_out[(g_mc_out_at + g_mc_out_n++) % MCC_OUT_N];
    o->len = (uint8_t)len;
    memcpy(o->b, b, len);
    return true;
}

static bool ble_next_frame(uint8_t *out, int *len);     /* fwd */

static void mc_link_poll(void)
{
    static uint32_t s_conn, s_ms;
    static uint8_t in[MTC_BLE_MAX_PACKET];
    static int in_len;
    bool up = g_mc_connected;
    uint32_t conn = g_ble_connect_count;
    if(up != g_mc_up || (up && conn != s_conn)) {        /* another link, perhaps between two passes */
        g_mc_up = up;
        s_conn = conn;
        g_mc_out_at = g_mc_out_n = in_len = 0;
        lz_mcp_link(up);
        lz_dbg_log(LZ_DBG_SYS, NULL, up ? "ble MeshCore app connected" : "ble MeshCore app disconnected");
    }
    if(!up) return;
    /* one a pass, and only with room for the answer */
    if(lz_mc_link_room() > 1 && (in_len || ble_next_frame(in, &in_len)) && lz_mcp_frame(in, in_len)) in_len = 0;
    lz_mcp_poll();
    uint32_t now = millis();
    if(!g_mc_out_n || now - s_ms < MCC_GAP_MS || !g_mc_tx) return;
    mcc_out_t *o = &g_mc_out[g_mc_out_at];
    s_ms = now;
    if(!g_mc_tx->notify(o->b, o->len, g_pair.conn)) return;      /* no buffer free: the same again */
    g_mc_sent++;
    g_mc_out_at = (g_mc_out_at + 1) % MCC_OUT_N;
    g_mc_out_n--;
}

extern "C" void lz_mtc_ble_begin(void)
{
    if(g_ble_ready) return;
    const char *name = lz_ble_name(g_ble_mc ? LZ_BLE_MC : LZ_BLE_MT);

    if(!NimBLEDevice::init(name)) return;   /* controller init failed: leave g_ble_ready false */
    NimBLEDevice::setMTU(MTC_BLE_ATT_MTU);
    /* Always with the PIN from our screen, a new one each time (onPassKeyDisplay), and only
     * the pairing that cannot be broken by listening in (Secure Connections). */
    NimBLEDevice::setSecurityAuth(true, true, true);     /* remember, against a man in the middle, SC */
    NimBLEDevice::setSecurityIOCap(BLE_HS_IO_DISPLAY_ONLY);
    ble_hs_cfg.sm_sc_only = 1;                           /* init() resets the others, so all of them each time */
    mt_pair_reset(&g_pair);
    g_ble_server = NimBLEDevice::createServer();
    g_ble_server->setCallbacks(&g_ble_server_cb, false);

    NimBLEService *svc = g_ble_server->createService(MTC_BLE_SERVICE_UUID);
    g_ble_fromradio = svc->createCharacteristic(MTC_BLE_FROM_UUID,
                                                NIMBLE_PROPERTY::READ | MTC_BLE_PAIRED_READ | NIMBLE_PROPERTY::NOTIFY,
                                                MTC_BLE_MAX_PACKET);
    g_ble_toradio = svc->createCharacteristic(MTC_BLE_TO_UUID,
                                              NIMBLE_PROPERTY::WRITE | MTC_BLE_PAIRED_WRITE,
                                              MTC_BLE_MAX_PACKET);
    g_ble_fromnum = svc->createCharacteristic(MTC_BLE_FROMNUM_UUID,
                                              NIMBLE_PROPERTY::READ | MTC_BLE_PAIRED_READ | NIMBLE_PROPERTY::NOTIFY |
                                              NIMBLE_PROPERTY::WRITE | MTC_BLE_PAIRED_WRITE,
                                              4);
    g_ble_fromradio->setCallbacks(&g_ble_from_cb);
    g_ble_toradio->setCallbacks(&g_ble_to_cb);
    g_ble_fromnum->setCallbacks(&g_ble_num_cb);
    ble_set_fromnum(0, false);

    NimBLEService *mc = g_ble_server->createService(MCC_BLE_SERVICE_UUID);
    NimBLECharacteristic *mc_rx = mc->createCharacteristic(MCC_BLE_RX_UUID, NIMBLE_PROPERTY::WRITE | MTC_BLE_PAIRED_WRITE, LZ_MCP_FRAME);
    g_mc_tx = mc->createCharacteristic(MCC_BLE_TX_UUID, NIMBLE_PROPERTY::READ | MTC_BLE_PAIRED_READ | NIMBLE_PROPERTY::NOTIFY, LZ_MCP_FRAME);
    mc_rx->setCallbacks(&g_mc_rx_cb);
    g_mc_tx->setCallbacks(&g_mc_tx_cb);
    if(g_ble_mc && !g_mc_out) g_mc_out = (mcc_out_t *)psram_calloc(MCC_OUT_N, sizeof *g_mc_out);

    /* Allocate both rings once (PSRAM preferred — ~66 KB total — internal heap as
     * a fallback). They persist across BLE on/off toggles (the controller is
     * deinited but the PSRAM rings are reused), so only allocate if not present. */
    if(!g_ble_q) {
        g_ble_q = (ble_from_t *)psram_calloc(MTC_BLE_QUEUE_N, sizeof(ble_from_t));
    }
    if(!g_ble_to_q) {
        g_ble_to_q = (ble_to_t *)psram_calloc(MTC_BLE_QUEUE_N, sizeof(ble_to_t));
    }

    g_ble_server->start();
    NimBLEAdvertising *adv = NimBLEDevice::getAdvertising();
    if(g_ble_mc) adv->enableScanResponse(true);          /* before the name: it goes there, as the two do not fit together */
    adv->setName(name);
    adv->addServiceUUID(g_ble_mc ? MCC_BLE_SERVICE_UUID : MTC_BLE_SERVICE_UUID);
    adv->enableScanResponse(true);
    g_ble_ready = true;
}

static void ble_switch(bool on)
{
    if(on) {
        /* BLE controller and the WiFi driver both need internal DMA RAM and can't
         * both be resident — free WiFi first so the controller can init. */
        if(lz_wifi_enabled()) lz_wifi_set_enabled(false);
        if(g_companion) {                     /* one external app bridge at a time */
            lz_dbg_log(LZ_DBG_SYS, NULL, "mt companion off");
            g_companion = false;
        }
        if(lz_mcc_usb_active()) lz_mcc_usb_set_active(false);
        if(!g_ble_ready) lz_mtc_ble_begin();
        if(!g_ble_ready) {                     /* controller init failed (out of RAM): */
            lz_wifi_set_enabled(true);         /* don't strand the user — restore WiFi */
            return;
        }
        if(!g_ble_enabled) lz_dbg_log(LZ_DBG_SYS, NULL, g_ble_mc ? "ble on for MeshCore" : "ble on");
        g_ble_enabled = true;
        NimBLEDevice::startAdvertising();
    } else {
        if(g_ble_enabled) lz_dbg_log(LZ_DBG_SYS, NULL, "ble off");
        g_ble_enabled = false;
        if(!g_ble_ready) return;
        /* Graceful GAP teardown first: stop advertising, drop the phone, and let
         * the host task run its disconnect callbacks... */
        NimBLEDevice::stopAdvertising();
        if(g_ble_server) {
            std::vector<uint16_t> peers = g_ble_server->getPeerDevices();
            for(size_t i = 0; i < peers.size(); i++)
                g_ble_server->disconnect(peers[i]);
        }
        taskENTER_CRITICAL(&g_ble_mux);
        g_ble_connected = g_mc_connected = false;
        g_ble_head = g_ble_count = 0;
        g_ble_to_head = g_ble_to_count = 0;
        g_ble_notify_pending = false;
        g_ble_cfg_active = false;
        taskEXIT_CRITICAL(&g_ble_mux);
        vTaskDelay(pdMS_TO_TICKS(100));        /* ...let disconnect/host events fire */
        /* ...then fully deinit: NimBLEDevice::deinit(true) runs
         * esp_bt_controller_disable()+_deinit(), returning the controller's
         * internal DMA RAM to the heap so WiFi can init again. It does NOT call
         * the one-way esp_bt_controller_mem_release(), so BLE can be re-enabled. */
        NimBLEDevice::deinit(true);
        for(int i = 0; i < 50 && btStarted(); i++) vTaskDelay(pdMS_TO_TICKS(10));
        mt_pair_reset(&g_pair);                /* its task is gone */
        /* server/characteristics are deleted by deinit(true); null our dangling
         * pointers and clear the ready flag so a later begin() rebuilds cleanly.
         * The PSRAM rings are kept and reused. */
        g_ble_server = NULL;
        g_ble_fromradio = g_ble_toradio = g_ble_fromnum = g_mc_tx = NULL;
        g_ble_ready = false;
    }
}

extern "C" void lz_ble_set_app(lz_ble_app_t app)
{
    if(app == lz_ble_app()) return;
    if(app == LZ_BLE_MC && !lz_mcp_start()) return;      /* out of memory */
    if(g_ble_enabled) ble_switch(false);                 /* also from one app to the other: the phone sees another device */
    if(app == LZ_BLE_OFF) return;
    g_ble_mc = app == LZ_BLE_MC;
    ble_switch(true);
}

extern "C" void lz_mtc_ble_set_enabled(bool on) { lz_ble_set_app(on ? LZ_BLE_MT : LZ_BLE_OFF); }

/* ---------- pairing, for the screen ---------- */

extern "C" uint32_t lz_mtc_pair_pin(void)
{
    taskENTER_CRITICAL(&g_ble_mux);
    uint32_t pin = g_pair.pin;
    taskEXIT_CRITICAL(&g_ble_mux);
    return pin;
}
extern "C" bool lz_mtc_pair_wakes(void) { return mt_pair_wakes(&g_pair); }

static void ble_hang_up(bool only_late)
{
    uint32_t now = millis();
    taskENTER_CRITICAL(&g_ble_mux);
    bool yes = only_late ? mt_pair_late(&g_pair, now) : g_pair.at != MT_PAIR_NONE && g_pair.at != MT_PAIR_OPEN;
    uint16_t conn = g_pair.conn;
    if(yes) g_pair.since = now;                          /* once is enough, it takes a moment */
    taskEXIT_CRITICAL(&g_ble_mux);
    if(yes && g_ble_server) g_ble_server->disconnect(conn);
}
extern "C" void lz_mtc_pair_cancel(void) { ble_hang_up(false); }

/* The library keeps the paired phones in flash, in a namespace of its own. */
#define BONDS "nimble_bond"
extern "C" int lz_mtc_ble_phones(void)
{
    if(g_ble_phones >= 0) return g_ble_phones;
    int n = 0;
    Preferences p;
    if(p.begin(BONDS, true)) {
        char key[16];
        for(int i = 1; i <= CONFIG_BT_NIMBLE_MAX_BONDS; i++) {
            snprintf(key, sizeof key, "peer_sec_%d", i);
            if(p.isKey(key)) n++;
        }
        p.end();
    }
    g_ble_phones = n;
    return n;
}

extern "C" bool lz_mtc_ble_forget(void)
{
    lz_ble_app_t was = lz_ble_app();
    lz_ble_set_app(LZ_BLE_OFF);                          /* the library also has them in memory */
    Preferences p;
    bool ok = p.begin(BONDS, false);
    if(ok) { ok = p.clear(); p.end(); }
    g_ble_phones = -1;
    lz_dbg_log(LZ_DBG_SYS, NULL, "ble paired phones forgotten%s", ok ? "" : ": failed");
    lz_ble_set_app(was);
    return ok;
}

/* the next one the phone wrote */
static bool ble_next_frame(uint8_t *out, int *len)
{
    int n = 0;
    if(!g_ble_to_q) return false;
    taskENTER_CRITICAL(&g_ble_mux);
    if(g_ble_to_count > 0) {
        n = g_ble_to_q[g_ble_to_head].len;
        memcpy(out, g_ble_to_q[g_ble_to_head].data, n);
        g_ble_to_head = (g_ble_to_head + 1) % MTC_BLE_QUEUE_N;
        g_ble_to_count--;
    }
    taskEXIT_CRITICAL(&g_ble_mux);
    *len = n;
    return n > 0;
}

extern "C" void lz_mtc_ble_poll(void)
{
    /* Client connect/disconnect happens in NimBLE callbacks on the BLE task;
     * notice the change here on the main loop instead (trace is not thread-safe). */
    static bool s_last_ble_connected;
    if(g_ble_connected != s_last_ble_connected) {
        s_last_ble_connected = g_ble_connected;
        lz_dbg_log(LZ_DBG_SYS, NULL,
                   g_ble_connected ? "ble phone connected" : "ble phone disconnected");
        if(!g_ble_connected) { g_hold_count = 0; mt_admin_link_gone(); }
    }

    /* Drain phone->radio writes here, on the main loop, so the SX1262 is only
     * ever driven from one task (never the BLE host task alongside the TDM
     * scheduler). Copy each frame out under the lock, then transmit unlocked. */
    mc_link_poll();
    static uint8_t frame[MTC_BLE_MAX_PACKET];   /* main-loop only: single-task */
    int flen;
    while(!g_ble_mc && ble_next_frame(frame, &flen)) handle_toradio(frame, flen, true);

    pend_poll();                         /* called every loop, so it also serves USB */
    if(mt_api_channels_changed() && (g_companion || g_ble_connected) && work_ready())
        tell_rebooted();                 /* the app reads everything again */
    if((g_companion || g_ble_connected) && work_ready()) app_channels_poll();
    app_settings_poll();
    ble_config_poll();
    ble_notify_poll();

    static uint8_t s_fails;
    if(g_pair.fails > s_fails) lz_dbg_log(LZ_DBG_SYS, NULL, "ble pairing failed (%d in a row)", g_pair.fails);
    s_fails = g_pair.fails;
    ble_hang_up(true);
    if(g_ble_enabled && g_pair.at == MT_PAIR_NONE && g_ble_ready && !NimBLEDevice::getAdvertising()->isAdvertising())
        NimBLEDevice::startAdvertising();
}

extern "C" int lz_mtc_ble_status(char *buf, int n)
{
    uint32_t latest;
    uint32_t connects, disconnects, connected_since, last_disconnect, last_io;
    uint32_t to_writes, from_reads, fromnum_reads, fromnum_writes;
    int from_q, to_q, last_reason;
    uint16_t mtu, last_to_len;
    bool enabled, connected, syncing, waiting;
    int phones = lz_mtc_ble_phones();
    taskENTER_CRITICAL(&g_ble_mux);
    enabled = g_ble_enabled;
    connected = lz_ble_connected();
    waiting = !connected && g_pair.at != MT_PAIR_NONE;
    latest = g_ble_next_num ? g_ble_next_num - 1 : 0;
    from_q = g_ble_count;
    to_q = g_ble_to_count;
    syncing = g_ble_cfg_active;
    connects = g_ble_connect_count;
    disconnects = g_ble_disconnect_count;
    connected_since = g_ble_connected_since_ms;
    last_disconnect = g_ble_last_disconnect_ms;
    last_io = g_ble_last_io_ms;
    last_reason = g_ble_last_disconnect_reason;
    mtu = g_ble_last_mtu;
    last_to_len = g_ble_last_to_len;
    to_writes = g_ble_to_write_count;
    from_reads = g_ble_from_read_count;
    fromnum_reads = g_ble_fromnum_read_count;
    fromnum_writes = g_ble_fromnum_write_count;
    taskEXIT_CRITICAL(&g_ble_mux);
    uint32_t now = millis();
    const char *state = !enabled ? "off" : connected ? "connected" : waiting ? "not paired yet" : "advertising";
    const char *age_label = connected ? "up" : "down";
    uint32_t age_ms = connected ? (connected_since ? now - connected_since : 0)
                                : (last_disconnect ? now - last_disconnect : 0);
    uint32_t io_age_ms = last_io ? now - last_io : 0;
    return snprintf(buf, n,
                    "BLE companion%s: %s | paired=%d q=%d/%d sync=%s seq=%lu c=%lu d=%lu r=%d mtu=%u "
                    "to=%lu/%uB fr=%lu fn=%lu/%lu %s=%lums io=%lums svc=%.8s mc=%d+%d/%lu-%lu",
                    g_ble_mc ? " (MeshCore app)" : "", state, phones, from_q, to_q, syncing ? "config" : "idle",
                    (unsigned long)latest, (unsigned long)connects,
                    (unsigned long)disconnects, last_reason, (unsigned)mtu,
                    (unsigned long)to_writes, (unsigned)last_to_len,
                    (unsigned long)from_reads, (unsigned long)fromnum_reads,
                    (unsigned long)fromnum_writes, age_label, (unsigned long)age_ms,
                    (unsigned long)io_age_ms, g_ble_mc ? MCC_BLE_SERVICE_UUID : MTC_BLE_SERVICE_UUID,
                    lz_mcp_waiting(), g_mc_out_n, (unsigned long)g_mc_sent, (unsigned long)g_mc_lost);
}

extern "C" int lz_mtc_ble_selftest(char *buf, int n)
{
    /* Don't lazily init here: bringing up the BT controller would steal the
     * internal RAM WiFi needs. Require the companion to be on already. */
    if(!g_ble_ready)
        return snprintf(buf, n, "BLE mailbox selftest: enable BLE first (companion ble on)");
    if(g_pair.at != MT_PAIR_NONE || g_ble_count || g_ble_mc)
        return snprintf(buf, n, "BLE mailbox selftest skipped (active connection/queue)");
    bool old_enabled = g_ble_enabled;
    bool old_connected = g_ble_connected;
    int old_head = g_ble_head;
    uint32_t old_next = g_ble_next_num;
    uint32_t old_read = g_ble_read_num;
    bool old_notify_pending = g_ble_notify_pending;
    uint32_t old_notify_value = g_ble_notify_value;
    uint32_t old_notify_due = g_ble_notify_due_ms;

    uint8_t sample[2] = { 0x38, 0x2A };   /* FromRadio.config_complete_id = 42 */
    g_ble_enabled = true;
    g_ble_connected = true;
    g_ble_head = g_ble_count = 0;
    g_ble_read_num = g_ble_next_num;
    ble_enqueue_fromradio(sample, sizeof sample);
    bool ok = g_ble_count == 1 && g_ble_q && g_ble_q[0].len == sizeof sample &&
              memcmp(g_ble_q[0].data, sample, sizeof sample) == 0 &&
              g_ble_q[0].num == old_next;

    g_ble_enabled = old_enabled;
    g_ble_connected = old_connected;
    g_ble_head = old_head;
    g_ble_count = 0;
    g_ble_next_num = old_next;
    g_ble_read_num = old_read;
    g_ble_notify_pending = old_notify_pending;
    g_ble_notify_value = old_notify_value;
    g_ble_notify_due_ms = old_notify_due;
    ble_set_fromnum(g_ble_next_num ? g_ble_next_num - 1 : 0, false);

    return snprintf(buf, n, "BLE mailbox enqueue/fromnum -> %s", ok ? "PASS" : "FAIL");
}

/* ---------- serial frame reader ---------- */
extern "C" void lz_mtc_poll(void)
{
    static uint8_t buf[600];
    static int state = 0, want = 0, idx = 0;
    while(Serial.available()) {
        uint8_t c = (uint8_t)Serial.read();
        switch(state) {
            case 0: state = (c == 0x94) ? 1 : 0; break;
            case 1: state = (c == 0xC3) ? 2 : (c == 0x94 ? 1 : 0); break;
            case 2: want = c << 8; state = 3; break;
            case 3: want |= c; idx = 0;
                    state = (want > 0 && want <= (int)sizeof buf) ? 4 : 0; break;
            case 4: buf[idx++] = c;
                    if(idx >= want) { handle_toradio(buf, want, false); state = 0; }
                    break;
        }
    }
}

/* ---------- mode control + self-test ---------- */
extern "C" void lz_mtc_set_active(bool on)
{
    if(on && lz_mcc_usb_active()) lz_mcc_usb_set_active(false);
    if(on && g_ble_enabled) lz_mtc_ble_set_enabled(false);
    if(g_companion != on) lz_dbg_log(LZ_DBG_SYS, NULL, on ? "mt companion on" : "mt companion off");
    g_companion = on;
    mt_admin_link_gone();
    if(on && work_ready()) {
        reset_fromradio_ids();
        tell_rebooted();
    }
}

/* loopback self-test: synthesize a want_config_id ToRadio and confirm the
 * emitted FromRadio stream is well-framed and ends with config_complete_id.
 * Captures send_frame output to a buffer instead of the wire. */
extern "C" int lz_mtc_selftest(char *out, int n)
{
    if(!work_ready()) return snprintf(out, n, "out of memory -> FAIL");
    /* temporarily capture frames */
    g_cap = NULL; g_caplen = 0; g_capcap = 0; g_cap_overflow = false; g_capturing = true;
    bool was = g_companion; g_companion = true;
    reset_fromradio_ids();
    usb_config_sync(0x1234abcd);
    static const uint8_t heartbeat[2] = { (7 << 3) | 2, 0 };
    handle_toradio(heartbeat, sizeof heartbeat, false);
    g_companion = was; g_capturing = false;

    /* walk frames, confirm the full handshake content the app needs is present */
    int p = 0, frames = 0; uint32_t nonce = 0;
    bool my_info = false, meta = false, cfg = false, chan = false, complete = false, alive = false;
    while(p + 4 <= g_caplen) {
        if(g_cap[p] != 0x94 || g_cap[p+1] != 0xC3) break;
        int len = (g_cap[p+2] << 8) | g_cap[p+3]; p += 4;
        if(p + len > g_caplen) break;
        const uint8_t *f = g_cap + p;
        int field = 0;                     /* FromRadio payload_variant field */
        int q = 0;
        while(q < len) {
            uint64_t key = 0; int sh = 0;
            while(q < len) { uint8_t x = f[q++]; key |= (uint64_t)(x & 0x7F) << sh; if(!(x & 0x80)) break; sh += 7; }
            int ff = key >> 3, wire = key & 7;
            if(wire == 0) {
                uint64_t v = 0; sh = 0;
                while(q < len) { uint8_t x = f[q++]; v |= (uint64_t)(x & 0x7F) << sh; if(!(x & 0x80)) break; sh += 7; }
                if(ff == 7) { field = ff; nonce = (uint32_t)v; }
            } else if(wire == 2) {
                uint64_t l = 0; sh = 0;
                while(q < len) { uint8_t x = f[q++]; l |= (uint64_t)(x & 0x7F) << sh; if(!(x & 0x80)) break; sh += 7; }
                if(ff != 1) field = ff;
                if((uint64_t)q + l > (uint64_t)len) { q = len; break; }
                q += (int)l;
            } else if(wire == 5) q += 4;
            else if(wire == 1) q += 8;
            else break;
        }
        if(field == 3)  my_info = true;
        if(field == 13) meta = true;
        if(field == 5)  cfg = true;
        if(field == 10) chan = true;
        if(field == 7)  complete = true;
        if(field == 11) alive = complete;      /* heartbeat answered after the sync */
        frames++; p += len;
    }
    bool ok = !g_cap_overflow && my_info && meta && cfg && chan && complete && alive && nonce == 0x1234abcd;
    int written = snprintf(out, n, "%d frames | my_info=%d metadata=%d fw=%s min_app=%u config=%d channel=%d complete=%d heartbeat=%d nonce=%08x%s -> %s",
                           frames, my_info, meta, MT_API_FW_VERSION,
                           (unsigned)MT_API_MIN_APP_VERSION, cfg, chan, complete, alive,
                           (unsigned)nonce,
                           g_cap_overflow ? " overflow" : "", ok ? "PASS" : "FAIL");
    free(g_cap);
    g_cap = NULL; g_caplen = 0; g_capcap = 0;
    return written;
}

#endif /* LZ_TARGET_TDECK */