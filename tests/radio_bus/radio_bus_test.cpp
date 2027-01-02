/* Does anything ever reach the radio that was not meant for it? How many packets does it
 * hear while others use the bus? And what does the user notice when it hangs?
 *
 * The radio driver of the firmware, with the real RadioLib, on a simulated board: other
 * tasks send pixels and write the card on the same bus while packets come in and go out.
 *     tests/radio_bus/run.sh [source tree] [scenario [seconds]]
 * runs every scenario in a process of its own, also against an older source tree. With
 * `seconds` it runs that long and the networks are as busy as they are on the air; the
 * traffic is the same for every tree. */
#include "keys.h"
#include <algorithm>
#include <sys/wait.h>
#include <unistd.h>
#include "services/mesh.h"
#include "services/mtproto.h"
#include "services/mcproto.h"
#include "services/debug_trace.h"

/* ---- what the others send ---- */
struct packet_t { ns_t start, end, spare; bool heard; };    /* spare: so late it can still be picked up */
static std::vector<packet_t> packets[2];        /* Meshtastic, MeshCore */

/* how many symbols of its preamble the SX1262 of a T-Deck needed to report a packet, on 23 December
 * 2026. One in 25 Meshtastic packets was an odd one. (Those under 2.5 symbols, as many again, are not in here.) */
static const float NEED_MT[] = { 2.5f, 2.5f, 2.5f, 2.75f, 2.75f, 2.75f, 2.75f, 2.75f, 2.75f, 3, 3, 3, 3, 3, 3, 3, 3, 3.25f, 3.5f, 3.5f, 3.5f, 3.75f, 4, 5, 9.5f };
static const float NEED_MC[] = { 2.5f, 2.5f, 2.5f, 2.75f, 2.75f, 2.75f, 2.75f, 2.75f, 2.75f, 2.75f, 2.75f, 2.75f, 2.75f, 2.75f, 3, 3, 3, 3, 3, 3, 4.5f };

static bool as_measured;

static void traffic_add(int net, ns_t t, int fill)
{
    uint8_t f[256];
    char text[160];
    int i = (int)packets[net].size();
    snprintf(text, sizeof text, "packet number %d %.*s", i, fill,
             "....................................................................................................");
    radio_packet_t p = { t, 906.875f, 11, 250, 16, "" };
    if(net) p = { t, 910.525f, 7, 62.5f, 32, "" };
    if(as_measured) {
        if(net && i % 2) p.preamble = 16;           /* as older MeshCore versions send it: 21 packets of 42 */
        p.need = net ? NEED_MC[i * 5 % (sizeof NEED_MC / sizeof *NEED_MC)] : NEED_MT[i * 7 % (sizeof NEED_MT / sizeof *NEED_MT)];
    }
    int n = net ? mc_group_encode(f, sizeof f, MC_PUBLIC_SECRET, 1700000000 + i, "Peer", text)
                : mt_build_text(f, sizeof f, 0xAABBCC00 + i % 7, 0xFFFFFFFF, 0x1000 + i, i % 3 ? 3 : 0, false, text);
    p.data.assign((char *)f, n);
    board_radio.air.push_back(p);
    packets[net].push_back({ t, t + radio_airtime(p), (ns_t)((p.preamble - p.need) * (1 << p.sf) / p.khz * 1e6), false });
}
/* a packet every two seconds or so, one network after the other */
static void traffic_dense(bool mt, bool mc, ns_t end)
{
    ns_t t = MS(1500);
    for(int i = 0; t < end; i++) {
        int net = !mt || (mc && i % 3);
        traffic_add(net, t, 0);
        t = packets[net].back().end + MS(1500 + rand() % 1000);     /* room for us to relay it */
    }
}
/* each network by itself, at random moments */
static void traffic_real(ns_t end)
{
    static const double PER_HOUR[2] = { 140, 600 };
    for(int net = 0; net < 2; net++)
        for(ns_t t = MS(1500);; t = packets[net].back().end) {
            t += MS(20 - 3600e3 / PER_HOUR[net] * log((1 + rand() % 9999) / 1e4));
            if(t > end) break;
            traffic_add(net, t, rand() % 100);
        }
    std::sort(board_radio.air.begin(), board_radio.air.end(),
              [](const radio_packet_t &a, const radio_packet_t &b) { return a.start < b.start; });
}
static void heard(int net, const char *text)
{
    presets_text(text);
    const char *p = strstr(text, "number ");
    if(p) packets[net][atoi(p + 7)].heard = true;
}
/* packets from..to that we could have heard, because we did not send ourselves meanwhile */
static void count(int net, ns_t from, ns_t to, int *could, int *did, int *all)
{
    *could = *did = *all = 0;
    for(const packet_t &p : packets[net]) {
        if(p.start < from || p.start >= to) continue;
        bool free = true;
        for(const radio_packet_t &s : board_radio.sent)
            if(s.start < p.end && s.start + radio_airtime(s) > p.start + p.spare) free = false;
        ++*all;
        *could += free;
        *did += p.heard;
    }
}

