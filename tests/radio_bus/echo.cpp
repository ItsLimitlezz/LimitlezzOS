/* Neighbours repeat what we send, so our packets come back. Does the driver know them again, tell
 * who repeated them, count them for `rf`, and write one line into the error log when nobody
 * repeats them any more, though packets of others are repeated? What the neighbours send goes
 * straight into its queue, as from the hopper, so that nothing is missed. */
#include "keys.h"
#include <set>
#include <stdarg.h>
#include "services/mcproto.h"
#include "services/mesh.h"
#include "services/mtproto.h"

extern "C" bool inside_rx(int net, const void *data, int len);
extern "C" bool lz_backend_mc_send_public(const char *text);
extern "C" int  lz_backend_tdm_info(char *buf, int n);
extern "C" void lz_backend_rf_reset(void);
extern "C" bool lz_backend_mc_advert_now(bool flood);

static const char *const NET[2] = { "Meshtastic", "MeshCore" };
static const uint8_t NEAR = 0x21, FAR = 0x42, THIRD = 0x63, NAMESAKE = 0x55;       /* repeaters */
static const uint32_t US = 0x11223344;          /* lz_svc_identity() */
static const ns_t STEP = MS(10000);

static int nets;                                /* 1 = Meshtastic, 2 = MeshCore, 3 = both */
static int bad;
static std::set<std::string> ours[2], repeated[2];              /* packets of ours to be repeated, and those that were */
static std::vector<std::pair<uint32_t, uint32_t>> echoes;       /* what the driver says came back: packet, repeater */
static uint32_t shown[60];                                      /* the packets of our MeshCore messages */
static int alarms[2], to_one;
static struct { ns_t at; int net; std::string data; } coming[4000];
static int coming_n;

static void wrong(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    printf("%-34s WRONG after %.0f s: ", "", board_now() / 1e9);
    vprintf(fmt, a);
    va_end(a);
    puts("");
    bad++;
}

/* ---- what the driver tells the rest of the firmware ---- */
extern "C" void lz_core_on_echo(uint32_t id, uint32_t relay) { echoes.push_back({ id, relay }); }
int echo_by(uint32_t id)
{
    std::set<uint32_t> by;
    for(auto &e : echoes) if(e.first == id) by.insert(e.second);
    return (int)by.size();
}
void echo_shown(const char *text, uint32_t id)
{
    int k;
    if(sscanf(text, "from us %d", &k) == 1) shown[k] = id;
}
void echo_alarm(const char *line)
{
    if(!nets) return;                           /* another scenario */
    if(!strstr(line, "repeated none of our last 8 packets")) wrong("in the error log: %s", line);
    alarms[strstr(line, NET[1]) != NULL]++;
}

/* ---- the neighbours ---- */
static std::string repeat(int net, std::string f, uint8_t relay)        /* as this one sends it on */
{
    if(!net) { f[12]--; f[15] = (char)relay; return f; }
    int size = (uint8_t)f[1] / 64 + 1;          /* so much of its key it adds; only the last byte differs */
    const char key[3] = { 0x71, 0x17, (char)relay };
    f.insert(2 + (f[1] & 63) * size, key + 3 - size, size);
    f[1]++;
    return f;
}
static void soon(ns_t at, int net, const std::string &data) { if(coming_n < 4000) coming[coming_n++] = { at, net, data }; }

/* a packet of somebody else, straight from its sender or by way of a repeater */
static void other(int net, ns_t at, bool by_way, const char *who = "Peer", const char *text = "from somebody else")
{
    static uint32_t n;
    uint8_t f[256];
    int len = net ? mc_group_encode(f, sizeof f, MC_PUBLIC_SECRET, 1700000000 + ++n, who, text)
                  : mt_build_text(f, sizeof f, 0xAABBCC01, 0xFFFFFFFF, 0x9000 + ++n, 0, false, text);
    std::string d((char *)f, len);
    if(net && by_way) d = repeat(1, d, who[0] == 'T' ? NAMESAKE : NEAR);
    if(!net && by_way) { d[12] = 3 << 5; d[15] = (char)NEAR; }          /* three hops, and none left: we need not relay it */
    soon(at, net, d);
}
/* nobody has to repeat this: an ack, an advert to our neighbours */
static bool is_to_one(int net, const std::string &data)
{
    mt_frame_t f;
    mt_data_t d;
    if(net) return (data[0] & MC_ROUTE_MASK) == MC_ROUTE_DIRECT;
    if(!mt_header_read((const uint8_t *)data.data(), (int)data.size(), &f)) return false;
    mt_crypt(f.payload, f.plen, f.from, f.id);
    return mt_data_decode(f.payload, f.plen, &d) && d.portnum == MT_PORT_ROUTING;
}
/* somebody writes to us, and wants an ack */
static void dm(ns_t at)
{
    uint8_t f[100];
    soon(at, 0, std::string((char *)f, mt_build_text(f, sizeof f, 0xAABBCC01, US, 0x8888, 3, true, "to you")));
}
/* the node we wrote to answers packet `id` */
static void answer(ns_t at, uint32_t id)
{
    mt_data_t d = {};
    mt_frame_t f = {};
    uint8_t plain[60], out[80];
    f.from = 0xAABBCC01; f.to = US; f.id = 0x8000 + id; f.channel_hash = mt_channel_hash();
    d.portnum = MT_PORT_ROUTING; d.request_id = id; d.has_bitfield = true;
    int n = mt_data_encode(plain, sizeof plain, &d);
    mt_crypt(plain, n, f.from, f.id);
    mt_header_write(out, &f);
    memcpy(out + MT_HEADER_LEN, plain, n);
    soon(at, 0, std::string((char *)out, MT_HEADER_LEN + n));
}

