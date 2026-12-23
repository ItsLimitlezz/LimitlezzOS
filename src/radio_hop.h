/**
 * Two networks on one SX1262: fast hopping between Meshtastic and MeshCore.
 * Part of backend_sx1262.cpp (included once, by that file only).
 * Design and numbers: docs/dual-mesh-radio-design.md, "As built".
 *
 * While both networks are on, a small high-priority task owns the radio. It
 * listens on each network for a short window, stays as soon as a preamble is
 * heard, reads finished packets into a queue and starts transmits that the main
 * loop prepared. Everything else (decoding, crypto, storage, UI, choosing the
 * next frame) stays on the main loop. With one network on, the task sleeps and
 * the main loop drives the radio itself.
 *
 * The SPI bus: LovyanGFX, the SD library and the radio all take the same mutex,
 * the one inside Arduino's SPI bus object (priority inheritance included), so
 * no second lock is needed. RadioLib by itself selects the chip before it has the
 * mutex; lz_radio_hal.h prevents that. The task runs on the main loop's core with a
 * higher priority: when the loop gives the bus up, a waiting task gets it at once.
 */
#pragma once

#define HOP_NDET          8.0f     /* preamble symbols the chip needs to detect a packet, until learned (below) */
#define HOP_NDET_MIN      6.0f     /* not less, until the spread between packets and senders has been measured */
#define HOP_NDET_MAX      10.0f
#define HOP_NDET_EXTRA    0.5f     /* symbols a window is longer than that: too short is deaf */
#define HOP_LEARN_MIN     20       /* packets it takes to learn it */
#define HOP_LEARN_MAX     200      /* halve the counts here, so they follow changes */
#define HOP_LEARN_PCT     97       /* share of the packets the windows must fit */
#define HOP_FAIR_SYM      20       /* a window this many symbols long hears packets whatever they need ... */
#define HOP_FAIR_EVERY    64       /* ... so every so many windows is one, or nobody would notice those it misses */
#define HOP_FAIR_OFTEN    16       /* the same when the windows are long already: find out whether they still must be */
#define HOP_ALIVE_MS      1800000u /* a network heard this recently is worth learning from */
#define HOP_DEAF_MS       900000u  /* a network silent this long while hopping gets a check with slots */
#define HOP_DEAF_LOOK_MS  180000u  /* ... which takes this long */
#define HOP_RELOOK_MS     43200000u /* the same check anyway, twice a day */
#define HOP_RETUNE_MS     0.8f     /* until measured */
#define HOP_RETUNE_MAX_MS 2.0f
#define HOP_MARGIN_MS     1.0f
#define HOP_LATE_MS       3.0f     /* usual lateness of a hop */
#define HOP_LOUD_DB       4.0f     /* this far above the noise floor: something is on the air */
#define HOP_STAY_TRIES    64       /* if fewer than 1 in 8 of these end in a packet, it is interference ... */
#define HOP_STAY_OFF_MS   600000u  /* ... so do not bother for this long */
#define HOP_REPAY_PCT     25       /* share of exclusive time given back to the other network */
#define HOP_BURST_US      300000u  /* longest single repayment window */
#define HOP_DEBT_MIN_US   60000
#define HOP_DEBT_CAP_US   4000000
#define HOP_LATE_US       10000u   /* a hop later than this counts as late */
#define HOP_TX_QUIET_MAX  3000u    /* ms a due frame may wait for a full quiet window */
#define HOP_CHECK_US      10000000u /* how often the timing is judged */
#define HOP_CHECK_BAD     3        /* bad checks in a row before falling back to slots */
#define CHIP_FAULTS       3        /* faults in a row before the chip gets a hardware reset */
#define HOP_RETRY_MS      300000u  /* try hopping again after this long on slots */
#define HOP_MIN_CATCH     55       /* %: below this, blind slots are as good */
#define AGC_QUIET_MS      60000u   /* no packet for this long: reset the gain control, then once per this */
#define HOP_FOREVER       0xFFFFFFFFu
#define HOP_TASK_STACK    3072
#define HOP_TASK_PRIO     LZ_RADIO_PRIO      /* on core 1, like the main loop and the display's task */
#define RXQ_N             16

#define HOP_IRQ_EVENTS (RADIOLIB_SX126X_IRQ_RX_DONE | RADIOLIB_SX126X_IRQ_PREAMBLE_DETECTED | \
                        RADIOLIB_SX126X_IRQ_HEADER_VALID | RADIOLIB_SX126X_IRQ_HEADER_ERR)
#define HOP_IRQ_RX     (RADIOLIB_SX126X_IRQ_RX_DEFAULT | HOP_IRQ_EVENTS)

/* ---- airtime, per profile (datasheet 6.1.4; same result as getTimeOnAir()) ---- */
static float prof_tsym_ms(const rf_prof_t *p) { return (float)(1UL << p->sf) / p->bw; }

static uint32_t prof_airtime_us(const rf_prof_t *p, int len)
{
    float ts = prof_tsym_ms(p);
    int de = ts >= 16.0f ? 2 : 0;                       /* RadioLib's low-data-rate rule */
    int bits = 8 * len + 16 - 4 * p->sf + (p->sf >= 7 ? 8 : 0) + 20;
    if(bits < 0) bits = 0;
    int per = 4 * (p->sf - de);
    float sym = p->preamble + (p->sf >= 7 ? 4.25f : 6.25f) + 8 + (bits + per - 1) / per * p->cr;
    return (uint32_t)(sym * ts * 1000.0f + 0.5f);
}

/* ---- chip commands for each profile (lz_radio.h) ---- */
static hop_rf_t g_hrf[2];

static int hop_bw_code(float bw)
{
    switch((int)(bw / 2 + 0.01f)) {
        case 3:   return RADIOLIB_SX126X_LORA_BW_7_8;
        case 5:   return RADIOLIB_SX126X_LORA_BW_10_4;
        case 7:   return RADIOLIB_SX126X_LORA_BW_15_6;
        case 10:  return RADIOLIB_SX126X_LORA_BW_20_8;
        case 15:  return RADIOLIB_SX126X_LORA_BW_31_25;
        case 20:  return RADIOLIB_SX126X_LORA_BW_41_7;
        case 31:  return RADIOLIB_SX126X_LORA_BW_62_5;
        case 62:  return RADIOLIB_SX126X_LORA_BW_125_0;
        case 125: return RADIOLIB_SX126X_LORA_BW_250_0;
        case 250: return RADIOLIB_SX126X_LORA_BW_500_0;
        default:  return -1;
    }
}

/* May we send with this profile? The whole channel must be inside the band; there is no
 * region setting, everything is for the US. And it must be a bandwidth the chip has, or
 * the chip would keep the one before. */
