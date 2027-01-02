/**
 * LimitlezzOS mesh service — the real data layer behind the UI.
 *
 * One API, two backends:
 *   backend_sx1262.cpp  — real Meshtastic over SX1262/RadioLib (T-Deck)
 *   backend_sim.c       — simulated radio for the desktop simulator
 *
 * Spec mapping: Messaging service (§4.3), inbox data model (phase 1.6),
 * message history kept across network toggles (§6.5), plain-language
 * last-heard (§6.3). MeshCore + TDM arbiter arrive in Stage 2 behind this
 * same interface.
 */
#ifndef LZ_MESH_H
#define LZ_MESH_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "../ui/data.h"   /* lz_net_t */

#ifdef __cplusplus
extern "C" {
#endif

#define LZ_MAX_NODES    250    /* matches the official Meshtastic device-ui (MUI) */
#define LZ_MAX_THREADS  48
#define LZ_TAIL_MAX     32
#define LZ_TEXT_MAX     200
#define LZ_MAX_LOCAL_APPS 32
#define LZ_MAX_LOCAL_APP_ISSUES 8
#define LZ_LOCAL_APP_BODY_MAX 360
#define LZ_LOCAL_APP_ENTRY_MAX 1024u
#define LZ_LOCAL_APP_RUNTIME_BUDGET_BYTES 704u
#define LZ_LOCAL_APP_DATA_QUOTA_BYTES (64u * 1024u)
#define LZ_LOCAL_APP_ACTION_MAX 2
#define LZ_LOCAL_APP_ACTION_EFFECT_MAX 32
#define LZ_LOCAL_APP_ACTION_BODY_MAX 192
#define LZ_FEEDBACK_SOURCE_MAX 24
#define LZ_FEEDBACK_TITLE_MAX 32
#define LZ_FEEDBACK_BODY_MAX 96
#define LZ_OTA_MANIFEST_SCHEMA "limitlezz.ota_manifest.v1"
#define LZ_OTA_BOARD_TDECK "tdeck"
#define LZ_OTA_SLOT_MAX_BYTES 0x500000u
#define LZ_SECURITY_PIN_MIN 4
#define LZ_SECURITY_PIN_MAX 12
#define LZ_SECURITY_KDF_ROUNDS 2048u

#define LZ_APP_PERM_DISPLAY       0x0001u
#define LZ_APP_PERM_INPUT         0x0002u
#define LZ_APP_PERM_STORAGE       0x0004u
#define LZ_APP_PERM_MESH_READ     0x0008u
#define LZ_APP_PERM_MESH_SEND     0x0010u
#define LZ_APP_PERM_SYSTEM_TIME   0x0020u
#define LZ_APP_PERM_BATTERY       0x0040u
#define LZ_APP_PERM_NOTIFICATIONS 0x0080u
#define LZ_APP_PERM_NETWORK_WIFI  0x0100u

enum {
    LZ_APP_SOURCE_OFFICIAL = 0,
    LZ_APP_SOURCE_COMMUNITY = 1,
    LZ_APP_SOURCE_LOCAL_ONLY = 2,
    LZ_APP_SOURCE_COUNT = 3,
    LZ_APP_SOURCE_UNKNOWN = 255,     /* of an installed app only: the note about it cannot be read */
};

static inline int lz_app_source_clamp(int source)
{
    return (source >= 0 && source < LZ_APP_SOURCE_COUNT) ? source : LZ_APP_SOURCE_OFFICIAL;
}

static inline const char *lz_app_source_label(int source)
{
    if(source == LZ_APP_SOURCE_UNKNOWN) return "Unknown";
    switch(lz_app_source_clamp(source)) {
        case LZ_APP_SOURCE_COMMUNITY: return "Community";
        case LZ_APP_SOURCE_LOCAL_ONLY: return "Local only";
        default: return "Official";
    }
}

/* MeshCore (2nd RF profile, TDM with Meshtastic) is built but not receive-ready,
 * so it's shown as "Coming soon" / grayed for the Alpha. Default off; a dev/sim
 * build can enable the V0.6 work with -DLZ_MESHCORE_ENABLED=1. */
#ifndef LZ_MESHCORE_ENABLED
#define LZ_MESHCORE_ENABLED 0
#endif

enum {
    LZ_AIRTIME_MT_FIRST = 0,   /* 60/40: keeps LongFast's slower airtime favored */
    LZ_AIRTIME_BALANCED = 1,   /* 50/50 */
    LZ_AIRTIME_MC_FIRST = 2,   /* 40/60 */
    LZ_AIRTIME_COUNT = 3,
    LZ_AIRTIME_DEFAULT = LZ_AIRTIME_MT_FIRST
};

static inline int lz_airtime_mode_clamp(int mode)
{
    return (mode >= 0 && mode < LZ_AIRTIME_COUNT) ? mode : LZ_AIRTIME_DEFAULT;
}

static inline const char *lz_airtime_mode_label(int mode)
{
    switch(lz_airtime_mode_clamp(mode)) {
        case LZ_AIRTIME_BALANCED: return "Balanced";
        case LZ_AIRTIME_MC_FIRST: return "MeshCore first";
        default: return "Meshtastic first";
    }
}

static inline void lz_airtime_split_pct(int mode, int *mt_pct, int *mc_pct)
{
    int mt = 60, mc = 40;
    switch(lz_airtime_mode_clamp(mode)) {
        case LZ_AIRTIME_BALANCED: mt = 50; mc = 50; break;
        case LZ_AIRTIME_MC_FIRST: mt = 40; mc = 60; break;
        default: break;
    }
    if(mt_pct) *mt_pct = mt;
    if(mc_pct) *mc_pct = mc;
}

typedef struct {
    bool     has_battery;
    int      battery_pct;
    bool     has_voltage;
    float    voltage;
    bool     has_uptime;
    uint32_t uptime_s;
    bool     has_temperature;
    float    temperature_c;
    bool     has_humidity;
    float    humidity_pct;
    bool     has_pressure;
    float    pressure_hpa;
} lz_node_telemetry_t;

#define LZ_NODE_POS_VALID   0x01u
#define LZ_NODE_POS_ALT     0x02u
#define LZ_NODE_POS_PREC    0x04u
#define LZ_NODE_TEL_VOLT    0x01u
#define LZ_NODE_TEL_TEMP    0x02u
#define LZ_NODE_TEL_HUM     0x04u
#define LZ_NODE_TEL_PRESS   0x08u
#define LZ_NODE_TEL_UPTIME  0x10u
#define LZ_NODE_DB_SCHEMA_VERSION 2u

typedef struct {
    uint32_t num;                /* node number (low 32 of MAC on Meshtastic) */
    char     id[16];             /* "!7c3af1d0" / "MC-4f8e" */
    char     name[28];
    char     shortcode[8];
    lz_net_t net;
    char     role[12];           /* Client / Router / Repeater / Chat / Sensor / Room */
    float    snr;                /* NAN = unknown */
    int      batt;               /* -1 = unknown */
    char     hw[16];
    char     dist[12];           /* "4.2 km" or "-" */
    uint32_t last_heard;         /* epoch seconds */
    bool     contact;            /* purposely added by the user */
    uint8_t  pubkey[32];         /* Meshtastic X25519 public key (PKI DMs) */
    bool     has_key;            /* pubkey known (learned from NodeInfo this session) */
    uint8_t  pos_flags;          /* LZ_NODE_POS_* */
    int32_t  lat_i, lon_i;       /* Meshtastic degrees * 1e7 */
    int32_t  alt_m;              /* meters, if LZ_NODE_POS_ALT */
    uint32_t pos_time;           /* GPS epoch/timestamp if sent */
    uint8_t  precision_bits;
    uint8_t  telem_flags;        /* LZ_NODE_TEL_* */
    uint16_t voltage_mv;
    int16_t  temp_c10;
    uint16_t humidity10;
    uint16_t pressure10;
    uint32_t uptime_s;
    uint32_t chan;               /* private channel its last NodeInfo came on, or the only one we know it from; 0 = none */
    bool     pub;                /* also heard on the public channel */
} lz_node_rt;

#define LZ_BROADCAST 0xFFFFFFFFu     /* Meshtastic broadcast addr (primary channel) */
#define LZ_MSG_RETRY_MAX 2           /* automatic repeats of a DM without an answer */

typedef struct {
    char     addr[16];           /* node id string; also the log file key */
    char     name[28];
    lz_net_t net;
    uint32_t node_num;           /* LZ_BROADCAST for the broadcast channel */
    char     last_text[72];
    uint32_t last_ts;
    int      unread;
    char     path[12];           /* "2 hops" / "direct" / "broadcast" */
    bool     messageable;
    bool     is_channel;         /* true = broadcast channel (e.g. LongFast) */
    bool     muted;              /* silenced: no notification / unread badge (v0.44) */
    bool     left;               /* private channel the user has left: not in the list any more */
    uint32_t chan;               /* private Meshtastic channel (mt_channel_t.id), 0 = none. Its
                                  * node_num is 0: whoever overlooks this field sends to nobody */
} lz_thread_rt;

/* delivery status for our own DMs */
enum { LZ_MSG_NONE = 0, LZ_MSG_SENDING, LZ_MSG_DELIVERED, LZ_MSG_FAILED };
enum {
    LZ_FAIL_NONE = 0,
    LZ_FAIL_RADIO_SEND,
    LZ_FAIL_ACK_TIMEOUT,
    LZ_FAIL_RETRY_LIMIT,
    LZ_FAIL_REFUSED              /* the receiver could not decrypt it */
};

typedef struct {
    bool     self;
    uint32_t ts;
    char     text[LZ_TEXT_MAX];
    uint8_t  retries;            /* automatic repeats after the first send */
    uint8_t  fail_reason;        /* LZ_FAIL_* when status == LZ_MSG_FAILED */
    uint8_t  status;             /* LZ_MSG_* — sent DMs only */
    uint32_t pkt_id;             /* packet id, to match the ROUTING ack */
    uint32_t sent_ms;            /* lz_tick_ms() at send, for ack timeout */
} lz_msg_rt;

/* Who an app came from. Kept next to its folder, never inside, so a package can't
 * claim to be somebody else's (store.c, apps/.from-<id>). */
typedef struct {
    uint8_t source;              /* LZ_APP_SOURCE_*; LOCAL_ONLY = copied by hand */
    uint8_t key[16];             /* start of the SHA-256 of the key that signed it */
} lz_app_origin_t;

typedef struct { char id[24], name[32]; } lz_kept_data_t;       /* data of a removed app */

typedef struct {
    char id[24];                 /* manifest id, safe filename token */
    char name[32];
    char version[16];
    char author[28];
    char summary[72];
    char entry[48];              /* relative script entrypoint */
    char api_version[12];        /* SDK compatibility gate */
    char icon[20];               /* symbolic icon token, mapped by UI */
    char path[112];              /* package directory */
    uint16_t permissions;         /* LZ_APP_PERM_* declared by manifest */
    int  hue;                    /* tile hue, -1 = neutral */
    lz_app_origin_t from;
} lz_local_app_t;

/* palette color name -> canonical hue for lq_tile_for_hue(); -1 = neutral (slate/glass), -2 = unknown name */
int  lz_app_color_hue(const char *name);

typedef struct {
    char package[32];            /* folder name, safe for diagnostics only */
    char reason[48];             /* short plain-language rejection reason */
    char path[112];              /* package directory */
} lz_local_app_issue_t;

typedef struct {
    char label[24];              /* app-provided foreground control label */
    char status[48];             /* bounded status shown after activation */
    char effect[LZ_LOCAL_APP_ACTION_EFFECT_MAX]; /* optional safe SDK effect */
    char body[LZ_LOCAL_APP_ACTION_BODY_MAX];
} lz_local_app_action_t;

typedef struct {
    char title[32];              /* app-provided display title */
    char body[LZ_LOCAL_APP_BODY_MAX];
    char status[64];             /* short runtime/sandbox state */
    char data_path[112];         /* prepared only when storage is declared */
    char error[48];              /* launch blocked reason, if any */
    char fault[64];              /* bounded launch/action fault snapshot */
    uint32_t data_used_bytes;
    uint32_t data_quota_bytes;
    uint32_t entry_source_bytes;
    uint32_t runtime_used_bytes;  /* app-controlled resident text/action state */
    uint32_t runtime_budget_bytes;
    uint16_t permissions;         /* manifest permissions captured at launch */
    bool entry_loaded;
    bool scripted;                /* API 0.2: the entry is a program, run by app_rt */
    bool storage_ready;
    uint8_t action_count;
    uint8_t action_last;         /* 1-based selected action, 0 = none */
    lz_local_app_action_t actions[LZ_LOCAL_APP_ACTION_MAX];
} lz_local_app_session_t;

typedef struct {
    bool found;
    bool valid;
    char source[112];            /* cached manifest file path */
    char error[48];              /* plain-language rejection reason */
    char version[24];
    char channel[16];
    char board[16];
    char firmware_url[128];
    char sha256[65];
    uint32_t size_bytes;
    char min_version[24];
    char notes_url[96];
} lz_ota_manifest_t;

typedef struct {
    bool configured;             /* a device PIN verifier exists */
    bool valid;                  /* false = security.cfg is corrupt/unsupported */
    uint32_t rounds;             /* verifier KDF work factor */
    char salt[17];               /* hex salt, diagnostics only */
    char error[48];              /* unset / corrupt reason */
} lz_security_status_t;

/* ---- lifecycle ---- */
void lz_svc_init(const char *datadir, bool seed_demo);  /* datadir NULL = RAM only */
/* the same in steps, for a boot that keeps the UI running */
void lz_svc_init_core(const char *datadir, bool seed_demo);
bool lz_svc_init_history_step(void);      /* one chat per call; false = done */
void lz_svc_init_radio(void);
void lz_svc_loop(void);                                 /* pump backend + timers   */
void lz_svc_set_dirty_cb(void (*cb)(void));             /* draws the screen; run by lz_svc_ui_poll */
/* once per loop: draw if owed. After a key or a touch only what the user did is
 * drawn, while a list moves or a finger is down nothing: it follows once that ends */
enum { LZ_UI_IDLE, LZ_UI_INPUT, LZ_UI_MOVES };
bool lz_svc_ui_poll(int busy);
void lz_svc_ui_later(void);                             /* something else changed: rebuild the screen like that */
bool lz_svc_ui_news(void);                              /* for the dirty callback: this is only news from the radio,
                                                         * which the screen may not even show */
void lz_svc_ui_drawn(void);                             /* the UI just rebuilt itself: nothing owed */
void lz_svc_flush(void);                                /* write delayed saves now (before a reboot) */
void lz_svc_set_appfs_root(const char *root);           /* optional FAT appfs mount */
const char *lz_svc_file_root(void);                     /* read-only Files browser root */
int  lz_svc_file_roots(const char **out, int cap);      /* SD/local + appfs roots */
int  lz_svc_scan_apps(lz_local_app_t *out, int cap);    /* SD/appfs local manifests (cached) */
void lz_svc_apps_rescan(void);                          /* next scan reads the card again */
int  lz_svc_scan_app_issues(lz_local_app_issue_t *out, int cap); /* rejected manifests */
bool lz_svc_prepare_app_data(const lz_local_app_t *app, char *path_out, int path_cap,
                             char *err, int err_cap);   /* scoped app data dir */
bool lz_svc_app_data_usage(const lz_local_app_t *app, uint32_t *used, uint32_t *quota,
                           char *err, int err_cap);
bool lz_svc_clear_app_data(const lz_local_app_t *app, char *err, int err_cap);
bool lz_svc_uninstall_local_app(const lz_local_app_t *app, bool keep_data,
                                char *err, int err_cap);
int  lz_svc_kept_data(lz_kept_data_t *out, int cap);    /* what "remove, keep data" left (cached) */
bool lz_svc_delete_kept_data(const char *id, char *err, int err_cap);
bool lz_svc_start_local_app(const lz_local_app_t *app, lz_local_app_session_t *out);
bool lz_svc_local_app_action(lz_local_app_session_t *session, int idx);
void lz_svc_stop_local_app(lz_local_app_session_t *session);
uint32_t lz_local_app_runtime_used(const lz_local_app_session_t *session);
void lz_local_app_runtime_refresh(lz_local_app_session_t *session);
bool lz_local_app_runtime_within_budget(lz_local_app_session_t *session);

/* ---- feedback / app notifications ----
 * Minimal V0.95 service boundary: local apps can request user-visible feedback
 * without owning LED, buzzer, keyboard backlight, or future DND policy. */
typedef struct {
    uint32_t request_count;
    uint32_t last_ms;
    char     last_source[LZ_FEEDBACK_SOURCE_MAX];
    char     last_title[LZ_FEEDBACK_TITLE_MAX];
    char     last_body[LZ_FEEDBACK_BODY_MAX];
} lz_feedback_status_t;

bool lz_svc_feedback_notify(const char *source, const char *title, const char *body);
void lz_svc_feedback_status(lz_feedback_status_t *out);
int  lz_svc_feedback_diag(char *buf, int n);
int  lz_svc_feedback_selftest(char *buf, int n);
bool lz_svc_ota_manifest_status(lz_ota_manifest_t *out);
int  lz_svc_ota_manifest_selftest(char *buf, int n);
bool lz_svc_security_status(lz_security_status_t *out);
bool lz_svc_security_set_pin(const char *pin, char *err, int err_cap);
bool lz_svc_security_check_pin(const char *pin);
bool lz_svc_security_clear_pin(const char *pin, char *err, int err_cap);
int  lz_svc_security_selftest(char *buf, int n);

/* ---- nodes ---- */
int  lz_svc_nodes(const lz_node_rt **out);              /* all heard nodes */
lz_node_rt *lz_svc_node_by_name(const char *name);
lz_node_rt *lz_svc_node_by_shortcode(const char *sc);  /* for channel long-press DM */
lz_node_rt *lz_svc_node_by_num(uint32_t num);          /* node for a DM thread */
void lz_svc_add_contact(lz_node_rt *n);
void lz_svc_remove_contact(lz_node_rt *n);
bool lz_node_messageable(const lz_node_rt *n);          /* people, not infrastructure */
int  lz_svc_node_count(lz_net_t net);
bool lz_svc_mc_forget(const uint8_t pub[32]);           /* the MeshCore node with this key is not in the list any more, until it is heard again */
const char *lz_svc_mt_role_label(int role);
const char *lz_svc_mt_hw_label(int hw);

/* ---- threads / messages ----
 * Storage is stable: thread/node pointers never move, so the UI can hold a
 * pointer to an open conversation. Display order (newest-first) is a separate
 * index, read via lz_svc_thread_at(). */
int  lz_svc_thread_count_all(void);
lz_thread_rt *lz_svc_top_unread(void);    /* most recent unread (lock-screen notification) */
int  lz_svc_unread_count(void);           /* number of conversations with unread (muted excluded) */
int  lz_svc_unread_total(void);           /* total unread messages across chats (muted excluded) */
void lz_svc_toggle_mute(lz_thread_rt *t); /* silence/unsilence a chat (no notify, no badge) */
lz_thread_rt *lz_svc_thread_at(int display_idx);        /* newest-first */
lz_thread_rt *lz_svc_thread_for_node(lz_node_rt *n);    /* find or create */
lz_thread_rt *lz_svc_channel_thread(void);              /* LongFast broadcast channel */
/* private Meshtastic channels: the chats that go with mt_channels.c */
lz_thread_rt *lz_svc_chan_thread(uint32_t id);          /* NULL = no such chat */
void lz_svc_pos_moved(void);                            /* our own position changed: distances on the screen */
int  lz_svc_mt_online(void);                            /* Meshtastic nodes heard in the last 2 hours, with us */
bool lz_svc_save_due(uint32_t due_ms);                  /* time to write a file nobody waits for: not while the user moves something */
void lz_svc_chan_changed(void);                         /* the table changed: every channel has a chat */
int  lz_svc_chan_left(uint32_t id, bool left);          /* 1 = done, 0 = no such chat, -1 = cannot be saved */
void lz_svc_random(uint8_t *out, int n);                /* for keys: hash it, do not use it as it is */
void lz_svc_open_thread(lz_thread_rt *t);               /* load tail, clear unread */
int  lz_svc_tail(const lz_msg_rt **out);                /* tail of the open thread */
unsigned lz_svc_tail_gone(void);                        /* how many made room at its start since boot */
int  lz_svc_heard_count(const lz_thread_rt *t);   /* relays heard for our last send in t; -1 = none tracked */
int  lz_svc_heard_selftest(char *buf, int n);     /* 0 = ok */
bool lz_svc_send_text(lz_thread_rt *t, const char *text);
void lz_svc_seed_random(void);                /* device: first of all in setup(), before ADC, Wi-Fi and Bluetooth */
uint32_t lz_svc_packet_id(void);              /* a new Meshtastic packet id: random, never 0 */
bool lz_svc_resend(int tail_idx);     /* retry a failed sent DM (long-press) */
const char *lz_svc_delivery_fail_label(uint8_t reason);
int  lz_svc_delivery_diag(char *buf, int n);  /* serial: pending DM ACK state */

/* MeshCore companion v0: line-oriented snapshot/send surface for USB smoke and
 * future external bridge work. This is not an external app compatibility claim. */
int  lz_svc_mc_companion_hello(char *buf, int n);
int  lz_svc_mc_companion_status(char *buf, int n);
int  lz_svc_mc_companion_nodes(char *buf, int n);
int  lz_svc_mc_companion_threads(char *buf, int n);
bool lz_svc_mc_companion_send_public(const char *text);
bool lz_svc_mc_companion_send_dm(const char *name, const char *text);
int  lz_svc_mc_companion_handle_line(const char *line, char *buf, int n, bool *exit_mode);
int  lz_svc_mc_companion_drain_events(char *buf, int n);
int  lz_svc_mc_companion_selftest(char *buf, int n);

/* ---- radio stats (airtime accounting) ---- */
typedef struct { uint32_t tx_count, rx_count; float util_pct; } lz_radio_stats_t;
void lz_svc_radio_stats(lz_radio_stats_t *out);

/* ---- identity ---- */
typedef struct { uint32_t num; char id[16]; char long_name[24]; char short_name[6]; } lz_identity_t;
const lz_identity_t *lz_svc_identity(void);
bool lz_svc_needs_onboarding(void);                       /* no saved identity yet */
void lz_svc_set_identity(const char *long_name, const char *short_name);
void lz_svc_set_node_num(uint32_t num);                   /* real node id (from MAC); call before init */

/* ---- persisted user settings ---- */
#define LZ_SETTINGS_SCHEMA_VERSION 5   /* v5 adds look, and mc_path, mt_preset and mt_slot at the end, which older firmware skips; v4 app_source; loads v1-v4 */

typedef struct {
    bool net_mt, net_mc;
    int  airtime;
    int  tx;
    bool gps;
    int  bright;
    int  timeout;
    int  kb_light;
    int  tz_idx;
    bool clock24;
    bool save;
    bool developer;
    int  app_source;
    int  look;                   /* 0 Glass, 1 Solid, 2 Outdoor (lq_look_t) */
    int  mc_path;                /* MeshCore path IDs of 1, 2 or 3 bytes: 0-2, its path.hash.mode */
    int  mt_preset, mt_slot;     /* Meshtastic: as in lz_mt_radio_set() */
} lz_user_settings_t;

void lz_store_save_settings(const lz_user_settings_t *s);
bool lz_store_load_settings(lz_user_settings_t *s);
bool lz_store_settings_selftest(char *err, int err_cap);
/* Files that are saved as a whole. One that is there but could not be read is
 * held: nothing is saved over it until it was read again. */
enum { LZ_FILE_SETTINGS = 1, LZ_FILE_IDENTITY = 2, LZ_FILE_MC_KEY = 4, LZ_FILE_MT_KEY = 8,
       LZ_FILE_THREADS = 16, LZ_FILE_NODES = 32, LZ_FILE_HOME = 64,
       LZ_FILE_CHANNELS = 128, LZ_FILE_CHATS = 256, LZ_FILE_POSITION = 512 };
unsigned lz_store_held(void);
void lz_store_hold(unsigned file, bool on, const char *name);
void lz_store_damaged(unsigned file, const char *name);    /* the next save keeps it as <name>.bad */
bool lz_store_aside_note(bool clear);                      /* a damaged file was found since the start */
const char *lz_store_file_name(unsigned file);
/* The user gives up on held files: renamed to <name>.bad, never deleted. Without a
 * card at the start: new name and keys may be made. false = could not be renamed */
bool lz_store_give_up(unsigned files);
/* Start the card again. 1 = it works, 0 = it does not answer, -1 = files are open: nothing was done */
int  lz_store_card_again(void);
bool lz_store_card_works(void);
/* Messages that the card has not taken wait in memory. How many? Save or try one more
 * of them: false = each was tried, those that are left are still refused */
int  lz_store_unsaved(void);
bool lz_store_save_unsaved(void);
/* Whoever keeps a file open longer than one call on the loop task: no restart of the
 * card between these two. False = it is being started right now, open nothing. Any task. */
bool lz_card_use(void);
void lz_card_done(void);
bool lz_card_in_use(void);                                 /* right now: it may be otherwise a moment later */
/* What is at `path`? A card that fails is not "nothing": who deletes, replaces or starts
 * afresh asks here. `size` of a file, may be NULL */
enum { LZ_AT_ERROR = -1, LZ_AT_NOTHING, LZ_AT_FILE, LZ_AT_DIR };
int  lz_store_look(const char *path, uint32_t *size);
/* from the platform (sd_bus.cpp, or sim/card_fault.c) */
enum { LZ_CARD_OK, LZ_CARD_GONE, LZ_CARD_OTHER /* not the one from the start: left alone */ };
int  lz_store_card_state(void);
bool lz_store_card_restart(void);
unsigned lz_on_card_flash_load(void);                      /* which of name and keys are on a card, in flash */
void lz_on_card_flash_save(unsigned files);
/* "Try again": start the card again, read held files again, and bring in what changed
 * meanwhile. SOON: an app or the store is at the card, it is done when that has ended.
 * INSTALLING: an app is being installed, so the card was not started again. */
typedef enum { LZ_RETRY_FAILED, LZ_RETRY_OK, LZ_RETRY_SOON, LZ_RETRY_INSTALLING } lz_retry_t;
lz_retry_t lz_svc_storage_retry(void);
bool lz_svc_storage_asked(void);                           /* that "soon" is still to come */
void lz_svc_card_drill(void);                              /* the same although nothing is wrong, for tests */
bool lz_svc_storage_give_up(unsigned files);               /* lz_store_give_up(), then start these afresh */
bool lz_svc_card_missing(void);                            /* name and keys are on a card, and there is none */
void lz_svc_chat_closed(void);                             /* no screen shows a chat, or leads back to one */
void lz_svc_set_storage_cb(void (*cb)(void));              /* the UI's share of that */
const char *lz_svc_storage_note(void);                     /* one line for the user, NULL = all well */
void lz_backend_keys_again(void);                          /* the backend's: load held keys */
/* a small file next to settings.cfg, replaced as a whole or not at all */
enum { LZ_STORE_NO_FILE = -1, LZ_STORE_UNREADABLE = -2 /* no storage, or it failed */ };
bool lz_store_save_file(const char *name, const char *buf, int len);
int  lz_store_load_file(const char *name, char *buf, int cap);   /* bytes read, or LZ_STORE_* */
/* the last app scan really read this storage (SD card, or appfs), so an app
 * missing from it is gone and not just unmounted */
bool lz_store_apps_known(bool appfs);
const char *lz_store_appfs_root(void);
bool lz_store_nodes_selftest(char *err, int err_cap);

/* ---- time ---- */
typedef enum {
    LZ_TIME_UNSET,
    LZ_TIME_MESH,                                         /* two nodes said so: good enough to show, not to pass on */
    LZ_TIME_WIFI, LZ_TIME_PHONE, LZ_TIME_MANUAL           /* trusted: the mesh cannot change it any more */
} lz_time_src_t;
void lz_svc_set_time(uint32_t epoch);                     /* set UTC from Wi-Fi (NTP) */
void lz_svc_set_time_from(uint32_t epoch, lz_time_src_t src);   /* src: a trusted one */
lz_time_src_t lz_svc_time_source(void);
const char *lz_svc_time_source_name(void);                /* "Wi-Fi", "Mesh"...; "Not set" */
bool lz_svc_time_synced(void);                            /* from a trusted source; false while only the mesh gave a time */
bool lz_svc_time_kept(void);                              /* set before the last restart, and by nothing since */
bool lz_svc_time_wants_ntp(void);                         /* not synced, or only kept; never over a time set by hand */
/* a node said what time it is (services/timekeep.h). id: MeshCore key or Meshtastic number, 8 bytes */
void lz_core_on_mesh_time(lz_net_t net, const uint8_t *id, uint32_t epoch);
uint32_t lz_svc_epoch(void);                              /* UTC for one packet we send: never goes back, never the
                                                             mesh's word, but behind until synced (services/timekeep.h) */
void lz_svc_set_tz(int offset_min);                       /* fixed offset, no DST (legacy) */
int  lz_svc_tz(void);                                     /* effective offset incl. DST, min */
/* DST-aware zones: a standard offset + a daylight rule. now_local() and the
 * formatters apply the +1h shift automatically for the current date. */
enum { LZ_DST_NONE = 0, LZ_DST_US = 1, LZ_DST_EU = 2 };
void lz_svc_set_tz_zone(int std_min, int dst_rule, const char *std_ab, const char *dst_ab);
bool lz_svc_dst_active(void);                             /* is DST in effect right now? */
const char *lz_svc_tz_abbrev(void);                       /* "EST"/"EDT" for the current date */
void lz_svc_set_clock24(bool on);                         /* 24-hour vs 12-hour (AM/PM) */
bool lz_svc_clock24(void);
void lz_svc_set_clock(int y, int mo, int d, int h, int mi);  /* manual set (local) */
void lz_svc_get_clock(int *y, int *mo, int *d, int *h, int *mi);
const char *lz_fmt_now(char *buf, size_t n);              /* current HH:MM, or "--:--" if not set */
const char *lz_fmt_date(char *buf, size_t n);            /* "Friday, Jun 13", or "Time not set" */

/* ---- live system info (real hardware values; the sim uses demo numbers) ---- */
typedef struct {
    int      battery_pct;     /* -1 if unknown */
    float    battery_v;       /* 0 if unknown   */
    bool     charging;
    bool     usb;             /* on USB power   */
    bool     battery_est;     /* battery_pct is an estimate: shown with a ~ */
    int      battery_full_mv; /* measured on this battery; 0 = not yet */
    int      battery_rate;    /* % per hour on USB, measured; 0 = not yet */
    int      cpu_mhz;
    int      ram_used_kb, ram_total_kb;
    int      flash_used_kb, flash_total_kb;
    int      temp_c;          /* -1000 if unknown */
    uint32_t uptime_s;
} lz_sysinfo_t;
void lz_svc_sysinfo(lz_sysinfo_t *out);
void lz_set_sysinfo_cb(void (*cb)(lz_sysinfo_t *out));    /* platform provides real values */

/* ---- formatting helpers ---- */
const char *lz_fmt_ago(uint32_t ts, char *buf, size_t n);   /* "now" "2m" "1h" "3d" */
const char *lz_fmt_hm(uint32_t ts, char *buf, size_t n);    /* "14:23" */

/* ---- internal: core <-> backend contract ---- */
typedef struct {
    uint32_t to, from, id;
    uint8_t  hop_limit, hop_start;
    bool     want_ack;
    bool     want_response;              /* ask the peer's app layer to answer (not an ack) */
    uint16_t portnum;                    /* Meshtastic PortNum, up to 511 */
    uint32_t request_id, reply_id, emoji;
    uint32_t chan;                       /* private channel (mt_channel_t.id), 0 = LongFast. If it is
                                          * gone when this is sent, it is not sent */
    uint8_t  next_hop;                   /* traces only: the neighbour who is to pass it on, 0 = everybody */
    bool     bg;                         /* background: everything else goes first */
    uint8_t  payload[237];
    uint8_t  plen;
} lz_mt_packet_t;

void lz_backend_init(void);
void lz_backend_loop(void);
bool lz_backend_send(lz_mt_packet_t *p);
void lz_backend_stats(lz_radio_stats_t *out);
bool lz_backend_ok(void);            /* radio init succeeded (diagnostics) */
int  lz_backend_begin_state(void);   /* RadioLib begin() return code */
void lz_backend_set_tx_power(int dbm);  /* live TX power change */
void lz_backend_set_mc_path(int mode);  /* MeshCore: repeaters add mode + 1 bytes of their key to our floods */
void lz_backend_set_networks(bool mt, bool mc);  /* drive the TDM schedule */
void lz_backend_set_airtime(int mode);  /* choose the both-networks split */
void lz_backend_request_nodeinfo(uint32_t to);   /* ask a node for its NodeInfo (PKI key) */
void lz_backend_nodeinfo_ping(void);             /* broadcast our NodeInfo now (max once a minute) */
bool lz_backend_mc_advert_now(bool flood);       /* send a MeshCore self-advert (flood/zero-hop) */
void lz_backend_mc_addr(char *buf, int n);       /* our MeshCore address, e.g. "MC-978bbe5f" */
int  lz_backend_mc_peers(char *buf, int n);      /* list MeshCore peers with keys; returns count */
/* MeshCore remote admin (repeaters / room servers): log in, send CLI text, read replies */
bool lz_backend_mc_login(const char *name, const char *password); /* ANON_REQ login; peer by name substring */
bool lz_backend_mc_cli(const char *name, const char *command);     /* TXT_MSG with txt_type CLI_DATA */
int  lz_backend_mc_cli_pop(char *buf, int n);   /* next remote-admin output line; 0 if none */
int  lz_backend_mc_sessions(char *buf, int n);  /* list login sessions; returns count */
/* for the MeshCore app on a phone (phone_mc.c), which names nodes by their key. false = it was
 * not sent. *wait_ms: an answer that has not come until then does not come */
typedef struct { uint32_t khz, bw_hz; uint8_t sf, cr; } lz_mc_radio_t;
typedef struct {
    uint8_t     type, attempt;           /* MC_TXT_TYPE_*; and which repeat this is, from 0 */
    bool        show;                    /* also in our chat with them */
    uint32_t    ts;
    const char *text;
} lz_mc_text_t;
const uint8_t *lz_backend_mc_key(void);  /* our public key, NULL = it could not be read */
void lz_backend_mc_radio(lz_mc_radio_t *out);
bool lz_backend_mc_ready(const uint8_t pub[32]);     /* the secret shared with them is there. false = it is being worked out, ask again */
bool lz_backend_mc_text(const uint8_t pub[32], const lz_mc_text_t *t, uint8_t ack4[4], uint32_t *wait_ms);
bool lz_backend_mc_public_at(uint32_t ts, const char *text);          /* in one packet, with the app's own time */
bool lz_backend_mc_login_to(const uint8_t pub[32], uint32_t since, const char *password, uint32_t *wait_ms);
bool lz_backend_mc_request(const uint8_t pub[32], const uint8_t *data, int len, uint32_t *tag, uint32_t *wait_ms);
/* 0 = a signature is being worked out, the same again in the next pass; -1 = no */
int  lz_backend_mc_self_advert(uint8_t *out, int cap);                /* as it would be sent; its length */
int  lz_backend_mc_import(const uint8_t *frame, int len);             /* somebody's advert: 1 = they are in the list now */
/* Bluetooth is for the app of one network at a time. What is switched off or on with it: see mt_companion.cpp */
typedef enum { LZ_BLE_OFF, LZ_BLE_MT, LZ_BLE_MC } lz_ble_app_t;
lz_ble_app_t lz_ble_app(void);
void lz_ble_set_app(lz_ble_app_t app);
bool lz_ble_connected(void);             /* a paired phone, with either app */
const char *lz_ble_name(lz_ble_app_t app);           /* what a phone sees */
/* companion bridge: USB serial speaks the Meshtastic app protocol when active */
bool lz_mtc_active(void);
void lz_mtc_set_active(bool on);
bool lz_mtc_any_active(void);
void lz_mtc_ble_begin(void);
void lz_mtc_ble_poll(void);
bool lz_mtc_ble_enabled(void);           /* Bluetooth is on, for whichever app */
bool lz_mtc_ble_connected(void);         /* the Meshtastic app is there */
void lz_mtc_ble_set_enabled(bool on);    /* on for the Meshtastic app, or off */
int  lz_mtc_ble_status(char *buf, int n);
uint32_t lz_mtc_pair_pin(void);          /* to be shown while a phone is being paired, else 0 */
bool lz_mtc_pair_wakes(void);            /* false: too many failed, so it does not light up the screen */
void lz_mtc_pair_cancel(void);
int  lz_mtc_ble_phones(void);            /* how many are paired */
bool lz_mtc_ble_forget(void);            /* all of them. Switches Bluetooth off and on if it is on */
int  lz_mtc_ble_selftest(char *buf, int n);

/* MeshCore companion bridge: USB serial speaks the MC0 line protocol when active. */
bool lz_mcc_usb_active(void);
void lz_mcc_usb_set_active(bool on);
void lz_mcc_usb_poll(void);
int  lz_mcc_usb_status(char *buf, int n);
int  lz_mcc_usb_selftest(char *buf, int n);

/* called by backends on radio events */
void lz_core_on_text(uint32_t from, uint32_t to, const char *text, int hops_used, float snr);
void lz_core_on_channel_text(uint32_t chan, uint32_t from, uint32_t to, const char *text, int hops_used, float snr);
void lz_core_on_node_channel(uint32_t from, uint32_t chan, bool nodeinfo);   /* a packet of a known node was opened with the key of this channel */
void lz_core_on_nodeinfo(uint32_t from, const char *id, const char *long_name,
                         const char *short_name, int role, const char *hw, float snr);
void lz_core_on_heard(uint32_t from, float snr);        /* any packet from a node */
void lz_core_on_battery(uint32_t from, int batt);
void lz_core_on_position(uint32_t from, int32_t lat_i, int32_t lon_i,
                         bool has_alt, int32_t alt_m, uint32_t pos_time,
                         uint8_t precision_bits, float snr);
void lz_core_on_telemetry(uint32_t from, const lz_node_telemetry_t *telem, float snr);
void lz_core_on_ack(uint32_t from, uint32_t request_id);
void lz_core_on_tx_failed(uint32_t pkt_id);   /* queued MT message could not be sent */
void lz_core_on_tx_sent(uint32_t pkt_id);     /* it has left the antenna */
void lz_core_on_nak(uint32_t from, uint32_t request_id, bool no_key);   /* received, but they cannot read it */
void lz_core_on_echo(uint32_t pkt_id, uint32_t relay);   /* a neighbour rebroadcast our packet */
/* MeshCore: learn a node from a (signed, unencrypted) ADVERT.
 * adv_type: 1=Chat 2=Repeater 3=Room 4=Sensor */
void lz_core_on_mc_node(const uint8_t *pubkey, const char *name, int adv_type, float snr);
/* MeshCore Public channel + DM ingress -> unified inbox threads */
lz_thread_rt *lz_svc_mc_channel_thread(void);
void lz_core_on_mc_channel_text(const char *sender, const char *text, float snr);
void lz_core_on_mc_channel_self(const char *text, uint32_t pkt_id);      /* our Public send; pkt_id: see lz_core_on_echo(), 0 = it did not go out */
void lz_core_on_mc_dm(const uint8_t *pubkey, const char *name, const char *text, float snr);
void lz_core_on_mc_dm_self(const uint8_t *pubkey, const char *name, const char *text);  /* our DM send */
/* Meshtastic PKI: learn a node's X25519 public key (from its NodeInfo) */
void lz_core_on_pubkey(uint32_t from, const uint8_t *pub32);
bool lz_svc_node_pubkey(uint32_t num, uint8_t out32[32]);   /* true if known */

#ifdef __cplusplus
}
#endif

#endif
