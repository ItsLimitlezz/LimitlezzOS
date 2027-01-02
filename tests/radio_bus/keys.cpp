/* Packets that need public-key work, with the times it takes on the T-Deck: 97 ms to check a
 * signature, 58 to sign, 56 or 34 for a secret shared with a node. Every scenario runs twice,
 * with the key task and without it, when the main loop does it all by itself as it did before
 * there was one. The same must come out, in the same order. With the task no packet may hold
 * up the main loop, and an answer may be 100 ms later at most.
 * "Handled" is when the core is told of a message; its ack is queued in the same moment. */
#include "keys.h"
#include <algorithm>
#include <stdarg.h>
#include <sys/mman.h>
#include "mtpki.h"
#include "services/mc_x25519.h"
#include "services/mcproto.h"
#include "services/mesh.h"
#include "services/mtproto.h"

static const uint32_t US = 0x11223344;                          /* lz_svc_identity() */
static const uint8_t KEY[32] = { 0x5A, 7, 7, 7 };               /* our MeshCore key; the public one is the same here */
static bool on;
enum { NAME = 2, MC_KEY = 4, MT_KEY = 8 };                      /* LZ_FILE_*, which older trees do not have */
static unsigned held;                                           /* files on the card that cannot be read right now */

static struct result_t { char log[1 << 18]; int n, nets, keys_ms, full_ms; double handled[500], acked[500], loop, call; } *res;    /* both runs */
static int run;                                                 /* 1 = with the key task */

/* ---- what the firmware around the driver is told, and what it says on the console ---- */
static void vlog(const char *fmt, va_list a)
{
    if(!on) return;
    result_t &r = res[run];
    r.n += vsnprintf(r.log + r.n, sizeof r.log - r.n, fmt, a);
    if(r.log[r.n - 1] != '\n') r.log[r.n++] = '\n';
}
void keys_log(const char *fmt, ...) { va_list a; va_start(a, fmt); vlog(fmt, a); va_end(a); }
int SerialPort::printf(const char *fmt, ...) { va_list a; va_start(a, fmt); vlog(fmt, a); va_end(a); return 0; }

struct dm_t { ns_t end; uint32_t ack; };                        /* ack: what the answer to it says */
static std::vector<dm_t> dms;
static void dm_handled(const char *text)
{
    int i;
    if(sscanf(text, "dm %d", &i) == 1) res[run].handled[i] = (board_now() - dms[i].end) / 1e6;
}

static std::vector<lz_node_rt> nodes;
static lz_node_rt *node(uint32_t num, lz_net_t net)
{
    for(lz_node_rt &n : nodes) if(n.num == num) return &n;
    lz_node_rt n = {};
    n.num = num; n.net = net;
    nodes.push_back(n);
    return &nodes.back();
}
extern "C" {
int  lz_svc_nodes(const lz_node_rt **out) { *out = nodes.data(); return (int)nodes.size(); }
bool lz_svc_node_pubkey(uint32_t num, uint8_t out[32])
{
    for(lz_node_rt &n : nodes) if(n.num == num && n.has_key) { memcpy(out, n.pubkey, 32); return true; }
    return false;
}
bool lz_core_on_pubkey(uint32_t from, const uint8_t *pub)
{
    lz_node_rt *n = node(from, LZ_NET_MT);
    if(n->has_key) return !memcmp(n->pubkey, pub, 32);          /* the first one stays */
    n->has_key = true;
    memcpy(n->pubkey, pub, 32);
    keys_log("key of %x", from);
    return true;
}
void lz_core_on_nodeinfo(uint32_t from, const char *, const char *name, const char *, int, const char *, float)
{
    lz_node_rt *n = node(from, LZ_NET_MT);
    if(name) snprintf(n->name, sizeof n->name, "%s", name);
}
void lz_core_on_mc_node(const uint8_t *pub, const char *name, int, float)
{
    lz_node_rt *n = node((uint32_t)pub[0] << 24 | pub[1] << 16 | pub[2] << 8 | pub[3], LZ_NET_MC);
    n->has_key = true;
    memcpy(n->pubkey, pub, 32);
    snprintf(n->name, sizeof n->name, "%s", name);
    keys_log("node %s", name);
}
void lz_core_on_mesh_time(lz_net_t, const uint8_t *, uint32_t t) { keys_log("time %u", t); }
void lz_core_on_heard(uint32_t from, float) { keys_log("heard %x", from); }
void lz_core_on_tx_sent(uint32_t id) { if(id < 0x5000) keys_log("sent %x", id); }
void lz_core_on_mc_dm(const uint8_t *, const char *name, const char *text, float) { keys_log("%s: %s", name, text); dm_handled(text); }
void lz_core_on_mc_dm_self(const uint8_t *, const char *name, const char *text) { keys_log("to %s: %s", name, text); }
bool lz_store_load_mc_key(uint8_t *prv) { if(held & MC_KEY) return false; memcpy(prv, KEY, 32); return on; }
unsigned lz_store_held(void) { return held; }
void lz_backend_keys_again(void);
bool lz_backend_mc_advert_now(bool flood);
void lz_backend_mc_open(const char *name);
bool lz_backend_mc_dm(const char *name, const char *text);
bool lz_backend_mc_tune(float freq, float bw, int sf, int cr, int sync, char *why, int n);
}
void keys_text(uint32_t from, const char *text) { keys_log("%x: %s", from, text); dm_handled(text); }