/* ---- the firmware around the driver ---- */
/* inside.cpp: the windows for these packets; what we should hear with them, and with slots, in % */
struct inside_windows_t { float ms[2], hop[2], slots[2], whole, cut; };
extern "C" {
const lz_identity_t *lz_svc_identity(void)
{
    static const lz_identity_t us = { 0x11223344, "!11223344", "Test", "TST" };
    return &us;
}
void lz_core_on_text(uint32_t from, uint32_t, const char *text, int, float) { heard(0, text); keys_text(from, text); }
static void chan_heard(uint32_t chan, const char *text);
void lz_core_on_channel_text(uint32_t chan, uint32_t from, uint32_t, const char *text, int, float) { chan_heard(chan, text); heard(0, text); keys_text(from, text); }
void lz_core_on_mc_channel_text(const char *, const char *text, float) { heard(1, text); keys_text(0, text); }
void lz_backend_rf_wake(bool on);
extern int rf_wake_missing;
int  lz_backend_tdm_info(char *buf, int n);
int  lz_backend_rf_dump(char *buf, int n);
bool lz_backend_rf_agc_now(void);
void lz_backend_rf_ndet(float sym);
void lz_backend_rf_cad(bool on);
bool lz_backend_mc_send_public(const char *text);
bool lz_backend_mc_tune(float freq, float bw, int sf, int cr, int sync, char *why, int n);
void inside_mc_freq(float mhz);
bool inside_learn(const float *mt, int n, const float *mc, int m, int cut, inside_windows_t *w);
void inside_judge(int *minutes, int times);
float inside_slow(void);
float inside_search(int sf, float bw, int *count);
bool inside_restart(void);
int  inside_measured(int net);
void inside_catch(float mt, float mc, inside_windows_t *w);
/* what it says about our own frame */
static struct { ns_t at; unsigned failed, counted, fell; bool measured; } own;
void lz_core_on_tx_failed(uint32_t id) { own.failed++; presets_failed(id); keys_log("not sent %x", id); }
void core_shows(const char *text, uint32_t id) { own.failed += !strncmp(text, "[not sent]", 10); echo_shown(text, id); }
void lz_dbg_log(uint32_t cat, const char *, const char *fmt, ...)
{
    own.counted += strstr(fmt, "tx failed") != NULL;
    own.fell += strstr(fmt, "using slots") != NULL;
    char line[200];
    va_list a;
    va_start(a, fmt);
    vsnprintf(line, sizeof line, fmt, a);
    va_end(a);
    if(cat == LZ_DBG_ERR) echo_alarm(line);
}
}

extern "C" uint32_t lz_tick_ms(void) { return millis(); }
void trace_run(ns_t now);                       /* trace.cpp */
bool trace_judge(void);

/* ---- scenarios ---- */
enum { TASK = 1, LOOP = 2, CARD = 4, ALL = TASK | CARD, MESHTASTIC = 8, MESHCORE = 16, BOTH = MESHTASTIC | MESHCORE,
       ABSENT = 32, WAKE = 64, NAP = 128, HOP = 256, RESTART = 512, NOCAD = 1024, BAND = 2048, NONSENSE = 4096, SLOW = 8192,
       KEYS = 16384, DEC23 = 32768, ECHO = 65536, PATHS = 131072, HELD = 262144, CHANNELS = 524288,
       PRESETS = 1048576, TRACE = 2097152, PLACE = 4194304, FLOOD = 8388608 };
static int  scene_no, what;                     /* what: the flags of this one */

/* ---- the others on the bus: a list scrolls at 45.6 frames per second, as measured ---- */
static uint8_t px[30720];                       /* a dark screen: mostly zeros */
static const ns_t FRAME = US(21900);

/* LZ_DISP_TASK 1: a task of its own sends 16 columns at a time, in step with the panel: a
 * list below a header, 200 rows. Or whole columns: those fill their time, and the main loop,
 * less important, waits for the bus until the frame is through. */
static struct { TaskHandle_t task; uint32_t bytes, blocks, waits; ns_t worst; } sender;
static void sender_task(void *)
{
    ns_t frame = 0;
    for(;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        frame = std::max(board_now(), frame + US(340 * 49));
        for(int b = 0; b < 20; b++) {
            board_sleep_until(frame + b * US(16 * 49));
            ns_t t0 = board_now();
            board_bus_take();
            ns_t w = board_now() - t0;
            sender.blocks++;
            sender.waits += w > US(200);
            sender.worst = std::max(sender.worst, w);
            board_work(US(40));                 /* it says where the pixels go */
            board_send(px, sender.bytes, 80000000);
            board_sleep_until(board_sent_at());
            board_bus_give();
        }
    }
}
/* The loop composes a frame in six pieces. LZ_DISP_TASK 0: it also sends each one while it
 * composes the next, and offers the bus in between. Held for 3.1 ms, now and then for 5. */
static bool under_way;
static void loop_release(void)
{
    if(!under_way) return;
    board_sleep_until(board_sent_at());
    board_bus_give();
    under_way = false;
}
static void loop_frame(bool send)
{
    static const int PIECE[] = { 6144, 12288, 24576, 30720, 30720, 23552 };
    static int frames;
    frames++;
    if(!send) xTaskNotifyGive(sender.task);
    for(int n : PIECE) {
        board_work((ns_t)n * (n == 24576 && frames % 8 == 0 ? 200 : 70));
        if(!send) continue;
        loop_release();
        board_bus_take();
        board_send(px, n, 80000000);
        under_way = true;
    }
    board_work(US(300));                        /* the screen mirror */
    loop_release();
}
static void card_task(void *)                   /* an installer on the other core */
{
    pinMode(PIN_CARD, OUTPUT); digitalWrite(PIN_CARD, HIGH);
    for(int n = 1;; n++) {
        board_bus_take();
        digitalWrite(PIN_CARD, LOW);
        for(int k = 0; k < 8; k++) {
            board_send(px + 64 * k, 64, 25000000);
            board_work(board_sent_at() - board_now() + US(1));
        }
        digitalWrite(PIN_CARD, HIGH);
        board_bus_give();
        board_sleep_until(board_now() + US(what & WAKE && n % 8 ? 20 : 400));       /* 20: so that somebody has the bus nearly always */
    }
}

