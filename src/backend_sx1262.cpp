/**
 * Real Meshtastic radio backend for the LilyGO T-Deck (SX1262 via RadioLib).
 *
 * Implements the lz_backend_* contract from services/mesh.h: drives the
 * SX1262 on the default LongFast channel, decodes inbound Meshtastic packets
 * into lz_core_on_* events, and transmits text with CSMA + managed-flood
 * rebroadcast. All RF/protocol constants are sourced from the Meshtastic
 * firmware (master) — see mtproto.c and the comments below.
 *
 * Constants verified against meshtastic/firmware master (2026-06):
 *   pins  variants/esp32s3/t-deck/variant.h
 *   modem MeshRadio.h modemPresetToParams() LONG_FAST + US915 RDEF
 *   wire  RadioInterface.h PacketHeader, CryptoEngine.cpp, Channels.cpp
 */
#ifdef LZ_TARGET_TDECK

#include <Arduino.h>
#include "lz_radio.h"
#include <esp_heap_caps.h>
#include <Preferences.h>
#include <Ed25519.h>            /* rweather/Crypto — the lib MeshCore verifies adverts with */
#include "services/mesh.h"
#include "services/mtproto.h"
#include "services/mt_trace.h"
#include "services/mt_position.h"
#include "services/mt_preset.h"
#include "services/mcproto.h"
#include "services/phone_mc.h"
#include "services/mc_x25519.h"
#include "mtpki.h"
#include "services/debug_trace.h"
#include "services/cold_mem.h"

/* MeshCore identity persistence (store.c) */
extern "C" void lz_store_save_mc_key(const uint8_t *prv32);
extern "C" bool lz_store_load_mc_key(uint8_t *prv32);

/* Meshtastic companion bridge (mt_companion.cpp) */
extern "C" void lz_mtc_on_packet(const mt_frame_t *f, const mt_data_t *d, float snr, int rssi, bool pki, int slot);
extern "C" void lz_mtc_note_echo(uint32_t id);
extern "C" void lz_mtc_note_tx(uint32_t id, bool sent);   /* a queued message left the radio, or never will */

/* ---- T-Deck SX1262 pin map (variant.h) ---- */
#define PIN_LORA_NSS    9
#define PIN_LORA_DIO1   45
#define PIN_LORA_BUSY   13      /* labeled LORA_DIO2 in variant.h, wired to BUSY */
#define PIN_LORA_RESET  17

/* ---- LONG_FAST / US915 (MeshRadio.h, RadioInterface.cpp) ---- */
#define RF_FREQ_MHZ     906.875f    /* US default LongFast slot 19 */
#define RF_BW_KHZ       250.0f
#define RF_SF           11
#define RF_CR           5           /* 4/5 */
#define RF_SYNCWORD     0x2B        /* RadioLib expands to 0x2B2B on SX126x */
#define RF_PREAMBLE     16
#define RF_TX_DBM       22          /* SX1262 PA max; region cap is 30 */
#define RF_TCXO_V       1.8f

/* shares the global SPI bus that main_tdeck sets up (SCK40/MISO38/MOSI41) */
static LzRadioHal radio_hal(PIN_LORA_NSS, PIN_LORA_BUSY);
static LzRadio radio(&radio_hal, PIN_LORA_NSS, PIN_LORA_DIO1, PIN_LORA_RESET, PIN_LORA_BUSY);

static volatile bool g_chip_lost;         /* the SX1262 needs a hardware reset; chip_service() does it */
static volatile bool g_dio_flag;          /* DIO1 rose: RX_DONE while listening, TX_DONE while g_tx_cur >= 0 */
static bool          g_ok;
static int           g_begin_state = 0x7FFF;   /* RadioLib begin() return code */
static lz_radio_stats_t g_stats;
static uint32_t      g_airtime_ms;        /* cumulative TX airtime */
static uint32_t      g_boot_ms;
static int           g_tx_cur = -1;       /* TX queue slot on the air now; -1 = not transmitting */

/* ================= one radio, two networks =================
 * Two RF profiles share the SX1262. With both networks on, radio_hop.h switches
 * between them and owns the radio; with one on, that profile has it 100% and the
 * code below drives the radio from the main loop (no switching).
 * MeshCore params verified against meshcore-dev/MeshCore (US: 910.525 / 62.5 /
 * SF7 / CR4-5 / sync PRIVATE / preamble 32). */
typedef struct { float freq, bw; uint8_t sf, cr; uint16_t preamble; uint8_t sync; } rf_prof_t;
enum { PROF_MT = 0, PROF_MC = 1 };
static rf_prof_t g_prof[2] = {
    { RF_FREQ_MHZ, RF_BW_KHZ, RF_SF, RF_CR, RF_PREAMBLE, RF_SYNCWORD },          /* Meshtastic LongFast */
    { 910.525f,    62.5f,     7,     5,     32,          RADIOLIB_SX126X_SYNC_WORD_PRIVATE }, /* MeshCore US */
};

static bool     g_net_mt = true;          /* Meshtastic enabled */
static bool     g_net_mc = false;         /* MeshCore enabled   */
static int      g_active = PROF_MT;       /* profile the radio is tuned to now */
static int      g_airtime_mode = LZ_AIRTIME_DEFAULT;
static const mt_preset_t *g_mt = mt_preset_by(MT_PRESET_DEFAULT);        /* what g_prof[PROF_MT] is made from */
static const uint32_t SLOT_TOTAL_MS = 500;      /* both on, slots mode: one round */
static uint32_t g_rx_mt, g_rx_mc;         /* packets handled per network */
static uint32_t g_tx_n[2], g_crc_n[2];    /* frames sent; bad packets while on one network */

static uint32_t slot_ms_for(int which)
{
    int mt_pct, mc_pct;
    lz_airtime_split_pct(g_airtime_mode, &mt_pct, &mc_pct);
    uint32_t pct = (uint32_t)(which == PROF_MT ? mt_pct : mc_pct);
    return (SLOT_TOTAL_MS * pct + 50u) / 100u;
}

/* Time after entering RX before the instantaneous RSSI means anything. It also
 * covers the TCXO start-up (5 ms), during which an SPI command would block. */
static const uint32_t RX_SETTLE_MS = 8;
static bool     g_listening;              /* radio is in RX (false = parked in standby) */
static uint32_t g_rx_settle_until;

static uint32_t g_rx_ms;                  /* one network on: last packet */
static uint32_t g_pre_ms;                 /* one network on: a preamble was detected then (0 = none) */

/* Enter RX. PREAMBLE_DETECTED and HEADER_VALID are not in RadioLib's default RX IRQ
 * set, and the chip only reports enabled IRQs, so ask for them: every "mid-packet"
 * check needs them. DIO1 rises on a preamble and on RX_DONE. */
static void rx_start(void)
{
    radio.startReceive(RADIOLIB_SX126X_RX_TIMEOUT_INF,
                       RADIOLIB_SX126X_IRQ_RX_DEFAULT | RADIOLIB_SX126X_IRQ_HEADER_VALID | RADIOLIB_SX126X_IRQ_PREAMBLE_DETECTED,
                       RADIOLIB_SX126X_IRQ_RX_DONE | RADIOLIB_SX126X_IRQ_PREAMBLE_DETECTED);
    g_listening = true;
    g_pre_ms = 0;
    g_rx_settle_until = millis() + RX_SETTLE_MS;
}

/* retune the radio to a profile and resume RX (the "switch modes" step).
 * Never call this while a frame is on the air. */
static void apply_profile(int which)
{
    if(!g_ok || g_chip_lost) return;
    const rf_prof_t *p = &g_prof[which];
    g_active = which;
    /* a chip that hangs costs 20 ms, not that much per command */
    bool up = radio.ready();
    if(up) { radio.standby();                       up = radio.ready(); }
    if(up) { radio.setFrequency(p->freq);           up = radio.ready(); }
    if(up) { radio.setBandwidth(p->bw);             up = radio.ready(); }
    if(up) { radio.setSpreadingFactor(p->sf);       up = radio.ready(); }
    if(up) { radio.setCodingRate(p->cr);            up = radio.ready(); }
    if(up) { radio.setSyncWord(p->sync);            up = radio.ready(); }
    if(up) { radio.setPreambleLength(p->preamble);  up = radio.ready(); }
    if(up) rx_start();
    else   g_chip_lost = true;
}

static void rx_push(int prof, const uint8_t *buf, int len, float snr, int rssi);   /* fwd */

/* drain a completed frame on the current profile. DIO1 is shared with TX_DONE,
 * so this does nothing during a transmit and confirms RX_DONE before reading.
 * The pin level backs up the edge flag. */
static void drain_rx(void)
{
    if(g_tx_cur >= 0) return;
    if(!g_dio_flag && digitalRead(PIN_LORA_DIO1) == LOW) return;
    g_dio_flag = false;
    uint16_t irq = radio.irqs();
    if(irq & RADIOLIB_SX126X_IRQ_PREAMBLE_DETECTED) {
        g_pre_ms = (millis() - 1) | 1u;                 /* never in the future. Noise does this too: tx_service() waits for a header, not longer */
        radio.irqClear(RADIOLIB_SX126X_IRQ_PREAMBLE_DETECTED);
    }
    if(!(irq & RADIOLIB_SX126X_IRQ_RX_DONE)) return;    /* preamble only, or a stale edge */
    uint8_t buf[256];
    int len = radio.getPacketLength();
    if(len <= 0 || len > (int)sizeof buf) { rx_start(); return; }
    int st = radio.readData(buf, len);
    rx_start();
    if(st == RADIOLIB_ERR_NONE) g_rx_ms = millis();
    if(st != RADIOLIB_ERR_NONE) { g_crc_n[g_active]++; return; }
    float snr = radio.getSNR();
    rx_push(g_active, buf, len, snr, (int)radio.getRSSI());
}

/* dedup ring of recently-seen (from,id) so we don't reprocess/rebroadcast */
#define SEEN_N 128         /* a relay may wait several seconds, a repeated DM 20 */
static struct { uint32_t from, id; } g_seen[SEEN_N];
static int g_seen_head;

static bool seen_before(uint32_t from, uint32_t id)
{
    for(int i = 0; i < SEEN_N; i++)
        if(g_seen[i].from == from && g_seen[i].id == id) return true;
    g_seen[g_seen_head].from = from;
    g_seen[g_seen_head].id = id;
    g_seen_head = (g_seen_head + 1) % SEEN_N;
    return false;
}

/* MeshCore dedup: a message reflooded by several repeaters arrives multiple
 * times. The path bytes change but the payload ([hash][mac][ciphertext]) is
 * identical, so its hash h tells duplicates. */
#define MC_SEEN_N 64        /* busy tree/repeater meshes reflood a lot; keep a deep ring */
static uint32_t g_mc_seen[MC_SEEN_N];
static int      g_mc_seen_head;
static bool mc_seen_before(uint32_t h)
{
    for(int i = 0; i < MC_SEEN_N; i++) if(g_mc_seen[i] == h) return true;
    g_mc_seen[g_mc_seen_head] = h;
    g_mc_seen_head = (g_mc_seen_head + 1) % MC_SEEN_N;
    return false;
}

/* Does anybody hear us? Neighbours repeat our packets, so they come back. Counted are those
 * that everybody who hears them should repeat: no acks, and none for neighbours only. Their id
 * is that of the packet, on MeshCore its hash. */
#define OWN_N    16
#define OWN_ROW  8          /* so many in a row that nobody repeated are worth a line in the error log */
static struct { uint32_t id; uint8_t prof; bool back; } g_own[OWN_N];      /* the last ones */
static int g_own_head;
static struct {
    uint32_t sent, back;                      /* `rf` */
    uint32_t row, others, ms;                 /* the last `row` did not come back, `others` did meanwhile; ms: the last one went out */
    bool     told;
} g_own_n[2];
static struct { uint32_t id, relay[16]; uint8_t n; } g_adv_back;           /* who repeated our last advert to all */

static void own_sent(int prof, uint32_t id)
{
    for(int i = 0; i < OWN_N; i++) if(g_own[i].id == id && g_own[i].prof == prof) return;      /* once more the same */
    g_own[g_own_head] = { id, (uint8_t)prof, false };
    g_own_head = (g_own_head + 1) % OWN_N;
    auto &o = g_own_n[prof];
    o.sent++;
    if(!o.row++) o.others = 0;
    o.ms = millis();
}

/* somebody does: a packet of ours was repeated or answered */
static void own_heard(int prof) { g_own_n[prof].row = 0; g_own_n[prof].told = false; }

/* we are among others now: nobody there repeats these any more */
static void own_forget(int prof)
{
    for(int i = 0; i < OWN_N; i++) if(g_own[i].prof == prof) g_own[i].back = true;
    g_own_n[prof].others = 0;
    own_heard(prof);
}

/* Is the packet that came in one of ours? */
static bool own_back(int prof, uint32_t id)
{
    for(int i = 0; id && i < OWN_N; i++) {
        if(g_own[i].id != id || g_own[i].prof != prof) continue;
        if(!g_own[i].back) { g_own[i].back = true; g_own_n[prof].back++; }
        own_heard(prof);
        return true;
    }
    return false;
}

/* A neighbour has repeated a packet of somebody else. If that never happens to ours, say so once. */
static void others_back(int prof)
{
    auto &o = g_own_n[prof];
    if(++o.others < OWN_ROW || o.row < OWN_ROW || o.told || millis() - o.ms < 30000) return;       /* the last one may still come */
    o.told = true;
    lz_dbg_log(LZ_DBG_ERR, NULL, "radio: neighbours repeated none of our last %lu packets on %s, but %lu of others",
               (unsigned long)o.row, prof == PROF_MT ? "Meshtastic" : "MeshCore", (unsigned long)o.others);
}

static bool send_nodeinfo(uint32_t to, bool want_response, uint32_t request_id = 0, uint32_t delay_ms = 0, uint32_t chan = 0);
static void send_routing(uint32_t to, uint32_t req_id, int error, uint8_t hop_limit, uint32_t chan = 0, bool again = false);
static void answer_nodeinfo(const mt_frame_t *f, uint32_t chan);
static bool key_ask(uint32_t to);
static void pend_fail(int i);
static uint32_t g_nodeinfo_next;         /* our next NodeInfo to all is due then */
#define MT_HELLO_MS 5000                 /* so soon after we changed to another mesh */

/* DMs to a node whose key we don't have yet are queued here while we request the
 * key, then sent for real once it arrives — so a DM never silently falls back to
 * PSK (which modern nodes ignore). A request is a long frame to the whole mesh and
 * a relayed answer takes up to 20 s, so: at once, after 10 s, after 60 s, and once
 * more if the node is heard after that. */
#define LZ_PEND_N       6
#define KEY_ASKS        3
#define KEY_GIVE_UP_MS  180000u
#define KEY_ASK_GAP_MS  9000u          /* never ask the same node more often */
static const uint32_t KEY_ASK_AT[KEY_ASKS] = { 0, 10000, 60000 };
static struct { lz_mt_packet_t pkt; uint32_t since; uint8_t asked; bool used; } g_pend[LZ_PEND_N];
static volatile bool g_rxlog;     /* serial: log inbound MT packet metadata + decode */
extern "C" void lz_backend_set_rxlog(bool on) { g_rxlog = on; }
extern "C" bool lz_backend_rxlog_enabled(void) { return g_rxlog; }

/* ---- minimal Meshtastic User decode (NodeInfo payload) ---- */
static void parse_user(const uint8_t *b, int len, uint32_t from, float snr)
{
    char id[16] = {0}, longn[24] = {0}, shortn[6] = {0};
    int hw = 0, role = 0, pos = 0;  /* role absent = CLIENT */
    const uint8_t *pubkey = NULL;   /* User.public_key (field 8), 32 bytes */
    while(pos < len) {
        if(pos >= len) break;
        uint8_t tag = b[pos++];
        int field = tag >> 3, wire = tag & 7;
        if(wire == 2) {
            /* length is a protobuf varint, not a single byte (stock nodes can
             * send fields >= 128 bytes; decode properly for interop) */
            uint64_t l = 0; int sh = 0;
            while(pos < len && sh < 64) { uint8_t x = b[pos++]; l |= (uint64_t)(x & 0x7F) << sh; if(!(x & 0x80)) break; sh += 7; }
            if((uint64_t)pos + l > (uint64_t)len) break;
            const char *s = (const char *)(b + pos);
            int li = (int)l;
            if(field == 1) snprintf(id, sizeof id, "%.*s", li < 15 ? li : 15, s);
            else if(field == 2) snprintf(longn, sizeof longn, "%.*s", li < 23 ? li : 23, s);
            else if(field == 3) snprintf(shortn, sizeof shortn, "%.*s", li < 5 ? li : 5, s);
            else if(field == 8 && li == 32) pubkey = b + pos;   /* X25519 public key */
            pos += li;
        } else if(wire == 0) {
            uint64_t v = 0; int sh = 0;
            while(pos < len) { uint8_t x = b[pos++]; v |= (uint64_t)(x & 0x7F) << sh; if(!(x & 0x80)) break; sh += 7; }
            if(field == 5) hw = (int)v;
            else if(field == 7) role = (int)v;
        } else if(wire == 5) pos += 4;
        else if(wire == 1) pos += 8;
        else break;
    }
    if(g_rxlog) Serial.printf("[ni] from=!%08x name='%s' short='%s' hw=%d pubkey=%s (userlen=%d)\n",
                              (unsigned)from, longn, shortn, hw, pubkey ? "YES" : "no", len);
    lz_core_on_nodeinfo(from, id[0] ? id : NULL, longn[0] ? longn : NULL,
                        shortn[0] ? shortn : NULL, role,
                        hw > 0 ? lz_svc_mt_hw_label(hw) : NULL, snr);
    if(pubkey) lz_core_on_pubkey(from, pubkey);      /* pend_service() sends the DMs that waited for it */
}

/* ================= transmit queue =================
 * tx_frame() only queues; tx_service()/tx_poll() run from lz_backend_loop() and
 * never wait. One frame is on the air at a time (g_tx_cur), and nothing retunes
 * or reconfigures the radio until it finishes or times out. */
#define TXQ_N            12
#define TXQ_BG_RESERVE   4        /* slots background traffic must leave for user sends and ACKs */
#define TX_BUSY_MAX_MS   4000     /* MeshCore: channel busy for this long: send anyway, as its own firmware does */
#define TX_HW_TRIES      2        /* attempts when the radio itself fails */
#define TX_LOST          1        /* not a RadioLib code: nothing went out, because the chip needs a reset first */
#define TX_PART_GAP_MS   400      /* end of one multipart frame -> start of the next */
#define TX_HOLD_MS       450      /* keep a slot for a frame due this soon (>= every not-before delay), see hold_ms() */
#define TX_OTHER_WAIT_MS 3000     /* a frame for the other profile goes first after waiting this long */
/* A frame this long overdue is dropped (busy channel, radio out of order), and
 * the user is told if it was a message. Longer with a slow preset, see overdue_ms(). */
#define TX_RELAY_MAX_MS  5000
#define TX_ACK_MAX_MS    10000    /* the sender has repeated its packet by then, and gets a new one */
#define TX_MSG_MAX_MS    60000
#define RELAY_SLOTS_MS   3000     /* both networks on in slots: relays wait this much longer (relay_delay_ms) */

enum { TXF_BG = 1,      /* background: refused when the queue is nearly full */
       TXF_RELAY = 2,   /* only sent while its own profile has the radio; expires */
       TXF_FORCE = 4,   /* allowed even when its network is switched off */
       TXF_ACK = 8,     /* somebody repeats a packet until this arrives: goes first */
       TXF_NEXTHOP = 16,     /* a relay we were asked for by name: never cancelled */
       TXF_POS = 32 };       /* says where we are: can be taken back, see lz_backend_withdraw_position() */
/* who to tell when a queued frame could not be sent */
enum { TXK_NONE = 0, TXK_MT_MSG, TXK_MT_ACK, TXK_MT_NODEINFO, TXK_MC_PUBLIC, TXK_MC_DM, TXK_MC_LOGIN, TXK_MC_CLI, TXK_MC_ADVERT, TXK_MC_ACK };

