/** Own position and its sharing — see mt_position.h. */
#include "mt_position.h"
#include "mt_preset.h"
#include "mt_channels.h"
#include "mtproto.h"
#include "cold_mem.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef bool (*lz_line_fn)(const char *line, void *out);
int  lz_store_load_position(lz_line_fn parse, void *out);        /* store.c: 1 read, 0 nothing (usable) there, -1 cannot be read */
bool lz_store_save_position(const char *text, lz_line_fn parse);
extern uint32_t lz_tick_ms(void);

/* firmware 2.7.26 */
#define POLL_MS        5000u
#define INTERVAL_MS    3600000u          /* also for a fixed place */
#define MOVE_GAP_MS    300000u
#define MOVE_M         100.0f
#define ANSWER_GAP_MS  180000u
#define BUSY_PCT       25
#define ONLINE_FREE    40                /* nodes; more of them stretch the interval */
#define PUBLIC_MAX     16                /* ours: about 400 m at best where anyone can read it */

#define START_MS       30000u
#define GPS_FRESH_MS   900000u
#define PHONE_FRESH_MS 3600000u
#define KEEP_GAP_MS    600000u           /* a moving position is saved this often at most */
#define RETRY_MS       60000u
#define OLDEST_MS      0x70000000u       /* lz_tick_ms() goes round after 49 days */

typedef struct { uint32_t id; uint8_t bits; } share_t;
typedef struct { share_t s[MT_CHANNELS]; int n; lz_pos_t pos; uint32_t sent; } file_t;     /* mt_pos.cfg */

static bool     g_ready;                 /* the file was read, or there is none */
static share_t  g_share[MT_CHANNELS];
static int      g_share_n;
static lz_pos_t g_pos[4];                /* by source; src NONE = nothing */
static struct { uint32_t id; int32_t lat_i, lon_i; uint32_t ms; bool has, fresh; } g_out[MT_CHANNELS];  /* what went out where; fresh = turned on since */
static uint32_t g_boot_ms, g_poll_ms, g_sent_ms, g_sent_epoch, g_answer_ms;
static bool     g_sent, g_sent_guess, g_answered;
static bool     g_dirty;                 /* to be saved at g_dirty_ms */
static uint32_t g_dirty_ms, g_kept_ms;
static int32_t  g_kept_lat, g_kept_lon;
static bool     g_kept;

const char *lz_pos_result_text(lz_pos_result_t r)
{
    switch(r) {
        case LZ_POS_OK:         return "Done";
        case LZ_POS_BAD_TEXT:   return "Write it like this: 47.3769, 8.5417";
        case LZ_POS_NO_CHANNEL: return "You are no longer in this channel.";
        case LZ_POS_HELD:       return "The SD card cannot be read. Until then your position is not shared.";
        case LZ_POS_CARD:       return "The SD card did not take it. Nothing was changed.";
        case LZ_POS_CARD_LATER: return "Done, but the SD card did not take it yet. Do not switch off now: the old setting could come back.";
    }
    return "";
}

/* ---------- rounding and distances ---------- */

int32_t lz_pos_round(int32_t coord, int bits)
{
    if(bits <= 0) return 0;
    if(bits >= 32) return coord;
    uint32_t cell = 1u << (32 - bits);
    return (int32_t)(((uint32_t)coord & ~(cell - 1u)) + cell / 2);      /* the middle of its square */
}

float lz_pos_error_m(int bits) { return bits >= 32 ? 0.0f : ldexpf(1e-7f * 111195.0f, 31 - bits); }

#define PI_ 3.14159265f
#define RAD (PI_ / 180.0f)
/* The library's sinf() brings 3 KB for huge angles. Off by less than 4e-6. */
static float sine(float x)
{
    while(x > PI_) x -= 2 * PI_;
    while(x < -PI_) x += 2 * PI_;
    if(x > PI_ / 2) x = PI_ - x; else if(x < -PI_ / 2) x = -PI_ - x;
    float q = x * x;
    return x * (1 - q / 6 * (1 - q / 20 * (1 - q / 42 * (1 - q / 72))));
}
static float cosine(float x) { return sine(x + PI_ / 2); }
#define UNIT 1e-7f
float lz_pos_metres(int32_t lat1, int32_t lon1, int32_t lat2, int32_t lon2)
{
    float s1 = sine((float)((int64_t)lat2 - lat1) * UNIT * RAD / 2), s2 = sine((float)((int64_t)lon2 - lon1) * UNIT * RAD / 2);
    float a = s1 * s1 + cosine((float)lat1 * UNIT * RAD) * cosine((float)lat2 * UNIT * RAD) * s2 * s2;
    return 2 * 6371000.0f * atan2f(sqrtf(a), sqrtf(a < 1 ? 1 - a : 0));
}

