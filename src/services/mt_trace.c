#include "mt_trace.h"
#include "mt_channels.h"
#include "mt_preset.h"
#include "cold_mem.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern uint32_t lz_tick_ms(void);

#define KEEP_N     6                     /* devices whose last result is kept */
#define OUT_N      4                     /* our own request, and answers to others */
#define HOPS_N     32
#define SENDS      3                     /* as in stock */
#define TRIES      9                     /* the queue may be full */
#define ANSWER_MS  mt_answer_ms(30000, 4)   /* how long an answer may take after the last request: three relays each way */
static const uint16_t AGAIN_MS[SENDS] = { 6000, 8000, 10000 };       /* as for packets of the phone app, with LongFast */

typedef struct {
    uint32_t num, id, chan;
    uint32_t since;                      /* last time the request went out, or was tried */
    uint32_t when;
    lz_trace_state_t state;
    mt_route_t r;
} trace_t;

typedef struct {
    bool used, queued, trace;            /* trace: our own request */
    uint8_t sends, tries;
    uint32_t since;
    lz_mt_packet_t p;
} out_t;

static struct {
    trace_t keep[KEEP_N];
    out_t   out[OUT_N];
    struct { uint32_t num; uint8_t hop; } hops[HOPS_N];
    int     hop_at;
    mt_radio_t radio;                    /* the preset and frequency all of this belongs to */
    mt_route_t r;                        /* the packet at hand */
    uint8_t buf[256];
} *T;
static uint32_t g_started;               /* the last trace; 0 = none yet */
static uint32_t g_told;                  /* packet id of the trace the console waits for */
static void (*g_print)(const char *line);

static bool ready(void)
{
    if(!T && (T = lz_cold_calloc(1, sizeof *T))) T->radio = mt_radio();
    return T != NULL;
}

static uint32_t again_ms(int sends) { return mt_answer_ms(AGAIN_MS[sends - 1], 1); }

bool lz_trace_takes_long(void) { return again_ms(1) + again_ms(2) + ANSWER_MS > 60000u; }

/* ---- next hops: only what traces have shown, only for traces ---- */

uint8_t lz_trace_next_hop(uint32_t to)
{
    for(int i = 0; T && i < HOPS_N; i++) if(T->hops[i].num == to && to) return T->hops[i].hop;
    return 0;
}

void lz_trace_forget_hop(uint32_t to)
{
    for(int i = 0; T && i < HOPS_N; i++) if(T->hops[i].num == to) T->hops[i].num = 0;
}

static void hop_set(uint32_t to, uint8_t hop)
{
    if(to == MT_ROUTE_UNKNOWN || !to || !lz_svc_node_by_num(to)) return;
    lz_trace_forget_hop(to);
    T->hops[T->hop_at].num = to;
    T->hops[T->hop_at].hop = hop;
    T->hop_at = (T->hop_at + 1) % HOPS_N;
}

/* The answer of `from` came to us, or passes us on its way: everybody after us on the way
 * there is reached through the one right after us. */
static void hops_learn(uint32_t from, const mt_way_t *w, bool ours)
{
    int i = 0;
    if(!ours) {
        while(i < w->nodes && w->node[i] != lz_svc_identity()->num) i++;
        if(i++ == w->nodes) return;
    }
    uint32_t next = i < w->nodes ? w->node[i] : from;
    if(next == MT_ROUTE_UNKNOWN) return;
    for(int k = i; k < w->nodes; k++) hop_set(w->node[k], mt_relay_id(next));
    hop_set(from, mt_relay_id(next));
}

/* ---- sending, with repeats ---- */

static bool out_try(out_t *o)
{
    if(o->sends == SENDS - 1) { o->p.next_hop = 0; lz_trace_forget_hop(o->p.to); }     /* the last one: through everybody */
    o->tries++;
    o->since = lz_tick_ms();
    o->queued = true;                    /* first: it may be on the air before this returns */
    if(lz_backend_send(&o->p)) return true;
    o->queued = false;
    return false;
}

static out_t *out_new(void)
{
    out_t *o = NULL;
    for(int i = 0; i < OUT_N; i++) {
        if(!T->out[i].used) { o = &T->out[i]; break; }
        if(!T->out[i].trace && (!o || (int32_t)(T->out[i].since - o->since) < 0)) o = &T->out[i];     /* the oldest answer */
    }
    memset(o, 0, sizeof *o);
    o->used = true;
    o->p.from = lz_svc_identity()->num;
    o->p.id = lz_svc_packet_id();
    o->p.portnum = MT_PORT_TRACEROUTE;
    return o;
}

