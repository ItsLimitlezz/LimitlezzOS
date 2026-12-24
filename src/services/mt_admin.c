/** Settings from the phone app — see mt_admin.h. */
#include "mt_admin.h"
#include "mt_channels.h"
#include "mt_position.h"
#include "mt_preset.h"
#include "gps.h"
#include "cold_mem.h"
#include "timekeep.h"
#include <stdio.h>
#include <string.h>

const uint8_t MT_ADMIN_TX_DBM[4] = { 2, 8, 17, 22 };

#define WAIT_MS    120000u        /* so long after the last message a change that was begun can still go on */
#define NODES_MAX  8

/* AdminMessage */
enum { SET_OWNER = 32, SET_CHANNEL, SET_CONFIG, SET_MODULE, FAVORITE = 39, NO_FAVORITE, FIXED_POS, NO_FIXED_POS, SET_TIME,
       IGNORE = 47, NO_IGNORE, TOGGLE_MUTE, BEGIN = 64, COMMIT, RESET_ALL = 94, RESTART_OTA, RESTART = 97, POWER_OFF, RESET_CONFIG, FORGET_NODES };

/* What will be in force once it is all applied. Holds channel keys: wiped after use. */
typedef struct {
    bool     used, open, broken;                  /* open: begin came. broken: one was refused, so none will do */
    uint32_t last_ms;
    uint64_t show;
    char     long_name[24], short_name[6];
    lz_phone_settings_t set;
    int      preset, slot;                        /* as in lz_mt_radio_set() */
    bool     channels;                            /* ch[] is wanted */
    mt_channel_t ch[MT_CHANNELS];
    int8_t   mute[MT_CHANNELS];                   /* -1 = as it is */
    int8_t   share[MT_CHANNELS];                  /* the precision of our position there. -1 = as it is */
    int8_t   wish[MT_CHANNELS];                   /* it asked for this, see g_wish. 0 = it did not */
    enum { PLACE_KEEP, PLACE_SET, PLACE_HERE, PLACE_REMOVE } place;      /* the fixed position. HERE: where we are now */
    mt_position_t at;                             /* SET */
    const char *tell;                             /* for the app, once it is applied */
    struct { uint32_t num; uint8_t what; } node[NODES_MAX];
    int      nodes;
    uint8_t  own[128];                            /* a section as we would tell it */
} draft_t;
static draft_t *g_d;

static void drop(void)
{
    volatile uint8_t *b = (volatile uint8_t *)g_d;
    for(size_t n = g_d ? sizeof *g_d : 0; n; n--) *b++ = 0;
}
void mt_admin_drop(void) { drop(); }

/* A channel that anyone can read gets more of our position only if the phone asks for it twice:
 * the first time can be from the link of somebody else, like "our region moved to MediumFast".
 * This is the first time, once it was applied. */
#define WISH_MS (10 * 60 * 1000u)
static struct { uint32_t id, ms; uint8_t bits; } g_wish[MT_CHANNELS];     /* bits 0 = none */

void mt_admin_link_gone(void) { drop(); memset(g_wish, 0, sizeof g_wish); }

static bool wished(uint32_t id, int bits)
{
    for(int i = 0; i < MT_CHANNELS; i++)
        if(g_wish[i].id == id && g_wish[i].bits >= bits && g_d->last_ms - g_wish[i].ms <= WISH_MS) return true;
    return false;
}

static void wish_put(uint32_t id, int bits)
{
    int at = -1;
    for(int i = 0; i < MT_CHANNELS; i++) {
        if(g_wish[i].id && !lz_chan_by_id(g_wish[i].id)) g_wish[i].bits = 0;
        if(g_wish[i].bits && g_wish[i].id == id) { at = i; break; }
        if(!g_wish[i].bits) at = i;
    }
    if(at < 0) return;                            /* cannot be: as many as there can be channels */
    g_wish[at].id = id;
    g_wish[at].bits = (uint8_t)bits;
    g_wish[at].ms = g_d->last_ms;
}

