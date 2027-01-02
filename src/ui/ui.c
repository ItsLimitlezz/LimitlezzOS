#include "ui.h"
#include "vlist.h"
#include "scroller.h"
#include "ui_debug.h"
#include "lq/lz_emoji.h"
#include "lq/lq.h"
#include "pix/lz_pix.h"
#include "perf/lz_perf.h"
#include "../services/mt_preset.h"
#include "../services/debug_trace.h"
#include "../services/debug_mirror.h"
#include "../services/gps.h"
#include "../services/mt_position.h"
#include <string.h>
#include <stdio.h>

extern uint32_t lz_tick_ms(void);

/* ---- screen timeout / backlight ---- */
static uint32_t g_last_activity;
static bool     g_dimmed;
static bool     g_woken;             /* the light goes on once the screen is right again */
static uint8_t  g_stale;             /* what came while asleep: 1 = news, 2 = rebuild the screen */
static void   (*g_backlight_cb)(int pct);

/* Sleep-after options mirror Settings: 15s / 30s / 1m / 5m / Never */
static const uint32_t TIMEOUT_MS[5] = { 15000, 30000, 60000, 300000, 0 };

void lz_set_backlight_cb(void (*fn)(int pct)) { g_backlight_cb = fn; }

/* the left-roll back gesture requires a firm/repeated left (two within ~550ms)
 * so a gentle accidental nudge at an edge doesn't exit the screen */
static bool confirm_left_back(void)
{
    static uint32_t last;
    static int cnt;
    uint32_t now = lz_tick_ms();
    cnt = (now - last < 550) ? cnt + 1 : 1;
    last = now;
    if(cnt >= 2) { cnt = 0; return true; }
    return false;
}

void lz_apply_brightness(void)
{
    if(g_backlight_cb && !g_dimmed && !g_woken) g_backlight_cb(S.settings.bright);
}

bool lz_is_dimmed(void) { return g_dimmed; }

void lz_note_activity(void)
{
    g_last_activity = lz_tick_ms();
    if(g_dimmed) {                       /* the rest in lz_idle_tick(): this may be inside LVGL */
        lz_dbg_log(LZ_DBG_UI, NULL, "wake on %s", lz_view_name(S.view));
        g_dimmed = false;
        g_woken = true;
    }
}

/* the light is off, and no mirror shows the screen either */
static bool unseen(void) { return g_dimmed && !lz_mirror_on(); }

static bool live(void);
static void catch_up(void)               /* with what came while it was unseen */
{
    if(g_stale == 2 || (!live() && g_stale)) lz_rebuild();
    g_stale = 0;
}
void lz_ui_watched(void) { if(g_dimmed) catch_up(); }

static void light_on(void)
{
    uint32_t t0 = lz_tick_ms();
    g_woken = false;
    catch_up();
    lv_refr_now(NULL);
    if(g_backlight_cb) g_backlight_cb(S.settings.bright);
    lz_dbg_log(LZ_DBG_UI, NULL, "light on (%u ms)", (unsigned)(lz_tick_ms() - t0));
}

void lz_idle_tick(void)
{
    if(g_woken) light_on();
    if(S.view == LZ_V_ONBOARD) return;            /* don't sleep mid-setup */
    uint32_t to = TIMEOUT_MS[S.settings.timeout < 5 ? S.settings.timeout : 1];
    if(to == 0 || g_dimmed) return;               /* "Never" or already asleep */
    if(lz_tick_ms() - g_last_activity < to) return;
    lz_dbg_log(LZ_DBG_UI, NULL, "sleep (idle) on %s", lz_view_name(S.view));
    g_dimmed = true;
    if(g_backlight_cb) g_backlight_cb(0);          /* screen off */
    if(S.view != LZ_V_LOCK) {                      /* lock so a key wakes to lock */
        S.nav_depth = 0;
        S.view = LZ_V_LOCK;
        S.focus = 0;
        lz_rebuild();
    }
}

lz_state_t S;

/* push the network enable toggles to the radio backend's TDM scheduler:
 * both on -> configured split, one on -> 100%, neither -> idle */
void lz_apply_networks(void) { lz_backend_set_networks(S.net_mt, S.net_mc); }

static lv_obj_t *g_root;
static int g_cols = 1;
static int g_count = 0;
static void (*g_activate)(int idx);
static bool (*g_skip)(int idx);  /* indices the focus ring must skip over */
static lv_obj_t *g_scroll;
static lv_obj_t *g_focus_obj;   /* object to scroll into view */
static int  g_convo_scroll_y;
static bool g_convo_stick_bottom = true;
static bool g_convo_force_bottom = true;
static bool g_convo_skip_capture;
static unsigned g_convo_gone;      /* lz_svc_tail_gone() when it was built */
static bool g_bright_dirty;      /* brightness adjusted but not yet written to SD */

/* tracked objects that exist right now, for focus steps without a rebuild.
 * Emptied by lz_rebuild; vlist rows leave through lz_nav_untrack. */
#define TRACK_MAX 64
typedef struct {
    lv_obj_t *obj;
    int16_t   idx;
    int16_t   radius;      /* focus lens radius, -1 = focusing it needs a rebuild */
    bool      lensed;      /* already carries the lens's delete callback */
} track_t;
static track_t g_track[TRACK_MAX];
static int     g_track_n;
static bool    g_returning;      /* rebuilding because of lz_back() */
bool lz_nav_returning(void) { return g_returning; }
static bool    g_track_full;     /* some object did not fit: rebuild as before */
#ifdef LZ_TARGET_SIM
static bool g_fast = true;
void lz_nav_set_fast(bool on) { g_fast = on; }
bool lz_nav_fast(void) { return g_fast; }
#endif
static unsigned g_rebuilds;
unsigned lz_rebuild_count(void) { return g_rebuilds; }

lv_obj_t *lz_ui_root(void) { return g_root; }
lv_obj_t *lz_nav_focus_obj(void) { return g_focus_obj; }
void lz_nav_focus_is(lv_obj_t *obj) { g_focus_obj = obj; }
int lz_nav_count(void) { return g_count; }
int lz_nav_cols(void) { return g_cols; }

static int clamp_i(int v, int lo, int hi)
{
    if(v < lo) return lo;
    if(v > hi) return hi;
    return v;
}

/* LV_COORD_MAX, 8191 px, may be short of the end of 32 long messages */
static void scroll_to_end(void) { lv_obj_scroll_to_y(g_scroll, INT16_MAX, LV_ANIM_OFF); }

static void convo_scroll_capture(void)
{
    if(g_convo_skip_capture) {
        g_convo_skip_capture = false;
        return;
    }
    if(S.view != LZ_V_CONVO || !g_scroll) return;
    lv_obj_update_layout(g_scroll);
    g_convo_scroll_y = lv_obj_get_scroll_y(g_scroll);
    g_convo_stick_bottom = lv_obj_get_scroll_bottom(g_scroll) <= 4;
    /* the oldest messages made room for new ones: what is being read stays in its place */
    uint32_t gone = lz_svc_tail_gone() - g_convo_gone, first = 1;      /* 0 is the caption */
    if(first + gone < lv_obj_get_child_cnt(g_scroll))
        g_convo_scroll_y -= lv_obj_get_y(lv_obj_get_child(g_scroll, (int32_t)(first + gone))) - lv_obj_get_y(lv_obj_get_child(g_scroll, (int32_t)first));
    else g_convo_scroll_y = 0;
    if(g_convo_scroll_y < 0) g_convo_scroll_y = 0;
}

static void convo_scroll_reset(void)
{
    lz_convo_pick_close();
    g_convo_scroll_y = 0;
    g_convo_stick_bottom = true;
    g_convo_force_bottom = true;
    g_convo_skip_capture = true;
}

static int tx_dbm_for_idx(int idx)
{
    static const int TX_DBM[4] = { 2, 8, 17, 22 };
    return TX_DBM[clamp_i(idx, 0, 3)];
}

static void settings_defaults(void)
{
    S.net_mt = true;
    S.net_mc = false;         /* MeshCore off by default; enabling it starts TDM */
    S.settings.gps = false;   /* off by default to save battery (GPS unused in Alpha) */
    S.settings.dark = true;
    S.settings.save = false;
    S.settings.bright = 74;
    S.settings.timeout = 1;   /* 30s */
    S.settings.airtime = LZ_AIRTIME_DEFAULT;
    S.settings.tx = 3;        /* Max (22 dBm) - matches the radio's init power */
    S.settings.mc_path = 0;   /* 1 byte, as MeshCore does */
    S.settings.mt_preset = MT_PRESET_DEFAULT;
    S.settings.mt_slot = 0;   /* automatic */
    S.settings.kb_light = 0;  /* Auto */
    S.settings.tz_idx = 0;    /* Eastern (EST/EDT, DST-aware) by default */
    S.settings.clock24 = false;
    S.settings.developer = false;
    S.settings.app_source = LZ_APP_SOURCE_OFFICIAL;
    S.settings.look = LQ_LOOK_GLASS;
}

