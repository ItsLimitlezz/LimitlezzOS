/* The driver itself, and what the test does to it from the inside. */
#include "keys.h"
#include "services/mc_x25519.h"
int inside_no_key;                              /* secrets made without our key */
static void slow_dh(uint8_t *secret, const uint8_t *pub, const uint8_t *prv)
{
    static const uint8_t none[32] = {};
    inside_no_key += !memcmp(prv, none, 32);
    board_keys(56);
    mc_ed25519_dh(secret, pub, prv);
}
#define mc_ed25519_dh slow_dh
#include "backend_sx1262.cpp"

/* a MeshCore frequency that got into the settings without `rf mc` */
extern "C" void inside_mc_freq(float mhz)
{
    g_prof[PROF_MC].freq = mhz;
    lz_backend_set_networks(g_net_mt, g_net_mc);            /* tune to it */
}

/* how many packets of a network have been measured? */
extern "C" int inside_measured(int net) { return hist_n(g_learn.net[net].hist); }

/* the windows for packets of these needs, and `cut` more MeshCore packets with a preamble of 16 symbols */
struct inside_windows_t { float ms[2], hop[2], slots[2], whole, cut; };
#ifdef HOP_LOCK
extern "C" void inside_catch(float mt, float mc, inside_windows_t *w)
{
    float ms[2] = { mt, mc }, round = mt + mc + 2 * g_hop_retune_ms;
    for(int i = 0; i < 2; i++) {
        hop_air_t a;
        hop_air(i, &a, 0);
        g_hrf[i].sniff_us = (uint32_t)(ms[i] * 1000);
        w->ms[i] = ms[i];
        w->hop[i] = hop_expect(i, &a, ms[i], round);
        w->slots[i] = g_slot_est[i];
    }
    w->whole = g_hop_est[1][1];
    w->cut = g_hop_est[1][2];
}
extern "C" bool inside_learn(const float *mt, int n, const float *mc, int m, int cut, inside_windows_t *w)
{
    hop_learn_reset(0); hop_learn_reset(1);
    g_learn.net[0].unused = 38;                             /* 9.5 symbols, as an older firmware left it there */
    for(int k = 0; k < n; k++)   hop_learn(0, mt[k], 40, true);
    for(int k = 0; k < m; k++)   hop_learn(1, mc[k], 40, true);
    for(int k = 0; k < cut; k++) hop_learn(1, 16 + 2.75f, 40, true);
    g_hop_retune_ms = 0.41f;                                /* as measured */
    if(!hop_rf_build()) return false;
    inside_catch(g_hrf[0].sniff_us / 1000.0f, g_hrf[1].sniff_us / 1000.0f, w);
    return true;
}
/* save what was learned, forget it, load it: is all of it back? */
extern "C" bool inside_restart(void)
{
    hop_learn_t was = g_learn;
    g_learn_new = true;
    learn_save(0);
    memset(&g_learn, 0, sizeof g_learn);
    learn_load();
    return !memcmp(&was, &g_learn, sizeof was);
}
/* a slow MeshCore setting, for packets that need 8 symbols: for how many has the window room? */
extern "C" float inside_slow(void)
{
    rf_prof_t was = g_prof[PROF_MC];
    g_prof[PROF_MC].sf = 11;                                /* 33 ms a symbol */
    hop_learn_reset(1);
    for(int k = 0; k < 60; k++) hop_learn(1, 8, 40, true);
    float room = hop_rf_build() ? hop_room(1) : 0;
    g_prof[PROF_MC] = was;
    hop_rf_build();
    return room;
}
/* With this setting for Meshtastic, how many windows are tried for each network, and how much
 * more should we hear with the best of all, any whole number of symbols? In % */
extern "C" float inside_search(int sf, float bw, int *count)
{
    rf_prof_t was = g_prof[PROF_MT];
    g_prof[PROF_MT].sf = (uint8_t)sf; g_prof[PROF_MT].bw = bw;
    float best = 0;
    if(hop_rf_build()) {
        hop_air_t *a = g_search.a;
        for(int i = 0; i < 2; i++) for(int n = (int)(4 * HOP_NDET_MIN); n; n = hop_window_next(&a[i], n)) count[i]++;
        for(int m = 20; hop_window_ms(&a[0], m) <= HOP_WINDOW_MAX_MS; m += 4) for(int n = 20; hop_window_ms(&a[1], n) <= HOP_WINDOW_MAX_MS; n += 4) {
            float x = hop_window_ms(&a[0], m), y = hop_window_ms(&a[1], n), round = x + y + 2 * g_plan_retune + HOP_LATE_MS;
            best = fmaxf(best, hop_catch(&a[0], m / 4.0f, x, round, a[0].cut) + hop_catch(&a[1], n / 4.0f, y, round, a[1].cut));
        }
        best = (best - g_search.best) / 2;
    }
    g_prof[PROF_MT] = was;
    hop_rf_build();
    return best;
}
/* Every retune takes 60 ms, so slots are better, whenever hopping is tried: for how many
 * minutes does it give up, each time? */