bool mt_admin_open(uint32_t now_ms) { return g_d && g_d->open && now_ms - g_d->last_ms <= WAIT_MS; }

static bool draft_ready(void)
{
    if(!g_d) g_d = (draft_t *)lz_cold_calloc(1, sizeof *g_d);
    if(!g_d || g_d->used) return g_d != NULL;
    const lz_identity_t *me = lz_svc_identity();
    snprintf(g_d->long_name, sizeof g_d->long_name, "%s", me->long_name);
    snprintf(g_d->short_name, sizeof g_d->short_name, "%s", me->short_name);
    lz_phone_settings(&g_d->set);
    g_d->preset = mt_radio().p->num;
    g_d->slot = mt_radio().slot;
    for(int i = 1; i < MT_CHANNELS; i++) if(mt_channel_get(i)) g_d->ch[i] = *mt_channel_get(i);
    memset(g_d->mute, -1, sizeof g_d->mute);
    memset(g_d->share, -1, sizeof g_d->share);
    g_d->used = true;
    return true;
}

static int refuse(mt_admin_out_t *out, int error, const char *why) { out->why = why; return error; }
#define NO(why)  refuse(out, MT_ROUTE_NOT_AUTHORIZED, why)
#define BAD(why) refuse(out, MT_ROUTE_BAD_REQUEST, why)

/* ---------- comparing with what we told the app ---------- */

/* the last field with this number; one that is absent is 0 */
static mt_api_field_t field_of(const uint8_t *b, int n, int field)
{
    mt_api_field_t f, got = { field, 0, 0, NULL };
    for(int at = 0; at < n && mt_api_field(b, n, &at, &f); ) if(f.field == field) got = f;
    return got;
}

static bool same_field(const mt_api_field_t *a, const mt_api_field_t *b)
{
    return a->v == b->v && (!a->v || (!a->p && !b->p) || (a->p && b->p && !memcmp(a->p, b->p, (size_t)a->v)));
}

static bool among(int field, const uint8_t *list)
{
    while(*list && *list != field) list++;
    return *list != 0;
}

/* Apps send back a whole section with one value changed. Is anything different but the
 * fields `may`? 1 = yes, 0 = no, -1 = malformed */
static int other_change(const uint8_t *ours, int on, const uint8_t *theirs, int tn, const uint8_t *may, bool absent_is_zero)
{
    mt_api_field_t f;
    int other = 0;
    for(int at = 0; at < tn; ) {
        if(!mt_api_field(theirs, tn, &at, &f)) return -1;
        mt_api_field_t o = field_of(ours, on, f.field);
        if(!among(f.field, may) && !same_field(&o, &f) && (f.v || absent_is_zero)) other = 1;
    }
    for(int at = 0; absent_is_zero && at < on && mt_api_field(ours, on, &at, &f); ) {
        mt_api_field_t t = field_of(theirs, tn, f.field);
        if(!among(f.field, may) && !same_field(&f, &t)) other = 1;
    }
    return other;
}

/* ---------- the requests ---------- */

/* cap: with the 0. An empty name means: as it is. */
static bool name_take(const mt_api_field_t *f, char *out, int cap)
{
    bool blank = true;
    if(!f->v) return true;
    if(!f->p || f->v >= (uint64_t)cap || !mt_api_text_ok(f->p, (int)f->v)) return false;
    for(int i = 0; i < (int)f->v; i++) blank &= f->p[i] == ' ';
    if(blank) return false;
    memcpy(out, f->p, (size_t)f->v);
    out[f->v] = 0;
    return true;
}