static const char *direction(int32_t lat1, int32_t lon1, int32_t lat2, int32_t lon2)
{
    static const char *const NAME[8] = { "north", "north-east", "east", "south-east", "south", "south-west", "west", "north-west" };
    float a = (float)lat1 * UNIT * RAD, b = (float)lat2 * UNIT * RAD, d = (float)((int64_t)lon2 - lon1) * UNIT * RAD;
    float s = sine((b - a) / 2), h = sine(d / 2);
    /* cos a sin b - sin a cos b cos d, written so that small steps do not get lost */
    float t = atan2f(sine(d) * cosine(b), 2 * s * cosine((b - a) / 2) + 2 * sine(a) * cosine(b) * h * h);
    return NAME[((int)floorf(t / RAD / 45.0f + 0.5f) + 8) % 8];
}

static void fmt_metres(float m, char *buf, size_t n)
{
    if(m < 995) snprintf(buf, n, "%d m", (int)(m / 10 + 0.5f) * 10);
    else if(m < 9950) snprintf(buf, n, "%.1f km", (double)(m / 1000));
    else snprintf(buf, n, "%d km", (int)(m / 1000 + 0.5f));
}

/* 2919 m is "3 km", 365 m "400 m" */
static void fmt_about(float m, char *buf, size_t n)
{
    if(m < 95) snprintf(buf, n, "%d m", m < 10 ? 10 : (int)(m / 10 + 0.5f) * 10);
    else if(m < 950) snprintf(buf, n, "%d m", (int)(m / 100 + 0.5f) * 100);
    else if(m < 1900) snprintf(buf, n, "%.1f km", (double)(floorf(m / 500 + 0.5f) / 2));
    else snprintf(buf, n, "%d km", (int)(m / 1000 + 0.5f));
}

const char *lz_pos_share_text(int bits, char *buf, size_t n)
{
    char m[16];
    if(bits <= 0) snprintf(buf, n, "Off");
    else if(bits >= 32) snprintf(buf, n, "Exact");
    else { fmt_about(lz_pos_error_m(bits), m, sizeof m); snprintf(buf, n, "About %s", m); }
    return buf;
}

const char *lz_pos_within(const lz_node_rt *n, char *buf, size_t cap)
{
    char m[16];
    buf[0] = 0;
    if(!(n->pos_flags & LZ_NODE_POS_VALID) || !(n->pos_flags & LZ_NODE_POS_PREC) || !n->precision_bits) return buf;
    if(n->precision_bits >= 32) { snprintf(buf, cap, "exact"); return buf; }
    fmt_about(lz_pos_error_m(n->precision_bits), m, sizeof m);
    snprintf(buf, cap, "within about %s", m);
    return buf;
}

/* false: no distance. *inside: closer than their position is precise */
static bool to_node(const lz_node_rt *n, lz_pos_t *me, float *m, bool *inside)
{
    if(!n || !(n->pos_flags & LZ_NODE_POS_VALID) || (!n->lat_i && !n->lon_i) || n->num == lz_svc_identity()->num || !lz_pos_get(me)) return false;
    *m = lz_pos_metres(me->lat_i, me->lon_i, n->lat_i, n->lon_i);
    float error = (n->pos_flags & LZ_NODE_POS_PREC) && n->precision_bits ? lz_pos_error_m(n->precision_bits) : 0;
    *inside = *m < error;
    if(*inside) *m = error;
    return true;
}

bool lz_pos_to(const lz_node_rt *n, char *buf, size_t cap)
{
    lz_pos_t me;
    float m;
    bool inside;
    char d[16];
    if(!to_node(n, &me, &m, &inside)) return false;
    if(inside) { fmt_about(m, d, sizeof d); snprintf(buf, cap, "less than %s", d); return true; }
    fmt_metres(m, d, sizeof d);
    if(m < 5) snprintf(buf, cap, "here");
    else snprintf(buf, cap, "%s, %s", d, direction(me.lat_i, me.lon_i, n->lat_i, n->lon_i));
    return true;
}

bool lz_pos_to_short(const lz_node_rt *n, char *buf, size_t cap)
{
    lz_pos_t me;
    float m;
    bool inside;
    char d[16];
    if(!to_node(n, &me, &m, &inside)) return false;
    if(inside) fmt_about(m, d, sizeof d); else fmt_metres(m, d, sizeof d);
    snprintf(buf, cap, "%s%s", inside ? "< " : "", d);
    return true;
}

/* ---------- the file ----------
 * One line: 1|source|lat|lon|alt|epoch|sent|id:bits,id:bits,...|#checksum */

static uint32_t checksum(const char *s, int n)
{
    uint32_t h = 2166136261u;
    for(int i = 0; i < n; i++) h = (h ^ (uint8_t)s[i]) * 16777619u;
    return h;
}

bool lz_pos_place_ok(int64_t lat, int64_t lon)
{
    return lat >= -900000000 && lat <= 900000000 && lon >= -1800000000 && lon <= 1800000000 && (lat || lon);
}