/* ---- what happens, in steps of ten seconds ---- */
enum { SAY = 1, REPEAT = 2, STALL = 4, LONG = 8, NAME = 16, DIRECT = 32, OTHERS = 64, ANSWER = 128, ONE = 256 };
static int plan(int k)
{
    if(k < 0)   return REPEAT;                  /* what the firmware sends by itself */
    if(k == 0)  return SAY | REPEAT;
    if(k == 1)  return SAY | REPEAT | STALL | NAME;
    if(k == 2)  return SAY | REPEAT | LONG;
    if(k <= 10) return SAY | DIRECT;            /* nobody repeats these eight; others are heard, but nobody repeats them either */
    if(k <= 14) return DIRECT;
    if(k == 15) return DIRECT | ONE;            /* these are not for everybody */
    if(k == 16) return OTHERS;                  /* now they are: the first line */
    if(k <= 18) return SAY | OTHERS;            /* no second one */
    if(k == 19) return SAY | OTHERS | REPEAT;
    if(k <= 26) return SAY | OTHERS;            /* seven */
    if(k == 27) return SAY | OTHERS | ANSWER;
    if(k <= 34) return SAY | OTHERS;            /* seven more */
    if(k <= 38) return OTHERS;
    if(k == 39) return SAY | OTHERS;            /* the eighth: the second line */
    return OTHERS;
}
static const struct { int step, alarms; } DUE[] = { { 16, 0 }, { 17, 1 }, { 42, 1 }, { 45, 2 } };        /* 42: it may still come */

/* in every pass of the main loop */
void echo_run(int networks, ns_t now)
{
    static size_t seen;                         /* so much of board_radio.sent the neighbours have dealt with */
    static int step = -1;
    nets = networks;
    for(; seen < board_radio.sent.size(); seen++) {
        radio_packet_t p = board_radio.sent[seen];
        int net = p.sf == 7, pl = plan(step);
        std::string id = net ? p.data.substr(2) : p.data.substr(0, 12);
        ns_t end = p.start + radio_airtime(p);
        if(is_to_one(net, p.data)) { to_one++; continue; }
        ours[net].insert(id);
        if(pl & ANSWER && !net) answer(end + MS(500), 0x7000 + step);
        if(!(pl & REPEAT) && !(pl & ANSWER && net)) continue;
        repeated[net].insert(id);
        std::string near = repeat(net, p.data, NEAR), far = repeat(net, p.data, FAR);
        mc_pkt_t m;                             /* one more repeats the second part only */
        mc_group_msg_t g;
        if(net && mc_parse((const uint8_t *)p.data.data(), (int)p.data.size(), &m) && mc_group_decode(&m, MC_PUBLIC_SECRET, &g) && !strncmp(g.text, "(2/2)", 5))
            soon(end + MS(2100), net, repeat(net, p.data, THIRD));
        /* the loop stands still from here until the first copy is in: which one does it look at first? */
        if(pl & STALL) { board_sleep_until(end + MS(300)); inside_rx(net, near.data(), (int)near.size()); }
        else soon(end + MS(300), net, near);
        soon(end + MS(900), net, far);
        soon(end + MS(1500), net, net ? repeat(net, far, NEAR) : near);        /* the first one again, once more round */
    }
    for(int i = 0; i < coming_n; i++) {
        if(!coming[i].at || coming[i].at > board_now()) continue;
        inside_rx(coming[i].net, coming[i].data.data(), (int)coming[i].data.size());
        coming[i].at = 0;
    }
    int k = now < STEP ? -1 : (int)(now / STEP) - 1;
    if(k == step) return;
    step = k;
    for(int net = 0; net < 2; net++) {
        if(!(nets & 1 << net)) continue;
        for(const auto &d : DUE) if(d.step == k && alarms[net] != d.alarms) wrong("%s: %d lines in the error log, not %d", NET[net], alarms[net], d.alarms);
        for(int i = 0; i < 10 && plan(k) & (DIRECT | OTHERS); i++) other(net, now + MS(1000 * i + 300 * net), plan(k) & OTHERS);
        if(plan(k) & ONE) { if(net) lz_backend_mc_advert_now(false); else dm(now + MS(500)); }
        if(!(plan(k) & SAY)) continue;
        if(net && k <= 2) lz_backend_set_mc_path(k);        /* IDs of 1, 2 and then 3 bytes in the path */
        if(net && k == 2) lz_backend_mc_advert_now(true);
        char text[200];
        int n = snprintf(text, sizeof text, "from us %d", k);
        if(plan(k) & LONG) for(; n < 170; n++) { text[n] = '.'; text[n + 1] = 0; }
        if(net) lz_backend_mc_send_public(text);
        else {
            lz_mt_packet_t p = {};
            p.to = 0xFFFFFFFF; p.from = US; p.id = 0x7000 + k; p.portnum = 1; p.hop_limit = 3;
            p.plen = (uint8_t)strlen(strcpy((char *)p.payload, text));
            lz_backend_send(&p);
        }
        if(plan(k) & NAME) other(net, now + MS(5000), true, "Test", text);     /* our name, our words, but not our packet */
    }
}

