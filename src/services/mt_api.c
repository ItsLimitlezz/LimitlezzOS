/** Meshtastic client API messages — see mt_api.h. */
#include "mt_api.h"
#include "gps.h"
#include "mt_preset.h"
#include "mt_channels.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

/* ---------- protobuf writer ---------- */
typedef struct { uint8_t *b; int cap, n; bool err; } pbw_t;

static void w_raw(pbw_t *w, const void *data, int len)
{
    if(w->err || len < 0 || len > w->cap - w->n) { w->err = true; return; }
    if(len) memcpy(w->b + w->n, data, (size_t)len);
    w->n += len;
}

static void w_varint(pbw_t *w, uint64_t v)
{
    uint8_t t[10]; int n = 0;
    do { t[n] = v & 0x7F; v >>= 7; if(v) t[n] |= 0x80; n++; } while(v);
    w_raw(w, t, n);
}

static void w_key(pbw_t *w, int field, int wire) { w_varint(w, ((uint64_t)field << 3) | (unsigned)wire); }

/* *_always: optional fields and oneof members, which are sent even when zero */
static void w_uint_always(pbw_t *w, int field, uint64_t v) { w_key(w, field, 0); w_varint(w, v); }
static void w_uint(pbw_t *w, int field, uint64_t v) { if(v) w_uint_always(w, field, v); }
static void w_int(pbw_t *w, int field, int32_t v) { w_uint(w, field, (uint64_t)(int64_t)v); }