static void settings_sanitize(void)
{
    if(!LZ_MESHCORE_ENABLED) S.net_mc = false;
    S.settings.airtime = lz_airtime_mode_clamp(S.settings.airtime);
    S.settings.tx = clamp_i(S.settings.tx, 0, 3);
    S.settings.mc_path = clamp_i(S.settings.mc_path, 0, 2);
    lz_mt_radio_fit(&S.settings.mt_preset, &S.settings.mt_slot);
    S.settings.bright = clamp_i(S.settings.bright, 5, 100);
    S.settings.timeout = clamp_i(S.settings.timeout, 0, 4);
    S.settings.kb_light = clamp_i(S.settings.kb_light, 0, 2);
    S.settings.tz_idx = clamp_i(S.settings.tz_idx, 0, lz_tz_count() - 1);
    S.settings.app_source = lz_app_source_clamp(S.settings.app_source);
    S.settings.look = clamp_i(S.settings.look, LQ_LOOK_GLASS, LQ_LOOK_OUTDOOR);
}

static void settings_put(const lz_user_settings_t *p)
{
    S.net_mt = p->net_mt;
    S.net_mc = p->net_mc;
    S.settings.airtime = p->airtime;
    S.settings.tx = p->tx;
    S.settings.gps = p->gps;
    S.settings.bright = p->bright;
    S.settings.timeout = p->timeout;
    S.settings.kb_light = p->kb_light;
    S.settings.tz_idx = p->tz_idx;
    S.settings.clock24 = p->clock24;
    S.settings.save = p->save;
    S.settings.developer = p->developer;
    S.settings.app_source = p->app_source;
    S.settings.look = p->look;
    S.settings.mc_path = p->mc_path;
    S.settings.mt_preset = p->mt_preset;
    S.settings.mt_slot = p->mt_slot;
    settings_sanitize();
}

static lz_user_settings_t settings_get(void)
{
    settings_sanitize();
    lz_user_settings_t p = {
        S.net_mt, S.net_mc, S.settings.airtime, S.settings.tx, S.settings.gps,
        S.settings.bright, S.settings.timeout, S.settings.kb_light,
        S.settings.tz_idx, S.settings.clock24, S.settings.save,
        S.settings.developer, S.settings.app_source, S.settings.look, S.settings.mc_path,
        S.settings.mt_preset, S.settings.mt_slot,
    };
    return p;
}

static lz_user_settings_t g_unread_base;     /* what the session began with while settings.cfg was unreadable */

static void settings_load(void)
{
    lz_user_settings_t p;
    for(int i = 0; i < 3; i++) {
        if(i) lz_store_card_again();
        if(lz_store_load_settings(&p)) { settings_put(&p); return; }
        if(!(lz_store_held() & LZ_FILE_SETTINGS)) return;
    }
    g_unread_base = settings_get();
}

void lz_settings_save(void)
{
    lz_user_settings_t p = settings_get();
    lz_store_save_settings(&p);
    lz_gps_set(S.settings.gps);
    g_bright_dirty = false;      /* any full save also commits brightness */
    lz_dbg_log(LZ_DBG_SYS, NULL, "settings %s: mt %d mc %d airtime %d tx %d bright %d",
               lz_store_held() & LZ_FILE_SETTINGS ? "kept in memory" : "saved",
               (int)S.net_mt, (int)S.net_mc, S.settings.airtime, S.settings.tx, S.settings.bright);
}

/* Commit a pending brightness change (deferred during slider drags so a
 * key-repeat burst doesn't rewrite settings.cfg on every 6% step). */
static void lz_settings_flush(void)
{
    if(g_bright_dirty) lz_settings_save();
}

/* the preset was changed, on the screen, the console or by the phone app */
static void mt_radio_save(int preset, int slot)
{
    S.settings.mt_preset = preset;
    S.settings.mt_slot = slot;
    lz_settings_save();
    lz_svc_channel_thread();     /* the public chat is called like the preset */
    lz_svc_ui_later();           /* the phone's change comes from deep in the stack */
}

static void settings_apply_runtime(void)
{
    lz_mt_radio_on_save(mt_radio_save);
    lz_mt_radio_load(S.settings.mt_preset, S.settings.mt_slot);
    lz_svc_channel_thread();
    lz_tz_apply(S.settings.tz_idx);
    lz_svc_set_clock24(S.settings.clock24);
    lz_backend_set_airtime(S.settings.airtime);
    lz_apply_networks();
    lz_backend_set_tx_power(tx_dbm_for_idx(S.settings.tx));
    lz_backend_set_mc_path(S.settings.mc_path);
    lz_gps_set(S.settings.gps);
    lq_set_look((lq_look_t)S.settings.look);
}

/* ================= engine ================= */

/* idea 05: watch the radio counters and flash the status pill on TX/RX */
static void radio_watch_cb(lv_timer_t *t)
{
    (void)t;
    static uint32_t last_tx, last_rx; static bool primed;
    lz_radio_stats_t st; lz_svc_radio_stats(&st);
    if(primed && !unseen()) {
        if(st.tx_count != last_tx) lq_status_pill_pulse(true);
        else if(st.rx_count != last_rx) lq_status_pill_pulse(false);
    }
    last_tx = st.tx_count; last_rx = st.rx_count; primed = true;
}

/* ---- news from the radio ----
 * A rebuild takes 60-100 ms and stops everything else, and with both networks on
 * hundreds of packets an hour come in. Most change nothing one can see here. */

uint32_t lz_hash(uint32_t h, const void *p, size_t n)
{
    const uint8_t *b = p;
    if(!h) h = 2166136261u;
    while(n--) h = (h ^ *b++) * 16777619u;
    return h;
}

uint32_t lz_node_look(const lz_node_rt *n)
{
    lz_node_rt c = *n;
    char ago[8] = { 0 }, far[16] = { 0 };
    lz_fmt_ago(n->last_heard, ago, sizeof ago);
    lz_pos_to_short(n, far, sizeof far);  /* it changes when we move, too */
    c.last_heard = 0;                    /* this is how it is shown */
    return lz_hash(lz_hash(lz_hash(0, &c, sizeof c), ago, strlen(ago)), far, strlen(far));
}

/* Show in place what has changed. False: this screen needs a rebuild for it. */
static bool live(void)
{
    switch(S.view) {
        case LZ_V_LOCK:       return lz_lock_live();
        case LZ_V_HOME:       return lz_home_live();
        case LZ_V_MESSAGES:   return lz_messages_live();
        case LZ_V_CONVO:      return lz_convo_live();
        case LZ_V_MESHTASTIC:
        case LZ_V_MESHCORE:   return lz_networks_live();
        case LZ_V_CONTACTS:   return lz_contacts_live();
        case LZ_V_CONTACT:    return lz_contact_live();
        case LZ_V_SETTINGS:   return lz_settings_live();
        case LZ_V_CHANNEL:    return lz_channel_live();
        case LZ_V_COMPANION:  return lz_companion_live();
        case LZ_V_TRACE:      return lz_trace_live();
        case LZ_V_KEY:        return lz_key_live();
        case LZ_V_POSITION:   return lz_position_live();
        case LZ_V_MTPRESET:   return lz_mt_preset_live();
        /* these show nothing of it */
        case LZ_V_APPSTORE: case LZ_V_STOREAPP: case LZ_V_LOCALAPP: case LZ_V_LOCALAPP_RUN:
        case LZ_V_FILES: case LZ_V_STORAGE: case LZ_V_WIFI: case LZ_V_TERMINAL:
        case LZ_V_SETTIME: case LZ_V_TZPICK: case LZ_V_TOUCHCAL: case LZ_V_CHANNEL_ADD: return true;
        default: return false;
    }
}

void lz_ui_refresh(void)
{
    bool news = lz_svc_ui_news();
    if(unseen()) { if(!news) g_stale = 2; else if(!g_stale) g_stale = 1; return; }     /* once, on wake-up */
    if(!news || !live()) lz_rebuild();
}

/* the clock and the battery also change without news. Home does this itself */
static void live_cb(lv_timer_t *t)
{
    (void)t;
    if(unseen() || lz_sc_busy()) return;
    if(S.view == LZ_V_LOCK || S.view == LZ_V_SETTINGS || S.view == LZ_V_CONTACT || S.view == LZ_V_TRACE) live();
    else if((S.view == LZ_V_COMPANION || S.view == LZ_V_POSITION) && !live()) lz_rebuild();
}

