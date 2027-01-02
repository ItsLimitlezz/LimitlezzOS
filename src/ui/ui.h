/**
 * LimitlezzOS UI core — trackball-first navigation engine.
 *
 * Focus model (from the design README): exactly one focusable element is
 * highlighted at all times. Grids are row-major with `cols` columns:
 * up = i-cols, down = i+cols, left = i-1, right = i+1 (clamped, no row
 * wrap). On screens with no focusables, up/down scroll the list.
 */
#ifndef LZ_UI_H
#define LZ_UI_H

#include "lvgl.h"
#include "data.h"
#include "theme.h"
#include "../services/mesh.h"
#include "../services/wifi.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    LZ_V_ONBOARD, LZ_V_LOCK, LZ_V_HOME, LZ_V_MESSAGES, LZ_V_CONVO,
    LZ_V_MESHTASTIC, LZ_V_MESHCORE, LZ_V_APPSTORE,
    LZ_V_LOCALAPP, LZ_V_LOCALAPP_RUN, LZ_V_CONTACTS, LZ_V_CONTACT, LZ_V_SETTINGS,
    LZ_V_SYSTEM, LZ_V_TERMINAL, LZ_V_FILES, LZ_V_WIFI, LZ_V_SETTIME, LZ_V_TZPICK,
    LZ_V_TOUCHCAL,
    LZ_V_CONTROL,
    LZ_V_SEARCH,
    LZ_V_STORAGE,          /* files on the card that cannot be read */
    LZ_V_STOREAPP,
    LZ_V_CHANNEL,          /* one private channel */
    LZ_V_CHANNEL_ADD,
    LZ_V_COMPANION,        /* the Meshtastic app on a phone: Bluetooth, USB, paired phones */
    LZ_V_POSITION,         /* where we are */
    LZ_V_MTPRESET,
    LZ_V_TRACE,            /* the path to a Meshtastic device */
    LZ_V_UPDATE,           /* software update over Wi-Fi */
    LZ_V_COUNT
} lz_view_t;

typedef enum {
    LZ_K_UP, LZ_K_DOWN, LZ_K_LEFT, LZ_K_RIGHT,
    LZ_K_ENTER, LZ_K_BACK, LZ_K_CHAR,
    LZ_K_DEL    /* keyboard backspace: delete a char in text fields, else back */
} lz_key_t;

typedef enum { LZ_TAB_DMS, LZ_TAB_CHANNELS } lz_msg_tab_t;
typedef enum { LZ_FILT_ALL, LZ_FILT_MT, LZ_FILT_MC } lz_filter_t;

#define LZ_DRAFT_MAX   64
#define LZ_SENT_MAX    8

typedef struct {
    lz_view_t view;
    int focus;
    lz_view_t nav_stack[8];
    int nav_depth;

    bool net_mt, net_mc;

    lz_msg_tab_t msg_tab;
    lz_filter_t  msg_filter;
    bool hints;                           /* '?' shows shortcut badges */

    lz_thread_rt *convo;                      /* open conversation (service-owned) */
    char draft[LZ_DRAFT_MAX];

    /* first-boot onboarding */
    int  ob_step;                             /* 0 long name, 1 short, 2 nets, 3 done */
    char ob_long[24];
    char ob_short[6];

    /* wifi password entry */
    bool wifi_pw_mode;
    char wifi_pw_ssid[33];

    /* universal search query (typed anywhere on Home) */
    char search_q[24];

    int mt_tab;            /* 0 nodes, 1 channels  */
    int mc_tab;            /* 0 contacts, 1 rooms  */
    lz_node_rt *contact_sel;
    lz_local_app_t local_app_sel;
    lz_local_app_session_t local_app_run;
    int home_page;         /* page of Home on screen */
    int cal_step;          /* touch calibration: which target (0..2) */

    struct {
        int airtime, tx;                      /* cycle indices */
        int mt_preset, mt_slot;               /* Meshtastic: as in lz_mt_radio_set(), which changes them */
        int mc_path;                          /* MeshCore path IDs of 1, 2 or 3 bytes: 0-2 */
        bool wifi, gps, dark, save;
        int bright;                           /* 5..100 */
        int look;                             /* lq_look_t: 0 Glass, 1 Solid, 2 Outdoor */
        int timeout;                          /* cycle index */
        int kb_light;                         /* 0 Auto, 1 On, 2 Off */
        int tz_idx;                           /* timezone: offset hours = tz_idx - 12 */
        bool clock24;                         /* 24-hour vs 12-hour (AM/PM) */
        bool developer;                       /* show power-user tools on Home */
        int app_source;                       /* LZ_APP_SOURCE_* */
    } settings;
} lz_state_t;