static int set_owner(const mt_api_self_t *self, const uint8_t *b, int n, mt_admin_out_t *out)
{
    uint8_t *own = g_d->own;
    int on = mt_api_section(0, self, own, sizeof g_d->own);
    out->show = MT_SHOW_OWNER;
    int other = other_change(own, on, b, n, (const uint8_t *)"\2\3", false);
    if(other < 0) return BAD(NULL);
    if(field_of(b, n, 6).v) return NO("The T-Deck has no licensed (ham) mode");
    if(field_of(b, n, 9).v) return NO("The T-Deck always takes messages");
    if(other) return NO("Only the name can be changed here");
    mt_api_field_t l = field_of(b, n, 2), s = field_of(b, n, 3);
    if(!l.v && !s.v) return BAD("The name is empty");
    if(l.v > 23) return BAD("The long name is too long: 23 letters at most, an emoji counts as 4");
    if(s.v > 4) return BAD("The short name is too long: 4 letters at most, an emoji counts as 4");
    if(!name_take(&l, g_d->long_name, sizeof g_d->long_name) || !name_take(&s, g_d->short_name, sizeof g_d->short_name))
        return BAD("This name cannot be used");
    return MT_ROUTE_NONE;
}

static int set_lora(const uint8_t *b, int n, const uint8_t *own, int on, mt_admin_out_t *out)
{
    /* May differ: preset 2, power 10, slot 11. And 3 to 5, bandwidth and the like: with a preset
     * they mean nothing, but the official firmware puts them in its share links. */
    int other = other_change(own, on, b, n, (const uint8_t *)"\2\3\4\5\12\13", true);
    if(other < 0) return BAD(NULL);
    if(!field_of(b, n, 1).v) return NO("The T-Deck only has presets, no LoRa settings of your own");
    if(field_of(b, n, 7).v != 1) return NO("The T-Deck is for the region US only");
    if(field_of(b, n, 14).v) return NO("The T-Deck has frequency slots, but no frequency of your own");
    if(other) return NO("LoRa: only preset, frequency slot and transmit power can be changed from the phone");
    uint64_t preset = field_of(b, n, 2).v, slot = field_of(b, n, 11).v;
    const mt_preset_t *p = preset < 256 ? mt_preset_by((int)preset) : NULL;
    if(!p) return BAD("The T-Deck does not have this preset");
    if(slot > 9999 || !lz_mt_radio_ok(p->num, (int)slot)) {
        static char why[64];
        snprintf(why, sizeof why, "%s has the frequency slots 1 to %d, 0 = automatic", p->name, mt_preset_slots(p));
        return BAD(why);
    }
    g_d->preset = p->num;
    g_d->slot = (int)slot;
    uint64_t dbm = field_of(b, n, 10).v;          /* 0 = as much as there is */
    for(int i = 0; i < 4; i++) if(dbm == MT_ADMIN_TX_DBM[i] || (!dbm && i == 3)) { g_d->set.tx = (uint8_t)i; return MT_ROUTE_NONE; }
    return BAD("Transmit power: 2, 8, 17 or 22 dBm");
}

static int set_display(const uint8_t *b, int n, const uint8_t *own, int on, mt_admin_out_t *out)
{
    int other = other_change(own, on, b, n, (const uint8_t *)"\14", true);
    if(other < 0) return BAD(NULL);
    if(other) return NO("Display: only the 12-hour clock can be changed from the phone");
    g_d->set.clock24 = !field_of(b, n, 12).v;
    return MT_ROUTE_NONE;
}

/* A typed place is what they call a fixed position. Some apps send the place itself before
 * this section, some after it, and some only this. */
static int set_position(const uint8_t *b, int n, const uint8_t *own, int on, mt_admin_out_t *out)
{
    int other = other_change(own, on, b, n, (const uint8_t *)"\3\15", true);
    if(other < 0) return BAD(NULL);
    if(other) return NO("Position: only the fixed position and the GPS switch can be changed from the phone");
    uint64_t gps = field_of(b, n, 13).v;
    if(gps > 2) return BAD(NULL);
    /* 2 = "there is none": the T-Deck says so itself while it finds none */
    if(gps != 2) g_d->set.gps = gps == 1;
    else if(lz_gps_state() == LZ_GPS_SEARCHING || lz_gps_state() == LZ_GPS_FIX) g_d->set.gps = false;
    bool fixed = field_of(own, on, 3).v != 0;
    if(!field_of(b, n, 3).v) g_d->place = fixed ? PLACE_REMOVE : PLACE_KEEP;
    else if(g_d->place != PLACE_SET) g_d->place = fixed ? PLACE_KEEP : PLACE_HERE;
    return MT_ROUTE_NONE;
}

