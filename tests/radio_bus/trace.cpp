/* Traceroutes of others: do we add ourselves to what we relay, and only where we may? And
 * do we answer? What stock devices make of it is tested in tests/trace. */
#include "keys.h"
#include "services/mesh.h"
#include "services/mtproto.h"
#if __has_include("services/mt_trace.h")
#include "services/mt_trace.h"
extern "C" bool inside_rx(int net, const void *data, int len);         /* heard with 5 dB */

static const uint32_t US = 0x11223344, ANN = 0xAA000001, BOB = 0xAA000002, EVE = 0xAA000003;
static const mt_channel_t OURS = { 501, "Trace", { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 }, 16 },
                          THEIRS = { 502, "Other", { 9, 9, 9, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 }, 16 };
enum { REQ = 1, BACK = 2, FULL = 4, BROKEN = 8, FOREIGN = 16, PRIVATE = 32, BETTER = 64, TWICE = 128, OTHER_PORT = 256, MUTE = 512 };
static const struct { const char *name; int what; uint32_t from, to; uint8_t limit, start; const char *want; } CASE[] = {
    /* want: the content we relay, as "nodes/signals nodes/signals" there and back; "=" unchanged; "-" nothing */
    { "a request, straight from its sender", REQ,            ANN, BOB, 3, 3, "us/20 " },
    { "...on our private channel",           REQ | PRIVATE,  ANN, BOB, 3, 3, "us/20 " },
    { "...on a channel we do not know",      REQ | FOREIGN,  ANN, BOB, 3, 3, "=" },
    { "...over one that did not add itself", REQ,            ANN, BOB, 2, 3, "?,us/-128,20 " },
    { "...without hop_start and bitfield",   REQ | MUTE,     ANN, BOB, 3, 0, "us/20 " },
    { "an answer on its way back",           BACK,           BOB, ANN, 3, 3, "7/9,4 us/20" },
    { "...on our private channel",           BACK | PRIVATE, BOB, ANN, 3, 3, "7/9,4 us/20" },
    { "a list that is full",                 REQ | FULL,     ANN, BOB, 1, 3, "=" },
    { "content that is no trace",            REQ | BROKEN,   ANN, BOB, 3, 3, "=" },
    { "a better copy of one that waits",     REQ | BETTER,   ANN, BOB, 1, 3, "?,us/-128,20 " },
    { "not a trace at all",                  OTHER_PORT,     ANN, BOB, 3, 3, "=" },
    { "its last hop",                        REQ,            ANN, BOB, 0, 3, "-" },
    { "a request to us",                     REQ,            ANN, US,  3, 3, "-" },
    { "...on our private channel",           REQ | PRIVATE,  ANN, US,  3, 3, "-" },
    { "...that comes twice",                 REQ | TWICE,    EVE, US,  3, 3, "-" },
    { "...with content that is no trace",    REQ | BROKEN,   EVE, US,  3, 3, "-" },
    { "a request to all, direct",            REQ,            EVE, 0xFFFFFFFF, 0, 0, "-" },
    { "a request to all, over a relay",      REQ,            EVE, 0xFFFFFFFF, 1, 3, "?,?,us/-128,-128,20 " },
};
enum { N = sizeof CASE / sizeof *CASE };
static std::string in[N];                       /* the copy that counts */
static ns_t at[N];
static uint32_t id_of(int i) { return 0xC000 + i; }

static std::string build(int i, uint8_t limit)
{
    const auto &c = CASE[i];
    mt_data_t d = {};
    mt_frame_t f = {};
    mt_route_t r = {};
    d.portnum = c.what & OTHER_PORT ? MT_PORT_POSITION : MT_PORT_TRACEROUTE;
    d.want_response = !(c.what & BACK);
    d.has_bitfield = !(c.what & MUTE);
    if(c.what & BACK) { d.request_id = 0x1234; r.there = { { 7 }, { 9, 4 }, 1, 2 }; }
    if(c.what & FULL) { for(int k = 0; k < 8; k++) mt_way_add(&r.there, k, 1, 7); r.there.snrs = 7; }     /* a signal would still fit, but not our id */
    d.plen = (uint8_t)mt_route_encode(d.payload, sizeof d.payload, &r);
    if(c.what & (BROKEN | OTHER_PORT)) d.plen = (uint8_t)strlen(strcpy((char *)d.payload, "\x0a\x03" "abc"));       /* no whole node number */
    mt_channel_t c2 = OURS;
    if(c.what & FOREIGN) mt_channel_set(5, &THEIRS);
    mt_channel_set(4, &c2);
    int slot = c.what & PRIVATE ? 4 : c.what & FOREIGN ? 5 : 0;
    uint8_t b[256];
    f.from = c.from; f.to = c.to; f.id = id_of(i); f.hop_limit = limit; f.hop_start = c.start; f.want_ack = c.to != 0xFFFFFFFF;
    f.relay_node = 0x21; f.channel_hash = (uint8_t)mt_channel_hash_at(slot);
    int n = mt_data_encode(b + MT_HEADER_LEN, sizeof b - MT_HEADER_LEN, &d);
    mt_crypt_at(slot, b + MT_HEADER_LEN, n, f.from, f.id);
    mt_header_write(b, &f);
    mt_channel_set(5, NULL);
    return std::string((char *)b, MT_HEADER_LEN + n);
}