static void w_fixed32_always(pbw_t *w, int field, uint32_t v)
{
    uint8_t t[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    w_key(w, field, 5);
    w_raw(w, t, 4);
}
static void w_fixed32(pbw_t *w, int field, uint32_t v) { if(v) w_fixed32_always(w, field, v); }

static void w_float(pbw_t *w, int field, float f)
{
    uint32_t v;
    memcpy(&v, &f, 4);
    if(isfinite(f)) w_fixed32(w, field, v);
}

static void w_bytes(pbw_t *w, int field, const void *data, int len)
{
    w_key(w, field, 2);
    w_varint(w, (uint64_t)len);
    w_raw(w, data, len);
}

/* length of the valid UTF-8 sequence at s, 0 if invalid or cut short */
static int utf8_len(const uint8_t *s)
{
    if(s[0] < 0x80) return 1;
    int n = s[0] >= 0xC2 && s[0] <= 0xDF ? 2 : (s[0] & 0xF0) == 0xE0 ? 3 :
            s[0] >= 0xF0 && s[0] <= 0xF4 ? 4 : 0;
    for(int i = 1; i < n; i++) if((s[i] & 0xC0) != 0x80) return 0;
    if((s[0] == 0xE0 && s[1] < 0xA0) || (s[0] == 0xED && s[1] > 0x9F) ||
       (s[0] == 0xF0 && s[1] < 0x90) || (s[0] == 0xF4 && s[1] > 0x8F)) return 0;
    return n;
}

bool mt_api_text_ok(const uint8_t *s, int len)
{
    for(int i = 0; i < len; ) {
        uint8_t c[5] = { 0 };                            /* a character cut off by the end is not read beyond it */
        for(int k = 0; k < 4 && i + k < len; k++) c[k] = s[i + k];
        int l = utf8_len(c);
        if(!l || c[0] < 32 || c[0] == 127) return false;
        i += l;
    }
    return true;
}

/* Node names are cut to our field size and may end inside a character. A
 * protobuf string with invalid UTF-8 makes the app reject the whole message. */
static void w_str(pbw_t *w, int field, const char *str)
{
    char clean[48]; int n = 0;
    const uint8_t *s = (const uint8_t *)(str ? str : "");
    while(*s) {
        int l = utf8_len(s);
        if(l == 0) { s++; continue; }
        if(n + l > (int)sizeof clean) break;
        memcpy(clean + n, s, (size_t)l);
        n += l; s += l;
    }
    if(n) w_bytes(w, field, clean, n);
}

/* nested message: write the body, then slide it to make room for its length */
static int w_begin(pbw_t *w, int field) { w_key(w, field, 2); return w->n; }
static void w_end(pbw_t *w, int start)
{
    if(w->err) return;
    int len = w->n - start, ln = len > 127 ? 2 : 1;      /* bodies stay far below 16 KB */
    if(ln > w->cap - w->n) { w->err = true; return; }
    memmove(w->b + start + ln, w->b + start, (size_t)len);
    w->n = start;
    w_varint(w, (uint64_t)len);
    w->n += len;
}
static void w_empty(pbw_t *w, int field) { w_end(w, w_begin(w, field)); }

static pbw_t frame_begin(uint8_t *out, int cap, uint32_t frame_id)
{
    pbw_t w = { out, cap, 0, false };
    w_uint(&w, 1, frame_id);                             /* FromRadio.id */
    return w;
}
static int frame_end(const pbw_t *w) { return w->err ? -1 : w->n; }

/* ---------- node records ---------- */

/* the node table keeps display labels; turn them back into enum values */
static int hw_from_label(const char *label)
{
    if(!label[0] || strcmp(label, "Unknown") == 0) return 0;
    for(int i = 1; i <= 255; i++)
        if(strcmp(lz_svc_mt_hw_label(i), label) == 0) return i;
    return 0;
}

static int role_from_label(const char *label)
{
    for(int i = 0; i <= 12; i++)
        if(strcmp(lz_svc_mt_role_label(i), label) == 0) return i;
    return 0;
}

static void w_user_id(pbw_t *w, uint32_t num)
{
    char id[12];
    snprintf(id, sizeof id, "!%08x", (unsigned)num);
    w_str(w, 1, id);
}

static void w_self_user(pbw_t *w, const mt_api_self_t *self)
{
    w_user_id(w, self->num);
    w_str(w, 2, self->long_name);
    w_str(w, 3, self->short_name);
    w_uint(w, 5, MT_API_HW_TDECK);
    if(self->pubkey) w_bytes(w, 8, self->pubkey, 32);
    w_uint_always(w, 9, 0);                              /* is_unmessagable = false */
}

static void w_self_metrics(pbw_t *w, const mt_api_self_t *self)
{
    if(self->batt >= 0) w_uint_always(w, 1, (uint64_t)self->batt);
    w_float(w, 2, self->voltage);
    w_uint_always(w, 5, self->uptime_s);
}

static void w_self_node(pbw_t *w, const mt_api_self_t *self)
{
    int ni = w_begin(w, 4);                              /* FromRadio.node_info */
    w_uint(w, 1, self->num);
    int u = w_begin(w, 2); w_self_user(w, self); w_end(w, u);
    w_fixed32(w, 5, self->now);
    uint8_t pos[48];
    int n = lz_pos_packet(pos, sizeof pos, LZ_POS_EXACT);
    if(n) w_bytes(w, 3, pos, n);
    memset(pos, 0, sizeof pos);
    int dm = w_begin(w, 6); w_self_metrics(w, self); w_end(w, dm);
    w_uint(w, 10, 1);                                    /* is_favorite, as stock does for itself */
    w_end(w, ni);
}

static bool node_muted(uint32_t num)
{
    for(int i = 0; i < lz_svc_thread_count_all(); i++) {
        const lz_thread_rt *t = lz_svc_thread_at(i);
        if(t && !t->is_channel && t->net == LZ_NET_MT && t->node_num == num) return t->muted;
    }
    return false;
}

static void w_node(pbw_t *w, const lz_node_rt *nd)
{
    int ni = w_begin(w, 4);
    w_uint(w, 1, nd->num);
    if(nd->name[0]) {
        int u = w_begin(w, 2);
        w_user_id(w, nd->num);
        w_str(w, 2, nd->name);
        w_str(w, 3, nd->shortcode);
        w_uint(w, 5, (uint64_t)hw_from_label(nd->hw));
        w_uint(w, 7, (uint64_t)role_from_label(nd->role));
        if(nd->has_key) w_bytes(w, 8, nd->pubkey, 32);   /* apps need it to offer encrypted DMs */
        w_end(w, u);
    }
    if(nd->pos_flags & LZ_NODE_POS_VALID) {
        int p = w_begin(w, 3);
        w_fixed32_always(w, 1, (uint32_t)nd->lat_i);
        w_fixed32_always(w, 2, (uint32_t)nd->lon_i);
        if(nd->pos_flags & LZ_NODE_POS_ALT) w_uint_always(w, 3, (uint64_t)(int64_t)nd->alt_m);
        w_fixed32(w, 4, nd->pos_time);
        if(nd->pos_flags & LZ_NODE_POS_PREC) w_uint(w, 23, nd->precision_bits);
        w_end(w, p);
    }
    w_float(w, 4, nd->snr);
    w_fixed32(w, 5, nd->last_heard);
    if(nd->batt >= 0 || (nd->telem_flags & (LZ_NODE_TEL_VOLT | LZ_NODE_TEL_UPTIME))) {
        int m = w_begin(w, 6);
        if(nd->batt >= 0) w_uint_always(w, 1, (uint64_t)nd->batt);
        if(nd->telem_flags & LZ_NODE_TEL_VOLT) w_float(w, 2, nd->voltage_mv / 1000.0f);
        if(nd->telem_flags & LZ_NODE_TEL_UPTIME) w_uint_always(w, 5, nd->uptime_s);
        w_end(w, m);
    }
    w_uint(w, 10, nd->contact ? 1 : 0);
    w_uint(w, 13, node_muted(nd->num) ? 1 : 0);
    w_end(w, ni);
}

/* ---------- device description, shared by config sync and admin replies ---------- */

static void w_metadata(pbw_t *w)
{
    w_str(w, 1, MT_API_FW_VERSION);
    w_uint(w, 2, 24);                                    /* device_state_version of 2.7.26 */
    w_uint(w, 4, 1);                                     /* hasWifi */
    w_uint(w, 5, 1);                                     /* hasBluetooth */
    w_uint(w, 9, MT_API_HW_TDECK);
    w_uint(w, 11, 1);                                    /* hasPKC */
    /* excluded_modules: everything but Bluetooth. The bits above 0x4000 come from
     * 2.8 protobufs (status message, traffic, TAK, beacon); apps test them too. */
    w_uint(w, 12, 0x7DFFFu);
}

/* ---------- channels ----------
 * The app goes by the number of a channel. If it believes something else to be there than
 * what is, a message it sends to a number could reach other people than the user sees on
 * the phone: then it is not sent, until the app has read the channels again. */
#define CHANNELS_N MT_CHANNELS
#define NONE_OF_OURS (1ull << 32)
static uint64_t g_told[CHANNELS_N];                      /* id per number, as the app knows it */
static bool g_written;                                   /* by the app, since it was told last */
/* The precision of our position there that it has read, or wrote with success. What it wrote and
 * did not get is not in here: when the user tries again, that is no old copy. */
static struct { bool ok; uint32_t id; uint8_t bits; } g_read[CHANNELS_N];
static uint8_t  g_told_pos[CHANNELS_N], g_was_pos[CHANNELS_N];   /* position precision: as the app knows it, and for mt_api_channels_changed() */

void mt_api_channel_written(int index, uint32_t id, uint32_t bits, bool ok)
{
    if(index < 0 || index >= CHANNELS_N) return;
    g_told[index] = ok ? id : NONE_OF_OURS;
    g_told_pos[index] = (uint8_t)(bits > LZ_POS_EXACT ? LZ_POS_EXACT : bits);
    g_written = true;
}

static void read_put(int i, uint32_t id, uint8_t bits)
{
    for(int k = 0; k < CHANNELS_N; k++) if(g_read[k].id == id) g_read[k].ok = false;
    g_read[i].ok = true;
    g_read[i].id = id;
    g_read[i].bits = bits;
}

void mt_api_channels_taken(void)
{
    for(int i = 0; i < CHANNELS_N; i++) {
        const mt_channel_t *c = mt_channel_get(i);
        if(!c || g_told[i] != c->id) continue;
        read_put(i, c->id, g_told_pos[i]);
        /* it asked for more than it got: until it has read again, only turning down is clear */
        if(g_told_pos[i] != lz_pos_share(c->id)) g_read[i].ok = false;
    }
}

bool mt_api_channels_wrong(void)
{
    for(int i = 0; g_written && i < CHANNELS_N; i++) {
        const mt_channel_t *c = i ? mt_channel_get(i) : NULL;
        if(g_told[i] != (c ? c->id : 0) || (!i || c ? g_told_pos[i] != lz_pos_share(c ? c->id : 0) : false)) return true;
    }
    return false;
}

static bool chan_muted(uint32_t id)
{
    const lz_thread_rt *t = id ? lz_svc_chan_thread(id) : lz_svc_channel_thread();
    return t && t->muted;
}

/* With the real key, so that the app can share the channel: this goes to a phone that was
 * paired with the PIN, or over the USB cable, and nowhere else. */
static void w_channel(pbw_t *w, int index)
{
    const mt_channel_t *c = index > 0 ? mt_channel_get(index) : NULL;
    w_int(w, 1, index);
    int s = w_begin(w, 2);
    if(index == 0) { uint8_t psk = 1; w_bytes(w, 2, &psk, 1); }  /* default key, default name */
    if(c) {
        if(c->psk_len) w_bytes(w, 2, c->psk, c->psk_len);
        w_str(w, 3, c->name);
    }
    int share = index == 0 || c ? lz_pos_share(c ? c->id : 0) : 0;
    bool muted = (index == 0 || c) && chan_muted(c ? c->id : 0);
    if(share || muted) {                                 /* module_settings: position_precision, is_muted */
        int m = w_begin(w, 7);
        if(share) w_uint(w, 1, (uint64_t)share);
        if(muted) w_uint(w, 2, 1);
        w_end(w, m);
    }
    w_end(w, s);
    w_uint(w, 3, index == 0 ? 1 : c ? 2 : 0);            /* PRIMARY / SECONDARY / DISABLED */
    if(index < 0 || index >= CHANNELS_N) return;
    g_told[index] = c ? c->id : 0;
    g_told_pos[index] = (uint8_t)share;
    if(!index || c) read_put(index, c ? c->id : 0, (uint8_t)share);
}

bool mt_api_channel(int index, uint32_t *id)
{
    *id = 0;
    if(index == 0) return g_told[0] == 0;
    const mt_channel_t *c = mt_channel_get(index);
    if(!c || index >= CHANNELS_N || g_told[index] != c->id) return false;
    *id = c->id;
    return true;
}

int mt_api_channel_position(uint32_t id, uint32_t bits)
{
    if(bits > LZ_POS_EXACT) bits = LZ_POS_EXACT;
    for(int i = 0; i < CHANNELS_N; i++)
        if(g_read[i].ok && g_read[i].id == id) return bits == g_read[i].bits ? MT_POS_KEEP : (int)bits;
    return MT_POS_UNKNOWN;
}

bool mt_api_channels_changed(void)
{
    static uint32_t was[CHANNELS_N];
    bool changed = false;
    for(int i = 1; i < CHANNELS_N; i++) {
        const mt_channel_t *c = mt_channel_get(i);
        uint32_t id = c ? c->id : 0;
        changed |= id != was[i];
        was[i] = id;
    }
    for(int i = 0; i < CHANNELS_N; i++) {
        const mt_channel_t *c = mt_channel_get(i);
        uint8_t bits = (uint8_t)(c ? lz_pos_share(c->id) : 0);
        changed |= bits != g_was_pos[i];
        g_was_pos[i] = bits;
    }
    return changed;
}

#define CONFIG_LAST MT_API_CONFIGS
#define MODULE_LAST MT_API_MODULES
static void w_config_body(pbw_t *w, int which, const mt_api_self_t *self)
{
    switch(which) {
        case 1:                                          /* device: role CLIENT */
            w_uint(w, 7, self->nodeinfo_secs);
            break;
        case 2:                                          /* position */
            w_uint(w, 1, 3600);                          /* position_broadcast_secs */
            w_uint(w, 2, 1);                             /* position_broadcast_smart_enabled */
            { lz_pos_t p; w_uint(w, 3, lz_pos_get(&p) && p.src == LZ_POS_TYPED); }       /* fixed_position */
            w_uint(w, 7, 0x3);                           /* position_flags: the height, above sea level */
            w_uint(w, 10, 100);                          /* smart: metres, seconds */
            w_uint(w, 11, 300);
            w_uint(w, 13, lz_gps_state() == LZ_GPS_OFF ? 0 : lz_gps_state() == LZ_GPS_NONE ? 2 : 1);     /* gps_mode */
            break;
        case 5:                                          /* display */
            w_uint(w, 12, self->clock24 ? 0 : 1);        /* use_12h_clock */
            break;
        case 6:                                          /* lora: see mt_preset.h */
            w_uint(w, 1, 1);                             /* use_preset */
            if(mt_radio().p->num) w_uint(w, 2, mt_radio().p->num);
            w_uint(w, 7, 1);                             /* region US */
            w_uint(w, 8, MT_HOP_DEFAULT);
            w_uint(w, 9, 1);                             /* tx_enabled */
            w_uint(w, 10, self->tx_dbm);
            if(mt_radio().slot) w_uint(w, 11, (uint32_t)mt_radio().slot);      /* chosen by hand */
            w_uint(w, 13, 1);                            /* sx126x_rx_boosted_gain: we do, and share links say so */
            break;
        case 7:                                          /* bluetooth */
            w_uint(w, 1, 1);                             /* mode RANDOM_PIN = 0 */
            break;
        case 8:                                          /* security: never the private key */
            if(self->pubkey) w_bytes(w, 1, self->pubkey, 32);
            w_uint(w, 5, 1);                             /* serial_enabled */
            break;
        default: break;                                  /* defaults */
    }
}
static void w_config(pbw_t *w, int which, const mt_api_self_t *self)
{
    int c = w_begin(w, which);
    w_config_body(w, which, self);
    w_end(w, c);
}

int mt_api_section(int which, const mt_api_self_t *self, uint8_t *out, int cap)
{
    pbw_t w = { out, cap, 0, false };
    if(which) w_config_body(&w, which, self);
    else w_self_user(&w, self);
    return frame_end(&w);
}

/* ---------- config sync ----------
 * The apps rely on this order: my_info, UI config, own node, metadata, channels,
 * configs, module configs, other nodes, complete. */
enum {
    ST_MY_INFO = 0, ST_UI, ST_SELF, ST_METADATA,
    ST_CHANNEL,
    ST_CONFIG = ST_CHANNEL + CHANNELS_N,
    ST_MODULE = ST_CONFIG + CONFIG_LAST,
    ST_NODES  = ST_MODULE + MODULE_LAST,
    ST_COMPLETE, ST_DONE
};

void mt_api_sync_start(mt_api_sync_t *s, uint32_t nonce)
{
    s->nonce = nonce;
    s->step = nonce == MT_API_NONCE_NODES ? ST_SELF : ST_MY_INFO;
    s->node = 0;
}

int mt_api_sync_next(mt_api_sync_t *s, uint32_t frame_id, const mt_api_self_t *self,
                     const lz_node_rt *nodes, int node_count, uint8_t *out, int cap)
{
    if(s->step == ST_NODES) {
        while(s->node < node_count &&
              (nodes[s->node].net != LZ_NET_MT || nodes[s->node].num == self->num)) s->node++;
        if(s->node >= node_count) s->step = ST_COMPLETE;
    }
    if(s->step >= ST_DONE) return 0;

    pbw_t w = frame_begin(out, cap, frame_id);
    int m, st = s->step++;
    if(st == ST_MY_INFO) {
        int known = 1;
        for(int i = 0; i < node_count; i++)
            if(nodes[i].net == LZ_NET_MT && nodes[i].num != self->num) known++;
        m = w_begin(&w, 3);
        w_uint(&w, 1, self->num);
        w_uint(&w, 11, MT_API_MIN_APP_VERSION);
        w_str(&w, 13, MT_API_PIO_ENV);
        w_uint(&w, 15, (uint64_t)known);                 /* nodedb_count */
        w_end(&w, m);
    } else if(st == ST_UI) {
        w_empty(&w, 17);                                 /* deviceuiConfig: defaults */
    } else if(st == ST_SELF) {
        w_self_node(&w, self);
        if(s->nonce == MT_API_NONCE_NODES) s->step = ST_NODES;
    } else if(st == ST_METADATA) {
        m = w_begin(&w, 13); w_metadata(&w); w_end(&w, m);
    } else if(st < ST_CONFIG) {
        m = w_begin(&w, 10); w_channel(&w, st - ST_CHANNEL); w_end(&w, m);
        if(st == ST_CHANNEL + CHANNELS_N - 1) g_written = false;
    } else if(st < ST_MODULE) {
        m = w_begin(&w, 5); w_config(&w, st - ST_CONFIG + 1, self); w_end(&w, m);
    } else if(st < ST_NODES) {
        m = w_begin(&w, 9); w_empty(&w, st - ST_MODULE + 1); w_end(&w, m);  /* all modules off */
        if(s->step == ST_NODES && s->nonce == MT_API_NONCE_CONFIG) s->step = ST_COMPLETE;
    } else if(st == ST_NODES) {
        w_node(&w, &nodes[s->node++]);
        s->step = ST_NODES;
    } else {
        w_uint_always(&w, 7, s->nonce);                  /* config_complete_id */
    }
    return frame_end(&w);
}

int mt_api_show(uint32_t frame_id, uint64_t one, const mt_api_self_t *self, uint8_t *out, int cap)
{
    pbw_t w = frame_begin(out, cap, frame_id);
    int m;
    if(one == MT_SHOW_OWNER) { w_self_node(&w, self); return frame_end(&w); }
    for(int i = 1; i <= CONFIG_LAST; i++) if(one == MT_SHOW_CONFIG(i)) {
        m = w_begin(&w, 5); w_config(&w, i, self); w_end(&w, m);
        return frame_end(&w);
    }
    for(int i = 1; i <= MODULE_LAST; i++) if(one == MT_SHOW_MODULE(i)) {
        m = w_begin(&w, 9); w_empty(&w, i); w_end(&w, m);
        return frame_end(&w);
    }
    return 0;
}

/* ---------- MeshPacket and small frames ---------- */

int mt_api_packet(uint32_t frame_id, const mt_api_packet_t *p, uint8_t *out, int cap)
{
    uint8_t data[300];
    int dn = mt_data_encode(data, sizeof data, &p->data);
    if(dn < 0) return -1;
    pbw_t w = frame_begin(out, cap, frame_id);
    int m = w_begin(&w, 2);
    w_fixed32(&w, 1, p->from);
    w_fixed32(&w, 2, p->to);
    w_uint(&w, 3, p->channel);
    w_bytes(&w, 4, data, dn);
    w_fixed32(&w, 6, p->id);
    w_fixed32(&w, 7, p->rx_time);
    w_float(&w, 8, p->snr);
    w_uint(&w, 9, p->hop_limit);
    w_uint(&w, 10, p->want_ack ? 1 : 0);
    w_int(&w, 12, p->rssi);
    w_uint(&w, 14, p->via_mqtt ? 1 : 0);
    w_uint(&w, 15, p->hop_start);
    if(p->pki && p->pubkey) w_bytes(&w, 16, p->pubkey, 32);
    w_uint(&w, 17, p->pki ? 1 : 0);
    w_uint(&w, 18, p->next_hop);
    w_uint(&w, 19, p->relay_node);
    w_uint(&w, 21, p->over_lora ? 1 : 0);                /* TRANSPORT_LORA */
    w_end(&w, m);
    return frame_end(&w);
}

int mt_api_queue_status(uint32_t frame_id, int res, int free_slots, uint32_t packet_id,
                        uint8_t *out, int cap)
{
    pbw_t w = frame_begin(out, cap, frame_id);
    int m = w_begin(&w, 11);
    w_int(&w, 1, res);
    w_uint(&w, 2, (uint64_t)(free_slots > 0 ? free_slots : 0));
    w_uint(&w, 3, MT_API_QUEUE_LEN);
    w_uint(&w, 4, packet_id);
    w_end(&w, m);
    return frame_end(&w);
}

int mt_api_rebooted(uint32_t frame_id, uint8_t *out, int cap)
{
    pbw_t w = frame_begin(out, cap, frame_id);
    w_uint(&w, 8, 1);
    return frame_end(&w);
}

int mt_api_notice(uint32_t frame_id, uint32_t reply_id, uint32_t now, const char *text, uint8_t *out, int cap)
{
    pbw_t w = frame_begin(out, cap, frame_id);
    int m = w_begin(&w, 16);                             /* clientNotification */
    if(reply_id) w_uint_always(&w, 1, reply_id);
    w_fixed32(&w, 2, now);
    w_uint(&w, 3, 30);                                   /* WARNING */
    w_bytes(&w, 4, text, (int)strlen(text));
    w_end(&w, m);
    return frame_end(&w);
}

/* ---------- reader ---------- */
typedef mt_api_field_t pbf_t;

static bool r_varint(const uint8_t *b, int len, int *pos, uint64_t *out)
{
    uint64_t v = 0;
    for(int sh = 0; *pos < len && sh < 64; sh += 7) {
        uint8_t x = b[(*pos)++];
        v |= (uint64_t)(x & 0x7F) << sh;
        if(!(x & 0x80)) { *out = v; return true; }
    }
    return false;
}

bool mt_api_field(const uint8_t *b, int len, int *pos, mt_api_field_t *f)
{
    uint64_t key;
    if(!r_varint(b, len, pos, &key)) return false;
    f->field = (int)(key >> 3);
    f->wire = (int)(key & 7);
    f->p = NULL;
    f->v = 0;
    switch(f->wire) {
        case 0: return r_varint(b, len, pos, &f->v);
        case 1: if(len - *pos < 8) return false; *pos += 8; return true;
        case 2:
            if(!r_varint(b, len, pos, &f->v) || f->v > (uint64_t)(len - *pos)) return false;
            f->p = b + *pos;
            *pos += (int)f->v;
            return true;
        case 5:
            if(len - *pos < 4) return false;
            f->v = (uint32_t)b[*pos] | ((uint32_t)b[*pos + 1] << 8) |
                   ((uint32_t)b[*pos + 2] << 16) | ((uint32_t)b[*pos + 3] << 24);
            *pos += 4;
            return true;
        default: return false;
    }
}

static bool r_packet(const uint8_t *b, int len, mt_api_packet_t *p)
{
    int pos = 0;
    pbf_t f;
    while(pos < len) {
        if(!mt_api_field(b, len, &pos, &f)) return false;
        if(f.wire == 5) {
            if(f.field == 1) p->from = (uint32_t)f.v;
            else if(f.field == 2) p->to = (uint32_t)f.v;
            else if(f.field == 6) p->id = (uint32_t)f.v;
        } else if(f.wire == 0) {
            if(f.field == 3) p->channel = f.v > 255 ? 255 : (uint8_t)f.v;
            else if(f.field == 9) p->hop_limit = f.v > 7 ? 7 : (uint8_t)f.v;
            else if(f.field == 10) p->want_ack = f.v != 0;
            else if(f.field == 17) p->pki = f.v != 0;
        } else if(f.wire == 2 && f.field == 4) {
            if(!mt_data_decode(f.p, (int)f.v, &p->data)) return false;
            p->has_data = true;
        }
    }
    return true;
}

bool mt_api_toradio(const uint8_t *buf, int len, mt_api_toradio_t *out)
{
    memset(out, 0, sizeof *out);
    int pos = 0;
    pbf_t f;
    while(pos < len) {
        if(!mt_api_field(buf, len, &pos, &f)) return false;
        if(f.field == 1 && f.wire == 2) {
            memset(&out->packet, 0, sizeof out->packet);
            if(!r_packet(f.p, (int)f.v, &out->packet)) return false;
            out->kind = MT_TORADIO_PACKET;
        } else if(f.field == 3 && f.wire == 0) {
            out->kind = MT_TORADIO_WANT_CONFIG;
            out->nonce = (uint32_t)f.v;
        } else if(f.field == 4 && f.wire == 0) {
            out->kind = MT_TORADIO_DISCONNECT;
        } else if(f.field == 7 && f.wire == 2) {
            out->kind = MT_TORADIO_HEARTBEAT;
            out->nonce = 0;
            int hp = 0;
            pbf_t h;
            while(hp < (int)f.v) {
                if(!mt_api_field(f.p, (int)f.v, &hp, &h)) return false;
                if(h.field == 1 && h.wire == 0) out->nonce = (uint32_t)h.v;
            }
        }
    }
    return true;
}

/* ---------- requests to this radio ---------- */

static void local_admin(const mt_api_self_t *self, const mt_data_t *req, mt_api_local_t *out)
{
    pbf_t f = { 0 }, x;
    int pos = 0;
    while(pos < req->plen) {
        if(!mt_api_field(req->payload, req->plen, &pos, &x)) { out->error = MT_ROUTE_BAD_REQUEST; return; }
        if(x.field != 101) f = x;                        /* 101 = session_passkey */
    }
    pbw_t w = { out->reply.payload, MT_DATA_PAYLOAD_MAX, 0, false };
    int m;
    switch(f.field) {
        case 1:                                          /* get_channel_request = index + 1 */
            if(f.v < 1 || f.v > CHANNELS_N) { out->error = MT_ROUTE_BAD_REQUEST; return; }
            m = w_begin(&w, 2); w_channel(&w, (int)f.v - 1); w_end(&w, m);
            break;
        case 3:                                          /* get_owner_request */
            m = w_begin(&w, 4); w_self_user(&w, self); w_end(&w, m);
            break;
        case 5:                                          /* get_config_request: Config field - 1 */
            if(f.v >= CONFIG_LAST) { out->error = MT_ROUTE_BAD_REQUEST; return; }
            m = w_begin(&w, 6); w_config(&w, (int)f.v + 1, self); w_end(&w, m);
            break;
        case 7:                                          /* get_module_config_request */
            if(f.v >= MODULE_LAST) { out->error = MT_ROUTE_BAD_REQUEST; return; }
            m = w_begin(&w, 8); w_empty(&w, (int)f.v + 1); w_end(&w, m);
            break;
        case 12:                                         /* get_device_metadata_request */
            m = w_begin(&w, 13); w_metadata(&w); w_end(&w, m);
            break;
        case 0: case 10: case 14: case 16: case 19: case 44:     /* questions about what the T-Deck does not have */
            out->error = MT_ROUTE_NOT_AUTHORIZED;
            return;
        default: out->change = true; return;
    }
    w_bytes(&w, 101, self->session_key, (int)sizeof self->session_key);
    if(w.err) { out->error = MT_ROUTE_TOO_LARGE; return; }
    out->reply.portnum = MT_PORT_ADMIN;
    out->reply.plen = (uint8_t)w.n;
    out->has_reply = true;
}

void mt_api_local_request(const mt_api_self_t *self, const mt_data_t *req, mt_api_local_t *out)
{
    memset(out, 0, sizeof *out);
    if(req->portnum == MT_PORT_ADMIN) {
        local_admin(self, req, out);
    } else if(req->portnum == MT_PORT_TELEMETRY && req->want_response) {
        int pos = 0, want = 0;
        pbf_t f;
        while(pos < req->plen && mt_api_field(req->payload, req->plen, &pos, &f))
            if(f.wire == 2) want = f.field;
        if(want != 2) { out->error = MT_ROUTE_NO_RESPONSE; return; }   /* device_metrics only */
        pbw_t w = { out->reply.payload, MT_DATA_PAYLOAD_MAX, 0, false };
        w_fixed32(&w, 1, self->now);
        int m = w_begin(&w, 2); w_self_metrics(&w, self); w_end(&w, m);
        out->reply.portnum = MT_PORT_TELEMETRY;
        out->reply.plen = (uint8_t)w.n;
        out->has_reply = true;
    } else if(req->portnum == MT_PORT_POSITION && req->want_response) {
        int n = lz_pos_packet(out->reply.payload, MT_DATA_PAYLOAD_MAX, LZ_POS_EXACT);
        if(!n) { out->error = MT_ROUTE_NO_RESPONSE; return; }
        out->reply.portnum = MT_PORT_POSITION;
        out->reply.plen = (uint8_t)n;
        out->has_reply = true;
    } else if(req->want_response) {
        out->error = MT_ROUTE_NO_RESPONSE;
    }
}