static const struct { const char *name; int what, seconds; uint8_t hang[2]; } SCENE[] = {      /* hang: 1 = at once, else at this command */
    { "nobody else on the bus",             MESHTASTIC,           40 },
    { "scrolling, the loop sends",          MESHTASTIC | LOOP,    40 },
    { "scrolling, a task sends",            MESHTASTIC | TASK,    40 },
    { "another task writes the card",       MESHTASTIC | CARD,    40 },
    { "all of it",                          MESHTASTIC | ALL,     40 },
    { "both networks",                      BOTH,                 60 },
    { "both networks, the loop sends",      BOTH | LOOP,          60 },
    { "both networks, a task sends",        BOTH | TASK,          60 },
    { "both networks, all of it",           BOTH | ALL,           60 },
    { "hopping, the loop sends",            BOTH | HOP | LOOP,    60 },      /* with windows for 6 symbols, from `rf ndet` */
    { "hopping, a task sends",              BOTH | HOP | TASK,    60 },
    { "hopping, all of it",                 BOTH | HOP | ALL,     60 },
    { "MeshCore, all of it",                MESHCORE | ALL,       40 },
    { "naps",                               MESHTASTIC | TASK | NAP, 40 },
    { "naps, both networks",                BOTH | TASK | NAP,    40 },
    { "the radio hangs",                    MESHTASTIC | ALL,     20, { 1 } },
    { "the radio hangs, both networks",     BOTH | ALL,           20, { 1 } },
    { "it hangs as it starts to send",      MESHTASTIC | ALL,     30, { 0x83 } },
    { "the same, both networks",            BOTH | ALL,           30, { 0x83 } },
    { "it hangs as it starts to listen",    MESHTASTIC | ALL,     20, { 0x82 } },
    { "it hangs again in the setup",        MESHTASTIC | ALL,     20, { 1, 0x89 } },
    { "it is slow as we send",              MESHTASTIC | ALL | SLOW, 20, { 0x8F } },
    { "it answers nonsense in the setup",   MESHTASTIC | ALL | NONSENSE, 25, { 1 } },
    /* it loses its settings at this command instead, while a frame of ours waits, for MeshCore if that is on */
    { "restart before a MeshCore frame",    MESHCORE | ALL | RESTART, 20, { 0xC5 } },     /* in the channel check */
    { "restart before a Meshtastic frame",  MESHTASTIC | ALL | RESTART, 20, { 0xC5 } },   /* not sent: the channel may not be free */
    { "restart, both networks",             BOTH | HOP | ALL | RESTART, 20, { 0xC5 } },
    { "restart, 'rf cad off'",              MESHTASTIC | ALL | RESTART | NOCAD, 20, { 0x15 } },
    { "restart, both, 'rf cad off'",        BOTH | HOP | ALL | RESTART | NOCAD, 20, { 0x0E } },
    { "'rf mc'",                            MESHCORE | CARD | BAND,  30 },
    { "'rf mc', both networks",             BOTH | HOP | CARD | BAND, 40 },
    { "no radio on the board",              MESHTASTIC | ALL | ABSENT, 20 },
    { "'rf wake on', all of it",            MESHTASTIC | ALL | WAKE,  40 },
    { "our name and keys on a bad card",    BOTH | TASK | HELD,   50 },      /* the keys are back after 20 s, the name after 32 */
    { "private channels",                   MESHTASTIC | ALL | CHANNELS, 40 },
    { "private channels, both networks",    BOTH | HOP | TASK | CHANNELS, 90 },
    { "traces of others",                   MESHTASTIC | ALL | TRACE, 170 },
    { "where we are",                       MESHTASTIC | TASK | PLACE, 440 },
    { "made to talk",                       MESHTASTIC | TASK | FLOOD, 290 },
    { "all presets, one after the other",   MESHTASTIC | PRESETS,  600 },
    { "all presets, both networks",         BOTH | TASK | PRESETS, 1200 },
    { "an hour like 23 December",           BOTH | LOOP | DEC23, 3600 },      /* packets as measured, and the firmware had learned what it had then */
    { "keys and signatures, MeshCore",      MESHCORE | TASK | KEYS,   400 },     /* once without and once with the key task */
    { "keys and signatures, Meshtastic",    MESHTASTIC | TASK | KEYS, 400 },
    { "keys and signatures, both",          BOTH | HOP | TASK | KEYS, 400 },
    { "our packets repeated, Meshtastic",   MESHTASTIC | ECHO,    465 },
    { "our packets repeated, MeshCore",     MESHCORE | ECHO,      465 },
    { "our packets repeated, both",         BOTH | HOP | ECHO,    465 },
    { "all we send, path IDs of 1 to 3",    BOTH | HOP | PATHS,   65 },
};
static ns_t end_at, worst_loop, worst_call;
static ns_t hung_at, back_at, hung_loop;        /* hung_loop: slowest pass from one to the other */
static bool endless;
static struct { uint32_t good, pending, bad, asleep, resets; char text[300]; } dumps;

static void dump(void)
{
    char b[300];
    dumps.asleep += board_radio_sleeps();
    lz_backend_rf_dump(b, sizeof b);
    if(strstr(b, "(change pending)")) dumps.pending++;
    else if(strstr(b, "0x08E7 = 0x38") && strstr(b, "0x08AC = 0x96")) dumps.good++;
    else if(!dumps.bad++) strcpy(dumps.text, b);
}

static void send_one(void)
{
    own.at = board_now();
    if(what & (RESTART | BAND) && what & MESHCORE) { lz_backend_mc_send_public("from us"); return; }
    lz_mt_packet_t p = {};
    p.to = 0xFFFFFFFF; p.id = 0x7777; p.portnum = 1; p.hop_limit = 3;
    p.plen = (uint16_t)strlen(strcpy((char *)p.payload, "from us"));
    lz_backend_send(&p);
}

/* how often it went out, and where last */
static int own_sent(float *mhz = NULL)
{
    int n = 0;
    for(const radio_packet_t &p : board_radio.sent) {
        const uint8_t *d = (const uint8_t *)p.data.data();
        mt_frame_t f;
        mc_pkt_t m;
        mc_group_msg_t g;
        if(p.start < own.at) continue;
        if(p.sf == 11 ? !mt_header_read(d, p.data.size(), &f) || f.id != 0x7777
                      : !mc_parse(d, p.data.size(), &m) || !mc_group_decode(&m, MC_PUBLIC_SECRET, &g) || !strstr(g.text, "from us")) continue;
        n++;
        if(mhz) *mhz = p.mhz;
    }
    return n;
}

/* `rf mc`, and a frame of ours after each; 0 = as before. Refused ones must change nothing. The
 * last two get into the settings some other way: then nothing may be sent, and we must be told. */
