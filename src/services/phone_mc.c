/** The official MeshCore app on a phone — see phone_mc.h. */
#include "phone_mc.h"
#include "cold_mem.h"
#include "debug_trace.h"
#include "mesh.h"
#include "mt_admin.h"
#include "timekeep.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

enum { APP_START = 1, SEND_TEXT, SEND_PUBLIC, GET_CONTACTS, GET_TIME, SET_TIME, SEND_ADVERT, SET_NAME, PUT_CONTACT, NEXT_MESSAGE,
       SET_RADIO, SET_TX_POWER, RESET_PATH, REMOVE_CONTACT = 15, EXPORT_CONTACT = 17, IMPORT_CONTACT, GET_BATTERY = 20,
       DEVICE_QUERY = 22, EXPORT_KEY, IMPORT_KEY, LOGIN = 26, ASK_STATUS, HAS_CONNECTION, LOGOUT, GET_CONTACT, GET_CHANNEL, SET_CHANNEL,
       SET_OTHER = 38, ASK_TELEMETRY, GET_VARS, GET_ADVERT_PATH = 42, ASK_BINARY = 50, SET_SCOPE = 54, GET_STATS = 56,
       SET_AUTOADD = 58, GET_AUTOADD, GET_REPEAT_FREQ, SET_PATH_MODE, SET_HOME_SCOPE = 63, GET_HOME_SCOPE };
enum { R_OK, R_ERR, R_CONTACTS, R_CONTACT, R_CONTACTS_END, R_SELF, R_SENT, R_DM_V1, R_PUBLIC_V1, R_TIME, R_NO_MESSAGE, R_EXPORT, R_BATTERY,
       R_DEVICE, R_DISABLED = 15, R_DM, R_PUBLIC, R_CHANNEL, R_VARS = 21, R_STATS = 24, R_AUTOADD, R_REPEAT_FREQ, R_HOME_SCOPE = 28 };
enum { P_ADVERT = 0x80, P_CONFIRMED = 0x82, P_MESSAGE, P_LOGIN_OK = 0x85, P_LOGIN_FAILED, P_STATUS, P_HEARD, P_TELEMETRY = 0x8B, P_BINARY };
enum { E_UNSUPPORTED = 1, E_NOT_FOUND, E_FULL, E_STATE, E_ARG = 6 };

#define KEEP_N      64            /* messages that wait for the app */
#define NO_PATH     0xFF          /* contacts: we always flood. Messages: it came the direct way */
#define TEXT_MAX    160           /* MAX_TEXT_LEN */
#define NAME_MAX    32            /* of contacts and channels in a message, with the 0 */
#define AUTOADD     1             /* everybody is added, and the oldest makes room */
#define REQ_STATUS     1
#define REQ_TELEMETRY  3

typedef struct { uint8_t len, b[LZ_MCP_FRAME]; } keep_t;
static keep_t *g_keep;            /* NULL: Bluetooth was never on for this app since the start */
static int g_keep_at, g_keep_n;

static bool    g_up;
static uint8_t g_app_ver;         /* what the app understands; 0 = it has not said */
static int     g_next = -1;       /* contact list: the next node, -1 = not being sent */
static uint32_t g_newest;
static struct { int what; uint8_t pub[32]; uint32_t tag; } g_asked;       /* the one question whose answer the app waits for */

/* ---------- messages to the app ---------- */
typedef struct { uint8_t b[LZ_MCP_FRAME]; int n; } out_t;

static void put(out_t *o, const void *data, int len)
{
    if(len > LZ_MCP_FRAME - o->n) len = LZ_MCP_FRAME - o->n;
    if(len > 0) { memcpy(o->b + o->n, data, (size_t)len); o->n += len; }
}
static void put8(out_t *o, int v) { uint8_t b = (uint8_t)v; put(o, &b, 1); }
static void put16(out_t *o, uint32_t v) { put8(o, (int)(v & 255)); put8(o, (int)(v >> 8 & 255)); }
static void put32(out_t *o, uint32_t v) { put16(o, v); put16(o, v >> 16); }
static void put_name(out_t *o, const char *s, int field)       /* always ends with a 0 */
{
    char t[40] = "";
    memcpy(t, s, (size_t)mc_utf8_prefix_len(s, field - 1));
    put(o, t, field);
}
static uint32_t get32(const uint8_t *b) { return b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24; }