typedef struct {
    bool     used;
    bool     sign;                /* our advert still needs its signature: not to be sent yet */
    uint8_t  prof, flags, kind;
    uint8_t  hw_tries;
    uint32_t busy_ms;             /* first found the channel busy (0 = not yet) */
    uint8_t  burst;               /* non-zero: parts of one message, sent in order with a gap */
    uint16_t len;
    int8_t   snr;                 /* relay: how well we heard it, sets the delay */
    uint32_t seq, enq_ms, not_before;
    uint32_t due_ms;              /* first not_before: backing off does not move it */
    uint32_t from;                /* relay: who wrote the packet */
    uint32_t rx_hold_until;       /* cap on waiting for an inbound frame (0 = not waiting yet) */
    uint32_t dwell_from, dwell_ms;   /* both networks on: an answer comes this long after sending */
    uint32_t toa_us;              /* time on air */
    uint32_t chan;                /* TXF_POS: mt_channel_t.id */
    uint32_t pkt_id;              /* TXK_MC_ADVERT: name it carries; TXK_MT_MSG, relay; TXK_MT_ACK: the packet it is for */
    uint8_t  pub[32];             /* TXK_MC_DM / LOGIN / CLI: the peer */
    char     name[24];
    char     text[LZ_TEXT_MAX];   /* TXK_MC_PUBLIC / DM: shown again if it fails */
    uint8_t  frame[256];
} txq_t;
static txq_t   *g_txq;            /* PSRAM; NULL = no radio */
static uint32_t g_tx_seq;
static uint8_t  g_tx_burst;
static uint32_t g_tx_deadline;    /* give up on TX_DONE after this */

/* radio settings changed while the radio may be busy; the loop applies them */
static bool g_cfg_net, g_cfg_tune, g_cfg_power, g_cfg_front, g_cfg_mt;
/* RadioLib leaves the transmitter's over-current limit at 60 mA, but 22 dBm needs
 * 118 mA, and the receiver in its less sensitive power-saving gain */
static int  g_ocp_ma = 140;
static bool g_rx_boost = true;
static int  g_tx_dbm = RF_TX_DBM;         /* also remembers a setting made before init */
static int  g_mc_path;                    /* path IDs of our MeshCore floods, see mc_set_path_mode() */

static void tx_failed(const txq_t *e);    /* fwd */
static void tx_sent(const txq_t *e, uint32_t now);   /* fwd */

static bool time_reached(uint32_t now, uint32_t t) { return (int32_t)(now - t) >= 0; }

/* Meshtastic's waits, written down for LongFast. Those between frames go by the unit of its
 * random waits, those for whole frames by the longest one. Nothing changes with LongFast. */
static uint32_t mt_wait(uint32_t ms) { return mt_preset_wait(g_mt, ms); }
static uint32_t prof_airtime_us(const rf_prof_t *p, int len);        /* fwd */
static uint32_t mt_wait_long(uint32_t ms)
{
    static const rf_prof_t LONGFAST = { RF_FREQ_MHZ, RF_BW_KHZ, RF_SF, RF_CR, RF_PREAMBLE, RF_SYNCWORD };
    return (uint32_t)((uint64_t)ms * prof_airtime_us(&g_prof[PROF_MT], 255) / prof_airtime_us(&LONGFAST, 255));
}
static uint32_t at_least(uint32_t a, uint32_t b) { return a > b ? a : b; }
static uint32_t hold_ms(int prof) { return prof == PROF_MT ? mt_wait(TX_HOLD_MS) : TX_HOLD_MS; }
/* A neighbour's ack starts within 7 of those units. 104 ms: the start of its preamble, and
 * some time to spare. 300 ms with LongFast */
static uint32_t ack_dwell_mt(void)
{
    return mt_wait(196) + 104 + (uint32_t)(6 * fmaxf(mt_preset_symbol_ms(g_mt) - 8.192f, 0));
}

/* How long a relay waits before it goes out, as in firmware 2.7.26 (RadioInterface::
 * getTxDelayMsecWeighted, CLIENT role): 16 slots for routers to go first, then a
 * random part of a window that grows with the SNR, so the farthest node relays
 * first and those close to the sender hear it and stay silent. 0.45-7.6 s. In slots
 * we miss a good part of the others' relays, so give them time for more of them. */
static bool in_slots(void);              /* fwd */
static uint32_t relay_delay_ms(int snr)
{
    uint32_t slot = mt_preset_slot_ms(g_mt);                          /* 28 ms */
    if(snr < -20) snr = -20;
    if(snr > 10)  snr = 10;
    int cw = 3 + (snr + 20) * 5 / 30;                                 /* 3..8 */
    return 2 * 8 * slot + (esp_random() % (1UL << cw)) * slot + (in_slots() ? mt_wait(RELAY_SLOTS_MS) : 0);
}

/* wait after finding the channel busy */
static uint32_t tx_backoff_ms(const txq_t *e)
{
    if(e->flags & TXF_RELAY) return relay_delay_ms(e->snr);
    uint32_t ms = (e->flags & TXF_ACK) ? 20 + (esp_random() & 0x3F) : 50 + (esp_random() & 0xFF);
    return e->prof == PROF_MT ? mt_wait(ms) : ms;
}

/* A check found the channel busy: try again later. true = send it anyway, only on
 * MeshCore and only when all checks for that long said busy. Meshtastic frames
 * always wait for a free channel (or until tx_expire). */
static bool tx_busy(txq_t *e, uint32_t now)
{
    bool first = !e->busy_ms || (int32_t)(now - e->not_before) > TX_BUSY_MAX_MS;     /* or not checked for long */
    if(first) e->busy_ms = (now - 1) | 1u;
    else if(e->prof == PROF_MC && now - e->busy_ms > TX_BUSY_MAX_MS) { e->busy_ms = 0; return true; }
    e->not_before = now + tx_backoff_ms(e);
    return false;
}

/* Noise floor per network in dBm (0 = not measured): follows quiet readings at once
 * and louder ones slowly, so packets do not lift it but a new source of noise does. */
static float g_floor[2];
static void floor_add(int p, float dbm)
{
    if(dbm > -50.0f || dbm < -140.0f) return;             /* not a reading of an idle channel */
    float d = dbm - g_floor[p];
    if(g_floor[p] == 0) g_floor[p] = dbm;
    else g_floor[p] += d < 6.0f ? d / 16.0f : 0.01f;
}
static bool chan_loud(int p, float dbm) { return dbm >= (g_floor[p] < 0 ? g_floor[p] + 10.0f : -95.0f); }

static volatile bool g_cad_on = true;                      /* `rf cad` */

static struct { uint32_t queued, sent, cancelled, expired, better; } g_relays;   /* `rf` */
static uint32_t g_tx_expired;

/* The search for LoRa symbols is over, or took too long: may the frame go out? */
static bool cad_clear(txq_t *e, uint16_t irq, uint32_t now);

#include "radio_hop.h"
#include "radio_keys.h"

static bool cad_clear(txq_t *e, uint16_t irq, uint32_t now)
{
    if(irq & RADIOLIB_SX126X_IRQ_CAD_DETECTED) g_hs.cad_busy++;
    else if(irq & RADIOLIB_SX126X_IRQ_CAD_DONE) return true;
    else { g_hs.cad_late++; if(e->prof == PROF_MC) return true; }      /* Meshtastic: no answer is no free channel */
    if(!tx_busy(e, now)) return false;
    g_hs.forced++;
    return true;
}

static bool in_slots(void) { return g_hop_on && H.slots; }

#if defined(ESP32)
ICACHE_RAM_ATTR
#endif
static void on_dio1(void)
{
    g_dio_us = micros();
    g_dio_flag = true;
#ifndef LZ_HOP_HOST
    if(g_hop_task && g_hop_on) {
        BaseType_t woken = pdFALSE;
        vTaskNotifyGiveFromISR(g_hop_task, &woken);
        if(woken) portYIELD_FROM_ISR();
    }
#endif
}

/* can frames for this network go out without a retune of their own? */
static bool prof_here(int prof) { return g_hop_on || g_active == prof; }

static int txq_free(void)
{
    int n = 0;
    if(g_txq) for(int i = 0; i < TXQ_N; i++) if(!g_txq[i].used) n++;
    return n;
}

/* Queue one assembled frame for `prof`, not to be sent before `delay_ms` from
 * now. Returns the entry (so the caller can add delivery details), or NULL when
 * it cannot be accepted. Accepted means queued: a later radio failure is
 * reported through tx_failed(). Does not touch the radio, so it is safe from
 * UI callbacks. */
static txq_t *tx_frame(int prof, const uint8_t *frame, int len, uint32_t delay_ms = 0, uint8_t flags = 0)
{
    int room = txq_free();
    if(!g_ok || len <= 0 || len > (int)sizeof g_txq[0].frame - 1) return NULL;
    if(room == 0 || ((flags & TXF_BG) && room <= TXQ_BG_RESERVE)) {
        lz_dbg_log((flags & TXF_BG) ? LZ_DBG_RADIO : LZ_DBG_ERR, NULL,
                   "tx queue full, dropped %s len %d", prof == PROF_MT ? "mt" : "mc", len);
        return NULL;
    }
    txq_t *e = g_txq;
    while(e->used) e++;
    memset(e, 0, sizeof *e);
    e->used = true;
    e->prof = (uint8_t)prof;
    e->flags = flags;
    e->len = (uint16_t)len;
    e->seq = ++g_tx_seq;
    e->enq_ms = millis();
    e->not_before = e->due_ms = e->enq_ms + delay_ms;
    memcpy(e->frame, frame, len);
    if(prof == PROF_MC) mc_set_path_mode(e->frame, g_mc_path);
    return e;
}

/* not complete yet, or an earlier part of the same message is still waiting */
static bool tx_blocked(const txq_t *e)
{
    if(e->sign) return true;
    if(!e->burst) return false;
    for(int i = 0; i < TXQ_N; i++)
        if(g_txq[i].used && g_txq[i].burst == e->burst && (int32_t)(g_txq[i].seq - e->seq) < 0) return true;
    return false;
}

/* is a frame for `prof` due now or within `window` ms? */
static bool tx_pending_for(int prof, uint32_t now, uint32_t window)
{
    for(int i = 0; i < TXQ_N; i++)
        if(g_txq[i].used && g_txq[i].prof == prof && time_reached(now + window, g_txq[i].not_before)) return true;
    return false;
}

/* acks first, then our own messages, then background traffic and relays */
static int tx_rank(const txq_t *e) { return (e->flags & TXF_ACK) ? 0 : (e->flags & TXF_BG) ? 2 : 1; }

static bool tx_before(const txq_t *a, const txq_t *b)
{
    int ra = tx_rank(a), rb = tx_rank(b);
    return ra != rb ? ra < rb : (int32_t)(a->seq - b->seq) < 0;
}

/* an ack for `prof` is only backing off from a busy channel: background frames
 * must not slip out in between */
static bool tx_ack_waiting(int prof, uint32_t now)
{
    for(int i = 0; i < TXQ_N; i++)
        if(g_txq[i].used && (g_txq[i].flags & TXF_ACK) && g_txq[i].prof == prof &&
           time_reached(now + (prof == PROF_MT ? mt_wait(100) : 100), g_txq[i].not_before)) return true;      /* > the longest backoff */
    return false;
}

/* next frame to work on, or -1. The active profile's frames go first; another
 * profile's frame gets the radio when none is due here soon, or it has waited. */
static int tx_pick(uint32_t now)
{
    int here = -1, other = -1;
    for(int i = 0; i < TXQ_N; i++) {
        const txq_t *e = &g_txq[i];
        if(!e->used || !time_reached(now, e->not_before) || tx_blocked(e)) continue;
        if(e->prof != g_active && (e->flags & TXF_RELAY)) continue;
        if(tx_rank(e) == 2 && tx_ack_waiting(e->prof, now)) continue;
        int *best = e->prof == g_active ? &here : &other;
        if(*best < 0 || tx_before(e, &g_txq[*best])) *best = i;
    }
    if(other >= 0 && (now - g_txq[other].enq_ms > TX_OTHER_WAIT_MS ||
                      (here < 0 && !tx_pending_for(g_active, now, hold_ms(g_active))))) return other;
    return here;
}

/* the frame in slot i is finished with (sent or given up) */
static void tx_release(int i, uint32_t now)
{
    uint8_t burst = g_txq[i].burst;
    g_txq[i].used = false;
    if(burst)
        for(int k = 0; k < TXQ_N; k++)
            if(g_txq[k].used && g_txq[k].burst == burst) g_txq[k].not_before = now + TX_PART_GAP_MS;
}

/* Drop the frame in slot i, taking it back from the hopper if it was offered.
 * false = too late, it is on the air (or was just sent). */
static bool tx_withdraw(int i, uint32_t now)
{
    if(g_tx_cur == i) return false;
    if(g_hop_on) {
        hand_t *h = &g_hand[g_txq[i].prof];
        if(hand_state(h) != HAND_EMPTY && h->idx == i && !hand_swap(h, HAND_READY, HAND_EMPTY)) return false;
    }
    tx_release(i, now);
    return true;
}

static int relay_find(uint32_t from, uint32_t id)
{
    if(g_txq) for(int i = 0; i < TXQ_N; i++)
        if(g_txq[i].used && (g_txq[i].flags & TXF_RELAY) && g_txq[i].from == from && g_txq[i].pkt_id == id) return i;
    return -1;
}

/* the packet is taken care of without us */
static void relay_cancel(uint32_t from, uint32_t id, const char *why)
{
    int i = relay_find(from, id);
    if(i < 0 || (g_txq[i].flags & TXF_NEXTHOP) || !tx_withdraw(i, millis())) return;
    g_relays.cancelled++;
    if(lz_dbg_on(LZ_DBG_RADIO)) lz_dbg_log(LZ_DBG_RADIO, NULL, "relay 0x%08x cancelled: %s", (unsigned)id, why);
}

/* node `from` answered our message: a repeat of it need not go out */
static void msg_cancel(uint32_t id, uint32_t from)
{
    mt_frame_t f;
    if(g_txq) for(int i = 0; i < TXQ_N; i++)
        if(g_txq[i].used && g_txq[i].kind == TXK_MT_MSG && g_txq[i].pkt_id == id &&
           mt_header_read(g_txq[i].frame, g_txq[i].len, &f) && f.to == from) tx_withdraw(i, millis());
}

/* how much of the last minute the Meshtastic channel was in use, by others and by us */
static struct { uint32_t ms[6], tick; } g_busy;
static void busy_add(uint32_t ms)
{
    uint32_t t = millis() / 10000u;
    if(t - g_busy.tick >= 6) memset(g_busy.ms, 0, sizeof g_busy.ms);
    else while(g_busy.tick != t) g_busy.ms[++g_busy.tick % 6] = 0;
    g_busy.tick = t;
    g_busy.ms[t % 6] += ms;
}
static uint32_t mt_airtime_ms(int len) { return (prof_airtime_us(&g_prof[PROF_MT], len) + 500) / 1000; }
extern "C" int lz_backend_mt_busy_pct(void)
{
    busy_add(0);
    uint32_t sum = 0;
    for(uint32_t ms : g_busy.ms) sum += ms;
    return (int)(sum / 600u);
}
extern "C" void lz_backend_mt_speed(int *sf, float *bw_khz) { *sf = g_prof[PROF_MT].sf; *bw_khz = g_prof[PROF_MT].bw; }
static uint32_t overdue_ms(const txq_t *e)
{
    uint32_t ms = e->flags & TXF_RELAY ? TX_RELAY_MAX_MS : (e->flags & TXF_ACK) || e->kind == TXK_MC_ACK ? TX_ACK_MAX_MS : TX_MSG_MAX_MS;
    if(e->prof != PROF_MT) return ms;
    uint32_t slow = mt_wait_long(ms);
    return at_least(ms, slow < 180000u ? slow : 180000u);
}

/* Drop what is too old to be sent. Runs whatever state the radio is in. */
static void tx_expire(uint32_t now)
{
    if(g_txq) for(int i = 0; i < TXQ_N; i++) {
        txq_t *e = &g_txq[i];
        if(!e->used) continue;
        bool relay = e->flags & TXF_RELAY, ack = (e->flags & TXF_ACK) || e->kind == TXK_MC_ACK;
        if(!time_reached(now, e->due_ms + overdue_ms(e))) continue;
        if(!tx_withdraw(i, now)) continue;
        if(relay) g_relays.expired++;
        else g_tx_expired++;
        lz_dbg_log(relay || ack ? LZ_DBG_RADIO : LZ_DBG_ERR, NULL, "%s not sent in time, dropped", relay ? "relay" : ack ? "ack" : "frame");
        if(!relay) tx_failed(e);                /* the slot is free, its content still there */
    }
}

/* Frame i was sent (st = NONE) or the radio failed: account for it, release or retry.
 * TX_LOST is no attempt: the frame waits for the chip, until it is too old. */
static void tx_done(int i, int st, uint32_t now)
{
    txq_t *e = &g_txq[i];
    bool ok = st == RADIOLIB_ERR_NONE, lost = st == TX_LOST;
    if(lz_dbg_on(LZ_DBG_RADIO))
        lz_dbg_log(LZ_DBG_RADIO, NULL, "tx %s len %d %s",
                   e->prof == PROF_MT ? "mt" : "mc", (int)e->len, ok ? "ok" : lost ? "waits for the chip" : "FAIL");
    if(ok) {
        g_stats.tx_count++;
        g_tx_n[e->prof]++;
        if(e->flags & TXF_RELAY) g_relays.sent++;
        g_airtime_ms += (prof_airtime_us(&g_prof[e->prof], e->len) + 500) / 1000;
        if(e->prof == PROF_MT) busy_add(mt_airtime_ms(e->len));
        tx_sent(e, now);
    } else {
        if(!lost) lz_dbg_log(LZ_DBG_ERR, NULL, "radio tx failed (%d)", st);
        if(lost || ++e->hw_tries < TX_HW_TRIES) {      /* once more, from the CSMA step */
            e->busy_ms = 0;
            e->rx_hold_until = 0;
            e->not_before = now + 50;
            return;
        }
        tx_failed(e);
    }
    tx_release(i, now);
}

/* the transmit in g_tx_cur ended with RadioLib code `st`, or TX_LOST: back to RX */
static void tx_finish(int st, uint32_t now)
{
    int i = g_tx_cur;
    bool ok = st == RADIOLIB_ERR_NONE;
    if(ok) radio.finishTransmit();          /* clears TX_DONE, standby */
    g_dio_flag = false;                     /* that edge was TX_DONE, not a packet */
    static uint8_t bad;                     /* radio errors in a row */
    if(ok) { bad = 0; rx_start(); }
    else if(++bad >= CHIP_FAULTS || !radio.isLora()) { bad = 0; g_listening = false; g_chip_lost = true; }
    else   apply_profile(g_active);         /* reconfigure fully after a radio error */
    g_tx_cur = -1;
    tx_done(i, st, now);
}

static bool g_tx_cad;            /* g_tx_cur is not on the air yet: checking the channel for it */

static void tx_start(uint32_t now)
{
    txq_t *e = &g_txq[g_tx_cur];
    g_tx_cad = false;
    radio.standby();
    uint32_t toa = (uint32_t)(radio.getTimeOnAir(e->len) / 1000);
    /* RadioLib would send in FSK mode too, on whatever frequency the chip starts up with */
    int st = radio.isLora() ? radio.startTransmit(e->frame, e->len) : TX_LOST;
    g_tx_deadline = millis() + toa + toa / 2 + 250;
    if(st != RADIOLIB_ERR_NONE) tx_finish(st, millis());
}

/* a frame is on the air: finished, timed out, or still going? */
static void tx_poll(uint32_t now)
{
    bool late = time_reached(now, g_tx_deadline);
    if(!g_dio_flag && !late && digitalRead(PIN_LORA_DIO1) == LOW) return;
    g_dio_flag = false;
    if(g_tx_cad) {
        uint16_t irq = radio.irqs();
        if(!(irq & RADIOLIB_SX126X_IRQ_CAD_DONE) && !late) return;
        if(cad_clear(&g_txq[g_tx_cur], irq, now)) { tx_start(now); return; }
        g_tx_cur = -1;
        g_tx_cad = false;
        rx_start();
        return;
    }
    if(radio.irqs() & RADIOLIB_SX126X_IRQ_TX_DONE) tx_finish(RADIOLIB_ERR_NONE, now);
    else if(late) tx_finish(RADIOLIB_ERR_TX_TIMEOUT, now);
}