/* ---- keys and signatures: they only have to be different, and take their time ---- */
static TaskHandle_t main_loop;
void board_keys(int ms)
{
    if(main_loop && xTaskGetCurrentTaskHandle() == main_loop) (keys_full() ? res[run].full_ms : res[run].keys_ms) += ms;
    if(ms) board_work(MS(ms));
}
void board_sign(uint8_t sig[64], const uint8_t *pub, const void *msg, size_t n, int ms)
{
    uint32_t h = 2166136261u;
    for(size_t i = 0; i < 32 + n; i++) h = (h ^ (i < 32 ? pub[i] : ((const uint8_t *)msg)[i - 32])) * 16777619u;
    for(int i = 0; i < 16; i++) { memcpy(sig + 4 * i, &h, 4); h = h * 1103515245 + 12345; }
    board_keys(ms);
}
static bool split;                              /* this tree asks for the secret and the packet separately */
bool lz_mtpki_secret(const uint8_t *peer, uint8_t key[32])
{
    split = true;
    for(int i = 0; i < 32; i++) key[i] = peer[i] ^ 0x5A;
    board_keys(34);
    return true;
}
static void mt_blob(const uint8_t *key, uint32_t id, const uint8_t *in, int n, uint8_t *out, uint8_t tag[8])
{
    uint32_t h = id;
    const uint8_t *plain = tag ? in : out;
    for(int i = 0; i < n; i++) out[i] = in[i] ^ key[i % 32] ^ (uint8_t)id;
    for(int i = 0; i < 32 + n; i++) h = (h ^ (i < 32 ? key[i] : plain[i - 32])) * 16777619u;
    for(int i = 0; tag && i < 8; i++) tag[i] = (uint8_t)(h >> i);
}
void lz_mtpki_init(void) {}
bool keys_for_presets;
bool lz_mtpki_ready(void) { return (on || keys_for_presets) && !(held & MT_KEY); }
const uint8_t *lz_mtpki_pubkey(void) { return KEY; }
int  lz_mtpki_encrypt(const uint8_t *k, uint32_t, uint32_t id, const uint8_t *plain, int n, uint8_t *out, int)
{
    uint8_t key[32];
    if(!split) { lz_mtpki_secret(k, key); split = false; k = key; }
    mt_blob(k, id, plain, n, out, out + n);
    memset(out + n + 8, 1, 4);
    return n + 12;
}
int  lz_mtpki_decrypt(const uint8_t *k, uint32_t, uint32_t id, const uint8_t *blob, int n, uint8_t *out, int)
{
    uint8_t key[32], again[251], tag[8];
    if(!split) { lz_mtpki_secret(k, key); split = false; k = key; }
    n -= 12;
    for(int i = 0; i < n; i++) out[i] = blob[i] ^ k[i % 32] ^ (uint8_t)id;
    mt_blob(k, id, out, n, again, tag);
    return memcmp(tag, blob + n, 8) ? -1 : n;
}