static void onboard_if_needed(void)
{
    if(!lz_svc_needs_onboarding() || S.view == LZ_V_ONBOARD) return;
    S.view = LZ_V_ONBOARD;
    S.nav_depth = S.focus = S.ob_step = 0;
    S.draft[0] = 0;
}

/* The card answers again: the saved settings, with what the user changed since. */
static void storage_again(void)
{
    if(lz_store_held() & LZ_FILE_SETTINGS) {
        lz_user_settings_t p, mine = settings_get();
        const lz_user_settings_t *b = &g_unread_base;
        bool got = lz_store_load_settings(&p);
        if(!(lz_store_held() & LZ_FILE_SETTINGS)) {
            if(!got) p = mine;                       /* missing or damaged after all */
            #define KEEP(f) if(mine.f != b->f) p.f = mine.f
            KEEP(net_mt); KEEP(net_mc); KEEP(airtime); KEEP(tx); KEEP(gps); KEEP(bright); KEEP(timeout);
            KEEP(kb_light); KEEP(tz_idx); KEEP(clock24); KEEP(save); KEEP(developer); KEEP(app_source); KEEP(look);
            KEEP(mc_path);
            if(mine.mt_preset != b->mt_preset || mine.mt_slot != b->mt_slot)      /* a slot is for one preset */
                { p.mt_preset = mine.mt_preset; p.mt_slot = mine.mt_slot; }
            #undef KEEP
            settings_put(&p);
            settings_apply_runtime();
            lz_apply_brightness();
            lz_settings_save();
        }
    }
    lz_home_storage_again();
    /* the saved chats may need the place of the one that was open last */
    if(lz_store_held() & LZ_FILE_THREADS) {
        bool open = S.view == LZ_V_CONVO;
        for(int i = 0; i < S.nav_depth; i++) open = open || S.nav_stack[i] == LZ_V_CONVO;
        if(!open) { S.convo = NULL; lz_svc_chat_closed(); }
    }
    onboard_if_needed();
}

/* The user gives up on files that cannot be read: they start afresh. */
bool lz_storage_give_up(unsigned files)
{
    unsigned was = lz_store_held();
    bool ok = lz_svc_storage_give_up(files);
    unsigned gone = was & ~lz_store_held();
    if(gone & LZ_FILE_SETTINGS) lz_settings_save();
    if(gone & LZ_FILE_HOME) lz_home_storage_fresh();
    onboard_if_needed();
    return ok;
}

/* storage is up: real settings, names and chats replace the first frame's defaults */
void lz_ui_ready(void)
{
    lz_svc_set_storage_cb(storage_again);
    settings_load();
    settings_apply_runtime();
    lz_home_storage_ready();
    if(lz_svc_needs_onboarding()) S.view = LZ_V_ONBOARD;
    lz_apply_brightness();
    lz_rebuild();
    lz_phone_start();
}

void lz_ui_init(lv_obj_t *root)
{
    lz_ui_init_early(root, LQ_LOOK_GLASS, 74);
    lz_ui_ready();
    while(lq_wallpaper_step()) { }
}

/* first frame: the lock screen, before any storage is available */
void lz_ui_init_early(lv_obj_t *root, int look, int bright)
{
    lz_pix_install();                      /* before the first frame */
    memset(&S, 0, sizeof(S));
    S.view = LZ_V_LOCK;
    settings_defaults();
    S.settings.look = clamp_i(look, LQ_LOOK_GLASS, LQ_LOOK_OUTDOOR);
    S.settings.bright = clamp_i(bright, 5, 100);
    lq_set_look((lq_look_t)S.settings.look);
    g_root = root;
    lv_obj_remove_style_all(root);
    lv_obj_set_size(root, LZ_W, LZ_H);
    lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    lz_note_activity();
    lz_apply_brightness();
    lz_rebuild();
    lv_timer_create(radio_watch_cb, 100, NULL);
    lv_timer_create(live_cb, 1000, NULL);
}

void lz_nav_set(int cols, int count, void (*activate)(int idx))
{
    g_cols = cols > 0 ? cols : 1;
    g_count = count;
    g_activate = activate;
}

void lz_nav_set_skip(bool (*fn)(int)) { g_skip = fn; }

static void scroll_lens_cb(lv_event_t *e) { lz_sc_scrolled(lv_event_get_target(e)); lq_lens_sync(); }
lv_obj_t *lz_nav_scroll(void) { return g_scroll; }

void lz_nav_set_scroll(lv_obj_t *scroll)
{
    if(scroll && scroll != g_scroll) lv_obj_add_event_cb(scroll, scroll_lens_cb, LV_EVENT_SCROLL, NULL);
    g_scroll = scroll;
}

/* Tap dispatch is deferred with lv_async_call: activating usually rebuilds
 * the screen, and deleting the pressed object from inside its own event is
 * not safe in LVGL 8. */
static void tap_item_async(void *p)
{
    int idx = (int)(intptr_t)p;
    if(idx < 0 || idx >= g_count) return;
    lz_dbg_log(LZ_DBG_UI, NULL, "tap item %d on %s", idx, lz_view_name(S.view));
    S.focus = idx;
    if(g_activate) g_activate(idx);
    else lz_rebuild();          /* no action: focus just follows the tap */
}

static void tap_item_cb(lv_event_t *e)
{
    if(lz_press_slid()) return;
    lv_async_call(tap_item_async, lv_event_get_user_data(e));
}

static void tap_fn_async(void *p) { ((void (*)(void))p)(); }

static void tap_fn_cb(lv_event_t *e)
{
    if(lz_press_slid()) return;
    lv_async_call(tap_fn_async, lv_event_get_user_data(e));
}

void lz_on_click(lv_obj_t *obj, void (*fn)(void))
{
    lv_obj_add_flag(obj, LV_OBJ_FLAG_CLICKABLE | LZ_FLAG_TAPPABLE);
    lv_obj_add_event_cb(obj, tap_fn_cb, LV_EVENT_CLICKED, (void *)fn);
}

static void swipe_fn_cb(lv_event_t *e)
{
    if(lz_press_slid()) lv_async_call(tap_fn_async, lv_event_get_user_data(e));
}

void lz_on_swipe(lv_obj_t *obj, void (*fn)(void))
{
    lv_obj_add_flag(obj, LV_OBJ_FLAG_CLICKABLE | LZ_FLAG_TAPPABLE);
    lv_obj_add_event_cb(obj, swipe_fn_cb, LV_EVENT_CLICKED, (void *)fn);
}

/* The rest of the touch is ignored: the finger still lies there when the next
 * screen comes, and must not press what is under it then. */
static void press_fn_cb(lv_event_t *e)
{
    lv_indev_t *finger = lv_indev_get_act();
    if(finger) lv_indev_wait_release(finger);
    lv_async_call(tap_fn_async, lv_event_get_user_data(e));
}

void lz_on_press(lv_obj_t *obj, void (*fn)(void))
{
    lv_obj_add_flag(obj, LV_OBJ_FLAG_CLICKABLE | LZ_FLAG_TAPPABLE);
    lv_obj_add_event_cb(obj, press_fn_cb, LV_EVENT_PRESSED, (void *)fn);
}

static track_t *track_find(int idx)
{
    for(int i = 0; i < g_track_n; i++) if(g_track[i].idx == idx) return &g_track[i];
    return NULL;
}

int lz_nav_radius(const lv_obj_t *obj)
{
    for(int i = 0; i < g_track_n; i++) if(g_track[i].obj == obj) return g_track[i].radius;
    return -1;
}

void lz_nav_untrack(lv_obj_t *obj)
{
    if(g_focus_obj == obj) g_focus_obj = NULL;
    for(int i = 0; i < g_track_n; i++)
        if(g_track[i].obj == obj) { g_track[i] = g_track[--g_track_n]; return; }
}

static void track(lv_obj_t *obj, int idx, int radius)
{
    if(idx == S.focus) g_focus_obj = obj;
    if(g_track_n < TRACK_MAX) g_track[g_track_n++] = (track_t){ obj, (int16_t)idx, (int16_t)radius, false };
    else g_track_full = true;
    lv_obj_add_flag(obj, LV_OBJ_FLAG_CLICKABLE | LZ_FLAG_TAPPABLE);
    /* SHORT_CLICKED (not CLICKED): a tap selects/opens, but a long press is
     * suppressed here so rows can use LONG_PRESSED for their own action
     * (e.g. hold a chat to silence it) without also triggering the tap. */
    lv_obj_add_event_cb(obj, tap_item_cb, LV_EVENT_SHORT_CLICKED, (void *)(intptr_t)idx);
}

void lz_nav_track(lv_obj_t *obj, int idx) { track(obj, idx, -1); }
void lz_nav_track_lens(lv_obj_t *obj, int idx, int radius) { track(obj, idx, radius); }