extern lz_state_t S;

/* --- engine --- */
void lz_ui_init(lv_obj_t *root);
/* staged boot: first frame without storage, then settings and chats */
void lz_ui_init_early(lv_obj_t *root, int look, int bright);
void lz_ui_ready(void);
void lz_ui_key(lz_key_t k, char c);
void lz_go(lz_view_t v);
void lz_go_focus(lz_view_t v, int focus);   /* same, opening with this item focused */
void lz_back(void);
unsigned lz_nav_visit(void);            /* changes on every lz_go/lz_back: key for what a screen
                                         * loads once per visit, not on every rebuild */
void lz_glide_step(lv_indev_t *indev, bool pressed, uint32_t now_ms);   /* glide.c */

/* press.c: lights up what the finger is on, and knows a slide. For the pointer driver's feedback_cb */
#define LZ_FLAG_TAPPABLE LV_OBJ_FLAG_USER_1        /* set by lz_nav_track() and lz_on_click() */
#define LZ_FLAG_SECRET LV_OBJ_FLAG_USER_2          /* a label with a key: the screen dump says so instead */
void lz_press_feedback(lv_indev_drv_t *drv, uint8_t code);
void lz_press_aim(const lv_indev_t *indev, const lv_indev_data_t *data);   /* at the end of its read_cb */
bool lz_press_slid(void);                          /* for handlers of taps and long presses: this touch is a slide */
lv_obj_t *lz_press_lit(void);                      /* for the tests */
int  lz_nav_radius(const lv_obj_t *obj);           /* corners of its focus lens, -1 = its own */
void lz_rebuild(void);
void lz_ui_refresh(void);       /* for lz_svc_set_dirty_cb(): rebuilds only if news changes more than a screen can show in place */
void lz_ui_watched(void);       /* a mirror was switched on: it must not get the picture from before the sleep */
bool lz_ui_take_rebuilt(void);  /* true once after each rebuild: the next refresh shows a new screen */
void lz_apply_networks(void);   /* push net_mt/net_mc to the radio TDM scheduler */
void lz_settings_save(void);    /* persist user-facing settings after a change */

/* Registered by each screen during build */
void lz_nav_set(int cols, int count, void (*activate)(int idx));
void lz_nav_set_skip(bool (*is_disabled)(int idx));   /* focus skips these indices */
void lz_nav_set_scroll(lv_obj_t *scroll_container);
lv_obj_t *lz_nav_scroll(void);                     /* the list of this screen, or NULL */
void lz_nav_track(lv_obj_t *obj, int idx);    /* scrolled into view when focused; tap = select */
/* Same, and opts the item in to moving the focus without a rebuild: use it only
 * when the focus lens (this radius, same as its lq_lens_target()) is the ONLY
 * thing the screen draws differently for the focused item. */
void lz_nav_track_lens(lv_obj_t *obj, int idx, int radius);
void lz_nav_forget_place(void);               /* the list shows something else now: start at its top */
void lz_nav_tab_changed(void);                /* S.*_tab was changed: show that tab where it was left */
int  lz_nav_kept_scroll(void);                /* offset this screen will be scrolled to (vlist) */
/* A sorted list is built again: was[] and now[] are what its rows show. If it is
 * scrolled, the rows on the screen stay in their place, and the focus on its row. */
void lz_nav_follow(void *const *was, int was_n, void *const *now, int n, int stride);
bool lz_nav_returning(void);                  /* true while lz_back() builds the screen */
void lz_nav_untrack(lv_obj_t *obj);           /* a tracked object is about to be deleted (vlist) */
void lz_on_click(lv_obj_t *obj, void (*fn)(void));  /* tap handler for chrome elements */
void lz_on_swipe(lv_obj_t *obj, void (*fn)(void));  /* for a slide that starts there, which lz_on_click() ignores */
void lz_on_press(lv_obj_t *obj, void (*fn)(void));   /* at touch-down: only where no swipe or long press can start */