/* nothing to send: in single-network mode a forced frame may have left the radio
 * on the other profile, so put it back */
static void tx_go_home(uint32_t now)
{
    if((g_net_mt && g_net_mc) || tx_pending_for(g_active, now, hold_ms(g_active))) return;
    if(!g_net_mt && !g_net_mc) {
        if(g_listening) { radio.standby(); g_listening = false; }
        return;
    }
    int home = g_net_mt ? PROF_MT : PROF_MC;
    if(g_active != home) apply_profile(home);
}

/* one non-blocking step towards sending the next frame: let an inbound packet
 * finish -> tune -> listen before talk -> start */
static void tx_service(uint32_t now)
{
    if(!g_txq || g_tx_cur >= 0) return;

    int i = tx_pick(now);
    if(i < 0) { tx_go_home(now); return; }
    txq_t *e = &g_txq[i];
    if(!prof_allowed(&g_prof[e->prof])) {       /* `rf mc` refuses that already; the hopper checks when it starts */
        lz_dbg_log(LZ_DBG_ERR, NULL, "radio: may not send on %.3f MHz, frame dropped", (double)g_prof[e->prof].freq);
        tx_failed(e);
        tx_release(i, now);
        return;
    }

    if(g_listening) {
        if(!time_reached(now, g_rx_settle_until)) return;
        /* never cut off a packet mid-reception; capped at the profile's longest
         * airtime so a stuck header cannot hold the queue */
        const rf_prof_t *p = &g_prof[g_active];
        bool pre = g_pre_ms && now - g_pre_ms < (uint32_t)((p->preamble + 17) * prof_tsym_ms(p));     /* a header must follow */
        if(pre || (radio.irqs() & (RADIOLIB_SX126X_IRQ_HEADER_VALID | RADIOLIB_SX126X_IRQ_RX_DONE | RADIOLIB_SX126X_IRQ_PREAMBLE_DETECTED))) {
            if(!e->rx_hold_until) e->rx_hold_until = (now + (g_active == PROF_MT ? at_least(mt_wait_long(2000), 200) : 600u)) | 1u;
            if(!time_reached(now, e->rx_hold_until)) return;
        }
    }
    if(e->prof != g_active || !g_listening) {
        apply_profile(e->prof);
        if(lz_dbg_on(LZ_DBG_RADIO))
            lz_dbg_log(LZ_DBG_RADIO, NULL, "retune -> %s", e->prof == PROF_MT ? "mt" : "mc");
        return;                                              /* RSSI needs a moment to settle */
    }

    /* Listen before talk: signal strength, then a search for LoRa symbols, which
     * also finds packets far below the noise. Busy = try again after a random wait. */
    bool force = false;
    if(chan_loud(g_active, radio.getRSSI(false))) {
        g_hs.busy++;
        force = tx_busy(e, now);
        if(!force) return;
        g_hs.forced++;
    }
    g_tx_cur = i;
    g_listening = false;
    if(force || !g_cad_on) { tx_start(now); return; }
    g_hs.cad_n++;
    g_tx_cad = true;
    /* could not be started: then there will be no result either */
    g_tx_deadline = millis() + (radio.startChannelScan() == RADIOLIB_ERR_NONE ? (uint32_t)(4 * prof_tsym_ms(&g_prof[g_active])) + 30 : 0);
}

/* ---- both networks on: the hopper sends, this side picks the frames ---- */

/* the hopper is through with a frame */
static void hand_back(void)
{
    for(hand_t &h : g_hand) {
        if(hand_state(&h) != HAND_DONE) continue;
        int i = h.idx, st = h.st;
        uint32_t at = h.done_ms;
        hand_set(&h, HAND_EMPTY);
        tx_done(i, st, at);
    }
}

/* offer each network its best frame. A frame already offered is taken back when
 * a better one turns up, unless it is on the air. */
static void hand_out(uint32_t now)
{
    hand_back();
    for(int p = 0; p < 2; p++) {
        hand_t *h = &g_hand[p];
        int cur = hand_state(h) == HAND_READY ? h->idx : -1;
        if(cur < 0 && hand_state(h) != HAND_EMPTY) continue;           /* on the air */
        int best = -1;
        for(int i = 0; i < TXQ_N; i++) {
            const txq_t *e = &g_txq[i];
            if(!e->used || e->prof != p || !time_reached(now + 100, e->not_before) || tx_blocked(e)) continue;
            if(tx_rank(e) == 2 && tx_ack_waiting(p, now)) continue;
            if(best < 0 || tx_before(e, &g_txq[best])) best = i;
        }
        if(best < 0 || best == cur) continue;
        if(cur >= 0 && !hand_swap(h, HAND_READY, HAND_EMPTY)) continue;   /* just taken */
        g_txq[best].toa_us = prof_airtime_us(&g_prof[p], g_txq[best].len);
        h->idx = best;
        hand_set(h, HAND_READY);
        hop_wake();
    }
}

static void handle_rx(int prof, uint8_t *buf, int len, float snr, int rssi);   /* fwd */
static bool rx_ready(const rxq_t *q);                                           /* fwd */
#define RX_WAIT_MAX_MS 2000                   /* for the key task: it needs 0.3 s with the slow CPU clock */

static uint32_t rxq_n(void) { return __atomic_load_n(&g_rxq_head, __ATOMIC_ACQUIRE) - g_rxq_tail; }

/* Received packets, in the order they came. One per pass, so a burst cannot stall the UI,
 * and none before its secret or signature check is there: that takes up to 97 ms, and the
 * UI goes on meanwhile. At once, whatever it takes, if the queue fills up or the key task
 * does not deliver. true = the first one waits. Then nothing else is given to the radio,
 * as when this loop did the work itself: its answer goes first. */
static bool rx_drain(bool at_once = false)
{
    static uint32_t since;                    /* it waits since then, 0 = it does not */
    uint32_t tail = g_rxq_tail, n = rxq_n(), now = millis();
    if(!n) return false;
    rxq_t *q = &g_rxq[tail % RXQ_N];
    if(!since) since = (now - 1) | 1u;        /* never in the future */
    if(!at_once && n < RXQ_N - 4 && now - since < RX_WAIT_MAX_MS && !rx_ready(q)) return true;
    since = 0;
    handle_rx(q->prof, q->data, q->len, q->snr, q->rssi);      /* the slot stays ours until the tail moves */
    __atomic_store_n(&g_rxq_tail, tail + 1, __ATOMIC_RELEASE);
    if(n > 1) rx_ready(&g_rxq[(tail + 1) % RXQ_N]);            /* the key task can start on the next one */
    return false;
}

/* one network on: a packet from the radio */
static void rx_push(int prof, const uint8_t *buf, int len, float snr, int rssi)
{
    if(rxq_n() >= RXQ_N) rx_drain(true);
    rxq_t *q = &g_rxq[g_rxq_head % RXQ_N];
    q->prof = (uint8_t)prof; q->len = (uint16_t)len; q->snr = snr; q->rssi = (int16_t)rssi;
    memcpy(q->data, buf, len);
    g_rxq_head++;
}

/* true = as rx_drain() */
static bool hop_service(uint32_t now)
{
    if(g_hop_inline) hop_step();
    bool fell = g_hop_fell;
    hop_judge();
    if(fell && !g_hop_fell) lz_dbg_log(LZ_DBG_RADIO, NULL, "radio: trying to hop again");
    hand_back();                              /* first: what came in may be its echo */
    if(rx_drain()) return true;
    hand_out(millis());
    return false;
}

/* Transmit current limit and receive gain; also after every chip reset. Only in
 * standby. RadioLib restores the limit itself after a power change. */
static void front_apply(void)
{
    int a = radio.setCurrentLimit((float)g_ocp_ma);
    int b = radio.setRxBoostedGainMode(g_rx_boost);
    if(a != RADIOLIB_ERR_NONE || b != RADIOLIB_ERR_NONE)
        lz_dbg_log(LZ_DBG_ERR, NULL, "radio: current limit %d, rx gain %d not set", a, b);
}

/* ---- Meshtastic with another preset or frequency (mt_preset.h) ---- */

static void mt_radio_use(void)
{
    mt_radio_t r = mt_radio();
    g_mt = r.p;
    g_prof[PROF_MT] = { mt_preset_mhz(r.p, mt_radio_slot()), r.p->khz, r.p->sf, r.p->cr, MT_PREAMBLE, RF_SYNCWORD };
    mt_air_name_use(r.p);
}

/* All of it changes between two frames: what was heard before has been decoded, and what was
 * made for the other mesh, encrypted and with its hash, is not sent any more. */
static void mt_radio_change(void)
{
    rf_prof_t was = g_prof[PROF_MT];
    uint32_t now = millis();
    mt_radio_use();
    const rf_prof_t *p = &g_prof[PROF_MT];
    if(was.freq == p->freq && was.bw == p->bw && was.sf == p->sf && was.cr == p->cr) return;
    if(g_txq) for(int i = 0; i < TXQ_N; i++) {
        if(!g_txq[i].used || g_txq[i].prof != PROF_MT) continue;
        tx_failed(&g_txq[i]);
        g_txq[i].used = false;
    }
    for(int i = 0; i < LZ_PEND_N; i++) if(g_pend[i].used) pend_fail(i);
    own_forget(PROF_MT);
    g_floor[PROF_MT] = g_hs.least[PROF_MT] = 0;
    g_nodeinfo_next = now + MT_HELLO_MS;                /* tell the new neighbours who we are */
    g_cfg_net = true;
    lz_dbg_log(LZ_DBG_RADIO, NULL, "radio: Meshtastic on %s, %.3f MHz", g_mt->name, (double)p->freq);
}

/* The choice in mt_preset.c has changed. The loop applies it, never while a frame is on the air */
void lz_backend_set_mt_radio(void)
{
    if(g_ok) g_cfg_mt = true;
    else mt_radio_use();
}

/* apply settings changed from the UI/console. Only called with no frame on the air. */
static void cfg_apply(void)
{
    if(g_cfg_mt) { g_cfg_mt = false; mt_radio_change(); }
    if(g_cfg_front && !(g_listening && (radio.irqs() &
                        (RADIOLIB_SX126X_IRQ_HEADER_VALID | RADIOLIB_SX126X_IRQ_RX_DONE)))) {
        g_cfg_front = false;
        bool rx = g_listening;
        radio.standby();
        front_apply();
        if(rx) rx_start();
    }
    if(g_cfg_power) { g_cfg_power = false; radio.setOutputPower(g_tx_dbm); }
    if(g_cfg_net) {
        g_cfg_net = g_cfg_tune = false;
        /* frames for a network that is now off can't go out */
        if(g_txq) for(int i = 0; i < TXQ_N; i++) {
            txq_t *e = &g_txq[i];
            if(!e->used || (e->flags & TXF_FORCE) || (e->prof == PROF_MT ? g_net_mt : g_net_mc)) continue;
            tx_failed(e);
            e->used = false;
        }
        for(int i = 0; i < LZ_PEND_N && !g_net_mt; i++) if(g_pend[i].used) pend_fail(i);
        if(g_net_mt && g_net_mc) { if(hop_start()) return; }   /* share the radio */
        if(g_net_mt)      apply_profile(PROF_MT);
        else if(g_net_mc) apply_profile(PROF_MC);
        else { radio.standby(); g_listening = false; }    /* neither: stop listening */
    }
    if(g_cfg_tune) {
        g_cfg_tune = false;
        if(g_active == PROF_MC && g_listening) apply_profile(PROF_MC);
    }
}

/* random delay before frames that other nodes may be sending at the same moment */
static uint32_t contention_ms(void) { return mt_wait(30 + (esp_random() & 0x7F)); }

/* rebroadcast someone else's packet (managed flood): decrement hop_limit */
static void rebroadcast(uint8_t *frame, int len, mt_frame_t *f, float snr, bool named)
{
    f->hop_limit--;
    frame[12] = (f->hop_limit & 0x07) | (f->flags & 0xF8);   /* rewrite flags low bits */
    frame[14] = f->next_hop = 0;            /* we keep no route table: flood onwards */
    frame[15] = f->relay_node = mt_relay_id(lz_svc_identity()->num);
    txq_t *e = tx_frame(PROF_MT, frame, len, relay_delay_ms((int)snr), TXF_BG | TXF_RELAY | (named ? TXF_NEXTHOP : 0));
    if(!e) return;
    e->from = f->from;
    e->pkt_id = f->id;
    e->snr = (int8_t)snr;
    g_relays.queued++;
}

/* Another copy of a packet we know. A neighbour has relayed it: ours is not needed,
 * unless the sender named us. The sender repeating it says nothing about relays.
 * A copy with more hops left than ours replaces it (it reaches farther). */
static void relay_dup(uint8_t *buf, int len, mt_frame_t *f, float snr, mt_data_t *d)     /* d: room to work in */
{
    int i = relay_find(f->from, f->id);
    if(i < 0 || mt_hops_away(f, true) == 0) return;
    bool named = g_txq[i].flags & TXF_NEXTHOP;
    if((int)f->hop_limit - 1 > (g_txq[i].frame[12] & 0x07)) {
        if(!tx_withdraw(i, millis())) return;
        g_relays.better++;
        int slot = mt_channel_open(f, d);
        if(slot >= 0 && lz_trace_on_packet(f, d, slot, snr)) len = lz_trace_rewrite(buf, len, MT_LORA_MAX, f, d, slot);
        rebroadcast(buf, len, f, snr, named);
    } else relay_cancel(f->from, f->id, "a neighbour relayed it");
}

/* acks we sent lately (ms = when they went out): when one gets lost the sender
 * repeats its packet */
static struct { uint32_t from, id, ms, chan; uint8_t hops; } g_acked[8];
static int g_acked_head;

static void ack_packet(const mt_frame_t *f, uint32_t chan, uint8_t hops)
{
    g_acked[g_acked_head] = { f->from, f->id, millis(), chan, hops };
    g_acked_head = (g_acked_head + 1) % 8;
    send_routing(f->from, f->id, MT_ROUTE_NONE, hops, chan);
}

static bool ack_queued(uint32_t id)
{
    for(int i = 0; i < TXQ_N; i++)
        if(g_txq[i].used && g_txq[i].kind == TXK_MT_ACK && g_txq[i].pkt_id == id) return true;
    return false;
}

/* copies relayed by neighbours arrive within a few seconds; later = a retry */
static void ack_again(const mt_frame_t *f)
{
    for(int i = 0; i < 8; i++) {
        if(g_acked[i].from != f->from || g_acked[i].id != f->id) continue;
        if((uint32_t)(millis() - g_acked[i].ms) < at_least(3000, mt_wait(3000))) return;
        g_acked[i].ms = millis();
        if(!ack_queued(f->id)) send_routing(f->from, f->id, MT_ROUTE_NONE, g_acked[i].hops, g_acked[i].chan, true);
        return;
    }
}

/* Answer a request to trace us. A repeat of it only gets an ack for the last hop. */
static bool answer_trace(const mt_frame_t *f, const mt_data_t *d, uint32_t chan)
{
    if(!lz_trace_answer(f, d, chan)) return false;
    if(f->to == MT_BROADCAST) return true;
    g_acked[g_acked_head] = { f->from, f->id, millis(), chan, 0 };
    g_acked_head = (g_acked_head + 1) % 8;
    return true;
}

/* answer a decoded packet addressed to us the way firmware 2.7.26 does: on the channel it
 * came in on (`chan`, 0 for LongFast and for a DM with the keys) */
static void acknowledge(const mt_frame_t *f, const mt_data_t *d, uint32_t chan, bool pki)
{
    uint8_t hops = mt_reply_hop_limit(f, d->has_bitfield);
    bool is_reply = d->request_id || d->reply_id;
    if(d->want_response && d->portnum == MT_PORT_NODEINFO) return;    /* our NodeInfo is the answer */
    if(!pki && answer_trace(f, d, chan)) return;
    if(d->want_response && !is_reply && d->portnum == MT_PORT_POSITION) {
        int said = lz_pos_asked(f->from, f->id, chan, hops);
        if(!said && f->want_ack) ack_packet(f, chan, hops);           /* it knows already */
        if(said >= 0) return;                                         /* our position is the answer */
    }
    if(d->want_response && !is_reply && d->portnum != MT_PORT_TEXT) { /* nothing here can answer it */
        send_routing(f->from, f->id, MT_ROUTE_NO_RESPONSE, hops, chan);
    } else if(f->want_ack && (d->portnum == MT_PORT_TEXT || !is_reply)) {
        if(d->portnum != MT_PORT_ROUTING) ack_packet(f, chan, hops);
    } else if((f->want_ack && mt_hops_away(f, d->has_bitfield) == 0) ||
              (f->next_hop == mt_relay_id(lz_svc_identity()->num) && f->hop_limit > 0)) {
        ack_packet(f, chan, 0);         /* a reply, or handed to us by a relay: only stop the last hop */
    }
}

/* a DM that waited for a key will not be sent */
static void pend_fail(int i)
{
    uint32_t id = g_pend[i].pkt.id;
    g_pend[i].used = false;
    lz_mtc_note_tx(id, false);
    lz_core_on_tx_failed(id);
}

static void pend_service(uint32_t now)
{
    uint8_t pub[32];
    for(int i = 0; i < LZ_PEND_N; i++) {
        if(!g_pend[i].used) continue;
        if(lz_svc_node_pubkey(g_pend[i].pkt.to, pub)) {        /* the key is here: send it once the secret is, too */
            pk_job_t j = pk_secret(PK_MT, pub);
            if(!pk_ask(&j)) continue;
            lz_mt_packet_t pk = g_pend[i].pkt;
            g_pend[i].used = false;
            if(!lz_backend_send(&pk)) pend_fail(i);
            continue;
        }
        uint32_t age = now - g_pend[i].since;
        if(age > KEY_GIVE_UP_MS) pend_fail(i);
        else if(g_pend[i].asked < KEY_ASKS && age >= KEY_ASK_AT[g_pend[i].asked] && key_ask(g_pend[i].pkt.to)) g_pend[i].asked++;
    }
}

/* a node is in range, and all the regular requests are used up: ask it once more */
static void pend_heard(uint32_t from)
{
    for(int i = 0; i < LZ_PEND_N; i++)
        if(g_pend[i].used && g_pend[i].pkt.to == from && g_pend[i].asked == KEY_ASKS && key_ask(from)) g_pend[i].asked++;
}