static int set_place(const uint8_t *b, int n, mt_admin_out_t *out)
{
    mt_position_t m;
    out->show = MT_SHOW_CONFIG(2);
    if(!mt_position_decode(b, n, &m) || !m.has_lat || !m.has_lon || !lz_pos_place_ok(m.latitude_i, m.longitude_i))
        return BAD("This is not a place on the map");
    g_d->at = m;
    g_d->place = PLACE_SET;
    return MT_ROUTE_NONE;
}

static int set_config(const mt_api_self_t *self, const uint8_t *b, int n, mt_admin_out_t *out)
{
    mt_api_field_t f;
    int at = 0;
    if(!mt_api_field(b, n, &at, &f) || at != n || f.wire != 2 || f.field < 1 || f.field > MT_API_CONFIGS) return BAD(NULL);
    uint8_t *own = g_d->own;
    int on = mt_api_section(f.field, self, own, sizeof g_d->own);
    out->show = MT_SHOW_CONFIG(f.field);
    if(f.field == 5) return set_display(f.p, (int)f.v, own, on, out);
    if(f.field == 6) return set_lora(f.p, (int)f.v, own, on, out);
    if(f.field == 2) return set_position(f.p, (int)f.v, own, on, out);
    int other = other_change(own, on, f.p, (int)f.v, (const uint8_t *)"", true);
    return other < 0 ? BAD(NULL) : other ? NO("The T-Deck cannot change these settings from the phone") : MT_ROUTE_NONE;
}

static int set_module(const uint8_t *b, int n, mt_admin_out_t *out)
{
    mt_api_field_t f;
    int at = 0;
    if(!mt_api_field(b, n, &at, &f) || at != n || f.wire != 2 || f.field < 1 || f.field > 31) return BAD(NULL);
    out->show = MT_SHOW_MODULE(f.field);
    int other = other_change(NULL, 0, f.p, (int)f.v, (const uint8_t *)"", true);      /* all of them are off */
    return other < 0 ? BAD(NULL) : other ? NO("The T-Deck does not have this module") : MT_ROUTE_NONE;
}

/* How precisely may this channel know where we are, if the app asks for `bits`? -1 = as it is.
 * A channel that is new here never starts with it: the number can come from the link of
 * whoever shared the channel. The user turns it on afterwards. */
static int share_take(int slot, uint32_t id, bool open, uint32_t bits)
{
    int want = bits > LZ_POS_EXACT ? LZ_POS_EXACT : (int)bits, most = open ? lz_pos_share_max(0) : LZ_POS_EXACT;
    g_d->wish[slot] = 0;
    if(id && !lz_chan_by_id(id)) {
        if(want) g_d->tell = "Your position is not shared in a new channel. To share it, turn it on there once more";
        if(open) g_d->wish[slot] = (int8_t)(want > most ? most : want);
        return 0;
    }
    int asked = mt_api_channel_position(id, bits);
    if(asked == MT_POS_KEEP) return -1;
    if(want > most) {
        want = most;
        g_d->tell = "Anyone can read this channel, so your exact position is not shared there";
    }
    if(want <= lz_pos_share(id)) return want;
    if(open && (asked == MT_POS_UNKNOWN || !wished(id, want))) {
        g_d->wish[slot] = (int8_t)want;
        return -1;
    }
    if(asked == MT_POS_UNKNOWN) {
        g_d->tell = "Your position is shared as before. To share more of it, change the channel once more";
        return -1;
    }
    return want;
}