static const struct { float mhz, khz; bool ok, inside; } TUNE[] = {
    { 902, 62.5f, false }, { 868, 62.5f, false }, { 433, 0, false }, { 50, 0, false }, { NAN, 0, false }, { 928.1f, 0, false },
    { 902.032f, 62.5f, true }, { 0, 250, false }, { 0, 100, false }, { 927.968f, 0, true }, { 0, 125, false }, { 910.525f, 62.5f, true },
    { 868, 0, false, true }, { 910.525f, 0, true, true },
};
static struct { unsigned step; bool waits, wrong; ns_t at; float mhz; char why[120]; } band = { 0, false, false, MS(3000), 910.525f };
static void band_run(ns_t now)
{
    if(band.step == sizeof TUNE / sizeof *TUNE || band.wrong || now < band.at) return;
    const auto &s = TUNE[band.step];
    if(!band.waits) {
        *band.why = 0;
        if(s.inside) inside_mc_freq(s.mhz);
        else lz_backend_mc_tune(s.mhz, s.khz, 7, 5, -1, band.why, sizeof band.why);
        if(s.ok && s.mhz) band.mhz = s.mhz;
        char b[5000];
        float mhz = 0;
        lz_backend_tdm_info(b, sizeof b);
        const char *p = strstr(b, "\nMeshCore: ");
        if(!s.inside) band.wrong = !p || sscanf(p, "\nMeshCore: %f", &mhz) != 1 || fabsf(mhz - band.mhz) > 0.0006f || !s.ok != !!*band.why;
        if(!s.ok && s.khz == 62.5f) band.wrong |= !strstr(band.why, "902.032 to 927.968");
        own.failed = 0;
        send_one();
        band.waits = true;
        return;
    }
    float at = 0;
    int n = own_sent(&at);
    if(!n && !own.failed && now < own.at + MS(8000)) return;
    band.wrong |= s.inside && !s.ok ? n || own.failed != 1 : n != 1 || own.failed || fabsf(at - band.mhz) > 0.0006f;
    band.waits = false;
    band.at = now + MS(200);
    if(!band.wrong) band.step++;
}

/* ---- private channels ----
 * Two whose hash is the same, with frames the official software made (sim/mt_channel_vectors.h).
 * Whatever happens to a channel, what was meant for it goes out on it or not at all. */