/* ---- the others and what they send ---- */
struct peer_t { uint8_t pub[32]; uint32_t num, ts; char name[12]; };
static peer_t mc[13], mt[7];                    /* mc[12] and mt[5] only hear from us */
struct key_packet_t { int net; std::string data; int dm; };         /* dm: its number, -1 = none */
typedef std::vector<key_packet_t> burst_t;

static key_packet_t advert(peer_t &p, int back = 0, bool bad = false)
{
    uint8_t f[160] = { MC_PAYLOAD_ADVERT << MC_TYPE_SHIFT | MC_ROUTE_FLOOD, 0 }, *b = f + 2, msg[68];
    uint32_t ts = back ? p.ts - back : ++p.ts;
    memcpy(b, p.pub, 32);
    memcpy(b + 32, &ts, 4);
    b[100] = MC_ADV_TYPE_CHAT | 0x80;
    int n = 1 + sprintf((char *)b + 101, "%s", p.name);
    memcpy(msg, b, 36);
    memcpy(msg + 36, b + 100, n);
    board_sign(b + 36, p.pub, msg, 36 + n, 0);
    b[60] ^= bad;
    return { 1, std::string((char *)f, 102 + n), -1 };
}
/* 'D' = a DM, 'R' = a response nobody asked for, 'P' = a path; to = 0: not for us */
static key_packet_t to_us(peer_t &p, char what, const uint8_t *ack = NULL, bool to = true)
{
    uint8_t f[200], s[32], a[4] = {};
    char text[100];
    key_packet_t k = { 1, "", -1 };
    mc_ed25519_dh(s, p.pub, KEY);
    int n;
    if(what == 'D') {
        snprintf(text, sizeof text, "dm %zu %.*s", dms.size(), rand() % 60, "............................................................");
        n = mc_dm_encode(f, sizeof f, s, KEY[0], p.pub[0], ++p.ts, MC_TXT_TYPE_PLAIN, 0, text, p.pub, a);
        k.dm = (int)dms.size();
        dms.push_back({ 0, *(uint32_t *)a });
    } else {                                    /* a path of no hops, and the ack it brings */
        uint8_t tag[4] = { 0, MC_PAYLOAD_ACK, ack ? ack[0] : (uint8_t)1, ack ? ack[1] : (uint8_t)2 };
        n = mc_response_encode(f, sizeof f, s, KEY[0], p.pub[0], *(uint32_t *)tag, ack ? ack + 2 : (const uint8_t *)"xy", 2);
        if(what == 'P') f[0] = MC_PAYLOAD_PATH << MC_TYPE_SHIFT | MC_ROUTE_FLOOD;
    }
    if(!to) f[2] ^= 0x80;
    k.data.assign((char *)f, n);
    return k;
}
/* an advert somebody changed: 'S' = only the signature, 'N' = time and name, below the old signature */
static key_packet_t forged(key_packet_t k, char what)
{
    if(what == 'S') k.data[2 + 60] ^= 1;
    else { k.data[2 + 33]++; k.data.replace(2 + 101, 4, "Fake"); }
    return k;
}
static key_packet_t copy(key_packet_t k)                /* another repeater's: one hop more */
{
    if(k.net) { k.data[1]++; k.data.insert(k.data.begin() + 2, (char)rand()); }
    k.dm = -1;
    return k;
}
static key_packet_t from_mt(peer_t &p, char what)   /* 'D' = a DM encrypted with the keys, 'N' = node info with its key, 'T' = to all */
{
    static uint32_t id = 0x9000;
    key_packet_t k = { 0, "", what == 'D' ? (int)dms.size() : -1 };
    mt_data_t d = {};
    mt_frame_t f = {};
    f.from = p.num; f.to = what == 'D' ? US : 0xFFFFFFFF; f.id = ++id; f.want_ack = what == 'D';
    f.channel_hash = what == 'D' ? 0 : mt_channel_hash();
    f.relay_node = mt_relay_id(p.num);
    d.portnum = what == 'N' ? MT_PORT_NODEINFO : MT_PORT_TEXT;
    d.has_bitfield = true;
    if(what == 'N') {
        d.plen = (uint8_t)sprintf((char *)d.payload, "\x12%c%s\x42\x20", (int)strlen(p.name), p.name);
        memcpy(d.payload + d.plen, p.pub, 32);
        d.plen += 32;
    } else d.plen = (uint8_t)sprintf((char *)d.payload, "%s %zu", what == 'D' ? "dm" : "text", dms.size());
    uint8_t plain[251], out[256];
    int n = mt_data_encode(plain, sizeof plain, &d);
    mt_header_write(out, &f);
    if(what == 'D') {
        uint8_t key[32];
        for(int i = 0; i < 32; i++) key[i] = p.pub[i] ^ 0x5A;
        mt_blob(key, f.id, plain, n, out + MT_HEADER_LEN, out + MT_HEADER_LEN + n);
        n += 12;
        dms.push_back({ 0, f.id });
    } else {
        mt_crypt(plain, n, f.from, f.id);
        memcpy(out + MT_HEADER_LEN, plain, n);
    }
    k.data.assign((char *)out, MT_HEADER_LEN + n);
    return k;
}
static key_packet_t public_text(void)
{
    static int i;
    uint8_t f[200];
    char text[30];
    snprintf(text, sizeof text, "text %d", i++);
    int n = mc_group_encode(f, sizeof f, MC_PUBLIC_SECRET, i, "Peer", text);
    return { 1, std::string((char *)f, n), -1 };
}