static void send_(const out_t *o) { lz_mc_link_send(o->b, o->n); }
static void ok(void) { out_t o = { { R_OK }, 1 }; send_(&o); }
static void no(int why) { out_t o = { { R_ERR, (uint8_t)why }, 2 }; send_(&o); }
static void yes_or(bool yes, int why) { if(yes) ok(); else no(why); }

static void changed(const char *what)
{
    lz_dbg_log(LZ_DBG_SYS, NULL, "changed by the phone app: %s", what);
    lz_phone_note(what);
}

static int8_t snr4(float snr)
{
    float v = isnan(snr) ? 0 : snr * 4;
    return (int8_t)(v > 127 ? 127 : v < -128 ? -128 : v);
}

/* ---------- contacts = our MeshCore nodes ---------- */
static bool is_contact(const lz_node_rt *n) { return n->net == LZ_NET_MC && n->has_key && !mc_is_zeroes(n->pubkey, 32); }

static lz_node_rt *by_key(const uint8_t *key, int len)
{
    const lz_node_rt *n;
    int nn = lz_svc_nodes(&n);
    for(; nn > 0; nn--, n++) if(is_contact(n) && !memcmp(n->pubkey, key, (size_t)len)) return lz_svc_node_by_num(n->num);
    return NULL;
}

static const char *const ROLE[] = { "", "Chat", "Repeater", "Room", "Sensor" };
static int type_of(const lz_node_rt *n)
{
    for(int i = 2; i < 5; i++) if(!strcmp(n->role, ROLE[i])) return i;
    return MC_ADV_TYPE_CHAT;
}

static void send_contact(const lz_node_rt *n)
{
    static const uint8_t NOWHERE[MC_MAX_PATH_SIZE];
    uint32_t heard = n->last_heard ? n->last_heard : 1;
    out_t o = { { R_CONTACT }, 1 };
    put(&o, n->pubkey, 32);
    put8(&o, type_of(n));
    put8(&o, n->contact);                                    /* bit 0: a favourite. The others say who may ask us for telemetry: nobody */
    put8(&o, NO_PATH);
    put(&o, NOWHERE, sizeof NOWHERE);
    put_name(&o, n->name, NAME_MAX);
    put32(&o, heard);                                        /* its last advert */
    put(&o, NOWHERE, 8);                                     /* where it is: not known */
    put32(&o, heard);                                        /* changed */
    send_(&o);
    if(heard > g_newest) g_newest = heard;
}

/* The app adds somebody (from a QR code), or changes what it has: the name, or the star. */
static void put_contact(const uint8_t *b, int len)
{
    if(len < 136) { no(E_ARG); return; }
    const uint8_t *pub = b + 1, *own = lz_backend_mc_key();
    char name[NAME_MAX + 1] = "";
    memcpy(name, b + 100, NAME_MAX);
    name[mc_utf8_prefix_len(name, sizeof ((lz_node_rt *)0)->name - 1)] = 0;
    if(mc_is_zeroes(pub, 32) || (own && !memcmp(pub, own, 32))) { no(E_ARG); return; }
    lz_node_rt *n = by_key(pub, 32);
    bool star = b[34] & 1, was = n != NULL;
    if(was && b[35] != NO_PATH) { no(E_UNSUPPORTED); return; }      /* a route: we have none */
    uint32_t heard = was ? n->last_heard : get32(b + 132);
    if(!was || strcmp(n->name, name) || type_of(n) != b[33]) lz_core_on_mc_node(pub, name, b[33], NAN);
    n = by_key(pub, 32);
    if(!n) { no(E_FULL); return; }
    n->last_heard = !was && heard > lz_tk_now() ? 0 : heard;        /* we have not heard it just now */
    if(star || !was) lz_svc_add_contact(n);                         /* who was added on purpose does not make room for others */
    else lz_svc_remove_contact(n);
    changed("contacts");
    ok();
}

/* ---------- messages for the app ---------- */
static void keep(const out_t *o)
{
    if(!g_keep) return;
    if(g_keep_n == KEEP_N) {                                 /* full: the oldest from the channel goes, or the oldest of all */
        int i = 0;
        while(i < KEEP_N && g_keep[(g_keep_at + i) % KEEP_N].b[0] != R_PUBLIC) i++;
        for(i %= KEEP_N; i > 0; i--) g_keep[(g_keep_at + i) % KEEP_N] = g_keep[(g_keep_at + i - 1) % KEEP_N];
        g_keep_at = (g_keep_at + 1) % KEEP_N;
        g_keep_n--;
    }
    keep_t *k = &g_keep[(g_keep_at + g_keep_n++) % KEEP_N];
    k->len = (uint8_t)o->n;
    memcpy(k->b, o->b, (size_t)o->n);
    if(g_up) { out_t t = { { P_MESSAGE }, 1 }; send_(&t); }
}
int lz_mcp_waiting(void) { return g_keep_n; }