static bool number(const char **p, char end, int64_t *v)
{
    char *e;
    *v = strtoll(*p, &e, 10);
    if(e == *p || *e != end) return false;
    *p = e + 1;
    return true;
}

static bool file_parse(const char *line, void *out)
{
    file_t f;
    memset(&f, 0, sizeof f);
    const char *end = strrchr(line, '#');
    if(strncmp(line, "1|", 2) || !end || end == line || end[-1] != '|' || strlen(end) != 9) return false;
    char *rest;
    if(strtoul(end + 1, &rest, 16) != checksum(line, (int)(end - line)) || *rest) return false;
    int64_t v[6];
    const char *p = line + 2;
    for(int i = 0; i < 6; i++) {
        if(i == 3 && *p == '-' && p[1] == '|') { v[3] = INT32_MIN; p += 2; }       /* no altitude */
        else if(!number(&p, '|', &v[i])) return false;
    }
    if(v[0] < LZ_POS_NONE || v[0] > LZ_POS_TYPED || (v[0] && !lz_pos_place_ok(v[1], v[2]))) return false;
    f.pos.src = (lz_pos_src_t)v[0];
    f.pos.lat_i = (int32_t)v[1];
    f.pos.lon_i = (int32_t)v[2];
    f.pos.has_alt = v[3] != INT32_MIN;
    f.pos.alt_m = f.pos.has_alt ? (int32_t)v[3] : 0;
    f.pos.epoch = (uint32_t)v[4];
    f.sent = (uint32_t)v[5];
    while(p < end - 1) {
        char *e;
        unsigned long id = strtoul(p, &e, 16);
        if(e == p || *e != ':' || f.n >= MT_CHANNELS) return false;
        p = e + 1;
        long bits = strtol(p, &e, 10);
        if(e == p || (*e != ',' && *e != '|') || bits < 1 || bits > 32) return false;
        for(int i = 0; i < f.n; i++) if(f.s[i].id == id) return false;
        f.s[f.n].id = (uint32_t)id;
        f.s[f.n++].bits = (uint8_t)bits;
        p = e + 1;
    }
    if(out) *(file_t *)out = f;
    return true;
}

static bool newest(lz_pos_t *out);
static int  out_slot(uint32_t chan);
static void chan_gone(bool now);

static bool save(const share_t *s, int n, const lz_pos_t *pos)
{
    char line[180], alt[14] = "-";
    if(pos->has_alt) snprintf(alt, sizeof alt, "%ld", (long)pos->alt_m);
    int k = snprintf(line, sizeof line, "1|%d|%ld|%ld|%s|%lu|%lu|", (int)pos->src, (long)pos->lat_i, (long)pos->lon_i, alt,
                     (unsigned long)pos->epoch, (unsigned long)g_sent_epoch);
    for(int i = 0; i < n; i++) k += snprintf(line + k, sizeof line - k, "%s%lx:%d", i ? "," : "", (unsigned long)s[i].id, s[i].bits);
    k += snprintf(line + k, sizeof line - k, "|");
    snprintf(line + k, sizeof line - k, "#%08x\n", (unsigned)checksum(line, k));
    bool ok = lz_store_save_position(line, file_parse);
    memset(line, 0, sizeof line);
    if(!ok) return false;
    g_dirty = false;
    g_kept = pos->src != LZ_POS_NONE;
    g_kept_lat = pos->lat_i; g_kept_lon = pos->lon_i;
    g_kept_ms = lz_tick_ms();
    return true;
}

/* the typed place, or else the last one there was */
static bool to_keep(lz_pos_t *out)
{
    memset(out, 0, sizeof *out);
    return newest(out);
}

static bool save_now(void)
{
    lz_pos_t p;
    if(!g_ready) return false;
    to_keep(&p);
    return save(g_share, g_share_n, &p);
}

static void save_in(uint32_t ms)
{
    uint32_t due = lz_tick_ms() + ms;
    if(!g_dirty || (int32_t)(due - g_dirty_ms) < 0) g_dirty_ms = due;
    g_dirty = true;
}

void lz_pos_load(bool start)
{
    if(start) memset(g_pos, 0, sizeof g_pos);    /* otherwise what a GPS or the phone said since stays */
    file_t f;
    memset(&f, 0, sizeof f);
    int r = lz_store_load_position(file_parse, &f);
    if(r <= 0) memset(&f, 0, sizeof f);          /* also when it broke off in the middle */
    g_ready = r >= 0;
    memcpy(g_share, f.s, sizeof g_share);
    g_share_n = f.n;
    memset(g_out, 0, sizeof g_out);
    for(int i = 0; i < 4; i++) if(g_pos[i].old || i == LZ_POS_TYPED) memset(&g_pos[i], 0, sizeof g_pos[i]);
    if(f.pos.src && !g_pos[f.pos.src].src) {
        g_pos[f.pos.src] = f.pos;
        g_pos[f.pos.src].old = true;
        g_kept = true;
        g_kept_lat = f.pos.lat_i; g_kept_lon = f.pos.lon_i;
    }
    g_boot_ms = g_kept_ms = lz_tick_ms();
    g_poll_ms = g_boot_ms;
    g_dirty = g_sent = g_sent_guess = g_answered = false;
    g_sent_epoch = f.sent;
    if(f.sent) {                                  /* a restart is no reason to send again */
        uint32_t now = lz_svc_epoch(), ago = lz_svc_time_synced() && now > f.sent ? now - f.sent : 0;
        if(ago > 7 * 86400u) ago = 7 * 86400u;
        g_sent = true;
        g_sent_guess = !lz_svc_time_synced();     /* until then the hour starts now */
        g_sent_ms = g_boot_ms - ago * 1000u;
    }
    chan_gone(false);                             /* the power can fail between the two files */
}