#ifdef MT_CHANNELS
#include "../../sim/mt_channel_vectors.h"
extern "C" bool inside_rx(int net, const void *data, int len);
static struct { unsigned step, refused; int heard[3]; bool wrong; } chans;
static mt_channel_t chan_of(int i)
{
    mt_channel_t c = { 100u + i, "", { 0 }, (uint8_t)MTC[i].psk_len };
    snprintf(c.name, sizeof c.name, "%s", MTC[i].name);
    memcpy(c.psk, MTC[i].psk, sizeof c.psk);
    return c;
}
static void chan_set(int slot, int i) { mt_channel_t c = chan_of(i); mt_channel_set(slot, i ? &c : NULL); }
static void chan_heard(uint32_t chan, const char *text)
{
    if(!(what & CHANNELS)) return;
    if(!strcmp(text, MTC[1].text)) chans.heard[0]++, chans.wrong |= chan != 101;
    else if(!strcmp(text, MTC[7].text)) chans.heard[1]++, chans.wrong |= chan != 107;
    else if(!strcmp(text, MTC[0].text)) chans.heard[2]++, chans.wrong |= chan != 0;
    else chans.wrong = true;
}
static void chan_plan(void)
{
    chan_set(1, 1); chan_set(2, 7);
    for(int k = 0; k < 60; k++) {               /* again and again: with two networks some are missed */
        static const int WHICH[] = { 1, 7, 0, 2 };              /* the last one is of a channel we are not in */
        const mtc_vec_t &v = MTC[WHICH[k % 4]];
        radio_packet_t p = { MS(1500 + 700 * k), 906.875f, 11, 250, 16, std::string((const char *)v.frame, v.len) };
        uint32_t id = 0x9000 + k;
        if(p.start > end_at - MS(3000)) break;
        if(k >= 4) {                            /* the same text under an id of its own */
            uint8_t b[256];
            int slot = WHICH[k % 4] == 1 ? 1 : WHICH[k % 4] == 7 ? 2 : 0;
            if(WHICH[k % 4] == 2) continue;
            int n = mt_build_text_at(slot, b, sizeof b, 0x433E1D20, 0xFFFFFFFF, id, 0, false, v.text);
            p.data.assign((char *)b, n);
        }
        if(k % 4 == 3 || k == 5) continue;
        board_radio.air.push_back(p);
    }
    for(int k = 0; k < 8; k++) {                /* a message to us on a private channel: the answer has to use it too */
        uint8_t b[256];
        int n = mt_build_text_at(1, b, sizeof b, 0x433E1D20, 0x11223344, 0xA000, 0, true, MTC[1].text);
        board_radio.air.push_back({ MS(4300 + 2800 * k), 906.875f, 11, 250, 16, std::string((char *)b, n) });
    }
    std::sort(board_radio.air.begin(), board_radio.air.end(), [](const radio_packet_t &a, const radio_packet_t &b) { return a.start < b.start; });
}
static bool chan_send(uint32_t chan, uint32_t id, const char *text)
{
    lz_mt_packet_t p = {};
    p.to = 0xFFFFFFFF; p.id = id; p.portnum = 1; p.hop_limit = 3; p.chan = chan; p.from = 0x11223344;
    p.plen = (uint16_t)strlen(strcpy((char *)p.payload, text));
    return lz_backend_send(&p);
}
/* "I do not know your key", from a node that is on this channel */
static void chan_no_key(int slot, uint32_t from)
{
    mt_data_t d = {};
    mt_frame_t f = {};
    uint8_t b[80];
    f.from = from; f.to = 0x11223344; f.id = from + 1; f.channel_hash = (uint8_t)mt_channel_hash_at(slot);
    d.portnum = MT_PORT_ROUTING; d.request_id = 0xA0F0; d.has_bitfield = true;
    d.payload[0] = 3 << 3; d.payload[1] = MT_ROUTE_PKI_UNKNOWN_PUBKEY; d.plen = 2;
    int n = mt_data_encode(b + MT_HEADER_LEN, sizeof b - MT_HEADER_LEN, &d);
    mt_crypt_at(slot, b + MT_HEADER_LEN, n, f.from, f.id);
    mt_header_write(b, &f);
    inside_rx(0, b, MT_HEADER_LEN + n);
}
/* neighbours repeat what we sent on a private channel and on LongFast */
static void chan_repeat(void)
{
    static size_t seen;
    for(; seen < board_radio.sent.size(); seen++) {
        std::string d = board_radio.sent[seen].data;
        mt_frame_t f;
        if(board_radio.sent[seen].sf != 11 || !mt_header_read((const uint8_t *)d.data(), d.size(), &f) || (f.id != 0xB001 && f.id != 0xB003)) continue;
        d[12]--;
        for(uint8_t relay : { 0x21, 0x42, 0x21 }) { d[15] = (char)relay; inside_rx(0, d.data(), (int)d.size()); }
    }
}
static void chan_run(ns_t now)
{
    static bool told;
    if(!told && now > MS(13500)) { told = true; chan_no_key(1, 0x433E1D30); chan_no_key(0, 0x433E1D40); }
    chan_repeat();
    if(chans.step == 8 || now < MS(9000 + 3000 * chans.step)) return;
    switch(chans.step++) {
        case 0: chans.wrong |= !chan_send(101, 0xB001, "for one"); break;
        case 1: chans.wrong |= !chan_send(107, 0xB002, "for the other"); break;
        case 2: chans.wrong |= !chan_send(0, 0xB003, "for all"); break;
        case 3: chans.refused += !chan_send(999, 0xB004, "SECRET"); break;
        case 4: chans.wrong |= !chan_send(101, 0xB005, "SECRET"); mt_channel_set(1, NULL); break;    /* it waits in the queue */
        case 5: chans.refused += !chan_send(101, 0xB006, "SECRET"); break;
        case 6: chan_set(1, 1); chans.wrong |= !chan_send(101, 0xB007, "SECRET"); chan_set(1, 2); break;     /* now somebody else's place */
        case 7: chan_set(1, 1); chans.wrong |= !chan_send(101, 0xB008, "moved"); chan_set(1, 0); chan_set(3, 1); break;   /* the same one elsewhere */
    }
}
static bool chan_judge(void)
{
    static const struct { uint32_t id; int slot; const char *text; } OUT[] = { { 0xB001, 3, "for one" }, { 0xB002, 2, "for the other" }, { 0xB003, 0, "for all" }, { 0xB008, 3, "moved" } };
    int out[4] = {}, acks = 0, bad = 0, waited = 0, info[2] = {};
    for(const radio_packet_t &p : board_radio.sent) {
        const uint8_t *b = (const uint8_t *)p.data.data();
        mt_frame_t f;
        mt_data_t d;
        if(p.sf != 11 || !mt_header_read(b, p.data.size(), &f) || f.from != 0x11223344) continue;
        int slot = mt_channel_open(&f, &d);     /* channel 101 is in slot 3 by now */
        if(slot >= 0 && d.portnum == MT_PORT_ROUTING && d.request_id == 0xA000) { acks++; bad += slot != 3; }
        for(int i = 0; i < 4; i++) if(f.id == OUT[i].id) { out[i]++; bad += slot != OUT[i].slot || strncmp((char *)d.payload, OUT[i].text, d.plen); }
        if(slot >= 0 && d.portnum == MT_PORT_NODEINFO && (f.to == 0x433E1D30 || f.to == 0x433E1D40)) {        /* on the channel they told us on */
            info[f.to == 0x433E1D40]++; bad += slot != (f.to == 0x433E1D30 ? 3 : 0);
        }
        bad += f.id == 0xB004 || f.id == 0xB006;
        if(f.id == 0xB005 || f.id == 0xB007) { waited++; bad += slot != 3; }     /* encrypted when it was typed: only that key opens it */
    }
    bool ok = !bad && !chans.wrong && out[0] == 1 && out[1] == 1 && out[2] == 1 && out[3] == 1 && acks && chans.refused == 2 && !own.failed && waited == 2 &&
              chans.heard[0] && chans.heard[1] && chans.heard[2] && chans.step == 8 && info[0] == 1 && info[1] == 1 && echo_by(0xB001) == 2 && echo_by(0xB003) == 2;
    printf("%-34s heard on the channels %d, %d and LongFast %d%s; sent %d %d %d %d, acks %d, refused %u, in the queue as their channel went %d, on a wrong channel %d\n", "",
           chans.heard[0], chans.heard[1], chans.heard[2], chans.wrong ? " (WRONG)" : "", out[0], out[1], out[2], out[3], acks, chans.refused, waited, bad);
    printf("%-34s our key to who lacked it: %d on their channel, %d on LongFast; repeaters of a private message %d, of a public one %d\n", "",
           info[0], info[1], echo_by(0xB001), echo_by(0xB003));
    return ok;
}
#else                                           /* a tree from before the private channels */
static void chan_heard(uint32_t, const char *) {}
static void chan_plan(void) {}
static void chan_run(ns_t) {}
static bool chan_judge(void) { printf("%-34s not in this source tree\n", ""); return true; }
#endif

/* RADIO_SENT=<file>: every frame we sent, to compare two source trees */
static void write_sent(void)
{
    const char *name = getenv("RADIO_SENT");
    FILE *f = name ? fopen(name, "a") : NULL;
    if(!f) return;
    for(const radio_packet_t &p : board_radio.sent) {
        fprintf(f, "%s %d ", SCENE[scene_no].name, p.sf);
        for(unsigned char c : p.data) fprintf(f, "%02x", c);
        fputc('\n', f);
    }
    fclose(f);
}

