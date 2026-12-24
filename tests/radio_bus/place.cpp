/* Where we are: on the air only where it is shared, and as precise as chosen there, whoever
 * asks for it. Looks into every frame that was sent. */
#include "keys.h"
#if __has_include("services/mt_position.h")
#include <string.h>
#include "services/mesh.h"
#include "services/mtproto.h"
#include "services/mt_channels.h"
#include "services/mt_position.h"
#include "services/gps.h"

static const uint32_t WE = 0x11223344, THEY = 0x433E1D20, FAMILY = 101, CLUB = 102;
static const int32_t LAT = 473769123, LON = 85417456;
static int g_saves;

extern "C" {
bool inside_rx(int net, const void *data, int len);
bool lz_backend_send(lz_mt_packet_t *p);
/* what mt_position.c needs of the rest */
uint32_t lz_tick_ms(void) { return millis(); }
bool lz_chan_known(void) { return true; }
const char *lz_chan_name(const mt_channel_t *c) { return c->name; }
bool lz_chan_is_open(const mt_channel_t *c) { return c->psk_len <= 1; }
const mt_channel_t *lz_chan_by_id(uint32_t id)
{
    for(int i = 1; id && i < MT_CHANNELS; i++) if(mt_channel_get(i) && mt_channel_get(i)->id == id) return mt_channel_get(i);
    return NULL;
}
int  lz_store_load_position(bool (*)(const char *, void *), void *) { return 0; }
bool lz_store_save_position(const char *text, bool (*parse)(const char *, void *)) { g_saves++; char b[200]; snprintf(b, sizeof b, "%.*s", (int)strcspn(text, "\n"), text); return parse(b, NULL); }
bool lz_svc_save_due(uint32_t due) { return (int32_t)(millis() - due) >= 0; }
int  lz_svc_mt_online(void) { return 1; }
void lz_svc_pos_moved(void) {}
void lz_svc_ui_later(void) {}
const char *lz_fmt_ago(uint32_t, char *b, size_t) { return strcpy(b, "?"); }
void lz_mtc_own_position(const lz_mt_packet_t *) {}
}

static struct { unsigned step; int wrong; } at;

static void ask(int slot, uint32_t id, uint32_t to)          /* another node: "where are you?" */
{
    mt_data_t d = {};
    mt_frame_t f = {};
    uint8_t b[80];
    f.from = THEY; f.to = to; f.id = id; f.want_ack = to == WE; f.hop_limit = f.hop_start = 0; f.channel_hash = (uint8_t)mt_channel_hash_at(slot);
    d.portnum = MT_PORT_POSITION; d.want_response = true; d.has_bitfield = true;
    int n = mt_data_encode(b + MT_HEADER_LEN, sizeof b - MT_HEADER_LEN, &d);
    mt_crypt_at(slot, b + MT_HEADER_LEN, n, f.from, f.id);
    mt_header_write(b, &f);
    at.wrong += !inside_rx(0, b, MT_HEADER_LEN + n);
}
static bool app(uint32_t chan, uint32_t id, bool question = false)     /* the phone app sends where the phone is, exact */
{
    lz_mt_packet_t p = {};
    p.to = 0xFFFFFFFF; p.from = WE; p.id = id; p.portnum = MT_PORT_POSITION; p.hop_limit = 3; p.chan = chan; p.want_response = question;
    uint8_t *b = p.payload;
    *b++ = 0x0D; for(int i = 0; i < 4; i++) *b++ = (uint8_t)((uint32_t)LAT >> (8 * i));
    *b++ = 0x15; for(int i = 0; i < 4; i++) *b++ = (uint8_t)((uint32_t)LON >> (8 * i));
    *b++ = 0x18; *b++ = 0x99; *b++ = 3; *b++ = 0xB8; *b++ = 1; *b++ = 32;
    p.plen = (uint8_t)(b - p.payload);
    return lz_backend_send(&p);
}