static void next_message(void)
{
    out_t o = { { R_NO_MESSAGE }, 1 };
    if(g_keep_n) {
        const keep_t *k = &g_keep[g_keep_at];
        o.n = 0;
        if(g_app_ver >= 3) put(&o, k->b, k->len);
        else {                                               /* older apps do not know the signal */
            put8(&o, k->b[0] == R_DM ? R_DM_V1 : R_PUBLIC_V1);
            put(&o, k->b + 4, k->len - 4);
        }
        g_keep_at = (g_keep_at + 1) % KEEP_N;
        g_keep_n--;
    }
    send_(&o);
}

static int path_of(const mc_pkt_t *p)
{
    return p->route_type == MC_ROUTE_FLOOD || p->route_type == MC_ROUTE_TRANSPORT_FLOOD ? p->path_len : NO_PATH;
}

void lz_mcp_on_dm(const uint8_t pub[32], const mc_dm_msg_t *m, const mc_pkt_t *p, float snr)
{
    out_t o = { { R_DM, (uint8_t)snr4(snr), 0, 0 }, 4 };
    put(&o, pub, 6);
    put8(&o, path_of(p));
    put8(&o, m->txt_type);
    put32(&o, m->timestamp);
    if(m->txt_type == MC_TXT_TYPE_SIGNED_PLAIN) put(&o, m->sender_prefix, 4);     /* who wrote this in the room */
    put(&o, m->text, mc_utf8_prefix_len(m->text, LZ_MCP_FRAME - o.n));
    keep(&o);
}

void lz_mcp_on_public(const mc_group_msg_t *m, const mc_pkt_t *p, float snr)
{
    out_t o = { { R_PUBLIC, (uint8_t)snr4(snr), 0, 0, 0 /* the channel */ }, 5 };
    put8(&o, path_of(p));
    put8(&o, MC_TXT_TYPE_PLAIN);
    put32(&o, m->timestamp);
    if(m->sender[0]) { put(&o, m->sender, (int)strlen(m->sender)); put(&o, ": ", 2); }
    put(&o, m->text, mc_utf8_prefix_len(m->text, LZ_MCP_FRAME - o.n));
    keep(&o);
}

/* ---------- messages from the app ---------- */
static void sent(const void *tag4, uint32_t wait_ms)
{
    out_t o = { { R_SENT, 1 /* flooded */ }, 2 };
    put(&o, tag4, 4);
    put32(&o, wait_ms);
    send_(&o);
}

/* The app repeats a message until it is acknowledged: our chat shows it once. */
static bool shown_before(const uint8_t *pub, uint32_t ts)
{
    static struct { uint8_t pub[6]; uint32_t ts; } last[8];
    static int at;
    for(int i = 0; i < 8; i++) if(last[i].ts == ts && !memcmp(last[i].pub, pub, 6)) return true;
    memcpy(last[at].pub, pub, 6);
    last[at].ts = ts;
    at = (at + 1) % 8;
    return false;
}

static bool copy_text(char out[TEXT_MAX + 1], const uint8_t *b, int len)
{
    if(len < 1 || len > TEXT_MAX || !mc_utf8_text_valid(b, len)) return false;
    memcpy(out, b, (size_t)len);
    out[len] = 0;
    return out[0] != 0;
}

static bool send_text(const uint8_t *b, int len)
{
    char text[TEXT_MAX + 1];
    if(len < 14 || !copy_text(text, b + 13, len - 13)) { no(E_ARG); return true; }
    lz_mc_text_t t = { .type = b[1], .attempt = b[2], .text = text };
    const lz_node_rt *n = by_key(b + 7, 6);
    if(!n) { no(E_NOT_FOUND); return true; }
    if(t.type != MC_TXT_TYPE_PLAIN && t.type != MC_TXT_TYPE_CLI_DATA && t.type != MC_TXT_TYPE_CLI_COMMAND) { no(E_UNSUPPORTED); return true; }
    if(!lz_backend_mc_ready(n->pubkey)) return false;
    uint8_t pub[32], ack[4] = { 0 };
    uint32_t wait;
    memcpy(pub, n->pubkey, 32);
    bool plain = t.type == MC_TXT_TYPE_PLAIN;
    t.ts = plain ? get32(b + 3) : lz_svc_epoch();            /* commands: a server wants each one newer than the last */
    t.show = plain && !shown_before(pub, t.ts);
    if(lz_backend_mc_text(pub, &t, ack, &wait)) sent(ack, wait);
    else no(E_FULL);
    return true;
}

