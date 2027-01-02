/**
 * Mesh service core — owns the node table and thread index, mediates
 * between the radio backend and the UI. Backend-agnostic: the sim and the
 * real SX1262 driver both call the lz_core_on_* hooks below.
 */
#include "mesh.h"
#include "mt_channels.h"
#include "mt_trace.h"
#include "mt_position.h"
#include "gps.h"
#include "mt_preset.h"
#include "appstore.h"
#include "debug_trace.h"
#include "cold_mem.h"
#include "timekeep.h"
#include "../ui/perf/lz_perf.h"
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <math.h>
#include <time.h>
#include <stdlib.h>
#ifdef LZ_TARGET_TDECK
#include "esp_heap_caps.h"        /* node DB lives in PSRAM to save internal DRAM */
#include "esp_random.h"
#include "esp_rom_sys.h"
#include "bootloader_random.h"
#endif

/* store.c */
void lz_store_init(const char *datadir);
const char *lz_store_file_root(void);
void lz_store_set_appfs_root(const char *root);
const char *lz_store_appfs_root(void);
int  lz_store_file_roots(const char **out, int cap);
int  lz_store_scan_apps(lz_local_app_t *out, int cap);
int  lz_store_scan_app_issues(lz_local_app_issue_t *out, int cap);
void lz_store_apps_changed(void);
bool lz_store_prepare_app_data(const lz_local_app_t *app, char *path_out, int path_cap,
                               char *err, int err_cap);
bool lz_store_app_data_usage(const lz_local_app_t *app, uint32_t *used, uint32_t *quota,
                             char *err, int err_cap);
bool lz_store_clear_app_data(const lz_local_app_t *app, char *err, int err_cap);
bool lz_store_uninstall_local_app(const lz_local_app_t *app, bool keep_data,
                                  char *err, int err_cap);
int  lz_store_kept_data(lz_kept_data_t *out, int cap);
bool lz_store_delete_kept_data(const char *id, char *err, int err_cap);
bool lz_store_start_local_app(const lz_local_app_t *app, lz_local_app_session_t *out);
bool lz_store_local_app_action(lz_local_app_session_t *session, int idx);
void lz_store_stop_local_app(lz_local_app_session_t *session);
bool lz_store_ota_manifest_status(lz_ota_manifest_t *out);
int  lz_store_ota_manifest_selftest(char *buf, int n);
bool lz_store_security_status(lz_security_status_t *out);
bool lz_store_security_set_pin(const char *pin, char *err, int err_cap);
bool lz_store_security_check_pin(const char *pin);
bool lz_store_security_clear_pin(const char *pin, char *err, int err_cap);
int  lz_store_security_selftest(char *buf, int n);
void lz_store_append(const char *addr, const lz_msg_rt *m);
int  lz_store_load_tail(const char *addr, lz_msg_rt *ring, int cap);
bool lz_store_find_delivery(const char *addr, uint32_t pkt_id, lz_msg_rt *out);
bool lz_store_update_delivery(const char *addr, uint32_t old_pkt_id,
                              uint32_t new_pkt_id, uint8_t status,
                              uint8_t retries, uint8_t fail_reason);
bool lz_store_save_threads(const lz_thread_rt *t, int n);
int  lz_store_load_threads(lz_thread_rt *out, int cap);
bool lz_store_save_chats(const lz_thread_rt *t, int n);         /* those of private channels, in a file of their own */
int  lz_store_load_chats(lz_thread_rt *out, int cap);
bool lz_store_save_nodes(const lz_node_rt *nodes, int n);
int  lz_store_save_nodes_step(const lz_node_rt *nodes, int n, int lines);
int  lz_store_load_nodes(lz_node_rt *out, int cap);
void lz_store_save_identity(const char *longn, const char *shortn);
bool lz_store_load_identity(char *longn, int ln, char *shortn, int sn);

/* monotonic clock supplied by the platform layer */
extern uint32_t lz_tick_ms(void);

/* MeshCore TX (real backend on the T-Deck; absent in the sim -> weak/NULL) */
extern bool lz_backend_mc_send_public(const char *text) __attribute__((weak));
extern bool lz_backend_mc_dm(const char *name, const char *text) __attribute__((weak));
extern void lz_backend_mc_open(const char *name) __attribute__((weak));

static lz_node_rt   *g_nodes;     /* 45 KB node DB — PSRAM-backed on T-Deck (alloc in lz_svc_init) */
static int           g_node_count;
static lz_thread_rt  g_threads[LZ_MAX_THREADS];   /* stable: never reordered */
static int           g_thread_count;
static int           g_left_n;            /* of those: private channels that were left, last in g_order */
static int           g_order[LZ_MAX_THREADS];     /* display order, newest first */
static lz_msg_rt     g_tail[LZ_TAIL_MAX];
static int           g_tail_count;
static lz_thread_rt *g_open;
static void        (*g_dirty)(void);
static bool          g_nodes_dirty;        /* node DB has unsaved high-freq fields */
static uint32_t      g_nodes_due;          /* tick when they should be saved */
static bool          g_nodes_writing;      /* a sliced nodes.db save is running */
static bool          g_threads_dirty;      /* thread index has unsaved changes */
static uint32_t      g_threads_due;
static int           g_history_i;          /* next chat for lz_svc_init_history_step() */
static bool          g_radio_up;           /* lz_svc_init_radio() has run */
static int           g_threads_saved_n;    /* threads the saved index knows about */
static bool          g_ui_pending;         /* a redraw is owed */
static uint32_t      g_ui_gap;             /* ms it must stay clear of the last one; 0 = now */
static uint32_t      g_ui_last;            /* tick of the last redraw */
static bool          g_ui_busy;            /* finger down / list still moving */
static uint32_t      g_mc_event_seq;       /* MC0 companion resync/event anchor */
static uint32_t      g_mc_nodes_rev;       /* MeshCore node snapshot revision */
static uint32_t      g_mc_messages_rev;    /* MeshCore thread/message snapshot revision */
static bool          g_mc_events_enabled;
static char          g_mc_event_types[40] = "none";
#define MC0_EVENT_QUEUE 6
#define MC0_EVENT_LINE  240
static char          g_mc_events[MC0_EVENT_QUEUE][MC0_EVENT_LINE];
static uint8_t       g_mc_event_head;
static uint8_t       g_mc_event_count;
/* placeholder until onboarding sets the real name (and MAC sets the num) */
static lz_identity_t g_id = { 0x7c3af1d0, "!7c3af1d0", "Node", "NODE" };
static bool          g_have_identity;            /* false until onboarding done */
static bool          g_id_new;                   /* set by the user in this session */
static uint32_t      g_newest;                   /* latest stamp the chats and nodes had at the start */
static int           g_tz_std_min;               /* standard-time offset, minutes */
static int           g_dst_rule;                 /* LZ_DST_NONE / _US / _EU */
static char          g_tz_std_ab[6] = "UTC";     /* abbrev in standard time */
static char          g_tz_dst_ab[6] = "UTC";     /* abbrev in daylight time */

/* Our Meshtastic DMs on their way. Without an answer a DM is repeated with the SAME
 * packet id: the receiver drops the copies instead of showing them again, and an
 * answer to any of them counts. The waits start when the frame has left the antenna.
 * A stock node repeats a lost answer after about 7 s, so the first one is longer.
 * That is with LongFast; other presets are slower or faster. */
#define LZ_DELIVERY_PEND      16
#define LZ_DELIVERY_FIRST_MS  mt_answer_ms(8200, 1)
#define LZ_DELIVERY_NEXT_MS   mt_answer_ms(10000, 1)
#define LZ_DELIVERY_ECHO_MS   mt_answer_ms(20000, 2)    /* a neighbour relays it: the way is longer */
#define LZ_DELIVERY_NAK_MS    mt_answer_ms(5000, 1)     /* our key goes out first */
#define LZ_DELIVERY_QUEUED_MS 240000u   /* the backend never reported it sent (it asks for keys for 3 min) */
#define LZ_DELIVERY_RESUME_S  600       /* after a restart: older ones are not sent again */
#define LZ_DELIVERY_LATE_MS   600000u   /* failed, but a late answer still counts */
static struct {
    bool used, aired, echoed, nak, over;
    bool moved;                  /* sent on another preset or frequency: not repeated on this one */
    uint8_t retries, limit;      /* repeats done; allowed */
    uint8_t refused;             /* times the backend did not take a repeat */
    uint32_t pkt_id;
    uint32_t prev_id;            /* the id before the user sent it again */
    uint32_t since;
    char addr[16];
} g_delivery[LZ_DELIVERY_PEND];
static uint32_t g_moved_at;                             /* epoch of that change */

static lz_thread_rt *find_thread(uint32_t num);
static void reorder_threads(void);
static void mc0_note_node_change(const lz_node_rt *n);
static void mc0_note_message_change(const char *kind, const lz_thread_rt *t,
                                    const char *text, bool self);
static void mc0_note_tx_status(const char *kind, const char *target,
                               const char *client_mid, const char *status);

/* ---------- helpers ---------- */

static uint32_t now_epoch(void)                  /* UTC */
{
    return lz_tk_now();
}

static bool local_app_has_token(const char *text, const char *token)
{
    return text && token && strstr(text, token) != NULL;
}

static bool local_app_session_has_token(const lz_local_app_session_t *s, const char *token)
{
    if(!s) return false;
    if(local_app_has_token(s->status, token) || local_app_has_token(s->body, token))
        return true;
    for(int i = 0; i < s->action_count; i++) {
        if(local_app_has_token(s->actions[i].status, token) ||
           local_app_has_token(s->actions[i].body, token))
            return true;
    }
    return false;
}

static bool local_app_token_fail(lz_local_app_session_t *s, const char *msg)
{
    if(s) {
        snprintf(s->status, sizeof s->status, "Launch blocked");
        snprintf(s->body, sizeof s->body, "%s", msg);
        snprintf(s->error, sizeof s->error, "%s", msg);
    }
    return false;
}

static void local_app_append_text(char *out, size_t cap, size_t *len, const char *text)
{
    if(!out || !len || !text || cap == 0) return;
    while(*text && *len + 1 < cap) out[(*len)++] = *text++;
}

static void local_app_expand_text(char *text, size_t cap,
                                  const char *time_s, const char *battery_s)
{
    if(!text || cap == 0 ||
       (!local_app_has_token(text, "{time}") && !local_app_has_token(text, "{battery}")))
        return;

    char src[LZ_LOCAL_APP_BODY_MAX];
    snprintf(src, sizeof src, "%s", text);
    char expanded[LZ_LOCAL_APP_BODY_MAX];
    size_t out = 0;
    const char *p = src;
    while(*p && out + 1 < cap) {
        if(strncmp(p, "{time}", 6) == 0) {
            local_app_append_text(expanded, cap, &out, time_s);
            p += 6;
        } else if(strncmp(p, "{battery}", 9) == 0) {
            local_app_append_text(expanded, cap, &out, battery_s);
            p += 9;
        } else {
            expanded[out++] = *p++;
        }
    }
    expanded[out] = 0;
    snprintf(text, cap, "%s", expanded);
}

static void local_app_battery_token(char *out, size_t cap)
{
    lz_sysinfo_t si;
    lz_svc_sysinfo(&si);
    if(si.battery_pct >= 0) snprintf(out, cap, "%s%d%%", si.battery_est ? "~" : "", si.battery_pct);
    else if(si.battery_v > 0.0f) snprintf(out, cap, "%.2fV", (double)si.battery_v);
    else if(si.usb) snprintf(out, cap, "USB");
    else snprintf(out, cap, "unknown");
}

static bool local_app_expand_session(lz_local_app_session_t *s)
{
    if(!s) return false;
    if(s->error[0]) {
        lz_local_app_runtime_refresh(s);
        return true;
    }
    if(s->scripted) return true;        /* no text to fill in; app_rt.c has its own limits */
    bool need_time = local_app_session_has_token(s, "{time}");
    bool need_battery = local_app_session_has_token(s, "{battery}");
    if(need_time && (s->permissions & LZ_APP_PERM_SYSTEM_TIME) == 0)
        return local_app_token_fail(s, "time permission missing");
    if(need_battery && (s->permissions & LZ_APP_PERM_BATTERY) == 0)
        return local_app_token_fail(s, "battery permission missing");

    char time_s[16], battery_s[16];
    lz_fmt_now(time_s, sizeof time_s);
    local_app_battery_token(battery_s, sizeof battery_s);
    local_app_expand_text(s->status, sizeof s->status, time_s, battery_s);
    local_app_expand_text(s->body, sizeof s->body, time_s, battery_s);
    return lz_local_app_runtime_within_budget(s);
}

/* ---- packet ids ----
 * The id is part of the nonce of the encryption, so it must never repeat, also not
 * after a restart. esp_random() is only truly random while Wi-Fi or Bluetooth is
 * on or while the bootloader's noise source feeds it. That source can only run
 * before the ADC, Wi-Fi and Bluetooth are used, so take a seed from it at the
 * start of the boot and mix it into every number. */
static uint64_t g_rng;
static uint32_t g_pool[8];                       /* the same for keys */

/* The device calls this first of all in setup(): the noise source takes the ADC and
 * must not run once the ADC, Wi-Fi or Bluetooth has been used. */
void lz_svc_seed_random(void)
{
#ifdef LZ_TARGET_TDECK
    bootloader_random_enable();
    for(int i = 0; i < 32; i++) {
        esp_rom_delay_us(20);                   /* let new noise come in */
        g_rng = (g_rng << 13 | g_rng >> 51) ^ esp_random();
    }
    for(int i = 0; i < 32; i++) {
        esp_rom_delay_us(20);
        g_pool[i & 7] = (g_pool[i & 7] << 7 | g_pool[i & 7] >> 25) ^ esp_random();
    }
    bootloader_random_disable();
#else
    static uint32_t n;
    g_rng ^= ((uint64_t)time(NULL) << 32) ^ ((uint64_t)clock() << 8) ^ (uintptr_t)&g_rng ^ ++n;
    for(int i = 0; i < 8; i++) g_pool[i] ^= (uint32_t)(g_rng >> (i * 4)) * 2654435761u;
#endif
}

static uint32_t rng_next(void)                   /* splitmix64 */
{
    uint64_t z = g_rng += 0x9E3779B97F4A7C15ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    z ^= z >> 31;
#ifdef LZ_TARGET_TDECK
    z ^= esp_random();
#endif
    return (uint32_t)z;
}

void lz_svc_random(uint8_t *out, int n)
{
    static uint32_t count;
    for(int i = 0; i < n; i++) {
        if(!(i & 3)) {
            uint32_t v = rng_next();
            g_pool[count++ & 7] += v ^ lz_tick_ms();
        }
        out[i] = (uint8_t)(i < (int)sizeof g_pool ? ((const uint8_t *)g_pool)[i] : rng_next());
    }
}

static int delivery_find(uint32_t pkt_id)
{
    for(int i = 0; pkt_id && i < LZ_DELIVERY_PEND; i++)
        if(g_delivery[i].used && g_delivery[i].pkt_id == pkt_id) return i;
    return -1;
}

uint32_t lz_svc_packet_id(void)
{
    for(;;) {
        uint32_t id = rng_next();
        if(!id || delivery_find(id) >= 0) continue;
        bool taken = false;
        for(int i = 0; i < g_tail_count; i++) taken |= g_tail[i].pkt_id == id;
        if(!taken) return id;
    }
}

/* Follow a DM. `saved` = read back from the card: it is not in the radio's queue. */
static void delivery_track(const char *addr, uint32_t pkt_id, uint8_t retries, bool saved)
{
    if(!pkt_id || (saved && delivery_find(pkt_id) >= 0)) return;
    int slot = -1, oldest = 0;
    for(int i = 0; i < LZ_DELIVERY_PEND; i++) {
        if(!g_delivery[i].used) { slot = i; break; }
        /* finished ones go first */
        if(g_delivery[i].over != g_delivery[oldest].over ? g_delivery[i].over
           : (int32_t)(g_delivery[i].since - g_delivery[oldest].since) < 0) oldest = i;
    }
    /* table full: evict the oldest so the newest send is never dropped (it would
     * sit in SENDING forever). The evicted one is still saved as SENDING and is
     * tracked again when its chat is opened, or after a restart. */
    if(slot < 0) slot = oldest;
    memset(&g_delivery[slot], 0, sizeof g_delivery[slot]);
    g_delivery[slot].used = true;
    g_delivery[slot].aired = saved;
    g_delivery[slot].pkt_id = pkt_id;
    g_delivery[slot].since = lz_tick_ms();
    g_delivery[slot].retries = retries;
    g_delivery[slot].limit = LZ_MSG_RETRY_MAX;
    snprintf(g_delivery[slot].addr, sizeof g_delivery[slot].addr, "%s", addr);
}

static const char *delivery_addr(uint32_t pkt_id)
{
    int i = delivery_find(pkt_id);
    return i < 0 ? NULL : g_delivery[i].addr;
}

static uint8_t delivery_retries(uint32_t pkt_id)
{
    int i = delivery_find(pkt_id);
    return i < 0 ? 0 : g_delivery[i].retries;
}

static void delivery_forget(uint32_t pkt_id)
{
    int i = delivery_find(pkt_id);
    if(i >= 0) g_delivery[i].used = false;
}

const char *lz_svc_delivery_fail_label(uint8_t reason)
{
    switch(reason) {
        case LZ_FAIL_RADIO_SEND:  return "radio send";
        case LZ_FAIL_ACK_TIMEOUT: return "ack timeout";
        case LZ_FAIL_RETRY_LIMIT: return "no answer";
        case LZ_FAIL_REFUSED:     return "they cannot decrypt it";
        default:                  return "failed";
    }
}

static const char *delivery_status_label(uint8_t status)
{
    switch(status) {
        case LZ_MSG_SENDING:   return "sending";
        case LZ_MSG_DELIVERED: return "delivered";
        case LZ_MSG_FAILED:    return "failed";
        default:               return "none";
    }
}

static int buf_appendf(char *buf, int n, int pos, const char *fmt, ...)
{
    if(!buf || n <= 0 || pos >= n) return pos;
    va_list ap;
    va_start(ap, fmt);
    int wrote = vsnprintf(buf + pos, (size_t)(n - pos), fmt, ap);
    va_end(ap);
    if(wrote < 0) return pos;
    pos += wrote;
    if(pos >= n) pos = n - 1;
    return pos;
}

/* days since 1970-01-01 for a civil date (Howard Hinnant's algorithm) */
static long days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    long era = (y >= 0 ? y : y - 399) / 400;
    int yoe = (int)(y - era * 400);
    int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097L + doe - 719468;
}

/* 0=Sunday .. 6=Saturday for a day-count since the 1970 epoch (a Thursday) */
static int weekday(long days) { return (int)(((days % 7) + 4 + 7) % 7); }
static int nth_sunday(int y, int m, int nth)     /* day-of-month of the Nth Sunday */
{
    int wd = weekday(days_from_civil(y, m, 1));
    return 1 + ((7 - wd) % 7) + (nth - 1) * 7;
}
static int last_sunday(int y, int m, int last_day)
{
    return last_day - weekday(days_from_civil(y, m, last_day));
}