/* Rows built only once they come near the viewport (lazy.c). cb creates the row
 * in `parent`, `height` px tall, tracks it with lz_nav_track_lens() and returns it. */
typedef lv_obj_t *(*lz_lazy_cb)(lv_obj_t *parent, int idx);
void lz_lazy_row(lv_obj_t *body, lv_obj_t *parent, int height, int idx, lz_lazy_cb cb);
bool lz_lazy_fill(void);     /* build what is visible now, true if anything was missing;
                              * scrolling does it by itself */
void lz_lazy_again(lv_obj_t *parent, int child, int idx, lz_lazy_cb cb);    /* this row shows something else now: then lz_lazy_fill() */
void lz_lazy_reset(void);    /* the screen is about to be deleted */

/* read-only view of the engine, for debugging tools (ui_debug, mirror) */
lv_obj_t *lz_ui_root(void);
lv_obj_t *lz_nav_focus_obj(void);             /* focused object, or NULL */
void lz_nav_focus_is(lv_obj_t *obj);          /* Home: tell the engine which object has the focus */
int  lz_nav_count(void);
int  lz_nav_cols(void);
#ifdef LZ_TARGET_SIM
void lz_nav_set_fast(bool on);                /* tests: off = every focus step rebuilds */
bool lz_nav_fast(void);
#endif
unsigned lz_rebuild_count(void);              /* how often the screen was built since boot */

/* News from the radio: each of these changes on its screen what is no longer right,
 * or returns false if that takes a rebuild. To find out, they keep a hash of what
 * was shown (the record itself, so that no change is missed). */
bool lz_lock_live(void);
bool lz_home_live(void);
bool lz_messages_live(void);
bool lz_convo_live(void);
bool lz_networks_live(void);
bool lz_contacts_live(void);
bool lz_contact_live(void);
void lz_trace_row(lv_obj_t *parent, const lz_node_rt *n, int idx);      /* on the contact page */
void lz_trace_row_live(void);
void lz_open_trace(const lz_node_rt *n);
bool lz_trace_live(void);
bool lz_settings_live(void);
uint32_t lz_hash(uint32_t h, const void *p, size_t n);      /* FNV-1a; h = 0 to begin */
uint32_t lz_node_look(const lz_node_rt *n);                  /* for the rows of the node lists */

/* --- shared widgets / helpers --- */
lv_obj_t *lz_box(lv_obj_t *parent);                       /* plain styleless container */
lv_obj_t *lz_text(lv_obj_t *parent, const char *txt, const lv_font_t *font, lv_color_t color);
lv_obj_t *lz_icon(lv_obj_t *parent, const char *glyph, const lv_font_t *font, lv_color_t color);
lv_obj_t *lz_navbar(lv_obj_t *parent, const char *title, const char *back_label);
lv_obj_t *lz_row(lv_obj_t *parent, bool focused);         /* focus-ring list row */
lv_obj_t *lz_card(lv_obj_t *parent);                      /* inset-bordered card */
lv_obj_t *lz_dot(lv_obj_t *parent, int size, lv_color_t color);
lv_obj_t *lz_toggle(lv_obj_t *parent, bool on, lv_color_t on_color);
lv_obj_t *lz_vflex(lv_obj_t *parent);                     /* scrollable column body */
void      lz_status_bar(lv_obj_t *parent);
lv_obj_t *lz_battery_glyph(lv_obj_t *parent);   /* iPhone-style battery; caller aligns */