bool lz_pos_ready(void) { return g_ready; }

/* ---------- the own position ---------- */

static uint32_t age_ms(const lz_pos_t *p) { return lz_tick_ms() - p->at_ms; }

static bool newest(lz_pos_t *out)
{
    const lz_pos_t *best = NULL;
    if(g_pos[LZ_POS_TYPED].src) best = &g_pos[LZ_POS_TYPED];
    for(int i = LZ_POS_GPS; i <= LZ_POS_PHONE && !best; i++)            /* the GPS first */
        if(g_pos[i].src && !g_pos[i].old && age_ms(&g_pos[i]) < (i == LZ_POS_GPS ? GPS_FRESH_MS : PHONE_FRESH_MS)) best = &g_pos[i];
    if(!best) for(int i = LZ_POS_GPS; i <= LZ_POS_PHONE; i++) {
        const lz_pos_t *p = &g_pos[i];
        if(p->src && (!best || (best->old && !p->old) || (best->old == p->old && !p->old && age_ms(p) < age_ms(best)))) best = p;
    }
    if(!best) return false;
    *out = *best;
    return true;
}

bool lz_pos_get(lz_pos_t *out) { return newest(out); }

/* 2.7.26 does not send a position that is from before the start, unless it is a fixed one */
static bool to_send(lz_pos_t *out) { return newest(out) && (!out->old || out->src == LZ_POS_TYPED); }

static void put(lz_pos_src_t src, int32_t lat_i, int32_t lon_i, bool has_alt, int32_t alt_m, int sats)
{
    lz_pos_t was, p = { src, lat_i, lon_i, has_alt, has_alt ? alt_m : 0, (uint8_t)(sats < 0 ? 0 : sats > 99 ? 99 : sats), false,
                        lz_tick_ms(), lz_svc_epoch() };
    static int32_t shown_lat, shown_lon;
    bool had = newest(&was);
    g_pos[src] = p;
    if(!newest(&p) || p.src != src) return;                              /* another one is in use */
    if(!had || was.src != src || was.old || lz_pos_metres(shown_lat, shown_lon, lat_i, lon_i) > 30) {
        shown_lat = lat_i; shown_lon = lon_i;
        lz_svc_pos_moved();
    }
    if(!g_kept || ((uint32_t)(lz_tick_ms() - g_kept_ms) >= KEEP_GAP_MS && lz_pos_metres(g_kept_lat, g_kept_lon, lat_i, lon_i) > MOVE_M)) save_in(0);
}

void lz_pos_from_gps(int32_t lat_i, int32_t lon_i, bool has_alt, int32_t alt_m, int sats)
{
    if(lz_pos_place_ok(lat_i, lon_i)) put(LZ_POS_GPS, lat_i, lon_i, has_alt, alt_m, sats);
}

void lz_pos_from_phone(int32_t lat_i, int32_t lon_i, bool has_alt, int32_t alt_m)
{
    if(lz_pos_place_ok(lat_i, lon_i)) put(LZ_POS_PHONE, lat_i, lon_i, has_alt, alt_m, 0);
}

void lz_pos_gps_off(void)
{
    if(!g_pos[LZ_POS_GPS].src) return;
    memset(&g_pos[LZ_POS_GPS], 0, sizeof g_pos[0]);
    if(!g_pos[LZ_POS_TYPED].src) save_in(0);
    lz_svc_pos_moved();
}

lz_pos_result_t lz_pos_fix(int32_t lat_i, int32_t lon_i, bool has_alt, int32_t alt_m)
{
    if(!lz_pos_place_ok(lat_i, lon_i)) return LZ_POS_BAD_TEXT;
    if(!g_ready) return LZ_POS_HELD;
    lz_pos_t p = { LZ_POS_TYPED, lat_i, lon_i, has_alt, has_alt ? alt_m : 0, 0, false, lz_tick_ms(), lz_svc_epoch() };
    if(!save(g_share, g_share_n, &p)) return lz_store_held() & LZ_FILE_POSITION ? LZ_POS_HELD : LZ_POS_CARD;
    g_pos[LZ_POS_TYPED] = p;
    for(int i = 0; i < g_share_n; i++) if(lz_pos_share(g_share[i].id)) g_out[out_slot(g_share[i].id)].fresh = true;   /* the others hear of it soon */
    lz_svc_pos_moved();
    return LZ_POS_OK;
}

