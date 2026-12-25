/* Meshtastic's presets: what each network hears with both on, and one device that goes through
 * all of them while packets wait to be sent. Nothing may go out with settings, a channel hash or
 * a key that do not belong together, and with each preset both networks must be heard. */
#include "keys.h"
#include "services/mesh.h"
#include "services/mcproto.h"
#include "services/mtproto.h"
#include <algorithm>
#if __has_include("services/mt_preset.h")
#include "services/mt_preset.h"
#include <map>
extern "C" {
void inside_plan(int sf, float bw, int cr, int airtime, float *ms, float *hop, float *slots, bool *slots_chosen);
void inside_waits(const mt_preset_t *p, inside_waits_t *w);
int  lz_backend_tdm_info(char *buf, int n);
bool lz_backend_mc_send_public(const char *text);
}

/* The waits go by the unit the official firmware uses, in ms: tests/app_link/stock_presets_test.py */
static bool waits(void)
{
    static const int UNIT[MT_PRESETS] = { 89, 48, 28, 17, 17, 12, 10, 8, 8 };
    bool all = true;
    for(int i = 0; i < MT_PRESETS; i++) {
        const mt_preset_t *p = mt_preset_at(i);
        inside_waits_t w;
        inside_waits(p, &w);
        uint32_t u = UNIT[i];
        bool ok = mt_preset_slot_ms(p) == u &&
                  w.least[0] == 16 * u && w.most[0] == (16 + 255) * u &&      /* a relay: the farther away, the sooner */
                  w.least[1] == 16 * u && w.most[1] == (16 + 7) * u &&
                  w.least[2] == 30 * u / 28 && w.most[2] == 157 * u / 28 && w.least[3] == 50 * u / 28 && w.most[3] == 305 * u / 28 &&
                  w.hold > w.most[2] && w.hold > w.most[3] &&
                  w.ack >= 7 * u + 6 * mt_preset_symbol_ms(p) &&              /* a neighbour's ack: its wait and the start of its preamble */
                  w.receive * 100 >= w.frame * 90 && w.overdue[0] >= 60000 && w.overdue[1] >= 5000 && w.overdue[2] >= 10000 &&
                  w.overdue[1] >= 2 * w.frame;
        if(p->num == 0) ok &= w.hold == 450 && w.ack == 300 && w.receive == 2000 && w.overdue[0] == 60000 && w.overdue[1] == 5000 && w.overdue[2] == 10000;
        printf("waits %-13s relay %u-%u ms, our own %u-%u, ack window %u, too late after %u/%u/%u s%s\n", p->name, (unsigned)w.least[0], (unsigned)w.most[0],
               (unsigned)w.least[2], (unsigned)w.most[2], (unsigned)w.ack, (unsigned)w.overdue[0] / 1000, (unsigned)w.overdue[1] / 1000, (unsigned)w.overdue[2] / 1000, ok ? "" : "   WRONG");
        all &= ok;
    }
    return all;
}

/* What the chip has to be set to, not taken from our own table: the numbers of Meshtastic
 * 2.7.26 for the US. tests/app_link/stock_presets_test.py asks the official firmware itself. */
static bool table(void)
{
    static const struct { int num; float khz; int sf, cr; double mhz; } WANT[MT_PRESETS] = {
        { 1, 125, 12, 8, 905.3125 }, { 7, 125, 11, 8, 902.6875 }, { 0, 250, 11, 5, 906.875 }, { 9, 500, 11, 8, 908.750 }, { 3, 250, 10, 5, 914.875 },
        { 4, 250, 9, 5, 913.125 }, { 5, 250, 8, 5, 920.625 }, { 6, 250, 7, 5, 918.875 }, { 8, 500, 7, 5, 926.750 } };
    bool all = true;
    for(int i = 0; i < MT_PRESETS; i++) {
        const mt_preset_t *p = mt_preset_by(WANT[i].num);
        bool ok = p && p->num == WANT[i].num && p->khz == WANT[i].khz && p->sf == WANT[i].sf && p->cr == WANT[i].cr &&
                  fabs(mt_preset_mhz(p, mt_preset_auto_slot(p, "")) - WANT[i].mhz) < 0.0005;
        if(!ok) printf("preset %d is not that of the official firmware   WRONG\n", WANT[i].num);
        all &= ok;
    }
    return all;
}