static out_t *out_find(uint32_t id)
{
    for(int i = 0; T && id && i < OUT_N; i++) if(T->out[i].used && T->out[i].p.id == id) return &T->out[i];
    return NULL;
}

static trace_t *trace_find(uint32_t id)
{
    for(int i = 0; T && id && i < KEEP_N; i++) if(T->keep[i].num && T->keep[i].id == id) return &T->keep[i];
    return NULL;
}

static void report(const trace_t *t);

static void trace_end(trace_t *t, lz_trace_state_t s)
{
    if(!t) return;
    t->state = s;
    lz_svc_ui_later();
    if(t->id == g_told) report(t);
}

/* another preset or frequency: other people, and whoever we asked does not hear us any more */
static void radio_changed(void)
{
    mt_radio_t r = mt_radio();
    if(r.p == T->radio.p && r.slot == T->radio.slot) return;
    T->radio = r;
    memset(T->hops, 0, sizeof T->hops);
    for(int i = 0; i < OUT_N; i++) T->out[i].used = false;
    for(int i = 0; i < KEEP_N; i++) if(T->keep[i].num && T->keep[i].state == LZ_TRACE_ASKING) trace_end(&T->keep[i], LZ_TRACE_MOVED);
}

void lz_trace_on_tx(uint32_t id, bool sent)
{
    if(T) radio_changed();
    out_t *o = out_find(id);
    if(!o || !o->queued) return;
    o->queued = false;
    o->since = lz_tick_ms();
    trace_t *t = o->trace ? trace_find(id) : NULL;
    if(t) t->since = o->since;
    if(!sent) {
        o->used = false;
        if(t && t->state == LZ_TRACE_ASKING) trace_end(t, LZ_TRACE_NOT_SENT);
    } else if(++o->sends == SENDS || !o->p.want_ack) o->used = false;
}

/* a neighbour has passed it on */
void lz_trace_on_echo(uint32_t id)
{
    out_t *o = out_find(id);
    if(o) o->used = false;
}

void lz_trace_loop(void)
{
    if(!T) return;
    radio_changed();
    uint32_t now = lz_tick_ms();
    for(int i = 0; i < OUT_N; i++) {
        out_t *o = &T->out[i];
        if(!o->used || o->queued) continue;
        if(now - o->since < (o->sends ? again_ms(o->sends) : 1000u)) continue;
        if(o->tries < TRIES) out_try(o);
        else o->used = false;
    }
    for(int i = 0; i < KEEP_N; i++) {
        trace_t *t = &T->keep[i];
        if(t->num && t->state == LZ_TRACE_ASKING && now - t->since > ANSWER_MS && !out_find(t->id)) trace_end(t, LZ_TRACE_SILENT);
    }
}

/* ---- our own traces ---- */

bool lz_trace_channel(const lz_node_rt *n, uint32_t *chan)
{
    *chan = 0;
    if(!n || !n->chan) return true;
    if(lz_chan_by_id(n->chan)) *chan = n->chan;
    else if(!n->pub) return false;
    return true;
}

int lz_trace_wait_s(void)
{
    uint32_t gone = lz_tick_ms() - g_started;
    return !g_started || gone >= LZ_TRACE_GAP_MS ? 0 : (int)((LZ_TRACE_GAP_MS - gone + 999) / 1000);
}

lz_trace_start_t lz_trace_start(const lz_node_rt *n)
{
    uint32_t chan;
    if(!n || n->net != LZ_NET_MT || n->num == lz_svc_identity()->num || !ready()) return LZ_TRACE_NO_NODE;
    radio_changed();
    if(lz_trace_wait_s()) return LZ_TRACE_WAIT;
    if(!lz_trace_channel(n, &chan)) return LZ_TRACE_NO_CHANNEL;
    out_t *o = out_new();
    o->trace = true;
    o->p.to = n->num;
    o->p.chan = chan;
    o->p.hop_limit = o->p.hop_start = MT_HOP_DEFAULT;
    o->p.want_ack = o->p.want_response = true;
    o->p.next_hop = lz_trace_next_hop(n->num);
    if(!out_try(o)) { o->used = false; return LZ_TRACE_NO_RADIO; }

    trace_t *t = NULL;
    for(int i = 0; i < KEEP_N && !t; i++) if(T->keep[i].num == n->num) t = &T->keep[i];
    for(int i = 0; i < KEEP_N && !t; i++) if(!T->keep[i].num) t = &T->keep[i];
    if(!t) {
        t = T->keep;
        for(int i = 1; i < KEEP_N; i++) if((int32_t)(T->keep[i].since - t->since) < 0) t = &T->keep[i];
    }
    memset(t, 0, sizeof *t);
    t->num = n->num;
    t->id = o->p.id;
    t->chan = chan;
    t->since = o->since;
    t->state = LZ_TRACE_ASKING;
    g_started = o->since ? o->since : 1;
    lz_svc_ui_later();
    return LZ_TRACE_OK;
}