/* ---- Meshtastic RX  ---- */
static void handle_rx_mt(uint8_t *buf, int len, float snr, int rssi)
{
    g_stats.rx_count++;
    g_rx_mt++;
    busy_add(mt_airtime_ms(len) * (in_slots() ? SLOT_TOTAL_MS / slot_ms_for(PROF_MT) : 1));    /* in slots we hear a part of them */

    static struct work { mt_frame_t f; mt_data_t d; } *w;          /* not on the stack: an answer is sent from in here */
    if(!w && !(w = (struct work *)lz_cold_calloc(1, sizeof *w))) return;
    mt_frame_t &f = w->f;
    mt_data_t &d = w->d;
    if(!mt_header_read(buf, len, &f)) return;
    if(lz_dbg_on(LZ_DBG_RADIO))
        lz_dbg_log(LZ_DBG_RADIO, NULL, "rx mt from !%08x to !%08x id 0x%08x hop %d/%d snr %.1f len %d",
                   (unsigned)f.from, (unsigned)f.to, (unsigned)f.id,
                   (int)f.hop_start, (int)f.hop_limit, snr, (int)f.plen);

    uint32_t me = lz_svc_identity()->num;
    if(f.from == me) {                           /* our own packet, rebroadcast by a neighbour */
        if(lz_dbg_on(LZ_DBG_RADIO))
            lz_dbg_log(LZ_DBG_RADIO, NULL, "echo of 0x%08x via relay 0x%02x", (unsigned)f.id, f.relay_node);
        own_back(PROF_MT, f.id);
        lz_mtc_note_echo(f.id);
        lz_core_on_echo(f.id, f.relay_node);
        return;
    }
    if(mt_hops_away(&f, true) > 0) others_back(PROF_MT);
    if(seen_before(f.from, f.id)) {              /* dup: ignore + don't rebroadcast */
        if(lz_dbg_on(LZ_DBG_RADIO))
            lz_dbg_log(LZ_DBG_RADIO, NULL, "dup 0x%08x", (unsigned)f.id);
        if(f.to == me && f.want_ack) ack_again(&f);
        relay_dup(buf, len, &f, snr, &d);
        return;
    }

    lz_core_on_heard(f.from, snr);

    if(g_rxlog)
        Serial.printf("[rx] ch=0x%02x from=!%08x to=!%08x id=%08x plen=%d%s\n",
                      f.channel_hash, (unsigned)f.from, (unsigned)f.to, (unsigned)f.id,
                      f.plen, f.to == me ? " <-US" : "");

    /* recover the plaintext Data: a PKI DM addressed to us (channel byte 0, decrypt with the
     * sender's key), else every channel with that hash, a private one can have 0 as well */
    int slot = 0;
    bool pki = false, no_key = false, decoded = false, traced = false;
    if(f.channel_hash == 0 && f.to == me && f.plen > 12) {
        uint8_t dec[251], sender_pub[32];
        int dl = -1;
        bool have = lz_mtpki_ready() && lz_svc_node_pubkey(f.from, sender_pub);
        if(have) {
            pk_job_t j = pk_secret(PK_MT, sender_pub);
            const pk_job_t *s = pk_get(&j);
            if(s->ok) dl = lz_mtpki_decrypt(s->out, f.from, f.id, f.payload, f.plen, dec, sizeof dec);
        }
        pki = dl > 0;
        no_key = !have;
        decoded = pki && mt_data_decode(dec, dl, &d);
        if(g_rxlog) Serial.printf("[rx]   PKI DM to us: have_key=%d decrypt=%s\n",
                                  have, dl > 0 ? "OK" : "FAIL");
    }
    if(!pki) {
        slot = mt_channel_open(&f, &d);
        decoded = slot >= 0;
    }
    if(decoded) {
        uint32_t chan = mt_channel_get(slot)->id;
        if(g_rxlog) Serial.printf("[rx]   decoded portnum=%d len=%d%s\n",
                                  d.portnum, d.plen, d.want_response ? " want_response" : "");
        if(!pki) traced = lz_trace_on_packet(&f, &d, slot, snr);     /* first of all: the others are to see it with our line */
        if(f.to == me && d.request_id) own_heard(PROF_MT);
        if(f.to == me) acknowledge(&f, &d, chan, pki);
        else if(d.request_id) relay_cancel(f.to, d.request_id, "it was answered");
        int hops_used = (int)f.hop_start - (int)f.hop_limit;
        if(hops_used < 0) hops_used = 0;
        /* companion mode: hand the whole decoded packet to the phone app */
        if(f.to == me || f.to == MT_BROADCAST || d.portnum == MT_PORT_NODEINFO)
            lz_mtc_on_packet(&f, &d, snr, rssi, pki, slot);
        if(d.portnum == MT_PORT_TEXT && d.plen) {
            char text[LZ_TEXT_MAX];
            int tl = d.plen < (int)sizeof text - 1 ? d.plen : (int)sizeof text - 1;
            memcpy(text, d.payload, tl);
            text[tl] = 0;
            lz_core_on_channel_text(chan, f.from, f.to, text, hops_used, snr);
        } else if(d.portnum == MT_PORT_NODEINFO) {
            parse_user(d.payload, d.plen, f.from, snr);
            /* a targeted NodeInfo request -> reply with ours (incl. our key) */
            if(d.want_response) answer_nodeinfo(&f, chan);
        } else if(d.portnum == MT_PORT_POSITION) {
            mt_position_t pos;
            if(mt_position_decode(d.payload, d.plen, &pos) && pos.has_lat && pos.has_lon) {
                if(g_rxlog)
                    Serial.printf("[rx]   position alt=%s prec=%u\n", pos.has_alt ? "Y" : "n", (unsigned)pos.precision_bits);
                lz_core_on_position(f.from, pos.latitude_i, pos.longitude_i,
                                    pos.has_alt, pos.altitude_m, pos.time,
                                    pos.precision_bits, snr);
            }
        } else if(d.portnum == MT_PORT_TELEMETRY) {
            mt_telemetry_t mt;
            if(mt_telemetry_decode(d.payload, d.plen, &mt)) {
                lz_node_telemetry_t tel;
                memset(&tel, 0, sizeof tel);
                tel.has_battery = mt.has_battery;
                tel.battery_pct = mt.battery_level;
                tel.has_voltage = mt.has_voltage;
                tel.voltage = mt.voltage;
                tel.has_uptime = mt.has_uptime;
                tel.uptime_s = mt.uptime_s;
                tel.has_temperature = mt.has_temperature;
                tel.temperature_c = mt.temperature_c;
                tel.has_humidity = mt.has_humidity;
                tel.humidity_pct = mt.humidity_pct;
                tel.has_pressure = mt.has_pressure;
                tel.pressure_hpa = mt.pressure_hpa;
                if(g_rxlog)
                    Serial.printf("[rx]   telemetry batt=%s volt=%s env=%s\n",
                                  mt.has_battery ? "Y" : "n",
                                  mt.has_voltage ? "Y" : "n",
                                  (mt.has_temperature || mt.has_humidity || mt.has_pressure) ? "Y" : "n");
                lz_core_on_telemetry(f.from, &tel, snr);
            }
        } else if(d.portnum == MT_PORT_TRACEROUTE) {
            if(f.to == me && d.request_id) msg_cancel(d.request_id, f.from);
            if(f.to == MT_BROADCAST && !pki) answer_trace(&f, &d, chan);
        } else if(d.portnum == MT_PORT_ROUTING && d.request_id) {
            int err = mt_routing_error(d.payload, d.plen);
            if(lz_dbg_on(LZ_DBG_RADIO))
                lz_dbg_log(LZ_DBG_RADIO, NULL, "ack for 0x%08x from !%08x error %d",
                           (unsigned)d.request_id, (unsigned)f.from, err);
            /* `from` stays that of the receiver when others relay its answer. The core
             * checks that it is the node the message went to. */
            if(f.to == me && (err == MT_ROUTE_NONE || err == MT_ROUTE_NO_CHANNEL ||
                              err == MT_ROUTE_PKI_FAILED || err == MT_ROUTE_PKI_UNKNOWN_PUBKEY)) {
                msg_cancel(d.request_id, f.from);       /* a repeat may be waiting to go out */
                if(err == MT_ROUTE_PKI_UNKNOWN_PUBKEY) send_nodeinfo(f.from, false, 0, 0, chan);   /* they lack our key */
                if(err == MT_ROUTE_NONE) lz_core_on_ack(f.from, d.request_id);         /* delivered */
                else lz_core_on_nak(f.from, d.request_id, err == MT_ROUTE_PKI_UNKNOWN_PUBKEY);
            }
        }
        if(!pki) lz_core_on_node_channel(f.from, chan, d.portnum == MT_PORT_NODEINFO);
    }

    if(f.to == me && f.want_ack && !decoded)        /* tell the sender why it cannot reach us */
        send_routing(f.from, f.id, no_key ? MT_ROUTE_PKI_UNKNOWN_PUBKEY : MT_ROUTE_NO_CHANNEL,
                     mt_reply_hop_limit(&f, false));

    pend_heard(f.from);

    /* managed flood: rebroadcast packets not addressed to us, unless the sender
     * picked another node as its next hop */
    if(mt_should_relay(&f, me)) {
        if(lz_dbg_on(LZ_DBG_RADIO))
            lz_dbg_log(LZ_DBG_RADIO, NULL, "relay 0x%08x hop %d", (unsigned)f.id, (int)f.hop_limit - 1);
        if(traced) len = lz_trace_rewrite(buf, len, MT_LORA_MAX, &f, &d, slot);
        rebroadcast(buf, len, &f, snr, f.hop_start && f.next_hop == mt_relay_id(me));
    }
}

/* ---- MeshCore RX  ----
 * We decode ADVERTs (signed, unencrypted) to learn nodes by name + role.
 * Other MeshCore types are encrypted (need ECDH/channel keys we don't hold),
 * so they're counted but not opened. */
static void handle_mc_dm(const mc_pkt_t *p, float snr);               /* fwd */
static void handle_mc_ack(const uint8_t *ack4);                       /* fwd */
static void handle_mc_path(const mc_pkt_t *p);                        /* fwd */
static void handle_mc_response(const mc_pkt_t *p);                    /* fwd */

/* advert replay guard (BaseChatMesh::onAdvertRecv): ignore an advert whose
 * timestamp is not newer than the last one we accepted from that key. Also
 * drops the repeated reflood copies of one advert. RAM only, per session. */
#define MC_ADV_SEEN_N 32
static struct { uint8_t key[8]; uint32_t ts; bool used; } g_mc_adv_seen[MC_ADV_SEEN_N];
static int g_mc_adv_seen_head;
/* same test without recording anything: skips the slow signature check for copies */
static bool mc_advert_is_old(const uint8_t pub[32], uint32_t ts)
{
    for(int i = 0; i < MC_ADV_SEEN_N; i++)
        if(g_mc_adv_seen[i].used && memcmp(g_mc_adv_seen[i].key, pub, 8) == 0) return ts <= g_mc_adv_seen[i].ts;
    return false;
}
static bool mc_advert_replay(const uint8_t pub[32], uint32_t ts)
{
    for(int i = 0; i < MC_ADV_SEEN_N; i++)
        if(g_mc_adv_seen[i].used && memcmp(g_mc_adv_seen[i].key, pub, 8) == 0) {
            if(ts <= g_mc_adv_seen[i].ts) return true;
            g_mc_adv_seen[i].ts = ts;
            return false;
        }
    memcpy(g_mc_adv_seen[g_mc_adv_seen_head].key, pub, 8);
    g_mc_adv_seen[g_mc_adv_seen_head].ts = ts;
    g_mc_adv_seen[g_mc_adv_seen_head].used = true;
    g_mc_adv_seen_head = (g_mc_adv_seen_head + 1) % MC_ADV_SEEN_N;
    return false;
}

/* The Ed25519 signature of an advert is over pubkey||timestamp||app_data, with app_data
 * clamped to MAX_ADVERT_DATA_SIZE exactly like Mesh.cpp. Payload: pubkey 32, timestamp 4,
 * signature 64, app_data. */
static pk_job_t mc_adv_job(int kind, const uint8_t *payload, int len)
{
    pk_job_t j = pk_secret(kind, payload);
    int app = len - 100 > MC_MAX_ADVERT_DATA_SIZE ? MC_MAX_ADVERT_DATA_SIZE : len > 100 ? len - 100 : 0;
    j.len = (uint8_t)(36 + app);
    memcpy(j.msg, payload, 36);
    memcpy(j.msg + 36, payload + 100, app);
    if(kind == PK_VERIFY) memcpy(j.out, payload + 36, 64);
    return j;
}

/* Does this advert say anything new, provided its signature (j) is good? Not null-key
 * sinks, our own echoed back by repeaters, old ones and copies. */
static bool mc_advert_new(const mc_pkt_t *p, mc_advert_t *a, pk_job_t *j)
{
    if(!mc_advert_decode(p, a) || mc_is_zeroes(a->pubkey, 32) || memcmp(a->pubkey, g_mc_pub, 32) == 0 ||
       mc_advert_is_old(a->pubkey, a->timestamp)) return false;
    *j = mc_adv_job(PK_VERIFY, p->payload, p->payload_len);
    return true;
}

typedef union { mc_dm_msg_t dm; mc_path_msg_t path; mc_response_t resp; } mc_open_t;

/* A packet to us is [dest:1][src:1][mac:2][16-byte blocks], with a single byte of each key.
 * Its sender is the first node with that byte whose secret opens it, NULL = none we know.
 * With `ready`, only while that takes no new secret: false = the key task works on one. */
static const lz_node_rt *mc_sender(const mc_pkt_t *p, mc_open_t *o, bool *ready = NULL)
{
    if(p->payload_len < 20 || p->payload_len % 16 != 4 || p->payload[0] != g_mc_pub[0] || mc_is_zeroes(g_mc_pub, 32)) return NULL;
    const lz_node_rt *n;
    int nn = lz_svc_nodes(&n);
    for(; nn > 0; nn--, n++) {
        if(n->net != LZ_NET_MC || !n->has_key || n->pubkey[0] != p->payload[1] || mc_is_zeroes(n->pubkey, 32)) continue;
        pk_job_t j = pk_secret(PK_MC, n->pubkey);
        if(ready && !(*ready = pk_ask(&j))) return NULL;
        const uint8_t *s = pk_get(&j)->out;
        if(p->payload_type == MC_PAYLOAD_PATH ? mc_path_decode(p, s, &o->path) : p->payload_type == MC_PAYLOAD_RESPONSE
           ? mc_response_decode(p, s, &o->resp) : mc_dm_decode(p, s, &o->dm)) return n;
    }
    return NULL;
}

static void handle_rx_mc(uint8_t *buf, int len, float snr)
{
    g_stats.rx_count++;
    g_rx_mc++;

    mc_pkt_t p;
    if(!mc_parse(buf, len, &p)) return;
    if(lz_dbg_on(LZ_DBG_RADIO))
        lz_dbg_log(LZ_DBG_RADIO, NULL, "rx mc type %d len %d snr %.1f",
                   (int)p.payload_type, p.payload_len, snr);
    uint32_t h = mc_payload_hash(&p);
    if(own_back(PROF_MC, h)) {                   /* our own packet, repeated by a neighbour */
        if(lz_dbg_on(LZ_DBG_RADIO))
            lz_dbg_log(LZ_DBG_RADIO, NULL, "echo of 0x%08x via relay 0x%02x", (unsigned)h, (unsigned)p.relay);
        auto &a = g_adv_back;
        int i = 0;
        while(i < a.n && a.relay[i] != p.relay) i++;
        if(h == a.id && p.relay && i == a.n && i < 16) a.relay[a.n++] = p.relay;
        lz_core_on_echo(h, p.relay);
        return;
    }
    if(p.relay) others_back(PROF_MC);
    if(p.payload_type == MC_PAYLOAD_ADVERT) {
        mc_advert_t a;
        pk_job_t j;
        if(mc_advert_new(&p, &a, &j)) {
            if(!pk_get(&j)->ok) {
                Serial.printf("[mc] ADVERT bad signature (snr %.1f)\n", snr);
                return;
            }
            if(mc_advert_replay(a.pubkey, a.timestamp)) return;   /* old/replayed or reflood copy */
            lz_core_on_mc_node(a.pubkey, a.has_name ? a.name : NULL, a.adv_type, snr);  /* persists key for DM ECDH */
            lz_core_on_mesh_time(LZ_NET_MC, a.pubkey, a.timestamp);
            lz_mcp_on_advert(a.pubkey);
            Serial.printf("[mc] ADVERT %s (snr %.1f)\n", a.has_name ? a.name : "(noname)", snr);
        }
    } else if(p.payload_type == MC_PAYLOAD_GRP_TXT) {
        /* V0.6: try the default Public channel. MAC mismatch => some other channel. */
        mc_group_msg_t g;
        if(mc_group_decode(&p, MC_PUBLIC_SECRET, &g)) {
            if(mc_seen_before(h)) {                                /* dup reflood */
                if(lz_dbg_on(LZ_DBG_RADIO)) lz_dbg_log(LZ_DBG_RADIO, NULL, "dup");
                return;
            }
            const char *me = lz_svc_identity()->long_name;
            bool mine = g.sender[0] && me[0] && strcmp(g.sender, me) == 0;
            Serial.printf("[mc] Public  %s: %s  (snr %.1f)%s\n",
                          g.sender[0] ? g.sender : "?", g.text, snr, mine ? " [self]" : "");
            if(!mine) {                                            /* not our own from before a restart */
                lz_core_on_mc_channel_text(g.sender, g.text, snr);
                lz_mcp_on_public(&g, &p, snr);
            }
        } else {
            Serial.printf("[mc] GRP_TXT chan=%02x (not Public / undecodable)\n",
                          mc_group_channel_hash(&p));
        }
    } else if(p.payload_type == MC_PAYLOAD_TXT_MSG) {
        if(mc_seen_before(h)) {                                    /* dup reflood */
            if(lz_dbg_on(LZ_DBG_RADIO)) lz_dbg_log(LZ_DBG_RADIO, NULL, "dup");
            return;
        }
        handle_mc_dm(&p, snr);
    } else if(p.payload_type == MC_PAYLOAD_ACK) {
        if(p.payload_len >= 4) handle_mc_ack(p.payload);
    } else if(p.payload_type == MC_PAYLOAD_PATH) {
        /* a flood DM is ACKed via a PATH packet carrying the ack as 'extra' */
        handle_mc_path(&p);
    } else if(p.payload_type == MC_PAYLOAD_RESPONSE) {
        if(mc_seen_before(h)) {                                    /* dup reflood */
            if(lz_dbg_on(LZ_DBG_RADIO)) lz_dbg_log(LZ_DBG_RADIO, NULL, "dup");
            return;
        }
        handle_mc_response(&p);
    } else {
        Serial.printf("[mc] %s (encrypted, snr %.1f)\n", mc_type_name(p.payload_type), snr);
    }
}

/* a received packet; may be changed in place (relay header) */
static void handle_rx(int prof, uint8_t *buf, int len, float snr, int rssi)
{
    if(prof == PROF_MT) { handle_rx_mt(buf, len, snr, rssi); return; }
    lz_mcp_on_raw(buf, len, snr, rssi);
    handle_rx_mc(buf, len, snr);
}

/* Is everything there that this packet needs? If not, the key task gets it. Nothing else
 * happens here: handle_rx() does it all, once this is true. */
static bool rx_ready(const rxq_t *q)
{
    if(q->prof == PROF_MT) {                                /* a DM to us, encrypted with the keys */
        mt_frame_t f;
        uint8_t pub[32];
        if(!mt_header_read(q->data, q->len, &f) || f.channel_hash != 0 || f.to != lz_svc_identity()->num ||
           !lz_mtpki_ready() || !lz_svc_node_pubkey(f.from, pub)) return true;
        pk_job_t j = pk_secret(PK_MT, pub);
        return pk_ask(&j);
    }
    mc_pkt_t p;
    if(!mc_parse(q->data, q->len, &p)) return true;
    if(p.payload_type == MC_PAYLOAD_ADVERT) {
        mc_advert_t a;
        pk_job_t j;
        return !mc_advert_new(&p, &a, &j) || pk_ask(&j);
    }
    bool ready = true;
    mc_open_t o;
    if(p.payload_type == MC_PAYLOAD_TXT_MSG || p.payload_type == MC_PAYLOAD_PATH || p.payload_type == MC_PAYLOAD_RESPONSE) mc_sender(&p, &o, &ready);
    return ready;
}

/* ---- NodeInfo: broadcast our User so peers learn our name + public key, or
 *      send it to one node with want_response to REQUEST their NodeInfo back
 *      (how keys are exchanged promptly instead of waiting hours) ---- */
#define NODEINFO_GAP_MS     60000u                      /* at most one a minute, whatever the reason */
#define NODEINFO_ANSWER_MS  600000u                     /* answer broadcast requests this often */
static uint32_t g_last_nodeinfo;                        /* last broadcast, 0 = none yet */
static char     g_nodeinfo_name[32];                    /* names it carried */

