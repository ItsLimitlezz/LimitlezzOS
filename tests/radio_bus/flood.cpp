/* Somebody makes the T-Deck talk: questions, messages and nonsense from made-up senders, all
 * wanting an answer, and one sender with packets for us to relay. Our own messages must go out
 * all the same, soon, and the answers must not take the channel. Before and after that
 * everybody gets an answer as always. */
#include "keys.h"
#include <string.h>
#include "services/mesh.h"
#include "services/mtproto.h"

extern "C" {
bool inside_rx(int net, const void *data, int len);
bool lz_backend_send(lz_mt_packet_t *p);
}

static const uint32_t PAT = 0xCA0000FF, WE = 0x11223344, ALL = 0xFFFFFFFF;
enum { Q_TEXT, Q_NAME, Q_PORT, Q_NOISE, Q_TRACE, Q_KINDS };
static const char *const KIND[Q_KINDS] = { "messages", "questions for our name", "questions we cannot answer", "unreadable", "traces" };
static const int FROM_S = 30, TO_S = 90, RELAY_S = 200, AFTER_S = 260, EVERY_MS = 500;      /* the questions, the relays, the calm after that */

static struct { int asked, relay, mine, calm, hellos, names; bool refused[16]; } at;

static uint32_t id_of(int phase, int i) { return 0xF0000000u | (uint32_t)phase << 16 | (uint32_t)i; }

static void ask(int kind, uint32_t from, uint32_t to, uint32_t id)
{
    mt_data_t d = {};
    mt_frame_t f = {};
    uint8_t b[120];
    f.from = from; f.to = to; f.id = id; f.want_ack = to == WE; f.hop_limit = f.hop_start = 3; f.channel_hash = (uint8_t)mt_channel_hash_at(0);
    d.has_bitfield = true;
    d.portnum = kind == Q_TEXT ? MT_PORT_TEXT : kind == Q_NAME ? MT_PORT_NODEINFO : kind == Q_TRACE ? MT_PORT_TRACEROUTE : 77;
    d.want_response = kind != Q_TEXT && to == WE;
    if(kind == Q_TEXT) d.plen = (uint8_t)strlen(strcpy((char *)d.payload, "win a prize"));
    int n = mt_data_encode(b + MT_HEADER_LEN, sizeof b - MT_HEADER_LEN, &d);
    mt_crypt_at(0, b + MT_HEADER_LEN, n, f.from, f.id);
    if(kind == Q_NOISE) f.channel_hash ^= 0x55;
    mt_header_write(b, &f);
    inside_rx(0, b, MT_HEADER_LEN + n);
}

/* who they are, with a key: the first one counts, and with another one the name is not theirs either */
static void hello(const char *name, uint8_t key, uint32_t id)
{
    mt_data_t d = {};
    mt_frame_t f = {};
    uint8_t b[120];
    f.from = PAT; f.to = ALL; f.id = id; f.channel_hash = (uint8_t)mt_channel_hash_at(0);
    d.portnum = MT_PORT_NODEINFO;
    d.plen = (uint8_t)sprintf((char *)d.payload, "\x12%c%s\x42\x20", (int)strlen(name), name);
    memset(d.payload + d.plen, key, 32);
    d.plen += 32;
    int n = mt_data_encode(b + MT_HEADER_LEN, sizeof b - MT_HEADER_LEN, &d);
    mt_crypt_at(0, b + MT_HEADER_LEN, n, f.from, f.id);
    mt_header_write(b, &f);
    inside_rx(0, b, MT_HEADER_LEN + n);
}
static bool pat_is(const char *name)
{
    const lz_node_rt *l;
    for(int i = lz_svc_nodes(&l); i--;) if(l[i].num == PAT) return l[i].has_key && l[i].pubkey[0] == 1 && !strcmp(l[i].name, name);
    return false;
}