const char *lz_trace_start_text(lz_trace_start_t r)
{
    switch(r) {
        case LZ_TRACE_OK:         return "";
        case LZ_TRACE_WAIT:       return "Please wait a little between two traces.";
        case LZ_TRACE_NO_NODE:    return "This device cannot be traced.";
        case LZ_TRACE_NO_CHANNEL: return "Not sent. You know this device only from a private channel you are not in any more.";
        default:                  return "Not sent. Meshtastic is off, or the radio is busy.";
    }
}

lz_trace_state_t lz_trace_get(uint32_t num, mt_route_t *r, uint32_t *when)
{
    for(int i = 0; T && num && i < KEEP_N; i++) {
        const trace_t *t = &T->keep[i];
        if(t->num != num) continue;
        if(t->state == LZ_TRACE_DONE) { if(r) *r = t->r; if(when) *when = t->when; }
        return t->state;
    }
    return LZ_TRACE_NEVER;
}

/* something came back from the device we asked */
static void trace_answered(const mt_frame_t *f, const mt_data_t *d, uint32_t chan, const mt_route_t *r)
{
    trace_t *t = trace_find(d->request_id);
    if(!t || t->num != f->from || t->state == LZ_TRACE_DONE) return;
    if(r) {
        if(t->chan != chan) return;
        t->r = *r;
        t->when = lz_svc_epoch();
        trace_end(t, LZ_TRACE_DONE);
    } else if(d->portnum == MT_PORT_ROUTING && mt_routing_error(d->payload, d->plen) > 0) trace_end(t, LZ_TRACE_REFUSED);
}

/* ---- packets ---- */

bool lz_trace_on_packet(const mt_frame_t *f, mt_data_t *d, int slot, float snr)
{
    uint32_t me = lz_svc_identity()->num;
    const mt_channel_t *c = mt_channel_get(slot);
    bool ours = f->to == me, trace = d->portnum == MT_PORT_TRACEROUTE;
    if(!c || (!trace && (!ours || !d->request_id)) || !ready()) return false;
    if(ours && d->request_id) {                          /* any answer ends the repeats */
        out_t *o = out_find(d->request_id);
        if(o && o->p.to == f->from) o->used = false;
    }
    if(!trace) { trace_answered(f, d, c->id, NULL); return false; }
    if(!mt_route_decode(d->payload, d->plen, &T->r)) return false;

    mt_way_t *w = d->request_id ? &T->r.back : &T->r.there;
    if(d->request_id) hops_learn(f->from, &T->r.there, ours);
    bool full = ours ? w->snrs == MT_ROUTE_MAX : w->nodes == MT_ROUTE_MAX || w->snrs == MT_ROUTE_MAX;
    if(!full) mt_way_add(w, mt_hops_away(f, d->has_bitfield), snr, ours ? 0 : me);
    if(ours && d->request_id) trace_answered(f, d, c->id, &T->r);
    if(full) return false;
    int n = mt_route_encode(T->buf, MT_DATA_PAYLOAD_MAX, &T->r);
    if(n < 0) return false;
    memcpy(d->payload, T->buf, (size_t)n);
    d->plen = (uint8_t)n;
    return true;
}

bool lz_trace_answer(const mt_frame_t *f, const mt_data_t *d, uint32_t chan)
{
    if(d->portnum != MT_PORT_TRACEROUTE || !d->want_response || d->request_id || d->reply_id || !ready()) return false;
    if(!mt_route_decode(d->payload, d->plen, &T->r)) return false;
    if(f->to == MT_BROADCAST && f->hop_limit < f->hop_start) return true;     /* to all, over relays: stock says nothing */
    out_t *o = out_new();
    o->p.to = f->from;
    o->p.chan = chan;
    o->p.request_id = f->id;
    o->p.hop_limit = o->p.hop_start = mt_reply_hop_limit(f, d->has_bitfield);
    o->p.want_ack = f->want_ack;
    o->p.next_hop = lz_trace_next_hop(f->from);
    memcpy(o->p.payload, d->payload, d->plen);
    o->p.plen = d->plen;
    out_try(o);
    return true;
}