static void send_public(const uint8_t *b, int len)
{
    char text[TEXT_MAX + 1];
    if(len < 8 || !copy_text(text, b + 7, len - 7)) { no(E_ARG); return; }
    if(b[1] != MC_TXT_TYPE_PLAIN) { no(E_UNSUPPORTED); return; }
    if(b[2] != 0) { no(E_NOT_FOUND); return; }
    text[mc_utf8_prefix_len(text, TEXT_MAX - 2 - (int)strlen(lz_svc_identity()->long_name))] = 0;     /* as the official firmware does: our name is part of it */
    yes_or(lz_backend_mc_public_at(get32(b + 3), text), E_FULL);
}

void lz_mcp_on_ack(const uint8_t ack4[4], uint32_t trip_ms)
{
    if(!g_up) return;
    out_t o = { { P_CONFIRMED }, 1 };
    put(&o, ack4, 4);
    put32(&o, trip_ms);
    send_(&o);
}

/* ---------- questions to repeaters and rooms ---------- */
static bool ask(int what, const uint8_t *key, const uint8_t *data, int len)
{
    const lz_node_rt *n = by_key(key, 32);
    uint32_t tag = 0, wait;
    uint8_t blob[9] = { (uint8_t)(what == ASK_STATUS ? REQ_STATUS : REQ_TELEMETRY) };
    if(!n) { no(E_NOT_FOUND); return true; }
    if(!lz_backend_mc_ready(n->pubkey)) return false;
    if(what != ASK_BINARY && what != LOGIN) {
        lz_svc_random(blob + 5, 4);                          /* so that it differs from the last one for the repeaters */
        data = blob;
        len = sizeof blob;
    }
    bool done;
    if(what == LOGIN) {
        char pw[MC_MAX_PASSWORD + 1] = "";
        memcpy(pw, data, (size_t)(len > MC_MAX_PASSWORD ? MC_MAX_PASSWORD : len));
        /* a room sends all that was written since: not what we have already */
        lz_thread_rt *t = NULL;
        for(int i = 0; i < lz_svc_thread_count_all() && !t; i++) { t = lz_svc_thread_at(i); if(t && (t->net != LZ_NET_MC || t->node_num != n->num)) t = NULL; }
        done = lz_backend_mc_login_to(key, t ? t->last_ts : 0, pw, &wait);
        memcpy(&tag, key, 4);
    } else done = len > 0 && lz_backend_mc_request(key, data, len, &tag, &wait);
    if(!done) { no(E_FULL); return true; }
    g_asked.what = what;
    g_asked.tag = tag;
    memcpy(g_asked.pub, key, 32);
    sent(&tag, wait);
    return true;
}

void lz_mcp_on_response(const uint8_t pub[32], uint32_t tag, const uint8_t *data, int len)
{
    int what = g_asked.what;
    if(!g_up || !what || len < 1 || memcmp(pub, g_asked.pub, 32)) return;
    if((what == ASK_TELEMETRY || what == ASK_BINARY) && tag != g_asked.tag) return;
    g_asked.what = 0;
    out_t o = { { 0 }, 0 };
    if(what == LOGIN) {
        bool old = len >= 2 && !memcmp(data, "OK", 2), in = old || data[0] == MC_RESP_SERVER_LOGIN_OK;
        put8(&o, in ? P_LOGIN_OK : P_LOGIN_FAILED);
        put8(&o, in && !old && len > 2 ? data[2] : 0);       /* is it the administrator? */
        put(&o, pub, 6);
        if(in && !old) { put32(&o, tag); put8(&o, len > 3 ? data[3] : 0); put8(&o, len > 8 ? data[8] : 0); }      /* rights, its version */
    } else {
        put8(&o, what == ASK_STATUS ? P_STATUS : what == ASK_TELEMETRY ? P_TELEMETRY : P_BINARY);
        put8(&o, 0);
        if(what == ASK_BINARY) put32(&o, tag); else put(&o, pub, 6);
        put(&o, data, len);
    }
    send_(&o);
}