static void lz_gmtime(const time_t *t, struct tm *out)
{
#if defined(_WIN32)
    gmtime_s(out, t);
#else
    gmtime_r(t, out);
#endif
}

/* is daylight saving in effect at this UTC instant for the active zone? */
static bool dst_at(uint32_t utc)
{
    if(g_dst_rule == LZ_DST_NONE) return false;
    if(g_dst_rule == LZ_DST_US) {
        /* 2nd Sun Mar 02:00 .. 1st Sun Nov 02:00, in local standard time */
        time_t t = (time_t)(utc + g_tz_std_min * 60);
        struct tm tm; lz_gmtime(&t, &tm);
        int m = tm.tm_mon + 1, d = tm.tm_mday, h = tm.tm_hour;
        int y = tm.tm_year + 1900;
        if(m < 3 || m > 11) return false;
        if(m > 3 && m < 11) return true;
        if(m == 3) { int s = nth_sunday(y, 3, 2);  return d > s || (d == s && h >= 2); }
        int e = nth_sunday(y, 11, 1);              return d < e || (d == e && h < 2);
    }
    /* EU: last Sun Mar 01:00 UTC .. last Sun Oct 01:00 UTC */
    time_t t = (time_t)utc;
    struct tm tm; lz_gmtime(&t, &tm);
    int m = tm.tm_mon + 1, d = tm.tm_mday, h = tm.tm_hour, y = tm.tm_year + 1900;
    if(m < 3 || m > 10) return false;
    if(m > 3 && m < 10) return true;
    if(m == 3) { int s = last_sunday(y, 3, 31);  return d > s || (d == s && h >= 1); }
    int e = last_sunday(y, 10, 31);              return d < e || (d == e && h < 1);
}

static int eff_tz_min(void) { return g_tz_std_min + (dst_at(now_epoch()) ? 60 : 0); }
static uint32_t now_local(void) { return now_epoch() + eff_tz_min() * 60; }

const lz_identity_t *lz_svc_identity(void) { return &g_id; }

/* a name that is there but cannot be read just now is no first start */
bool lz_svc_needs_onboarding(void) { return !g_have_identity && !(lz_store_held() & LZ_FILE_IDENTITY); }

void lz_svc_set_dirty_cb(void (*cb)(void)) { g_dirty = cb; }

/* Redraw requests only leave a note here; lz_svc_ui_poll() draws once per loop
 * at most, so a burst of packets costs one rebuild and the last change is never
 * lost. Node facts (battery, position...) are less urgent than messages. */
#define LZ_UI_GAP_MSG_MS  250u
#define LZ_UI_GAP_NODE_MS 1000u
static bool g_ui_news;               /* all of it is what the radio brought in */
static void ui_request(uint32_t gap, bool news)
{
    if(!g_ui_pending || gap < g_ui_gap) g_ui_gap = gap;
    g_ui_news = news && (g_ui_news || !g_ui_pending);
    g_ui_pending = true;
}
static void mark_dirty(void)       { ui_request(LZ_UI_GAP_MSG_MS, true); }
static void mark_dirty_node(void)  { ui_request(LZ_UI_GAP_NODE_MS, true); }
static void mark_dirty_now(void)   { ui_request(0, false); }       /* the user did this */
void lz_svc_ui_later(void)         { ui_request(1, false); }
bool lz_svc_ui_news(void)          { return g_ui_news; }

void lz_svc_ui_drawn(void) { g_ui_pending = false; g_ui_last = lz_tick_ms(); }

bool lz_svc_ui_poll(int busy)
{
    g_ui_busy = busy != LZ_UI_IDLE;
    if(!g_ui_pending || !g_dirty || busy == LZ_UI_MOVES) return false;
    if(g_ui_gap && (busy || (uint32_t)(lz_tick_ms() - g_ui_last) < g_ui_gap)) return false;
    lz_svc_ui_drawn();
    g_dirty();
    g_ui_last = lz_tick_ms();           /* count the gap from the end of a slow build */
    return true;
}

/* Heard-by tracking (RAM only): when a neighbour rebroadcasts a packet we sent,
 * the backend/sim calls lz_core_on_echo(); we count the distinct non-zero relays
 * per sent packet id: one byte on Meshtastic, 1-3 on MeshCore, whose packets have
 * no id, so their hash serves as one.
 * Ring of HEARD_N slots; id 0 = the last message was not sent, nothing to count. */
#define HEARD_N 8
#define HEARD_RELAYS 16
typedef struct {
    uint32_t pkt_id, seq;
    char     addr[16];
    uint32_t relay[HEARD_RELAYS];
    uint8_t  n;
    bool     used;
} heard_slot_t;
static heard_slot_t g_heard[HEARD_N];
static int      g_heard_head;
static uint32_t g_heard_seq;

static void heard_track(const char *addr, uint32_t pid)   /* overwrite the oldest slot (ring) */
{
    heard_slot_t *s = &g_heard[g_heard_head];
    g_heard_head = (g_heard_head + 1) % HEARD_N;
    memset(s, 0, sizeof *s);
    s->pkt_id = pid;
    s->seq = ++g_heard_seq;
    snprintf(s->addr, sizeof s->addr, "%s", addr ? addr : "");
    s->used = true;
}

static int heard_count_addr(const char *addr)            /* n of the NEWEST used slot for addr, else -1 */
{
    int idx = -1;
    for(int i = 0; addr && i < HEARD_N; i++) {
        if(!g_heard[i].used || strcmp(g_heard[i].addr, addr) != 0) continue;
        if(idx < 0 || g_heard[i].seq > g_heard[idx].seq) idx = i;
    }
    return idx < 0 || !g_heard[idx].pkt_id ? -1 : (int)g_heard[idx].n;
}

void lz_core_on_echo(uint32_t pkt_id, uint32_t relay)
{
    if(pkt_id == 0 || relay == 0) return;
    lz_trace_on_echo(pkt_id);
    int d = delivery_find(pkt_id);
    if(d >= 0 && !g_delivery[d].echoed) {      /* on its way: more patience, and one repeat at most */
        g_delivery[d].echoed = true;
        if(g_delivery[d].limit > g_delivery[d].retries + 1) g_delivery[d].limit = g_delivery[d].retries + 1;
    }
    for(int i = 0; i < HEARD_N; i++) {
        if(!g_heard[i].used || g_heard[i].pkt_id != pkt_id) continue;
        for(uint8_t j = 0; j < g_heard[i].n; j++)
            if(g_heard[i].relay[j] == relay) return;   /* already counted */
        if(g_heard[i].n < HEARD_RELAYS) {
            g_heard[i].relay[g_heard[i].n++] = relay;
            if(lz_dbg_on(LZ_DBG_RADIO))
                lz_dbg_log(LZ_DBG_RADIO, NULL, "echo 0x%08x relay 0x%02x -> heard %d",
                           (unsigned)pkt_id, (unsigned)relay, g_heard[i].n);
            mark_dirty();
        }
        return;
    }
}

int lz_svc_heard_count(const lz_thread_rt *t) { return t ? heard_count_addr(t->addr) : -1; }

int lz_svc_heard_selftest(char *buf, int n)
{
    static heard_slot_t save[HEARD_N];
    int save_head = g_heard_head;
    memcpy(save, g_heard, sizeof save);
    memset(g_heard, 0, sizeof g_heard);

    heard_track("!selftest", 0x1234);
    lz_core_on_echo(0x1234, 0x11); lz_core_on_echo(0x1234, 0x11); /* dup */
    lz_core_on_echo(0x1234, 0x22); lz_core_on_echo(0x1234, 0);    /* 0 ignored */
    lz_core_on_echo(0x9999, 0x33);                                /* unknown id ignored */
    int fail = 0;
    if(heard_count_addr("!selftest") != 2 || heard_count_addr("!other") != -1) fail = 1;
    heard_track("!selftest", 0x5678);
    if(heard_count_addr("!selftest") != 0) fail = 1;              /* newest slot wins */
    heard_track("!selftest", 0);
    if(heard_count_addr("!selftest") != -1) fail = 1;             /* not sent, nothing to count */

    memcpy(g_heard, save, sizeof save);
    g_heard_head = save_head;
    if(fail) { snprintf(buf, n, "heard-by selftest: count mismatch"); return 1; }
    return 0;
}

/* nodes.db and threads.idx are rewritten whole, so the RX path only marks them.
 * nodes.db (up to ~60 KB) then goes out a few lines per loop. Messages are not
 * delayed: lz_store_append() writes each one as it arrives. */
#define LZ_NODES_LATER_MS   30000u    /* battery, position, last heard */
#define LZ_NODES_SOON_MS     5000u    /* new node, name, key */
#define LZ_THREADS_LATER_MS  1500u    /* last line, unread count */
#define LZ_SAVE_BUSY_MAX_MS 10000u    /* a touch can hold a save back this long */
#define LZ_NODES_STEP_LINES     4
#define LZ_NODES_STEP_GAP_MS   20u

static void nodes_save_now(void)
{
    bool ok = lz_store_save_nodes(g_nodes, g_node_count);
    g_nodes_dirty = !ok;                 /* card trouble: try again later */
    if(!ok) g_nodes_due = lz_tick_ms() + LZ_NODES_LATER_MS;
    g_nodes_writing = false;
}

static void nodes_mark_dirty(uint32_t in_ms)
{
    uint32_t due = lz_tick_ms() + in_ms;
    if(!g_nodes_dirty || (int32_t)(due - g_nodes_due) < 0) g_nodes_due = due;
    g_nodes_dirty = true;
}

static bool save_due(uint32_t due)
{
    int32_t late = (int32_t)(lz_tick_ms() - due);
    return late >= 0 && (!g_ui_busy || late >= (int32_t)LZ_SAVE_BUSY_MAX_MS);
}

bool lz_svc_save_due(uint32_t due_ms) { return save_due(due_ms); }

static void nodes_flush(void)
{
    static uint32_t last_step;
    if(!g_nodes_writing) {
        if(!g_nodes_dirty || !save_due(g_nodes_due)) return;
        g_nodes_writing = true;
        g_nodes_dirty = false;          /* changes from here on ask for another save */
    } else if((uint32_t)(lz_tick_ms() - last_step) < (g_ui_busy ? LZ_SAVE_BUSY_MAX_MS : LZ_NODES_STEP_GAP_MS)) return;
    int r = lz_store_save_nodes_step(g_nodes, g_node_count, LZ_NODES_STEP_LINES);
    last_step = lz_tick_ms();
    if(r) g_nodes_writing = false;
    if(r < 0) nodes_mark_dirty(LZ_NODES_LATER_MS);      /* card trouble: try again later */
}

/* The chats of private channels, only when there is something new in them. */
static uint32_t g_chats_sum;
static uint32_t chats_sum(void)
{
    uint32_t h = 0;
    for(int i = 0; i < g_thread_count; i++) {
        const lz_thread_rt *t = &g_threads[i];
        if(!t->chan || t->left) continue;
        uint32_t w[3] = { t->chan, t->last_ts, (uint32_t)t->unread }, k = 2166136261u;
        for(int j = 0; j < 3; j++) k = (k ^ w[j]) * 16777619u;
        for(const char *p = t->last_text; *p; p++) k = (k ^ (uint8_t)*p) * 16777619u;
        for(const char *p = t->name; *p; p++) k = (k ^ (uint8_t)*p) * 16777619u;
        h += k | 1;
    }
    return h;
}

static bool chats_save(void)
{
    uint32_t sum = chats_sum();
    if(sum == g_chats_sum) return true;
    if(!lz_store_save_chats(g_threads, g_thread_count)) return false;
    g_chats_sum = sum;
    return true;
}

static void threads_save_now(void)
{
    bool ok = lz_store_save_threads(g_threads, g_thread_count);
    ok = chats_save() && ok;
    g_threads_dirty = !ok;               /* card trouble: try again later */
    if(!ok) g_threads_due = lz_tick_ms() + LZ_NODES_LATER_MS;
    g_threads_saved_n = g_thread_count;
}

/* A chat missing from the index would hide its saved messages after a power
 * cut, so a new one is written at once; the rest can wait a moment. */
static void threads_changed(void)
{
    if(g_thread_count != g_threads_saved_n) { threads_save_now(); return; }
    if(!g_threads_dirty) g_threads_due = lz_tick_ms() + LZ_THREADS_LATER_MS;
    g_threads_dirty = true;
}

static void threads_flush(void)
{
    if(g_threads_dirty && save_due(g_threads_due)) threads_save_now();
}

void lz_svc_flush(void)
{
    while(lz_store_save_unsaved()) {}
    if(g_threads_dirty) threads_save_now();
    if(g_nodes_dirty || g_nodes_writing) nodes_save_now();
    lz_pos_flush();
    lz_tk_save();
}

const char *lz_svc_file_root(void)
{
    return lz_store_file_root();
}

void lz_svc_set_appfs_root(const char *root)
{
    lz_store_set_appfs_root(root);
}

int lz_svc_file_roots(const char **out, int cap)
{
    return lz_store_file_roots(out, cap);
}

int lz_svc_scan_apps(lz_local_app_t *out, int cap)
{
    return lz_store_scan_apps(out, cap);
}

void lz_svc_apps_rescan(void) { lz_store_apps_changed(); }

int lz_svc_scan_app_issues(lz_local_app_issue_t *out, int cap)
{
    return lz_store_scan_app_issues(out, cap);
}

bool lz_svc_prepare_app_data(const lz_local_app_t *app, char *path_out, int path_cap,
                             char *err, int err_cap)
{
    return lz_store_prepare_app_data(app, path_out, path_cap, err, err_cap);
}

bool lz_svc_app_data_usage(const lz_local_app_t *app, uint32_t *used, uint32_t *quota,
                           char *err, int err_cap)
{
    return lz_store_app_data_usage(app, used, quota, err, err_cap);
}

bool lz_svc_clear_app_data(const lz_local_app_t *app, char *err, int err_cap)
{
    return lz_store_clear_app_data(app, err, err_cap);
}

bool lz_svc_uninstall_local_app(const lz_local_app_t *app, bool keep_data,
                                char *err, int err_cap)
{
    return lz_store_uninstall_local_app(app, keep_data, err, err_cap);
    }
int lz_svc_kept_data(lz_kept_data_t *out, int cap) { return lz_store_kept_data(out, cap); }
bool lz_svc_delete_kept_data(const char *id, char *err, int err_cap)
{
    return lz_store_delete_kept_data(id, err, err_cap);
}
bool lz_svc_start_local_app(const lz_local_app_t *app, lz_local_app_session_t *out)
{
    if(!lz_store_start_local_app(app, out)) return false;
    return local_app_expand_session(out);
}

static bool local_app_notify_effect(const char *effect, char *body, size_t cap)
{
    if(!effect || !body || cap == 0) return false;
    if(strncmp(effect, "notify:", 7) != 0 || !effect[7]) return false;
    const char *src = effect + 7;
    while(*src == ' ' || *src == '\t') src++;
    size_t j = 0;
    while(*src && j + 1 < cap) {
        char c = *src++;
        if(c == '\r' || c == '\n' || c < 32) c = ' ';
        body[j++] = c;
    }
    while(j > 0 && body[j - 1] == ' ') j--;
    body[j] = 0;
    return body[0] != 0;
}

bool lz_svc_local_app_action(lz_local_app_session_t *session, int idx)
{
    if(!lz_store_local_app_action(session, idx)) return false;
    bool ok = local_app_expand_session(session);
    if(ok && idx >= 0 && idx < session->action_count) {
        char note[LZ_FEEDBACK_BODY_MAX];
        if(local_app_notify_effect(session->actions[idx].effect, note, sizeof note)) {
            lz_svc_feedback_notify(session->title, session->actions[idx].label, note);
        }
    }
    return ok;
}

void lz_svc_stop_local_app(lz_local_app_session_t *session)
{
    lz_store_stop_local_app(session);
}

bool lz_svc_ota_manifest_status(lz_ota_manifest_t *out)
{
    return lz_store_ota_manifest_status(out);
}

int lz_svc_ota_manifest_selftest(char *buf, int n)
{
    return lz_store_ota_manifest_selftest(buf, n);
}

bool lz_svc_security_status(lz_security_status_t *out)
{
    return lz_store_security_status(out);
}

bool lz_svc_security_set_pin(const char *pin, char *err, int err_cap)
{
    return lz_store_security_set_pin(pin, err, err_cap);
}

bool lz_svc_security_check_pin(const char *pin)
{
    return lz_store_security_check_pin(pin);
}

bool lz_svc_security_clear_pin(const char *pin, char *err, int err_cap)
{
    return lz_store_security_clear_pin(pin, err, err_cap);
}

int lz_svc_security_selftest(char *buf, int n)
{
    return lz_store_security_selftest(buf, n);
}

const char *lz_fmt_ago(uint32_t ts, char *buf, size_t n)
{
    if(ts == 0) { snprintf(buf, n, "-"); return buf; }
    uint32_t now = now_epoch();
    if(ts < lz_tk_start_time()) { snprintf(buf, n, "-"); return buf; }   /* nobody knows how long the device was off */
    long d = (long)now - (long)ts;
    if(d < 0) d = 0;
    if(d < 45)            snprintf(buf, n, "now");
    else if(d < 3600)     snprintf(buf, n, "%ldm", d / 60);
    else if(d < 86400)    snprintf(buf, n, "%ldh", d / 3600);
    else                  snprintf(buf, n, "%ldd", d / 86400);
    return buf;
}

static bool g_clock_24;                              /* false = 12-hour (AM/PM) */
void lz_svc_set_clock24(bool on) { g_clock_24 = on; }
bool lz_svc_clock24(void) { return g_clock_24; }

/* format a local seconds-of-day as 24-hour "14:23" or 12-hour "2:23 PM" */
static const char *fmt_hm_local(uint32_t secs, char *buf, size_t n)
{
    unsigned h = (secs / 3600) % 24, m = (secs % 3600) / 60;
    if(g_clock_24) snprintf(buf, n, "%02u:%02u", h, m);
    else {
        unsigned h12 = h % 12; if(h12 == 0) h12 = 12;
        snprintf(buf, n, "%u:%02u %s", h12, m, h < 12 ? "AM" : "PM");
    }
    return buf;
}

const char *lz_fmt_hm(uint32_t ts, char *buf, size_t n)
{
    return fmt_hm_local((ts + eff_tz_min() * 60) % 86400, buf, n);   /* stored UTC -> local */
}

bool lz_node_messageable(const lz_node_rt *n)
{
    if(!n) return false;
    /* MeshCore is locked until Stage 2: nothing on it is messageable yet */
    if(!LZ_MESHCORE_ENABLED && n->net == LZ_NET_MC) return false;
    /* infrastructure is not a person: Meshtastic Router/Repeater, MeshCore
     * Repeater/Sensor/Room are observable but never DM targets */
    return strcmp(n->role, "Client") == 0 ||
           strcmp(n->role, "ClientMute") == 0 ||
           strcmp(n->role, "Tracker") == 0 ||
           strcmp(n->role, "TAK") == 0 ||
           strcmp(n->role, "Hidden") == 0 ||
           strcmp(n->role, "LostFound") == 0 ||
           strcmp(n->role, "TakTracker") == 0 ||
           strcmp(n->role, "Chat") == 0;
}