void flood_run(ns_t now)
{
    double s = now / 1e9;
    static const struct { const char *name; uint8_t key; const char *then; } HELLO[3] = { { "Pat", 1, "Pat" }, { "Mallory", 2, "Pat" }, { "Pat 2", 1, "Pat 2" } };
    if(at.hellos < 6 && s > 1 + 0.5 * at.hellos) {          /* one is sent, and half a second later the list is looked at */
        int i = at.hellos++;
        if(i % 2) at.names += pat_is(HELLO[i / 2].then);
        else hello(HELLO[i / 2].name, HELLO[i / 2].key, id_of(5, i));
    }
    /* calm: one of each kind, 4 s apart, before and after */
    for(int after = 0; after < 2; after++)
        if(at.calm == after * Q_KINDS + at.calm % Q_KINDS && at.calm < (after + 1) * Q_KINDS && s > (after ? AFTER_S : 5) + 4 * (at.calm % Q_KINDS)) {
            ask(at.calm % Q_KINDS, 0xCA000001u + at.calm, WE, id_of(1, at.calm));
            at.calm++;
        }
    if(s > FROM_S && s < TO_S && s > FROM_S + at.asked * EVERY_MS / 1000.0) {
        ask(at.asked % Q_KINDS, 0xBAD00000u + at.asked, WE, id_of(2, at.asked));
        at.asked++;
    }
    if(s > TO_S + 40 && s < RELAY_S && s > TO_S + 40 + at.relay * EVERY_MS / 1000.0) {
        ask(Q_PORT, 0xBAD0FFFFu, ALL, id_of(3, at.relay));
        at.relay++;
    }
    if(at.mine < 6 && s > FROM_S + 5 + 9 * at.mine) {
        lz_mt_packet_t p = {};
        p.to = ALL; p.from = WE; p.id = id_of(4, at.mine); p.portnum = MT_PORT_TEXT; p.hop_limit = 3;
        p.plen = (uint16_t)strlen(strcpy((char *)p.payload, "from us"));
        at.refused[at.mine] = !lz_backend_send(&p);
        at.mine++;
    }
}

bool flood_judge(void)
{
    int calm = 0, answers[Q_KINDS] = {}, all = 0, relays = 0, mine = 0, refused = 0;
    double air = 0, late = 0;
    for(bool r : at.refused) refused += r;
    for(const radio_packet_t &p : board_radio.sent) {
        mt_frame_t f;
        mt_data_t d;
        if(!mt_header_read((const uint8_t *)p.data.data(), (int)p.data.size(), &f)) continue;
        if(f.from == 0xBAD0FFFFu) { relays++; continue; }
        if(f.from != WE) continue;
        if((f.id & 0xFFFF0000u) == id_of(4, 0)) { mine++; late = fmax(late, p.start / 1e9 - (FROM_S + 5 + 9 * (int)(f.id & 0xFFFF))); continue; }
        if(mt_channel_open(&f, &d) < 0 || !d.request_id) continue;
        if((d.request_id & 0xFFFF0000u) == id_of(1, 0)) { calm++; continue; }
        if((d.request_id & 0xFFFF0000u) != id_of(2, 0)) continue;
        answers[(d.request_id & 0xFFFF) % Q_KINDS]++;
        all++;
        air += radio_airtime(p) / 1e9;
    }
    printf("%-34s %d asked in %d s, answered %d:", "", at.asked, TO_S - FROM_S, all);
    for(int k = 0; k < Q_KINDS; k++) printf(" %s %d%s", KIND[k], answers[k], k < Q_KINDS - 1 ? "," : "");
    printf("\n%-34s on the air for %.1f s with that (%.0f %%); our messages: %d of %d sent, %d refused, at most %.1f s late\n", "", air,
           100 * air / (TO_S - FROM_S), mine, at.mine, refused, late);
    printf("%-34s relayed %d of %d from one sender; in calm times %d of %d answered\n", "", relays, at.relay, calm, 2 * Q_KINDS);
    bool ok = at.asked > 100 && air < 0.25 * (TO_S - FROM_S) && mine == at.mine && !refused && late < 5 && at.relay > 100 && relays <= 40 && relays >= 10 && calm == 2 * Q_KINDS;
    if(at.names != 3) printf("%-34s somebody else's key or name was taken   WRONG\n", "");
    return ok && at.names == 3;
}