#define BAND_LOW_MHZ   902.0f
#define BAND_HIGH_MHZ  928.0f
static bool prof_allowed(const rf_prof_t *p)
{
    float half = p->bw / 2000.0f;
    return hop_bw_code(p->bw) >= 0 && p->freq - half >= BAND_LOW_MHZ && p->freq + half <= BAND_HIGH_MHZ;
}

/* How many preamble symbols the chip needs before it reports a preamble is not in
 * the datasheet, and it varies with the signal. A window that is too short for a
 * packet never hears it, without any error. So it is measured, per network and in
 * quarter symbols: the time from "preamble detected" to "header valid" tells how
 * much of the preamble was used up.
 * - Not learned yet: slots as long as the network is being heard (they catch every
 *   packet type equally), else windows for HOP_NDET symbols.
 * - Learned from HOP_LEARN_MIN packets. Only slots and windows of HOP_FAIR_SYM
 *   symbols count: in a normal window, packets that need more than it allows are
 *   missing from the statistics, so those may only raise the result.
 * - A need above HOP_NDET_MAX is a sender with a shorter preamble than ours: no
 *   window helps, so it does not count. One sender that sends odd preambles can
 *   still make the windows as long as they get; the catch rate then falls to that
 *   of slots, not lower, and recovers when it stops.
 * Saved in flash. */
#define NEED_BINS 48                          /* quarter symbols, up to 12 */
typedef struct {
    struct { uint8_t sf, bw, pre, need; uint8_t hist[NEED_BINS]; } net[2];   /* need: quarter symbols, 0 = not learned */
} hop_learn_t;
static hop_learn_t   g_learn;
static uint8_t       g_hop_hist[2][NEED_BINS];  /* the same, heard in normal windows */
static uint8_t       g_look_hist[2][NEED_BINS]; /* the same, heard in the running check (hop_deaf_check) */
static uint32_t      g_need_odd[2];             /* packets with too short a preamble */
static volatile bool g_learn_new;             /* a result changed: save it */
static volatile float g_hop_ndet_user;        /* `rf ndet`: 0 = as learned */
static float         g_hop_retune_ms = HOP_RETUNE_MS;    /* measured, running average */

static int hist_n(const uint8_t *h)
{
    int n = 0;
    for(int k = 0; k < NEED_BINS; k++) n += h[k];
    return n;
}

/* symbols network i needs. Not learned yet: HOP_NDET, or more if a packet seen so
 * far or the other network needs more. */
static float hop_ndet(int i)
{
    float n = g_hop_ndet_user;
    if(!(n > 0) && g_learn.net[i].need) n = g_learn.net[i].need / 4.0f;
    if(!(n > 0)) {
        n = HOP_NDET;
        for(int k = (int)(4 * HOP_NDET) + 1; k < NEED_BINS; k++) if(g_learn.net[i].hist[k]) n = k / 4.0f;
        if(g_learn.net[1 - i].need / 4.0f > n) n = g_learn.net[1 - i].need / 4.0f;
    }
    return n < HOP_NDET_MIN ? HOP_NDET_MIN : n > HOP_NDET_MAX ? HOP_NDET_MAX : n;
}

/* forget network i, e.g. because its settings changed */
static void hop_learn_reset(int i)
{
    const rf_prof_t *p = &g_prof[i];
    memset(g_hop_hist[i], 0, NEED_BINS);
    memset(&g_learn.net[i], 0, sizeof g_learn.net[i]);
    g_need_odd[i] = 0;
    g_learn.net[i].sf = p->sf; g_learn.net[i].bw = (uint8_t)(p->bw / 2); g_learn.net[i].pre = (uint8_t)p->preamble;
}

/* count one packet; returns the need that fits HOP_LEARN_PCT % of them, 0 = too few */
static int need_count(uint8_t *h, float need)
{
    int k = (int)(need * 4.0f + 0.5f), n, sum = 0;
    h[k > NEED_BINS - 1 ? NEED_BINS - 1 : k]++;
    if((n = hist_n(h)) < HOP_LEARN_MIN) return 0;
    for(k = 0; (sum += h[k]) * 100 < n * HOP_LEARN_PCT; k++) {}
    if(n >= HOP_LEARN_MAX) for(int j = 0; j < NEED_BINS; j++) h[j] = (uint8_t)((h[j] + (esp_random() & 1)) / 2);
    return k < (int)(4 * HOP_NDET_MIN) ? (int)(4 * HOP_NDET_MIN) : k > (int)(4 * HOP_NDET_MAX) ? (int)(4 * HOP_NDET_MAX) : k;
}

/* fair = heard in a window that hears packets whatever they need */
static void hop_learn(int i, float need, bool fair)
{
    if(need > HOP_NDET_MAX + 0.5f) { g_need_odd[i]++; return; }
    int q = need_count(fair ? g_learn.net[i].hist : g_hop_hist[i], need), cur = g_learn.net[i].need;
    if(!q || q == cur) return;
    /* down only on fair evidence, enough of it, and by half a symbol or more */
    if(q < cur && (!fair || q + 2 > cur || hist_n(g_learn.net[i].hist) < 50)) return;
    if(!fair) memcpy(g_learn.net[i].hist, g_hop_hist[i], NEED_BINS);     /* the old counts are outdated */
    memset(g_hop_hist[i], 0, NEED_BINS);
    g_learn.net[i].need = (uint8_t)q;
    g_learn_new = true;
}

/* preamble left when a packet is detected and must still be locked on to: how long
 * the radio may be away from this network without missing anything */
static float hop_spare_ms(int i) { return ((float)g_prof[i].preamble - 2 * hop_ndet(i)) * prof_tsym_ms(&g_prof[i]); }
static float hop_min_ms(int i)   { return (hop_ndet(i) + HOP_NDET_EXTRA) * prof_tsym_ms(&g_prof[i]) + HOP_MARGIN_MS; }
/* symbols a packet may need and still be heard in network i's window */
static float hop_fits(int i)
{
    float w = g_hrf[i].sniff_us / 1000.0f / prof_tsym_ms(&g_prof[i]);
    return w < HOP_NDET_MAX ? w : HOP_NDET_MAX;
}

/* The largest share of network i's packets, in %, that may need more than its window
 * allows (95 % sure), given how many were measured. */
static float hop_missed(int i)
{
    const uint8_t *h = g_learn.net[i].hist;
    int n = hist_n(h), m = 0;
    for(int k = 0; k < NEED_BINS; k++) if(k / 4.0f > hop_fits(i)) m += h[k];
    float most = n ? 100.0f * (m + 3 + 2 * sqrtf((float)m)) / n : 100;
    return most > 100 ? 100 : most;
}

/* Windows. Each is at least long enough to detect a preamble that starts with it;
 * shorter hears nothing at all. If the MeshCore window fits into Meshtastic's spare
 * preamble it takes just that: Meshtastic then misses nothing, and MeshCore loses
 * little because the whole round gets shorter. Otherwise both get the same catch
 * rate (sniff_windows() in scripts/tdm_sim.py). Default profiles: 54/28 ms if 6
 * symbols are needed, 73/37 for 8. */