/* the share that both networks hear is what the screens tell the user (mt_preset_heard) */
bool presets_plan(void)
{
    bool all = table() & waits();
    puts("preset         kHz SF CR      MHz | symbol, preamble   | windows MT / MC    | hopping hears | slots hear   |");
    for(int i = 0; i < MT_PRESETS; i++) for(int mode = 0; mode < LZ_AIRTIME_COUNT; mode++) {
        const mt_preset_t *p = mt_preset_at(i);
        float ms[2], hop[2], slots[2];
        int mt, mc, say[2];
        bool s;
        lz_airtime_split_pct(mode, &mt, &mc);
        inside_plan(p->sf, p->khz, p->cr, mode, ms, hop, slots, &s);
        mt_preset_heard(p, mode, &say[0], &say[1]);
        bool ok = true;
        for(int n = 0; n < 2; n++) ok &= fabsf((s ? slots : hop)[n] - say[n]) < 1.5f;
        if(!mode) printf("%-13s  %3.0f %2d /%d %8.4f | %6.2f ms %6.1f ms |", p->name, p->khz, p->sf, p->cr,
                         mt_preset_mhz(p, mt_preset_auto_slot(p, "")), mt_preset_symbol_ms(p), mt_preset_symbol_ms(p) * MT_PREAMBLE);
        else printf("%33s | %19s |", "", "");
        printf(" %5.1f / %4.1f ms    | %3.0f / %3.0f %%   | %3.0f / %3.0f %%  | %d/%d: %s%s\n", ms[0], ms[1], hop[0], hop[1], slots[0], slots[1], mt, mc,
               s ? "slots" : "hopping", ok ? "" : "   WRONG on the screen");
        all &= ok;
    }
    return all;
}

/* ---- a device that changes its preset ---- */
static const uint32_t US = 0x11223344;          /* lz_svc_identity() */
static const int ROUNDS = MT_PRESETS + 1;       /* the last one goes back to LongFast, where it begins */
static const char *const TEXT[3] = { "to all", "to the family", "to those without a name" };
static ns_t every;
static bool both;
static struct { const mt_preset_t *p; int slot; } plan[ROUNDS + 1];       /* 0: at the start */
struct heard_t { int round, net; ns_t start, end; bool heard; };
static std::map<std::string, heard_t> coming;   /* by text */
static std::map<uint32_t, int> asked, gone, failed_n;        /* our messages: made in this round; times it went out; reported */
static std::vector<std::string> wrongs;

static ns_t begins(int round) { return round ? MS(4000) + (round - 1) * every : 0; }
static void wrong(const char *fmt, ...)
{
    char b[200];
    va_list a;
    va_start(a, fmt);
    vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    wrongs.push_back(b);
}

static void channels_use(void)
{
    mt_channel_t c = { 101, "Family", { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 }, 16 }, d = { 102, "", { 9, 9, 9, 9 }, 16 };
    mt_channel_set(1, &c);
    mt_channel_set(2, &d);                      /* without a name: called like the preset */
}

static radio_packet_t from_mt(int round, ns_t t, int slot, uint32_t to, uint32_t id, int hops, bool ack, const char *text)
{
    const mt_preset_t *p = plan[round].p;
    uint8_t b[256];
    mt_air_name_use(p);
    int n = mt_build_text_at(slot, b, sizeof b, 0xAABB0000 + id % 5, to, id, (uint8_t)hops, ack, text);
    mt_air_name_use(plan[0].p);
    radio_packet_t r = { t, mt_preset_mhz(p, plan[round].slot ? plan[round].slot : mt_preset_auto_slot(p, "")), p->sf, p->khz, MT_PREAMBLE, std::string((char *)b, n) };
    r.need = 3; r.cr = p->cr; r.sync = 0x2B; r.ldro = mt_preset_symbol_ms(p) >= 16.0f;
    return r;
}