/* ---- scroll position of a screen ----
 * Kept per screen and tab across rebuilds and when coming back; forgotten when
 * the screen is opened fresh. Conversation and Terminal pin to the bottom by
 * their own rules. */
typedef struct {
    int16_t y;
    int16_t focus;       /* focus shown at that position, -1 = nothing kept */
    bool    seen;        /* that item was fully on screen (a swipe can hide it) */
} place_t;
static place_t g_places[LZ_V_COUNT][2];
static place_t *g_built;       /* place of the screen that is built now, or NULL */
static bool     g_again;       /* that screen is being built again */
static int      g_shown_focus;

static place_t *place_now(void)
{
    int tab = S.view == LZ_V_MESSAGES ? (int)S.msg_tab : S.view == LZ_V_MESHTASTIC ? S.mt_tab
            : S.view == LZ_V_MESHCORE ? S.mc_tab : 0;
    if(S.view == LZ_V_CONVO || S.view == LZ_V_TERMINAL) return NULL;
    return &g_places[S.view][tab ? 1 : 0];
}

static void place_reset(place_t *p) { if(p) *p = (place_t){ 0, -1, false }; }

/* span of an item inside the scrolled content, 0 = first pixel below the header */
static void item_span(lv_obj_t *obj, int *top, int *bot)
{
    lv_area_t a, s;
    lv_obj_get_coords(obj, &a);
    lv_obj_get_coords(g_scroll, &s);
    int off = lv_obj_get_scroll_y(g_scroll) - s.y1 - lv_obj_get_style_pad_top(g_scroll, 0);
    *top = a.y1 + off;
    *bot = a.y2 + 1 + off;
}

static int view_height(void)
{
    return lv_obj_get_height(g_scroll) - lv_obj_get_style_pad_top(g_scroll, 0)
                                       - lv_obj_get_style_pad_bottom(g_scroll, 0);
}

/* remember where the screen on the panel is, before it is deleted */
static void place_capture(void)
{
    if(!g_built || !g_scroll) return;
    lv_obj_update_layout(g_scroll);
    int y = lv_obj_get_scroll_y(g_scroll), top, bot;
    g_built->y = (int16_t)y;
    g_built->focus = (int16_t)g_shown_focus;
    g_built->seen = false;
    if(g_focus_obj) {
        item_span(g_focus_obj, &top, &bot);
        g_built->seen = top >= y && bot <= y + view_height();
    }
}

int lz_nav_kept_scroll(void) { place_t *p = place_now(); return p ? p->y : 0; }

static int find_row(void *const *a, int n, const void *row)
{
    for(int i = 0; i < n; i++) if(a[i] == row) return i;
    return -1;
}

void lz_nav_follow(void *const *was, int was_n, void *const *now, int n, int stride)
{
    place_t *p = place_now();
    int top = g_again && p ? (p->y + stride / 2) / stride : 0, to = -1;
    if(top < 1) return;                            /* at its top it shows what is new */
    while(top < was_n && (to = find_row(now, n, was[top])) < top) top++;     /* this one moved up itself */
    if(top >= was_n) return;
    int f = S.focus >= 0 && S.focus < was_n ? find_row(now, n, was[S.focus]) : -1;
    if(f < 0 || (p->seen && f < to)) f = clamp_i(S.focus + to - top, 0, n - 1);     /* not out of sight */
    if(p->focus == S.focus) p->focus = (int16_t)f;
    S.focus = f;
    p->y = (int16_t)(p->y + (to - top) * stride);
}

void lz_nav_forget_place(void) { place_reset(place_now()); g_built = NULL; }

void lz_nav_tab_changed(void)
{
    place_capture();                               /* the tab we leave */
    place_t *p = place_now();
    S.focus = p && p->focus > 0 ? p->focus : 0;    /* and where the new one was left */
    lz_rebuild();
}

/* When the focused item is off screen, the list jumps so that this share of the
 * view lies beyond it in the direction of travel. A scroll redraws the whole
 * panel (every pixel of the list moves), a lens move only two rows: one jump
 * pays for the next few steps. The rest stays behind it, so there is context and
 * turning back does not scroll at once. */
#define SCROLL_AHEAD_PCT 67

/* Scroll for the focused item. It stays put while the item is fully visible;
 * the first and last item also reveal what lies above and below the list.
 * moved = the focus went there just now. Otherwise the screen was only rebuilt:
 * the first/last rule rests, so nothing jumps under the user.
 * show = false: only clamp to the content. */
static void place_scroll(bool moved, bool show)
{
    if(show && lz_vlist_active(g_scroll)) lz_vlist_need_row(S.focus);
    lv_obj_update_layout(g_scroll);
    int y0 = lv_obj_get_scroll_y(g_scroll), vh = view_height();
    int max = lv_obj_get_scroll_top(g_scroll) + lv_obj_get_scroll_bottom(g_scroll);
    if(max < 0) max = 0;
    int y = clamp_i(y0, 0, max);
    if(show && g_focus_obj) {
        int top, bot;
        item_span(g_focus_obj, &top, &bot);
        int first = 0;
        while(g_skip && first < g_count - 1 && g_skip(first)) first++;
        bool list = moved && g_cols == 1;
        if(list && S.focus <= first && bot <= vh) y = 0;
        else if(list && S.focus == g_count - 1 && top >= max) y = max;
        else if(top < y || bot > y + vh) {
            int spare = vh - (bot - top);
            if(spare < 0) spare = 0;
            int ahead = spare * SCROLL_AHEAD_PCT / 100;
            y = clamp_i(top < y ? top - ahead : bot - vh + ahead, 0, max);
        }
    }
    if(y != y0) lv_obj_scroll_to_y(g_scroll, y, LV_ANIM_OFF);
    if(lz_vlist_active(g_scroll)) lz_vlist_settle();
}

/* Show a focus step (S.focus is already `to`) by scrolling and moving the lens
 * only. A rebuild scrolls by the same rule, so one right after changes nothing.
 * Returns false when a rebuild is needed. */
static bool focus_step(int from, int to)
{
#ifdef LZ_TARGET_SIM
    if(!g_fast) return false;
#endif
    if(g_track_full) return false;
    if(g_scroll && lv_obj_is_scrolling(g_scroll)) return false;   /* mid-swipe: a rebuild ends it */
    bool vl = lz_vlist_active(g_scroll);
    track_t *a = track_find(from), *b = track_find(to);
    if(a ? a->radius < 0 : !vl) return false;      /* rows of a virtual list may not exist */
    if(b ? b->radius < 0 : !vl) return false;

    lq_lens_detach();                  /* it must not follow the old target's scroll */
    g_focus_obj = b ? b->obj : NULL;   /* NULL: place_scroll has the list build it */
    if(g_scroll) {
        lz_sc_glide();
        place_scroll(true, true);
        lz_lazy_fill();                /* `to` may be a placeholder: build its row */
        b = track_find(to);            /* recycling rows reorders the table */
        if(!b) return false;
    }
    g_shown_focus = to;
    g_focus_obj = b->obj;
    /* lq_lens_commit() adds a delete callback to its target every time, and an
     * object holds at most 63: keep just one when the focus comes back */
    uint32_t cbs = b->obj->spec_attr->event_dsc_cnt;
    lq_lens_target(b->obj, b->radius);
    lq_lens_commit();
    if(b->lensed && b->obj->spec_attr->event_dsc_cnt > cbs) b->obj->spec_attr->event_dsc_cnt = cbs;
    b->lensed = true;
    return true;
}

static bool g_rebuilt;
bool lz_ui_take_rebuilt(void) { bool r = g_rebuilt; g_rebuilt = false; return r; }