const char *lz_svc_mt_role_label(int role)
{
    switch(role) {
        case 0:  return "Client";
        case 1:  return "ClientMute";
        case 2:  return "Router";
        case 3:  return "Router";
        case 4:  return "Repeater";
        case 5:  return "Tracker";
        case 6:  return "Sensor";
        case 7:  return "TAK";
        case 8:  return "Hidden";
        case 9:  return "LostFound";
        case 10: return "TakTracker";
        case 11: return "RouterLate";
        default: return "Client";
    }
}

const char *lz_svc_mt_hw_label(int hw)
{
    switch(hw) {
        case 4:   return "T-Beam";
        case 5:   return "Heltec V2";
        case 7:   return "T-Echo";
        case 9:   return "RAK4631";
        case 10:  return "Heltec V2.1";
        case 12:  return "T-Beam S3";
        case 16:  return "T-LoRa T3S3";
        case 43:  return "Heltec V3";
        case 50:  return "T-Deck";
        case 71:  return "T1000-E";
        case 102: return "T-Deck Pro";
        case 128: return "T1000-E Pro";
        case 255: return "Private HW";
        default:  return "Unknown";
    }
}

/* ---------- node table ---------- */

static lz_node_rt *find_node(uint32_t num)
{
    for(int i = 0; i < g_node_count; i++)
        if(g_nodes[i].num == num) return &g_nodes[i];
    return NULL;
}

lz_node_rt *lz_svc_node_by_num(uint32_t num) { return find_node(num); }

lz_node_rt *lz_svc_node_by_name(const char *name)
{
    for(int i = 0; i < g_node_count; i++)
        if(strcmp(g_nodes[i].name, name) == 0) return &g_nodes[i];
    return NULL;
}

/* compare shortcodes ignoring trailing spaces (Meshtastic pads short names) */
static bool sc_eq(const char *a, const char *b)
{
    int la = 0, lb = 0;
    while(a[la]) la++; while(la && a[la - 1] == ' ') la--;
    while(b[lb]) lb++; while(lb && b[lb - 1] == ' ') lb--;
    return la == lb && strncmp(a, b, la) == 0;
}
lz_node_rt *lz_svc_node_by_shortcode(const char *sc)
{
    if(!sc || !sc[0]) return NULL;
    for(int i = 0; i < g_node_count; i++)
        if(g_nodes[i].num != g_id.num && sc_eq(g_nodes[i].shortcode, sc))
            return &g_nodes[i];
    return NULL;
}

/* Anybody can make up devices, hundreds in a few minutes. So a full table gives up those it
 * has only just met before those it knows: heard again after a while, or from before the
 * start. The new ones share LZ_NODES_NEW places then, and a flood only pushes out itself. */
#define LZ_NODES_NEW     50
#define LZ_NODE_KNOWN_MS 600000u

static void node_met(lz_node_rt *n)
{
    if(n->new_ms && lz_tick_ms() - n->new_ms >= LZ_NODE_KNOWN_MS) n->new_ms = 0;
}

/* who makes room in a full table: never a contact, and somebody we have a chat with only
 * if there is nobody else */
static lz_node_rt *node_to_drop(void)
{
    enum { NEW, KNOWN, CHAT, KINDS };
    lz_node_rt *old[KINDS] = { NULL };
    int fresh = 0;
    for(int i = 0; i < g_node_count; i++) {
        lz_node_rt *n = &g_nodes[i];
        if(n->contact || n->num == g_id.num) continue;
        int k = find_thread(n->num) ? CHAT : n->new_ms ? NEW : KNOWN;
        fresh += k == NEW;
        if(!old[k] || n->last_heard <= old[k]->last_heard) old[k] = n;
    }
    if(fresh >= LZ_NODES_NEW || !old[KNOWN]) return old[NEW] ? old[NEW] : old[CHAT];
    return old[KNOWN];
}

static lz_node_rt *ensure_node(uint32_t num, const char *id, lz_net_t net)
{
    lz_node_rt *n = find_node(num);
    /* On Meshtastic anybody can use any number, also that of somebody on MeshCore */
    if(n && n->net != net) return NULL;
    if(n) { node_met(n); return n; }
    if(g_node_count < LZ_MAX_NODES) n = &g_nodes[g_node_count++];
    else if(!(n = node_to_drop())) return NULL;       /* every slot is a saved contact */
    memset(n, 0, sizeof *n);
    n->new_ms = (lz_tick_ms() - 1) | 1u;              /* never in the future */
    nodes_mark_dirty(LZ_NODES_SOON_MS);
    n->num = num;
    n->net = net;
    n->snr = NAN;
    n->batt = -1;
    snprintf(n->id, sizeof n->id, "%s", id && id[0] ? id : "");
    if(!n->id[0]) snprintf(n->id, sizeof n->id, "!%08x", (unsigned)num);
    snprintf(n->name, sizeof n->name, "%.4s", n->id + 1);
    snprintf(n->shortcode, sizeof n->shortcode, "%.3s", n->id + 1);
    snprintf(n->role, sizeof n->role, "Client");
    snprintf(n->dist, sizeof n->dist, "-");
    return n;
}

int lz_svc_nodes(const lz_node_rt **out) { *out = g_nodes; return g_node_count; }

int lz_svc_node_count(lz_net_t net)
{
    int c = 0;
    for(int i = 0; i < g_node_count; i++)
        if(g_nodes[i].net == net && g_nodes[i].num != g_id.num) c++;
    return c;
}

int lz_svc_mt_online(void)
{
    uint32_t now = now_epoch();
    int c = 1;
    for(int i = 0; i < g_node_count; i++)
        if(g_nodes[i].net == LZ_NET_MT && g_nodes[i].num != g_id.num && now - g_nodes[i].last_heard < 7200) c++;
    return c;
}

void lz_svc_pos_moved(void) { mark_dirty_node(); }

void lz_svc_add_contact(lz_node_rt *n)
{
    if(!n || n->contact) return;
    n->contact = true;
    nodes_mark_dirty(0);
    mark_dirty_now();
}

void lz_svc_remove_contact(lz_node_rt *n)
{
    if(!n || !n->contact) return;
    n->contact = false;
    nodes_mark_dirty(0);
    mark_dirty_now();
}

void lz_svc_set_node_num(uint32_t num)
{
    g_id.num = num;
    snprintf(g_id.id, sizeof g_id.id, "!%08x", (unsigned)num);
}

/* ---- time ---- */
/* the shown clock jumped: what came in since the start jumps along, so that its
 * age stays right and it sorts correctly among the old and the coming chats */
static void time_changed(uint32_t was)
{
    uint32_t by = now_epoch() - was;
    if(by + 2 > 4) {
        for(int i = 0; i < g_thread_count; i++)
            if(g_threads[i].last_ts > g_newest && g_threads[i].last_ts <= was) {
                g_threads[i].last_ts += by;
                threads_changed();
            }
        for(int i = 0; i < g_node_count; i++)
            if(g_nodes[i].last_heard > g_newest && g_nodes[i].last_heard <= was) {
                g_nodes[i].last_heard += by;
                nodes_mark_dirty(LZ_NODES_LATER_MS);
            }
        reorder_threads();
    }
    ui_request(LZ_UI_GAP_MSG_MS, false);          /* every time on the screen */
}

void lz_svc_set_time_from(uint32_t epoch, lz_time_src_t src)
{
    uint32_t was = now_epoch();
    lz_tk_set(epoch, src);
    time_changed(was);
}
void lz_svc_set_time(uint32_t epoch) { lz_svc_set_time_from(epoch, LZ_TIME_WIFI); }

void lz_core_on_mesh_time(lz_net_t net, const uint8_t *id, uint32_t epoch)
{
    uint32_t was = now_epoch();
    if(!lz_tk_vote(net, id, epoch)) return;
    time_changed(was);
    lz_dbg_log(LZ_DBG_SYS, NULL, "time from the mesh: %lu", (unsigned long)now_epoch());
}

lz_time_src_t lz_svc_time_source(void) { return lz_tk_source(); }
const char *lz_svc_time_source_name(void)
{
    static const char *const NAME[] = { "Not set", "Mesh", "Wi-Fi", "Phone", "By hand" };
    return NAME[lz_tk_source()];
}
bool lz_svc_time_synced(void) { return lz_tk_trusted(); }
bool lz_svc_time_kept(void) { return lz_tk_kept(); }
bool lz_svc_time_wants_ntp(void) { return !lz_tk_trusted() || (lz_tk_kept() && lz_tk_source() != LZ_TIME_MANUAL); }
#ifdef LZ_TARGET_SIM
void lz_svc_forget_time(void) { lz_tk_test_restart(lz_tk_now() - 86400); lz_tk_start(g_newest); }   /* as after a start without a time source */
#endif
uint32_t lz_svc_epoch(void) { return lz_tk_epoch(); }

void lz_svc_set_tz(int offset_min)               /* fixed offset, no DST */
{
    g_tz_std_min = offset_min; g_dst_rule = LZ_DST_NONE;
}
void lz_svc_set_tz_zone(int std_min, int dst_rule, const char *std_ab, const char *dst_ab)
{
    g_tz_std_min = std_min;
    g_dst_rule = dst_rule;
    snprintf(g_tz_std_ab, sizeof g_tz_std_ab, "%s", std_ab ? std_ab : "UTC");
    snprintf(g_tz_dst_ab, sizeof g_tz_dst_ab, "%s", dst_ab ? dst_ab : g_tz_std_ab);
}
int  lz_svc_tz(void) { return eff_tz_min(); }
bool lz_svc_dst_active(void) { return dst_at(now_epoch()); }
const char *lz_svc_tz_abbrev(void) { return dst_at(now_epoch()) ? g_tz_dst_ab : g_tz_std_ab; }

/* manual set: the user enters LOCAL wall-clock; store as UTC */
void lz_svc_set_clock(int y, int mo, int d, int h, int mi)
{
    uint32_t local = (uint32_t)(days_from_civil(y, mo, d) * 86400L + h * 3600 + mi * 60);
    uint32_t utc = local - g_tz_std_min * 60;
    if(dst_at(utc)) utc -= 3600;                 /* entered wall time was daylight */
    lz_svc_set_time_from(utc, LZ_TIME_MANUAL);
}
void lz_svc_get_clock(int *y, int *mo, int *d, int *h, int *mi)
{
    time_t t = (time_t)now_local();
    struct tm tmv; lz_gmtime(&t, &tmv);
    *y = tmv.tm_year + 1900; *mo = tmv.tm_mon + 1; *d = tmv.tm_mday;
    *h = tmv.tm_hour; *mi = tmv.tm_min;
}
const char *lz_fmt_now(char *buf, size_t n)
{
    if(!lz_tk_source()) { snprintf(buf, n, "--:--"); return buf; }
    return fmt_hm_local(now_local() % 86400, buf, n);
}
const char *lz_fmt_date(char *buf, size_t n)
{
    if(!lz_tk_source()) { snprintf(buf, n, "Time not set"); return buf; }
    time_t t = (time_t)now_local();
    struct tm tmv;
    lz_gmtime(&t, &tmv);
    strftime(buf, n, "%A, %b %e", &tmv);
    return buf;
}

/* ---- live system info ---- */
static void (*g_sysinfo_cb)(lz_sysinfo_t *);
void lz_set_sysinfo_cb(void (*cb)(lz_sysinfo_t *)) { g_sysinfo_cb = cb; }
void lz_svc_sysinfo(lz_sysinfo_t *out)
{
    memset(out, 0, sizeof *out);
    if(g_sysinfo_cb) { g_sysinfo_cb(out); return; }
    /* sim / no platform provider: demo values */
    out->battery_pct = 87; out->battery_v = 3.94f; out->charging = false; out->usb = true;
    out->cpu_mhz = 240; out->ram_used_kb = 84; out->ram_total_kb = 512;
    out->flash_used_kb = 6 * 1024 + 200; out->flash_total_kb = 16 * 1024;
    out->temp_c = 24; out->uptime_s = lz_tick_ms() / 1000;
}

void lz_svc_set_identity(const char *long_name, const char *short_name)
{
    /* our own names again, only to save them: a copy onto itself can come out empty */
    if(long_name && long_name[0] && long_name != g_id.long_name)
        snprintf(g_id.long_name, sizeof g_id.long_name, "%s", long_name);
    if(short_name && short_name[0] && short_name != g_id.short_name)
        snprintf(g_id.short_name, sizeof g_id.short_name, "%s", short_name);
    g_have_identity = g_id_new = true;
    lz_store_save_identity(g_id.long_name, g_id.short_name);

    /* reflect the name onto our own node-table entry */
    lz_node_rt *me = find_node(g_id.num);
    if(me) {
        snprintf(me->name, sizeof me->name, "%s", g_id.long_name);
        snprintf(me->shortcode, sizeof me->shortcode, "%s", g_id.short_name);
        nodes_save_now();
    }
    mark_dirty_now();
}

/* ---------- threads ---------- */

/* rebuild the newest-first display index over the stable thread array */
static bool thread_before(const lz_thread_rt *a, const lz_thread_rt *b)
{
    return a->left != b->left ? !a->left : a->last_ts > b->last_ts;
}

static void reorder_threads(void)
{
    for(int i = 0; i < g_thread_count; i++) g_order[i] = i;
    for(int i = 1; i < g_thread_count; i++) {
        int key = g_order[i], j = i - 1;
        while(j >= 0 && thread_before(&g_threads[key], &g_threads[g_order[j]])) {
            g_order[j + 1] = g_order[j];
            j--;
        }
        g_order[j + 1] = key;
    }
}

int lz_svc_thread_count_all(void) { return g_thread_count - g_left_n; }

/* most-recent thread with unread messages — drives the lock-screen notification */
lz_thread_rt *lz_svc_top_unread(void)
{
    lz_thread_rt *best = NULL;
    for(int i = 0; i < g_thread_count; i++)
        if(g_threads[i].unread > 0 && !g_threads[i].muted &&
           (!best || g_threads[i].last_ts > best->last_ts))
            best = &g_threads[i];
    return best;
}

/* how many conversations currently have unread messages (muted excluded) —
 * the lock screen shows the newest in full and "+N more" for the rest */
int lz_svc_unread_count(void)
{
    int n = 0;
    for(int i = 0; i < g_thread_count; i++)
        if(g_threads[i].unread > 0 && !g_threads[i].muted) n++;
    return n;
}

/* total unread messages across all conversations (muted excluded) — drives the
 * iPhone-style counter badge on the Messages home icon */
int lz_svc_unread_total(void)
{
    int n = 0;
    for(int i = 0; i < g_thread_count; i++)
        if(!g_threads[i].muted) n += g_threads[i].unread;
    return n;
}

/* silence/unsilence a conversation (RAM-only): a muted chat raises no
 * notification and is excluded from the unread badge */
void lz_svc_toggle_mute(lz_thread_rt *t)
{
    if(t) t->muted = !t->muted;
}

lz_thread_rt *lz_svc_thread_at(int display_idx)
{
    if(display_idx < 0 || display_idx >= g_thread_count - g_left_n) return NULL;
    return &g_threads[g_order[display_idx]];
}

static lz_thread_rt *find_thread(uint32_t num)
{
    for(int i = 0; i < g_thread_count; i++)
        if(g_threads[i].node_num == num && !g_threads[i].chan) return &g_threads[i];
    return NULL;
}

static lz_thread_rt *find_thread_by_addr(const char *addr)
{
    for(int i = 0; i < g_thread_count; i++)
        if(strcmp(g_threads[i].addr, addr) == 0) return &g_threads[i];
    return NULL;
}

static void touch_thread_meta(lz_thread_rt *t, const char *text, uint32_t ts, bool inc_unread)
{
    snprintf(t->last_text, sizeof t->last_text, "%.71s", text);
    t->last_ts = ts;
    if(inc_unread) t->unread++;
}

static bool delivery_waits(const char *addr)
{
    for(int i = 0; i < LZ_DELIVERY_PEND; i++)
        if(g_delivery[i].used && strcmp(g_delivery[i].addr, addr) == 0) return true;
    return false;
}

/* The quietest chat of somebody who wrote and never got a word from us, and is no contact:
 * one that was read, if there is any. *n: how many there are */
static lz_thread_rt *thread_stranger(int *n)
{
    lz_thread_rt *old = NULL;
    *n = 0;
    for(int i = 0; i < g_thread_count; i++) {
        lz_thread_rt *t = &g_threads[i];
        if(!t->stranger || t == g_open || t->is_channel || t->muted || delivery_waits(t->addr)) continue;
        const lz_node_rt *who = find_node(t->node_num);
        if(who && who->contact) continue;
        ++*n;
        if(!old || (!t->unread && old->unread) || (!t->unread == !old->unread && t->last_ts < old->last_ts)) old = t;
    }
    return old;
}

/* Room for one more chat. A full list gives up the one that has been quiet the longest,
 * unless there is something in it to be seen, sent or answered. Its messages stay on the
 * card: it is back with them when the next one arrives, or when it is opened from the
 * contacts. With more than LZ_STRANGERS strangers in the list it is one of theirs, read or
 * not: anybody can make up people who write, and they must not take the place of others.
 * NULL: all are needed. */
#define LZ_STRANGERS 12
static lz_thread_rt *thread_new(void)
{
    lz_thread_rt *t = g_thread_count < LZ_MAX_THREADS ? &g_threads[g_thread_count++] : NULL;
    for(int i = 0; !t && i < g_thread_count; i++)      /* a channel that was left, unless its chat is still on the screen */
        if(g_threads[i].left && &g_threads[i] != g_open) { t = &g_threads[i]; g_left_n--; g_threads_saved_n = -1; mark_dirty_now(); }
    if(!t) {
        int strangers;
        lz_thread_rt *s = thread_stranger(&strangers);
        if(strangers > LZ_STRANGERS) t = s;
        for(int i = 0; i < g_thread_count && !(t && t == s); i++) {
            lz_thread_rt *o = &g_threads[i];
            if(o != g_open && !o->unread && !o->is_channel && !o->muted && !delivery_waits(o->addr) && (!t || o->last_ts < t->last_ts)) t = o;
        }
        if(!t) t = s;
        if(!t) {
            lz_dbg_log(LZ_DBG_ERR, NULL, "store: chats are full and none can go: no room for a new one");
            return NULL;
        }
        lz_dbg_log(LZ_DBG_SYS, NULL, "store: chats are full, %s left the list. Its messages stay on the card", t->addr);
        g_threads_saved_n = -1;          /* the new one is saved at once, as always */
        mark_dirty_now();                /* the screen may point to the old one */
    }
    memset(t, 0, sizeof *t);
    return t;
}

static lz_thread_rt *ensure_thread(lz_node_rt *n)
{
    lz_thread_rt *t = find_thread(n->num);
    if(t) return t;
    if(!(t = thread_new())) return NULL;
    t->node_num = n->num;
    t->net = n->net;
    snprintf(t->addr, sizeof t->addr, "%s", n->id);
    snprintf(t->name, sizeof t->name, "%s", n->name);
    t->messageable = lz_node_messageable(n);
    t->is_channel = false;
    snprintf(t->path, sizeof t->path, "direct");
    return t;
}

/* the chat for a message that came in */
static lz_thread_rt *thread_from(lz_node_rt *n)
{
    bool there = find_thread(n->num) != NULL;
    lz_thread_rt *t = ensure_thread(n);
    if(t && !there) t->stranger = true;
    return t;
}