/* ---------- this device ---------- */
static void self_info(void)
{
    static const uint8_t NOTHING[12];                        /* no position, and it is in none of our adverts; one ack; telemetry for nobody; everybody is added */
    const uint8_t *key = lz_backend_mc_key();
    const char *name = lz_svc_identity()->long_name;
    lz_phone_settings_t set;
    lz_mc_radio_t r;
    lz_phone_settings(&set);
    lz_backend_mc_radio(&r);
    if(!key) { no(E_STATE); return; }                        /* it is on a card that cannot be read */
    out_t o = { { R_SELF, MC_ADV_TYPE_CHAT }, 2 };
    put8(&o, MT_ADMIN_TX_DBM[set.tx & 3]);
    put8(&o, MT_ADMIN_TX_DBM[3]);
    put(&o, key, 32);
    put(&o, NOTHING, 12);
    put32(&o, r.khz);
    put32(&o, r.bw_hz);
    put8(&o, r.sf);
    put8(&o, r.cr);
    put(&o, name, (int)strlen(name));
    send_(&o);
}

static void device_info(void)
{
    lz_phone_settings_t set;
    lz_phone_settings(&set);
    out_t o = { { R_DEVICE, LZ_MCP_VERSION, LZ_MAX_NODES / 2, 1 /* channel */ }, 4 };
    put32(&o, 0);                                            /* the PIN: another one each time */
    put_name(&o, __DATE__, 12);
    put_name(&o, "T-Deck, LimitlezzOS", 40);
    put_name(&o, strchr(LZ_OS_VERSION, ' ') + 1, 20);
    put8(&o, 0);                                             /* we do not repeat */
    put8(&o, set.mc_path);
    send_(&o);
}

static void battery(bool stats)
{
    lz_sysinfo_t si;
    memset(&si, 0, sizeof si);
    lz_svc_sysinfo(&si);
    uint32_t mv = (uint32_t)(si.battery_v * 1000 + 0.5f);
    out_t o = { { stats ? R_STATS : R_BATTERY }, 1 };
    if(stats) { put8(&o, 0); put16(&o, mv); put32(&o, si.uptime_s); put16(&o, 0); put8(&o, 0); }
    else { put16(&o, mv); put32(&o, (uint32_t)si.flash_used_kb); put32(&o, (uint32_t)si.flash_total_kb); }
    send_(&o);
}

/* our own, as in CayenneLPP: [channel 1][what][number, big-endian] */
static void own_telemetry(void)
{
    const uint8_t *key = lz_backend_mc_key();
    lz_sysinfo_t si;
    memset(&si, 0, sizeof si);
    si.temp_c = -1000;
    lz_svc_sysinfo(&si);
    if(!key) { no(E_STATE); return; }
    out_t o = { { P_TELEMETRY, 0 }, 2 };
    put(&o, key, 6);
    int v = (int)(si.battery_v * 100 + 0.5f), t = si.temp_c * 10;
    put8(&o, 1); put8(&o, 116); put8(&o, v >> 8); put8(&o, v);
    if(si.temp_c > -1000) { put8(&o, 1); put8(&o, 103); put8(&o, t >> 8); put8(&o, t); }
    send_(&o);
}

static void channel(const uint8_t *b, int len, bool set)
{
    if(len < (set ? 50 : 2)) { no(E_ARG); return; }
    if(b[1] != 0) { no(E_NOT_FOUND); return; }               /* there is only the public one */
    if(set) { yes_or(len == 50 && !memcmp(b + 34, MC_PUBLIC_SECRET, 16), E_UNSUPPORTED); return; }
    out_t o = { { R_CHANNEL, 0 }, 2 };
    put_name(&o, "Public", NAME_MAX);
    put(&o, MC_PUBLIC_SECRET, 16);
    send_(&o);
}

static void set_name(const uint8_t *b, int len)
{
    char name[NAME_MAX] = "";
    int n = len - 1 < NAME_MAX - 1 ? len - 1 : NAME_MAX - 1;
    if(n > 0) memcpy(name, b + 1, (size_t)n);
    name[mc_utf8_prefix_len(name, sizeof ((lz_identity_t *)0)->long_name - 1)] = 0;
    if(!name[0]) { no(E_ARG); return; }
    if(strcmp(name, lz_svc_identity()->long_name)) { lz_svc_set_identity(name, NULL); changed("name"); }
    ok();
}