lz_pos_result_t lz_pos_forget(void)
{
    memset(g_pos, 0, sizeof g_pos);
    memset(g_out, 0, sizeof g_out);
    lz_backend_withdraw_position(0, LZ_WITHDRAW_ALL);
    lz_svc_pos_moved();
    if(!g_ready) return LZ_POS_HELD;
    if(save_now()) return LZ_POS_OK;
    save_in(RETRY_MS);
    return LZ_POS_CARD_LATER;
}

lz_pos_result_t lz_pos_unfix(void) { return lz_pos_forget(); }

/* "47.3769, 8.5417", "-33.8568,151.2153", "47.3769 8.5417", with a degree sign or brackets around it */
static bool degrees(const char **s, int max, int32_t *out)
{
    const char *p = *s;
    while(*p == ' ' || *p == '(') p++;
    bool neg = *p == '-';
    if(*p == '-' || *p == '+') p++;
    int64_t v = 0;
    int whole = 0, part = 0;
    for(; *p >= '0' && *p <= '9'; p++, whole++) { v = v * 10 + (*p - '0'); if(whole > 3) return false; }
    if(!whole) return false;
    bool up = false;
    if(*p == '.') for(p++; *p >= '0' && *p <= '9'; p++, part++) {
        if(part < 7) v = v * 10 + (*p - '0');
        else if(part == 7) up = *p >= '5';
    }
    if(part > 20) return false;
    for(int i = part; i < 7; i++) v *= 10;
    v += up;
    if(v > (int64_t)max * 10000000) return false;
    if((uint8_t)*p == 0xC2 && (uint8_t)p[1] == 0xB0) p += 2;
    while(*p == ' ') p++;
    char c = (char)(*p & ~0x20);
    if(c && strchr(max == 90 ? "NS" : "EW", c)) {
        if(neg) return false;
        neg = c == 'S' || c == 'W';
        p++;
    }
    *out = (int32_t)(neg ? -v : v);
    *s = p;
    return true;
}

lz_pos_result_t lz_pos_type(const char *text)
{
    int32_t lat, lon;
    if(!degrees(&text, 90, &lat)) return LZ_POS_BAD_TEXT;
    const char *sep = text;
    while(*text == ' ' || *text == ',') text++;
    if(text == sep && text[-1] != ' ') return LZ_POS_BAD_TEXT;
    if(!degrees(&text, 180, &lon)) return LZ_POS_BAD_TEXT;
    while(*text == ' ' || *text == ')') text++;
    if(*text) return LZ_POS_BAD_TEXT;
    return lz_pos_fix(lat, lon, false, 0);
}

const char *lz_pos_age(const lz_pos_t *p, char *buf, size_t n)
{
    char ago[12];
    if(p->old) {
        if(!p->epoch || lz_svc_epoch() < p->epoch) snprintf(buf, n, "Before the last restart");
        else if(!strcmp(lz_fmt_ago(p->epoch, ago, sizeof ago), "now")) snprintf(buf, n, "Just now");
        else snprintf(buf, n, "%s ago", ago);
        return buf;
    }
    uint32_t s = age_ms(p) / 1000;
    if(s < 60) snprintf(buf, n, "Just now");
    else if(s < 3600) snprintf(buf, n, "%u min ago", (unsigned)(s / 60));
    else if(s < 86400) snprintf(buf, n, "%u h ago", (unsigned)(s / 3600));
    else snprintf(buf, n, "%u d ago", (unsigned)(s / 86400));
    return buf;
}

/* ---------- sharing ---------- */

int lz_pos_share_max(uint32_t chan)
{
    if(chan == 0) return PUBLIC_MAX;
    const mt_channel_t *c = lz_chan_by_id(chan);
    return !c ? 0 : lz_chan_is_open(c) ? PUBLIC_MAX : LZ_POS_EXACT;
}

static int share_find(uint32_t chan)
{
    for(int i = 0; i < g_share_n; i++) if(g_share[i].id == chan) return i;
    return -1;
}

int lz_pos_share(uint32_t chan)
{
    int i = g_ready ? share_find(chan) : -1, most = i < 0 ? 0 : lz_pos_share_max(chan);
    return i < 0 ? 0 : g_share[i].bits < most ? g_share[i].bits : most;
}

bool lz_pos_shared(void)
{
    for(int i = 0; i < g_share_n; i++) if(lz_pos_share(g_share[i].id)) return true;
    return false;
}

static void out_forget(uint32_t chan) { for(int i = 0; i < MT_CHANNELS; i++) if(g_out[i].id == chan) memset(&g_out[i], 0, sizeof g_out[i]); }