static void build_screen(void)
{
    g_rebuilt = true;
    uint32_t t0 = lz_tick_ms();
    if(lz_app_run_keep()) { lz_svc_ui_drawn(); return; }
    lz_svc_ui_drawn();       /* this build shows everything pending */
    g_stale = 0;
    convo_scroll_capture();
    place_capture();
    g_again = g_built && g_built == place_now();
    g_built = NULL;
    g_track_n = 0; g_track_full = false;
    lz_sc_reset();
    g_rebuilds++;
    g_cols = 1; g_count = 0; g_activate = NULL; g_scroll = NULL; g_focus_obj = NULL; g_skip = NULL;
    lz_vlist_invalidate();   /* body about to be deleted; drop vlist's pointers */
    lz_lazy_reset();
    /* the whole screen is redrawn anyway: without this, every style set on every
     * new object works out which area to redraw, twice */
    lv_disp_enable_invalidation(NULL, false);
    lq_lens_detach();        /* its target is about to be deleted too */
    lv_obj_clean(g_root);
    lz_channels_tidy();
    lz_position_tidy();
    lq_build_begin();
    /* screens style the root itself (flex flow, bg) — reset it fully so
     * layout from the previous screen can't leak into the next build */
    lv_obj_remove_style_all(g_root);
    lv_obj_set_size(g_root, LZ_W, LZ_H);
    lv_obj_clear_flag(g_root, LV_OBJ_FLAG_SCROLLABLE);
    lq_paint_root(g_root, LQ_WP_APP);   /* liquid backdrop; Home/Lock repaint with LQ_WP_HOME */
    switch(S.view) {
        case LZ_V_ONBOARD:    lz_scr_onboard(g_root); break;
        case LZ_V_LOCK:       lz_scr_lock(g_root); break;
        case LZ_V_HOME:       lz_scr_home(g_root); break;
        case LZ_V_MESSAGES:   lz_scr_messages(g_root); break;
        case LZ_V_CONVO:      lz_scr_convo(g_root); break;
        case LZ_V_MESHTASTIC: lz_scr_meshtastic(g_root); break;
        case LZ_V_MESHCORE:   lz_scr_meshcore(g_root); break;
        case LZ_V_APPSTORE:   lz_scr_appstore(g_root); break;
        case LZ_V_STOREAPP:   lz_scr_store_app(g_root); break;
        case LZ_V_LOCALAPP:   lz_scr_local_app(g_root); break;
        case LZ_V_LOCALAPP_RUN: lz_scr_local_app_run(g_root); break;
        case LZ_V_CONTACTS:   lz_scr_contacts(g_root); break;
        case LZ_V_CONTACT:    lz_scr_contact(g_root); break;
        case LZ_V_SETTINGS:   lz_scr_settings(g_root); break;
        case LZ_V_SYSTEM:     lz_scr_system(g_root); break;
        case LZ_V_TERMINAL:   lz_scr_terminal(g_root); break;
        case LZ_V_FILES:      lz_scr_files(g_root); break;
        case LZ_V_WIFI:       lz_scr_wifi(g_root); break;
        case LZ_V_SETTIME:    lz_scr_settime(g_root); break;
        case LZ_V_TZPICK:     lz_scr_tzpick(g_root); break;
        case LZ_V_TOUCHCAL:   lz_scr_touchcal(g_root); break;
        case LZ_V_CONTROL:    lz_scr_control(g_root); break;
        case LZ_V_SEARCH:     lz_scr_search(g_root); break;
        case LZ_V_STORAGE:    lz_scr_storage(g_root); break;
        case LZ_V_CHANNEL:    lz_scr_channel(g_root); break;
        case LZ_V_CHANNEL_ADD: lz_scr_channel_add(g_root); break;
        case LZ_V_COMPANION:  lz_scr_companion(g_root); break;
        case LZ_V_TRACE:      lz_scr_trace(g_root); break;
        case LZ_V_KEY:        lz_scr_key(g_root); break;
        case LZ_V_POSITION:   lz_scr_position(g_root); break;
        case LZ_V_MTPRESET:   lz_scr_mt_preset(g_root); break;
        default: break;
    }
    lq_build_lay(g_root);
    lq_build_end();
    lv_obj_update_layout(g_root);
    place_t *p = place_now();
    if(p && g_scroll) {
        bool moved = p->focus != S.focus;
        lv_obj_update_layout(g_scroll);
        if(p->y > 0) lv_obj_scroll_to_y(g_scroll, p->y, LV_ANIM_OFF);
        place_scroll(moved, moved || p->seen);     /* not seen: swiped away from it, stay there */
        g_built = p;
    } else if(S.view == LZ_V_CONVO && g_scroll) {
        lv_obj_update_layout(g_scroll);
        if(g_convo_force_bottom || g_convo_stick_bottom)
            scroll_to_end();
        else
            lv_obj_scroll_to_y(g_scroll, g_convo_scroll_y, LV_ANIM_OFF);
        g_convo_force_bottom = false;
        g_convo_gone = lz_svc_tail_gone();
    } else if(S.view == LZ_V_TERMINAL && g_scroll) {
        /* console stays pinned to the newest line */
        lv_obj_update_layout(g_scroll);
        scroll_to_end();
    }
    lz_lazy_fill();          /* after the scroll: only the rows that are visible */
    lv_obj_update_layout(g_root);
    lv_disp_enable_invalidation(NULL, true);
    lv_obj_invalidate(g_root);
    g_shown_focus = S.focus;
    lq_lens_commit();        /* glide the focus lens to this build's lq_lens_target(), or hide it */
    uint32_t ms = lz_tick_ms() - t0;
    lz_dbg_log(LZ_DBG_UI, NULL, "show %s focus %d/%d (%u ms)",
               lz_view_name(S.view), S.focus, g_count, (unsigned)ms);
    if(ms > 50) lz_dbg_log(LZ_DBG_PERF, NULL, "slow rebuild %s %u ms", lz_view_name(S.view), (unsigned)ms);
}

void lz_rebuild(void)
{
    LZ_STAGE(REBUILD);
    build_screen();
    if(g_count > 0 && S.focus >= g_count) {        /* the list got shorter: use its last item */
        S.focus = g_count - 1;
        build_screen();
    }
    LZ_STAGE_END(REBUILD);
}

static unsigned g_visit;
unsigned lz_nav_visit(void) { return g_visit; }

void lz_go(lz_view_t v) { lz_go_focus(v, 0); }

void lz_go_focus(lz_view_t v, int focus)
{
    g_visit++;
    lz_settings_flush();
    S.hints = false;
    place_capture();                    /* for coming back */
    g_built = NULL;
    if(S.nav_depth < (int)(sizeof(S.nav_stack)/sizeof(S.nav_stack[0])))
        S.nav_stack[S.nav_depth++] = S.view;
    if(v == LZ_V_CONVO) convo_scroll_reset();
    if(v == LZ_V_APPSTORE) lz_svc_apps_rescan();   /* opening the store re-reads the card */
    lz_dbg_log(LZ_DBG_UI, NULL, "go %s -> %s", lz_view_name(S.view), lz_view_name(v));
    S.view = v;
    S.focus = focus;
    place_reset(&g_places[v][0]);       /* fresh screen starts at the top */
    place_reset(&g_places[v][1]);
    lz_rebuild();
}

void lz_back(void)
{
    if(S.view == LZ_V_HOME && lz_home_back()) return;
    if(lz_channel_back() || lz_companion_back() || lz_position_back() || lz_mt_preset_back()) return;
    g_visit++;
    lz_settings_flush();
    S.hints = false;
    if(S.view == LZ_V_LOCALAPP_RUN) lz_stop_local_app();
    lz_view_t v = LZ_V_HOME;
    if(S.nav_depth > 0) v = S.nav_stack[--S.nav_depth];
    if(v == LZ_V_LOCK) v = LZ_V_HOME;
    if(v == LZ_V_CONVO) convo_scroll_reset();
    lz_dbg_log(LZ_DBG_UI, NULL, "back %s -> %s", lz_view_name(S.view), lz_view_name(v));
    place_capture();
    g_built = NULL;
    S.view = v;
    place_t *p = place_now();           /* the row it was left on, at the same scroll position */
    S.focus = v == LZ_V_HOME ? LZ_HOME_FOCUS : p && p->focus > 0 ? p->focus : 0;
    g_returning = true;
    lz_rebuild();
    g_returning = false;
}

static void unlock(void)
{
    lz_store_aside_note(true);           /* it was on the lock screen */
    lz_settings_flush();
    lz_dbg_log(LZ_DBG_UI, NULL, "unlock -> Home");
    S.nav_depth = 0;
    S.view = LZ_V_HOME;
    S.focus = LZ_HOME_FOCUS;
    S.home_page = 0;
    lz_rebuild();
}

/* manual lock (sym+L shortcut): jump straight to the lock screen from anywhere */
void lz_lock(void)
{
    if(S.view == LZ_V_ONBOARD || S.view == LZ_V_LOCK) return;
    lz_dbg_log(LZ_DBG_UI, NULL, "lock (from %s)", lz_view_name(S.view));
    lz_settings_flush();
    S.nav_depth = 0;
    S.view = LZ_V_LOCK;
    S.focus = 0;
    S.draft[0] = 0;
    lz_rebuild();
}