static void finish(void);
static void loop_task(void *)
{
    const uint8_t *hang = SCENE[scene_no].hang;
    lz_backend_set_networks(what & MESHTASTIC, what & MESHCORE);
    if(what & ABSENT) board_radio_absent();
    sender.bytes = 16 * 2 * (what & CARD ? 240 : 200);
    if(what & TASK) xTaskCreatePinnedToCore(sender_task, "lz_disp", 2048, NULL, 9, &sender.task, 1);
    if(what & CARD) xTaskCreatePinnedToCore(card_task, "card", 4096, NULL, 1, NULL, 0);
    pinMode(PIN_RADIO, OUTPUT); digitalWrite(PIN_RADIO, HIGH);
    memset(&board_faults, 0, sizeof board_faults);            /* that is setup()'s, before the bus runs */
    board_limit(end_at + MS(5000), [] { endless = true; finish(); });
    lz_backend_init();
    own.measured = inside_measured(0) == 25 && inside_measured(1) == 21;
    if(what & WAKE) lz_backend_rf_wake(true);
    if(what & HOP) lz_backend_rf_ndet(6);
    if(what & NOCAD) lz_backend_rf_cad(false);
    dumps.resets = board_radio.resets;
    ns_t nap_at = MS(3000);
    while(board_now() < end_at) {
        ns_t t0 = board_now();
        if(*hang && t0 > MS(8000)) {
            if(hang[0] == 1) board_radio_hang();
            else if(what & RESTART) { send_one(); board_radio_restart_at(hang[0]); }
            else if(what & SLOW) { send_one(); board_radio_slow(); }
            else { board_radio_hang_at(hang[0]); send_one(); }
            if(hang[1]) board_radio_hang_at(hang[1]);
            if(what & NONSENSE) board_radio_nonsense(1, 10);      /* after ours, all ten of begin() */
            static const uint8_t none[2] = {};
            hang = none;
        }
        if(what & BAND) band_run(t0);
        if(what & KEYS) keys_run(t0);
        if(what & HELD) held_run(t0);
        if(what & CHANNELS) chan_run(t0);
        if(what & TRACE) trace_run(t0);
        if(what & PLACE) place_run(t0);
        if(what & FLOOD) flood_run(t0);
        if(what & PRESETS) presets_run(t0);
        if(what & PATHS) paths_run(t0);
        if(what & ECHO) echo_run((what & BOTH) / MESHTASTIC, t0);
        bool full = keys_full();
        ns_t t1 = board_now();
        lz_backend_loop();
        if(!full) worst_call = std::max(worst_call, board_now() - t1);
        if(what & NAP && t0 > MS(2000)) {       /* ask for the registers at every moment of it */
            if(t0 > nap_at) { lz_backend_rf_agc_now(); nap_at = t0 + MS(1000); }
            for(int k = 0; k < 10; k++) { dump(); delayMicroseconds(300); }
        }
        if(what & (LOOP | TASK)) {              /* input, LVGL's timers; then the frame, still being sent in the next pass */
            ns_t busy = t0 + FRAME - MS(10.5);
            if(board_now() < busy) board_work(busy - board_now());
            loop_frame(what & LOOP);
        }
        ns_t pass = board_now() - t0;
        worst_loop = std::max(worst_loop, pass);
        if((board_radio.hangs || board_radio.restarts) && !hung_at) hung_at = t0;
        if(hung_at && !back_at) {
            hung_loop = std::max(hung_loop, pass);
            if(board_radio_listens()) back_at = board_now();
        }
        if(what & (LOOP | TASK)) board_work(US(100));
        else delay(5);
    }
    finish();
}