void presets_scene(int networks, ns_t end)
{
    both = networks == 3;
    keys_for_presets = true;
    channels_use();
    plan[0] = { mt_preset_by(0), 0 };
    for(int i = 0; i < ROUNDS; i++) plan[i + 1] = { i == ROUNDS - 1 ? mt_preset_by(0) : mt_preset_at(MT_PRESETS - 1 - i), 0 };
    plan[3].slot = 1;                           /* two of them by hand, at the edges of the band */
    plan[5].slot = mt_preset_slots(plan[5].p);
    every = (end - MS(6000)) / ROUNDS;
    for(int r = 0; r <= ROUNDS; r++) {
        ns_t t = r ? begins(r) + MS(2500) : MS(500), last = begins(r + 1) - MS(1200);
        for(int k = 0; r && k < 1000; k++) {
            char text[80];
            int net = both && k % 2;
            radio_packet_t p;
            if(net) {
                uint8_t b[256];
                snprintf(text, sizeof text, "core %d.%d", r, k);
                int n = mc_group_encode(b, sizeof b, MC_PUBLIC_SECRET, 1700000000 + 1000 * r + k, "Peer", text);
                p = { t, 910.525f, 7, 62.5f, 32, std::string((char *)b, n) };
                p.sync = 0x12; p.ldro = 0; p.need = 3;
            } else {
                snprintf(text, sizeof text, "mesh %d.%d", r, k);
                p = from_mt(r, t, k / (both + 1) % 3, MT_BROADCAST, 0x100000 + 0x1000 * r + k, 0, false, text);
            }
            ns_t over = p.start + radio_airtime(p);
            if(over > last) break;
            coming[text] = { r, net, p.start, over, false };
            board_radio.air.push_back(p);
            t = over + MS(300 + rand() % 900);
        }
        if(r == ROUNDS) break;
        /* just before the change: a packet that we relay, and one we have to acknowledge */
        radio_packet_t p = from_mt(r, 0, 0, MT_BROADCAST, 0x200000 + r, 3, false, "relay this");
        p.start = begins(r + 1) - radio_airtime(p) - MS(150);
        board_radio.air.push_back(p);
        p = from_mt(r, 0, 1, US, 0x300000 + r, 0, true, "for you");
        p.start = begins(r + 1) - radio_airtime(p) - MS(20);
        if(r % 2) board_radio.air.back() = p;
    }
    std::sort(board_radio.air.begin(), board_radio.air.end(), [](const radio_packet_t &a, const radio_packet_t &b) { return a.start < b.start; });
}

void presets_text(const char *text)
{
    auto i = coming.find(text);
    if(i != coming.end()) i->second.heard = true;
}
void presets_failed(uint32_t id) { if(asked.count(id)) failed_n[id]++; }

/* A DM to somebody whose key we do not have waits for the key. The key comes after the change. */
static uint32_t stranger(int round) { return 0xDD000000 + round; }
static void say_to(int round, uint32_t id)
{
    lz_mt_packet_t p = {};
    p.to = stranger(round); p.from = US; p.id = id; p.portnum = 1; p.hop_limit = 3; p.want_ack = true;
    p.plen = (uint8_t)strlen(strcpy((char *)p.payload, "for you alone"));
    asked[id] = round;
    if(!lz_backend_send(&p)) wrong("DM %x refused", (unsigned)id);
}

static void say(int round, uint32_t id, int which)
{
    static const uint32_t CHAN[3] = { 0, 101, 102 };
    lz_mt_packet_t p = {};
    p.to = MT_BROADCAST; p.from = US; p.id = id; p.portnum = 1; p.hop_limit = 3; p.chan = CHAN[which];
    p.plen = (uint8_t)strlen(strcpy((char *)p.payload, TEXT[which]));
    asked[id] = round;
    if(!lz_backend_send(&p)) wrong("message %x refused", (unsigned)id);
}

/* the last but one, LongSlow, with more time for MeshCore: then slots are better than hopping */
static int airtime(int round) { return both && round == ROUNDS - 1 ? LZ_AIRTIME_MC_FIRST : LZ_AIRTIME_DEFAULT; }

/* `rf` says what is in use */
static void look(int round)
{
    char b[5000], line[100];
    const mt_preset_t *p = plan[round].p;
    int slot = plan[round].slot ? plan[round].slot : mt_preset_auto_slot(p, "");
    lz_backend_tdm_info(b, sizeof b);
    snprintf(line, sizeof line, "\nMeshtastic preset: %s, frequency slot %d%s\n", p->name, slot, plan[round].slot ? "" : " (automatic)");
    if(!strstr(b, line)) wrong("`rf` does not say \"%s", line + 1);
    snprintf(line, sizeof line, "\nMeshtastic: %.3f MHz BW%.0f SF%d ", mt_preset_mhz(p, slot), p->khz, p->sf);
    if(!strstr(b, line)) wrong("`rf` does not say \"%s", line + 1);
    if(both && !strstr(b, airtime(round) ? "\nsharing: slots (they hear more with this preset)" : "\nsharing: hopping, ")) wrong("%s: %.60s", p->name, strstr(b, "\nsharing: "));
}