/* --- screen builders (screens/) --- */
void lz_scr_onboard(lv_obj_t *root);
void lz_onboard_advance(void);              /* commit current step (Enter / Continue) */
void lz_scr_lock(lv_obj_t *root);
void lz_scr_home(lv_obj_t *root);
#define LZ_HOME_FOCUS 8                      /* first dock slot: where the focus starts on Home */
bool lz_home_key(lz_key_t k, char c);        /* Home does its own focus steps and page flips */
bool lz_home_back(void);                     /* leaves the picker / edit mode; false = plain Home */
bool lz_home_editing(void);
void lz_home_storage_ready(void);            /* read the saved layout (again) */
void lz_home_storage_again(void);
void lz_home_storage_fresh(void);
bool lz_storage_give_up(unsigned files);   /* LZ_FILE_*: held files the user gives up on */
void lz_scr_storage(lv_obj_t *root);
void lz_scr_messages(lv_obj_t *root);
bool lz_messages_key(char c);             /* single-key shortcuts on Messages */
/* the rows of Settings: their focus indices, in the order on the screen. The last one is only
 * there while files on the SD card cannot be read */
enum { LZ_SET_MT, LZ_SET_MC, LZ_SET_AIRTIME, LZ_SET_TX, LZ_SET_MC_PATH, LZ_SET_MT_PRESET, LZ_SET_WIFI,
       LZ_SET_SOURCE, LZ_SET_GPS, LZ_SET_POS, LZ_SET_BRIGHT, LZ_SET_LOOK, LZ_SET_KEYLIGHT, LZ_SET_SLEEP, LZ_SET_ZONE, LZ_SET_TIME, LZ_SET_CLOCK,
       LZ_SET_SAVE, LZ_SET_SYSTEM, LZ_SET_UPDATE, LZ_SET_TOUCH, LZ_SET_DEV, LZ_SET_CARD, LZ_SET_N };
bool lz_settings_key(char c);             /* Settings: letter jumps */
bool lz_networks_key(char c);             /* Meshtastic/MeshCore tab keys */
bool lz_contacts_key(char c);             /* Contacts: 1-9 open a contact */
void lz_scr_convo(lv_obj_t *root);
bool lz_convo_draft_refresh(void);       /* update compose text without a full rebuild */
bool lz_onboard_name_refresh(void);      /* same for the onboarding name field; false = rebuild needed */
bool lz_wifi_pw_refresh(void);           /* same for the Wi-Fi password field */
void lz_quick_fill(int i);
bool lz_convo_pick_key(lz_key_t k);      /* the emoji picker of a chat: true = it took the key */
void lz_convo_pick_close(void);          /* the next chat opens without it */
void lz_scr_meshtastic(lv_obj_t *root);
void lz_scr_meshcore(lv_obj_t *root);
void lz_scr_channel(lv_obj_t *root);      /* one private channel */
void lz_scr_channel_add(lv_obj_t *root);
void lz_scr_mt_preset(lv_obj_t *root);
void lz_open_mt_preset(void);
void lz_ask_mt_preset(int preset, int slot);           /* opens it with the question whether to change to this */
bool lz_mt_preset_live(void);
bool lz_mt_preset_back(void);             /* as lz_channel_back() */
bool lz_mt_preset_key(lz_key_t k, char c); /* true = taken: a digit of the frequency slot */
void lz_open_channel(uint32_t id, const char *note);   /* note: shown on top, or NULL */
bool lz_channel_live(void);
bool lz_channel_back(void);               /* a step back within these two; false = leave the screen */
bool lz_channel_typing(void);
void lz_channel_key(lz_key_t k, char c);  /* while lz_channel_typing() */
void lz_scr_companion(lv_obj_t *root);
bool lz_companion_live(void);
bool lz_companion_back(void);             /* out of its question */
const char *lz_companion_phones(void);    /* "2 phones paired" */
void lz_ui_note(const char *title, const char *text);      /* for a moment, on top of all screens */
void lz_phone_start(void);                /* phone.c: the PIN and the note, on top of all screens */
bool lz_phone_key(lz_key_t k);            /* the PIN is shown, and takes the keys */
void lz_channels_tidy(void);              /* before each build: wipes what was typed on a screen that is gone */
void lz_update_follow(void);             /* picks up what an update job brings, also when its page is not open */
void lz_scr_update(lv_obj_t *root);       /* Settings -> Software update */
void lz_scr_position(lv_obj_t *root);     /* Settings -> My position */
const char *lz_position_from(void);       /* "GPS", "Typed in", "Not known" */
bool lz_position_live(void);
bool lz_position_back(void);
bool lz_position_typing(void);
void lz_position_key(lz_key_t k, char c);
void lz_position_tidy(void);
/* One shared copy of the app lists. On the stack they took 6 KB of the loop's 8,
 * and reading a manifest needs 2 more: opening the App Store crashed. */