static int out_slot(uint32_t chan)       /* its record of what went out, a new one if need be */
{
    int free_i = 0;
    for(int i = 0; i < MT_CHANNELS; i++) {
        if((g_out[i].has || g_out[i].fresh) && g_out[i].id == chan) return i;
        if(!g_out[i].has && !g_out[i].fresh) free_i = i;
    }
    memset(&g_out[free_i], 0, sizeof g_out[0]);
    g_out[free_i].id = chan;
    return free_i;
}

lz_pos_result_t lz_pos_share_set(uint32_t chan, int bits)
{
    int most = lz_pos_share_max(chan), was = lz_pos_share(chan), asked = bits;
    if(bits > most) bits = most;
    if(bits < 0) bits = 0;
    if(!g_ready) return LZ_POS_HELD;
    if(asked > 0 && !most) return LZ_POS_NO_CHANNEL;
    share_t s[MT_CHANNELS];
    int n = 0;
    for(int i = 0; i < g_share_n; i++) if(g_share[i].id != chan) s[n++] = g_share[i];
    if(bits) {
        if(n >= MT_CHANNELS) return LZ_POS_NO_CHANNEL;
        s[n++] = (share_t){ chan, (uint8_t)bits };
    }
    lz_pos_t p;
    to_keep(&p);
    if(bits > was) {                     /* more than before: only once it is on the card */
        if(!save(s, n, &p)) return lz_store_held() & LZ_FILE_POSITION ? LZ_POS_HELD : LZ_POS_CARD;
    }
    memcpy(g_share, s, sizeof g_share);
    g_share_n = n;
    if(bits < was) lz_backend_withdraw_position(chan, LZ_WITHDRAW_CHANNEL);            /* what still waits is too precise now */
    if(!bits) out_forget(chan);
    else if(!was) g_out[out_slot(chan)].fresh = true;
    lz_svc_ui_later();
    if(bits > was || save(g_share, g_share_n, &p)) return LZ_POS_OK;     /* less: at once, whatever the card does */
    save_in(RETRY_MS);
    return LZ_POS_CARD_LATER;
}

_Static_assert(sizeof ((lz_pos_undo_t *)0)->share == sizeof g_share, "one for each channel");
void lz_pos_keep(lz_pos_undo_t *u)
{
    memcpy(u->share, g_share, sizeof g_share);
    u->n = g_share_n;
    u->typed = g_pos[LZ_POS_TYPED];
}

/* in memory at once; the card may be what failed */
void lz_pos_undo(const lz_pos_undo_t *u)
{
    for(int i = 0; i < g_share_n; i++) {
        int was = 0;
        for(int k = 0; k < u->n; k++) if(u->share[k].id == g_share[i].id) was = u->share[k].bits;
        if(g_share[i].bits > was) lz_backend_withdraw_position(g_share[i].id, LZ_WITHDRAW_CHANNEL);
        if(!was) out_forget(g_share[i].id);
    }
    memcpy(g_share, u->share, sizeof g_share);
    g_share_n = u->n;
    g_pos[LZ_POS_TYPED] = u->typed;
    lz_svc_pos_moved();
    if(!save_now()) save_in(RETRY_MS);
}

static void chan_gone(bool now)
{
    if(!g_ready || !lz_chan_known()) return;
    int n = 0, was = g_share_n;
    for(int i = 0; i < was; i++) {
        uint32_t id = g_share[i].id;
        if(id == 0 || lz_chan_by_id(id)) g_share[n++] = g_share[i];
        else { out_forget(id); lz_backend_withdraw_position(id, LZ_WITHDRAW_CHANNEL); }
    }
    g_share_n = n;
    if(n != was && (!now || !save_now())) save_in(now ? RETRY_MS : 2000);
}

void lz_pos_chan_changed(void) { chan_gone(true); }

/* ---------- packets ---------- */

static int put_fixed(uint8_t *b, int n, int field, uint32_t v)
{
    b[n++] = (uint8_t)(field << 3 | 5);
    for(int i = 0; i < 4; i++) b[n++] = (uint8_t)(v >> (8 * i));
    return n;
}
static int put_varint(uint8_t *b, int n, int field, uint64_t v)
{
    uint32_t key = (uint32_t)field << 3;
    if(key > 127) { b[n++] = (uint8_t)(key | 0x80); key >>= 7; }
    b[n++] = (uint8_t)key;
    while(v > 127) { b[n++] = (uint8_t)(v | 0x80); v >>= 7; }
    b[n++] = (uint8_t)v;
    return n;
}

/* A Position with nothing in it that is more precise than `bits`. Height and satellites
 * only with an exact one: the height narrows a place down, too. At most 42 bytes. */