lz_thread_rt *lz_svc_thread_for_node(lz_node_rt *n)
{
    lz_thread_rt *t = ensure_thread(n);
    if(t && g_thread_count != g_threads_saved_n) { reorder_threads(); threads_save_now(); }
    return t;
}

/* The public broadcast channel, called like the preset in use (LongFast) — where you reach everyone nearby.
 * It's a real channel (created on every device, not demo data): sending here
 * broadcasts (to = LZ_BROADCAST) and inbound broadcasts land here. */
lz_thread_rt *lz_svc_channel_thread(void)
{
    /* keyed by addr (not node_num), which stays "longfast" with every preset: both it and MeshCore Public use
     * node_num==LZ_BROADCAST, so find_thread(LZ_BROADCAST) would conflate them. */
    lz_thread_rt *t = find_thread_by_addr("longfast");
    if(t) {                              /* re-assert channel props (survives reload) */
        t->is_channel = true;
        t->messageable = true;
        t->net = LZ_NET_MT;
        snprintf(t->name, sizeof t->name, "%s", mt_radio_name());
        return t;
    }
    if(g_thread_count >= LZ_MAX_THREADS) return NULL;
    t = &g_threads[g_thread_count++];
    memset(t, 0, sizeof *t);
    t->node_num = LZ_BROADCAST;
    t->net = LZ_NET_MT;
    snprintf(t->addr, sizeof t->addr, "longfast");
    snprintf(t->name, sizeof t->name, "%s", mt_radio_name());
    snprintf(t->path, sizeof t->path, "Primary");
    t->messageable = true;
    t->is_channel = true;
    return t;
}

/* The MeshCore "Public" group channel — the amber-side counterpart to LongFast.
 * Distinct addr so it coexists with the Meshtastic channel in the inbox. */
lz_thread_rt *lz_svc_mc_channel_thread(void)
{
    lz_thread_rt *t = find_thread_by_addr("mcpublic");
    if(t) {
        t->is_channel = true;
        t->messageable = true;
        t->net = LZ_NET_MC;
        if(!t->name[0]) snprintf(t->name, sizeof t->name, "Public");
        return t;
    }
    if(g_thread_count >= LZ_MAX_THREADS) return NULL;
    t = &g_threads[g_thread_count++];
    memset(t, 0, sizeof *t);
    t->node_num = LZ_BROADCAST;
    t->net = LZ_NET_MC;
    snprintf(t->addr, sizeof t->addr, "mcpublic");
    snprintf(t->name, sizeof t->name, "Public");
    snprintf(t->path, sizeof t->path, "MeshCore");
    t->messageable = true;
    t->is_channel = true;
    return t;
}

/* ---- chats of private channels ---- */

lz_thread_rt *lz_svc_chan_thread(uint32_t id)
{
    for(int i = 0; id && i < g_thread_count; i++)
        if(g_threads[i].chan == id && !g_threads[i].left) return &g_threads[i];
    return NULL;
}

static lz_thread_rt *chan_ensure(uint32_t id)
{
    const mt_channel_t *c = lz_chan_by_id(id);
    char addr[16];
    snprintf(addr, sizeof addr, "ch%08x", (unsigned)id);
    lz_thread_rt *t = find_thread_by_addr(addr);
    if(t && !t->left && t->chan == id) return t;
    if(t && t->left && c) {              /* joined again: the messages are still there */
        t->left = false;
        g_left_n--;
        g_threads_saved_n = -1;
        return t;
    }
    if(t || !c || !(t = thread_new())) return NULL;
    t->chan = id;
    t->net = LZ_NET_MT;
    snprintf(t->addr, sizeof t->addr, "%s", addr);
    snprintf(t->name, sizeof t->name, "%s", lz_chan_name(c));
    snprintf(t->path, sizeof t->path, "Private");
    t->messageable = true;
    t->is_channel = true;
    lz_msg_rt *m = (lz_msg_rt *)calloc(1, sizeof *m);         /* joined again: its last message */
    if(m && lz_store_load_tail(t->addr, m, 1) == 1) touch_thread_meta(t, m->text, m->ts, false);
    free(m);
    return t;
}

void lz_svc_chan_changed(void)
{
    lz_pos_chan_changed();
    for(int i = 0; lz_chan_at(i); i++) chan_ensure(lz_chan_at(i)->id);
    reorder_threads();
    if(g_thread_count != g_threads_saved_n) threads_save_now();
    mark_dirty_now();
}

int lz_svc_chan_left(uint32_t id, bool left)
{
    for(int i = 0; i < g_thread_count; i++) {
        lz_thread_rt *t = &g_threads[i];
        if(t->chan != id || t->left == left) continue;
        int unread = t->unread;
        t->left = left;
        g_left_n += left ? 1 : -1;
        if(left) t->unread = 0;
        bool ok = chats_save();
        if(!ok && left) { t->left = false; g_left_n--; t->unread = unread; }
        reorder_threads();
        mark_dirty_now();
        return ok ? 1 : -1;
    }
    return 0;
}

/* The saved ones, at the start or once the file can be read again. One without a key in the
 * table stays in the list: it can be read, and what is sent there fails. */
static void chats_load(void)
{
    enum { MAX = 2 * MT_CHANNELS };
    lz_thread_rt *f = (lz_thread_rt *)lz_cold_calloc(MAX, sizeof *f);
    if(!f) return;
    int n = lz_store_load_chats(f, MAX);
    bool all = !(lz_store_held() & LZ_FILE_CHATS);
    for(int i = 0; i < n; i++) {
        char addr[16];
        snprintf(addr, sizeof addr, "ch%08x", (unsigned)f[i].chan);
        lz_thread_rt *t = find_thread_by_addr(addr);
        if(t) {
            if(f[i].last_ts > t->last_ts) touch_thread_meta(t, f[i].last_text, f[i].last_ts, false);
            if(t != g_open && f[i].unread > t->unread) t->unread = f[i].unread;
        } else if((t = thread_new()) != NULL) {
            *t = f[i];
            snprintf(t->addr, sizeof t->addr, "%s", addr);
            t->messageable = true;
        }
    }
    free(f);
    if(all) g_chats_sum = chats_sum();
}

static void track_loaded_delivery(lz_thread_rt *t);

void lz_svc_open_thread(lz_thread_rt *t)
{
    if(!t) return;
    g_open = t;
    bool was_unread = t->unread != 0;
    t->unread = 0;
    g_tail_count = lz_store_load_tail(t->addr, g_tail, LZ_TAIL_MAX);
    track_loaded_delivery(t);
    if(!t->last_ts && g_tail_count) {    /* it had left a full list: its last line again, or a restart would count all as unread */
        touch_thread_meta(t, g_tail[g_tail_count - 1].text, g_tail[g_tail_count - 1].ts, false);
        reorder_threads();
        was_unread = true;
    }
    if(was_unread || g_thread_count != g_threads_saved_n) threads_changed();
    /* opening a Meshtastic DM without the peer's key -> request its NodeInfo so
     * we can PKI-encrypt (the reply carries the key, usually within a second) */
    if(!t->is_channel && t->node_num != LZ_BROADCAST && t->net == LZ_NET_MT) {
        uint8_t k[32];
        if(!lz_svc_node_pubkey(t->node_num, k)) lz_backend_request_nodeinfo(t->node_num);
    }
    if(!t->is_channel && t->net == LZ_NET_MC && lz_backend_mc_open) lz_backend_mc_open(t->name);
}

int lz_svc_tail(const lz_msg_rt **out) { *out = g_tail; return g_tail_count; }

static unsigned g_tail_gone;
unsigned lz_svc_tail_gone(void) { return g_tail_gone; }

static void tail_push(bool self, const char *text, uint32_t ts, uint8_t status,
                      uint32_t pkt_id, uint8_t retries, uint8_t fail_reason)
{
    lz_msg_rt *m;
    if(g_tail_count < LZ_TAIL_MAX) m = &g_tail[g_tail_count++];
    else { memmove(&g_tail[0], &g_tail[1], sizeof(lz_msg_rt) * (LZ_TAIL_MAX - 1));
           g_tail_gone++;
           m = &g_tail[LZ_TAIL_MAX - 1]; }
    memset(m, 0, sizeof *m);
    m->self = self; m->ts = ts;
    m->status = status; m->pkt_id = pkt_id; m->retries = retries;
    m->fail_reason = status == LZ_MSG_FAILED ? fail_reason : LZ_FAIL_NONE;
    m->sent_ms = status == LZ_MSG_SENDING ? lz_tick_ms() : 0;
    snprintf(m->text, sizeof m->text, "%s", text);
}

static bool tail_mark_delivery(uint32_t old_pkt_id, uint32_t new_pkt_id,
                               uint8_t status, uint8_t retries,
                               uint8_t fail_reason)
{
    for(int i = 0; i < g_tail_count; i++) {
        if(g_tail[i].self && g_tail[i].pkt_id == old_pkt_id) {
            uint8_t next_retries = retries;
            if(status != LZ_MSG_SENDING && next_retries == 0 && g_tail[i].retries)
                next_retries = g_tail[i].retries;
            g_tail[i].status = status;
            g_tail[i].pkt_id = new_pkt_id;
            g_tail[i].retries = next_retries;
            g_tail[i].fail_reason = status == LZ_MSG_FAILED ? fail_reason : LZ_FAIL_NONE;
            g_tail[i].sent_ms = status == LZ_MSG_SENDING ? lz_tick_ms() : 0;
            return true;   /* one in-flight message per pkt_id; stop at the first */
        }
    }
    return false;
}

static uint8_t tail_delivery_retries(uint32_t pkt_id)
{
    for(int i = 0; i < g_tail_count; i++)
        if(g_tail[i].self && g_tail[i].pkt_id == pkt_id) return g_tail[i].retries;
    return 0;
}

static bool tail_find_delivery(uint32_t pkt_id, lz_msg_rt *out)
{
    if(!out) return false;
    for(int i = 0; i < g_tail_count; i++) {
        if(g_tail[i].self && g_tail[i].pkt_id == pkt_id) {
            *out = g_tail[i];
            return true;
        }
    }
    return false;
}

static bool load_queued_delivery(const char *addr, uint32_t pkt_id, lz_msg_rt *out)
{
    if(g_open && strcmp(g_open->addr, addr) == 0 &&
       tail_find_delivery(pkt_id, out))
        return true;
    return lz_store_find_delivery(addr, pkt_id, out);
}

/* A saved DM that was still waiting for its answer: go on with it, unless it is too
 * old or nobody knows how old (no clock yet, as after switching it on). To send it now
 * would surprise both sides, so it has failed and the user can send it again. false =
 * failed; a late answer still counts. */
static bool delivery_resume(const char *addr, const lz_msg_rt *m)
{
    if(delivery_find(m->pkt_id) >= 0) return true;
    int32_t age = (int32_t)(now_epoch() - m->ts);            /* s; a little negative: the clock was corrected */
    const lz_thread_rt *t = find_thread_by_addr(addr);
    bool moved = g_moved_at && m->ts <= g_moved_at && t && t->net == LZ_NET_MT;
    if(!moved && lz_svc_time_synced() && age > -60 && age <= LZ_DELIVERY_RESUME_S) {
        delivery_track(addr, m->pkt_id, m->retries, true);
        return true;
    }
    for(int i = 0; i < LZ_DELIVERY_PEND; i++)
        if(!g_delivery[i].used) {
            delivery_track(addr, m->pkt_id, m->retries, true);
            g_delivery[i].over = true;
            break;
        }
    lz_store_update_delivery(addr, m->pkt_id, m->pkt_id, LZ_MSG_FAILED, m->retries, LZ_FAIL_ACK_TIMEOUT);
    if(g_open && strcmp(g_open->addr, addr) == 0)
        tail_mark_delivery(m->pkt_id, m->pkt_id, LZ_MSG_FAILED, m->retries, LZ_FAIL_ACK_TIMEOUT);
    lz_dbg_log(LZ_DBG_RADIO, NULL, "dm 0x%08x: old, not sent again", (unsigned)m->pkt_id);
    return false;
}

static void track_loaded_delivery(lz_thread_rt *t)
{
    if(!t) return;
    for(int i = 0; i < g_tail_count; i++)
        if(g_tail[i].self && g_tail[i].pkt_id && g_tail[i].status == LZ_MSG_SENDING) {
            g_tail[i].sent_ms = lz_tick_ms();     /* lz_store_load_tail() zeroes it */
            delivery_resume(t->addr, &g_tail[i]);
        }
}

/* one saved DM chat per call; false = all done */
bool lz_svc_init_history_step(void)
{
    static lz_msg_rt *ring;
    if(!ring && !(ring = (lz_msg_rt *)lz_cold_calloc(LZ_TAIL_MAX, sizeof *ring))) return false;
    while(g_history_i < g_thread_count && g_threads[g_history_i].is_channel) g_history_i++;
    if(g_history_i >= g_thread_count) return false;
    int t = g_history_i++;
    bool moved = false;
    int n = lz_store_load_tail(g_threads[t].addr, ring, LZ_TAIL_MAX), n_new = n;
    /* messages saved just before a power cut may be missing from the index */
    uint32_t seen = g_threads[t].last_ts;
    if(n && ring[n - 1].ts > lz_tk_saved_max()) n_new = 0;   /* stamped by a clock that was later corrected */
    for(int i = n_new; i > 0 && ring[i - 1].ts > seen; i--) {
        if(i == n) touch_thread_meta(&g_threads[t], ring[n - 1].text, ring[n - 1].ts, false);
        if(!ring[i - 1].self && g_open != &g_threads[t]) g_threads[t].unread++;   /* open = being read */
        g_threads_dirty = true;
        moved = true;
    }
    bool wrote = !n;
    for(int i = 0; i < n; i++) wrote |= ring[i].self;
    g_threads[t].stranger = !wrote;
    for(int i = 0; i < n; i++)
        if(ring[i].self && ring[i].pkt_id && ring[i].status == LZ_MSG_SENDING) delivery_resume(g_threads[t].addr, &ring[i]);
    if(moved) { reorder_threads(); mark_dirty(); }
    return true;
}

/* A message sent while the device is still booting: sending needs the radio, so
 * finish the steps up to that first. */
static void init_finish(void)
{
    if(g_radio_up) return;
    while(lz_svc_init_history_step()) {}
    lz_svc_init_radio();
}

static bool send_text_packet(lz_thread_rt *t, const char *text, uint32_t pid)
{
    if(!t || !text) return false;
    lz_mt_packet_t p;
    memset(&p, 0, sizeof p);
    /* Which channel? Only LongFast itself may go out on the public one. A private channel that
     * is gone, or whose key could not be read, or a chat we do not know: not sent. */
    if(t->chan) {
        if(t->left || !lz_chan_by_id(t->chan)) return false;
        p.chan = t->chan;
        p.to = LZ_BROADCAST;
    } else if(t->is_channel || t->node_num == LZ_BROADCAST) {
        if(strcmp(t->addr, "longfast") != 0) return false;
        p.to = LZ_BROADCAST;
    } else p.to = t->node_num;
    p.from = g_id.num;
    p.id = pid;
    p.hop_limit = 3;
    p.hop_start = 3;
    p.want_ack = !t->is_channel;          /* broadcasts are not ACKed */
    p.portnum = 1;             /* TEXT_MESSAGE_APP */
    size_t len = strlen(text);
    if(len > sizeof p.payload) len = sizeof p.payload;
    memcpy(p.payload, text, len);
    p.plen = (uint8_t)len;
    return lz_backend_send(&p);
}

bool lz_svc_send_text(lz_thread_rt *t, const char *text)
{
    if(!t || !text[0] || !t->messageable) return false;
    init_finish();
    if(t->net == LZ_NET_MC) {       /* MeshCore: backend sends + echoes into the thread */
        if(lz_dbg_on(LZ_DBG_RADIO))
            lz_dbg_log(LZ_DBG_RADIO, NULL, "send mc %s len %d",
                       t->is_channel ? "channel" : "dm", (int)strlen(text));
        if(t->is_channel) return lz_backend_mc_send_public && lz_backend_mc_send_public(text);
        return lz_backend_mc_dm && lz_backend_mc_dm(t->name, text);
    }
    uint32_t ts = now_epoch();
    uint32_t pid = lz_svc_packet_id();
    if(lz_dbg_on(LZ_DBG_RADIO))
        lz_dbg_log(LZ_DBG_RADIO, NULL, "send mt %s id 0x%08x len %d",
                   t->is_channel ? "channel" : "dm", (unsigned)pid, (int)strlen(text));
    bool track = !t->is_channel;          /* DMs get delivery status; channels don't */

    if(!track) {
        bool sent = send_text_packet(t, text, pid);
        heard_track(t->addr, sent ? pid : 0);
        uint8_t status = sent ? LZ_MSG_NONE : LZ_MSG_FAILED;
        uint8_t fail = sent ? LZ_FAIL_NONE : LZ_FAIL_RADIO_SEND;
        lz_msg_rt m = { .self = true, .ts = ts, .status = status,
                        .pkt_id = pid, .sent_ms = 0,
                        .fail_reason = fail };
        snprintf(m.text, sizeof m.text, "%s", text);
        lz_store_append(t->addr, &m);
        if(g_open == t) tail_push(true, text, ts, status, pid,
                                  0, fail);
        touch_thread_meta(t, text, ts, false);
        reorder_threads();
        threads_changed();
        mark_dirty_now();
        return true;
    }

    t->stranger = false;
    uint8_t status = track ? LZ_MSG_SENDING : LZ_MSG_NONE;
    lz_msg_rt m = { .self = true, .ts = ts, .status = status,
                    .pkt_id = track ? pid : 0, .sent_ms = lz_tick_ms() };
    snprintf(m.text, sizeof m.text, "%s", text);
    lz_store_append(t->addr, &m);
    if(g_open == t) tail_push(true, text, ts, status, track ? pid : 0,
                              0, LZ_FAIL_NONE);
    touch_thread_meta(t, text, ts, false);

    if(track) delivery_track(t->addr, pid, 0, false);
    bool sent = send_text_packet(t, text, pid);
    if(sent) heard_track(t->addr, pid);
    if(track) {
        if(!sent) {
            delivery_forget(pid);
            lz_store_update_delivery(t->addr, pid, pid, LZ_MSG_FAILED,
                                     0, LZ_FAIL_RADIO_SEND);
            if(g_open == t) tail_mark_delivery(pid, pid, LZ_MSG_FAILED,
                                               0, LZ_FAIL_RADIO_SEND);
        }
    }

    reorder_threads();
    threads_changed();
    mark_dirty_now();
    return true;
}

/* The user sends a failed message again (long-press). This one gets a new id: relays
 * farther away pass a known id on only once. */