static int channel_read(const uint8_t *b, int n, int *at_index, mt_admin_out_t *out)
{
    uint32_t bits = 0;
    mt_api_field_t f, name = { 0 }, psk = { 0 };
    uint64_t index = 0, role = 0;
    const uint8_t *s = NULL;
    int sn = 0;
    int8_t mute = -1;
    for(int at = 0; at < n; ) {
        if(!mt_api_field(b, n, &at, &f)) return BAD(NULL);
        if(f.field == 1 && f.wire == 0) index = f.v;
        else if(f.field == 2 && f.wire == 2) { s = f.p; sn = (int)f.v; }
        else if(f.field == 3 && f.wire == 0) role = f.v;
    }
    if(index >= MT_CHANNELS || role > 2) return BAD(NULL);
    *at_index = (int)index;
    if(index && !role) {
        mt_api_channel_written((int)index, 0, 0, true);
        memset(&g_d->ch[index], 0, sizeof g_d->ch[index]);
        g_d->channels = true;
        g_d->mute[index] = g_d->share[index] = -1;
        g_d->wish[index] = 0;
        return MT_ROUTE_NONE;
    }
    if(index ? role == 1 : role != 1) return NO("The public channel stays the main one");
    for(int at = 0; at < sn; ) {                  /* 1 and 4 mean nothing to a radio */
        if(!mt_api_field(s, sn, &at, &f)) return BAD(NULL);
        if(f.field == 2 && f.wire == 2) psk = f;
        else if(f.field == 3 && f.wire == 2) name = f;
        else if((f.field == 5 || f.field == 6) && f.v) return NO("The T-Deck does not send channels over the internet (MQTT)");
        else if(f.field == 7 && f.wire == 2) {
            mt_api_field_t m;
            mute = 0;
            for(int k = 0; k < (int)f.v; ) {
                if(!mt_api_field(f.p, (int)f.v, &k, &m)) return BAD(NULL);
                if(m.field == 1) bits = m.v > LZ_POS_EXACT ? LZ_POS_EXACT : (uint32_t)m.v;
                if(m.field == 2) mute = m.v != 0;
            }
        }
    }
    mt_channel_t c;
    int err = MT_ROUTE_NONE, share = -1;
    if(psk.v != 0 && psk.v != 1 && psk.v != 16 && psk.v != 32) return BAD(lz_chan_result_text(LZ_CHAN_BAD_KEY));
    if(name.v && !mt_api_text_ok(name.p, (int)name.v)) return BAD(lz_chan_result_text(LZ_CHAN_BAD_NAME));
    if(!lz_chan_make(&c, name.v ? (const char *)name.p : "", name.v > 99 ? 99 : (int)name.v, psk.p, (int)psk.v))
        return BAD(lz_chan_result_text(LZ_CHAN_BAD_NAME));
    if(index == 0) {
        if(!lz_chan_is_public(&c) || !psk.v) err = NO("The name and key of the public channel cannot be changed");
    } else if(lz_chan_is_public(&c)) err = BAD(lz_chan_result_text(LZ_CHAN_PUBLIC));
    else {
        share = share_take((int)index, c.id, lz_chan_is_open(&c), bits);
        /* Apps close a gap by writing the channels behind it again, one slot lower. One that
         * is there already is therefore moved, it cannot be there twice. */
        for(int i = 1; i < MT_CHANNELS; i++)
            if(i != (int)index && g_d->ch[i].id == c.id) {
                if(mute < 0) mute = g_d->mute[i];
                memset(&g_d->ch[i], 0, sizeof c);
                g_d->mute[i] = g_d->share[i] = -1;
                g_d->wish[i] = 0;
            }
        g_d->ch[index] = c;
        g_d->channels = true;
    }
    if(err == MT_ROUTE_NONE) {
        if(index == 0) share = share_take(0, 0, true, bits);
        g_d->mute[index] = mute;
        g_d->share[index] = (int8_t)share;
        mt_api_channel_written((int)index, index ? c.id : 0, bits, true);
    }
    memset(&c, 0, sizeof c);
    return err;
}