static void set_time(const uint8_t *b, int len)
{
    uint32_t t = len >= 5 ? get32(b + 1) : 0, was = lz_tk_now();
    if(!t) { no(E_ARG); return; }
    lz_svc_set_time_from(t, LZ_TIME_PHONE);
    if((t > was ? t - was : was - t) > 60) changed("time");
    ok();
}

static void set_power(int dbm)
{
    lz_phone_settings_t set;
    int i = 3;
    while(i > 0 && MT_ADMIN_TX_DBM[i] > dbm) i--;            /* we have four steps: never more than asked for */
    if(dbm < -9 || dbm > MT_ADMIN_TX_DBM[3]) { no(E_ARG); return; }
    lz_phone_settings(&set);
    if(set.tx != i) { set.tx = (uint8_t)i; lz_phone_settings_set(&set); changed("transmit power"); }
    ok();
}

static void set_path_mode(const uint8_t *b, int len)
{
    lz_phone_settings_t set;
    if(len < 3 || b[1] != 0 || b[2] > 2) { no(E_ARG); return; }
    lz_phone_settings(&set);
    if(set.mc_path != b[2]) { set.mc_path = b[2]; lz_phone_settings_set(&set); changed("MeshCore path size"); }
    ok();
}

static void set_radio(const uint8_t *b, int len)             /* the frequency is ours to choose, for both networks */
{
    lz_mc_radio_t r;
    lz_backend_mc_radio(&r);
    yes_or(len >= 11 && get32(b + 1) == r.khz && get32(b + 5) == r.bw_hz && b[9] == r.sf && b[10] == r.cr && (len < 12 || !b[11]), E_ARG);
}

static bool all_zero(const uint8_t *b, int len) { return len <= 0 || mc_is_zeroes(b, len); }