static void move(lz_key_t dir)
{
    /* brightness slider: left/right adjust while focused */
    if(S.view == LZ_V_SETTINGS && lz_settings_slider_focused() &&
       (dir == LZ_K_LEFT || dir == LZ_K_RIGHT)) {
        lz_settings_bright_adjust(dir == LZ_K_RIGHT ? 6 : -6);
        if(!lz_settings_brightness_refresh()) lz_rebuild();
        return;
    }
    lz_settings_flush();   /* any other navigation commits a pending brightness change */
    /* tab switching with left/right on single-column tabbed screens; rolling
     * left past the first tab goes back (the T-Deck has no dedicated back key) */
    if(dir == LZ_K_LEFT || dir == LZ_K_RIGHT) {
        int d = (dir == LZ_K_RIGHT) ? 1 : -1;
        if(S.view == LZ_V_MESSAGES) {
            int t = (int)S.msg_tab + d;
            if(d < 0 && t < 0) { if(confirm_left_back()) lz_back(); return; }
            if(t >= 0 && t <= 1 && t != (int)S.msg_tab) { S.msg_tab = (lz_msg_tab_t)t; lz_dbg_log(LZ_DBG_UI, NULL, "tab %d on %s", t, lz_view_name(S.view)); lz_nav_tab_changed(); }
            return;
        }
        if(S.view == LZ_V_MESHTASTIC) {
            int t = S.mt_tab + d;
            if(d < 0 && t < 0) { if(confirm_left_back()) lz_back(); return; }
            if(t >= 0 && t <= 1 && t != S.mt_tab) { S.mt_tab = t; lz_dbg_log(LZ_DBG_UI, NULL, "tab %d on %s", t, lz_view_name(S.view)); lz_nav_tab_changed(); }
            return;
        }
        if(S.view == LZ_V_MESHCORE) {
            int t = S.mc_tab + d;
            if(d < 0 && t < 0) { if(confirm_left_back()) lz_back(); return; }
            if(t >= 0 && t <= 1 && t != S.mc_tab) { S.mc_tab = t; lz_dbg_log(LZ_DBG_UI, NULL, "tab %d on %s", t, lz_view_name(S.view)); lz_nav_tab_changed(); }
            return;
        }
    }
    /* roll left with nowhere to move = go back */
    if(dir == LZ_K_LEFT && S.view != LZ_V_LOCK && S.view != LZ_V_ONBOARD) {
        bool can_left = (g_count > 0 && g_cols > 1 && (S.focus % g_cols) > 0);
        if(!can_left) { if(confirm_left_back()) lz_back(); return; }
    }
    if(g_count == 0) {
        /* no focusables: up/down scroll the list, clamped to the content so the
         * trackball can't scroll past the top/bottom (touch is clamped by the
         * elastic flag; this clamps the programmatic trackball scroll) */
        if(g_scroll) {
            if(dir == LZ_K_DOWN) {
                int avail = lv_obj_get_scroll_bottom(g_scroll);
                int d = avail < 60 ? avail : 60;
                if(d > 0) { lz_sc_glide(); lv_obj_scroll_by(g_scroll, 0, -d, LV_ANIM_OFF); }
            } else if(dir == LZ_K_UP) {
                int avail = lv_obj_get_scroll_top(g_scroll);
                int d = avail < 60 ? avail : 60;
                if(d > 0) { lz_sc_glide(); lv_obj_scroll_by(g_scroll, 0, d, LV_ANIM_OFF); }
            }
        }
        return;
    }
    int f = S.focus, nf = f;
    /* step in the requested direction, skipping disabled cells so the ring
     * never lands on something inert (no dead controls) */
    int step = (dir == LZ_K_UP) ? -g_cols : (dir == LZ_K_DOWN) ? g_cols
             : (dir == LZ_K_LEFT) ? -1 : 1;
    int cand = f;
    for(;;) {
        if(dir == LZ_K_LEFT  && cand % g_cols == 0) break;             /* row edge */
        if(dir == LZ_K_RIGHT && cand % g_cols == g_cols - 1) break;
        cand += step;
        if(cand < 0 || cand >= g_count) break;
        if(!g_skip || !g_skip(cand)) { nf = cand; break; }             /* found focusable */
        if(dir == LZ_K_LEFT || dir == LZ_K_RIGHT) {                     /* keep scanning the row */
            if(cand % g_cols == 0 || cand % g_cols == g_cols - 1) break;
        }
    }
    if(nf != f) { lz_dbg_log(LZ_DBG_UI, NULL, "focus %d -> %d", f, nf); S.focus = nf;
        if(!focus_step(f, nf)) lz_rebuild();
    }
}

static void activate(void)
{
    lz_dbg_log(LZ_DBG_UI, NULL, "activate %s #%d", lz_view_name(S.view), S.focus);
    if(S.view == LZ_V_LOCK) { unlock(); return; }
    if(g_activate && S.focus >= 0 && S.focus < g_count) g_activate(S.focus);
}

static void convo_send(void)
{
    size_t len = strlen(S.draft);
    while(len && S.draft[len-1] == ' ') S.draft[--len] = 0;
    if(!len || !S.convo) return;
    if(!lz_svc_send_text(S.convo, S.draft)) return;   /* read-only thread: ignore */
    S.draft[0] = 0;
    g_convo_force_bottom = true;
    lz_rebuild();
    if(g_scroll) {
        lv_obj_update_layout(g_scroll);
        scroll_to_end();
    }
}

static void suggest_short(const char *longn, char *out, size_t cap);

/* onboarding: steps 0/1 are text entry (capture into S.draft), step 2 is the
 * networks chooser driven by the normal focus/activate engine, step 3 is done */