static int channel_take(const uint8_t *b, int n, mt_admin_out_t *out)
{
    int index = -1, err = channel_read(b, n, &index, out);
    if(err != MT_ROUTE_NONE) mt_api_channel_written(index, 0, 0, false);     /* it believes something that is not so */
    return err;
}

static int set_node(uint32_t num, int what, mt_admin_out_t *out)
{
    lz_node_rt *n = lz_svc_node_by_num(num);
    if(!n || n->net != LZ_NET_MT || num == lz_svc_identity()->num) return BAD("The T-Deck does not know this node");
    if(g_d->nodes == NODES_MAX) return BAD("Too many changes at once");
    g_d->node[g_d->nodes].num = num;
    g_d->node[g_d->nodes++].what = (uint8_t)what;
    return MT_ROUTE_NONE;
}

static int request(const mt_api_self_t *self, const mt_api_field_t *f, mt_admin_out_t *out)
{
    bool msg = f->wire == 2;
    switch(f->field) {
        case SET_OWNER:   return msg ? set_owner(self, f->p, (int)f->v, out) : BAD(NULL);
        case SET_CHANNEL: return msg ? channel_take(f->p, (int)f->v, out) : BAD(NULL);
        case SET_CONFIG:  return msg ? set_config(self, f->p, (int)f->v, out) : BAD(NULL);
        case SET_MODULE:  return msg ? set_module(f->p, (int)f->v, out) : BAD(NULL);
        case FAVORITE: case NO_FAVORITE: case TOGGLE_MUTE: return set_node((uint32_t)f->v, f->field, out);
        case FIXED_POS:   return msg ? set_place(f->p, (int)f->v, out) : BAD(NULL);
        case NO_FIXED_POS: g_d->place = PLACE_REMOVE; out->show = MT_SHOW_CONFIG(2); return MT_ROUTE_NONE;
        case IGNORE: case NO_IGNORE:             return NO("The T-Deck has no list of ignored nodes");
        case RESET_ALL: case RESET_CONFIG:       return NO("The T-Deck cannot be reset from the phone");
        case FORGET_NODES:                       return NO("The node list cannot be cleared from the phone");
        case RESTART: case RESTART_OTA: case POWER_OFF: return NO("The T-Deck cannot be restarted or switched off from the phone");
        default:                                 return NO("The T-Deck cannot do this from the phone");
    }
}

/* ---------- applying ---------- */

static void say(mt_admin_out_t *out, const char *what)
{
    size_t n = strlen(out->note);
    snprintf(out->note + n, sizeof out->note - n, "%s%s", n ? ", " : "", what);
}

/* The channel in this slot of the draft. false: none */
static bool draft_chan(int i, uint32_t *id)
{
    *id = i ? g_d->channels ? g_d->ch[i].id : mt_channel_get(i) ? mt_channel_get(i)->id : 0 : 0;
    return !i || *id;
}

/* What says more about where we are than before: only once it is saved, so it can fail. */
static lz_pos_result_t apply_place(bool *shared, bool *placed)
{
    uint32_t id;
    lz_pos_result_t r = LZ_POS_OK;
    for(int i = 0; i < MT_CHANNELS && r == LZ_POS_OK; i++)
        if(draft_chan(i, &id) && g_d->share[i] > lz_pos_share(id)) { r = lz_pos_share_set(id, g_d->share[i]); *shared = true; }
    if(r == LZ_POS_OK && (g_d->place == PLACE_SET || g_d->place == PLACE_HERE)) {
        lz_pos_t p;
        if(g_d->place == PLACE_SET) r = lz_pos_fix(g_d->at.latitude_i, g_d->at.longitude_i, g_d->at.has_alt, g_d->at.altitude_m);
        else r = lz_pos_get(&p) && !p.old ? lz_pos_fix(p.lat_i, p.lon_i, p.has_alt, p.alt_m) : LZ_POS_BAD_TEXT;
        *placed = true;
    }
    return r;
}