static void finish(void)
{
    const char *name = SCENE[scene_no].name;
    const board_faults_t &f = board_faults;
    const auto &w = board_radio.wild;
    bool ok = !endless && !f.early && !f.foreign && !f.fights && !f.clashes && !f.ended && !f.low && !w.fsk && !w.band && !w.old && !w.other && !board_radio.cut;
    printf("%-34s early %u  foreign %u  both on MISO %u  clashes %u  bus ended %u  low without the bus %.1f ms\n",
           name, f.early, f.foreign, f.fights, f.clashes, f.ended, f.low / 1e6);
    if(endless) printf("%-34s the loop never came back\n", "");
    /* older firmware listens in slots for half an hour in a long run, to learn: count that by itself */
    ns_t half = end_at > MS(2400e3) ? MS(1800e3) : 0;
    int could[2], did[2], all[2];
    for(ns_t from = 0;; from = half) {
        for(int n = 0; n < 2; n++) count(n, from, from < half ? half : end_at, &could[n], &did[n], &all[n]);
        printf("%-34s heard Meshtastic %d of %d, MeshCore %d of %d", "", did[0], could[0], did[1], could[1]);
        printf(" (%d and %d more while it sent)%s\n", all[0] - could[0], all[1] - could[1], from < half ? ": first half hour" : "");
        if(from == half) break;
    }
    printf("%-34s sent %zu; hangs %u, resets %u; slowest loop %.1f ms, slowest call of the driver %.1f ms\n", "",
           board_radio.sent.size(), board_radio.hangs, board_radio.resets, worst_loop / 1e6, worst_call / 1e6);
    if(w.fsk || w.band || w.old || w.other)
        printf("%-34s WRONG TRANSMITS: %u in FSK mode, %u outside the band, %u of an old frame, %u of something else than the frame\n", "", w.fsk, w.band, w.old, w.other);
    if(board_radio.cut) printf("%-34s PARAMETERS MISSING: %u commands, the last one 0x%02X\n", "", board_radio.cut, board_radio.cut_op);
    if(sender.blocks) printf("%-34s the display waited more than 0.2 ms for %.1f %% of its blocks, at most %.2f ms\n", "",
                             100.0 * sender.waits / sender.blocks, sender.worst / 1e6);
    static char b[5000];
    lz_backend_tdm_info(b, sizeof b);
    for(const char *key : { "\nsharing: ", "\nhops: ", "\nbus wait: ", "\nkeys and signatures: " }) {
        const char *p = strstr(b, key);
        if(p) printf("%-34s %.*s\n", "", (int)strcspn(p + 1, "\n"), p + 1);
    }

    if(hung_at) {
        printf("%-34s %s, back after %.0f ms, slowest loop meanwhile %.1f ms, bus kept for %.1f ms\n", "", what & RESTART ? "restarted" : "hung",
               back_at ? (back_at - hung_at) / 1e6 : -1.0, hung_loop / 1e6, board_kept / 1e6);
        ok &= back_at && hung_loop < MS(what & NONSENSE ? 600 : 100);
        if(own.at) {
            printf("%-34s our frame: sent %d times, failed attempts %u, given up %u\n", "", own_sent(), own.counted, own.failed);
            ok &= own_sent() == 1 && !own.failed && !(what & RESTART && own.counted);
        }
    } else if(what & BAND) {
        bool all_right = !band.wrong && band.step == sizeof TUNE / sizeof *TUNE;
        printf("%-34s 'rf mc' and a frame: %u of %zu right", "", band.step, sizeof TUNE / sizeof *TUNE);
        if(!all_right) printf(", not %.3f MHz, %.1f kHz (answer \"%s\")", TUNE[band.step].mhz, TUNE[band.step].khz, band.why);
        puts("");
        ok &= all_right;
    } else if(!(what & ABSENT)) {
        ok &= !board_radio.hangs;
        int pct = what & HOP ? 60 : (what & BOTH) == BOTH ? 15 : what & NAP ? 60 : 100;
        for(int n = 0; n < 2; n++) ok &= did[n] * 100 >= could[n] * pct;
        if(what & DEC23) {
            printf("%-34s measured until then %s; hopping given up %u times\n", "", own.measured ? "used" : "LOST", own.fell);
            ok &= own.measured && did[0] * 100 >= could[0] * 85 && did[1] * 100 >= could[1] * 70 && !own.fell;
        }
        if(!(what & MESHCORE)) ok &= board_radio.sent.size() * 2 >= packets[0].size();
    }
    if(what & NAP && board_radio.naps) {
        printf("%-34s naps %u; dumps: right %u, asked to wait %u, wrong %u; asked while asleep %u, resets %u\n", "",
               board_radio.naps, dumps.good, dumps.pending, dumps.bad, dumps.asleep, board_radio.resets - dumps.resets);
        if(dumps.bad) printf("%-34s wrong: %s\n", "", dumps.text);
        ok &= board_radio.naps > 10 && !dumps.bad && dumps.good && dumps.asleep > 10 && board_radio.resets == dumps.resets;
    }
    if(what & WAKE && !rf_wake_missing) {
        unsigned n = 0, m = 0;
        const char *p = strstr(b, "refused ");
        ok &= p && sscanf(p, "refused %u times, %u of", &n, &m) == 2 && n >= packets[0].size() && m && m < n;
        printf("%-34s refused %u, bus busy %u\n", "", n, m);
    }
    if(what & KEYS) keys_finish(worst_call);
    if(what & HELD) ok &= held_judge();
    if(what & CHANNELS) ok &= chan_judge();
    if(what & TRACE) ok &= trace_judge();
    if(what & PLACE) ok &= place_judge();
    if(what & FLOOD) ok &= flood_judge();
    if(what & PRESETS) ok &= presets_finish(end_at);
    if(what & ECHO) ok &= echo_finish();
    if(what & PATHS) ok &= paths_finish();
    write_sent();
    printf("%-34s %s\n", "", ok ? "ok" : "FAILED");
    fflush(stdout);
    _exit(!ok);                                 /* the other tasks are still there */
}

/* what 335c0f5 had in its flash that day: 9.5 symbols for Meshtastic, because of a single packet, 6 for MeshCore */
static void learned_until_then(void)
{
    static struct { uint8_t sf, bw, pre, need, hist[48]; } net[2] = { { 11, 125, 16, 38, {} }, { 7, 31, 32, 24, {} } };
    for(float n : NEED_MT) net[0].hist[(int)(4 * n)]++;
    for(float n : NEED_MC) net[1].hist[(int)(4 * n)]++;
    memcpy(board_learned.data, net, board_learned.n = sizeof net);
}