bool lz_svc_resend(int tail_idx)
{
    if(!g_open || tail_idx < 0 || tail_idx >= g_tail_count) return false;
    lz_msg_rt *m = &g_tail[tail_idx];
    if(!m->self || m->status != LZ_MSG_FAILED) return false;
    init_finish();
    uint32_t old_pid = m->pkt_id, pid = lz_svc_packet_id();
    uint8_t st = g_open->is_channel ? LZ_MSG_NONE : LZ_MSG_SENDING;      /* nobody answers a channel message */
    m->pkt_id = pid; m->sent_ms = lz_tick_ms(); m->status = st;
    m->retries = 0; m->fail_reason = LZ_FAIL_NONE;

    if(old_pid) {
        lz_store_update_delivery(g_open->addr, old_pid, pid,
                                 st, 0, LZ_FAIL_NONE);
        delivery_forget(old_pid);
    }
    if(!g_open->is_channel) {
        delivery_track(g_open->addr, pid, 0, false);
        g_delivery[delivery_find(pid)].prev_id = old_pid;     /* its answer may still come */
    }
    if(send_text_packet(g_open, m->text, pid)) heard_track(g_open->addr, pid);
    else {
        if(g_open->is_channel) heard_track(g_open->addr, 0);
        delivery_forget(pid);
        m->status = LZ_MSG_FAILED;
        m->sent_ms = 0;
        m->fail_reason = LZ_FAIL_RADIO_SEND;
        lz_store_update_delivery(g_open->addr, pid, pid, LZ_MSG_FAILED, 0, LZ_FAIL_RADIO_SEND);
    }
    mark_dirty_now();
    return true;
}

int lz_svc_delivery_diag(char *buf, int n)
{
    if(!buf || n <= 0) return 0;
    buf[0] = 0;
    int pos = 0;
    uint32_t now = lz_tick_ms();
    int pending = 0;

    for(int i = 0; i < LZ_DELIVERY_PEND; i++)
        if(g_delivery[i].used && !g_delivery[i].over) pending++;

    if(pending) {
        pos = buf_appendf(buf, n, pos, "delivery: %d pending sent DM%s\n",
                          pending, pending == 1 ? "" : "s");
        for(int i = 0; i < LZ_DELIVERY_PEND; i++) {
            if(!g_delivery[i].used || g_delivery[i].over) continue;
            lz_thread_rt *t = find_thread_by_addr(g_delivery[i].addr);
            uint32_t age_s = (now - g_delivery[i].since) / 1000;
            pos = buf_appendf(buf, n, pos,
                              "  %08lx  %s  %s  %s %lus ago, repeat %u/%u\n",
                              (unsigned long)g_delivery[i].pkt_id,
                              t ? t->name : g_delivery[i].addr,
                              delivery_status_label(LZ_MSG_SENDING),
                              g_delivery[i].aired ? "sent" : "queued", (unsigned long)age_s,
                              (unsigned)g_delivery[i].retries,
                              (unsigned)LZ_MSG_RETRY_MAX);
        }
    } else {
        pos = buf_appendf(buf, n, pos, "delivery: no pending sent DMs\n");
    }

    if(g_open) {
        int failed = 0;
        for(int i = 0; i < g_tail_count; i++) {
            if(!g_tail[i].self || g_tail[i].status != LZ_MSG_FAILED) continue;
            if(!failed++)
                pos = buf_appendf(buf, n, pos, "open thread failures:\n");
            const char *reason = lz_svc_delivery_fail_label(g_tail[i].fail_reason);
            pos = buf_appendf(buf, n, pos,
                              "  %08lx  %s  repeat %u/%u\n",
                              (unsigned long)g_tail[i].pkt_id, reason,
                              (unsigned)g_tail[i].retries,
                              (unsigned)LZ_MSG_RETRY_MAX);
        }
    }
    return pos;
}

int lz_svc_mc_companion_hello(char *buf, int n)
{
    if(!buf || n <= 0) return 0;
    char addr[24];
    lz_backend_mc_addr(addr, sizeof addr);
    const char *build =
#if LZ_MESHCORE_ENABLED
        "enabled";
#else
        "gated";
#endif
    return snprintf(buf, (size_t)n,
                    "mccomp: hello v0 build=%s meshcore=%s addr=%s protocol=line\n",
                    build, build, addr);
}

int lz_svc_mc_companion_status(char *buf, int n)
{
    if(!buf || n <= 0) return 0;
    int mc_nodes = 0, mc_threads = 0, unread = 0;
    for(int i = 0; i < g_node_count; i++)
        if(g_nodes[i].net == LZ_NET_MC) mc_nodes++;
    for(int i = 0; i < g_thread_count; i++) {
        if(g_threads[i].net != LZ_NET_MC) continue;
        mc_threads++;
        unread += g_threads[i].unread;
    }
    char addr[24];
    lz_backend_mc_addr(addr, sizeof addr);
    return snprintf(buf, (size_t)n,
                    "mccomp: status v0 addr=%s nodes=%d threads=%d unread=%d public=%s dm=%s\n",
                    addr, mc_nodes, mc_threads, unread,
                    lz_backend_mc_send_public ? "sendable" : "unavailable",
                    lz_backend_mc_dm ? "sendable" : "unavailable");
}

static bool mc_companion_dm_target(const lz_node_rt *n)
{
    if(!n || n->net != LZ_NET_MC) return false;
    return strcmp(n->role, "Chat") == 0;
}

int lz_svc_mc_companion_nodes(char *buf, int n)
{
    int pos = 0, listed = 0;
    if(!buf || n <= 0) return 0;
    for(int i = 0; i < g_node_count; i++) {
        const lz_node_rt *nd = &g_nodes[i];
        if(nd->net != LZ_NET_MC) continue;
        char ago[12];
        lz_fmt_ago(nd->last_heard, ago, sizeof ago);
        pos = buf_appendf(buf, n, pos,
                          "mccomp-node: name=\"%s\" id=%s role=%s snr=%.1f last=%s dm=%s\n",
                          nd->name, nd->id, nd->role, (double)nd->snr, ago,
                          mc_companion_dm_target(nd) ? "yes" : "no");
        listed++;
    }
    if(!listed)
        pos = buf_appendf(buf, n, pos, "mccomp-node: none\n");
    return pos;
}

int lz_svc_mc_companion_threads(char *buf, int n)
{
    int pos = 0, listed = 0;
    if(!buf || n <= 0) return 0;
    for(int oi = 0; oi < g_thread_count; oi++) {
        int idx = (oi < LZ_MAX_THREADS) ? g_order[oi] : -1;
        if(idx < 0 || idx >= g_thread_count) continue;
        const lz_thread_rt *t = &g_threads[idx];
        if(t->net != LZ_NET_MC) continue;
        char ago[12];
        lz_fmt_ago(t->last_ts, ago, sizeof ago);
        pos = buf_appendf(buf, n, pos,
                          "mccomp-thread: name=\"%s\" addr=%s kind=%s unread=%d last=%s text=\"%s\"\n",
                          t->name, t->addr, t->is_channel ? "public" : "dm",
                          t->unread, ago, t->last_text);
        listed++;
    }
    if(!listed)
        pos = buf_appendf(buf, n, pos, "mccomp-thread: none\n");
    return pos;
}

bool lz_svc_mc_companion_send_public(const char *text)
{
    if(!text || !text[0]) return false;
    lz_thread_rt *t = lz_svc_mc_channel_thread();
    return t && lz_svc_send_text(t, text);
}

bool lz_svc_mc_companion_send_dm(const char *name, const char *text)
{
    if(!name || !name[0] || !text || !text[0]) return false;
    lz_node_rt *n = lz_svc_node_by_name(name);
    if(!mc_companion_dm_target(n)) return false;
    return lz_backend_mc_dm && lz_backend_mc_dm(name, text);
}

static const char *mc0_skip_ws(const char *p)
{
    while(p && (*p == ' ' || *p == '\t')) p++;
    return p;
}

static bool mc0_next_token(const char **p, char *out, int cap)
{
    const char *s = mc0_skip_ws(*p);
    int i = 0;
    if(!s || !*s || cap <= 0) return false;
    while(*s && *s != ' ' && *s != '\t' && *s != '\r' && *s != '\n') {
        if(i + 1 < cap) out[i++] = *s;
        s++;
    }
    out[i] = 0;
    *p = s;
    return i > 0;
}

static bool mc0_hexval(char c, int *v)
{
    if(c >= '0' && c <= '9') { *v = c - '0'; return true; }
    if(c >= 'a' && c <= 'f') { *v = c - 'a' + 10; return true; }
    if(c >= 'A' && c <= 'F') { *v = c - 'A' + 10; return true; }
    return false;
}

static void mc0_decode_value(const char *src, char *dst, int cap)
{
    int out = 0;
    if(cap <= 0) return;
    while(src && *src && out + 1 < cap) {
        if(*src == '%' && src[1] && src[2]) {
            int hi, lo;
            if(mc0_hexval(src[1], &hi) && mc0_hexval(src[2], &lo)) {
                dst[out++] = (char)((hi << 4) | lo);
                src += 3;
                continue;
            }
        }
        dst[out++] = *src++;
    }
    dst[out] = 0;
}