static void hop_windows(void)
{
    float la = hop_min_ms(PROF_MT), bmin = hop_min_ms(PROF_MC);
    float lb = hop_spare_ms(PROF_MT) - 2 * g_hop_retune_ms - HOP_LATE_MS;
    if(lb < bmin) {
        la += 2;
        lb = la + hop_spare_ms(PROF_MT) - hop_spare_ms(PROF_MC);
        if(lb < bmin) lb = bmin;
    }
    g_hrf[PROF_MT].sniff_us = (uint32_t)(la * 1000.0f);
    g_hrf[PROF_MC].sniff_us = (uint32_t)(lb * 1000.0f);
}

/* false = a profile we may not send with */
static bool hop_rf_build(void)
{
    for(int i = 0; i < 2; i++) {
        const rf_prof_t *p = &g_prof[i];
        hop_rf_t *h = &g_hrf[i];
        if(!prof_allowed(p)) return false;
        uint32_t frf = (uint32_t)((double)p->freq * (1UL << 25) / 32.0);
        for(int k = 0; k < 4; k++) h->frf[k] = (uint8_t)(frf >> (24 - 8 * k));
        float ts = prof_tsym_ms(p);
        h->mod[0] = p->sf; h->mod[1] = (uint8_t)hop_bw_code(p->bw); h->mod[2] = p->cr - 4;
        h->mod[3] = ts >= 16.0f ? RADIOLIB_SX126X_LORA_LOW_DATA_RATE_OPTIMIZE_ON : RADIOLIB_SX126X_LORA_LOW_DATA_RATE_OPTIMIZE_OFF;
        h->sync[0] = (uint8_t)((p->sync & 0xF0) | 0x04);
        h->sync[1] = (uint8_t)(((p->sync & 0x0F) << 4) | 0x04);
        h->bw500 = p->bw > 499.0f;
        h->preamble = p->preamble;
        /* preamble + 12.25 symbols + margin: 270 ms Meshtastic, 100 ms MeshCore */
        h->hdr_us = (uint32_t)((p->preamble + 17) * ts * 1000.0f);
        h->pkt_us = prof_airtime_us(p, 255) + 60000u;
        if(g_learn.net[i].sf != p->sf || g_learn.net[i].bw != (uint8_t)(p->bw / 2) || g_learn.net[i].pre != p->preamble)
            hop_learn_reset(i);
    }
    hop_windows();
    return true;
}

/* ---- counters (`rf`). Written by the radio task only. ---- */
typedef struct {
    uint32_t hops, late, late_max_us, bus_max_us, retune_n, retune_max_us, retune_min_us;
    uint64_t late_us, bus_us, retune_us;
    uint32_t hop_n;                              /* window ends that were not held */
    uint32_t pre[2], hdr[2], hdr_err[2], crc[2], rx[2], falseh[2], lead_n[2];
    uint32_t win_n[2], win_max_us[2], lead_max_us[2], gap_max_us[2];
    uint64_t win_us[2], lead_us[2], listen_us[2], tx_us[2], hold_us[2], false_us[2];
    uint32_t busy, cad_n, cad_busy, cad_late, forced;       /* checks before sending */
    uint32_t stays[2], stay_hit[2];              /* windows made longer for a loud channel; packets that gave */
    uint32_t repay_n, reply_n, faults, rxq_full, fetch_err, fallbacks, checks;
} hop_stats_t;
static hop_stats_t g_hs;

/* Gain control reset. A gain that sticks low looks just like a quiet network. Off
 * until it is proven on the device that the chip keeps its settings in warm sleep:
 * if it does not, every attempt costs a full setup. One failure and it stays off
 * until the restart. */
static volatile bool g_agc_on;                      /* `rf agc` */
static struct { uint32_t n, ms; int step; float before[2]; volatile bool now, failed; uint16_t err; } g_agc;
/* the nap is over; false = the chip did not come through it, set it up again */
static bool agc_done(void)
{
    g_agc.now = false;
    g_agc.ms = millis();
    if(!radio.napGood()) {
        g_agc.err = radio.napErr;
        g_agc_on = false;
        g_agc.failed = true;
        g_chip_lost = true;
        return false;
    }
    g_agc.n++;
    for(int i = 0; i < 2; i++) { if(g_floor[i] < 0) g_agc.before[i] = g_floor[i]; g_floor[i] = 0; }   /* measure it again */
    return true;
}

/* Test (`rf peek`): can bytes of a packet be read while the rest is still coming in?
 * Compares the chip's buffer at the header and 15 symbols later with the packet. */
#define PEEK_N 8
static struct {
    volatile int left;                              /* packets still to test */
    uint8_t *at_hdr, *later;                        /* 256 bytes each */
    uint32_t due; bool wait, have;
    volatile int n; struct { uint8_t prof, len, hdr, later; } res[PEEK_N];
} g_peek;

/* ---- packets on their way to the main loop (task writes head, loop writes tail) ---- */
typedef struct { uint8_t prof; uint16_t len; int16_t rssi; float snr; uint8_t data[256]; } rxq_t;
static rxq_t   *g_rxq;
static uint32_t g_rxq_head, g_rxq_tail;

/* ---- the next frame to send per network: the loop offers it (READY), the task
 * takes it (BUSY) and reports back (DONE). A READY frame may be taken back. ---- */