/* What comes in one go. DMs last: our answer must not fall into the next packet. */
static burst_t burst(int net)
{
    peer_t &p = net ? mc[rand() % 12] : mt[rand() % 5], &q = mc[rand() % 12];
    if(!net) switch(rand() % 5) {
        case 0:  return { from_mt(p, 'N'), from_mt(p, 'D') };
        case 1:  return { from_mt(p, 'T'), from_mt(p, 'N') };
        default: return { from_mt(p, 'D') };
    }
    key_packet_t a = advert(p);
    switch(rand() % 11) {
        case 0:  return { a, copy(a), copy(a) };
        case 1:  return { a, to_us(p, 'D') };
        case 2:  return { a, advert(q), copy(a), to_us(q, 'D') };
        case 3:  return { advert(p, 3), advert(q, 0, true), advert(q, 1, true), a };
        case 4:  return { to_us(p, 'R'), to_us(q, 'P'), public_text() };
        case 5:  return { to_us(q, 'D', NULL, false), to_us(p, 'D') };
        case 6:  { key_packet_t d = to_us(p, 'D'); return { d, copy(d) }; }
        case 7:  return { forged(a, 'S'), a, copy(a), forged(a, 'N') };
        default: return { to_us(q, 'D'), to_us(p, 'D') };
    }
}

/* ---- on the air, or with both networks on straight into the queue, as the hopper does ---- */
static struct plan_t { ns_t at; key_packet_t k; } todo[2000];
static int todo_n, todo_i, nets;
extern "C" bool inside_rx(int net, const void *data, int len);
extern "C" int  inside_lost(void);
extern "C" int  inside_waiting(void);
bool keys_full(void) { return inside_waiting() >= 12; }
static ns_t step_at[8];                         /* what the user does then; 0 = nothing (more) */
static peer_t *our_peer;