void place_run(ns_t now)
{
    static const uint32_t WHEN[] = { 0, 5, 9, 13, 17, 21, 45, 65, 75, 85, 270, 400, 410 };      /* s */
    if(at.step) lz_pos_poll();
    if(at.step == sizeof WHEN / sizeof *WHEN || now < MS(1000.0 * WHEN[at.step])) return;
    switch(at.step++) {
        case 0: {
            mt_channel_t f = { FAMILY, "Family", { 1, 2, 3 }, 32 }, c = { CLUB, "Club", { 1 }, 1 };
            mt_channel_set(1, &f); mt_channel_set(2, &c);
            lz_pos_load(true);
            lz_pos_from_gps(LAT, LON, true, 409, 9);
            break;
        }
        /* nothing is shared */
        case 1: ask(0, 0xC001, WE); break;
        case 2: ask(1, 0xC002, WE); break;
        case 3: ask(1, 0xC003, 0xFFFFFFFF); break;
        case 4: at.wrong += app(0, 0xD001) + app(FAMILY, 0xD002) + app(CLUB, 0xD003); break;
        case 5: at.wrong += !app(FAMILY, 0xD004, true); break;
        /* two channels are; the third is not */
        case 6: at.wrong += lz_pos_share_set(FAMILY, 13) != LZ_POS_OK; at.wrong += lz_pos_share_set(0, 16) != LZ_POS_OK; break;
        case 7: ask(1, 0xC011, WE); break;
        case 8: ask(0, 0xC012, WE); break;                              /* so soon again: only an ack */
        case 9: at.wrong += !app(0, 0xD011) + !app(FAMILY, 0xD012) + app(CLUB, 0xD013); break;
        case 10: ask(0, 0xC013, WE); break;
        /* turned off while one waits to be sent */
        case 11: at.wrong += !app(FAMILY, 0xD021); at.wrong += lz_pos_share_set(FAMILY, 0) != LZ_POS_OK; break;
        case 12: ask(1, 0xC021, WE); at.wrong += app(FAMILY, 0xD022); break;
    }
}

bool place_judge(void)
{
    int answers = 0, refused = 0, acks = 0, timer = 0, by_app = 0, names = 0, questions = 0, bad = at.wrong, unread = 0;
    for(const radio_packet_t &p : board_radio.sent) {
        mt_frame_t f;
        mt_data_t d;
        if(!mt_header_read((const uint8_t *)p.data.data(), (int)p.data.size(), &f) || f.from != WE) continue;
        int slot = mt_channel_open(&f, &d);
        if(slot < 0) { unread++; continue; }
        for(int i = 0; i + 4 <= d.plen; i++) {               /* the exact place, in any kind of message, as a number or a part of one */
            int32_t v = (int32_t)((uint32_t)d.payload[i] | (uint32_t)d.payload[i + 1] << 8 | (uint32_t)d.payload[i + 2] << 16 | (uint32_t)d.payload[i + 3] << 24);
            bad += v == LAT || v == LON;
        }
        names += d.portnum == MT_PORT_NODEINFO;
        if(d.portnum == MT_PORT_ROUTING) {
            int err = mt_routing_error(d.payload, d.plen);
            if(err == MT_ROUTE_NO_RESPONSE) { refused++; bad += d.request_id != 0xC001 && d.request_id != 0xC002 && d.request_id != 0xC021; }
            else { acks++; bad += err || d.request_id != 0xC012; }
        }
        if(d.portnum != MT_PORT_POSITION) continue;
        if(!d.plen) { questions++; bad += f.id != 0xD004 || !d.want_response; continue; }
        mt_position_t m;
        int bits = slot == 0 ? 16 : slot == 1 ? 13 : 0;
        bool right = mt_position_decode(d.payload, d.plen, &m) && bits && m.precision_bits == bits && m.latitude_i == lz_pos_round(LAT, bits) &&
                     m.longitude_i == lz_pos_round(LON, bits) && !m.has_alt && p.start > MS(45000) && !(slot == 1 && p.start > MS(400000));
        bad += !right;
        if(d.request_id) { answers++; bad += f.to != THEY || (d.request_id == 0xC011 ? slot != 1 : d.request_id == 0xC013 ? slot != 0 : true); }
        else if(f.id >= 0xD000 && f.id < 0xE000) { by_app++; bad += f.id != (slot ? 0xD012 : 0xD011); }
        else timer++;
    }
    bool ok = !bad && !unread && at.step == 13 && answers == 2 && refused == 3 && acks == 1 && by_app == 2 && timer == 2 && names && questions == 1;
    printf("%-34s sent by the timer %d, as answers %d, for the app %d; not told %d, told lately %d; %d of our names; wrong %d, unreadable %d\n", "",
           timer, answers, by_app, refused, acks, names, bad, unread);
    return ok;
}
#else                                           /* a tree from before that */
void place_run(ns_t) {}
bool place_judge(void) { printf("%-34s not in this source tree\n", ""); return true; }
#endif