static bool send_nodeinfo(uint32_t to, bool want_response, uint32_t request_id, uint32_t delay_ms, uint32_t chan)
{
    int slot = mt_channel_slot(chan);
    if(slot < 0) return false;
    /* without our name or key on hand this would tell others we changed */
    if(lz_store_held() & (LZ_FILE_IDENTITY | LZ_FILE_MT_KEY)) return false;
    const lz_identity_t *id = lz_svc_identity();
    uint8_t user[112];
    int n = 0;
    /* User{ id=1 str, long_name=2 str, short_name=3 str, public_key=8 bytes } */
    user[n++] = (1 << 3) | 2; user[n++] = (uint8_t)strlen(id->id);
    memcpy(user + n, id->id, strlen(id->id)); n += strlen(id->id);
    user[n++] = (2 << 3) | 2; user[n++] = (uint8_t)strlen(id->long_name);
    memcpy(user + n, id->long_name, strlen(id->long_name)); n += strlen(id->long_name);
    user[n++] = (3 << 3) | 2; user[n++] = (uint8_t)strlen(id->short_name);
    memcpy(user + n, id->short_name, strlen(id->short_name)); n += strlen(id->short_name);
    user[n++] = (5 << 3) | 0; user[n++] = 50;    /* hw_model = T_DECK (so peers show the right model) */
    if(lz_mtpki_ready()) {                       /* advertise our X25519 key for PKI DMs */
        user[n++] = (8 << 3) | 2; user[n++] = 32;
        memcpy(user + n, lz_mtpki_pubkey(), 32); n += 32;
    }
    user[n++] = (9 << 3) | 0; user[n++] = 0;     /* is_unmessagable = false */

    mt_data_t d;
    memset(&d, 0, sizeof d);
    d.portnum = MT_PORT_NODEINFO;
    d.want_response = want_response;             /* set on a request so the peer replies */
    d.request_id = request_id;                   /* set when this answers a request */
    d.has_bitfield = true;
    memcpy(d.payload, user, n);
    d.plen = (uint8_t)n;

    uint8_t plain[128];
    int pn = mt_data_encode(plain, sizeof plain, &d);
    if(pn < 0) return false;
    uint32_t pid = lz_svc_packet_id();
    mt_crypt_at(slot, plain, pn, id->num, pid);

    mt_frame_t f;
    memset(&f, 0, sizeof f);
    f.to = to; f.from = id->num; f.id = pid;
    f.hop_limit = 3; f.hop_start = 3;
    f.want_ack = false;
    f.relay_node = mt_relay_id(id->num);
    f.channel_hash = (uint8_t)mt_channel_hash_at(slot);

    uint8_t frame[160];
    mt_header_write(frame, &f);
    memcpy(frame + MT_HEADER_LEN, plain, pn);
    txq_t *e = tx_frame(PROF_MT, frame, MT_HEADER_LEN + pn, delay_ms, TXF_BG);
    if(e && to == MT_BROADCAST) e->kind = TXK_MT_NODEINFO;
    return e != NULL;
}

static void nodeinfo_name(char *out, size_t n)
{
    snprintf(out, n, "%s/%s", lz_svc_identity()->long_name, lz_svc_identity()->short_name);
}

static void broadcast_nodeinfo(uint32_t now)
{
    if(!send_nodeinfo(MT_BROADCAST, false, 0, contention_ms())) { g_nodeinfo_next = now + 5000; return; }
    g_last_nodeinfo = now | 1;
    g_nodeinfo_next = now + MT_NODEINFO_SECS * 1000u;
    nodeinfo_name(g_nodeinfo_name, sizeof g_nodeinfo_name);
}

/* somebody asks for our NodeInfo: always answer a direct request (it is how keys
 * are exchanged). A node that just started asks everybody at once; it needs our
 * answer too, since our own broadcasts are hours apart. */
static void answer_nodeinfo(const mt_frame_t *f, uint32_t chan)
{
    static uint32_t last;
    uint32_t now = millis();
    if(f->to == MT_BROADCAST) {
        if(last && now - last < NODEINFO_ANSWER_MS) return;
        last = now | 1;
    } else if(f->to != lz_svc_identity()->num) return;
    send_nodeinfo(f->from, false, f->id, f->to == MT_BROADCAST ? 2 * contention_ms() : contention_ms(), chan);
}

/* report on a received packet: error NONE = "delivered", anything else tells the
 * sender why not. Goes out PSK on the channel (ROUTING is not PKI-encrypted). */
static void send_routing(uint32_t to, uint32_t req_id, int error, uint8_t hop_limit, uint32_t chan, bool again)
{
    int slot = mt_channel_slot(chan);
    if(!g_ok || slot < 0) return;
    const lz_identity_t *id = lz_svc_identity();
    mt_data_t d;
    memset(&d, 0, sizeof d);
    d.portnum = MT_PORT_ROUTING;
    d.request_id = req_id;
    d.plen = (uint8_t)mt_routing_encode(d.payload, sizeof d.payload, error);
    d.has_bitfield = true;
    uint8_t plain[64];
    int pn = mt_data_encode(plain, sizeof plain, &d);
    if(pn < 0) return;
    uint32_t pid = lz_svc_packet_id();
    mt_crypt_at(slot, plain, pn, id->num, pid);

    mt_frame_t f;
    memset(&f, 0, sizeof f);
    f.to = to; f.from = id->num; f.id = pid;
    f.hop_limit = hop_limit; f.hop_start = hop_limit;
    f.relay_node = mt_relay_id(id->num);
    f.channel_hash = (uint8_t)mt_channel_hash_at(slot);

    uint8_t frame[96];
    mt_header_write(frame, &f);
    memcpy(frame + MT_HEADER_LEN, plain, pn);
    txq_t *e = tx_frame(PROF_MT, frame, MT_HEADER_LEN + pn, 0, TXF_ACK | (again ? TXF_BG : 0));
    if(e) { e->kind = TXK_MT_ACK; e->pkt_id = req_id; }
}

/* ask one node for its NodeInfo (so we learn its public key for PKI DMs) */
extern "C" void lz_backend_request_nodeinfo(uint32_t to)
{
    if(g_ok && g_net_mt && to != MT_BROADCAST) key_ask(to);
}

/* false = could not be queued. Asked a moment ago (several messages to one node,
 * its chat opened again) counts as done. */
static bool key_ask(uint32_t to)
{
    static struct { uint32_t to, ms; } last[8];
    static int head;
    uint32_t now = millis();
    for(int i = 0; i < 8; i++) if(last[i].to == to && now - last[i].ms < KEY_ASK_GAP_MS) return true;
    if(!send_nodeinfo(to, true)) return false;
    last[head] = { to, now };
    head = (head + 1) % 8;
    return true;
}

/* the phone app asks for this when it wants to be seen by nodes nearby */
extern "C" void lz_backend_nodeinfo_ping(void)
{
    uint32_t now = millis();
    if(!g_ok || !g_net_mt || !g_last_nodeinfo || now - g_last_nodeinfo < NODEINFO_GAP_MS) return;
    broadcast_nodeinfo(now);
}

/* ---- MeshCore self-advert: a signed ADVERT so other nodes discover us ----
 * Identity is a standard Ed25519 keypair (rweather/Crypto). The 32-byte private
 * seed is persisted; the 32-byte public key is our MeshCore address and goes in
 * the advert. A real MeshCore node verifies the advert with Ed25519::verify over
 * pubkey||timestamp||app_data — the same library + algorithm, so it accepts us. */
#define MAX_ADVERT_DATA_SIZE_LZ 32     /* MeshCore MAX_ADVERT_DATA_SIZE */
static bool     g_mc_id_ok;

/* What our last advert said, kept in flash. Every advert needs a newer timestamp
 * than the one before or peers ignore it, and after a restart the clock may be
 * behind until the phone or WiFi sets it. */
static struct {
    uint8_t  pub[4];              /* the identity this is about */
    uint32_t ts;                  /* last timestamp used */
    uint32_t flood_ts;            /* last advert to the whole mesh, 0 = never */
    uint32_t name;                /* hash of the name it carried */
} g_mc_adv;

static uint32_t mc_adv_name_hash(void)
{
    const char *nm = lz_svc_identity()->long_name;
    uint32_t h = 2166136261u;
    for(int n = mc_utf8_prefix_len(nm, MAX_ADVERT_DATA_SIZE_LZ - 1); n > 0; n--, nm++) { h ^= (uint8_t)*nm; h *= 16777619u; }
    return h;
}

static void mc_adv_load(void)
{
    Preferences p;
    if(p.begin("lzmcadv", false)) {
        if(p.getBytes("last", &g_mc_adv, sizeof g_mc_adv) != sizeof g_mc_adv) memset(&g_mc_adv, 0, sizeof g_mc_adv);
        p.end();
    }
    if(memcmp(g_mc_adv.pub, g_mc_pub, 4) != 0) memset(&g_mc_adv, 0, sizeof g_mc_adv);
    memcpy(g_mc_adv.pub, g_mc_pub, 4);
}

/* an advert left the antenna */
static void mc_adv_sent(const txq_t *e)
{
    uint32_t ts;
    memcpy(&ts, e->frame + 2 + 32, 4);
    if((e->frame[0] & 3) == MC_ROUTE_FLOOD) {
        g_mc_adv.flood_ts = ts; g_mc_adv.name = e->pkt_id;
        memset(&g_adv_back, 0, sizeof g_adv_back);
    }
    Preferences p;
    if(!p.begin("lzmcadv", false)) return;
    p.putBytes("last", &g_mc_adv, sizeof g_mc_adv);
    p.end();
}

static void mc_identity_init(void)
{
    if(!lz_store_load_mc_key(g_mc_prv)) {
        if(lz_store_held() & LZ_FILE_MC_KEY) return;      /* as in lz_mtpki_init() */
        do {
            for(int i = 0; i < 32; i++) g_mc_prv[i] = (uint8_t)(esp_random() & 0xFF);
            Ed25519::derivePublicKey(g_mc_pub, g_mc_prv);
        } while(g_mc_pub[0] == 0x00 || g_mc_pub[0] == 0xFF);  /* MeshCore rejects these */
        lz_store_save_mc_key(g_mc_prv);
        Serial.printf("[ok] MeshCore identity generated: %02x%02x%02x%02x...\n",
                      g_mc_pub[0], g_mc_pub[1], g_mc_pub[2], g_mc_pub[3]);
    } else {
        Ed25519::derivePublicKey(g_mc_pub, g_mc_prv);
    }
    g_mc_id_ok = true;
    mc_adv_load();
}

extern "C" void lz_backend_keys_again(void)
{
    if(!g_mc_id_ok) mc_identity_init();
    if(!lz_mtpki_ready()) lz_mtpki_init();
}

/* assemble an ADVERT, not signed yet, into `frame`. flood=true -> ROUTE_TYPE_FLOOD (propagates
 * mesh-wide via repeaters); flood=false -> ROUTE_TYPE_DIRECT + path_len 0 (zero
 * hop, neighbors only). Returns length or -1. */
static int build_mc_advert(uint8_t *frame, int cap, bool flood)
{
    if(!g_mc_id_ok) return -1;
    const lz_identity_t *id = lz_svc_identity();

    /* app_data: flags (Chat + has-name) then the node name */
    uint8_t app[MAX_ADVERT_DATA_SIZE_LZ]; int al = 0;
    int nl = mc_utf8_prefix_len(id->long_name, MAX_ADVERT_DATA_SIZE_LZ - 1);
    app[al++] = MC_ADV_TYPE_CHAT | (nl > 0 ? 0x80 : 0);
    memcpy(app + al, id->long_name, nl); al += nl;

    uint32_t ts = lz_svc_epoch();
    if(ts <= g_mc_adv.ts) ts = g_mc_adv.ts + 1;

    /* frame: header(route|ADVERT) path_len=0  payload[pubkey ts sig app] */
    int fl = 0;
    uint8_t route = flood ? MC_ROUTE_FLOOD : MC_ROUTE_DIRECT;  /* 0x01 flood / 0x02 zero-hop */
    frame[fl++] = (MC_PAYLOAD_ADVERT << MC_TYPE_SHIFT) | route;
    frame[fl++] = 0;                              /* path_len = 0 */
    if(fl + 32 + 4 + 64 + al > cap) return -1;
    memcpy(frame + fl, g_mc_pub, 32); fl += 32;
    memcpy(frame + fl, &ts, 4);       fl += 4;
    memset(frame + fl, 0, 64);        fl += 64;   /* mc_adv_sign() */
    memcpy(frame + fl, app, al);      fl += al;
    return fl;
}

/* sign the advert in `frame`. With `later` the key task does it: false = not finished yet */
static bool mc_adv_sign(uint8_t *frame, int n, bool later)
{
    pk_job_t j = mc_adv_job(PK_SIGN, frame + 2, n - 2);
    if(later && !pk_ask(&j)) return false;
    memcpy(frame + 2 + 36, pk_get(&j)->out, 64);
    return true;
}

/* queue one advert */
static bool broadcast_mc_advert(bool flood, uint8_t flags)
{
    /* without our name on hand this would tell the whole mesh a wrong one */
    if(!g_mc_id_ok || (lz_store_held() & LZ_FILE_IDENTITY)) return false;
    uint8_t frame[160];
    int n = build_mc_advert(frame, sizeof frame, flood);
    if(n <= 0) return false;
    txq_t *e = tx_frame(PROF_MC, frame, n, 0, flags);
    if(!e) return false;
    e->sign = true;                           /* keys_service() */
    e->kind = TXK_MC_ADVERT;
    e->pkt_id = mc_adv_name_hash();
    memcpy(&g_mc_adv.ts, frame + 2 + 32, 4);
    return true;
}

/* An advert is flooded through the whole mesh by every repeater, so send one only
 * when it tells something new: our first, a changed name, or once after a restart
 * when the last is MC_ADV_BOOT_GAP_S old. Otherwise the user asks for it (MeshCore
 * screen, `mc advert`), as in the MeshCore companion firmware. */
#define MC_ADV_BOOT_GAP_S   (12u * 3600u)
#define MC_ADV_GAP_MS       60000u     /* between automatic ones, also after a failure */
#define MC_ADV_NAME_MS      10000u     /* a new name must stay this long */
static bool g_mc_boot_done;           /* the "once after a restart" question is settled */
static void mc_announce(uint32_t now)
{
    static uint32_t next, name, name_ms;
    if(!g_mc_id_ok || now - g_boot_ms < 6000 || (next && !time_reached(now, next))) return;
    uint32_t h = mc_adv_name_hash();
    if(h != name) { name = h; name_ms = now; }
    bool want = !g_mc_adv.flood_ts;
    if(!want && h != g_mc_adv.name) want = now - name_ms >= MC_ADV_NAME_MS;
    if(!g_mc_boot_done && lz_svc_time_synced()) {           /* age unknown until the clock is set */
        uint32_t t = lz_svc_epoch();
        if(t > g_mc_adv.flood_ts && t - g_mc_adv.flood_ts >= MC_ADV_BOOT_GAP_S) want = true;
        else g_mc_boot_done = true;
    }
    if(!want) return;
    next = (now + (broadcast_mc_advert(true, TXF_BG) ? MC_ADV_GAP_MS : 5000)) | 1;
}

/* MeshCore group text is length-limited on air; longer messages get clipped by
 * peers/repeaters. Keep each frame's body ("name: text") under this. */
#define MC_PUBLIC_BODY_MAX 140

/* the hash of the queued packet, 0 = not queued */
static uint32_t mc_send_one(const lz_identity_t *id, const char *text, uint8_t burst, uint32_t ts = lz_svc_epoch())
{
    uint8_t frame[200];
    mc_pkt_t p;
    int n = mc_group_encode(frame, sizeof frame, MC_PUBLIC_SECRET, ts, id->long_name, text);
    if(n <= 0 || !mc_parse(frame, n, &p)) return 0;
    txq_t *e = tx_frame(PROF_MC, frame, n);
    if(!e) return 0;
    e->burst = burst;
    e->kind = TXK_MC_PUBLIC;
    snprintf(e->text, sizeof e->text, "%s", text);
    return mc_payload_hash(&p);
}

/* send a text on the MeshCore default Public channel (GRP_TXT). Long messages
 * are auto-split into "(i/n) ..." parts so none gets clipped at the cap. */
extern "C" bool lz_backend_mc_send_public(const char *text)
{
    if(!g_ok || !g_net_mc || !text || !text[0]) return false;
    const lz_identity_t *id = lz_svc_identity();
    int budget = MC_PUBLIC_BODY_MAX - (int)strlen(id->long_name) - 2;  /* room after "name: " */
    if(budget < 16) budget = 16;
    int tlen = (int)strlen(text);

    bool ok = true;
    uint32_t h = 0;
    if(tlen <= budget) {
        h = mc_send_one(id, text, 0);                            /* fits in one frame */
    } else {
        int slice = budget - 6;                               /* leave room for "(i/n) " */
        if(slice < 8) slice = 8;
        int nparts = (tlen + slice - 1) / slice;
        if(nparts > 4) nparts = 4;                            /* cap: each part is ~1.5s of airtime + gap */
        if(txq_free() < nparts) return false;                 /* all parts or none */
        if(++g_tx_burst == 0) g_tx_burst = 1;                 /* the queue spaces the parts so they don't self-collide */
        for(int i = 0; i < nparts; i++) {
            char part[180];
            int off = i * slice, n = tlen - off;
            if(n > slice) n = slice;
            if(n < 0) n = 0;
            snprintf(part, sizeof part, "(%d/%d) %.*s", i + 1, nparts, n, text + off);
            h = mc_send_one(id, part, g_tx_burst);
            ok = ok && h;
        }
    }
    ok = ok && h;
    if(ok) lz_core_on_mc_channel_self(text, h);               /* show our send in the Public thread; echoes of the last part count */
    return ok;
}

extern "C" bool lz_backend_mc_public_at(uint32_t ts, const char *text)
{
    if(!g_ok || !g_net_mc || !text || !text[0]) return false;
    uint32_t h = mc_send_one(lz_svc_identity(), text, 0, ts);
    if(h) lz_core_on_mc_channel_self(text, h);
    return h != 0;
}

/* ---- MeshCore direct messages (TXT_MSG, M4) ---------------------------------
 * DMs use a per-peer X25519 ECDH secret from the Ed25519 identities. Peer pubkeys
 * live in the node table (persisted to nodes.db via lz_core_on_mc_node), so DM
 * decode/targeting survives a reboot — no separate RAM cache. */
#define MC_DM_PEND_N  8        /* the phone app repeats, and each try has its own ack */
static struct { uint8_t ack4[4]; char peer[24]; uint32_t t_ms; bool used; } g_mc_dm_pend[MC_DM_PEND_N];

static void send_mc_ack(const uint8_t ack4[4])
{
    uint8_t frame[10]; int fl = 0;
    frame[fl++] = (MC_PAYLOAD_ACK << MC_TYPE_SHIFT) | MC_ROUTE_FLOOD;
    frame[fl++] = 0;                                  /* path_len = 0 */
    memcpy(frame + fl, ack4, 4); fl += 4;
    frame[fl++] = 0x00;                               /* extended-attempt byte (v1.19 6-byte ACK) */
    frame[fl++] = (uint8_t)(esp_random() & 0xFF);     /* random: keeps repeat ACKs' packet hash unique */
    txq_t *e = tx_frame(PROF_MC, frame, fl, 200);     /* TXT_ACK_DELAY */
    if(e) e->kind = TXK_MC_ACK;
}

/* ---- remote admin: login sessions (RAM) + a ring of output lines for the Terminal ---- */
#define MC_ADMIN_N   4
#define MC_CLIQ_N    12
#define MC_CLIQ_W    64
static const uint32_t MC_LOGIN_TIMEOUT_MS = 20000;
static const uint32_t ACK_FROM_MC = 130, ACK_DWELL_MC = 400;   /* a direct peer acks 200 ms after our DM */
static const uint32_t ADMIN_DWELL_MC = 2500;   /* server replies after ~0.5-1s + airtime */
static struct { uint8_t pub[32]; char name[24]; bool used, pending, ok, admin; uint32_t t_ms; } g_mc_admin[MC_ADMIN_N];
static char g_mc_cliq[MC_CLIQ_N][MC_CLIQ_W];
static int  g_mc_cliq_head, g_mc_cliq_count;

static void mc_cliq_push(const char *s)
{
    if(g_mc_cliq_count == MC_CLIQ_N) {                 /* full: drop the oldest */
        g_mc_cliq_head = (g_mc_cliq_head + 1) % MC_CLIQ_N;
        g_mc_cliq_count--;
    }
    int idx = (g_mc_cliq_head + g_mc_cliq_count) % MC_CLIQ_N;
    snprintf(g_mc_cliq[idx], MC_CLIQ_W, "%s", s);
    g_mc_cliq_count++;
}

/* log a server line to serial, and queue it for the Terminal in <=56-byte, UTF-8-safe pieces */
static void mc_cli_output(const char *peer, const char *text)
{
    Serial.printf("[mc] %s> %s\n", peer, text);
    bool first = true;
    const char *p = text;
    while(*p) {
        if(*p == '\n' || *p == '\r') { p++; continue; }
        int line = 0;
        while(p[line] && p[line] != '\n' && p[line] != '\r') line++;
        int take = line > 56 ? mc_utf8_prefix_len(p, 56) : line;
        if(take <= 0) take = 1;
        char l[MC_CLIQ_W];
        if(first) snprintf(l, sizeof l, "%.12s> %.*s", peer, take, p);
        else      snprintf(l, sizeof l, "  %.*s", take, p);
        mc_cliq_push(l);
        first = false;
        p += take;
    }
    if(first) { char l[MC_CLIQ_W]; snprintf(l, sizeof l, "%.12s> (empty)", peer); mc_cliq_push(l); }
}