void keys_plan(int networks, ns_t end)
{
    on = true;
    nets = networks;
    for(int i = 0; i < 13; i++) {
        for(uint8_t &b : mc[i].pub) b = (uint8_t)rand();
        if(i % 3 == 1) mc[i].pub[0] = mc[i - 1].pub[0];         /* two nodes, one hash */
        sprintf(mc[i].name, "Peer%c", 'A' + i);
        mc[i].ts = 1000 * i + 10;
    }
    for(int i = 0; i < 7; i++) {
        for(uint8_t &b : mt[i].pub) b = (uint8_t)rand();
        mt[i].num = 0xAABB0010 + i;
        sprintf(mt[i].name, "Node%d", i);
    }
    ns_t t = MS(10000);
    for(int i = 0; t < end; i++) {
        burst_t b = burst(nets == 3 ? rand() % 3 > 0 : nets == 2);
        if(i == 0) b = { nets & 2 ? advert(mc[12]) : from_mt(mt[0], 'N') };
        if(i == 31 && nets & 1) b = { from_mt(mt[5], 'N') };
        if(i == 42 && nets & 1) b = { from_mt(mt[6], 'N') };
        if(i == 45 && nets & 1) b = { from_mt(mt[6], 'D') };    /* its first: takes a new secret */
        size_t many = nets != 3 ? 0 : i == 60 || i == 65 ? 16 : i % 8 == 7 ? 10 : 0;       /* 16: the queue is full */
        if(many == 16) b = { advert(mc[0]), advert(mc[1]), to_us(mc[1], 'D'), advert(mc[2]) };
        while(b.size() < many) for(key_packet_t &k : burst(1)) if(b.size() < many) b.push_back(k);
        for(key_packet_t &k : b) {
            ns_t sent = t;
            if(nets != 3) {
                radio_packet_t p = { t, 906.875f, 11, 250, 16, k.data };
                if(k.net) p = { t, 910.525f, 7, 62.5f, 32, k.data };
                board_radio.air.push_back(p);
                sent += radio_airtime(p);
                t = sent + MS(10 + rand() % 60);
            } else {
                todo[todo_n++] = { t, k };
                if(!many) t += MS(rand() % 90);
            }
            if(k.dm >= 0) dms[k.dm].end = sent;
            if(i == 45 && nets & 1) step_at[7] = sent + MS(25);
        }
        t += MS(3500 + rand() % 500);
        for(int k = 0; k < 4; k++) if(i == 20 + 10 * k) { step_at[k] = t - MS(3000); t += MS(4000); }
    }
    our_peer = &mc[12];
}

static double ms_of(ns_t t0) { return (board_now() - t0) / 1e6; }
void keys_run(ns_t now)
{
    main_loop = xTaskGetCurrentTaskHandle();
    while(todo_i < todo_n && todo[todo_i].at <= now) {
        const plan_t &p = todo[todo_i++];
        if(!inside_rx(p.k.net, p.k.data.data(), (int)p.k.data.size())) keys_log("LOST");
    }
    for(int i = 0; i < 8; i++) {
        if(!step_at[i] || now < step_at[i]) continue;
        step_at[i] = 0;
        if(i != 7) keys_log("step %d", i);                      /* 7 comes while a packet waits, or right after it */
        uint8_t ack[4];
        char why[100];
        ns_t t0 = board_now();
        if(i == 0 && nets & 2) {                                /* a chat is opened, half a second later something is sent, */
            lz_backend_mc_open(our_peer->name);
            step_at[5] = now + MS(500);
        } else if(i == 5) {
            lz_backend_mc_dm(our_peer->name, "from us");
            res[run].call = std::max(res[run].call, ms_of(t0));
            step_at[6] = now + MS(1500);
        } else if(i == 6) {                                     /* and its receipt comes with a path */
            mc_dm_ack4(ack, 0, 0, "from us", KEY);
            key_packet_t k = to_us(*our_peer, 'P', ack);
            if(nets == 3) { inside_rx(1, k.data.data(), (int)k.data.size()); continue; }
            radio_packet_t p = { now + MS(5), 910.525f, 7, 62.5f, 32, k.data };
            auto &air = board_radio.air;
            air.insert(std::find_if(air.begin(), air.end(), [&](const radio_packet_t &x) { return x.start > p.start; }), p);
        } else if(i == 1 && nets & 1) {                         /* a message to a node whose key comes later */
            lz_mt_packet_t p = {};
            p.to = mt[5].num; p.from = US; p.id = 0x4321; p.portnum = 1; p.hop_limit = 3; p.want_ack = true;
            p.plen = (uint8_t)sprintf((char *)p.payload, "from us");
            lz_backend_send(&p);
            res[run].call = std::max(res[run].call, ms_of(t0));
        } else if(i == 7) {                                     /* a long message while the DM before it waits: the ack goes first */
            lz_mt_packet_t p = {};
            p.to = 0xFFFFFFFF; p.from = US; p.id = 0x4322; p.portnum = 1; p.hop_limit = 3; p.plen = 200;
            memset(p.payload, 'x', p.plen);
            lz_backend_send(&p);
        } else if(i == 2 && nets == 3) {                        /* a DM, and in the same moment MeshCore is switched off */
            key_packet_t k = to_us(mc[11], 'D');
            dms[k.dm].end = now;
            inside_rx(1, k.data.data(), (int)k.data.size());
            lz_backend_loop();
            lz_backend_set_networks(true, false);
            step_at[4] = now + MS(1500);
        } else if(i == 4) {
            for(const radio_packet_t &p : board_radio.sent) if(p.sf == 7 && p.start > now - MS(1200)) keys_log("SENT ON A NETWORK THAT IS OFF");
            lz_backend_set_networks(true, true);
        } else if(i == 3 && nets == 3) {                        /* the same with `rf mc` */
            key_packet_t k = to_us(mc[10], 'D');
            dms[k.dm].end = now;
            inside_rx(1, k.data.data(), (int)k.data.size());
            lz_backend_loop();
            lz_backend_mc_tune(915.0f, 62.5f, 7, 5, -1, why, sizeof why);
        }
    }
}