/* ---------- the conversation ---------- */
bool lz_mcp_frame(const uint8_t *b, int len)
{
    if(len < 1 || len > LZ_MCP_FRAME) return true;
    const uint8_t *key = len >= 33 ? b + 1 : NULL;           /* many name a contact there */
    const lz_node_rt *n;
    switch(b[0]) {
        case APP_START:      g_next = -1; self_info(); break;
        case DEVICE_QUERY:   if(len > 1) g_app_ver = b[1]; device_info(); break;
        case SEND_TEXT:      return send_text(b, len);
        case SEND_PUBLIC:    send_public(b, len); break;
        case NEXT_MESSAGE:   next_message(); break;
        case GET_CONTACTS: {
            /* It may ask only for what changed since a time. But a star or a new name on this
             * screen has no time, and the clock can have been behind: it always gets them all. */
            if(g_next >= 0) { no(E_STATE); break; }
            const lz_node_rt *all;
            uint32_t count = 0;
            for(int i = lz_svc_nodes(&all); i-- > 0; ) count += is_contact(&all[i]);
            out_t o = { { R_CONTACTS }, 1 };
            put32(&o, count);
            send_(&o);
            g_next = 0;
            g_newest = 0;
            break;
        }
        case GET_CONTACT:    n = key ? by_key(key, 32) : NULL; if(n) send_contact(n); else no(E_NOT_FOUND); break;
        case PUT_CONTACT:    put_contact(b, len); break;
        case REMOVE_CONTACT:
            if(!key || !lz_svc_mc_forget(key)) { no(E_NOT_FOUND); break; }
            changed("contacts");
            ok();
            break;
        case RESET_PATH:     yes_or(key && by_key(key, 32), E_NOT_FOUND); break;       /* there never is one */
        case EXPORT_CONTACT: {
            if(key) { no(E_NOT_FOUND); break; }              /* of others we do not keep the signed advert */
            out_t o = { { R_EXPORT }, 1 };
            int k = lz_backend_mc_self_advert(o.b + 1, LZ_MCP_FRAME - 1);
            if(k == 0) return false;
            o.n += k;
            if(k > 0) send_(&o); else no(E_STATE);
            break;
        }
        case IMPORT_CONTACT: {
            int k = lz_backend_mc_import(b + 1, len - 1);
            if(k == 0) return false;
            if(k > 0) changed("contacts");
            yes_or(k > 0, E_ARG);
            break;
        }
        case SEND_ADVERT:    yes_or(lz_backend_mc_advert_now(len > 1 && b[1] == 1), E_FULL); break;
        case GET_TIME:       { out_t o = { { R_TIME }, 1 }; put32(&o, lz_tk_now()); send_(&o); break; }
        case SET_TIME:       set_time(b, len); break;
        case SET_NAME:       set_name(b, len); break;
        case SET_TX_POWER:   if(len > 1) set_power((int8_t)b[1]); else no(E_ARG); break;
        case SET_RADIO:      set_radio(b, len); break;
        case SET_PATH_MODE:  set_path_mode(b, len); break;
        case GET_BATTERY:    battery(false); break;
        case GET_STATS:      if(len > 1 && !b[1]) battery(true); else no(E_ARG); break;
        case GET_CHANNEL:    channel(b, len, false); break;
        case SET_CHANNEL:    channel(b, len, true); break;
        case LOGIN:          if(key) return ask(LOGIN, key, b + 33, len - 33); no(E_ARG); break;
        case ASK_STATUS:     if(key) return ask(ASK_STATUS, key, NULL, 0); no(E_ARG); break;
        case ASK_TELEMETRY:  if(len >= 36) return ask(ASK_TELEMETRY, b + 4, NULL, 0); if(len == 4) own_telemetry(); else no(E_ARG); break;
        case ASK_BINARY:     if(len >= 34) return ask(ASK_BINARY, key, b + 33, len - 33); no(E_ARG); break;
        case LOGOUT:         ok(); break;
        case HAS_CONNECTION:
        case GET_ADVERT_PATH: no(E_NOT_FOUND); break;
        case EXPORT_KEY:                                     /* our key stays on this device */
        case IMPORT_KEY:     { out_t o = { { R_DISABLED }, 1 }; send_(&o); break; }
        case GET_VARS:       { out_t o = { { R_VARS }, 1 }; send_(&o); break; }
        case GET_REPEAT_FREQ: { out_t o = { { R_REPEAT_FREQ }, 1 }; send_(&o); break; }
        case GET_HOME_SCOPE: { out_t o = { { R_HOME_SCOPE }, 1 }; send_(&o); break; }
        case GET_AUTOADD:    { out_t o = { { R_AUTOADD, AUTOADD, 0 }, 3 }; send_(&o); break; }
        /* these can only be set to what is so already */
        case SET_AUTOADD:    yes_or(len > 1 && b[1] == AUTOADD && all_zero(b + 2, len - 2), E_UNSUPPORTED); break;
        case SET_OTHER:
        case SET_HOME_SCOPE: yes_or(all_zero(b + 1, len - 1), E_UNSUPPORTED); break;
        case SET_SCOPE:      yes_or((len == 2 && b[1] == 1) || all_zero(b + 1, len - 1), E_UNSUPPORTED); break;
        default:             no(E_UNSUPPORTED); break;
    }
    return true;
}

void lz_mcp_poll(void)
{
    const lz_node_rt *n;
    for(int k = 0; g_up && g_next >= 0 && k < 4 && lz_mc_link_room() > 4; ) {     /* room for what happens meanwhile */
        int nn = lz_svc_nodes(&n);
        while(g_next < nn && !is_contact(&n[g_next])) g_next++;
        if(g_next < nn) { send_contact(&n[g_next++]); k++; continue; }
        out_t o = { { R_CONTACTS_END }, 1 };
        put32(&o, g_newest);
        g_next = -1;
        send_(&o);
    }
}

void lz_mcp_on_advert(const uint8_t pub[32])
{
    if(!g_up) return;
    out_t o = { { P_ADVERT }, 1 };
    put(&o, pub, 32);
    send_(&o);
}

void lz_mcp_on_raw(const uint8_t *b, int len, float snr, int rssi)
{
    if(!g_up || len + 3 > LZ_MCP_FRAME || lz_mc_link_room() < 8) return;
    out_t o = { { P_HEARD, (uint8_t)snr4(snr), (uint8_t)(rssi < -128 ? -128 : rssi) }, 3 };
    put(&o, b, len);
    send_(&o);
}

void lz_mcp_link(bool up)
{
    g_up = up;
    g_app_ver = 0;
    g_next = -1;
    g_asked.what = 0;
}

bool lz_mcp_start(void)
{
    if(!g_keep) g_keep = (keep_t *)lz_cold_calloc(KEEP_N, sizeof *g_keep);
    return g_keep != NULL;
}