/* in every pass of the main loop */
void presets_run(ns_t now)
{
    static int round = 0, step = 0;
    if(round && step == 4 && now > begins(round) + MS(4000)) {
        step++;
        look(round);
        uint8_t key[32] = { 7, (uint8_t)round };
        lz_core_on_pubkey(stranger(round - 1), key);
    }
    if(round == ROUNDS) return;
    ns_t next = begins(round + 1);
    if(round && step == 0 && now > begins(round) + MS(3000)) {
        for(step = 1; step < 4; step++) say(round, 0xC000 + 16 * round + step, step - 1);
        if(both && !lz_backend_mc_send_public("to MeshCore")) wrong("MeshCore message refused");
    }
    if(step == 5 && now + MS(60) > next) {
        for(; step < 11; step++) say(round, 0xC000 + 16 * round + step, step % 3);
        say_to(round, 0xC000 + 16 * round + step);
    }
    if(now < next) return;
    round++; step = 0;
    if(lz_mt_radio_set(2, 0) || lz_mt_radio_set(plan[round].p->num, mt_preset_slots(plan[round].p) + 1) || lz_mt_radio_set(-1, 0) || lz_mt_radio_set(0, -1)) wrong("nonsense accepted");
    if(!lz_mt_radio_set(plan[round].p->num, plan[round].slot)) wrong("%s refused", plan[round].p->name);
    if(mt_radio().p != plan[round].p) wrong("another preset is in use");
    lz_backend_set_airtime(airtime(round));
}