/* ---- Our name and keys are on a card that fails. Nobody may hear of another name or key
 * from us, and once they can be read all is as ever. ---- */
static int held_step, held_early, held_asked;
void held_plan(void)
{
    on = true;
    held = NAME | MC_KEY | MT_KEY;
    for(uint8_t &b : mc[0].pub) b = (uint8_t)rand();
    strcpy(mc[0].name, "PeerA");
}
static void frames_with_name(int n[2])
{
    n[0] = n[1] = 0;
    for(const radio_packet_t &s : board_radio.sent) {
        const uint8_t *d = (const uint8_t *)s.data.data();
        mt_frame_t f;
        mt_data_t m;
        mc_pkt_t p;
        if(s.sf == 7) n[1] += mc_parse(d, (int)s.data.size(), &p) && p.payload_type == MC_PAYLOAD_ADVERT;
        else if(mt_header_read(d, (int)s.data.size(), &f)) {
            mt_crypt(f.payload, f.plen, f.from, f.id);
            n[0] += mt_data_decode(f.payload, f.plen, &m) && m.portnum == MT_PORT_NODEINFO;
        }
    }
}
void held_run(ns_t now)
{
    static const int AT[] = { 8000, 12000, 20000, 32000 };
    if(held_step == 4 || now < MS(AT[held_step])) return;
    key_packet_t k = { 1, "", -1 };
    int n[2];
    switch(held_step++) {
        case 0:
            k = advert(mc[0]);
            inside_rx(1, k.data.data(), (int)k.data.size());
            k = to_us(mc[0], 'D');
            k.data[2] = 0;                      /* for a key that begins with 0, as ours seems to, while it is missing */
            break;
        case 1: held_asked += lz_backend_mc_advert_now(true); return;
        case 2:
            held = NAME;
            lz_backend_keys_again();
            held_asked += lz_backend_mc_advert_now(true);
            k = to_us(mc[0], 'D');
            break;
        case 3:
            frames_with_name(n);
            held_early = n[0] + n[1];
            held = 0;
            return;
    }
    inside_rx(1, k.data.data(), (int)k.data.size());
}
bool held_judge(void)
{
    extern int inside_no_key;
    int n[2];
    frames_with_name(n);
    bool opened = res[run].handled[1] >= 0;
    printf("%-34s our name went out %d times too early (asked: %d), then %d and %d times; %d secrets without our key; the message then %s\n", "",
           held_early, held_asked, n[0] - held_early, n[1], inside_no_key, opened ? "opened" : "NOT OPENED");
    return !held_early && !held_asked && n[0] && n[1] && !inside_no_key && opened;
}