static void onboard_key(lz_key_t k, char c)
{
    if(S.ob_step == 2) {                       /* networks: focus rows + Continue */
        if(k == LZ_K_UP || k == LZ_K_DOWN) { move(k); return; }
        if(k == LZ_K_ENTER) { activate(); return; }
        if(k == LZ_K_BACK || k == LZ_K_DEL) { S.ob_step = 1; S.focus = 0;
                             suggest_short(S.ob_long, S.draft, sizeof S.draft); lz_rebuild(); return; }
        return;
    }
    if(k == LZ_K_ENTER) { lz_onboard_advance(); return; }
    if(k == LZ_K_DEL) {                        /* backspace: delete a char first */
        if(S.draft[0]) { S.draft[strlen(S.draft) - 1] = 0; if(!lz_onboard_name_refresh()) lz_rebuild(); }
        else if(S.ob_step > 0) { S.ob_step--; lz_rebuild(); }
        return;
    }
    if(k == LZ_K_BACK) {                        /* back: previous step */
        if(S.ob_step > 0) { S.ob_step--; lz_rebuild(); }
        return;
    }
    if(k == LZ_K_CHAR && c >= 32 && c < 127 && S.ob_step <= 1) {
        size_t len = strlen(S.draft);
        /* Meshtastic short_name is 4 chars max; long_name up to ~39 */
        size_t cap = (S.ob_step == 1) ? 4 : sizeof(S.ob_long) - 1;
        if(S.ob_step == 1 && c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');  /* tag uppercases */
        if(len < cap) { S.draft[len] = c; S.draft[len + 1] = 0; if(!lz_onboard_name_refresh()) lz_rebuild(); }
        return;
    }
}

/* wifi password entry: type into S.draft, Enter connects, Back cancels/edits */
static void wifi_pw_key(lz_key_t k, char c)
{
    if(k == LZ_K_ENTER) {
        lz_wifi_connect(S.wifi_pw_ssid, S.draft);
        S.wifi_pw_mode = false; S.draft[0] = 0; S.focus = 0;
        lz_rebuild();
        return;
    }
    if(k == LZ_K_DEL) {                        /* backspace: delete a char */
        if(S.draft[0]) S.draft[strlen(S.draft) - 1] = 0;
        else { S.wifi_pw_mode = false; S.focus = 0; }
        if(!lz_wifi_pw_refresh()) lz_rebuild();
        return;
    }
    if(k == LZ_K_BACK) { S.wifi_pw_mode = false; S.draft[0] = 0; S.focus = 0; lz_rebuild(); return; }
    if(k == LZ_K_CHAR && c >= 32 && c < 127) {
        size_t len = strlen(S.draft);
        if(len < LZ_DRAFT_MAX - 1) { S.draft[len] = c; S.draft[len + 1] = 0; if(!lz_wifi_pw_refresh()) lz_rebuild(); }
    }
}

void lz_ui_key(lz_key_t k, char c)
{
    bool was_asleep = g_dimmed;
    char what[16];
    /* a letter on Home is the first character of a search */
    bool starts_search = k == LZ_K_CHAR && S.view == LZ_V_HOME && !lz_home_editing() &&
                         ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'));
    /* sleep switches to Lock, so someone still typing in a chat ends up there */
    bool on_lock = was_asleep || S.view == LZ_V_LOCK;
    bool typed = lz_dbg_typing() || starts_search || on_lock;
    if(k == LZ_K_CHAR && c >= 32 && c < 127 && !typed)
        snprintf(what, sizeof what, "'%c'", c);
    else if(k == LZ_K_CHAR)
        snprintf(what, sizeof what, "'*'");
    else
        snprintf(what, sizeof what, "%s", lz_key_name(k));
    lz_dbg_log(LZ_DBG_INPUT, "KEY ", "%s (%s) on %s #%d%s",
               what, lz_dbg_input_src(), lz_view_name(S.view), S.focus,
               was_asleep ? " (wake only)" : "");
    {
        char note[48];
        snprintf(note, sizeof note, "%s %s", lz_dbg_input_src(), what);
        lz_dbg_note_input(note);
    }
    if(!was_asleep)                      /* 'x' stands in for the letter, so a replay opens Search too */
        lz_mirror_note_key(lz_key_name(k), k != LZ_K_CHAR ? 0 : starts_search ? 'x' :
                           typed && !(on_lock && (c == '"' || c == '?')) ? '*' : c,   /* those two are shortcuts on Lock */
                           lz_dbg_input_src());
    lz_note_activity();                  /* any input wakes the screen + resets idle */
    /* tap/key to wake, then tap/key to act: the first input after sleep only
     * lights the screen (so a pocket bump can't unlock or trigger anything) */
    if(was_asleep || lz_phone_key(k)) return;
    /* sym+L on the T-Deck keyboard emits '"'; use it as a Lock shortcut — but
     * not where you're actually typing, so a quote still works in a message,
     * Wi-Fi password, onboarding name, or terminal command. */
    if(k == LZ_K_CHAR && c == '"' &&
       S.view != LZ_V_CONVO && S.view != LZ_V_ONBOARD && S.view != LZ_V_TERMINAL &&
       S.view != LZ_V_SEARCH && !lz_channel_typing() && !lz_position_typing() &&
       !(S.view == LZ_V_WIFI && S.wifi_pw_mode)) {
        lz_lock();
        return;
    }
    if(S.view == LZ_V_LOCALAPP_RUN && lz_app_run_key(k, c)) return;
    /* '?' toggles keyboard shortcut hint badges (except where it's typed) */
    if(k == LZ_K_CHAR && c == '?' && S.view != LZ_V_CONVO && S.view != LZ_V_ONBOARD &&
       S.view != LZ_V_TERMINAL && S.view != LZ_V_SEARCH && S.view != LZ_V_SETTIME && !lz_channel_typing() && !lz_position_typing() &&
       !(S.view == LZ_V_WIFI && S.wifi_pw_mode)) { S.hints = !S.hints; lz_rebuild(); return; }
    if(k == LZ_K_BACK && S.hints) { S.hints = false; lz_rebuild(); return; }
    if(S.view == LZ_V_ONBOARD) { onboard_key(k, c); return; }
    if(S.view == LZ_V_WIFI && S.wifi_pw_mode) { wifi_pw_key(k, c); return; }
    if(lz_channel_typing()) { lz_channel_key(k, c); return; }
    if(lz_position_typing()) { lz_position_key(k, c); return; }
    if(S.view == LZ_V_SETTIME) { lz_settime_key(k, c); return; }
    if(lz_mt_preset_key(k, c)) return;
    if(S.view == LZ_V_TERMINAL && k != LZ_K_UP && k != LZ_K_DOWN) { lz_term_key(k, c); return; }   /* up/down scroll */
    if(S.view == LZ_V_SEARCH && lz_search_key(k, c)) return;
    if(S.view == LZ_V_HOME && lz_home_key(k, c)) return;
    if(lz_convo_pick_key(k)) return;
    switch(k) {
        case LZ_K_UP: case LZ_K_DOWN: case LZ_K_LEFT: case LZ_K_RIGHT:
            move(k);
            return;
        case LZ_K_ENTER:
            if(S.view == LZ_V_CONVO) { convo_send(); return; }
            activate();
            return;
        case LZ_K_DEL:
            /* keyboard backspace: in the composer, delete a char; only leave
             * the thread when the draft is already empty. Everywhere else it
             * acts as back (the T-Deck has no dedicated back key). */
            if(S.view == LZ_V_CONVO && S.draft[0]) {
                lz_text_pop(S.draft);
                if(!lz_convo_draft_refresh()) lz_rebuild();
                return;
            }
            if(S.view == LZ_V_LOCK) return;
            lz_back();
            return;
        case LZ_K_BACK:
            if(S.view == LZ_V_LOCK) return;
            /* explicit back (Esc / nav chevron) always leaves the screen */
            lz_back();
            return;
        case LZ_K_CHAR:
            /* type anywhere on Home: a letter starts a search query */
            if(S.view == LZ_V_HOME && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) {
                S.search_q[0] = c;
                S.search_q[1] = 0;
                lz_go(LZ_V_SEARCH);
                return;
            }
            if(c == ' ' && S.view == LZ_V_HOME) { lz_go(LZ_V_CONTROL); return; }
            if(c == ' ' && S.view == LZ_V_CONTROL) { activate(); return; }
            if(S.view == LZ_V_MESSAGES) { lz_messages_key(c); return; }
            if(S.view == LZ_V_SETTINGS && lz_settings_key(c)) return;
            if((S.view == LZ_V_MESHTASTIC || S.view == LZ_V_MESHCORE) && lz_networks_key(c)) return;
            if(S.view == LZ_V_CONTACTS && lz_contacts_key(c)) return;
            if(S.view == LZ_V_CONVO && c >= 32 && c < 127) {
                if(!S.draft[0] && c >= '1' && c <= '3') { lz_quick_fill(c - '1'); return; }
                size_t len = strlen(S.draft);
                if(len < LZ_DRAFT_MAX - 1) {
                    S.draft[len] = c;
                    S.draft[len+1] = 0;
                    if(!lz_convo_draft_refresh()) lz_rebuild();
                }
            }
            return;
    }
}

/* ================= shared widgets ================= */

lv_obj_t *lz_box(lv_obj_t *parent)
{
    lv_obj_t *o = lq_obj(parent);
    /* visual primitive: must not steal taps from the row/handler above it */
    lv_obj_clear_flag(o, LV_OBJ_FLAG_CLICKABLE);
    return o;
}

lv_obj_t *lz_text(lv_obj_t *parent, const char *txt, const lv_font_t *font, lv_color_t color)
{
    lv_obj_t *l = lq_label_text(parent, txt);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, color, 0);
    return l;
}

lv_obj_t *lz_icon(lv_obj_t *parent, const char *glyph, const lv_font_t *font, lv_color_t color)
{
    return lz_text(parent, glyph, font, color);
}

/* Legacy screen scaffolding, re-skinned on the liquid kit until each screen
 * is migrated to lq_header / lq_group / lq_row directly. */