static int mc_admin_find(const uint8_t pub[32])
{
    for(int i = 0; i < MC_ADMIN_N; i++)
        if(g_mc_admin[i].used && memcmp(g_mc_admin[i].pub, pub, 32) == 0) return i;
    return -1;
}

/* a RESPONSE from a peer; data = bytes after the 4-byte tag. Only answers to a login we sent count. */
static void mc_on_response(const uint8_t pub[32], const char *pname, uint32_t tag, const uint8_t *data, int len)
{
    lz_mcp_on_response(pub, tag, data, len);           /* it may be for the phone app, which asks more than that */
    int s = mc_admin_find(pub);
    if(s < 0 || !g_mc_admin[s].pending) return;        /* unsolicited */
    own_heard(PROF_MC);
    bool adm; uint8_t perms;
    g_mc_admin[s].pending = false;
    if(mc_login_reply_ok(data, len, &adm, &perms)) {
        g_mc_admin[s].ok = true;
        g_mc_admin[s].admin = adm;
        mc_cli_output(pname, adm ? "login OK (admin)" : "login OK (guest)");
    } else {
        g_mc_admin[s].ok = false;
        mc_cli_output(pname, "login rejected");
    }
}

/* find a keyed MeshCore peer by name substring (same rule as `mc dm`) */
static bool mc_find_peer(const char *name, uint8_t pub[32], char *pname, int pn, bool *room)
{
    const lz_node_rt *nodes; int nn = lz_svc_nodes(&nodes);
    for(int i = 0; i < nn; i++)
        if(nodes[i].net == LZ_NET_MC && nodes[i].has_key && nodes[i].name[0] &&
           !mc_is_zeroes(nodes[i].pubkey, 32) && strstr(nodes[i].name, name)) {
            memcpy(pub, nodes[i].pubkey, 32);
            snprintf(pname, pn, "%s", nodes[i].name);
            if(room) *room = strcmp(nodes[i].role, "Room") == 0;
            return true;
        }
    return false;
}

static void handle_mc_dm(const mc_pkt_t *p, float snr)
{
    if(p->payload_len < 6 || p->payload[0] != g_mc_pub[0]) return;     /* not addressed to us */
    mc_open_t o;
    const lz_node_rt *peer = mc_sender(p, &o);
    if(!peer) {
        Serial.printf("[mc] DM to us from %02x: undecodable (peer key unknown?)\n", p->payload[1]);
        return;
    }
    const mc_dm_msg_t &dm = o.dm;
    uint8_t ppub[32]; char pname[24];
    memcpy(ppub, peer->pubkey, 32);
    snprintf(pname, sizeof pname, "%s", peer->name);
    if(dm.txt_type == MC_TXT_TYPE_CLI_COMMAND) return;   /* we never execute remote commands */
    lz_mcp_on_dm(ppub, &dm, p, snr);
    if(dm.txt_type == MC_TXT_TYPE_CLI_DATA) {            /* reply to our CLI command: only from a server we logged in to */
        int s = mc_admin_find(ppub);
        if(s >= 0 && g_mc_admin[s].ok) { own_heard(PROF_MC); mc_cli_output(pname[0] ? pname : "?", dm.text); }
        return;                                          /* never chat, never ack */
    }
    Serial.printf("[mc] DM from %s: %s  (snr %.1f)\n", pname[0] ? pname : "?", dm.text, snr);
    lz_core_on_mc_dm(ppub, pname, dm.text, snr);      /* -> Messages app */

    uint8_t ack4[4];
    uint8_t type_byte = (uint8_t)((dm.txt_type << 2) | dm.attempt);
    if(dm.txt_type == MC_TXT_TYPE_SIGNED_PLAIN)
        mc_dm_ack4_signed(ack4, dm.timestamp, type_byte, dm.sender_prefix, dm.text, g_mc_pub);
    else
        mc_dm_ack4(ack4, dm.timestamp, type_byte, dm.text, ppub);
    send_mc_ack(ack4);                                /* so the sender sees delivery */
}

static void handle_mc_ack(const uint8_t *ack4)
{
    for(int i = 0; i < MC_DM_PEND_N; i++)
        if(g_mc_dm_pend[i].used && memcmp(g_mc_dm_pend[i].ack4, ack4, 4) == 0) {
            Serial.printf("[mc] DM to %s DELIVERED\n", g_mc_dm_pend[i].peer);
            g_mc_dm_pend[i].used = false;
            lz_mcp_on_ack(ack4, millis() - g_mc_dm_pend[i].t_ms);
            own_heard(PROF_MC);
            return;
        }
}

static void handle_mc_path(const mc_pkt_t *p)
{
    /* a flood DM is ACKed via PATH carrying the ack as 'extra'.
     * PATH payloads are encrypted per-peer: [dest_hash:1][src_hash:1][mac:2][ciphertext] */
    mc_open_t o;
    const lz_node_rt *n = mc_sender(p, &o);
    if(!n) return;
    const mc_path_msg_t &pm = o.path;
    Serial.printf("[mc] PATH from %s: %d hop(s)\n", n->name, pm.path_len & 63);
    if(pm.extra_type == MC_PAYLOAD_ACK && pm.extra_len >= 4) handle_mc_ack(pm.extra);
    else if(pm.extra_type == MC_PAYLOAD_RESPONSE && pm.extra_len > 4) {
        uint32_t tag;
        memcpy(&tag, pm.extra, 4);
        mc_on_response(n->pubkey, n->name, tag, pm.extra + 4, pm.extra_len - 4);
    }
}

/* a RESPONSE addressed to us (login reply) */
static void handle_mc_response(const mc_pkt_t *p)
{
    mc_open_t o;
    const lz_node_rt *n = mc_sender(p, &o);
    if(n) mc_on_response(n->pubkey, n->name, o.resp.tag, o.resp.data, o.resp.data_len);
}

/* remote admin: log in to a repeater / room server (ANON_REQ). The reply shows up
 * as a Terminal line via lz_backend_mc_cli_pop. */
static bool mc_login_send(const uint8_t ppub[32], const char *pname, bool room, uint32_t since, const char *password)
{
    pk_job_t j = pk_secret(PK_MC, ppub);
    const uint8_t *shared = pk_get(&j)->out;
    uint8_t frame[200];
    int n = mc_login_encode(frame, sizeof frame, shared, ppub[0], g_mc_pub,
                            lz_svc_epoch(), room, since, password);
    if(n <= 0) return false;
    txq_t *e = tx_frame(PROF_MC, frame, n);
    if(e) {
        e->kind = TXK_MC_LOGIN;
        e->dwell_ms = ADMIN_DWELL_MC;
        memcpy(e->pub, ppub, 32);
        snprintf(e->name, sizeof e->name, "%s", pname);
        int s = mc_admin_find(ppub);
        if(s < 0) for(int i = 0; i < MC_ADMIN_N; i++) if(!g_mc_admin[i].used) { s = i; break; }
        if(s < 0) s = 0;                               /* table full: reuse the first */
        memcpy(g_mc_admin[s].pub, ppub, 32);
        snprintf(g_mc_admin[s].name, sizeof g_mc_admin[s].name, "%s", pname);
        g_mc_admin[s].used = true;  g_mc_admin[s].pending = true;
        g_mc_admin[s].ok = false;   g_mc_admin[s].admin = false;
        g_mc_admin[s].t_ms = millis();
        Serial.printf("[mc] login sent to %s%s\n", pname, room ? " (room)" : "");
    }
    return e != NULL;
}

extern "C" bool lz_backend_mc_login(const char *name, const char *password)
{
    if(!g_ok || !g_mc_id_ok || !g_net_mc || !name || !name[0] || !password) return false;
    uint8_t ppub[32]; char pname[24]; bool room = false;
    if(!mc_find_peer(name, ppub, pname, sizeof pname, &room)) return false;
    uint32_t now_s = lz_svc_epoch();
    return mc_login_send(ppub, pname, room, room ? (now_s ? now_s : 0xFFFFFFFFu) : 0, password);   /* admin session: no backlog replay */
}

/* remote admin: send one CLI command (needs a successful login first) */
extern "C" bool lz_backend_mc_cli(const char *name, const char *command)
{
    if(!g_ok || !g_net_mc || !name || !name[0] || !command || !command[0]) return false;
    uint8_t ppub[32]; char pname[24];
    if(!mc_find_peer(name, ppub, pname, sizeof pname, NULL)) return false;
    int s = mc_admin_find(ppub);
    if(s < 0 || !g_mc_admin[s].ok) return false;       /* not logged in: server would ignore it */

    pk_job_t j = pk_secret(PK_MC, ppub);
    const uint8_t *shared = pk_get(&j)->out;
    uint8_t frame[200], ack4[4];
    int n = mc_dm_encode(frame, sizeof frame, shared, ppub[0], g_mc_pub[0], lz_svc_epoch(),
                         MC_TXT_TYPE_CLI_DATA, 0, command, g_mc_pub, ack4);
    if(n <= 0) return false;
    txq_t *e = tx_frame(PROF_MC, frame, n);            /* no ACK for CLI text; the reply is the receipt */
    if(e) {
        e->kind = TXK_MC_CLI;
        e->dwell_ms = ADMIN_DWELL_MC;
        snprintf(e->name, sizeof e->name, "%s", pname);
        Serial.printf("[mc] cli -> %s: %s\n", pname, command);
    }
    return e != NULL;
}

static void mc_admin_expire(uint32_t now)
{
    for(int i = 0; i < MC_ADMIN_N; i++)
        if(g_mc_admin[i].used && g_mc_admin[i].pending && now - g_mc_admin[i].t_ms > MC_LOGIN_TIMEOUT_MS) {
            g_mc_admin[i].pending = false;
            Serial.printf("[mc] login to %s: no reply\n", g_mc_admin[i].name);
            mc_cli_output(g_mc_admin[i].name, "login: no reply (wrong password or out of range)");
        }
}

extern "C" int lz_backend_mc_cli_pop(char *buf, int n)
{
    if(!buf || n <= 0) return 0;
    mc_admin_expire(millis());
    if(g_mc_cliq_count == 0) { buf[0] = 0; return 0; }
    snprintf(buf, n, "%s", g_mc_cliq[g_mc_cliq_head]);
    g_mc_cliq_head = (g_mc_cliq_head + 1) % MC_CLIQ_N;
    g_mc_cliq_count--;
    return (int)strlen(buf) > 0 ? (int)strlen(buf) : 1;
}

extern "C" int lz_backend_mc_sessions(char *buf, int n)
{
    if(!buf || n <= 0) return 0;
    int k = 0, count = 0;
    buf[0] = 0;
    for(int i = 0; i < MC_ADMIN_N; i++) if(g_mc_admin[i].used) {
        const char *st = g_mc_admin[i].pending ? "waiting" : !g_mc_admin[i].ok ? "failed"
                       : g_mc_admin[i].admin ? "admin" : "guest";
        count++;
        if(k < n - 1) k += snprintf(buf + k, n - k, "  %s  %s\n", g_mc_admin[i].name, st);
    }
    if(count == 0) snprintf(buf, n, "no MeshCore logins\n");
    return count;
}

/* a chat is open: have its secret ready before something is sent */
static uint8_t g_mc_chat[32];
static bool    g_mc_chat_new;
extern "C" void lz_backend_mc_open(const char *name)
{
    char pname[24];
    g_mc_chat_new = g_mc_id_ok && mc_find_peer(name, g_mc_chat, pname, sizeof pname, NULL);
}

/* the key task's work that no received packet waits for */
static void keys_service(void)
{
    for(int i = 0; i < TXQ_N; i++)
        if(g_txq[i].used && g_txq[i].sign && mc_adv_sign(g_txq[i].frame, g_txq[i].len, true)) g_txq[i].sign = false;
    if(!g_mc_chat_new) return;
    pk_job_t j = pk_secret(PK_MC, g_mc_chat);
    g_mc_chat_new = !pk_ask(&j);
}

/* queue a text for a peer; an ack for it is looked out for, unless it is a command. Returns the length on air, 0 = not queued */
static int mc_text_send(const uint8_t ppub[32], const char *pname, const lz_mc_text_t *t, uint8_t *ack_out)
{
    pk_job_t j = pk_secret(PK_MC, ppub);
    const uint8_t *shared = pk_get(&j)->out;          /* there since the chat was opened */
    bool plain = t->type == MC_TXT_TYPE_PLAIN;
    uint8_t frame[200], ack4[4];
    int n = mc_dm_encode(frame, sizeof frame, shared, ppub[0], g_mc_pub[0],
                         t->ts, t->type, t->attempt, t->text, g_mc_pub, ack4);
    if(n <= 0) return 0;
    txq_t *e = tx_frame(PROF_MC, frame, n);
    if(!e) return 0;
    e->kind = plain ? t->show ? TXK_MC_DM : TXK_NONE : TXK_MC_CLI;
    e->dwell_from = plain ? ACK_FROM_MC : 0;          /* both on: be on MeshCore when the ACK comes */
    e->dwell_ms = plain ? ACK_DWELL_MC : ADMIN_DWELL_MC;
    memcpy(e->pub, ppub, 32);
    snprintf(e->name, sizeof e->name, "%s", pname);
    snprintf(e->text, sizeof e->text, "%s", t->text);
    if(t->show) lz_core_on_mc_dm_self(ppub, pname, t->text);      /* show our send in the thread */
    if(!plain) return n;
    int slot = 0;                                     /* a free one, or the oldest */
    for(int i = 0; i < MC_DM_PEND_N; i++) {
        if(!g_mc_dm_pend[i].used) { slot = i; break; }
        if((int32_t)(g_mc_dm_pend[i].t_ms - g_mc_dm_pend[slot].t_ms) < 0) slot = i;
    }
    memcpy(g_mc_dm_pend[slot].ack4, ack4, 4);
    snprintf(g_mc_dm_pend[slot].peer, sizeof g_mc_dm_pend[slot].peer, "%s", pname);
    g_mc_dm_pend[slot].t_ms = millis();
    g_mc_dm_pend[slot].used = true;
    if(ack_out) memcpy(ack_out, ack4, 4);
    return n;
}

/* send a direct message to a known MeshCore peer (matched by node-name substring). */
extern "C" bool lz_backend_mc_dm(const char *name, const char *text)
{
    if(!g_ok || !g_mc_id_ok || !g_net_mc || !name || !text || !text[0]) return false;
    const lz_node_rt *nodes; int nn = lz_svc_nodes(&nodes);
    uint8_t ppub[32]; char pname[24]; bool found = false;
    for(int i = 0; i < nn; i++)
        if(nodes[i].net == LZ_NET_MC && nodes[i].has_key && nodes[i].name[0] &&
           !mc_is_zeroes(nodes[i].pubkey, 32) &&
           strstr(nodes[i].name, name)) {
            memcpy(ppub, nodes[i].pubkey, 32);
            snprintf(pname, sizeof pname, "%s", nodes[i].name);
            found = true; break;
        }
    if(!found) return false;                          /* unknown peer: need their advert first */

    lz_mc_text_t t = { MC_TXT_TYPE_PLAIN, 0, true, lz_svc_epoch(), text };
    return mc_text_send(ppub, pname, &t, NULL) > 0;
}

/* ---- the same by key, for the MeshCore app on a phone ---- */
extern "C" const uint8_t *lz_backend_mc_key(void) { return g_mc_id_ok ? g_mc_pub : NULL; }

extern "C" void lz_backend_mc_radio(lz_mc_radio_t *out)
{
    const rf_prof_t *p = &g_prof[PROF_MC];
    *out = { (uint32_t)lroundf(p->freq * 1000), (uint32_t)lroundf(p->bw * 1000), p->sf, p->cr };
}

extern "C" bool lz_backend_mc_ready(const uint8_t pub[32])
{
    pk_job_t j = pk_secret(PK_MC, pub);
    return !g_ok || !g_mc_id_ok || pk_ask(&j);
}

/* as MeshCore reckons for a flood, and with both networks on we are not always there */
static uint32_t mc_answer_ms(int len) { return 500 + 16 * ((prof_airtime_us(&g_prof[PROF_MC], len) + 500) / 1000) + (g_net_mt ? 4000 : 0); }

static const lz_node_rt *mc_node(const uint8_t pub[32])
{
    const lz_node_rt *n;
    int nn = lz_svc_nodes(&n);
    for(; nn > 0; nn--, n++) if(n->net == LZ_NET_MC && n->has_key && !memcmp(n->pubkey, pub, 32)) return n;
    return NULL;
}

extern "C" bool lz_backend_mc_text(const uint8_t pub[32], const lz_mc_text_t *t, uint8_t ack4[4], uint32_t *wait_ms)
{
    const lz_node_rt *n = mc_node(pub);
    if(!g_ok || !g_mc_id_ok || !g_net_mc || !n) return false;
    char name[24];
    snprintf(name, sizeof name, "%s", n->name);
    int len = mc_text_send(pub, name, t, ack4);
    *wait_ms = mc_answer_ms(len);
    return len > 0;
}

extern "C" bool lz_backend_mc_login_to(const uint8_t pub[32], uint32_t since, const char *password, uint32_t *wait_ms)
{
    const lz_node_rt *n = mc_node(pub);
    if(!g_ok || !g_mc_id_ok || !g_net_mc || !n) return false;
    char name[24];
    snprintf(name, sizeof name, "%s", n->name);
    *wait_ms = mc_answer_ms(2 + 35 + 32);
    return mc_login_send(pub, name, !strcmp(n->role, "Room"), since, password);
}

extern "C" bool lz_backend_mc_request(const uint8_t pub[32], const uint8_t *data, int len, uint32_t *tag, uint32_t *wait_ms)
{
    if(!g_ok || !g_mc_id_ok || !g_net_mc) return false;
    pk_job_t j = pk_secret(PK_MC, pub);
    uint8_t frame[200];
    *tag = lz_svc_epoch();                            /* servers want each one newer than the last */
    int n = mc_request_encode(frame, sizeof frame, pk_get(&j)->out, pub[0], g_mc_pub[0], *tag, data, len);
    txq_t *e = n > 0 ? tx_frame(PROF_MC, frame, n) : NULL;
    if(!e) return false;
    e->dwell_ms = ADMIN_DWELL_MC;
    *wait_ms = mc_answer_ms(n);
    return true;
}

extern "C" int lz_backend_mc_self_advert(uint8_t *out, int cap)
{
    static uint8_t frame[160];                        /* while it is being signed */
    static int n;
    if(!g_mc_id_ok || (lz_store_held() & LZ_FILE_IDENTITY)) return -1;
    if(!n) {
        if((n = build_mc_advert(frame, sizeof frame, true)) <= 0 || n > cap) { n = 0; return -1; }
        memcpy(&g_mc_adv.ts, frame + 2 + 32, 4);      /* the next one is newer */
    }
    if(!mc_adv_sign(frame, n, true)) return 0;
    memcpy(out, frame, n);
    int len = n;
    n = 0;
    return len;
}

extern "C" int lz_backend_mc_import(const uint8_t *frame, int len)
{
    mc_pkt_t p;
    mc_advert_t a;
    if(!mc_parse(frame, len, &p) || !mc_advert_decode(&p, &a) || !a.has_name || mc_is_zeroes(a.pubkey, 32) || !memcmp(a.pubkey, g_mc_pub, 32)) return -1;
    pk_job_t j = mc_adv_job(PK_VERIFY, p.payload, p.payload_len);
    if(!pk_ask(&j)) return 0;
    if(!pk_get(&j)->ok) return -1;
    lz_core_on_mc_node(a.pubkey, a.name, a.adv_type, NAN);
    return mc_node(a.pubkey) ? 1 : -1;
}