/* ---- the verdict ---- */
void keys_start(void) { res = (result_t *)mmap(NULL, 2 * sizeof *res, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0); }
void keys_which(int with_task)
{
    run = with_task;
    memset(&res[run], 0, sizeof res[run]);
    board_no_task = with_task ? NULL : "lz_keys";
    for(double &d : res[run].handled) d = -1;
    for(double &d : res[run].acked) d = -1;
}
void keys_finish(ns_t worst_call)               /* of one run */
{
    result_t &r = res[run];
    r.nets = nets;
    r.loop = worst_call / 1e6;
    if(inside_lost()) keys_log("LOST in the queue");
    for(const radio_packet_t &s : board_radio.sent) {
        const uint8_t *d = (const uint8_t *)s.data.data();
        uint32_t ack = 0;
        mt_frame_t f;
        mt_data_t m;
        mc_pkt_t p;
        if(s.sf == 11) {
            if(!mt_header_read(d, (int)s.data.size(), &f) || f.channel_hash != mt_channel_hash()) continue;
            mt_crypt(f.payload, f.plen, f.from, f.id);
            if(mt_data_decode(f.payload, f.plen, &m) && m.portnum == MT_PORT_ROUTING) ack = m.request_id;
        } else if(mc_parse(d, (int)s.data.size(), &p)) {
            if(p.payload_type == MC_PAYLOAD_ACK) memcpy(&ack, p.payload, 4);
            if(p.payload_type == MC_PAYLOAD_ADVERT) {           /* ours: is the signature right? */
                uint8_t msg[68], sig[64];
                memcpy(msg, p.payload, 36);
                memcpy(msg + 36, p.payload + 100, p.payload_len - 100);
                board_sign(sig, p.payload, msg, p.payload_len - 64, 0);
                keys_log("our advert: signature %s", memcmp(sig, p.payload + 36, 64) ? "WRONG" : "right");
            }
        }
        for(size_t i = 0; ack && i < dms.size(); i++)
            if(dms[i].ack == ack && r.acked[i] < 0) r.acked[i] = (s.start - dms[i].end) / 1e6;
    }
}
bool keys_judge(void)                           /* of both */
{
    const result_t &a = res[0], &b = res[1];
    unsigned h = 0;
    int lines = 0, n = 0, acks = 0;
    for(const char *p = a.log; *p; p++) { h = h * 31 + (uint8_t)*p; lines += *p == '\n'; }
    bool same = !strcmp(a.log, b.log), ok = same && !strstr(a.log, "LOST") && !strstr(a.log, "WRONG") && !strstr(a.log, "IS OFF") && !strstr(a.log, "Fake");
    double later = 0, ack_later = 0, ack_sum = 0;
    for(int i = 0; i < 500; i++) {
        if((a.handled[i] < 0) != (b.handled[i] < 0)) ok = false;
        if(b.acked[i] >= 0 && b.acked[i] < b.handled[i]) ok = false;      /* never before it is kept: we may be switched off */
        if(a.handled[i] >= 0) { n++; later = std::max(later, b.handled[i] - a.handled[i]); }
        if(a.nets != 3 && (a.acked[i] < 0) != (b.acked[i] < 0)) ok = false;
        if(a.acked[i] >= 0 && b.acked[i] >= 0) { acks++; ack_later = std::max(ack_later, b.acked[i] - a.acked[i]); ack_sum += b.acked[i] - a.acked[i]; }
    }
    printf("%-34s %d events, %s with and without the key task (sum %08x)\n", "", lines, same ? "the same" : "NOT the same", h);
    if(!same) {
        int i = 0, from;
        while(a.log[i] == b.log[i]) i++;
        for(from = i; from && a.log[from - 1] != '\n'; from--) {}
        printf("%-34s without: %.*s\n%-34s with:    %.*s\n", "", (int)strcspn(a.log + from, "\n"), a.log + from, "", (int)strcspn(b.log + from, "\n"), b.log + from);
    }
    printf("%-34s messages %d, handled at most %.0f ms later with it; acks %d, at most %.0f ms later, %.0f on average\n", "", n, later, acks, ack_later, acks ? ack_sum / acks : 0);
    printf("%-34s longest call of the driver %.1f ms (without it %.1f), to send %.1f ms (%.1f)\n", "", b.loop, a.loop, b.call, a.call);
    printf("%-34s the main loop spent %d ms on keys and signatures (%d), and %d with a full queue\n", "", b.keys_ms, a.keys_ms, b.full_ms);
    if(getenv("KEYS_LOG")) puts(b.log);
    /* with both networks on, where the hopper is then makes a difference of up to a round */
    return ok && n > 20 && later <= 100 && ack_later <= (a.nets == 3 ? 200 : 100) && ack_sum <= 20 * acks && !b.keys_ms && b.loop < 15 && b.call < 1 && (a.nets != 3 || b.full_ms);
}