int lz_trace_rewrite(uint8_t *frame, int len, int cap, const mt_frame_t *f, const mt_data_t *d, int slot)
{
    if(!ready()) return len;
    int room = (cap < MT_LORA_MAX ? cap : MT_LORA_MAX) - MT_HEADER_LEN;
    int n = mt_data_encode(T->buf, room, d);
    if(n < 0 || !mt_crypt_at(slot, T->buf, n, f->from, f->id)) return len;
    memcpy(frame + MT_HEADER_LEN, T->buf, (size_t)n);
    return MT_HEADER_LEN + n;
}

/* ---- in words ---- */

void lz_trace_name(uint32_t num, char *buf, int n)
{
    const lz_node_rt *nd = num == MT_ROUTE_UNKNOWN ? NULL : lz_svc_node_by_num(num);
    if(num == MT_ROUTE_UNKNOWN) snprintf(buf, (size_t)n, "Unknown device");
    else if(num == lz_svc_identity()->num) snprintf(buf, (size_t)n, "This T-Deck");
    else if(nd && nd->name[0]) snprintf(buf, (size_t)n, "%s", nd->name);
    else snprintf(buf, (size_t)n, "!%08x", (unsigned)num);
}

void lz_trace_signal(int8_t snr, char *buf, int n)
{
    if(snr == MT_SNR_UNKNOWN) { snprintf(buf, (size_t)n, "signal unknown"); return; }
    int db = (snr + (snr < 0 ? -2 : 2)) / 4;
    snprintf(buf, (size_t)n, "%d dB, %s", db, snr > -7 * 4 ? "good" : snr > -15 * 4 ? "fair" : "weak");
}

static void report_way(const mt_way_t *w, uint32_t first, uint32_t last)
{
    char line[96], name[32], sig[24];
    lz_trace_name(first, name, sizeof name);
    snprintf(line, sizeof line, "  %s", name);
    g_print(line);
    for(int i = 0; i <= w->nodes; i++) {
        lz_trace_name(i < w->nodes ? w->node[i] : last, name, sizeof name);
        for(char *k = name; *k; k++) if((unsigned char)*k < 32 || *k == 127) *k = '?';      /* it came over the air */
        lz_trace_signal(i < w->snrs ? w->snr[i] : MT_SNR_UNKNOWN, sig, sizeof sig);
        snprintf(line, sizeof line, "  > %s (%s)", name, sig);
        g_print(line);
    }
}

static void report(const trace_t *t)
{
    g_told = 0;
    if(!g_print) return;
    if(t->state == LZ_TRACE_DONE) {
        uint32_t me = lz_svc_identity()->num;
        g_print("[ok] the way there:");
        report_way(&t->r.there, me, t->num);
        g_print("the way back:");
        report_way(&t->r.back, t->num, me);
    } else g_print(t->state == LZ_TRACE_SILENT   ? "[err] no answer: the path may be broken, or the device is off" :
                   t->state == LZ_TRACE_MOVED    ? "[err] ended: another preset or frequency is in use now" :
                   t->state == LZ_TRACE_NOT_SENT ? "[err] the radio could not send it" : "[err] the device refused the trace");
}

void lz_trace_command(char *args, void (*print)(const char *line))
{
    char line[96];
    while(*args == ' ') args++;
    for(size_t n = strlen(args); n && args[n - 1] == ' ';) args[--n] = 0;
    if(!*args) { print("usage: mt trace <name or !id>   (sends on the air)"); return; }
    char *end;
    uint32_t num = *args == '!' ? (uint32_t)strtoul(args + 1, &end, 16) : 0;
    const lz_node_rt *n = num && !*end ? lz_svc_node_by_num(num) : *args == '!' ? NULL : lz_svc_node_by_name(args);
    if(!n && *args != '!') n = lz_svc_node_by_shortcode(args);
    if(!n) { print("[err] no such device"); return; }
    lz_trace_start_t r = lz_trace_start(n);
    if(r == LZ_TRACE_WAIT) snprintf(line, sizeof line, "[err] wait %d s between two traces", lz_trace_wait_s());
    else if(r != LZ_TRACE_OK) snprintf(line, sizeof line, "[err] %s", lz_trace_start_text(r));
    else {
        char name[32];
        lz_trace_name(n->num, name, sizeof name);
        for(char *k = name; *k; k++) if((unsigned char)*k < 32 || *k == 127) *k = '?';
        snprintf(line, sizeof line, "asking %s, this can take %s", name, lz_trace_takes_long() ? "a few minutes" : "a minute");
        for(int i = 0; i < KEEP_N; i++) if(T->keep[i].num == n->num) g_told = T->keep[i].id;
        g_print = print;
    }
    print(line);
}