bool presets_finish(ns_t end)
{
    int sent[2] = {}, on[ROUNDS + 1][2] = {}, acks = 0, relays = 0, hello[ROUNDS + 1] = {}, core[ROUNDS + 1] = {};
    for(const radio_packet_t &s : board_radio.sent) {
        const uint8_t *d = (const uint8_t *)s.data.data();
        if(s.sf == 7 && s.khz == 62.5f) {
            sent[1]++;
            for(int r = 1; r <= ROUNDS; r++) core[r] += s.start >= begins(r) && (r == ROUNDS || s.start < begins(r + 1));
            if(fabsf(s.mhz - 910.525f) > 0.0006f || s.cr != 5 || s.preamble != 32 || s.sync != 0x12 || s.ldro || s.tx500) wrong("a MeshCore frame with settings of another network");
            continue;
        }
        sent[0]++;
        int r = 0;
        while(r < ROUNDS && s.start >= begins(r + 1)) r++;
        mt_frame_t f;
        mt_data_t m;
        if(!mt_header_read(d, (int)s.data.size(), &f)) { wrong("no Meshtastic frame"); continue; }
        /* the settings of this round; or of the one before, if the change had to wait for the frame before */
        bool ok = false;
        for(int back = 0; back < 2 && !ok; back++) {
            if(back && (!r || s.start > begins(r) + MS(150))) break;     /* it was checking whether the channel is free */
            const mt_preset_t *p = plan[r - back].p;
            int slot = plan[r - back].slot ? plan[r - back].slot : mt_preset_auto_slot(p, "");
            if(fabsf(s.mhz - (902 + (slot - 0.5f) * p->khz / 1000)) > 0.0006f || s.sf != p->sf || s.khz != p->khz || s.cr != p->cr || s.preamble != 16 ||
               s.sync != 0x2B || s.ldro != (p->khz == 125) || s.tx500 != (p->khz == 500)) continue;
            mt_air_name_use(p);
            int ch = mt_channel_open(&f, &m);
            if(ch < 0) { wrong("%.1f s: %s with the hash 0x%02x", s.start / 1e9, p->name, f.channel_hash); ok = true; break; }
            ok = true;
            on[r - back][0]++;
            if(f.from != US) { relays++; if((f.id & 0xFFF) != (uint32_t)(r - back)) wrong("a relay for others"); }
            if(m.portnum == MT_PORT_ROUTING) { acks++; if((m.request_id & 0xFFF) != (uint32_t)(r - back)) wrong("an ack for others"); }
            if(m.portnum == MT_PORT_NODEINFO && f.to == MT_BROADCAST) hello[r - back]++;
            auto a = asked.find(f.id);
            if(a != asked.end()) {
                gone[f.id]++;
                if(a->second != r - back) wrong("message %x of round %d in round %d", (unsigned)f.id, a->second, r - back);
                if(ch != (int)(f.id % 16 < 5 ? f.id % 16 - 1 : f.id % 16 % 3)) wrong("message %x on channel %d", (unsigned)f.id, ch);
            }
        }
        if(!ok) wrong("%.2f s, round %d (%s): %.4f MHz SF%d %.1f kHz 4/%d, %d symbols, sync %02x, low data rate %d", s.start / 1e9, r, plan[r].p->name, s.mhz, s.sf, s.khz, s.cr, s.preamble, s.sync, s.ldro);
    }
    /* each message went out once, or was reported as not sent, once */
    int out = 0, not_sent = 0;
    for(auto &a : asked) {
        int n = gone[a.first], m = failed_n[a.first];
        out += n; not_sent += m;
        if(n + m != 1) wrong("message %x of round %d: sent %d times, reported %d times", (unsigned)a.first, a.second, n, m);
        if(a.first % 16 < 5 && !n) wrong("message %x, in the middle of round %d, not sent", (unsigned)a.first, a.second);
    }
    if(not_sent < 2 * ROUNDS) wrong("only %d messages waited when the preset changed", not_sent);
    char b[5000];
    unsigned queued = 0;
    lz_backend_tdm_info(b, sizeof b);
    sscanf(strstr(b, "\nrelays: "), "\nrelays: queued %u", &queued);
    if(!both && queued < 4) wrong("only %u relays waited", queued);
    if(relays) wrong("%d relays sent", relays);
    bool all = true;
    for(int r = 1; r <= ROUNDS; r++) {
        int n[2] = {}, could[2] = {}, say[2];
        for(auto &c : coming) {
            const heard_t &h = c.second;
            if(h.round != r) continue;
            bool free = true;                   /* we did not send meanwhile */
            for(const radio_packet_t &s : board_radio.sent) if(s.start < h.end && s.start + radio_airtime(s) > h.start) free = false;
            could[h.net] += free; n[h.net] += h.heard && free;
        }
        mt_preset_heard(plan[r].p, airtime(r), &say[0], &say[1]);
        bool ok = hello[r] == 1 && (!both || core[r] || r == ROUNDS);     /* nothing is sent in the last one */
        for(int k = 0; k < 1 + both; k++) ok &= could[k] >= 5 && n[k] * 100 >= could[k] * (both ? say[k] - 20 : 100);
        printf("%-34s %-12s %8.4f MHz: heard Meshtastic %d of %d", "", plan[r].p->name, mt_preset_mhz(plan[r].p, plan[r].slot ? plan[r].slot : mt_preset_auto_slot(plan[r].p, "")), n[0], could[0]);
        if(both) printf(" (%d %%, expected %d), MeshCore %d of %d (%d %%, expected %d)", could[0] ? n[0] * 100 / could[0] : 0, say[0], n[1], could[1], could[1] ? n[1] * 100 / could[1] : 0, say[1]);
        printf("; sent %d, NodeInfo %d%s\n", on[r][0], hello[r], ok ? "" : "   WRONG");
        all &= ok;
    }
    printf("%-34s sent %d for Meshtastic, %d for MeshCore; messages %d out, %d reported as not sent; relays given up %u, acks %d\n", "", sent[0], sent[1], out, not_sent, queued, acks);
    for(size_t i = 0; i < wrongs.size() && i < 12; i++) printf("%-34s WRONG: %s\n", "", wrongs[i].c_str());
    return all && wrongs.empty();
}
#else                                           /* a tree from before the presets */
bool presets_plan(void) { return true; }
void presets_scene(int, ns_t) {}
void presets_text(const char *) {}
void presets_failed(uint32_t) {}
void presets_run(ns_t) {}
bool presets_finish(ns_t) { printf("%-34s not in this source tree\n", ""); return true; }
#endif