/* ---- what we send ourselves, with path IDs of 1, 2 and 3 bytes ---- */
extern "C" {
bool lz_backend_mc_send_public(const char *text);
bool lz_backend_mc_advert_now(bool flood);
bool lz_backend_mc_login(const char *name, const char *password);
bool lz_backend_mc_cli(const char *name, const char *command);
int  lz_backend_mc_selftest(char *buf, int n);
}
static size_t before[4];                        /* so many packets were sent when each of them began */
void paths_plan(void)
{
    keys_plan(3, 0);                            /* only the others and our key */
    lz_core_on_mc_node(mc[0].pub, mc[0].name, MC_ADV_TYPE_REPEATER, 0);
}
void paths_run(ns_t now)
{
    static int step;
    if(step == 12 || now < MS(12000 + 4000 * step)) return;
    const char *peer = mc[0].name;
    const uint8_t login_ok[4] = { (uint8_t)step };          /* each answer is another one */
    switch(step % 4) {
        case 0:
            before[step / 4] = board_radio.sent.size();
            lz_backend_set_mc_path(step / 4);
            lz_backend_mc_send_public("to all");
            lz_backend_mc_advert_now(true);
            lz_backend_mc_advert_now(false);
            break;
        case 1:
            lz_backend_mc_dm(peer, "to you");
            lz_backend_mc_login(peer, "password");
            lz_backend_request_nodeinfo(0xAABB0001);        /* on Meshtastic, where these are the first bytes: no path there */
            break;
        case 2:                                 /* we are in, and it writes to us */
            for(char w : { 'R', 'D' }) { key_packet_t k = to_us(mc[0], w, login_ok); inside_rx(1, k.data.data(), (int)k.data.size()); }
            break;
        case 3: lz_backend_mc_cli(peer, "ver"); break;
    }
    if(++step == 12) before[3] = (size_t)-1;
}
bool paths_finish(void)
{
    /* header and path byte: to all, our advert, the same for neighbours only, DM, login, ack, console */
    static const char *const MUST[3] = { " 1500 1100 1200 0900 1d00 0d00 0900", " 1540 1140 1200 0940 1d40 0d40 0940", " 1580 1180 1200 0980 1d80 0d80 0980" };
    bool ok = true;
    for(int i = 0; i < 3; i++) {
        char did[300] = "", b[200];
        int asked = 0;
        for(size_t k = before[i]; k < std::min(before[i + 1], board_radio.sent.size()) && strlen(did) < 290; k++) {
            const std::string &d = board_radio.sent[k].data;
            if(board_radio.sent[k].sf == 11) asked += !d.compare(0, 4, "\x01\0\xBB\xAA", 4);
            else sprintf(did + strlen(did), " %02x%02x", (uint8_t)d[0], (uint8_t)d[1]);
        }
        lz_backend_set_mc_path(i);
        lz_backend_mc_selftest(b, sizeof b);
        bool same = !strcmp(did, MUST[i]) && asked == 1, valid = strstr(b, "=VALID") != NULL;
        printf("%-34s IDs of %d: sent%s, to a node on Meshtastic %d%s, `mc test` %s\n", "", i + 1, did, asked, same ? "" : ": WRONG", valid ? "valid" : b);
        ok &= same && valid;
    }
    return ok;
}