typedef struct {
    lz_local_app_t       apps[LZ_MAX_LOCAL_APPS];
    lz_local_app_issue_t issues[LZ_MAX_LOCAL_APP_ISSUES];
    lz_kept_data_t       kept[LZ_MAX_LOCAL_APPS];
} lz_app_lists_t;
lz_app_lists_t *lz_app_lists(void);
void lz_scr_appstore(lv_obj_t *root);
void lz_scr_store_app(lv_obj_t *root);   /* one app of the store */
void lz_store_open(const char *id);
void lz_store_follow(void);              /* a store job was started: show how it goes */
void lz_scr_local_app(lv_obj_t *root);
void lz_scr_local_app_run(lv_obj_t *root);
void lz_open_local_app(const lz_local_app_t *app);
void lz_open_app_details(const lz_local_app_t *app);
void lz_start_local_app(void);
void lz_stop_local_app(void);
void lz_scr_app_run(lv_obj_t *root);     /* scripted app: the OS bar and the app's canvas */
void lz_app_run_begin(void);              /* the selected app is about to open */
bool lz_app_run_key(lz_key_t k, char c); /* true = the app takes this key */
bool lz_app_run_closing(void);           /* its task and memory are not gone yet */
bool lz_app_run_keep(void);              /* before a rebuild: true = the running app's screen stays as it is */
void lz_scr_contacts(lv_obj_t *root);
void lz_scr_contact(lv_obj_t *root);
void lz_scr_trace(lv_obj_t *root);
void lz_scr_settings(lv_obj_t *root);
void lz_scr_system(lv_obj_t *root);
void lz_scr_terminal(lv_obj_t *root);
void lz_scr_files(lv_obj_t *root);
void lz_scr_wifi(lv_obj_t *root);
void lz_scr_settime(lv_obj_t *root);
int  lz_tz_offset(int idx);             /* standard offset (min) for a timezone index */
void lz_tz_apply(int idx);              /* push zone (offset+DST rule) into the service */
int  lz_tz_count(void);
const char *lz_tz_name(int idx);
int  lz_tz_find(const char *s);         /* by region name or abbrev; -1 if none */
void lz_scr_tzpick(lv_obj_t *root);     /* timezone picker list */
void lz_scr_touchcal(lv_obj_t *root);   /* 3-tap touch calibration */
void lz_scr_control(lv_obj_t *root);    /* Control Center: quick toggles + airtime */
void lz_scr_search(lv_obj_t *root);     /* universal search results screen */
bool lz_search_key(lz_key_t k, char c); /* search screen keyboard handling */
#define LZ_CAL_MARGIN 26                 /* target inset from the screen edges */
void lz_settime_enter(void);            /* load current clock into the editor */
void lz_settime_key(lz_key_t k, char c);

/* open a network-bound conversation (Messages rows, Contact detail "Message") */
void lz_open_convo(lz_thread_rt *t);

/* manual lock (sym+L keyboard shortcut) — jump to the lock screen */
void lz_lock(void);

/* interactive serial console (Terminal app) keyboard handling */
void lz_term_key(lz_key_t k, char c);

/* "mc login <peer> <password>": copy in -> out with every password character as '*' */
void lz_term_mask_login(const char *in, char *out, size_t cap);

/* screen-timeout ("Sleep after"): the platform loop calls lz_idle_tick()
 * each frame; any input calls lz_note_activity(). On timeout the screen
 * dims (via the backlight cb) and the OS returns to the lock screen. */
void lz_note_activity(void);
void lz_idle_tick(void);
bool lz_is_dimmed(void);    /* true while asleep (first tap should only wake) */
void lz_set_backlight_cb(void (*fn)(int pct));   /* hardware backlight control */
void lz_apply_brightness(void);                  /* push the brightness setting now */

/* settings helpers shared between key handling and the settings screen */
bool lz_settings_slider_focused(void);
void lz_settings_bright_adjust(int delta);
bool lz_settings_brightness_refresh(void);  /* update Settings slider without rebuilding */

#ifdef __cplusplus
}
#endif

#endif