static int apply(mt_admin_out_t *out)
{
    const lz_identity_t *me = lz_svc_identity();
    bool changed = false, fresh = false, shared = false, placed = false;
    uint32_t id;
    for(int i = 1; g_d->channels && i < MT_CHANNELS; i++) {
        changed |= g_d->ch[i].id != (mt_channel_get(i) ? mt_channel_get(i)->id : 0);
        fresh |= g_d->ch[i].id && !lz_chan_by_id(g_d->ch[i].id);
    }
    /* together with a new channel it can all be from a link: then nothing is shared more than before */
    for(int i = 0; fresh && i < MT_CHANNELS; i++)
        if(draft_chan(i, &id) && g_d->share[i] > lz_pos_share(id)) {
            if(lz_pos_share_max(id) < LZ_POS_EXACT) g_d->wish[i] = g_d->share[i];
            g_d->share[i] = -1;
            g_d->tell = "Your position is shared as before. To share more of it, change the channel once more";
        }
    /* only these two can fail, so they are first: the position, then the channels */
    lz_pos_undo_t before;
    lz_pos_keep(&before);
    lz_pos_result_t p = apply_place(&shared, &placed);
    if(p != LZ_POS_OK) {
        if(shared || placed) lz_pos_undo(&before);
        return BAD(p == LZ_POS_BAD_TEXT ? "The T-Deck does not know where it is. Choose the place in the app" : lz_pos_result_text(p));
    }
    lz_chan_result_t r = g_d->channels ? lz_chan_put(g_d->ch) : LZ_CHAN_OK;
    if(r != LZ_CHAN_OK) {
        if(shared || placed) lz_pos_undo(&before);
        return BAD(lz_chan_result_text(r));
    }
    for(int i = 0; i < MT_CHANNELS; i++)
        if(draft_chan(i, &id) && g_d->share[i] >= 0 && g_d->share[i] < lz_pos_share(id)) { lz_pos_share_set(id, g_d->share[i]); shared = true; }
    if(g_d->place == PLACE_REMOVE) {
        lz_pos_t was;
        placed = lz_pos_get(&was) && was.src == LZ_POS_TYPED;
        lz_pos_unfix();
    }
    out->why = g_d->tell;
    mt_api_channels_taken();
    if(strcmp(me->long_name, g_d->long_name) || strcmp(me->short_name, g_d->short_name)) {
        lz_svc_set_identity(g_d->long_name, g_d->short_name);
        say(out, "name");
    }
    if(changed) say(out, "channels");
    if(shared) say(out, "position sharing");
    if(placed) say(out, "fixed position");
    lz_phone_settings_t now;
    lz_phone_settings(&now);
    if(now.tx != g_d->set.tx || now.clock24 != g_d->set.clock24 || now.gps != g_d->set.gps) {
        lz_phone_settings_set(&g_d->set);
        if(now.tx != g_d->set.tx) say(out, "transmit power");
        if(now.clock24 != g_d->set.clock24) say(out, "clock format");
        if(now.gps != g_d->set.gps) say(out, g_d->set.gps ? "GPS on" : "GPS off");
    }
    mt_radio_t radio = mt_radio();
    if((radio.p->num != g_d->preset || radio.slot != g_d->slot) && lz_mt_radio_set(g_d->preset, g_d->slot)) {
        char what[40];
        if(radio.p->num != g_d->preset) { snprintf(what, sizeof what, "preset %s", mt_radio_name()); say(out, what); }
        if(g_d->slot) snprintf(what, sizeof what, "frequency slot %d", g_d->slot);
        if(g_d->slot || radio.p->num == g_d->preset) say(out, g_d->slot ? what : "frequency slot automatic");
    }
    bool muted = false, contacts = false;
    for(int i = 0; i < MT_CHANNELS; i++) {
        const mt_channel_t *c = i ? mt_channel_get(i) : NULL;
        lz_thread_rt *t = g_d->mute[i] < 0 ? NULL : i == 0 ? lz_svc_channel_thread() : c ? lz_svc_chan_thread(c->id) : NULL;
        if(t && t->muted != (g_d->mute[i] > 0)) { lz_svc_toggle_mute(t); muted = true; }
    }
    for(int i = 0; i < g_d->nodes; i++) {
        lz_node_rt *n = lz_svc_node_by_num(g_d->node[i].num);
        if(!n) continue;                          /* heard no more since begin: nothing to change */
        if(g_d->node[i].what == TOGGLE_MUTE) {
            lz_thread_rt *t = lz_svc_thread_for_node(n);
            if(t) { lz_svc_toggle_mute(t); muted = true; }
        } else if(n->contact != (g_d->node[i].what == FAVORITE)) {
            if(n->contact) lz_svc_remove_contact(n);
            else lz_svc_add_contact(n);
            contacts = true;
        }
    }
    for(int i = 0; i < MT_CHANNELS; i++) {        /* last: the preset can have changed the name */
        if(!draft_chan(i, &id) || (g_d->share[i] < 0 && !g_d->wish[i])) continue;
        wish_put(id, g_d->wish[i]);               /* 0: it was used, or it wants less now */
        if(!g_d->wish[i]) continue;
        snprintf(out->text, sizeof out->text, "Everyone nearby could see your position on %s. To share it there, change the channel once more",
                 id ? lz_chan_name(lz_chan_by_id(id)) : mt_radio_name());
        out->why = out->text;
    }
    if(contacts) say(out, "contacts");
    if(muted) say(out, "muted chats");
    return MT_ROUTE_NONE;
}