#define PACKET_MAX 42
static int encode(uint8_t *b, const lz_pos_t *p, uint32_t time, int source, int bits)
{
    int n = put_fixed(b, 0, 1, (uint32_t)lz_pos_round(p->lat_i, bits));
    n = put_fixed(b, n, 2, (uint32_t)lz_pos_round(p->lon_i, bits));
    if(bits >= 32 && p->has_alt) n = put_varint(b, n, 3, (uint64_t)(int64_t)p->alt_m);
    if(time) n = put_fixed(b, n, 4, time);
    if(source) n = put_varint(b, n, 5, (uint64_t)source);
    if(bits >= 32 && p->sats) n = put_varint(b, n, 19, p->sats);
    return put_varint(b, n, 23, (uint64_t)(bits > 32 ? 32 : bits));
}

/* LocSource: 1 manual, 2 internal GPS, 3 external */
static int source_of(const lz_pos_t *p) { return p->src == LZ_POS_TYPED ? 1 : p->src == LZ_POS_GPS ? 2 : 3; }

int lz_pos_packet(uint8_t *buf, int cap, int bits)
{
    lz_pos_t p;
    if(cap < PACKET_MAX || bits <= 0 || !newest(&p)) return 0;
    return encode(buf, &p, p.old ? p.epoch : lz_svc_time_synced() ? lz_svc_epoch() - age_ms(&p) / 1000 : 0, source_of(&p), bits);
}

/* Ports whose messages can hold exact coordinates that we do not read: ATAK (72, 78, 257)
 * and the report for public maps (73). */
static bool other_places(uint16_t port) { return port == 72 || port == 73 || port == 78 || port == 257; }

bool lz_pos_gate(lz_mt_packet_t *p)
{
    if(other_places(p->portnum)) return lz_pos_share(p->chan) >= LZ_POS_EXACT;
    if(p->portnum != MT_PORT_POSITION) return true;
    mt_position_t m;
    if(!mt_position_decode(p->payload, p->plen, &m)) return false;
    int bits = lz_pos_share(p->chan);
    if(!bits || !m.has_lat || !m.has_lon || (!m.latitude_i && !m.longitude_i)) {     /* only the question stays */
        memset(p->payload, 0, sizeof p->payload);
        p->plen = 0;
        return p->want_response;
    }
    lz_pos_t at = { .lat_i = m.latitude_i, .lon_i = m.longitude_i, .has_alt = m.has_alt, .alt_m = m.altitude_m, .sats = m.sats };
    if(g_pos[LZ_POS_TYPED].src) {        /* the user typed a place in: that is what the others get, not where the phone is */
        at = g_pos[LZ_POS_TYPED];
        m.location_source = 1;
    }
    memset(p->payload, 0, sizeof p->payload);
    p->plen = (uint8_t)encode(p->payload, &at, m.time, m.location_source, bits);
    return true;
}

bool lz_pos_kept(const lz_mt_packet_t *p)
{
    return other_places(p->portnum) ? lz_pos_share(p->chan) < LZ_POS_EXACT : p->portnum == MT_PORT_POSITION && !p->plen && !p->want_response;
}

bool lz_pos_inside(const lz_mt_packet_t *p) { return other_places(p->portnum) || (p->portnum == MT_PORT_POSITION && p->plen); }

static bool send(uint32_t chan, uint32_t to, uint32_t request_id, int hops, const lz_pos_t *at, int bits)
{
    static lz_mt_packet_t *p;
    if(!p && !(p = (lz_mt_packet_t *)lz_cold_calloc(1, sizeof *p))) return false;
    memset(p, 0, sizeof *p);
    p->to = to;
    p->from = lz_svc_identity()->num;
    p->id = lz_svc_packet_id();
    p->chan = chan;
    p->portnum = MT_PORT_POSITION;
    p->request_id = request_id;
    p->hop_limit = p->hop_start = (uint8_t)hops;
    p->bg = !request_id;
    p->plen = (uint8_t)encode(p->payload, at, lz_svc_time_synced() ? lz_svc_epoch() : 0, source_of(at), bits);
    bool ok = lz_backend_send(p);
    if(ok) lz_mtc_own_position(p);
    memset(p, 0, sizeof *p);
    return ok;
}

int lz_pos_asked(uint32_t from, uint32_t id, uint32_t chan, int hops)
{
    lz_pos_t p;
    int bits = lz_pos_share(chan);
    if(!bits || !to_send(&p)) return -1;
    if(g_answered && (uint32_t)(lz_tick_ms() - g_answer_ms) < ANSWER_GAP_MS) return 0;
    if(!send(chan, from, id, hops, &p, bits)) return -1;
    g_answered = true;
    g_answer_ms = lz_tick_ms();
    return 1;
}

static uint32_t interval_ms(void)
{
    int n = lz_svc_mt_online() - ONLINE_FREE, sf = 11;
    float bw = 250;
    if(n <= 0) return INTERVAL_MS;
    lz_backend_mt_speed(&sf, &bw);
    return (uint32_t)((float)INTERVAL_MS * (1.0f + (float)n * ldexpf(1.0f, sf) / (bw * 100.0f)));
}