static int mc0_append_pct(char *buf, int n, int pos, const char *s)
{
    static const char hex[] = "0123456789ABCDEF";
    if(!s) s = "";
    while(*s) {
        unsigned char c = (unsigned char)*s++;
        bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                     (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                     c == '.' || c == '~' || c == '!';
        if(plain) {
            if(pos + 1 < n) buf[pos] = (char)c;
            pos++;
        } else {
            if(pos + 3 < n) {
                buf[pos] = '%';
                buf[pos + 1] = hex[(c >> 4) & 0x0F];
                buf[pos + 2] = hex[c & 0x0F];
            }
            pos += 3;
        }
    }
    if(n > 0) buf[pos < n ? pos : n - 1] = 0;
    return pos;
}

static bool mc0_event_type_match(const char *want, const char *token)
{
    size_t tl = strlen(token);
    const char *p = want ? want : "";
    while(*p) {
        while(*p == ',' || *p == ' ') p++;
        const char *s = p;
        while(*p && *p != ',') p++;
        if((size_t)(p - s) == tl && strncmp(s, token, tl) == 0) return true;
        if((size_t)(p - s) == 3 && strncmp(s, "all", 3) == 0) return true;
    }
    return false;
}

static bool mc0_event_enabled_for(const char *bucket)
{
    return g_mc_events_enabled && mc0_event_type_match(g_mc_event_types, bucket);
}

static void mc0_event_push(const char *line)
{
    if(!line || !line[0]) return;
    uint8_t slot;
    if(g_mc_event_count < MC0_EVENT_QUEUE) {
        slot = (uint8_t)((g_mc_event_head + g_mc_event_count) % MC0_EVENT_QUEUE);
        g_mc_event_count++;
    } else {
        slot = g_mc_event_head;
        g_mc_event_head = (uint8_t)((g_mc_event_head + 1) % MC0_EVENT_QUEUE);
    }
    snprintf(g_mc_events[slot], sizeof g_mc_events[slot], "%s", line);
}

static void mc0_note_node_change(const lz_node_rt *n)
{
    if(!n || n->net != LZ_NET_MC) return;
    uint32_t seq = ++g_mc_event_seq;
    g_mc_nodes_rev++;
    if(!mc0_event_enabled_for("nodes")) return;

    char line[MC0_EVENT_LINE];
    int pos = snprintf(line, sizeof line, "MC0 EVT %lu node_upsert addr=%s nodes_rev=%lu name=",
                       (unsigned long)seq, n->id, (unsigned long)g_mc_nodes_rev);
    pos = mc0_append_pct(line, sizeof line, pos, n->name);
    pos = buf_appendf(line, sizeof line, pos, " role=");
    pos = mc0_append_pct(line, sizeof line, pos, n->role);
    buf_appendf(line, sizeof line, pos, "\n");
    mc0_event_push(line);
}

static void mc0_note_message_change(const char *kind, const lz_thread_rt *t,
                                    const char *text, bool self)
{
    if(!t || t->net != LZ_NET_MC) return;
    uint32_t seq = ++g_mc_event_seq;
    g_mc_messages_rev++;
    if(!mc0_event_enabled_for(self ? "tx" : "messages")) return;

    char line[MC0_EVENT_LINE];
    int pos = snprintf(line, sizeof line, "MC0 EVT %lu %s messages_rev=%lu kind=%s addr=%s ",
                       (unsigned long)seq, kind ? kind : "snapshot_dirty",
                       (unsigned long)g_mc_messages_rev,
                       t->is_channel ? "public" : "dm", t->addr);
    if(self) {
        pos = buf_appendf(line, sizeof line, pos, "status=sent text=");
    } else {
        pos = buf_appendf(line, sizeof line, pos, "from_name=");
        pos = mc0_append_pct(line, sizeof line, pos, t->name);
        pos = buf_appendf(line, sizeof line, pos, " text=");
    }
    pos = mc0_append_pct(line, sizeof line, pos, text);
    buf_appendf(line, sizeof line, pos, "\n");
    mc0_event_push(line);
}

static void mc0_note_tx_status(const char *kind, const char *target,
                               const char *client_mid, const char *status)
{
    uint32_t seq = ++g_mc_event_seq;
    if(!mc0_event_enabled_for("tx")) return;

    char line[MC0_EVENT_LINE];
    int pos = snprintf(line, sizeof line, "MC0 EVT %lu tx_status kind=%s status=%s",
                       (unsigned long)seq, kind ? kind : "unknown",
                       status ? status : "queued");
    if(target && target[0]) {
        pos = buf_appendf(line, sizeof line, pos, " target=");
        pos = mc0_append_pct(line, sizeof line, pos, target);
    }
    if(client_mid && client_mid[0]) {
        pos = buf_appendf(line, sizeof line, pos, " client_mid=");
        pos = mc0_append_pct(line, sizeof line, pos, client_mid);
    }
    buf_appendf(line, sizeof line, pos, "\n");
    mc0_event_push(line);
}

static bool mc0_get_arg(const char *p, const char *key, char *out, int cap)
{
    char tok[220];
    size_t klen = strlen(key);
    while(mc0_next_token(&p, tok, sizeof tok)) {
        if(strncmp(tok, key, klen) == 0 && tok[klen] == '=') {
            mc0_decode_value(tok + klen + 1, out, cap);
            return out && cap > 0 && out[0] != 0;
        }
    }
    if(out && cap > 0) out[0] = 0;
    return false;
}

static int mc0_ok_prefix(char *buf, int n, const char *id)
{
    return snprintf(buf, (size_t)n, "MC0 %s OK ", id && id[0] ? id : "0");
}

static int mc0_err(char *buf, int n, const char *id,
                   const char *code, bool retry, const char *msg)
{
    int pos = snprintf(buf, (size_t)n, "MC0 %s ERR code=%s retry=%d message=",
                       id && id[0] ? id : "0", code ? code : "internal", retry ? 1 : 0);
    pos = mc0_append_pct(buf, n, pos, msg ? msg : "");
    pos = buf_appendf(buf, n, pos, "\n");
    return pos;
}

static int mc0_count_nodes(void)
{
    int c = 0;
    for(int i = 0; i < g_node_count; i++)
        if(g_nodes[i].net == LZ_NET_MC) c++;
    return c;
}

static int mc0_count_threads(int *unread_out)
{
    int c = 0, unread = 0;
    for(int i = 0; i < g_thread_count; i++) {
        if(g_threads[i].net != LZ_NET_MC) continue;
        c++;
        unread += g_threads[i].unread;
    }
    if(unread_out) *unread_out = unread;
    return c;
}

static int mc0_hello(char *buf, int n, const char *id)
{
    int pos = mc0_ok_prefix(buf, n, id);
    return buf_appendf(buf, n, pos,
                       "proto=0 fw=0.8-draft device=tdeck caps=identity,nodes,status,threads,send_public,send_dm,events,exit max_line=512 max_text=%d event_seq=%lu nodes_rev=%lu messages_rev=%lu\n",
                       LZ_TEXT_MAX, (unsigned long)g_mc_event_seq,
                       (unsigned long)g_mc_nodes_rev,
                       (unsigned long)g_mc_messages_rev);
}

static int mc0_identity(char *buf, int n, const char *id)
{
    char addr[24];
    lz_backend_mc_addr(addr, sizeof addr);
    int pos = mc0_ok_prefix(buf, n, id);
    pos = buf_appendf(buf, n, pos, "enabled=%d name=", LZ_MESHCORE_ENABLED ? 1 : 0);
    pos = mc0_append_pct(buf, n, pos, g_id.long_name);
    return buf_appendf(buf, n, pos,
                       " addr=%s role=chat addr_format=meshcore-id advert_ready=1\n",
                       addr);
}

static int mc0_status(char *buf, int n, const char *id)
{
    char addr[24];
    int unread = 0;
    int nodes = mc0_count_nodes();
    int threads = mc0_count_threads(&unread);
    lz_backend_mc_addr(addr, sizeof addr);
    int pos = mc0_ok_prefix(buf, n, id);
    return buf_appendf(buf, n, pos,
                       "proto=0 mc=%s bridge=usb mc_companion=%s mt_companion=%s addr=%s nodes=%d threads=%d unread=%d public=%d dm=%d events=%s event_seq=%lu nodes_rev=%lu messages_rev=%lu\n",
                       LZ_MESHCORE_ENABLED ? "on" : "disabled",
                       g_mc_events_enabled ? "streaming" : "attached",
                       lz_mtc_active() ? "on" : "off",
                       addr, nodes, threads, unread,
                       lz_backend_mc_send_public ? 1 : 0,
                       lz_backend_mc_dm ? 1 : 0,
                       g_mc_events_enabled ? "on" : "off",
                       (unsigned long)g_mc_event_seq,
                       (unsigned long)g_mc_nodes_rev,
                       (unsigned long)g_mc_messages_rev);
}

static int mc0_nodes(char *buf, int n, const char *id, const char *args)
{
    int count = mc0_count_nodes();
    char since_s[16];
    uint32_t since = mc0_get_arg(args, "since", since_s, sizeof since_s)
                   ? (uint32_t)strtoul(since_s, NULL, 10) : 0;
    if(since && since >= g_mc_nodes_rev) count = 0;
    int pos = buf_appendf(buf, n, 0,
                          "MC0 %s BEGIN type=nodes rev=%lu count=%d more=0 cursor=end\n",
                          id, (unsigned long)g_mc_nodes_rev, count);
    if(count) {
        for(int i = 0; i < g_node_count; i++) {
            const lz_node_rt *nd = &g_nodes[i];
            if(nd->net != LZ_NET_MC) continue;
            uint32_t seen_ms = 0;
            uint32_t now_s = now_epoch();
            if(nd->last_heard && now_s >= nd->last_heard)
                seen_ms = (now_s - nd->last_heard) * 1000u;
            pos = buf_appendf(buf, n, pos, "MC0 %s NODE addr=%s name=", id, nd->id);
            pos = mc0_append_pct(buf, n, pos, nd->name);
            pos = buf_appendf(buf, n, pos, " role=");
            pos = mc0_append_pct(buf, n, pos, nd->role);
            pos = buf_appendf(buf, n, pos, " seen_ms=%lu snr=%.1f dm=%s\n",
                              (unsigned long)seen_ms, (double)nd->snr,
                              mc_companion_dm_target(nd) ? "ready" : "not_messageable");
        }
    }
    return buf_appendf(buf, n, pos,
                       "MC0 %s END type=nodes rev=%lu count=%d more=0 cursor=end\n",
                       id, (unsigned long)g_mc_nodes_rev, count);
}

static int mc0_threads(char *buf, int n, const char *id, const char *args)
{
    int count = mc0_count_threads(NULL);
    char since_s[16];
    uint32_t since = mc0_get_arg(args, "since", since_s, sizeof since_s)
                   ? (uint32_t)strtoul(since_s, NULL, 10) : 0;
    if(since && since >= g_mc_messages_rev) count = 0;
    int pos = buf_appendf(buf, n, 0,
                          "MC0 %s BEGIN type=threads rev=%lu count=%d more=0 cursor=end\n",
                          id, (unsigned long)g_mc_messages_rev, count);
    if(count) {
        for(int oi = 0; oi < g_thread_count; oi++) {
            int idx = (oi < LZ_MAX_THREADS) ? g_order[oi] : -1;
            if(idx < 0 || idx >= g_thread_count) continue;
            const lz_thread_rt *t = &g_threads[idx];
            if(t->net != LZ_NET_MC) continue;
            pos = buf_appendf(buf, n, pos, "MC0 %s THREAD addr=%s name=", id, t->addr);
            pos = mc0_append_pct(buf, n, pos, t->name);
            pos = buf_appendf(buf, n, pos, " kind=%s unread=%d last=%lu text=",
                              t->is_channel ? "public" : "dm", t->unread,
                              (unsigned long)t->last_ts);
            pos = mc0_append_pct(buf, n, pos, t->last_text);
            pos = buf_appendf(buf, n, pos, "\n");
        }
    }
    return buf_appendf(buf, n, pos,
                       "MC0 %s END type=threads rev=%lu count=%d more=0 cursor=end\n",
                       id, (unsigned long)g_mc_messages_rev, count);
}

static lz_node_rt *mc0_node_by_addr(const char *addr)
{
    if(!addr || !addr[0]) return NULL;
    for(int i = 0; i < g_node_count; i++)
        if(g_nodes[i].net == LZ_NET_MC && strcmp(g_nodes[i].id, addr) == 0)
            return &g_nodes[i];
    return NULL;
}

static char mc0_fold_char(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static bool mc0_name_eq(const char *a, const char *b)
{
    if(!a || !b) return false;
    while(*a && *b) {
        if(mc0_fold_char(*a++) != mc0_fold_char(*b++)) return false;
    }
    return *a == 0 && *b == 0;
}

static lz_node_rt *mc0_node_by_name_unique(const char *name, bool *ambiguous)
{
    lz_node_rt *match = NULL;
    if(ambiguous) *ambiguous = false;
    if(!name || !name[0]) return NULL;
    for(int i = 0; i < g_node_count; i++) {
        if(g_nodes[i].net != LZ_NET_MC || !mc0_name_eq(g_nodes[i].name, name)) continue;
        if(match) {
            if(ambiguous) *ambiguous = true;
            return match;
        }
        match = &g_nodes[i];
    }
    return match;
}

/* What the two SEND lines take apart. Not on the stack: from here on it goes through the
 * whole way of a message, down to the SD card */
static struct mc0_send { char text[LZ_TEXT_MAX + 1], name[64], addr[32], client_mid[40]; } *mc0_send_args(void)
{
    static struct mc0_send *s;
    if(!s) s = (struct mc0_send *)lz_cold_calloc(1, sizeof *s);
    if(s) memset(s, 0, sizeof *s);
    return s;
}

static int mc0_send_public(char *buf, int n, const char *id, const char *args)
{
    struct mc0_send *s = mc0_send_args();
    if(!s) return mc0_err(buf, n, id, "send_failed", true, "out of memory");
    char *text = s->text, *client_mid = s->client_mid;
    if(!mc0_get_arg(args, "text", text, sizeof s->text))
        return mc0_err(buf, n, id, "bad_request", false, "missing text");
    if((int)strlen(text) > LZ_TEXT_MAX)
        return mc0_err(buf, n, id, "text_too_long", false, "text too long");
    if(!lz_svc_mc_companion_send_public(text))
        return mc0_err(buf, n, id, "send_failed", true, "public send failed");
    mc0_get_arg(args, "client_mid", client_mid, sizeof s->client_mid);
    mc0_note_tx_status("public", "public", client_mid, "queued");
    int pos = mc0_ok_prefix(buf, n, id);
    pos = buf_appendf(buf, n, pos, "accepted=1 kind=public status=queued event_seq=%lu",
                      (unsigned long)g_mc_event_seq);
    if(client_mid[0]) {
        pos = buf_appendf(buf, n, pos, " client_mid=");
        pos = mc0_append_pct(buf, n, pos, client_mid);
    }
    return buf_appendf(buf, n, pos, "\n");
}

static int mc0_send_dm(char *buf, int n, const char *id, const char *args)
{
    struct mc0_send *s = mc0_send_args();
    if(!s) return mc0_err(buf, n, id, "send_failed", true, "out of memory");
    char *text = s->text, *name = s->name, *addr = s->addr, *client_mid = s->client_mid;
    if(!mc0_get_arg(args, "text", text, sizeof s->text))
        return mc0_err(buf, n, id, "bad_request", false, "missing text");
    if((int)strlen(text) > LZ_TEXT_MAX)
        return mc0_err(buf, n, id, "text_too_long", false, "text too long");

    bool have_name = mc0_get_arg(args, "to_name", name, sizeof s->name);
    bool have_addr = mc0_get_arg(args, "to_addr", addr, sizeof s->addr);
    lz_node_rt *target = NULL;
    bool ambiguous = false;
    if(have_addr) {
        target = mc0_node_by_addr(addr);
        if(!target) return mc0_err(buf, n, id, "not_found", false, "node not found");
    } else if(have_name) {
        target = mc0_node_by_name_unique(name, &ambiguous);
        if(ambiguous) return mc0_err(buf, n, id, "ambiguous_name", false, "name is ambiguous");
    } else {
        return mc0_err(buf, n, id, "bad_request", false, "missing to_name or to_addr");
    }
    if(!target) return mc0_err(buf, n, id, "not_found", false, "node not found");
    if(!mc_companion_dm_target(target))
        return mc0_err(buf, n, id, "not_messageable", false, "node cannot receive DMs");
    if(!lz_svc_mc_companion_send_dm(target->name, text))
        return mc0_err(buf, n, id, "send_failed", true, "DM send failed");

    mc0_get_arg(args, "client_mid", client_mid, sizeof s->client_mid);
    mc0_note_tx_status("dm", target->id, client_mid, "queued");
    int pos = mc0_ok_prefix(buf, n, id);
    pos = buf_appendf(buf, n, pos, "accepted=1 kind=dm to_name=");
    pos = mc0_append_pct(buf, n, pos, target->name);
    pos = buf_appendf(buf, n, pos, " status=queued event_seq=%lu", (unsigned long)g_mc_event_seq);
    if(client_mid[0]) {
        pos = buf_appendf(buf, n, pos, " client_mid=");
        pos = mc0_append_pct(buf, n, pos, client_mid);
    }
    return buf_appendf(buf, n, pos, "\n");
}

static int mc0_events(char *buf, int n, const char *id, const char *args)
{
    char mode[12], types[40];
    if(!mc0_get_arg(args, "mode", mode, sizeof mode)) {
        int pos = mc0_ok_prefix(buf, n, id);
        return buf_appendf(buf, n, pos,
                           "events=%s types=%s event_seq=%lu nodes_rev=%lu messages_rev=%lu\n",
                           g_mc_events_enabled ? "on" : "off", g_mc_event_types,
                           (unsigned long)g_mc_event_seq,
                           (unsigned long)g_mc_nodes_rev,
                           (unsigned long)g_mc_messages_rev);
    }
    if(strcmp(mode, "on") == 0) {
        g_mc_events_enabled = true;
        if(mc0_get_arg(args, "types", types, sizeof types))
            snprintf(g_mc_event_types, sizeof g_mc_event_types, "%s", types);
        else
            snprintf(g_mc_event_types, sizeof g_mc_event_types, "nodes,messages,tx,status");
    } else if(strcmp(mode, "off") == 0) {
        g_mc_events_enabled = false;
        snprintf(g_mc_event_types, sizeof g_mc_event_types, "none");
        g_mc_event_head = 0;
        g_mc_event_count = 0;
    } else {
        return mc0_err(buf, n, id, "bad_request", false, "bad events mode");
    }
    int pos = mc0_ok_prefix(buf, n, id);
    return buf_appendf(buf, n, pos,
                       "events=%s types=%s event_seq=%lu nodes_rev=%lu messages_rev=%lu\n",
                       g_mc_events_enabled ? "on" : "off", g_mc_event_types,
                       (unsigned long)g_mc_event_seq,
                       (unsigned long)g_mc_nodes_rev,
                       (unsigned long)g_mc_messages_rev);
}

int lz_svc_mc_companion_handle_line(const char *line, char *buf, int n, bool *exit_mode)
{
    char prefix[8], id[16], verb[24];
    const char *p = line;
    if(exit_mode) *exit_mode = false;
    if(!buf || n <= 0) return 0;
    buf[0] = 0;
    if(!mc0_next_token(&p, prefix, sizeof prefix) || strcmp(prefix, "MC0") != 0)
        return mc0_err(buf, n, "0", "bad_request", false, "expected MC0 prefix");
    if(!mc0_next_token(&p, id, sizeof id))
        return mc0_err(buf, n, "0", "bad_request", false, "missing request id");
    if(!mc0_next_token(&p, verb, sizeof verb))
        return mc0_err(buf, n, id, "bad_request", false, "missing command");

    if(strcmp(verb, "HELLO") == 0) return mc0_hello(buf, n, id);
    if(strcmp(verb, "IDENTITY") == 0) return mc0_identity(buf, n, id);
    if(strcmp(verb, "STATUS") == 0) return mc0_status(buf, n, id);
    if(strcmp(verb, "NODES") == 0) return mc0_nodes(buf, n, id, p);
    if(strcmp(verb, "THREADS") == 0) return mc0_threads(buf, n, id, p);
    if(strcmp(verb, "SEND_PUBLIC") == 0) return mc0_send_public(buf, n, id, p);
    if(strcmp(verb, "SEND_DM") == 0) return mc0_send_dm(buf, n, id, p);
    if(strcmp(verb, "EVENTS") == 0) return mc0_events(buf, n, id, p);
    if(strcmp(verb, "EXIT") == 0) {
        if(exit_mode) *exit_mode = true;
        int pos = mc0_ok_prefix(buf, n, id);
        return buf_appendf(buf, n, pos, "mode=usb state=detached\n");
    }
    return mc0_err(buf, n, id, "unknown_command", false, "unknown MC0 command");
}

int lz_svc_mc_companion_drain_events(char *buf, int n)
{
    int pos = 0;
    if(!buf || n <= 0) return 0;
    buf[0] = 0;
    while(g_mc_event_count && pos + 1 < n) {
        const char *line = g_mc_events[g_mc_event_head];
        int len = (int)strlen(line);
        if(pos && pos + len >= n) break;
        pos = buf_appendf(buf, n, pos, "%s", line);
        g_mc_event_head = (uint8_t)((g_mc_event_head + 1) % MC0_EVENT_QUEUE);
        g_mc_event_count--;
    }
    return pos;
}

int lz_svc_mc_companion_selftest(char *buf, int n)
{
    enum { OUT = 900 };
    static char *out;
    if(!out) out = (char *)lz_cold_calloc(1, OUT);
    if(!out) return snprintf(buf, (size_t)n, "MeshCore MC0 protocol selftest: FAIL, out of memory");
    bool exit_mode = false;
    bool ok = true;
    lz_svc_mc_companion_handle_line("MC0 1 HELLO proto=0 app=selftest", out, OUT, &exit_mode);
    ok = ok && strstr(out, "MC0 1 OK proto=0") != NULL;
    lz_svc_mc_companion_handle_line("MC0 2 STATUS", out, OUT, &exit_mode);
    ok = ok && strstr(out, "MC0 2 OK") != NULL && strstr(out, "bridge=usb") != NULL;
    lz_svc_mc_companion_handle_line("MC0 3 NODES", out, OUT, &exit_mode);
    ok = ok && strstr(out, "MC0 3 BEGIN type=nodes") != NULL &&
              strstr(out, "MC0 3 END type=nodes") != NULL;
    lz_svc_mc_companion_handle_line("MC0 4 EVENTS mode=on types=nodes,messages,tx", out, OUT, &exit_mode);
    ok = ok && strstr(out, "events=on") != NULL && strstr(out, "types=nodes,messages,tx") != NULL;
    lz_svc_mc_companion_handle_line("MC0 5 EVENTS mode=off", out, OUT, &exit_mode);
    ok = ok && strstr(out, "events=off") != NULL;
    lz_svc_mc_companion_handle_line("MC0 6 EXIT", out, OUT, &exit_mode);
    ok = ok && exit_mode && strstr(out, "state=detached") != NULL;
    return snprintf(buf, (size_t)n, "MeshCore MC0 protocol selftest: %s", ok ? "PASS" : "FAIL");
}

/* ---------- inbound events from backends ---------- */

void lz_core_on_heard(uint32_t from, float snr)
{
    lz_node_rt *n = find_node(from);
    if(!n) return;
    node_met(n);
    if(!isnan(snr)) n->snr = snr;
    n->last_heard = now_epoch();
}

void lz_core_on_text(uint32_t from, uint32_t to, const char *text, int hops_used, float snr)
{
    lz_core_on_channel_text(0, from, to, text, hops_used, snr);
}

void lz_core_on_channel_text(uint32_t chan, uint32_t from, uint32_t to, const char *text, int hops_used, float snr)
{
    bool broadcast = (to == LZ_BROADCAST);
    lz_node_rt *n = ensure_node(from, NULL, LZ_NET_MT);   /* may be NULL only if every slot is a saved contact */
    if(n) { if(!isnan(snr)) n->snr = snr; n->last_heard = now_epoch(); }

    /* broadcasts go to the LongFast channel (a group chat); directed messages
     * go to that sender's DM thread (which needs the node) */
    lz_thread_rt *t = broadcast ? (chan ? chan_ensure(chan) : lz_svc_channel_thread()) : (n ? thread_from(n) : NULL);
    if(!t) return;                       /* no thread (DM w/o node, or table full): drop, never corrupt */
    if(!broadcast) {
        if(hops_used <= 0) snprintf(t->path, sizeof t->path, "direct");
        else {
            int h = hops_used > 99 ? 99 : hops_used;   /* path[12] can't hold more anyway */
            snprintf(t->path, sizeof t->path, "%d hop%s", h, h > 1 ? "s" : "");
        }
    }

    /* in a channel, prefix the sender so you can tell who said what */
    char stored[LZ_TEXT_MAX];
    if(broadcast) {
        char who[12];
        if(n && n->shortcode[0])  snprintf(who, sizeof who, "%s", n->shortcode);
        else if(n && n->name[0])  snprintf(who, sizeof who, "%.11s", n->name);
        else                      snprintf(who, sizeof who, "%04x", (unsigned)(from & 0xFFFF));
        snprintf(stored, sizeof stored, "%s: %s", who, text);
    } else          snprintf(stored, sizeof stored, "%s", text);

    uint32_t ts = now_epoch();
    lz_msg_rt m = { .self = false, .ts = ts };
    snprintf(m.text, sizeof m.text, "%s", stored);
    lz_store_append(t->addr, &m);
    if(g_open == t) tail_push(false, stored, ts, LZ_MSG_NONE, 0,
                              0, LZ_FAIL_NONE);
    touch_thread_meta(t, stored, ts, g_open != t);

    reorder_threads();
    threads_changed();
    nodes_mark_dirty(LZ_NODES_LATER_MS);
    mark_dirty();
}

void lz_core_on_nodeinfo(uint32_t from, const char *id, const char *long_name,
                         const char *short_name, int role, const char *hw, float snr)
{
    lz_node_rt *n = ensure_node(from, id, LZ_NET_MT);
    if(!n) return;                       /* every slot is a saved contact */
    lz_node_rt was = *n;
    if(long_name && long_name[0])  snprintf(n->name, sizeof n->name, "%s", long_name);
    if(short_name && short_name[0]) snprintf(n->shortcode, sizeof n->shortcode, "%s", short_name);
    if(hw && hw[0]) snprintf(n->hw, sizeof n->hw, "%s", hw);
    if(role >= 0) snprintf(n->role, sizeof n->role, "%s", lz_svc_mt_role_label(role));
    if(!isnan(snr)) n->snr = snr;
    n->last_heard = now_epoch();
    bool renamed = strcmp(was.name, n->name) || strcmp(was.shortcode, n->shortcode) ||
                   strcmp(was.hw, n->hw) || strcmp(was.role, n->role);
    nodes_mark_dirty(renamed ? LZ_NODES_SOON_MS : LZ_NODES_LATER_MS);
    mc0_note_node_change(n);
    mark_dirty_node();
}

/* Where do we know a node from? The channel of its last NodeInfo counts, as in stock
 * firmware; before the first one that of any packet. */
void lz_core_on_node_channel(uint32_t from, uint32_t chan, bool nodeinfo)
{
    lz_node_rt *n = find_node(from);
    if(!n || n->net != LZ_NET_MT) return;
    uint32_t was = n->chan;
    bool pub = n->pub;
    if(!chan) n->pub = true;
    if(nodeinfo || (chan && !n->chan && !n->pub)) n->chan = chan;
    if(n->chan != was || n->pub != pub) nodes_mark_dirty(LZ_NODES_LATER_MS);
}

/* MeshCore advert ingress: learn a node's name + role from a signed (and
 * unencrypted) ADVERT. Identity is keyed off the public key's leading bytes. */
void lz_core_on_mc_node(const uint8_t *pubkey, const char *name, int adv_type, float snr)
{
    uint32_t num = ((uint32_t)pubkey[0] << 24) | ((uint32_t)pubkey[1] << 16) |
                   ((uint32_t)pubkey[2] << 8) | (uint32_t)pubkey[3];
    char id[16];
    snprintf(id, sizeof id, "MC-%02x%02x", pubkey[0], pubkey[1]);
    lz_node_rt *n = find_node(num);
    if(n && n->net != LZ_NET_MC) {       /* a Meshtastic device with this number: made up, unless we know it */
        if(n->contact || n->num == g_id.num || find_thread(num)) return;
        n->net = LZ_NET_MC;
        n->has_key = false;
        n->key_state = LZ_KEY_OK;
        snprintf(n->id, sizeof n->id, "%s", id);
    }
    /* The number is only the start of the key. Another key with the same start is another
     * device, made to look like this one. */
    if(n && n->has_key && memcmp(n->pubkey, pubkey, 32)) return;
    n = ensure_node(num, id, LZ_NET_MC);
    if(!n) return;
    lz_node_rt was = *n;
    memcpy(n->pubkey, pubkey, 32);       /* persist the Ed25519 key so DM ECDH survives reboot */
    n->has_key = true;
    if(name && name[0]) snprintf(n->name, sizeof n->name, "%s", name);
    snprintf(n->shortcode, sizeof n->shortcode, "%02x%02x", pubkey[0], pubkey[1]);
    const char *role = adv_type == 2 ? "Repeater" : adv_type == 3 ? "Room"
                     : adv_type == 4 ? "Sensor"   : "Chat";
    snprintf(n->role, sizeof n->role, "%s", role);
    if(!isnan(snr)) n->snr = snr;
    n->last_heard = now_epoch();
    bool changed = !was.has_key || memcmp(was.pubkey, pubkey, 32) || strcmp(was.name, n->name) ||
                   strcmp(was.role, n->role);
    nodes_mark_dirty(changed ? LZ_NODES_SOON_MS : LZ_NODES_LATER_MS);
    mark_dirty_node();
}

/* append a MeshCore message (inbound or our own send) to a thread + persist */
static void mc_thread_append(lz_thread_rt *t, bool self, const char *text)
{
    if(!t) return;
    uint32_t ts = now_epoch();
    lz_msg_rt m = { .self = self, .ts = ts };
    snprintf(m.text, sizeof m.text, "%s", text);
    lz_store_append(t->addr, &m);
    if(g_open == t) tail_push(self, text, ts, LZ_MSG_NONE, 0, 0, LZ_FAIL_NONE);
    touch_thread_meta(t, text, ts, !self && g_open != t);   /* unread only for inbound */
    reorder_threads();
    threads_changed();
    if(t->net == LZ_NET_MC) {
        const char *kind = self ? "tx_status" : (t->is_channel ? "rx_public" : "rx_dm");
        mc0_note_message_change(kind, t, text, self);
    }
    if(self) mark_dirty_now(); else mark_dirty();
}

static lz_thread_rt *mc_dm_thread(const uint8_t *pubkey, const char *name, float snr, bool self)
{
    uint32_t num = ((uint32_t)pubkey[0] << 24) | ((uint32_t)pubkey[1] << 16) |
                   ((uint32_t)pubkey[2] << 8) | (uint32_t)pubkey[3];
    lz_node_rt *n = find_node(num);
    if(!n) { lz_core_on_mc_node(pubkey, name, 1 /*Chat*/, snr); n = find_node(num); }
    if(!n || n->net != LZ_NET_MC || (n->has_key && memcmp(n->pubkey, pubkey, 32))) return NULL;      /* not them, see lz_core_on_mc_node() */
    if(name && name[0]) snprintf(n->name, sizeof n->name, "%s", name);
    lz_thread_rt *t = self ? ensure_thread(n) : thread_from(n);
    if(t && self) t->stranger = false;
    if(t) { t->net = LZ_NET_MC; t->messageable = true; }   /* a chat peer we can DM back */
    return t;
}

/* MeshCore Public-channel message arrived -> MeshCore Public thread ("sender: text") */
void lz_core_on_mc_channel_text(const char *sender, const char *text, float snr)
{
    (void)snr;
    char stored[LZ_TEXT_MAX];
    if(sender && sender[0]) snprintf(stored, sizeof stored, "%s: %s", sender, text);
    else                    snprintf(stored, sizeof stored, "%s", text);
    mc_thread_append(lz_svc_mc_channel_thread(), false, stored);
}

/* our own Public-channel send -> show it in the Public thread */
void lz_core_on_mc_channel_self(const char *text, uint32_t pkt_id)
{
    lz_thread_rt *t = lz_svc_mc_channel_thread();
    if(t) heard_track(t->addr, pkt_id);
    mc_thread_append(t, true, text);
}

/* a MeshCore direct message arrived from `pubkey` -> that peer's DM thread */
void lz_core_on_mc_dm(const uint8_t *pubkey, const char *name, const char *text, float snr)
{
    mc_thread_append(mc_dm_thread(pubkey, name, snr, false), false, text);
}

/* our own DM send -> show it in that peer's DM thread */
void lz_core_on_mc_dm_self(const uint8_t *pubkey, const char *name, const char *text)
{
    mc_thread_append(mc_dm_thread(pubkey, name, 0.0f, true), true, text);
}

void lz_core_on_battery(uint32_t from, int batt)
{
    lz_node_rt *n = find_node(from);
    if(n) {
        n->batt = batt;
        n->last_heard = now_epoch();
        nodes_mark_dirty(LZ_NODES_LATER_MS);
        mark_dirty_node();
    }
}

void lz_core_on_position(uint32_t from, int32_t lat_i, int32_t lon_i,
                         bool has_alt, int32_t alt_m, uint32_t pos_time,
                         uint8_t precision_bits, float snr)
{
    lz_node_rt *n = ensure_node(from, NULL, LZ_NET_MT);
    if(!n) return;
    if(!isnan(snr)) n->snr = snr;
    n->last_heard = now_epoch();
    n->pos_flags |= LZ_NODE_POS_VALID;
    n->lat_i = lat_i;
    n->lon_i = lon_i;
    if(has_alt) {
        n->pos_flags |= LZ_NODE_POS_ALT;
        n->alt_m = alt_m;
    }
    n->pos_flags &= (uint8_t)~LZ_NODE_POS_PREC;
    if(precision_bits) {
        n->pos_flags |= LZ_NODE_POS_PREC;
        n->precision_bits = precision_bits;
    }
    if(pos_time && from != g_id.num) {
        uint8_t id[8] = { 0 };
        memcpy(id, &from, 4);
        lz_core_on_mesh_time(LZ_NET_MT, id, pos_time);
    }
    n->pos_time = pos_time ? pos_time : n->last_heard;
    nodes_mark_dirty(LZ_NODES_LATER_MS);
    mark_dirty_node();
}

static uint16_t clamp_u16(float v, float scale)
{
    if(!isfinite(v) || v < 0.0f) return 0;   /* NaN/Inf from a hostile packet */
    float s = v * scale + 0.5f;
    if(s > 65535.0f) return 65535;
    return (uint16_t)s;
}

static int16_t clamp_i16(float v, float scale)
{
    if(!isfinite(v)) return 0;               /* NaN->int cast is UB; reject it */
    float s = v * scale + (v >= 0.0f ? 0.5f : -0.5f);
    if(s > 32767.0f) return 32767;
    if(s < -32768.0f) return -32768;
    return (int16_t)s;
}

void lz_core_on_telemetry(uint32_t from, const lz_node_telemetry_t *telem, float snr)
{
    if(!telem) return;
    lz_node_rt *n = ensure_node(from, NULL, LZ_NET_MT);
    if(!n) return;
    if(!isnan(snr)) n->snr = snr;
    n->last_heard = now_epoch();
    if(telem->has_battery) n->batt = telem->battery_pct;
    if(telem->has_voltage) {
        n->telem_flags |= LZ_NODE_TEL_VOLT;
        n->voltage_mv = clamp_u16(telem->voltage, 1000.0f);
    }
    if(telem->has_uptime) {
        n->telem_flags |= LZ_NODE_TEL_UPTIME;
        n->uptime_s = telem->uptime_s;
    }
    if(telem->has_temperature) {
        n->telem_flags |= LZ_NODE_TEL_TEMP;
        n->temp_c10 = clamp_i16(telem->temperature_c, 10.0f);
    }
    if(telem->has_humidity) {
        n->telem_flags |= LZ_NODE_TEL_HUM;
        n->humidity10 = clamp_u16(telem->humidity_pct, 10.0f);
    }
    if(telem->has_pressure) {
        n->telem_flags |= LZ_NODE_TEL_PRESS;
        n->pressure10 = clamp_u16(telem->pressure_hpa, 10.0f);
    }
    nodes_mark_dirty(LZ_NODES_LATER_MS);
    mark_dirty_node();
}

static void key_set(lz_node_rt *n, const uint8_t *pub32)
{
    memcpy(n->pubkey, pub32, 32);
    n->has_key = true;
    n->key_state = LZ_KEY_OK;
    memset(n->key_offered, 0, sizeof n->key_offered);
    nodes_mark_dirty(LZ_NODES_SOON_MS);   /* persist so DMs survive reboot */
}

/* Meshtastic PKI: a node's X25519 public key, from its NodeInfo. Anybody can send one under
 * any number, so only the first key is taken (see LZ_KEY_OFFERED). */
bool lz_core_on_pubkey(uint32_t from, const uint8_t *pub32)
{
    lz_node_rt *n = ensure_node(from, NULL, LZ_NET_MT);
    if(!n) return false;
    if(!n->has_key) { key_set(n, pub32); return true; }
    if(memcmp(n->pubkey, pub32, 32) == 0) return true;
    if(n->key_state == LZ_KEY_OK || memcmp(n->key_offered, pub32, 32)) {      /* not asked about this one yet */
        memcpy(n->key_offered, pub32, 32);
        n->key_state = LZ_KEY_OFFERED;
        lz_dbg_log(LZ_DBG_SYS, NULL, "%s: another key was offered, the old one stays", n->id);
        mark_dirty();
    }
    return false;
}

bool lz_svc_key_answer(lz_node_rt *n, const uint8_t offered[32], bool use)
{
    if(!n || n->key_state == LZ_KEY_OK || memcmp(n->key_offered, offered, 32)) return false;
    if(use) { uint8_t k[32]; memcpy(k, offered, sizeof k); key_set(n, k); }
    else n->key_state = LZ_KEY_KEPT;
    mark_dirty_now();
    return true;
}

const char *lz_key_short(const uint8_t key[32], char out[LZ_KEY_SHORT])
{
    static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char *o = out;
    for(int i = 0; i < 9; i += 3) {
        uint32_t v = (uint32_t)key[i] << 16 | (uint32_t)key[i + 1] << 8 | key[i + 2];
        if(i) *o++ = ' ';
        for(int b = 18; b >= 0; b -= 6) *o++ = B64[v >> b & 63];
    }
    *o = 0;
    return out;
}

bool lz_svc_node_pubkey(uint32_t num, uint8_t out32[32])
{
    lz_node_rt *n = find_node(num);
    if(!n || !n->has_key || n->net != LZ_NET_MT) return false;
    memcpy(out32, n->pubkey, 32);
    return true;
}

/* Only the node a DM went to can say what became of it. (A relay repeats the
 * receiver's answer under the receiver's number. That a neighbour relays our own
 * message is no answer, see lz_core_on_echo().) */
static bool delivery_is_for(const char *addr, uint32_t node)
{
    lz_thread_rt *t = find_thread_by_addr(addr);
    return t && !t->is_channel && t->node_num == node;
}

/* a ROUTING ack for one of our sent DMs came from node `from` -> mark it delivered */
void lz_core_on_ack(uint32_t from, uint32_t request_id)
{
    if(!request_id) return;
    for(int i = 0; i < LZ_DELIVERY_PEND; i++)       /* it answers what we sent before the user tried again */
        if(g_delivery[i].used && g_delivery[i].prev_id == request_id) request_id = g_delivery[i].pkt_id;
    const char *addr = delivery_addr(request_id);
    /* fall back to the open conversation only if it actually owns this pkt_id,
     * so a late/duplicate ACK can't flip an unrelated message in whatever
     * thread happens to be open */
    if(!addr && g_open) {
        lz_msg_rt probe;
        if(tail_find_delivery(request_id, &probe)) addr = g_open->addr;
    }
    if(!addr || !delivery_is_for(addr, from)) {     /* not a message we are tracking, or not its receiver -> ignore */
        if(lz_dbg_on(LZ_DBG_RADIO))
            lz_dbg_log(LZ_DBG_RADIO, NULL, "ack 0x%08x ignored", request_id);
        return;
    }
    if(lz_dbg_on(LZ_DBG_RADIO))
        lz_dbg_log(LZ_DBG_RADIO, NULL, "ack 0x%08x matched", request_id);

    uint8_t retries = delivery_retries(request_id);
    if(!retries) retries = tail_delivery_retries(request_id);
    bool changed = false;
    if(g_open && strcmp(g_open->addr, addr) == 0)
        changed = tail_mark_delivery(request_id, request_id, LZ_MSG_DELIVERED,
                                     retries, LZ_FAIL_NONE);
    if(lz_store_update_delivery(addr, request_id, request_id,
                                LZ_MSG_DELIVERED, retries, LZ_FAIL_NONE))
        changed = true;
    delivery_forget(request_id);
    if(changed) mark_dirty();
}

/* a DM in the table got a new state: save it and show it */
static void delivery_set(int i, uint32_t new_id, uint8_t status, uint8_t reason)
{
    uint32_t old_id = g_delivery[i].pkt_id;
    lz_store_update_delivery(g_delivery[i].addr, old_id, new_id, status, g_delivery[i].retries, reason);
    if(g_open && strcmp(g_open->addr, g_delivery[i].addr) == 0)
        tail_mark_delivery(old_id, new_id, status, g_delivery[i].retries, reason);
    g_delivery[i].pkt_id = new_id;
    mark_dirty();
}

static void delivery_fail(int i, uint8_t reason)
{
    lz_dbg_log(LZ_DBG_ERR, NULL, "dm 0x%08x failed: %s, %d repeats", (unsigned)g_delivery[i].pkt_id,
               lz_svc_delivery_fail_label(reason), (int)g_delivery[i].retries);
    delivery_set(i, g_delivery[i].pkt_id, LZ_MSG_FAILED, reason);
    g_delivery[i].over = true;
    g_delivery[i].since = lz_tick_ms();
}

/* Who was to get them does not hear us any more, and the people on the new preset should not
 * hear them. The result is saved by age_sent_status(), one at a time. */
void lz_core_on_mt_radio(void)
{
    g_moved_at = now_epoch();
    for(int i = 0; i < LZ_DELIVERY_PEND; i++) if(g_delivery[i].used && !g_delivery[i].over) g_delivery[i].moved = true;
    lz_mtc_radio_moved();
}

/* the backend accepted this message but the radio could not send it -> FAILED */
void lz_core_on_tx_failed(uint32_t pkt_id)
{
    if(!pkt_id) return;
    lz_trace_on_tx(pkt_id, false);
    int d = delivery_find(pkt_id);                      /* DM */
    if(d >= 0) { if(!g_delivery[d].over) delivery_fail(d, LZ_FAIL_RADIO_SEND); return; }
    for(int i = 0; i < HEARD_N; i++) {                  /* channel message */
        if(!g_heard[i].used || g_heard[i].pkt_id != pkt_id) continue;
        lz_store_update_delivery(g_heard[i].addr, pkt_id, pkt_id, LZ_MSG_FAILED, 0, LZ_FAIL_RADIO_SEND);
        if(g_open && strcmp(g_open->addr, g_heard[i].addr) == 0)
            tail_mark_delivery(pkt_id, pkt_id, LZ_MSG_FAILED, 0, LZ_FAIL_RADIO_SEND);
        mark_dirty();
        return;
    }
}

/* the message has left the antenna: the wait for its answer starts now */
void lz_core_on_tx_sent(uint32_t pkt_id)
{
    lz_trace_on_tx(pkt_id, true);
    int d = delivery_find(pkt_id);
    if(d < 0 || g_delivery[d].over) return;
    g_delivery[d].aired = true;
    g_delivery[d].echoed = false;
    g_delivery[d].since = lz_tick_ms();
}

/* The receiver got it but cannot read it. It remembers the id and might confirm a
 * repeat of it unread, so never repeat it. If it only lacked our key (the backend
 * sends that now), send the text once more as a new packet. */
void lz_core_on_nak(uint32_t from, uint32_t request_id, bool no_key)
{
    int d = delivery_find(request_id);
    if(d < 0 || g_delivery[d].over || g_delivery[d].moved || !delivery_is_for(g_delivery[d].addr, from)) return;
    if(!no_key || g_delivery[d].retries >= g_delivery[d].limit) { delivery_fail(d, LZ_FAIL_REFUSED); return; }
    g_delivery[d].nak = g_delivery[d].aired = true;
    g_delivery[d].limit = g_delivery[d].retries + 1;
    g_delivery[d].since = lz_tick_ms();
}

/* repeat or give up DMs nobody answered (from the service loop) */
static void age_sent_status(void)
{
    uint32_t now = lz_tick_ms();
    bool ended = false;
    for(int i = 0; i < LZ_DELIVERY_PEND; i++) {
        if(!g_delivery[i].used) continue;
        if(g_delivery[i].moved && !g_delivery[i].over) {
            if(!ended) delivery_fail(i, LZ_FAIL_RETRY_LIMIT);
            ended = true;
            continue;
        }
        uint32_t wait = g_delivery[i].over ? LZ_DELIVERY_LATE_MS
                      : !g_delivery[i].aired ? LZ_DELIVERY_QUEUED_MS
                      : g_delivery[i].nak ? LZ_DELIVERY_NAK_MS
                      : g_delivery[i].echoed ? LZ_DELIVERY_ECHO_MS
                      : g_delivery[i].retries ? LZ_DELIVERY_NEXT_MS : LZ_DELIVERY_FIRST_MS;
        if(now - g_delivery[i].since <= wait) continue;
        if(g_delivery[i].over) { g_delivery[i].used = false; continue; }
        if(!g_delivery[i].aired) { delivery_fail(i, LZ_FAIL_RADIO_SEND); continue; }
        if(g_delivery[i].retries >= g_delivery[i].limit) { delivery_fail(i, LZ_FAIL_RETRY_LIMIT); continue; }

        uint32_t pid = g_delivery[i].pkt_id;
        lz_thread_rt *t = find_thread_by_addr(g_delivery[i].addr);
        lz_msg_rt queued;
        if(!t || t->is_channel || !t->messageable || !load_queued_delivery(g_delivery[i].addr, pid, &queued)) {
            delivery_fail(i, LZ_FAIL_ACK_TIMEOUT);
            continue;
        }
        if(g_delivery[i].nak) pid = lz_svc_packet_id();
        g_delivery[i].aired = false;          /* before sending: the backend may report at once */
        g_delivery[i].since = now;
        g_delivery[i].retries++;
        delivery_set(i, pid, LZ_MSG_SENDING, LZ_FAIL_NONE);
        if(lz_dbg_on(LZ_DBG_RADIO))
            lz_dbg_log(LZ_DBG_RADIO, NULL, "dm 0x%08x: no answer, repeat %d", (unsigned)pid, (int)g_delivery[i].retries);
        if(send_text_packet(t, queued.text, pid)) { g_delivery[i].nak = false; g_delivery[i].refused = 0; continue; }
        /* queue full, or Meshtastic is off: again a few seconds later, then give up */
        if(++g_delivery[i].refused > 5) { delivery_fail(i, LZ_FAIL_RADIO_SEND); continue; }
        g_delivery[i].retries--;
        g_delivery[i].aired = true;
        g_delivery[i].since = now - wait + 3000;
    }
    /* messages that were pushed out of the table get back in when there is room */
    for(int i = 0; g_open && i < g_tail_count; i++) {
        if(!g_tail[i].self || g_tail[i].status != LZ_MSG_SENDING || !g_tail[i].pkt_id || delivery_find(g_tail[i].pkt_id) >= 0) continue;
        for(int k = 0; k < LZ_DELIVERY_PEND; k++)
            if(!g_delivery[k].used || g_delivery[k].over) { delivery_resume(g_open->addr, &g_tail[i]); break; }
    }
}

/* ---------- demo seed (matches the design's sample data) ---------- */

void lz_seed_demo(void);   /* in mesh_seed.c */

/* ---------- lifecycle ---------- */

/* Everything the UI needs to be usable. The device runs the rest (history,
 * radio) as later boot steps; lz_svc_init() does it all at once. */
static bool load_identity(void)
{
    char ln[24], sn[6];
    if(!lz_store_load_identity(ln, sizeof ln, sn, sizeof sn)) return false;
    snprintf(g_id.long_name, sizeof g_id.long_name, "%s", ln);
    snprintf(g_id.short_name, sizeof g_id.short_name, "%s", sn);
    return g_have_identity = true;
}

/* ---- after a failed read ----
 * The files are held (store.c) and the session goes on with what there is. Once
 * the card answers again, a held file is read, merged with that, and saved. */

static void merge_node(const lz_node_rt *f)
{
    lz_node_rt *n = find_node(f->num);
    if(!n) {
        n = ensure_node(f->num, f->id, f->net);     /* full: takes the place of the stalest */
        if(n) *n = *f;
        return;
    }
    if(n->net != f->net) { *n = *f; return; }       /* ensure_node(): one of them is made up. The saved one was first */
    lz_node_rt now = *n;
    char blank[8];
    snprintf(blank, sizeof blank, "%.4s", now.id + 1);       /* what ensure_node() gives */
    *n = *f;
    n->contact = f->contact || now.contact;
    if(now.last_heard > f->last_heard) n->last_heard = now.last_heard;
    if(strcmp(now.name, blank) != 0 || now.num == g_id.num) {
        memcpy(n->name, now.name, sizeof n->name);
        memcpy(n->shortcode, now.shortcode, sizeof n->shortcode);
        memcpy(n->role, now.role, sizeof n->role);
    }
    if(!isnan(now.snr)) n->snr = now.snr;
    if(now.batt >= 0) n->batt = now.batt;
    if(now.hw[0]) memcpy(n->hw, now.hw, sizeof n->hw);
    if(now.dist[0] && now.dist[0] != '-') memcpy(n->dist, now.dist, sizeof n->dist);
    /* the saved key was there first */
    bool same = f->has_key && now.has_key && !memcmp(f->pubkey, now.pubkey, sizeof f->pubkey);
    if(now.has_key && !f->has_key) { n->has_key = true; memcpy(n->pubkey, now.pubkey, sizeof n->pubkey); same = true; }
    if(same) { n->key_state = now.key_state; memcpy(n->key_offered, now.key_offered, sizeof n->key_offered); }
    else if(now.has_key && f->net == LZ_NET_MT) { n->key_state = LZ_KEY_OFFERED; memcpy(n->key_offered, now.pubkey, sizeof n->key_offered); }
    if(now.pos_flags) {
        n->pos_flags = now.pos_flags; n->lat_i = now.lat_i; n->lon_i = now.lon_i;
        n->alt_m = now.alt_m; n->pos_time = now.pos_time; n->precision_bits = now.precision_bits;
    }
    if(now.telem_flags) {
        n->telem_flags = now.telem_flags; n->voltage_mv = now.voltage_mv; n->temp_c10 = now.temp_c10;
        n->humidity10 = now.humidity10; n->pressure10 = now.pressure10; n->uptime_s = now.uptime_s;
    }
}

/* Saved entries turned up after the start. What came in meanwhile goes above them,
 * as at a normal start, and no later change of the clock may move them. */
static void newest_is(uint32_t newest)
{
    if(newest <= g_newest) return;
    uint32_t was = now_epoch();
    lz_tk_newest(newest);
    time_changed(was);
    g_newest = newest;
}

static void nodes_again(void)
{
    lz_node_rt *f = (lz_node_rt *)lz_cold_calloc(LZ_MAX_NODES, sizeof *f);
    if(!f) return;
    int n = lz_store_load_nodes(f, LZ_MAX_NODES);
    if(!(lz_store_held() & LZ_FILE_NODES)) {
        uint32_t newest = 0;
        for(int i = 0; i < n; i++) if(f[i].last_heard > newest) newest = f[i].last_heard;
        newest_is(newest);
        /* contacts first, they never have to make room */
        for(int i = 0; i < n; i++) if(f[i].contact) merge_node(&f[i]);
        for(int i = 0; i < n; i++) if(!f[i].contact) merge_node(&f[i]);
        g_nodes_writing = false;
        nodes_mark_dirty(0);
    }
    free(f);
}

static bool in_list(const lz_thread_rt *l, int n, const char *addr)
{
    for(int i = 0; i < n; i++) if(strcmp(l[i].addr, addr) == 0) return true;
    return false;
}

/* the oldest chat of this session that is not a saved one: it can make room */
static lz_thread_rt *thread_to_drop(const lz_thread_rt *saved, int n)
{
    lz_thread_rt *old = NULL;
    for(int i = 0; i < g_thread_count; i++) {
        lz_thread_rt *t = &g_threads[i];
        if(t != g_open && !t->chan && !in_list(saved, n, t->addr) && (!old || t->last_ts < old->last_ts)) old = t;
    }
    return old;
}

static void chats_again(unsigned files);
static bool g_wait_chat;                 /* the merge waits until the open chat is closed */

/* The saved chats all come back. New ones stay as far as there is room. The screen
 * holds pointers to chats, so those stay where they are. */
static void threads_again(void)
{
    lz_thread_rt *f = (lz_thread_rt *)lz_cold_calloc(LZ_MAX_THREADS, sizeof *f);
    if(!f) return;
    int n = lz_store_load_threads(f, LZ_MAX_THREADS);
    g_wait_chat = false;
    if(lz_store_held() & LZ_FILE_THREADS) { free(f); return; }
    if(n == LZ_MAX_THREADS && g_open && !in_list(f, n, g_open->addr)) {
        lz_store_hold(LZ_FILE_THREADS, true, "threads.idx (full, and a new chat is open)");
        g_wait_chat = true;
        free(f);
        return;
    }
    uint32_t newest = 0;
    for(int i = 0; i < n; i++) if(f[i].last_ts > newest) newest = f[i].last_ts;
    newest_is(newest);
    for(int i = 0; i < n; i++) {
        lz_thread_rt *t = find_thread_by_addr(f[i].addr);
        if(t) {
            snprintf(t->name, sizeof t->name, "%s", f[i].name);
            if(f[i].last_ts > t->last_ts) touch_thread_meta(t, f[i].last_text, f[i].last_ts, false);
            if(t != g_open && f[i].unread > t->unread) t->unread = f[i].unread;
            continue;
        }
        if(g_thread_count < LZ_MAX_THREADS) t = &g_threads[g_thread_count++];
        else if((t = thread_to_drop(f, n)) != NULL) {
            lz_dbg_log(LZ_DBG_ERR, NULL, "store: chats are full, %s left the list. Its messages stay on the card", t->addr);
            mark_dirty_now();            /* the screen may point to it */
        } else continue;
        *t = f[i];
    }
    reorder_threads();
    threads_save_now();
    free(f);
}

static void chats_again(unsigned files)
{
    if(files & LZ_FILE_CHANNELS) lz_chan_load();
    if(files & LZ_FILE_CHATS) { chats_load(); g_chats_sum = 0; }     /* what came in meanwhile is saved */
    lz_svc_chan_changed();
    threads_save_now();
}

void lz_svc_chat_closed(void)
{
    g_open = NULL;
    g_tail_count = 0;
}

static void (*g_storage_cb)(void);
static uint32_t g_retry_at, g_retry_gap;
static int g_card_state;

void lz_svc_set_storage_cb(void (*cb)(void)) { g_storage_cb = cb; }

#ifdef LZ_TARGET_SIM
uint32_t lz_storage_first_ms = 10000, lz_storage_wait_ms = 60000;    /* the selftest does not wait that long */
#else
#define lz_storage_first_ms 10000
#define lz_storage_wait_ms  60000
#endif

/* The card has to be started again, but an app runs or the store is at work. Their files
 * would be lost, so they go first, but not for ever: after a minute an install is stopped,
 * and for an app any moment without an open file is good enough. */
static bool     g_waiting, g_asked;      /* asked: by the user */
static bool     g_drill;                 /* no file is held, the console wants to see a restart */
static bool     g_saving;                /* messages that waited for the card are being saved */
static uint32_t g_wait_since;

static bool may_restart(void)
{
    bool late = g_waiting && (uint32_t)(lz_tick_ms() - g_wait_since) >= lz_storage_wait_ms;
    if(late) lz_as_card_stop();
    return !(late ? lz_card_in_use() : lz_as_busy());
}

/* A restart leaves nothing mounted if it fails: not worth it for one bad file while
 * the rest of the card works. */
static lz_retry_t storage_retry(bool restart)
{
    unsigned held = lz_store_held();
    if(!held && !g_drill && !lz_store_unsaved()) return LZ_RETRY_OK;
    if(!lz_store_file_root()) return LZ_RETRY_FAILED;  /* there was no card at the start */
    if(restart || !lz_store_card_works()) {
        int r = may_restart() ? lz_store_card_again() : -1;
        if(r < 0) {
            if(!g_waiting) g_wait_since = lz_tick_ms();
            g_waiting = true;
            return LZ_RETRY_SOON;
        }
        g_waiting = false;
        if(g_nodes_writing) { g_nodes_writing = false; nodes_mark_dirty(LZ_NODES_SOON_MS); }
        if(!r) return LZ_RETRY_FAILED;
    }
    g_waiting = false;
    g_saving = lz_store_unsaved() != 0;
    if(held & LZ_FILE_NODES) nodes_again();
    if(held & LZ_FILE_THREADS) threads_again();
    if(held & (LZ_FILE_CHANNELS | LZ_FILE_CHATS)) chats_again(held);
    if(held & LZ_FILE_POSITION) { lz_pos_load(false); lz_pos_chan_changed(); }
    if(held & LZ_FILE_IDENTITY) {
        lz_identity_t mine = g_id;
        load_identity();
        if(!(lz_store_held() & LZ_FILE_IDENTITY)) {
            if(g_id_new) lz_svc_set_identity(mine.long_name, mine.short_name);
            else if(g_have_identity) lz_svc_set_identity(g_id.long_name, g_id.short_name);
        }
    }
    if(held & (LZ_FILE_MC_KEY | LZ_FILE_MT_KEY)) lz_backend_keys_again();
    if(g_storage_cb) g_storage_cb();
    if(held && !lz_store_held()) lz_dbg_log(LZ_DBG_SYS, NULL, "store: all files read, saving again");
    lz_svc_ui_later();                    /* no news from the radio: names, looks, the note */
    return lz_store_held() ? LZ_RETRY_FAILED : LZ_RETRY_OK;
}

/* This runs in the middle of a key press: it waits for nobody. */
lz_retry_t lz_svc_storage_retry(void)
{
    if(lz_as_installing(NULL)) return storage_retry(false) == LZ_RETRY_OK ? LZ_RETRY_OK : LZ_RETRY_INSTALLING;
    lz_as_cancel();                       /* a refresh of the list can wait */
    lz_retry_t r = storage_retry(true);
    g_asked = r == LZ_RETRY_SOON;
    return r;
}

bool lz_svc_storage_asked(void) { return g_asked; }
void lz_svc_card_drill(void) { g_drill = g_asked = true; }

/* The user has decided: these start afresh, with what there is in memory. */
bool lz_svc_storage_give_up(unsigned files)
{
    unsigned was = lz_store_held();
    bool ok = lz_store_give_up(files);
    unsigned gone = was & ~lz_store_held();
    if(gone & LZ_FILE_NODES) { g_nodes_writing = false; nodes_mark_dirty(0); }
    if(gone & LZ_FILE_THREADS) threads_save_now();
    if(gone & (LZ_FILE_CHANNELS | LZ_FILE_CHATS)) chats_again(gone);
    if(gone & LZ_FILE_POSITION) lz_pos_load(false);
    if((gone & LZ_FILE_IDENTITY) && g_have_identity) lz_svc_set_identity(g_id.long_name, g_id.short_name);
    if(gone & (LZ_FILE_MC_KEY | LZ_FILE_MT_KEY)) lz_backend_keys_again();
    mark_dirty_now();
    return ok;
}

static void storage_poll(void)
{
    int st = lz_store_card_state();
    if(st != g_card_state) { g_card_state = st; lz_svc_ui_later(); }     /* the note changes */
    if(g_saving) {
        if(lz_store_save_unsaved()) return;                         /* one message per pass */
        g_saving = false;
        if(g_threads_dirty) threads_save_now();                     /* it could not be saved either */
        lz_svc_ui_later();
    }
    if(!(lz_store_held() || g_drill || lz_store_unsaved()) || !lz_store_file_root()) {
        g_retry_gap = 0;
        g_waiting = g_asked = g_drill = false;
        return;
    }
    if(!g_retry_gap) { g_retry_gap = lz_storage_first_ms; g_retry_at = lz_tick_ms() + g_retry_gap; }
    if(!g_asked && !save_due(g_retry_at)) return;
    if(g_waiting && !may_restart()) return;
    lz_retry_t r = storage_retry(g_asked);
    if(r == LZ_RETRY_SOON) return;
    if(g_asked) lz_svc_ui_later();        /* the screen says that it is still to come */
    g_asked = false;
    if(r == LZ_RETRY_OK) g_drill = false;
    uint32_t most = lz_store_card_works() ? 600000 : 120000;
    g_retry_gap = g_wait_chat ? lz_storage_first_ms : g_retry_gap * 2 < most ? g_retry_gap * 2 : most;
    g_retry_at = lz_tick_ms() + g_retry_gap;
}

bool lz_svc_card_missing(void) { return lz_store_held() && !lz_store_file_root(); }

const char *lz_svc_storage_note(void)
{
    if(lz_store_card_state() == LZ_CARD_OTHER) return "Different SD card. Restart to use it";
    if(lz_svc_card_missing()) return "SD card missing. Insert it and restart";
    if(lz_store_held()) return "SD card trouble. See the end of Settings";
    if(lz_store_unsaved()) return "SD card trouble: new messages not saved";
    if(lz_store_aside_note(false)) return "A damaged file was found and kept";
    return NULL;
}

void lz_svc_init_core(const char *datadir, bool seed_demo)
{
    /* Node DB (45 KB) lives in PSRAM on the T-Deck to keep internal DRAM free for
     * WiFi/BLE; the sim falls back to the heap. Allocated once, before any use. */
    if(!g_nodes) {
#ifdef LZ_TARGET_TDECK
        g_nodes = (lz_node_rt *)heap_caps_calloc(LZ_MAX_NODES, sizeof(lz_node_rt),
                                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#endif
        if(!g_nodes) g_nodes = (lz_node_rt *)calloc(LZ_MAX_NODES, sizeof(lz_node_rt));
    }

#ifndef LZ_TARGET_TDECK
    lz_svc_seed_random();                 /* the device has done it in setup() */
#endif
    lz_store_init(datadir);
    g_nodes_dirty = g_nodes_writing = g_threads_dirty = false;

    g_have_identity = g_id_new = false;
    g_retry_gap = 0;
    g_wait_chat = g_waiting = g_asked = g_drill = g_saving = false;
    for(int i = 0; i < 3; i++) {
        if(i) lz_store_card_again();
        load_identity();                  /* absent -> UI shows onboarding first */
        g_node_count = lz_store_load_nodes(g_nodes, LZ_MAX_NODES);
        g_thread_count = lz_store_load_threads(g_threads, LZ_MAX_THREADS);
        g_left_n = 0;
        g_open = NULL;
        lz_chan_load();
        lz_pos_load(true);
        chats_load();
        if(!lz_store_held() || !lz_store_file_root()) break;
    }
    g_threads_saved_n = g_thread_count;
    g_newest = 0;
    for(int i = 0; i < g_thread_count; i++) if(g_threads[i].last_ts > g_newest) g_newest = g_threads[i].last_ts;
    for(int i = 0; i < g_node_count; i++) if(g_nodes[i].last_heard > g_newest) g_newest = g_nodes[i].last_heard;
    lz_tk_start(g_newest);

    /* always have self in the table */
    if(!find_node(g_id.num)) {
        lz_node_rt *me = ensure_node(g_id.num, g_id.id, LZ_NET_MT);
        snprintf(me->name, sizeof me->name, "%s", g_id.long_name);
        snprintf(me->shortcode, sizeof me->shortcode, "%s", g_id.short_name);
    }

    if(seed_demo && g_thread_count == 0 && !lz_store_held()) lz_seed_demo();
    lz_svc_chan_changed();
    lz_svc_channel_thread();              /* LongFast always present, even on a clean device */
    if(LZ_MESHCORE_ENABLED) lz_svc_mc_channel_thread();   /* MeshCore Public always in Channels too */
    memset(g_delivery, 0, sizeof g_delivery);
    g_moved_at = 0;
    g_history_i = 0;
    g_radio_up = false;
    g_open = NULL;
    g_tail_count = 0;
    reorder_threads();
    g_mc_event_seq = 0;
    g_mc_nodes_rev = 0;
    g_mc_messages_rev = 0;
    g_mc_events_enabled = false;
    snprintf(g_mc_event_types, sizeof g_mc_event_types, "none");
    g_mc_event_head = 0;
    g_mc_event_count = 0;
}

void lz_svc_init_radio(void)
{
    if(g_radio_up) return;
    g_radio_up = true;
    lz_backend_init();
}

void lz_svc_init(const char *datadir, bool seed_demo)
{
    lz_svc_init_core(datadir, seed_demo);
    while(lz_svc_init_history_step()) {}
    lz_svc_init_radio();
}

void lz_svc_loop(void)
{
    LZ_STAGE(RADIO);
    lz_backend_loop();
    age_sent_status();        /* SENDING -> FAILED after the ack timeout */
    lz_trace_loop();
    LZ_STAGE_END(RADIO);
    LZ_STAGE(CARD);
    threads_flush();
    nodes_flush();            /* a few lines of nodes.db per call */
    LZ_STAGE_END(CARD);
    lz_tk_poll();
    storage_poll();
    lz_gps_poll();
    lz_pos_poll();
}

void lz_svc_radio_stats(lz_radio_stats_t *out) { lz_backend_stats(out); }

/* seed helpers used by mesh_seed.c */
lz_node_rt *lz_seed_node(uint32_t num, const char *id, lz_net_t net, const char *name,
                         const char *sc, const char *role, float snr, int batt,
                         const char *hw, const char *dist, uint32_t ago_s, bool contact)
{
    lz_node_rt *n = ensure_node(num, id, net);
    snprintf(n->name, sizeof n->name, "%s", name);
    snprintf(n->shortcode, sizeof n->shortcode, "%s", sc);
    snprintf(n->role, sizeof n->role, "%s", role);
    n->snr = snr; n->batt = batt;
    snprintf(n->hw, sizeof n->hw, "%s", hw);
    snprintf(n->dist, sizeof n->dist, "%s", dist);
    n->last_heard = now_epoch() - ago_s;
    n->contact = contact;
    return n;
}

void lz_seed_thread(lz_node_rt *n, const char *path, const char *last, uint32_t ago_s,
                    int unread, const lz_msg_rt *history, int hist_n)
{
    lz_thread_rt *t = ensure_thread(n);
    if(!t) return;
    snprintf(t->path, sizeof t->path, "%s", path);
    uint32_t base = now_epoch() - ago_s;
    for(int i = 0; i < hist_n; i++) {
        lz_msg_rt m = history[i];
        m.ts = base - (hist_n - 1 - i) * 60;
        lz_store_append(t->addr, &m);
    }
    touch_thread_meta(t, last, base, false);
    t->unread = unread;
    lz_store_save_threads(g_threads, g_thread_count);
    lz_store_save_nodes(g_nodes, g_node_count);
}