static void ten_seconds(void)
{
    H.slots = g_hop_fell;                                   /* as the task does */
    g_timing = { true, !H.slots, 0, { 46, 49 }, { 0, 0 }, 60, 1 };
    hop_judge();
}
extern "C" void inside_judge(int *minutes, int times)
{
    for(int k = 0; k < times; k++) {
        int checks = 0;
        while(!g_hop_fell && checks < 100) { ten_seconds(); checks++; }
        for(minutes[k] = checks == HOP_CHECK_BAD ? 0 : -1000; g_hop_fell && minutes[k] < 1000; minutes[k]++) {
            g_judge.fell_ms -= 60000;
            ten_seconds();
        }
    }
}
/* both networks on, nothing measured yet: what we expect to hear with each preset */
extern "C" void inside_plan(int sf, float bw, int cr, int airtime, float *ms, float *hop, float *slots, bool *slots_chosen)
{
    rf_prof_t was = g_prof[PROF_MT];
    int mode = g_airtime_mode;
    g_airtime_mode = airtime;
    g_prof[PROF_MT].sf = (uint8_t)sf; g_prof[PROF_MT].bw = bw; g_prof[PROF_MT].cr = (uint8_t)cr;
    hop_learn_reset(0); hop_learn_reset(1);
    g_hop_retune_ms = 0.41f;                                /* as measured */
    hop_rf_build();
    for(int i = 0; i < 2; i++) { ms[i] = g_hrf[i].sniff_us / 1000.0f; hop[i] = g_hop_est[i][0]; slots[i] = g_slot_est[i]; }
    *slots_chosen = g_plan_hop + HOP_WORSE < g_plan_slots;
    g_prof[PROF_MT] = was;
    g_airtime_mode = mode;
    hop_rf_build();
}
#else
extern "C" void inside_catch(float, float, inside_windows_t *) {}
extern "C" bool inside_learn(const float *, int, const float *, int, int, inside_windows_t *) { return false; }
extern "C" void inside_judge(int *, int) {}
extern "C" float inside_slow(void) { return 8; }
extern "C" float inside_search(int, float, int *) { return 0; }
extern "C" bool inside_restart(void) { return true; }
#endif

#if __has_include("services/mt_preset.h")
/* the waits with one preset, shortest and longest of many, in ms */
extern "C" void inside_waits(const mt_preset_t *p, inside_waits_t *w)
{
    const mt_preset_t *was = g_mt;
    rf_prof_t prof = g_prof[PROF_MT];
    g_mt = p;
    g_prof[PROF_MT].sf = p->sf; g_prof[PROF_MT].bw = p->khz; g_prof[PROF_MT].cr = p->cr;
    memset(w, 0, sizeof *w);
    txq_t e = {};
    e.prof = PROF_MT;
    for(int i = 0; i < 20000; i++) {
        uint32_t ms[4] = { relay_delay_ms(10), relay_delay_ms(-20), contention_ms(), tx_backoff_ms(&e) };
        for(int k = 0; k < 4; k++) {
            if(!i || ms[k] < w->least[k]) w->least[k] = ms[k];
            if(ms[k] > w->most[k]) w->most[k] = ms[k];
        }
    }
    w->hold = hold_ms(PROF_MT);
    w->ack = ack_dwell_mt();
    w->overdue[0] = overdue_ms(&e);
    e.flags = TXF_RELAY; w->overdue[1] = overdue_ms(&e);
    e.flags = TXF_ACK;   w->overdue[2] = overdue_ms(&e);
    w->frame = prof_airtime_us(&g_prof[PROF_MT], 255) / 1000;
    w->receive = mt_wait_long(2000);
    g_mt = was;
    g_prof[PROF_MT] = prof;
}
#endif

/* a packet from the hopper, both networks on */
extern "C" int inside_waiting(void) { return (int)(g_rxq_head - g_rxq_tail); }
extern "C" int inside_lost(void) { return (int)g_hs.rxq_full; }
extern "C" bool inside_rx(int net, const void *data, int len)
{
    if(!g_rxq || inside_waiting() >= RXQ_N) return false;
    rxq_t *q = &g_rxq[g_rxq_head % RXQ_N];
    q->prof = (uint8_t)net; q->len = (uint16_t)len; q->snr = 5; q->rssi = -90;
    memcpy(q->data, data, len);
    g_rxq_head++;
    return true;
}