static bool moved(uint32_t chan, const lz_pos_t *p, int bits)
{
    for(int i = 0; i < MT_CHANNELS; i++) {
        if(g_out[i].id != chan || !(g_out[i].has || g_out[i].fresh)) continue;
        if(g_out[i].fresh) return true;                                   /* nobody there has it yet */
        return lz_pos_metres(lz_pos_round(g_out[i].lat_i, bits), lz_pos_round(g_out[i].lon_i, bits),
                             lz_pos_round(p->lat_i, bits), lz_pos_round(p->lon_i, bits)) >= MOVE_M;
    }
    return false;
}

static uint32_t out_age(uint32_t chan)
{
    for(int i = 0; i < MT_CHANNELS; i++) if(g_out[i].has && g_out[i].id == chan) return lz_tick_ms() - g_out[i].ms;
    return UINT32_MAX;
}

/* One packet per interval, as in 2.7.26, which sends on its first channel with sharing only.
 * We take turns: the channel that has waited longest is next. */
static void broadcast(void)
{
    lz_pos_t p;
    uint32_t now = lz_tick_ms(), since = now - g_sent_ms;
    if(g_sent_guess && lz_svc_time_synced()) {                             /* now we know how long we were off */
        uint32_t e = lz_svc_epoch(), ago = e > g_sent_epoch ? e - g_sent_epoch : 0;
        g_sent_guess = false;
        if(ago < 7 * 86400u && ago * 1000u > since) { g_sent_ms = now - ago * 1000u; since = ago * 1000u; }
    }
    if(!lz_pos_shared() || !to_send(&p)) return;
    bool due = !g_sent || since >= interval_ms();
    if(!due && since < MOVE_GAP_MS) return;
    int best = -1;
    for(int i = 0; i < g_share_n; i++) {
        int bits = lz_pos_share(g_share[i].id);
        if(!bits || (!due && !moved(g_share[i].id, &p, bits))) continue;
        if(best < 0 || out_age(g_share[i].id) > out_age(g_share[best].id)) best = i;
    }
    if(best < 0 || lz_backend_mt_busy_pct() >= BUSY_PCT) return;
    uint32_t chan = g_share[best].id;
    lz_backend_withdraw_position(0, LZ_WITHDRAW_REGULAR);                                 /* an older one that still waits */
    if(!send(chan, LZ_BROADCAST, 0, MT_HOP_DEFAULT, &p, lz_pos_share(chan))) return;
    int o = out_slot(chan);
    g_out[o].has = true;
    g_out[o].fresh = false;
    g_out[o].lat_i = p.lat_i; g_out[o].lon_i = p.lon_i;
    g_out[o].ms = g_sent_ms = now;
    g_sent = true;
    g_sent_guess = false;
    g_sent_epoch = lz_svc_epoch();
    save_in(2000);
}

void lz_pos_poll(void)
{
    uint32_t now = lz_tick_ms();
    if((uint32_t)(now - g_poll_ms) >= POLL_MS) {
        g_poll_ms = now;
        for(int i = 0; i < 4; i++) if(g_pos[i].src && !g_pos[i].old && age_ms(&g_pos[i]) > OLDEST_MS) g_pos[i].at_ms = now - OLDEST_MS;
        if(g_sent && now - g_sent_ms > OLDEST_MS) g_sent_ms = now - OLDEST_MS;
        for(int i = 0; i < MT_CHANNELS; i++) if(g_out[i].has && now - g_out[i].ms > OLDEST_MS) g_out[i].ms = now - OLDEST_MS;
        if(now - g_boot_ms >= START_MS) broadcast();
    }
    if(g_dirty && g_ready && lz_svc_save_due(g_dirty_ms) && !save_now()) g_dirty_ms = lz_tick_ms() + RETRY_MS;
}

void lz_pos_flush(void) { if(g_dirty && g_ready) save_now(); }

/* ---------- console ---------- */

void lz_pos_command(void (*print)(const char *line))
{
    static const char *const FROM[] = { "", "GPS", "phone", "typed in" };
    char line[96], a[32];
    lz_pos_t p;
    if(newest(&p)) {
        snprintf(line, sizeof line, "  %.7f, %.7f  %s, %s", (double)p.lat_i * 1e-7, (double)p.lon_i * 1e-7, FROM[p.src], lz_pos_age(&p, a, sizeof a));
        print(line);
        if(p.old && p.src != LZ_POS_TYPED) print("  not sent: from before the last restart");
    } else print("  no position");
    if(!g_ready) print("[err] mt_pos.cfg cannot be read: nothing is shared");
    for(int slot = 0; slot < MT_CHANNELS; slot++) {
        const mt_channel_t *c = mt_channel_get(slot);
        if(!c) continue;
        snprintf(line, sizeof line, "  %d  %-11.11s  %s", slot, slot ? lz_chan_name(c) : mt_radio_name(),
                 lz_pos_share_text(lz_pos_share(c->id), a, sizeof a));
        for(char *k = line; *k; k++) if((unsigned char)*k < 32 || *k == 127) *k = '?';     /* a name that came with a link */
        print(line);
    }
}