/* Look out for this frame if everybody who hears it should repeat it, and we listen there */
static void own_watch(const txq_t *e)
{
    mt_frame_t f;
    mc_pkt_t p;
    if(e->flags & (TXF_RELAY | TXF_ACK) || e->kind == TXK_MC_ACK) return;
    if(e->prof == PROF_MT && g_net_mt && mt_header_read(e->frame, e->len, &f) && f.hop_limit) own_sent(PROF_MT, f.id);
    if(e->prof == PROF_MC && g_net_mc && mc_parse(e->frame, e->len, &p) && p.route_type == MC_ROUTE_FLOOD) {
        uint32_t h = mc_payload_hash(&p);
        own_sent(PROF_MC, h);
        if(e->kind == TXK_MC_ADVERT) g_adv_back.id = h;
    }
}

/* a frame has left the antenna */
static void tx_sent(const txq_t *e, uint32_t now)
{
    if(e->kind == TXK_MT_MSG) { lz_mtc_note_tx(e->pkt_id, true); lz_core_on_tx_sent(e->pkt_id); }
    if(e->kind == TXK_MC_ADVERT) mc_adv_sent(e);
    if(e->kind == TXK_MT_ACK)
        for(int i = 0; i < 8; i++) if(g_acked[i].id == e->pkt_id) g_acked[i].ms = now;
    own_watch(e);
}

/* A frame we had accepted could not be sent (radio error twice, or its network
 * was switched off). Its sender was told "queued", so tell the user now. */
static void tx_failed(const txq_t *e)
{
    char note[LZ_TEXT_MAX];
    snprintf(note, sizeof note, "[not sent] %s", e->text);
    switch(e->kind) {
        case TXK_MT_MSG:
            lz_mtc_note_tx(e->pkt_id, false);
            lz_core_on_tx_failed(e->pkt_id);
            break;
        case TXK_MT_NODEINFO: g_nodeinfo_next = millis() + NODEINFO_GAP_MS; break;   /* not in 3 hours */
        case TXK_MC_PUBLIC: lz_core_on_mc_channel_self(note, 0); break;
        case TXK_MC_DM:     lz_core_on_mc_dm_self(e->pub, e->name, note); break;
        case TXK_MC_LOGIN: {
            int s = mc_admin_find(e->pub);
            if(s >= 0) g_mc_admin[s].pending = false;
            mc_cli_output(e->name, "login not sent (radio)");
            break;
        }
        case TXK_MC_CLI:    mc_cli_output(e->name, "command not sent (radio)"); break;
        default: break;
    }
}

/* list known MeshCore peers (serial `mc peers`) */
extern "C" int lz_backend_mc_peers(char *buf, int n)
{
    const lz_node_rt *nodes; int nn = lz_svc_nodes(&nodes);
    int k = 0, count = 0;
    for(int i = 0; i < nn; i++) if(nodes[i].net == LZ_NET_MC && nodes[i].has_key && !mc_is_zeroes(nodes[i].pubkey, 32)) {
        count++;
        if(k < n - 1)
            k += snprintf(buf + k, n - k, "  %02x  %s\n", nodes[i].pubkey[0],
                          nodes[i].name[0] ? nodes[i].name : "(noname)");
    }
    if(count == 0) snprintf(buf, n, "no MeshCore peers with keys yet\n");
    return count;
}

/* ================= backend contract ================= */

/* the whole chip setup from a hardware reset on; also used to revive it */
static int radio_setup(void)
{
    radio.revive();
    radio_hal.busy_ms = 50;              /* patience: this must not fail for a slow crystal */
    const rf_prof_t *p = &g_prof[PROF_MT];
    int st = radio.begin(p->freq, p->bw, p->sf, p->cr, p->sync, g_tx_dbm, p->preamble, RF_TCXO_V);
    radio_hal.busy_ms = LZ_BUSY_MS;
    if(st != RADIOLIB_ERR_NONE) return st;
    front_apply();
    radio.setDio2AsRfSwitch(true);
    radio.setCRC(true);                  /* Meshtastic uses hardware CRC */
    radio.setDio1Action(on_dio1);
    return radio.dead ? RADIOLIB_ERR_SPI_CMD_TIMEOUT : st;      /* it hung on the way */
}

/* A chip that lost its settings (brown-out, static discharge) or hangs gets a
 * hardware reset and the full setup, in small steps so the UI keeps running. If it
 * does not help, or not for long, the next try waits 1 s, then 10 s, then 60 s. */
enum { FIX_NONE, FIX_WAIT, FIX_LOW, FIX_HIGH };
static struct { uint8_t st, fails; uint32_t at, ok_ms, n, ms; } g_fix;

static bool chip_service(uint32_t now)          /* true = the radio is not usable now */
{
    static const uint32_t backoff[] = { 0, 1000, 10000, 60000 };
    if(!g_chip_lost) return false;
    if(g_fix.st == FIX_NONE) {
        if(!hop_stop()) return true;            /* the hopper lets go first */
        if(g_fix.n && now - g_fix.ok_ms > 600000u) g_fix.fails = 0;      /* it had worked for a while */
        g_listening = false;
        g_fix.st = FIX_WAIT;
        g_fix.at = now + backoff[g_fix.fails];
        static bool told;
        if(g_agc.failed && !told) {
            told = true;
            lz_dbg_log(LZ_DBG_ERR, NULL, "radio: gain control reset failed (chip errors 0x%04x), off until the restart", g_agc.err);
        }
        lz_dbg_log(LZ_DBG_ERR, NULL, "radio: SX1262 %s, resetting it", radio.dead ? "hangs" : "lost its settings");
        return true;
    }
    if(!time_reached(now, g_fix.at)) return true;
    if(g_fix.st == FIX_WAIT) {
        digitalWrite(PIN_LORA_RESET, LOW);
        g_fix.st = FIX_LOW; g_fix.at = now + 2;
    } else if(g_fix.st == FIX_LOW) {
        digitalWrite(PIN_LORA_RESET, HIGH);
        g_fix.st = FIX_HIGH; g_fix.at = now + 10;
    } else {
        uint32_t t0 = millis();
        radio.revive();
        radio_hal.hold();                       /* or this takes 200 ms while the screen scrolls */
        /* look before begin(), which tries ten times if nobody is there */
        bool ok = digitalRead(PIN_LORA_BUSY) == LOW && radio.present() && radio_setup() == RADIOLIB_ERR_NONE;
        if(ok) {                                /* tune and listen again */
            g_dio_flag = g_chip_lost = false;
            if(g_net_mt != g_net_mc) apply_profile(g_net_mt ? PROF_MT : PROF_MC);
            else g_cfg_net = true;
        }
        radio_hal.unhold();
        if(g_fix.fails < 3) g_fix.fails++;
        g_fix.st = ok ? FIX_NONE : FIX_WAIT;
        g_fix.at = now + backoff[g_fix.fails];
        if(!ok) { lz_dbg_log(LZ_DBG_ERR, NULL, "radio: SX1262 does not answer"); return true; }
        g_fix.n++; g_fix.ok_ms = millis(); g_fix.ms = g_fix.ok_ms - t0;
        lz_dbg_log(LZ_DBG_ERR, NULL, "radio: SX1262 is back (setup took %lu ms)", (unsigned long)g_fix.ms);
        return g_chip_lost;
    }
    return true;
}

/* One network on: is the chip still listening, and for LoRa? One that lost its settings
 * between two commands listens as well, but in FSK mode, and hears nothing. (The hopper
 * asks the first at every hop and the second every 10 s.) */
static void chip_check(uint32_t now)
{
    static uint32_t last;
    static uint8_t bad;
    if(!g_listening || g_tx_cur >= 0 || now - last < 2000) return;
    last = now;
    if(radio.receiving() && radio.isLora()) {
        bad = 0;
        if(!g_pre_ms && !(radio.irqs() & RADIOLIB_SX126X_IRQ_HEADER_VALID)) floor_add(g_active, radio.getRSSI(false));
        return;
    }
    if(++bad >= CHIP_FAULTS || !radio.isLora()) { bad = 0; g_chip_lost = true; }
    else apply_profile(g_active);
}

/* one network on: reset the gain control when nothing has been heard for a minute.
 * true = under way, leave the radio alone. */
static bool agc_service(uint32_t now)
{
    static uint32_t at;
    static bool on;
    if(!on) {
        bool due = g_agc_on && now - g_agc.ms >= AGC_QUIET_MS && now - g_rx_ms >= AGC_QUIET_MS;
        if(!(g_agc.now || due) || !g_listening || g_dio_flag || txq_free() != TXQ_N) return false;
        if((g_pre_ms && now - g_pre_ms < 2000) || (radio.irqs() & RADIOLIB_SX126X_IRQ_HEADER_VALID)) return false;
        on = true; at = now;
        g_agc.step = 0;
        g_listening = false;
    }
    if(g_chip_lost) { on = false; return false; }
    if(!time_reached(now, at)) return true;
    uint32_t w = radio.nap(g_agc.step++);
    if(w) { at = now + w / 1000 + 1; return true; }
    on = false;
    if(!agc_done()) return true;
    apply_profile(g_active);
    return false;
}

/* test: reset the chip behind the driver's back (`rf crash`) */
extern "C" void lz_backend_rf_crash(void)
{
    digitalWrite(PIN_LORA_RESET, LOW);
    delayMicroseconds(200);
    digitalWrite(PIN_LORA_RESET, HIGH);
}

static void learn_load(void)
{
    Preferences p;
    if(!p.begin("lzhop", false)) return;
    /* an older firmware saved the counts only */
    if(p.getBytes("learn2", &g_learn, sizeof g_learn) < sizeof g_learn.net) memset(&g_learn, 0, sizeof g_learn);
    p.end();
}

/* keep what the hopper learned: once an hour, more often while it is little */
static void learn_save(uint32_t now)
{
    static uint32_t last;
    static int saved_n;
    int n = hist_n(g_learn.net[0].hist) + hist_n(g_learn.net[1].hist);
    if(!g_learn_new && (now - last < (n < 100 ? 600000u : 3600000u) || n == saved_n)) return;
    g_learn_new = false; last = now; saved_n = n;
    Preferences p;
    if(!p.begin("lzhop", false)) return;
    p.putBytes("learn2", &g_learn, sizeof g_learn);
    p.end();
}