enum { HAND_EMPTY, HAND_READY, HAND_BUSY, HAND_DONE };
typedef struct { uint8_t state; int idx, st; uint32_t done_ms; } hand_t;
static hand_t g_hand[2];
static uint8_t hand_state(const hand_t *h) { return __atomic_load_n(&h->state, __ATOMIC_ACQUIRE); }
static void    hand_set(hand_t *h, uint8_t s) { __atomic_store_n(&h->state, s, __ATOMIC_RELEASE); }
static bool    hand_swap(hand_t *h, uint8_t from, uint8_t to)
{
    return __atomic_compare_exchange_n(&h->state, &from, to, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

/* ---- control ---- */
static volatile bool g_hop_on;             /* the hopper owns the radio (set/cleared by the loop) */
static volatile bool g_hop_stop, g_hop_parked = true;
static volatile bool g_hop_slots;          /* user's choice: slots instead of hopping */
static volatile bool g_hop_fell;           /* fell back to slots by itself */
static volatile int  g_hop_repay = HOP_REPAY_PCT;
static volatile int  g_hop_est[2] = { -1, -1 };   /* expected catch rate from the measured timing, %, of the packets the window fits */
static bool          g_hop_inline;         /* no task: the main loop runs the steps (slots only) */
static volatile uint32_t g_dio_us;         /* last rise of DIO1 */

/* read by the display and SD code: true = give the bus up in small steps */
extern "C" { volatile bool lz_radio_shares_bus; }

enum { HS_OFF, HS_START, HS_LISTEN, HS_PRE, HS_PKT, HS_TX,
       HS_CAD, HS_WARM,                         /* before a transmit: channel check, crystal starting */
       HS_NAP };                                /* gain control reset */
enum { HW_NORMAL, HW_REPAY, HW_REPLY };
static struct {
    uint8_t  st, prof, next, kind;
    bool     owe_probe;                    /* an exclusive episode ended: look at the other network first */
    bool     slots;
    uint32_t t0, due, quiet;               /* listening since; window end; nothing heard since */
    uint32_t len, excl;
    uint32_t hold_t0, limit;
    int64_t  debt;                         /* us x other side's share%; > 0: Meshtastic owes MeshCore */
    int      reply_prof;                   /* -1 = none */
    uint32_t reply_from, reply_to;
    uint32_t tx_t0, tx_deadline;
    bool     tx_lost;                      /* not sent: the chip had lost its settings, or hangs */
    uint32_t end[2];                       /* last time each network was heard */
    uint32_t check_t0, fell_ms;            /* timing judgement */
    uint32_t c_win[2], c_n[2], c_false[2], c_retune, c_rn, c_faults;
    uint8_t  bad_rx, bad_tx;               /* faults in a row */
    uint8_t  bad;
    float    ndet[2];                      /* the windows were built for these */
    bool     look;                         /* checking a silent network with slots */
    uint32_t look_ms, heard_ms[2];         /* the check began, or the last one ended */
    uint8_t  vain[2];                      /* checks in a row that heard nothing */
    uint8_t  hop_heard[2];                 /* packets heard while hopping, up to 20 */
    bool     stay, deaf_to[2];             /* window made longer; loud, but not with packets */
    uint8_t  stay_n[2], stay_ok[2];
    uint32_t stay_off[2];                  /* no stays since then (0 = allowed) */
    uint8_t  look_n[2], look_over[2];      /* packets measured in the check; those hopping misses */
    uint8_t  round[2];                     /* counts the windows, for the long ones */
} H;

static bool us_reached(uint32_t now, uint32_t t) { return (int32_t)(now - t) >= 0; }

/* book `us` spent on one network while deaf to the other */
static void hop_charge(int prof, uint32_t us, int pct)
{
    if(H.slots) return;
    int mt, mc;
    lz_airtime_split_pct(g_airtime_mode, &mt, &mc);
    int64_t d = (int64_t)us * pct / 100 * (prof == PROF_MT ? mc : mt);
    H.debt += prof == PROF_MT ? d : -d;
    int64_t cap = (int64_t)HOP_DEBT_CAP_US * (H.debt > 0 ? mt : mc);
    if(H.debt > cap) H.debt = cap;
    if(H.debt < -cap) H.debt = -cap;
}

static uint32_t hop_window_us(int prof)
{
    return H.slots ? slot_ms_for(prof) * 1000u : g_hrf[prof].sniff_us;
}

/* the time on H.prof ends now */
static void hop_leave(uint32_t now)
{
    uint32_t dur = now - H.t0;
    int p = H.prof;
    g_hs.listen_us[p] += dur;
    H.end[p] = now;
    if(H.kind == HW_REPAY)      hop_charge(p, dur, 100);
    else if(H.kind == HW_REPLY) hop_charge(p, dur, g_hop_repay);
    else {
        hop_charge(p, H.excl, g_hop_repay);
        if(!H.excl) {
            g_hs.win_n[p]++;
            g_hs.win_us[p] += dur;
            if(dur > g_hs.win_max_us[p]) g_hs.win_max_us[p] = dur;
            H.c_win[p] += dur; H.c_n[p]++;
        }
    }
}

/* is the measured timing still better than blind slots? */
static void hop_judge(uint32_t now)
{
    if(g_hop_fell && millis() - H.fell_ms > HOP_RETRY_MS) g_hop_fell = false;
    if(!us_reached(now, H.check_t0 + HOP_CHECK_US)) return;
    if(!radio.isLora()) {                                    /* a reset right between two commands? */
        if(!radio.goSlow(false) || !radio.isLora()) { g_chip_lost = true; return; }
        radio.slowed++;                                      /* no, a bad read */
    }
    if(!radio.tuned(g_hrf[H.prof])) radio.goSlow();          /* the next hop writes it again */
    bool bad = H.c_faults >= 3;
    if(!H.slots && H.c_n[0] && H.c_n[1] && H.c_rn) {
        float w[2] = { H.c_win[0] / 1000.0f / H.c_n[0], H.c_win[1] / 1000.0f / H.c_n[1] };
        float cycle = w[0] + w[1] + 2.0f * H.c_retune / 1000.0f / H.c_rn;
        /* false preambles keep us on a network for longer. They cost slots even more,
         * so they count in what `rf` shows but not in the choice between the two. */
        float f[2] = { H.c_false[0] / 1000.0f / H.c_n[0], H.c_false[1] / 1000.0f / H.c_n[1] };
        float est = 100;
        for(int i = 0; i < 2; i++) {
            float e = 100.0f * (w[i] + hop_spare_ms(i)) / cycle;
            if(e < est) est = e;
            e = 100.0f * (w[i] + hop_spare_ms(i) + f[i]) / (cycle + f[0] + f[1]);
            g_hop_est[i] = e < 0 ? 0 : e > 100 ? 100 : (int)e;
        }
        hop_windows();                                /* the retune time may have changed */
        bad = bad || est < HOP_MIN_CATCH;
    }
    H.bad = bad && !H.slots ? H.bad + 1 : 0;
    if(H.bad >= HOP_CHECK_BAD) {
        H.bad = 0;
        H.fell_ms = millis();
        g_hop_fell = true;
        g_hs.fallbacks++;
    }
    H.check_t0 = now;
    H.c_win[0] = H.c_win[1] = H.c_n[0] = H.c_n[1] = H.c_false[0] = H.c_false[1] = H.c_retune = H.c_rn = H.c_faults = 0;
}

/* still finding out what a network that is being heard needs? */
static bool hop_learning(uint32_t ms)
{
    if(g_hop_ndet_user > 0) return false;
    for(int i = 0; i < 2; i++)
        if(!g_learn.net[i].need && ms - H.heard_ms[i] < HOP_ALIVE_MS) return true;
    return false;
}

/* A network that is silent while hopping may be quiet, or its packets may need more
 * symbols than they used to: then hopping would never hear it. Listen in slots for
 * a while. If more of what is heard there would have been missed than we accept,
 * learn it again, starting from what was heard there. */
static void hop_deaf_check(void)
{
    uint32_t ms = millis();
    if(!H.look) {
        if(H.slots) { H.look_ms = ms; return; }
        /* every packet heard while hopping makes "just quiet" more likely */
        bool deaf = ms - H.look_ms >= HOP_RELOOK_MS;
        for(int i = 0; i < 2; i++)
            if(ms - H.look_ms >= (HOP_DEAF_MS << H.vain[i]) && ms - H.heard_ms[i] >= (HOP_DEAF_MS << H.vain[i]) * (1 + H.hop_heard[i])) deaf = true;
        if(!deaf) return;
        H.look = true; H.look_ms = ms;
        memset(H.look_n, 0, sizeof H.look_n);
        memset(H.look_over, 0, sizeof H.look_over);
        memset(g_look_hist, 0, sizeof g_look_hist);
        g_hs.checks++;
        return;
    }
    if(ms - H.look_ms < HOP_DEAF_LOOK_MS) return;
    for(int i = 0; i < 2; i++) {
        if(H.look_n[i]) H.vain[i] = 0;
        else if(H.vain[i] < 4) H.vain[i]++;                  /* nothing there either: look less often */
        int over = H.look_over[i], n = H.look_n[i];
        if(!(g_hop_ndet_user > 0) && (over * 2 > n || (over >= 3 && over * 100 > n * (100 - HOP_LEARN_PCT)))) {
            hop_learn_reset(i);
            memcpy(g_learn.net[i].hist, g_look_hist[i], NEED_BINS);
            g_learn_new = true;
        }
    }
    H.look = false;
    H.look_ms = ms;
}

/* choose where to listen next and go there. force = the receiver must be restarted,
 * else the caller has grabbed the bus. false = the chip was not listening any more. */
static bool hop_next(bool force)
{
    uint32_t now = micros();
    if(H.ndet[0] != hop_ndet(0) || H.ndet[1] != hop_ndet(1)) {
        H.ndet[0] = hop_ndet(0); H.ndet[1] = hop_ndet(1);
        H.hop_heard[0] = H.hop_heard[1] = 0;
        hop_windows();
    }
    bool slots = g_hop_slots || g_hop_fell || g_hop_inline || H.look || hop_learning(millis());
    if(slots != H.slots) { H.slots = slots; H.debt = 0; }

    int p, kind = HW_NORMAL;
    uint32_t len;
    uint32_t to_reply = HOP_FOREVER;
    if(H.reply_prof >= 0) {
        if(us_reached(now, H.reply_to)) H.reply_prof = -1;
        else if(!us_reached(now, H.reply_from)) to_reply = H.reply_from - now;
    }
    int mt, mc;
    lz_airtime_split_pct(g_airtime_mode, &mt, &mc);
    int creditor = H.debt > 0 ? PROF_MC : PROF_MT;
    int64_t owed = (H.debt > 0 ? H.debt : -H.debt) / (H.debt > 0 ? mt : mc);
    /* due soon, and no time for a useful window on the other network before that */
    if(to_reply != HOP_FOREVER && to_reply < g_hrf[1 - H.reply_prof].sniff_us) to_reply = HOP_FOREVER;
    if(H.reply_prof >= 0 && to_reply == HOP_FOREVER) {          /* an answer is due now */
        p = H.reply_prof; kind = HW_REPLY; len = H.reply_to - now;
        H.reply_prof = -1;
        H.next = 1 - p; H.owe_probe = true;
        g_hs.reply_n++;
    } else if(!H.slots && !H.owe_probe && owed > HOP_DEBT_MIN_US) {
        p = creditor; kind = HW_REPAY;
        len = owed > HOP_BURST_US ? HOP_BURST_US : (uint32_t)owed;
        if(len > to_reply) len = to_reply;
        H.next = 1 - p; H.owe_probe = true;
        g_hs.repay_n++;
    } else {
        p = H.next; len = hop_window_us(p);
        int every = hop_ndet(p) > 7.0f ? HOP_FAIR_OFTEN : HOP_FAIR_EVERY;
        if(++H.round[p] % every == (p ? every / 2 : 0)) {
            uint32_t fair = (uint32_t)(HOP_FAIR_SYM * 1000 * prof_tsym_ms(&g_prof[p]));
            if(len < fair) len = fair;
        }
        if(len > to_reply) len = to_reply;
        H.next = 1 - p; H.owe_probe = false;
    }

    bool ok = true;
    if(!force && p == H.prof) { radio.release(); ok = radio.receiving(); }
    else {
        ok = radio.fastRx(g_hrf[p], force ? HOP_IRQ_RX : 0, !force) || force;
        now = micros();
        uint32_t us = now - radio.got_us;
        g_hs.retune_us += us; g_hs.retune_n++;
        if(us > g_hs.retune_max_us) g_hs.retune_max_us = us;
        if(!g_hs.retune_min_us || us < g_hs.retune_min_us) g_hs.retune_min_us = us;
        H.c_retune += us; H.c_rn++;
        float ms = us / 1000.0f;                       /* one held up by the bus counts little */
        if(ms > HOP_RETUNE_MAX_MS) ms = HOP_RETUNE_MAX_MS;
        g_hop_retune_ms += (ms - g_hop_retune_ms) / 64.0f;
        if(p != H.prof) g_hs.hops++;
        H.quiet = now;
        uint32_t gap = now - H.end[p];
        if(gap > g_hs.gap_max_us[p]) g_hs.gap_max_us[p] = gap;
    }
    H.prof = p; H.kind = kind; H.t0 = now; H.len = len; H.excl = 0;
    H.due = now + len;
    H.st = HS_LISTEN;
    H.stay = false;
    g_active = p;
    return ok;
}

/* The window is over, but is something on the air? A preamble shows in the signal
 * strength before the chip has collected enough symbols to report it. Then stay for
 * one more detection time. If nothing comes of it, take that signal for noise until
 * the channel is quiet again. */
static bool hop_stay(float dbm)
{
    int p = H.prof;
    bool stayed = H.stay, loud = g_floor[p] < 0 && dbm >= g_floor[p] + HOP_LOUD_DB;
    H.stay = false;
    floor_add(p, dbm);
    if(!loud) H.deaf_to[p] = false;
    else if(stayed) H.deaf_to[p] = true;
    if(H.stay_n[p] >= HOP_STAY_TRIES) {
        if(H.stay_ok[p] < HOP_STAY_TRIES / 8) H.stay_off[p] = (millis() - 1) | 1u;
        H.stay_n[p] = H.stay_ok[p] = 0;
    }
    if(H.stay_off[p] && millis() - H.stay_off[p] > HOP_STAY_OFF_MS) H.stay_off[p] = 0;
    if(stayed || !loud || H.deaf_to[p] || H.stay_off[p] || H.slots || H.excl || H.kind != HW_NORMAL || g_hop_stop) return false;
    H.stay = true;
    H.stay_n[p]++;
    g_hs.stays[p]++;
    H.due = micros() + (uint32_t)(hop_ndet(p) * prof_tsym_ms(&g_prof[p]) * 1000.0f);
    return true;
}

/* one of the networks has been silent for a while, and nothing is going on */
static bool hop_agc_due(void)
{
    uint32_t ms = millis();
    if(!(g_agc.now || (g_agc_on && ms - g_agc.ms >= AGC_QUIET_MS)) || H.kind != HW_NORMAL || H.reply_prof >= 0 || g_hop_stop) return false;
    if(hand_state(&g_hand[0]) != HAND_EMPTY || hand_state(&g_hand[1]) != HAND_EMPTY) return false;
    return g_agc.now || ms - H.heard_ms[0] >= AGC_QUIET_MS || ms - H.heard_ms[1] >= AGC_QUIET_MS;
}

/* The chip stopped listening by itself, or a transmit never ended: set it up again.
 * If it forgot its settings, hangs, or this happens several times in a row, only a
 * reset helps. */
static void hop_fault(uint8_t *row)
{
    g_hs.faults++; H.c_faults++;
    radio.goSlow(false);
    if(++*row >= CHIP_FAULTS || !radio.isLora()) { g_chip_lost = true; return; }
    radio.enterHop();
}

/* a preamble / packet episode ended */
static void hop_hold_end(uint32_t now)
{
    if(H.st == HS_PRE || H.st == HS_PKT) {
        uint32_t d = now - H.hold_t0;
        H.excl += d ? d : 1;
        g_hs.hold_us[H.prof] += d;
        if(us_reached(now, H.due)) H.due = now;
    }
    H.st = HS_LISTEN;
    H.quiet = now;
}

static void hop_read(uint16_t irq)
{
    int p = H.prof;
    uint32_t head = g_rxq_head;
    bool bad = irq & RADIOLIB_SX126X_IRQ_CRC_ERR;     /* a header error would be from another packet */
    if(bad) g_hs.crc[p]++;
    else if(head - __atomic_load_n(&g_rxq_tail, __ATOMIC_ACQUIRE) >= RXQ_N) g_hs.rxq_full++;
    else {
        rxq_t *q = &g_rxq[head % RXQ_N];
        q->prof = (uint8_t)p;
        int len = radio.fetch(q->data, sizeof q->data - 1, &q->snr, &q->rssi);
        if(len > 0) {
            if(g_peek.have && g_peek.n < PEEK_N) {
                int a = 0, b = 0;
                while(a < len && g_peek.at_hdr[(radio.fetchAt + a) & 255] == q->data[a]) a++;
                while(b < len && g_peek.later[(radio.fetchAt + b) & 255] == q->data[b]) b++;
                g_peek.res[g_peek.n] = { (uint8_t)p, (uint8_t)len, (uint8_t)a, (uint8_t)b };
                g_peek.n = g_peek.n + 1; g_peek.left = g_peek.left - 1;
            }
            q->len = (uint16_t)len;
            g_hs.rx[p]++;
            H.heard_ms[p] = millis();
            __atomic_store_n(&g_rxq_head, head + 1, __ATOMIC_RELEASE);
        } else g_hs.fetch_err++;
    }
    g_peek.have = g_peek.wait = false;
    radio.irqClear(irq);                            /* only what we saw: the next packet may be on its way */
}

/* the chip reported something while listening */
static void hop_irq(uint16_t irq)
{
    uint32_t now = micros();
    int p = H.prof;
    const hop_rf_t *f = &g_hrf[p];
    uint32_t seen = g_dio_us;                       /* when it happened, if we were kept waiting */
    if(now - seen > 2 * f->hdr_us) seen = now;
    if(irq & RADIOLIB_SX126X_IRQ_RX_DONE) {
        /* we were late: with the header of this packet seen before, these belong to the next */
        uint16_t more = H.st == HS_PKT ? irq & (RADIOLIB_SX126X_IRQ_PREAMBLE_DETECTED | RADIOLIB_SX126X_IRQ_HEADER_VALID) : 0;
        if(H.st == HS_LISTEN) { H.st = HS_PKT; H.hold_t0 = seen; }
        hop_read(irq);
        hop_hold_end(micros());
        if(H.kind == HW_REPLY) H.due = H.quiet;     /* that was what we waited for */
        if(more) {
            H.hold_t0 = H.quiet;
            H.st = more & RADIOLIB_SX126X_IRQ_HEADER_VALID ? HS_PKT : HS_PRE;
            H.limit = H.quiet + (H.st == HS_PKT ? f->pkt_us : f->hdr_us);
            if(H.st == HS_PKT) g_hs.hdr[p]++; else g_hs.pre[p]++;
        }
    } else if(irq & RADIOLIB_SX126X_IRQ_HEADER_ERR) {
        g_hs.hdr_err[p]++;
        radio.irqClear(irq);
        hop_hold_end(now);
    } else if(irq & RADIOLIB_SX126X_IRQ_HEADER_VALID) {
        radio.irqClear(RADIOLIB_SX126X_IRQ_HEADER_VALID | (irq & RADIOLIB_SX126X_IRQ_PREAMBLE_DETECTED));
        if(H.st == HS_PKT) return;
        g_hs.hdr[p]++;
        H.heard_ms[p] = millis();
        if(H.stay) {
            g_hs.stay_hit[p]++;
            H.stay_ok[p]++;
            H.stay = false;
        }
        if(!H.slots && H.hop_heard[p] < 20) H.hop_heard[p]++;
        if(H.st == HS_PRE) {                        /* preamble seen -> header: shows how fast detection is */
            uint32_t lead = seen - H.hold_t0;
            g_hs.lead_us[p] += lead; g_hs.lead_n[p]++;
            if(lead > g_hs.lead_max_us[p]) g_hs.lead_max_us[p] = lead;
            /* Only packets whose whole preamble was heard tell how much of it the
             * chip needs. Under 2.5 symbols: noise set the detector off first. */
            float ts = prof_tsym_ms(&g_prof[p]), whole = g_prof[p].preamble + 12.25f;
            float need = whole - lead / 1000.0f / ts;
            if(need > 2.5f && us_reached(seen, H.quiet + (uint32_t)(whole * ts * 1000.0f))) {
                hop_learn(p, need, H.slots || H.len >= (uint32_t)(HOP_FAIR_SYM * 999 * ts));
                if(H.look && H.look_n[p] < 255 && need <= HOP_NDET_MAX + 0.5f) {
                    H.look_n[p]++;
                    g_look_hist[p][(int)(need * 4.0f + 0.5f)]++;
                    if(need > hop_fits(p)) H.look_over[p]++;
                }
            }
        } else H.hold_t0 = seen;
        H.st = HS_PKT;
        H.limit = now + f->pkt_us;
        g_peek.have = false;
        g_peek.wait = g_peek.left > 0;
        if(g_peek.wait) {
            radio.peekBuffer(g_peek.at_hdr);
            g_peek.due = micros() + (uint32_t)(15000.0f * prof_tsym_ms(&g_prof[p]));
        }
    } else if(irq & RADIOLIB_SX126X_IRQ_PREAMBLE_DETECTED) {
        radio.irqClear(RADIOLIB_SX126X_IRQ_PREAMBLE_DETECTED);
        if(H.st == HS_LISTEN) {
            g_hs.pre[p]++;
            H.st = HS_PRE;
            H.hold_t0 = seen;
            H.limit = seen + f->hdr_us;
        } else if(H.st == HS_PRE) {                 /* the first one was noise: give this one its time, once */
            H.limit = now + f->hdr_us;
            uint32_t most = H.hold_t0 + 2 * f->hdr_us;
            if(us_reached(H.limit, most)) H.limit = most;
        }
    } else radio.irqClear(irq);
}

static void hop_tx_begin(void)
{
    const txq_t *e = &g_txq[g_hand[H.prof].idx];
    uint32_t now = micros();
    H.tx_t0 = now;
    H.tx_deadline = now + e->toa_us + e->toa_us / 2 + 250000u;
    bool sent = radio.fastTx(g_hrf[H.prof], e->frame, e->len);
    H.tx_lost = !sent && !radio.isLora();
    if(!sent) H.tx_deadline = now;                  /* over at once, see hop_step() */
    H.st = HS_TX;
}

/* a frame for this network is due and nothing has been heard for a full window:
 * send it. Returns true when the state changed. */
static bool hop_try_tx(uint32_t now)
{
    hand_t *h = &g_hand[H.prof];
    if(hand_state(h) != HAND_READY) return false;
    if(!hand_swap(h, HAND_READY, HAND_BUSY)) return false;      /* taken back meanwhile */
    txq_t *e = &g_txq[h->idx];
    uint32_t ms = millis();
    bool quiet = us_reached(now, H.quiet + g_hrf[H.prof].sniff_us) || ms - e->not_before > HOP_TX_QUIET_MAX;
    if(!time_reached(ms, e->not_before) || !quiet || g_hop_stop) { hand_set(h, HAND_READY); return false; }
    uint16_t irq = radio.irqs();
    if(irq & HOP_IRQ_EVENTS) { hand_set(h, HAND_READY); hop_irq(irq); return true; }
    bool force = false;
    if(chan_loud(H.prof, radio.rssiNow())) {
        g_hs.busy++;
        force = tx_busy(e, ms);
        if(!force) { hand_set(h, HAND_READY); return false; }
        g_hs.forced++;
    }
    now = micros();
    hop_leave(now);
    if(force || !g_cad_on) { hop_tx_begin(); return true; }
    /* We may have come here in the middle of a packet too weak to show in the signal
     * strength: look for LoRa symbols as well. */
    g_hs.cad_n++;
    radio.cadStart(g_hrf[H.prof]);
    H.st = HS_CAD;
    H.limit = now + (uint32_t)(4000.0f * prof_tsym_ms(&g_prof[H.prof])) + 10000u;
    return true;
}

/* the channel check has a result, or never came to one */
static void hop_cad_end(uint16_t irq)
{
    hand_t *h = &g_hand[H.prof];
    if(!cad_clear(&g_txq[h->idx], irq, millis())) hand_set(h, HAND_READY);
    radio.warmUp();
    H.st = HS_WARM;
    H.limit = micros() + LZ_WARM_US;
}

static void hop_tx_end(bool ok, uint32_t now)
{
    int p = H.prof;
    hand_t *h = &g_hand[p];
    const txq_t *e = &g_txq[h->idx];
    uint32_t us = now - H.tx_t0;
    g_hs.tx_us[p] += us;
    H.end[p] = now;
    hop_charge(p, us, g_hop_repay);
    H.next = 1 - p;
    H.owe_probe = true;
    if(ok && e->dwell_ms) {                        /* an answer should follow */
        H.reply_prof = p;
        H.reply_from = now + e->dwell_from * 1000u;
        H.reply_to = now + e->dwell_ms * 1000u;
    }
    h->st = ok ? RADIOLIB_ERR_NONE : H.tx_lost ? TX_LOST : RADIOLIB_ERR_TX_TIMEOUT;
    h->done_ms = millis();
    hand_set(h, HAND_DONE);
    if(ok) H.bad_tx = 0; else hop_fault(&H.bad_tx);
}

/* how long to sleep if nothing happens, in ms */
static uint32_t hop_sleep(void)
{
    if(H.st == HS_OFF) return HOP_FOREVER;
    if(digitalRead(PIN_LORA_DIO1) == HIGH) return 1;       /* it rose again: no new edge will come */
    uint32_t now = micros();
    uint32_t until = H.st == HS_TX ? H.tx_deadline : H.st == HS_LISTEN ? H.due : H.limit;
    const hand_t *h = &g_hand[H.prof];
    if(H.st == HS_LISTEN && hand_state(h) == HAND_READY) {
        int32_t wait = (int32_t)(g_txq[h->idx].not_before - millis());
        uint32_t t = now + (wait > 0 ? (uint32_t)wait * 1000u : 0);
        uint32_t q = H.quiet + g_hrf[H.prof].sniff_us;
        if(!us_reached(t, q)) t = q;
        if(!us_reached(t, until)) until = t;
    }
    if(H.st == HS_PKT && g_peek.wait && us_reached(until, g_peek.due)) until = g_peek.due;
    int32_t left = (int32_t)(until - now);
    return left <= 0 ? 1 : (uint32_t)left / 1000u + 1;
}

/* one step: handle whatever happened, then return how long to sleep. Runs in the
 * radio task (or in the main loop when there is no task). */
static uint32_t hop_step(void)
{
    if(H.st == HS_TX) {
        bool late = radio.dead || us_reached(micros(), H.tx_deadline);
        if(!late && digitalRead(PIN_LORA_DIO1) == LOW) return hop_sleep();
        bool ok = radio.irqs() & RADIOLIB_SX126X_IRQ_TX_DONE;
        if(!ok && !late) return 1;
        hop_tx_end(ok, micros());
        if(!g_hop_stop && !g_chip_lost) hop_next(true);
        else H.st = HS_START;                               /* nothing to account for when parking */
    }
    if(H.st == HS_CAD && !radio.dead) {
        bool late = us_reached(micros(), H.limit);
        if(!late && digitalRead(PIN_LORA_DIO1) == LOW) return hop_sleep();
        uint16_t irq = radio.irqs();
        if(!(irq & RADIOLIB_SX126X_IRQ_CAD_DONE) && !late) return 1;
        hop_cad_end(irq);
        return hop_sleep();
    }
    if(H.st == HS_WARM && !radio.dead) {
        if(!us_reached(micros(), H.limit)) return hop_sleep();
        if(hand_state(&g_hand[H.prof]) == HAND_BUSY) hop_tx_begin();
        else { H.next = H.prof; hop_next(true); }           /* busy: perhaps the packet has only just begun */
        return hop_sleep();
    }
    if(H.st == HS_NAP && !radio.dead) {
        if(!us_reached(micros(), H.limit)) return hop_sleep();
        uint32_t w = radio.nap(g_agc.step++);
        if(w) { H.limit = micros() + w; return hop_sleep(); }
        if(agc_done()) { radio.enterHop(); hop_next(true); return hop_sleep(); }
    }
    if(g_hop_stop || g_chip_lost || radio.dead) {
        if(radio.dead) g_chip_lost = true;
        if(H.st >= HS_LISTEN && H.st <= HS_PKT) hop_leave(micros());     /* a frame not sent yet stays in the queue */
        H.st = HS_OFF;
        g_hop_parked = true;
        return HOP_FOREVER;
    }
    if(H.st == HS_OFF) return HOP_FOREVER;
    if(H.st == HS_START) { radio.enterHop(); radio.pickClock(); hop_next(true); return hop_sleep(); }

    if(digitalRead(PIN_LORA_DIO1) == HIGH) hop_irq(radio.irqs());
    uint32_t now = micros();

    if(H.st == HS_PKT && g_peek.wait && us_reached(now, g_peek.due)) {
        radio.peekBuffer(g_peek.later);
        g_peek.wait = false;
        g_peek.have = true;
    }
    if((H.st == HS_PRE || H.st == HS_PKT) && us_reached(now, H.limit)) {
        uint16_t irq = radio.irqs();                        /* the bus may have kept us waiting */
        if(irq & HOP_IRQ_EVENTS) hop_irq(irq);
        now = micros();
        if((H.st == HS_PRE || H.st == HS_PKT) && us_reached(now, H.limit)) {
            g_hs.falseh[H.prof]++;
            g_hs.false_us[H.prof] += now - H.hold_t0;
            H.c_false[H.prof] += now - H.hold_t0;
            hop_hold_end(now);
        }
    }
    if(H.st == HS_LISTEN) {
        if(hop_try_tx(now)) return hop_sleep();
        now = micros();
    }
    if(H.st == HS_LISTEN && us_reached(now, H.due)) {
        hop_judge(now);
        hop_deaf_check();
        if(g_chip_lost) return 1;
        /* waiting for the bus is what makes us late, and the receiver keeps going
         * meanwhile. Look at its interrupt line again before leaving. */
        now = micros();
        bool free = radio.grab();
        uint32_t got = micros(), bus = got - now, late = got - H.due;
        g_hs.bus_us += bus;
        if(bus > g_hs.bus_max_us) g_hs.bus_max_us = bus;
        g_hs.hop_n++;
        g_hs.late_us += late;
        if(late > g_hs.late_max_us) g_hs.late_max_us = late;
        if(late > HOP_LATE_US) g_hs.late++;
        if(!free) {
            hop_irq(radio.irqs());
            if(H.st != HS_LISTEN || !us_reached(micros(), H.due) || radio.dead) return hop_sleep();
            if(!radio.grab()) return 1;
        }
        if(hop_stay(radio.rssiHeld())) { radio.release(); return hop_sleep(); }
        hop_leave(micros());
        if(hop_agc_due()) {
            radio.release();
            g_agc.step = 0;
            H.st = HS_NAP;
            H.limit = micros();
            return 1;
        }
        if(hop_next(false)) H.bad_rx = 0;
        else {
            hop_fault(&H.bad_rx);
            if(g_chip_lost) return 1;
            hop_next(true);
        }
    }
    return hop_sleep();
}

#ifndef LZ_HOP_HOST
static TaskHandle_t g_hop_task;
static void hop_task(void *)
{
    for(;;) {
        uint32_t ms = hop_step();
        ulTaskNotifyTake(pdTRUE, ms == HOP_FOREVER ? portMAX_DELAY : pdMS_TO_TICKS(ms));
    }
}
static void hop_wake(void) { if(g_hop_task) xTaskNotifyGive(g_hop_task); }
static bool hop_task_create(void)
{
    if(!g_hop_task) xTaskCreatePinnedToCore(hop_task, "lz_radio", HOP_TASK_STACK, NULL, HOP_TASK_PRIO, &g_hop_task, 1);
    return g_hop_task != NULL;
}
static uint32_t hop_stack_free(void) { return g_hop_task ? uxTaskGetStackHighWaterMark(g_hop_task) : 0; }
/* the task runs on this core, so it cannot touch the counters in between */
static portMUX_TYPE g_hs_mux = portMUX_INITIALIZER_UNLOCKED;
#define HOP_STATS_LOCK()   portENTER_CRITICAL(&g_hs_mux)
#define HOP_STATS_UNLOCK() portEXIT_CRITICAL(&g_hs_mux)
#else                                       /* host tests: the harness plays the task */
static bool hop_task_create(void);
static void hop_wake(void);
#define HOP_STATS_LOCK()
#define HOP_STATS_UNLOCK()
#endif

/* ---- main-loop side ---- */

/* hand the radio to the hopper. false = not possible, stay on one network */
static bool hop_start(void)
{
    if(!hop_rf_build()) {
        lz_dbg_log(LZ_DBG_ERR, NULL, "radio: MeshCore on %.3f MHz, %.1f kHz not possible, Meshtastic only",
                   (double)g_prof[PROF_MC].freq, (double)g_prof[PROF_MC].bw);
        return false;
    }
    if(!g_rxq) g_rxq = (rxq_t *)heap_caps_calloc(RXQ_N, sizeof(rxq_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if(!g_rxq) g_rxq = (rxq_t *)calloc(RXQ_N, sizeof(rxq_t));
    if(!g_rxq) return false;
    g_hop_inline = !hop_task_create();
    int next = H.next;
    memset(&H, 0, sizeof H);
    H.next = (uint8_t)next;
    H.reply_prof = -1;
    H.look_ms = H.heard_ms[0] = H.heard_ms[1] = millis();
    H.end[0] = H.end[1] = H.check_t0 = micros();
    H.st = HS_START;
    g_hand[0].state = g_hand[1].state = HAND_EMPTY;
    g_hop_fell = false;
    g_hop_est[0] = g_hop_est[1] = -1;
    g_hop_parked = g_hop_stop = false;
    lz_radio_shares_bus = !g_hop_inline;
    __atomic_store_n(&g_hop_on, true, __ATOMIC_RELEASE);
    hop_wake();
    return true;
}

/* ask for the radio back. true once the hopper has let go (a frame on the air
 * finishes first): call again on the next loop pass until then. */
static bool hop_stop(void)
{
    if(!g_hop_on) return true;
    g_hop_stop = true;
    if(g_hop_inline) hop_step(); else hop_wake();
    if(!__atomic_load_n(&g_hop_parked, __ATOMIC_ACQUIRE)) return false;
    g_hop_on = false;
    lz_radio_shares_bus = false;
    if(!g_chip_lost) radio.leaveHop();
    return true;
}