void trace_run(ns_t now)
{
    static int step;
    static ns_t again;
    static int twice;
    if(again && now > again) { again = 0; inside_rx(0, in[twice].data(), (int)in[twice].size()); }
    if(step == N || now < MS(5000 + 9000 * step)) return;
    const auto &c = CASE[step];
    if(c.what & BETTER) { std::string first = build(step, c.limit); inside_rx(0, first.data(), (int)first.size()); }
    in[step] = build(step, c.what & BETTER ? 2 : c.limit);
    inside_rx(0, in[step].data(), (int)in[step].size());
    at[step] = now;
    if(c.what & TWICE) { again = now + MS(5000); twice = step; }
    step++;
}
int trace_seconds(void) { return 5 + 9 * N + 3; }

static std::string way(const mt_way_t &w)
{
    std::string s;
    for(int i = 0; i < w.nodes; i++) s += (i ? "," : "") + (w.node[i] == US ? "us" : w.node[i] == MT_ROUTE_UNKNOWN ? "?" : std::to_string(w.node[i]));
    if(w.nodes || w.snrs) s += "/";
    for(int i = 0; i < w.snrs; i++) s += (i ? "," : "") + std::to_string(w.snr[i]);
    return s;
}

bool trace_judge(void)
{
    bool all = true;
    for(int i = 0; i < N; i++) {
        const auto &c = CASE[i];
        std::string got = "-", back;
        int relays = 0, answers = 0, acks = 0, naks = 0, where = -1;
        bool header = true;
        double after = 0;
        for(const radio_packet_t &p : board_radio.sent) {
            const uint8_t *b = (const uint8_t *)p.data.data();
            mt_frame_t f, was;
            mt_data_t d;
            if(p.sf != 11 || !mt_header_read(b, (int)p.data.size(), &f)) continue;
            int slot = mt_channel_open(&f, &d);
            if(f.from == US) {
                if(slot < 0 || d.request_id != id_of(i) || f.to != c.from) continue;
                if(d.portnum == MT_PORT_TRACEROUTE) {
                    mt_route_t r;
                    if(!mt_route_decode(d.payload, d.plen, &r)) continue;
                    answers++; where = slot; back = way(r.there) + " " + way(r.back);
                    header &= f.want_ack == (c.to == US) && !d.want_response && f.hop_limit == f.hop_start && f.hop_limit == (c.to == US ? 2 : 0);
                } else if(d.portnum == MT_PORT_ROUTING) { if(mt_routing_error(d.payload, d.plen)) naks++; else { acks++; header &= f.hop_limit == 0; } }
                continue;
            }
            if(f.id != id_of(i)) continue;
            relays++;
            after = (p.start - at[i]) / 1e6;
            mt_header_read((const uint8_t *)in[i].data(), (int)in[i].size(), &was);
            header &= f.from == was.from && f.to == was.to && f.hop_limit == was.hop_limit - 1 && f.hop_start == was.hop_start && f.want_ack == was.want_ack &&
                      f.channel_hash == was.channel_hash && !f.next_hop && f.relay_node == 0x44;
            if(p.data.substr(MT_HEADER_LEN) == in[i].substr(MT_HEADER_LEN)) { got = "="; continue; }
            mt_route_t r;
            mt_data_t d0;
            got = "broken";
            if(slot < 0 || mt_channel_open(&was, &d0) != slot || !mt_route_decode(d.payload, d.plen, &r)) continue;
            header &= d.want_response == d0.want_response && d.request_id == d0.request_id && d.has_bitfield == d0.has_bitfield && d.portnum == d0.portnum;
            got = way(r.there) + " " + way(r.back);
        }
        bool broken = c.what & BROKEN, us = c.to == US, direct = c.to == 0xFFFFFFFF && c.start == 0;
        bool ok = header && got == c.want && relays == (*c.want != '-') && (!relays || (after > 400 && after < 8000));
        ok &= answers == ((us && !broken) || direct) && naks == (us && broken) && acks == !!(c.what & TWICE);
        if(answers) ok &= back == (us ? "/20 " : "us/20 ") && where == (c.what & PRIVATE ? 4 : 0);
        printf("%-34s relayed %d \"%s\", answers %d%s%s, acks %d, refusals %d%s\n", c.name, relays, got.c_str(), answers, answers ? " " : "", back.c_str(), acks, naks, ok ? "" : "   WRONG");
        all &= ok;
    }
    return all;
}
#else
void trace_run(ns_t) {}
int  trace_seconds(void) { return 10; }
bool trace_judge(void) { printf("%-34s not in this source tree\n", ""); return true; }
#endif