/* The windows the hopper chooses for the packets it has measured */
static bool learning(void)
{
    static const float ODD[3] = { 9.5f, 9.5f, 9.5f }, EIGHT[25] = { 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8 };
    float three[27];
    memcpy(three, NEED_MT, sizeof NEED_MT);
    three[25] = three[26] = 9.5f;
    /* Meshtastic and MeshCore packets as measured, more MeshCore packets with a short preamble; what the windows must be */
    const struct { const char *name; const float *mt; int n; const float *mc; int m, cut; float lo[2], hi[2]; int least[2]; } CASE[] = {
        { "nothing measured yet",         NULL,    0,  NULL,    0,  0,  { 45, 35 }, { 56, 60 }, { 90, 75 } },
        { "23 December",                  NEED_MT, 25, NEED_MC, 21, 21, { 45, 35 }, { 56, 60 }, { 90, 75 } },
        { "the same without the odd one", NEED_MT, 24, NEED_MC, 21, 21, { 45, 35 }, { 56, 60 }, { 95, 75 } },
        { "three odd ones",               three,   27, NEED_MC, 21, 21, { 45, 35 }, { 56, 60 }, { 85, 75 } },
        { "one packet, an odd one",       ODD,     1,  NEED_MC, 3,  1,  { 45, 35 }, { 56, 60 }, { 85, 75 } },
        { "the first three are odd ones", ODD,     3,  NEED_MC, 3,  1,  { 45, 30 }, { 56, 60 }, { 70, 70 } },
        { "only short preambles",         NEED_MT, 25, NULL,    0,  40, { 45, 40 }, { 56, 80 }, { 90, 60 } },
        { "only whole preambles",         NEED_MT, 25, NEED_MC, 21, 0,  { 45, 30 }, { 56, 60 }, { 90, 85 } },
        { "a chip that needs 8 symbols",  EIGHT,   25, EIGHT,   25, 5,  { 70, 18 }, { 73, 50 }, { 60, 40 } },
    };
    bool all = true;
    inside_windows_t w = {}, usual = {};
    for(const auto &c : CASE) {
        if(!inside_learn(c.mt, c.n, c.mc, c.m, c.cut, &w)) { printf("%-34s not in this source tree\n", "learning"); return true; }
        if(!c.n) usual = w;
        float hop = (w.hop[0] + w.hop[1]) / 2, slots = (w.slots[0] + w.slots[1]) / 2;
        bool ok = hop > slots + (c.mt == EIGHT ? 3 : 15);
        for(int i = 0; i < 2; i++) ok &= w.ms[i] >= c.lo[i] && w.ms[i] <= c.hi[i] && w.hop[i] >= c.least[i];
        if(c.n + c.m && c.n + c.m < 10) ok &= fabsf(w.ms[0] - usual.ms[0]) < 9;            /* a few packets change little */
        printf("%-34s %5.1f / %4.1f ms, hears %3.0f / %2.0f %% (whole preambles %3.0f, short ones %2.0f), slots %2.0f / %2.0f %%%s\n", c.name, w.ms[0], w.ms[1],
               w.hop[0], w.hop[1], w.whole, w.cut, w.slots[0], w.slots[1], ok ? "" : "   WRONG");
        all &= ok;
        if(c.n != 25 || c.mt != NEED_MT || c.m != 21 || !c.cut) continue;
        float now = hop;
        static const float OLD[2][2] = { { 84.9f, 19.4f }, { 54.2f, 28.9f } };
        for(const float *old : OLD) {
            inside_catch(old[0], old[1], &w);
            printf("%-34s %5.1f / %4.1f ms, hears %3.0f / %2.0f %% (whole preambles %3.0f, short ones %2.0f)\n",
                   old[0] > 80 ? "   as learned until then" : "   'rf ndet 6' until then", old[0], old[1], w.hop[0], w.hop[1], w.whole, w.cut);
            all &= now > (w.hop[0] + w.hop[1]) / 2;
        }
    }
    bool same = inside_restart();
    printf("%-34s %s\n", "after a restart", same ? "the same" : "NOT THE SAME");
    all &= same;
    float room = inside_slow();
    printf("%-34s room for %.1f\n", "8 symbols, MeshCore with SF11", room);
    all &= room >= 8;
    static const struct { const char *name; int sf; float bw; } MT[] = { { "LongFast", 11, 250 }, { "ShortFast", 7, 250 }, { "ShortTurbo", 7, 500 } };
    for(const auto &p : MT) {
        int count[2] = {};
        float less = inside_search(p.sf, p.bw, count);
        printf("%-34s %d x %d windows tried, %.2f %% less than with the best of all\n", p.name, count[0], count[1], less);
        all &= count[0] <= 55 && count[1] <= 55 && less < 0.3f;
    }
    int minutes[8] = {};
    inside_judge(minutes, 8);
    printf("%-34s", "hopping is worse each time: slots");
    for(int k = 0; k < 8; k++) { printf(" %d", minutes[k]); all &= minutes[k] == (k < 4 ? 5 << k : 80); }
    puts(" minutes");
    printf("%-34s %s\n", "learning", all ? "ok" : "FAILED");
    return all;
}
static void learning_task(void *)
{
    bool ok = learning();
    fflush(stdout);
    _exit(!ok);
}

static void presets_task(void *)
{
    bool ok = presets_plan();
    fflush(stdout);
    _exit(!ok);
}

/* wait for the scenario's process: did it go wrong? */
static bool went_wrong(pid_t p, const char *name)
{
    int st = 0;
    waitpid(p, &st, 0);
    if(st && !WIFEXITED(st)) printf("%-34s CRASHED\n", name);
    return st != 0;
}

int main(int argc, char **argv)
{
    int bad = 0, ran = 0;
    if(argc < 2 || (argc == 2 && strstr("learning", argv[1]))) {
        ran++;
        fflush(stdout);
        pid_t p = fork();
        if(!p) board_run(learning_task);
        bad += went_wrong(p, "learning");
    }
    if(argc < 2 || (argc == 2 && strstr("presets", argv[1]))) {
        ran++;
        fflush(stdout);
        pid_t p = fork();
        if(!p) board_run(presets_task);
        bad += went_wrong(p, "presets");
    }
    keys_start();
    for(int i = 0, again = 0; i < (int)(sizeof SCENE / sizeof *SCENE); i += !again) {
        if(argc > 2 ? strcmp(SCENE[i].name, argv[1]) != 0 : argc > 1 && !strstr(SCENE[i].name, argv[1])) continue;
        ran += !again;
        keys_which(!(SCENE[i].what & KEYS) || again);
        fflush(stdout);
        pid_t p = fork();
        if(!p) {
            srand(4711);
            for(size_t k = 0; k < sizeof px; k++) px[k] = rand() % 5 ? 0 : rand();
            scene_no = i;
            what = SCENE[i].what;
            end_at = MS(1000.0 * (argc > 2 ? atoi(argv[2]) : SCENE[i].seconds));
            as_measured = what & DEC23;
            if(as_measured) learned_until_then();
            if(what & KEYS) keys_plan((what & BOTH) / MESHTASTIC, end_at - MS(8000));
            else if(what & HELD) held_plan();
            else if(what & CHANNELS) chan_plan();
            else if(what & TRACE) { }
            else if(what & PRESETS) presets_scene((what & BOTH) / MESHTASTIC, end_at);
            else if(argc > 2 || as_measured) traffic_real(end_at - MS(5000));
            else if(what & PATHS) paths_plan();
            else if(!(what & (ECHO | PLACE | FLOOD))) traffic_dense(what & MESHTASTIC, what & MESHCORE, end_at - MS(3000));
            board_run(loop_task);
        }
        bad += went_wrong(p, SCENE[i].name);
        again = SCENE[i].what & KEYS && !again;
        if(SCENE[i].what & KEYS && !again) { bool ok = keys_judge(); bad += !ok; printf("%-34s %s\n", "", ok ? "ok" : "FAILED"); }
    }
    printf(bad || !ran ? "%d scenarios, %d FAILED\n" : "all right\n", ran, bad);
    return bad || !ran;
}