/* ---- the verdict ---- */
bool echo_finish(void)
{
    static char b[5000];
    for(int net = 0; net < 2; net++) {
        if(!(nets & 1 << net)) continue;
        for(int k = 0; k < 3; k++) {
            uint32_t id = net ? shown[k] : 0x7000 + k, key = net ? 0x711700 & ((1 << 8 * (k + 1)) - 1) : 0;
            char by[60] = "", must[60];
            for(auto &e : echoes) if(e.first == id && strlen(by) < 50) sprintf(by + strlen(by), " %02x", e.second);
            sprintf(must, " %02x %02x %02x", key | NEAR, key | FAR, key | NEAR);
            if(net && k == 2) sprintf(must + strlen(must), " %02x", key | THIRD);
            if(!id || strcmp(by, must)) wrong("%s: message %d was repeated by%s, not by%s", NET[net], k, *by ? by : " nobody", must);
        }
        printf("%-34s %s: %zu packets of ours, %zu repeated; lines in the error log %d\n", "", NET[net], ours[net].size(), repeated[net].size(), alarms[net]);
    }
    if(to_one != (nets == 3 ? 2 : 1)) wrong("%d packets went to one node or to neighbours only", to_one);
    for(auto &e : echoes) if((e.second & 0xFF) == NAMESAKE) wrong("the packet of somebody with our name counts as ours");
    unsigned n[4] = { 99, 99, 99, 99 }, by = 0;
    lz_backend_tdm_info(b, sizeof b);
    const char *p = strstr(b, "\nour own packets "), *a = strstr(b, "\nlast MeshCore advert ");
    printf("%-34s %.*s\n", "", p ? (int)strcspn(p + 1, "\n") : 30, p ? p + 1 : "`rf` says nothing about it");
    if(!p || sscanf(p, "\nour own packets repeated by others: Meshtastic %u of %u, MeshCore %u of %u", n, n + 1, n + 2, n + 3) != 4 ||
       n[0] != repeated[0].size() || n[1] != ours[0].size() || n[2] != repeated[1].size() || n[3] != ours[1].size()) wrong("that is not right");
    if(nets & 2 && (!a || !(a = strstr(a, "repeated by ")) || sscanf(a, "repeated by %u", &by) != 1 || by != 2)) wrong("the advert: repeated by %u, not 2", by);
    /* a copy that comes after `rf reset` is still ours, but does not count */
    lz_backend_rf_reset();
    size_t was = echoes.size();
    for(int net = 0; net < 2; net++) {
        if(!(nets & 1 << net)) continue;
        std::string f;
        for(const radio_packet_t &s : board_radio.sent) if((s.sf == 7) == net) f = s.data;          /* our last one */
        f = repeat(net, f, THIRD);
        inside_rx(net, f.data(), (int)f.size());
        for(int i = 0; i < 20; i++) { lz_backend_loop(); delay(5); }
        was++;
    }
    lz_backend_tdm_info(b, sizeof b);
    if(echoes.size() != was || !strstr(b, "Meshtastic 0 of 0, MeshCore 0 of 0")) wrong("after `rf reset`");
    return !bad;
}