void lz_backend_init(void)
{
    g_boot_ms = millis();
    /* hard-reset the SX1262 before begin (working examples do this; without
     * it begin() can spin on BUSY up to a multi-second SPI timeout) */
    pinMode(PIN_LORA_RESET, OUTPUT);
    digitalWrite(PIN_LORA_RESET, LOW);  delay(10);
    digitalWrite(PIN_LORA_RESET, HIGH); delay(10);
    int st = radio_setup();
    g_begin_state = st;
    if(st != RADIOLIB_ERR_NONE) { g_ok = false; return; }
    rx_start();
    g_txq = (txq_t *)heap_caps_calloc(TXQ_N, sizeof(txq_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if(!g_txq) g_txq = (txq_t *)calloc(TXQ_N, sizeof(txq_t));
    g_rxq = (rxq_t *)heap_caps_calloc(RXQ_N, sizeof(rxq_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if(!g_rxq) g_rxq = (rxq_t *)calloc(RXQ_N, sizeof(rxq_t));
    if(!g_txq || !g_rxq) { g_ok = false; return; }
    g_ok = true;
    mc_identity_init();                  /* prepare our MeshCore Ed25519 identity */
    learn_load();
    lz_mtpki_init();                     /* prepare our Meshtastic X25519 (PKI DM) identity */
    pk_start();
    lz_backend_set_networks(g_net_mt, g_net_mc);   /* settings may have been loaded before this */
}

bool lz_backend_ok(void) { return g_ok; }
int  lz_backend_begin_state(void) { return g_begin_state; }

void lz_backend_set_tx_power(int dbm)
{
    if(dbm < -9) dbm = -9; if(dbm > 22) dbm = 22;   /* SX1262 range */
    g_tx_dbm = dbm;
    if(g_ok) g_cfg_power = true;     /* applied by the loop, never mid-transmit; init uses it as is */
}

void lz_backend_set_mc_path(int mode) { g_mc_path = mode >= 0 && mode <= 2 ? mode : 0; }

/* `rf ocp`, `rf boost`: until reboot, to compare with another node. -1 = keep */
extern "C" void lz_backend_rf_front(int ocp_ma, int boost)
{
    if(ocp_ma == 60 || ocp_ma == 140) g_ocp_ma = ocp_ma;
    if(boost >= 0) g_rx_boost = boost != 0;
    if(g_ok) g_cfg_front = true;             /* the loop applies it, never mid-packet */
}

/* `rf wake`: the proof that early selects hung the radio. They are refused either way */
extern "C" void lz_backend_rf_wake(bool on) { radio.wake = on; }

/* `rf dump`: what the chip really holds */
extern "C" int lz_backend_rf_dump(char *buf, int n)
{
    if(!g_ok) return snprintf(buf, n, "[--] radio not running");
    if(g_chip_lost) return snprintf(buf, n, "[--] the radio chip is being reset, try again");
    int o = radio.reg(RADIOLIB_SX126X_REG_OCP_CONFIGURATION), g = radio.reg(RADIOLIB_SX126X_REG_RX_GAIN);
    if(o < 0 || g < 0) return snprintf(buf, n, radio.dead ? "[--] the radio chip does not answer"
                                                          : "[--] gain control reset under way (change pending)");
    return snprintf(buf, n, "0x08E7 = 0x%02x  current limit %.1f mA (set: %d)\n"
                            "0x08AC = 0x%02x  rx gain %s (set: %s)%s",
                    (unsigned)o & 0xFF, o * 2.5, g_ocp_ma,
                    (unsigned)g & 0xFF, g == 0x96 ? "boosted" : g == 0x94 ? "power saving" : "?",
                    g_rx_boost ? "boosted" : "power saving", g_cfg_front ? "\n(change pending)" : "");
}

void lz_backend_loop(void)
{
    if(!g_ok) return;

    mc_admin_expire(millis());

    uint32_t now = millis();
    tx_expire(now);

    if(radio.dead) g_chip_lost = true;                      /* whichever call found out */
    if(g_chip_lost) {
        if(g_tx_cur >= 0) tx_finish(RADIOLIB_ERR_TX_TIMEOUT, now);      /* that frame will be tried again */
        if(g_hop_on) hand_out(now);                         /* book what the hopper did last */
        rx_drain();
        if(chip_service(now)) return;
    }
    if(g_hop_on) {
        if(hop_service(now)) return;
        if(g_cfg_net || g_cfg_tune || g_cfg_power || g_cfg_front || g_cfg_mt) {
            if(!hop_stop()) return;          /* a frame is on the air: next pass */
            hand_out(millis());              /* book what was sent last */
            g_hand[0].state = g_hand[1].state = HAND_EMPTY;
            while(rxq_n()) rx_drain(true);   /* came at the last moment, and its network may be off now */
            g_cfg_net = true;                /* set the radio up again from scratch */
            cfg_apply();
        }
    } else {
        /* a frame is on the air: everything below needs the radio, so leave it alone */
        if(g_tx_cur >= 0) {
            tx_poll(now);
            if(g_tx_cur >= 0) return;
        }
        if(agc_service(now)) return;         /* before anything else: the chip may be asleep */
        /* Process a completed packet FIRST: a retune (apply_profile -> standby)
         * would drop the frame still in the radio buffer. */
        drain_rx();
        if(rx_drain() || rxq_n()) return;    /* while we send, nobody looks at them */
        chip_check(now);
        if(g_chip_lost) return;
        cfg_apply();
    }
    now = millis();
    if(g_hop_on) learn_save(now);

    /* age out stale MC-DM delivery-tracking entries so the table can't fill (30s) */
    for(int i = 0; i < MC_DM_PEND_N; i++)
        if(g_mc_dm_pend[i].used && (uint32_t)(now - g_mc_dm_pend[i].t_ms) > 30000u)
            g_mc_dm_pend[i].used = false;

    if(g_net_mt) pend_service(now);

    /* announce our Meshtastic node info shortly after boot, when our name changes,
     * and every 3 hours — only while actually listening on Meshtastic, so it
     * doesn't cost a retune */
    if(g_net_mt && prof_here(PROF_MT) && now - g_boot_ms > 4000) {
        if(g_last_nodeinfo && now - g_last_nodeinfo > NODEINFO_GAP_MS) {
            char name[sizeof g_nodeinfo_name];
            nodeinfo_name(name, sizeof name);
            if(strcmp(name, g_nodeinfo_name) != 0 && !time_reached(now, g_nodeinfo_next - 5000)) g_nodeinfo_next = now;
        }
        if(time_reached(now, g_nodeinfo_next)) broadcast_nodeinfo(now);
    }

    if(g_net_mc && prof_here(PROF_MC)) mc_announce(now);

    keys_service();

    if(!g_hop_on) tx_service(millis());
}

/* free transmit queue slots, for the phone app's queue display */
extern "C" int lz_backend_tx_free(void) { return txq_free(); }

bool lz_backend_send(lz_mt_packet_t *p)
{
    if(!g_ok || !g_net_mt) return false;        /* Meshtastic TX needs the MT network on */
    int slot = mt_channel_slot(p->chan);
    if(slot < 0) return false;                  /* that private channel is gone: never on another one */
    if(!lz_pos_gate(p)) return false;           /* whoever made it: our position only where it is shared */
    if(lz_dbg_on(LZ_DBG_RADIO))
        lz_dbg_log(LZ_DBG_RADIO, NULL, "tx mt to !%08x id 0x%08x port %d len %d hop %d%s",
                   (unsigned)p->to, (unsigned)p->id, (int)p->portnum, (int)p->plen,
                   (int)p->hop_limit, p->want_ack ? " want_ack" : "");

    /* wrap the service payload in a Data protobuf, encrypt, frame, transmit */
    static struct work { mt_data_t d; mt_frame_t f; uint8_t plain[251], blob[251], frame[MT_LORA_MAX]; } *w;    /* 1.3 KB: not on the stack */
    if(!w && !(w = (struct work *)lz_cold_calloc(1, sizeof *w))) return false;
    mt_data_t &d = w->d;
    memset(&d, 0, sizeof d);
    d.portnum = p->portnum;
    if(p->plen > MT_DATA_PAYLOAD_MAX) return false;    /* stock nodes drop longer ones */
    memcpy(d.payload, p->payload, p->plen);
    d.plen = p->plen;
    d.want_response = p->want_response;
    d.request_id = p->request_id;
    d.reply_id = p->reply_id;
    d.emoji = p->emoji;
    d.has_bitfield = true;

    uint8_t *plain = w->plain, *frame = w->frame;
    int pn = mt_data_encode(plain, sizeof w->plain, &d);
    if(pn < 0) return false;

    mt_frame_t &f = w->f;
    memset(&f, 0, sizeof f);
    f.to = p->to; f.from = p->from; f.id = p->id;
    f.hop_limit = p->hop_limit; f.hop_start = p->hop_start ? p->hop_start : p->hop_limit;
    f.want_ack = p->want_ack;
    f.next_hop = p->next_hop;
    f.relay_node = mt_relay_id(p->from);

    int payload_len;

    /* DM to a node whose public key we know -> PKI-encrypt (channel byte 0).
     * Otherwise (broadcast/channel, or no key yet) -> legacy PSK channel crypt. */
    uint8_t peer_pub[32];
    bool is_dm = p->to != MT_BROADCAST && p->to != p->from && mt_port_uses_pki(p->portnum);
    /* our own key is on a card that fails: a DM must not go out readable for all */
    if(is_dm && !lz_mtpki_ready()) return false;
    bool pki = is_dm && lz_mtpki_ready() && lz_svc_node_pubkey(p->to, peer_pub);
    pk_job_t j;
    if(pki) j = pk_secret(PK_MT, peer_pub);
    /* DM but we don't have the peer's key yet: queue it + request the key (retried in
     * the loop), then send for real when the key lands. The same while the key task
     * works on the secret that goes with it. */
    if(is_dm && lz_mtpki_ready() && !(pki && pk_ask(&j))) {
        int i = 0;
        for(int k = 0; k < LZ_PEND_N; k++) if(g_pend[k].used && g_pend[k].pkt.id == p->id) return true;    /* waits already */
        while(i < LZ_PEND_N && g_pend[i].used) i++;
        if(i < LZ_PEND_N) {
            g_pend[i].pkt = *p; g_pend[i].since = millis(); g_pend[i].asked = pki || key_ask(p->to) ? 1 : 0; g_pend[i].used = true;
            return true;                             /* queued (will send on key arrival) */
        }
        if(!pki) return false;                       /* too many waiting: say so, don't lose it */
    }
    if(pki) {
        const pk_job_t *s = pk_get(&j);
        int bl = s->ok ? lz_mtpki_encrypt(s->out, p->from, p->id, plain, pn, w->blob, sizeof w->blob) : -1;
        if(bl < 0) return false;
        f.channel_hash = 0;                              /* PKI DM sentinel */
        if(MT_HEADER_LEN + bl > (int)sizeof w->frame) return false;
        mt_header_write(frame, &f);
        memcpy(frame + MT_HEADER_LEN, w->blob, bl);
        payload_len = bl;
    } else {
        mt_crypt_at(slot, plain, pn, p->from, p->id);    /* AES-CTR with the channel PSK */
        f.channel_hash = (uint8_t)mt_channel_hash_at(slot);
        if(MT_HEADER_LEN + pn > (int)sizeof w->frame) return false;
        mt_header_write(frame, &f);
        memcpy(frame + MT_HEADER_LEN, plain, pn);
        payload_len = pn;
    }
    /* true = queued; the queue retunes to MT if a TDM slot has us on MeshCore */
    txq_t *e = tx_frame(PROF_MT, frame, MT_HEADER_LEN + payload_len, 0, (p->bg ? TXF_BG : 0) | (lz_pos_inside(p) ? TXF_POS : 0));
    if(!e) return false;
    e->kind = TXK_MT_MSG;
    e->chan = p->chan;
    e->pkt_id = p->id;
    if(p->want_ack && p->to != MT_BROADCAST) e->dwell_ms = ack_dwell_mt();
    return true;
}

int lz_backend_withdraw_position(uint32_t chan, int what)
{
    int n = 0;
    if(g_txq) for(int i = 0; i < TXQ_N; i++) {
        const txq_t *e = &g_txq[i];
        if(!e->used || !(e->flags & TXF_POS)) continue;
        if(what == LZ_WITHDRAW_CHANNEL ? e->chan != chan : what == LZ_WITHDRAW_REGULAR && !(e->flags & TXF_BG)) continue;
        if(!tx_withdraw(i, millis())) continue;
        tx_failed(e);                           /* the slot is free, its content still there */
        n++;
    }
    return n;
}

void lz_backend_stats(lz_radio_stats_t *out)
{
    uint32_t up = millis() - g_boot_ms;
    g_stats.util_pct = up ? (float)g_airtime_ms / (float)up * 100.0f : 0.0f;
    *out = g_stats;
}

/* ================= TDM control (called from the UI / serial console) ================= */

/* Enable/disable each network. Drives the schedule: both -> round-robin split,
 * one -> that profile 100% (no switching), neither -> radio idle. */
extern "C" void lz_backend_set_networks(bool mt, bool mc)
{
    g_net_mt = mt;
    g_net_mc = mc;
    if(!g_ok) return;
    g_cfg_net = true;                    /* the loop retunes, never mid-transmit */
}

extern "C" void lz_backend_set_airtime(int mode)
{
    int next = lz_airtime_mode_clamp(mode);
    if(g_airtime_mode == next) return;
    g_airtime_mode = next;               /* the hopper reads it at every window */
    g_plan_old = true;
}

/* live-tune the MeshCore RF profile (serial `rf mc <freq> <bw> <sf> <cr> [sync]`).
 * 0, or sync < 0, leaves a value unchanged. false = refused, and `why` says what is
 * allowed; then nothing has changed. */
extern "C" bool lz_backend_mc_tune(float freq, float bw, int sf, int cr, int sync, char *why, int n)
{
    rf_prof_t p = g_prof[PROF_MC];
    if(freq != 0.0f)  p.freq = freq;
    if(bw > 0.0f)     p.bw = bw;
    if(sf >= 5 && sf <= 12) { p.sf = sf; p.preamble = sf <= 8 ? 32 : 16; }
    if(cr >= 5 && cr <= 8)  p.cr = cr;
    if(sync >= 0)           p.sync = (uint8_t)sync;
    if(!prof_allowed(&p)) {
        double half = p.bw / 2000.0;                          /* rounded to kHz, inwards */
        if(hop_bw_code(p.bw) < 0) snprintf(why, n, "not changed: the radio chip has no bandwidth of %.1f kHz", (double)p.bw);
        else snprintf(why, n, "not changed: allowed are %.3f to %.3f MHz (US band, %.1f kHz bandwidth)",
                      ceil((BAND_LOW_MHZ + half) * 1000) / 1000, floor((BAND_HIGH_MHZ - half) * 1000) / 1000, (double)p.bw);
        return false;
    }
    g_prof[PROF_MC] = p;
    g_cfg_tune = true;                                        /* the loop applies it */
    return true;
}

/* MeshCore identity (pubkey hex) for the serial console */
extern "C" int lz_backend_mc_id(char *buf, int n)
{
    if(!g_mc_id_ok) return snprintf(buf, n, "(no MeshCore identity)");
    int k = snprintf(buf, n, "MeshCore pubkey: ");
    for(int i = 0; i < 32 && k < n - 2; i++) k += snprintf(buf + k, n - k, "%02x", g_mc_pub[i]);
    return k;
}

/* self-test: build our advert, parse + Ed25519-verify it exactly as a remote
 * MeshCore node would. VALID here == a real node will accept our advert. */
extern "C" int lz_backend_mc_selftest(char *buf, int n)
{
    if(!g_mc_id_ok) return snprintf(buf, n, "no MeshCore identity");
    uint8_t frame[160];
    int fl = build_mc_advert(frame, sizeof frame, true);
    if(fl <= 0) return snprintf(buf, n, "build failed");
    mc_set_path_mode(frame, g_mc_path);
    mc_adv_sign(frame, fl, false);

    mc_pkt_t p;
    if(!mc_parse(frame, fl, &p)) return snprintf(buf, n, "parse failed");
    mc_advert_t a;
    if(!mc_advert_decode(&p, &a)) return snprintf(buf, n, "decode failed (type=%d)", p.payload_type);

    pk_job_t j = mc_adv_job(PK_VERIFY, p.payload, p.payload_len);
    pk_run(&j);
    bool ok = j.ok;

    return snprintf(buf, n, "advert %d bytes | type=%s route=FLOOD | name='%s' | Ed25519 sig=%s",
                    fl, mc_type_name(p.payload_type), a.has_name ? a.name : "", ok ? "VALID" : "INVALID");
}

/* queue one self-advert now (the queue retunes to MeshCore if needed, and back
 * when MeshCore is off). flood=true -> mesh-wide; flood=false -> zero-hop. */
extern "C" bool lz_backend_mc_advert_now(bool flood)
{
    if(!g_ok || !g_mc_id_ok) return false;
    return broadcast_mc_advert(flood, TXF_FORCE);
}

/* short MeshCore address ("MC-978bbe5f") for the UI identity card */
extern "C" void lz_backend_mc_addr(char *buf, int n)
{
    if(g_mc_id_ok)
        snprintf(buf, n, "MC-%02x%02x%02x%02x", g_mc_pub[0], g_mc_pub[1], g_mc_pub[2], g_mc_pub[3]);
    else
        snprintf(buf, n, "MeshCore");
}

/* both networks on: hop (default) or fixed slots. Not saved: a restart hops. */
extern "C" void lz_backend_rf_slots(bool on) { g_hop_slots = on; g_hop_fell = false; }

/* how much exclusive time is given back to the other network; 100 = strict split */
/* preamble symbols the hop windows allow for, until reboot; 0 = as learned */
extern "C" void lz_backend_rf_ndet(float sym)
{
    g_hop_ndet_user = sym <= 0 ? 0 : sym < HOP_NDET_MIN ? HOP_NDET_MIN : sym > HOP_NDET_MAX ? HOP_NDET_MAX : sym;
    if(g_hop_on) hop_windows();
}

/* learn what the packets are like from scratch */
extern "C" void lz_backend_rf_relearn(void)
{
    hop_learn_reset(0); hop_learn_reset(1);
    g_learn_new = true;
    if(g_hop_on) hop_windows();
}
extern "C" void lz_backend_rf_cad(bool on) { g_cad_on = on; }
/* false = refused: it failed once since the restart */
extern "C" bool lz_backend_rf_agc(bool on)
{
    g_agc_on = on && !g_agc.failed;
    return !on || !g_agc.failed;
}
/* one gain control reset now, whatever the traffic */
extern "C" bool lz_backend_rf_agc_now(void)
{
    if(g_agc.failed) return false;
    g_agc.now = true;
    return true;
}

/* `rf peek`: show the results so far; start a new round when none is running */
extern "C" int lz_backend_rf_peek(char *buf, int n)
{
    int k = snprintf(buf, n, "reading packets while they come in (needs both networks on):\n");
    for(int i = 0; i < g_peek.n && k < n; i++)
        k += snprintf(buf + k, n - k, "  %s, %d bytes: right at the header %d, 15 symbols later %d\n", g_peek.res[i].prof ? "MeshCore" : "Meshtastic",
                      g_peek.res[i].len, g_peek.res[i].hdr, g_peek.res[i].later);
    if(g_peek.left <= 0) {
        if(!g_peek.at_hdr) g_peek.at_hdr = (uint8_t *)malloc(512);
        if(!g_peek.at_hdr) return k;
        g_peek.later = g_peek.at_hdr + 256;
        g_peek.n = 0;
        g_peek.left = PEEK_N;
        if(k < n) k += snprintf(buf + k, n - k, "testing the next %d packets, repeat the command to see them", PEEK_N);
    } else if(k < n) k += snprintf(buf + k, n - k, "%d packets to go", (int)g_peek.left);
    return k;
}
extern "C" void lz_backend_rf_repay(int pct) { g_hop_repay = pct < 0 ? 0 : pct > 100 ? 100 : pct; }

static uint32_t g_hs_since;                   /* counters started then */
extern "C" void lz_backend_rf_reset(void)
{
    HOP_STATS_LOCK();
    memset(&g_hs, 0, sizeof g_hs);
    HOP_STATS_UNLOCK();
    g_rx_mt = g_rx_mc = 0;
    memset(g_tx_n, 0, sizeof g_tx_n);
    memset(g_crc_n, 0, sizeof g_crc_n);
    memset(&g_relays, 0, sizeof g_relays);
    memset(g_own_n, 0, sizeof g_own_n);
    for(auto &o : g_own) o.back = true;           /* not counted when they come back later */
    g_tx_expired = 0;
    g_hs_since = millis();
}

static double avg_ms(uint64_t us, uint32_t n) { return n ? (double)us / n / 1000.0 : 0.0; }

/* schedule and radio counters for the serial console */
extern "C" int lz_backend_tdm_info(char *buf, int n)
{
    hop_stats_t s;
    HOP_STATS_LOCK();
    s = g_hs;
    HOP_STATS_UNLOCK();
    int mt_pct, mc_pct;
    lz_airtime_split_pct(g_airtime_mode, &mt_pct, &mc_pct);
    bool both = g_net_mt && g_net_mc, slots = H.slots;
    char mode[64];
    if(both)
        snprintf(mode, sizeof mode, "SPLIT MT %d%% / MC %d%% (%s)", mt_pct, mc_pct,
                 lz_airtime_mode_label(g_airtime_mode));
    else
        snprintf(mode, sizeof mode, "%s", g_net_mt ? "Meshtastic 100%"
                                      : g_net_mc ? "MeshCore 100%" : "idle");
    int act = g_active;
    const rf_prof_t *a = &g_prof[act];
    uint32_t w[2];
    for(int i = 0; i < 2; i++)
        w[i] = slots || !g_hrf[i].sniff_us ? slot_ms_for(i) : g_hrf[i].sniff_us / 1000;
    char adv[32] = "never", heard[24] = "";
    if(g_adv_back.id) snprintf(heard, sizeof heard, ", repeated by %u", g_adv_back.n);
    uint32_t t = lz_svc_epoch();
    if(g_mc_adv.flood_ts && t >= g_mc_adv.flood_ts)
        snprintf(adv, sizeof adv, "%lu min ago", (unsigned long)(t - g_mc_adv.flood_ts) / 60);
    else if(g_mc_adv.flood_ts) snprintf(adv, sizeof adv, "%s the restart", g_adv_back.id ? "since" : "before");      /* clock not set yet */
    char agc[64] = "";
    if(g_agc.failed) snprintf(agc, sizeof agc, " (FAILED, chip errors 0x%04x: off until the restart)", g_agc.err);
    else if(!g_agc_on) snprintf(agc, sizeof agc, " (off)");
    int k = snprintf(buf, n,
        "mode: %s\n"
        "dwell: Meshtastic %lums / MeshCore %lums\n"
        "active: %s  %.3f MHz  BW %.1f  SF%d  CR4/%d\n"
        "Meshtastic: %.3f MHz BW%.0f SF%d   rx %lu  crc %lu  tx %lu\n"
        "MeshCore:   %.3f MHz BW%.1f SF%d   rx %lu  crc %lu  tx %lu\n"
        "Meshtastic preset: %s, frequency slot %d%s\n"
        "relays: queued %lu sent %lu, not needed %lu, too late %lu, better copy %lu\n"
        "our own packets repeated by others: Meshtastic %lu of %lu, MeshCore %lu of %lu\n"
        "last MeshCore advert to all: %s%s\n"
        "radio chip: %s, reset %lu times, last setup took %lu ms\n"
        "select outside the lock: refused %lu times, %lu of them while the bus was busy%s\n"
        "before sending: channel loud %lu, LoRa heard %lu of %lu checks%s, no result %lu, sent anyway (MeshCore) %lu | too old to send %lu | noise floor %.0f / %.0f dBm\n"
        "gain control resets: %lu%s, noise floor before the last one %.0f / %.0f dBm\n"
        "keys and signatures: %lu by the task (at most %lu ms, stack free %lu), %lu in the main loop\n"
        "switches: %lu",
        mode, (unsigned long)w[0], (unsigned long)w[1],
        act == PROF_MT ? "Meshtastic" : "MeshCore",
        (double)a->freq, (double)a->bw, a->sf, a->cr,
        (double)g_prof[PROF_MT].freq, (double)g_prof[PROF_MT].bw, g_prof[PROF_MT].sf,
        (unsigned long)g_rx_mt, (unsigned long)(s.crc[0] + g_crc_n[0]), (unsigned long)g_tx_n[0],
        (double)g_prof[PROF_MC].freq, (double)g_prof[PROF_MC].bw, g_prof[PROF_MC].sf,
        (unsigned long)g_rx_mc, (unsigned long)(s.crc[1] + g_crc_n[1]), (unsigned long)g_tx_n[1],
        g_mt->name, mt_radio_slot(), mt_radio().slot ? "" : " (automatic)",
        (unsigned long)g_relays.queued, (unsigned long)g_relays.sent, (unsigned long)g_relays.cancelled,
        (unsigned long)g_relays.expired, (unsigned long)g_relays.better,
        (unsigned long)g_own_n[0].back, (unsigned long)g_own_n[0].sent, (unsigned long)g_own_n[1].back, (unsigned long)g_own_n[1].sent,
        adv, heard, g_chip_lost ? "NOT ANSWERING" : "ok", (unsigned long)g_fix.n, (unsigned long)g_fix.ms,
        (unsigned long)radio_hal.refused, (unsigned long)radio_hal.refused_busy, radio.wake ? " (wake on)" : "",
        (unsigned long)s.busy, (unsigned long)s.cad_busy, (unsigned long)s.cad_n, g_cad_on ? "" : " (off)", (unsigned long)s.cad_late, (unsigned long)s.forced, (unsigned long)g_tx_expired,
        (double)g_floor[0], (double)g_floor[1],
        (unsigned long)g_agc.n, agc, (double)g_agc.before[0], (double)g_agc.before[1],
        (unsigned long)g_pk_stats.task, (unsigned long)g_pk_stats.max_ms, (unsigned long)pk_stack_free(), (unsigned long)g_pk_stats.here,
        (unsigned long)s.hops);
    if(!g_hop_on || k >= n) return k;

    double all = (millis() - g_hs_since) * 1000.0 + 1;
    k += snprintf(buf + k, n - k,
        "\nsharing: %s%s, repay %d%%\n"
        "hops: %lu, late (>10 ms) %lu, lateness avg %.1f max %.1f ms\n"
        "bus wait: avg %.2f max %.1f ms | retune: min %.2f avg %.2f max %.2f ms\n",
        slots ? "slots" : "hopping", g_hop_inline ? " (no task)" : H.planned && g_hop_fell ? " (they hear more with this preset)" : g_hop_fell ? " (fell back)" : H.look ? " (checking)" : "",
        g_hop_repay,
        (unsigned long)s.hops, (unsigned long)s.late, avg_ms(s.late_us, s.hop_n), s.late_max_us / 1000.0,
        avg_ms(s.bus_us, s.hop_n), s.bus_max_us / 1000.0,
        s.retune_min_us / 1000.0, avg_ms(s.retune_us, s.retune_n), s.retune_max_us / 1000.0);
    for(int i = 0; i < 2 && k < n; i++)
        k += snprintf(buf + k, n - k,
            "%s listen %.1f%% tx %.1f%% hold %.1f%% | window avg %.1f max %.1f ms | longest gap %lu ms\n"
            "   preambles %lu false %lu (%.1f%% of time) headers %lu bad %lu packets %lu crc %lu | lead avg %.1f max %.1f ms | stayed for a signal %lu, packets from that %lu\n",
            i ? "MC" : "MT", s.listen_us[i] * 100.0 / all, s.tx_us[i] * 100.0 / all, s.hold_us[i] * 100.0 / all,
            avg_ms(s.win_us[i], s.win_n[i]), s.win_max_us[i] / 1000.0, (unsigned long)(s.gap_max_us[i] / 1000),
            (unsigned long)s.pre[i], (unsigned long)s.falseh[i], s.false_us[i] * 100.0 / all,
            (unsigned long)s.hdr[i], (unsigned long)s.hdr_err[i], (unsigned long)s.rx[i], (unsigned long)s.crc[i],
            avg_ms(s.lead_us[i], s.lead_n[i]), s.lead_max_us[i] / 1000.0, (unsigned long)s.stays[i], (unsigned long)s.stay_hit[i]);
    for(int i = 0; i < 2 && k < n; i++) {
        const auto &kind = g_learn.kind[i];
        const uint8_t *h = g_learn.net[i].hist;
        k += snprintf(buf + k, n - k, "%s%s: window %.1f ms, room for %.2f preamble symbols%s, expected catch %.0f%%", i ? "\n" : "", i ? "MC" : "MT",
                      g_hrf[i].sniff_us / 1000.0, (double)hop_room(i), g_hop_ndet_user > 0 ? " (set by hand)" : "", (double)(slots ? g_slot_est[i] : g_hop_est[i][0]));
        if(k < n && !slots) k += snprintf(buf + k, n - k, " (whole preambles %.0f%%, short ones %.0f%%; with slots %.0f%%)", (double)g_hop_est[i][1], (double)g_hop_est[i][2], (double)g_slot_est[i]);
        if(k < n) k += snprintf(buf + k, n - k, " (%d packets measured; short preambles %u of %u, %.1f symbols; heard with %.1f symbols at least)\n  packets by symbols needed:",
                                hist_n(h), kind.cut, kind.whole + kind.cut, kind.pre / 4.0, (double)s.least[i]);
        for(int j = 0; j < NEED_BINS && k < n; j++) if(h[j]) k += snprintf(buf + k, n - k, " %.2f:%u", j / 4.0, h[j]);
    }
    if(k < n)
        k += snprintf(buf + k, n - k,
            "\nSPI %lu MHz (slowed down %lu times), repay windows %lu, reply windows %lu, chip faults %lu, failed reads %lu, lost in queue %lu, fallbacks %lu, silent checks %lu%s, stack free %lu",
            (unsigned long)(radio.clock / 1000000u), (unsigned long)radio.slowed, (unsigned long)s.repay_n, (unsigned long)s.reply_n,
            (unsigned long)s.faults, (unsigned long)s.fetch_err,
            (unsigned long)s.rxq_full, (unsigned long)s.fallbacks, (unsigned long)s.checks, H.look ? " (now)" : "",
#ifndef LZ_HOP_HOST
            (unsigned long)hop_stack_free());
#else
            0ul);
#endif
    return k;
}

#endif /* LZ_TARGET_TDECK */