static void set_time(uint32_t epoch, mt_admin_out_t *out)
{
    uint32_t was = lz_tk_now();
    if(!epoch) { out->error = MT_ROUTE_BAD_REQUEST; return; }
    lz_svc_set_time_from(epoch, LZ_TIME_PHONE);
    /* apps set it each time they connect: only worth a note if it was wrong */
    if((epoch > was ? epoch - was : was - epoch) > 60) say(out, "time");
}

void mt_admin_set(const mt_api_self_t *self, const uint8_t *req, int len, uint32_t now_ms, mt_admin_out_t *out)
{
    memset(out, 0, sizeof *out);
    mt_api_field_t f = { 0 }, x;
    for(int at = 0; at < len; ) {
        if(!mt_api_field(req, len, &at, &x)) { out->error = MT_ROUTE_BAD_REQUEST; return; }
        if(x.field != 101) f = x;                 /* 101 = session_passkey */
    }
    if(f.field == SET_TIME) { set_time((uint32_t)f.v, out); return; }       /* no setting: at once, always */
    if(!draft_ready()) { out->error = MT_ROUTE_BAD_REQUEST; out->why = "The T-Deck is out of memory"; return; }

    bool late = g_d->open && now_ms - g_d->last_ms > WAIT_MS;
    g_d->last_ms = now_ms;
    if(f.field == BEGIN) {
        if(late) { drop(); draft_ready(); g_d->last_ms = now_ms; }
        g_d->open = true;                         /* a second one goes on with the first */
        return;
    }
    if(late && !g_d->broken) out->why = "The changes took too long. Nothing was changed, please try again";
    if(late) g_d->broken = true;                  /* and stays so: the rest alone is not what the user wanted */
    if(f.field == COMMIT) {
        if(!g_d->open) out->error = MT_ROUTE_BAD_REQUEST;
        else if(g_d->broken) {
            out->error = MT_ROUTE_BAD_REQUEST;
            if(!out->why) out->why = "Nothing was changed, because not all of it is possible";
        } else out->error = apply(out);
        out->show = g_d->show;
        drop();
        return;
    }
    if(g_d->broken) { out->error = MT_ROUTE_BAD_REQUEST; return; }          /* the app was told why */
    out->error = request(self, &f, out);
    if(g_d->open) {
        g_d->show |= out->show;
        if(out->error != MT_ROUTE_NONE) g_d->broken = true;
        else out->show = 0;                       /* not in force yet */
        return;
    }
    if(out->error == MT_ROUTE_NONE) out->error = apply(out);
    drop();
}