lv_obj_t *lz_navbar(lv_obj_t *parent, const char *title, const char *back_label)
{
    (void)back_label;
    /* transparent 320x45 slot in the screen's flex column; screens may still
     * align their own buttons inside it (RIGHT_MID lands inside the capsule) */
    lv_obj_t *bar = lz_box(parent);
    lv_obj_set_size(bar, LZ_W, LQ_CONTENT_Y);
    lv_obj_set_style_pad_right(bar, LQ_MARGIN_CHROME + 4, 0);
    lv_obj_set_style_pad_top(bar, LQ_HEADER_Y, 0);
    lv_obj_set_style_pad_bottom(bar, LQ_CONTENT_Y - LQ_HEADER_Y - LQ_HEADER_H, 0);
    lv_obj_add_flag(bar, LV_OBJ_FLAG_OVERFLOW_VISIBLE);

    lv_obj_t *cap = lq_glass(bar, LQ_GLASS_DARKER, LQ_R_CAPSULE);
    lv_obj_add_flag(cap, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_set_size(cap, LZ_W - 2 * LQ_MARGIN_CHROME, LQ_HEADER_H);
    lv_obj_set_pos(cap, LQ_MARGIN_CHROME, LQ_HEADER_Y);

    lv_obj_t *back = lq_circle_btn(cap, LZ_I_CHEV_L, false);
    lv_obj_align(back, LV_ALIGN_LEFT_MID, 5, 0);
    lz_on_press(back, lz_back);
    if(title) {
        lv_obj_t *t = lq_label(cap, title, LQ_F_TITLE, LQ_INK_PRIMARY);
        lv_obj_align(t, LV_ALIGN_LEFT_MID, 5 + LQ_CIRCLE_BTN + 8, 0);
    }
    return bar;
}

lv_obj_t *lz_row(lv_obj_t *parent, bool focused)
{
    lv_obj_t *row = lq_glass(parent, LQ_GLASS_DARK, LQ_R_ROW);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_width(row, lv_pct(100));
    lv_obj_set_height(row, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_hor(row, 9, 0);
    lv_obj_set_style_pad_ver(row, 7, 0);
    lv_obj_set_style_pad_column(row, 9, 0);
    if(focused) lq_lens_target(row, LQ_R_ROW);
    return row;
}

lv_obj_t *lz_card(lv_obj_t *parent)
{
    lv_obj_t *c = lq_glass(parent, LQ_GLASS_DARK, LQ_R_CARD);
    lv_obj_clear_flag(c, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_width(c, lv_pct(100));
    return c;
}

lv_obj_t *lz_dot(lv_obj_t *parent, int size, lv_color_t color)
{
    lv_obj_t *d = lz_box(parent);
    lv_obj_set_size(d, size, size);
    lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(d, color, 0);
    lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
    return d;
}

lv_obj_t *lz_toggle(lv_obj_t *parent, bool on, lv_color_t on_color)
{
    (void)on_color;
    return lq_toggle(parent, on, false);
}

lv_obj_t *lz_vflex(lv_obj_t *parent)
{
    lv_obj_t *body = lv_obj_create(parent);
    lv_obj_remove_style_all(body);
    lv_obj_set_width(body, LZ_W);
    lv_obj_set_flex_grow(body, 1);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(body, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(body, LV_SCROLLBAR_MODE_OFF);
    /* keep flick/momentum (swipe-and-release glides) but no rubber-band
     * overscroll past the content edge */
    lv_obj_clear_flag(body, LV_OBJ_FLAG_SCROLL_ELASTIC);
    lv_obj_clear_flag(body, LV_OBJ_FLAG_SCROLL_CHAIN);
    return body;
}

/* Status bar: drawn entirely as primitives (spec §6.6) */
void lz_status_bar(lv_obj_t *parent)
{
    lv_obj_t *bar = lz_box(parent);
    lv_obj_set_size(bar, LZ_W, LZ_STATUSBAR_H);
    lv_obj_set_style_bg_color(bar, LZ_STATUSBAR_BG, 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(bar, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(bar, 1, 0);
    lv_obj_set_style_border_color(bar, lv_color_hex(0x0A0D11), 0);

    lv_color_t white = lv_color_hex(0xF2F4F6);
    lv_color_t dim   = lv_color_hex(0x3D434B);

    /* LEFT: time, iPhone-style (no AM/PM in the status bar) */
    char clk[12]; lz_fmt_now(clk, sizeof clk);  /* real time, or "--:--" if unsynced */
    char *sp = strchr(clk, ' '); if(sp) *sp = '\0';
    lv_obj_t *time_l = lz_text(bar, clk, LZ_F_HEAD, white);
    lv_obj_align(time_l, LV_ALIGN_LEFT_MID, 12, 0);

    /* RIGHT cluster: [signal bars] [wifi] [battery], flex so nothing overlaps */
    lv_obj_t *right = lz_box(bar);
    lv_obj_set_size(right, LV_SIZE_CONTENT, LZ_STATUSBAR_H - 1);
    lv_obj_set_flex_flow(right, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(right, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(right, 6, 0);
    lv_obj_align(right, LV_ALIGN_RIGHT_MID, -10, 0);

    /* signal bars — lit count from the strongest heard link (RSSI/SNR) */
    const lz_node_rt *ns; int nc = lz_svc_nodes(&ns);
    const lz_identity_t *me = lz_svc_identity();
    float best = -1000.0f; bool any = false;
    for(int i = 0; i < nc; i++) {
        if(ns[i].num == me->num || ns[i].net != LZ_NET_MT) continue;
        float s = ns[i].snr;
        if(s == s) { any = true; if(s > best) best = s; }   /* s==s skips NAN */
    }
    int lit = !any ? 0 : best >= 5.0f ? 4 : best >= -2.0f ? 3 : best >= -8.0f ? 2 : 1;
    lv_obj_t *bars = lz_box(right);
    lv_obj_set_size(bars, 4 * 3 + 3 * 2, 11);
    static const int hs[4] = { 5, 7, 9, 11 };
    for(int i = 0; i < 4; i++) {
        lv_obj_t *b = lz_box(bars);
        lv_obj_set_size(b, 3, hs[i]);
        lv_obj_set_style_radius(b, 1, 0);
        lv_obj_set_style_bg_color(b, i < lit ? white : dim, 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_align(b, LV_ALIGN_BOTTOM_LEFT, i * 5, 0);
    }

    /* wifi: bright when joined, dim when on-but-unjoined, hidden when off */
    if(lz_wifi_enabled())
        lz_icon(right, LZ_I_WIFI, &lz_icons_18,
                lz_wifi_connected() ? white : dim);

    /* battery (shared iPhone-style glyph, also used on the lock screen) */
    lz_battery_glyph(right);
}

/* iPhone-style battery: white rounded outline + white inner fill + nub, red
 * when critically low off-charger, a charging bolt on USB. Caller positions it
 * (it's a 25x12 box; inside a flex row it just flows). */
lv_obj_t *lz_battery_glyph(lv_obj_t *parent)
{
    lv_color_t white = lv_color_hex(0xF2F4F6);
    lz_sysinfo_t si; lz_svc_sysinfo(&si);
    int pct = si.battery_pct < 0 ? 100 : si.battery_pct;
    lv_color_t bc = (!si.usb && pct <= 15) ? lv_color_hex(0xE0564E) : white;
    lv_obj_t *bwrap = lz_box(parent);
    lv_obj_set_size(bwrap, 25, 12);
    lv_obj_t *body = lz_box(bwrap);
    lv_obj_set_size(body, 22, 11);
    lv_obj_align(body, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_radius(body, 3, 0);
    lv_obj_set_style_border_width(body, 1, 0);
    lv_obj_set_style_border_color(body, white, 0);
    int fw = (18 * pct) / 100; if(fw < 1 && pct > 0) fw = 1;
    lv_obj_t *fill = lz_box(body);
    lv_obj_set_size(fill, fw, 7);
    lv_obj_set_style_radius(fill, 1, 0);
    lv_obj_set_style_bg_color(fill, bc, 0);
    lv_obj_set_style_bg_opa(fill, LV_OPA_COVER, 0);
    lv_obj_align(fill, LV_ALIGN_LEFT_MID, 2, 0);
    lv_obj_t *nub = lz_box(bwrap);
    lv_obj_set_size(nub, 2, 4);
    lv_obj_set_style_radius(nub, 1, 0);
    lv_obj_set_style_bg_color(nub, white, 0);
    lv_obj_set_style_bg_opa(nub, LV_OPA_COVER, 0);
    lv_obj_align(nub, LV_ALIGN_RIGHT_MID, 0, 0);
    if(si.usb) {   /* charging/USB bolt over the battery */
        lv_obj_t *bolt = lz_icon(bwrap, LZ_I_BOLT, &lq_icons_12, lv_color_hex(0x0B0E12));
        lv_obj_align(bolt, LV_ALIGN_LEFT_MID, 5, -1);   /* the body is 11 of the 12 rows */
    }
    return bwrap;
}

/* derive a 4-char Meshtastic short tag from the long name (alnum, uppercased) */
static void suggest_short(const char *longn, char *out, size_t cap)
{
    size_t j = 0;
    for(const char *p = longn; *p && j < cap - 1 && j < 4; p++) {
        char ch = *p;
        if(ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
        if((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) out[j++] = ch;
    }
    out[j] = 0;
    if(j == 0) snprintf(out, cap, "NODE");
}

void lz_onboard_advance(void)
{
    lz_dbg_log(LZ_DBG_UI, NULL, "onboard step %d", S.ob_step);
    if(S.ob_step == 0) {
        /* long name: require something */
        size_t len = strlen(S.draft);
        while(len && S.draft[len - 1] == ' ') S.draft[--len] = 0;
        if(!len) return;
        snprintf(S.ob_long, sizeof S.ob_long, "%s", S.draft);
        suggest_short(S.ob_long, S.draft, sizeof S.draft);   /* prefill tag */
        S.ob_step = 1;
        lz_rebuild();
    } else if(S.ob_step == 1) {
        if(!S.draft[0]) suggest_short(S.ob_long, S.draft, sizeof S.draft);
        snprintf(S.ob_short, sizeof S.ob_short, "%s", S.draft);
        S.draft[0] = 0;
        S.ob_step = 2;
        S.focus = 2;          /* default to Continue: both nets on, Enter proceeds */
        lz_rebuild();
    } else if(S.ob_step == 2) {
        S.ob_step = 3;
        lz_rebuild();
    } else {
        /* finish: persist identity, drop into the unified inbox */
        lz_svc_set_identity(S.ob_long, S.ob_short);
        S.nav_depth = 0;
        S.focus = 0;
        S.view = LZ_V_MESSAGES;
        lz_rebuild();
    }
}

bool lz_settings_slider_focused(void)
{
    return S.focus == LZ_SET_BRIGHT;
}

void lz_settings_bright_adjust(int delta)
{
    int b = S.settings.bright + delta;
    if(b < 5) b = 5;
    if(b > 100) b = 100;
    if(b == S.settings.bright) return;
    S.settings.bright = b;
    lz_apply_brightness();               /* live backlight update on hardware */
    g_bright_dirty = true;               /* persisted on focus-change / screen-leave */
}
