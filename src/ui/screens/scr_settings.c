/* Settings (airtime scheduler, first-class network toggles, grouped rows)
 * + System (battery ring & stats, opened via Settings -> Device) */
#include "../scroller.h"
#include "../ui.h"
#include "../lq/lq.h"
#include "../../services/appstore.h"
#include "../../services/gps.h"
#include "../../services/mt_preset.h"
#include "../../services/ota.h"
#include <stdio.h>

static const char *TXPOW[]    = { "Low", "Medium", "High", "Max" };
static const int   TXPOW_DBM[] = { 2, 8, 17, 22 };
static const char *MC_PATH[]  = { "1 byte", "2 bytes", "3 bytes" };
static const char *TIMEOUTS[] = { "15s", "30s", "1m", "5m", "Never" };
static const char *KBLIGHT[]  = { "Auto", "On", "Off" };
static lv_obj_t *g_bright_fill;
static lv_obj_t *g_bright_knob;

/* This is a dark-only OS: the Look row cycles Glass/Solid/Outdoor. Wi-Fi opens its own setup screen.
 * Meshtastic is for the US only, its preset has a page of its own (scr_mt_preset.c).
 * MeshCore is fixed to its single public profile. */
static const struct { const char *label, *icon; lq_tile_color_t tile; } SROWS[LZ_SET_N] = {      /* 0, 1: the networks have their own */
    [LZ_SET_AIRTIME]  = { "Airtime split",      LZ_I_GRAPHIC_EQ, LQ_TILE_TEAL   },
    [LZ_SET_TX]       = { "TX power",           LZ_I_CELL_TOWER, LQ_TILE_ORANGE },
    [LZ_SET_MC_PATH]  = { "MeshCore path size", LZ_I_ROUTER,     LQ_TILE_AMBER  },
    [LZ_SET_MT_PRESET] = { "Meshtastic preset", LZ_I_HUB,        LQ_TILE_CYAN   },
    [LZ_SET_WIFI]     = { "Wi-Fi",              LZ_I_WIFI,       LQ_TILE_BLUE   },
    [LZ_SET_SOURCE]   = { "App source",         LZ_I_STOREFRONT, LQ_TILE_PURPLE },
    [LZ_SET_GPS]      = { "GPS",                LZ_I_LOCATION,   LQ_TILE_GREEN  },
    [LZ_SET_POS]      = { "My position",        LZ_I_MAP,        LQ_TILE_CYAN   },
    [LZ_SET_BRIGHT]   = { "Brightness",         LZ_I_BRIGHTNESS, LQ_TILE_AMBER  },
    [LZ_SET_LOOK]     = { "Look",               LZ_I_DARK_MODE,  LQ_TILE_BLUE   },
    [LZ_SET_KEYLIGHT] = { "Keyboard light",     LZ_I_BRIGHTNESS, LQ_TILE_SLATE  },
    [LZ_SET_SLEEP]    = { "Sleep after",        LZ_I_SCHEDULE,   LQ_TILE_VIOLET },
    [LZ_SET_ZONE]     = { "Time zone",          LZ_I_PUBLIC,     LQ_TILE_CYAN   },
    [LZ_SET_TIME]     = { "Set time",           LZ_I_SCHEDULE,   LQ_TILE_BLUE   },
    [LZ_SET_CLOCK]    = { "Clock format",       LZ_I_SCHEDULE,   LQ_TILE_SLATE  },
    [LZ_SET_SAVE]     = { "Power saving",       LZ_I_BOLT,       LQ_TILE_GREEN  },
    [LZ_SET_SYSTEM]   = { "System & battery",   LZ_I_MONITORING, LQ_TILE_SLATE  },
    [LZ_SET_UPDATE]   = { "Software update",    LZ_I_DESCRIPTION, LQ_TILE_GREEN },
    [LZ_SET_TOUCH]    = { "Calibrate touch",    LZ_I_LOCATION,   LQ_TILE_PINK   },
    [LZ_SET_DEV]      = { "Developer Mode",     LZ_I_TERMINAL,   LQ_TILE_RED    },
    [LZ_SET_CARD]     = { "SD card trouble",    LZ_I_FOLDER,     LQ_TILE_RED    },
};

/* Named regions people recognize. Each carries a STANDARD-time offset plus a
 * daylight rule, so the clock follows DST automatically — pick "Eastern" once
 * and it shows EDT in summer, EST in winter. (Arizona/Hawaii don't observe it.) */
static const struct { const char *name; const char *std; const char *dst; int off_min; int rule; } TZ[] = {
    { "Eastern",     "EST",  "EDT",  -300, LZ_DST_US   },
    { "Central",     "CST",  "CDT",  -360, LZ_DST_US   },
    { "Mountain",    "MST",  "MDT",  -420, LZ_DST_US   },
    { "Pacific",     "PST",  "PDT",  -480, LZ_DST_US   },
    { "Alaska",      "AKST", "AKDT", -540, LZ_DST_US   },
    { "Arizona",     "MST",  "MST",  -420, LZ_DST_NONE },
    { "Hawaii",      "HST",  "HST",  -600, LZ_DST_NONE },
    { "UTC",         "UTC",  "UTC",     0, LZ_DST_NONE },
    { "UK",          "GMT",  "BST",     0, LZ_DST_EU   },
    { "Central EU",  "CET",  "CEST",   60, LZ_DST_EU   },
    { "Eastern EU",  "EET",  "EEST",  120, LZ_DST_EU   },
    { "India",       "IST",  "IST",   330, LZ_DST_NONE },
    { "Japan",       "JST",  "JST",   540, LZ_DST_NONE },
    { "Sydney",      "AEST", "AEST",  600, LZ_DST_NONE },
};
#define TZ_COUNT ((int)(sizeof TZ / sizeof TZ[0]))
int lz_tz_offset(int idx) { return TZ[(idx >= 0 && idx < TZ_COUNT) ? idx : 0].off_min; }
/* push the zone at idx into the service (offset + DST rule + abbrevs) */
void lz_tz_apply(int idx)
{
    int i = (idx >= 0 && idx < TZ_COUNT) ? idx : 0;
    lz_svc_set_tz_zone(TZ[i].off_min, TZ[i].rule, TZ[i].std, TZ[i].dst);
}

/* zone lookups for the serial console (`tz <name|abbrev>`) */
static bool tz_ci_eq(const char *a, const char *b)
{
    for(; *a && *b; a++, b++) {
        char ca = *a, cb = *b;
        if(ca >= 'A' && ca <= 'Z') ca += 32;
        if(cb >= 'A' && cb <= 'Z') cb += 32;
        if(ca != cb) return false;
    }
    return *a == *b;
}
int lz_tz_count(void) { return TZ_COUNT; }
const char *lz_tz_name(int idx) { return TZ[(idx >= 0 && idx < TZ_COUNT) ? idx : 0].name; }
int lz_tz_find(const char *s)
{
    for(int i = 0; i < TZ_COUNT; i++)
        if(tz_ci_eq(TZ[i].name, s) || tz_ci_eq(TZ[i].std, s) || tz_ci_eq(TZ[i].dst, s)) return i;
    return -1;
}

static void cycle(int *idx, int n) { *idx = (*idx + 1) % n; }

static const char *airtime_short_label(int mode)
{
    switch(lz_airtime_mode_clamp(mode)) {
        case LZ_AIRTIME_BALANCED: return "Balanced";
        case LZ_AIRTIME_MC_FIRST: return "MC first";
        default: return "MT first";
    }
}

/* focus skips the MeshCore rows while it's locked (Stage 1) */
static bool settings_disabled(int idx) { return (idx == LZ_SET_MC || idx == LZ_SET_MC_PATH) && !LZ_MESHCORE_ENABLED; }

static void settings_activate(int f)
{
    bool persist = true;
    if(settings_disabled(f)) return;               /* MeshCore locked: "Coming soon" */
    switch(f) {
        case LZ_SET_MT: S.net_mt = !S.net_mt; lz_apply_networks(); break;
        case LZ_SET_MC: S.net_mc = !S.net_mc; lz_apply_networks(); break;
        case LZ_SET_AIRTIME: cycle(&S.settings.airtime, LZ_AIRTIME_COUNT); lz_backend_set_airtime(S.settings.airtime); break;
        case LZ_SET_TX: cycle(&S.settings.tx, 4); lz_backend_set_tx_power(TXPOW_DBM[S.settings.tx]); break;
        case LZ_SET_MC_PATH: cycle(&S.settings.mc_path, 3); lz_backend_set_mc_path(S.settings.mc_path); break;
        case LZ_SET_MT_PRESET: lz_open_mt_preset(); return;
        case LZ_SET_WIFI: lz_go(LZ_V_WIFI); return;          /* Wi-Fi setup */
        case LZ_SET_SOURCE: cycle(&S.settings.app_source, LZ_APP_SOURCE_COUNT); lz_as_select(S.settings.app_source); break;
        case LZ_SET_GPS: S.settings.gps = !S.settings.gps; break;
        case LZ_SET_POS: lz_go(LZ_V_POSITION); return;
        case LZ_SET_BRIGHT: return;                          /* slider: left/right adjusts */
        case LZ_SET_LOOK: cycle(&S.settings.look, 3); lq_set_look((lq_look_t)S.settings.look); break;
        case LZ_SET_KEYLIGHT: cycle(&S.settings.kb_light, 3); break;
        case LZ_SET_SLEEP: cycle(&S.settings.timeout, 5); break;
        case LZ_SET_ZONE: lz_go_focus(LZ_V_TZPICK, S.settings.tz_idx); return;
        case LZ_SET_TIME: lz_settime_enter(); lz_go(LZ_V_SETTIME); return;
        case LZ_SET_CLOCK: S.settings.clock24 = !S.settings.clock24; lz_svc_set_clock24(S.settings.clock24); break;
        case LZ_SET_SAVE: S.settings.save = !S.settings.save; break;
        case LZ_SET_SYSTEM: lz_go(LZ_V_SYSTEM); return;
        case LZ_SET_UPDATE: lz_go(LZ_V_UPDATE); return;
        case LZ_SET_TOUCH: S.cal_step = 0; lz_go(LZ_V_TOUCHCAL); return;
        case LZ_SET_DEV: S.settings.developer = !S.settings.developer; break;
        case LZ_SET_CARD: lz_go(LZ_V_STORAGE); return;
        default: persist = false; break;
    }
    if(persist) lz_settings_save();
    lz_rebuild();
}

/* letter shortcuts (hint mode): focus index of each shortcut target */
static const struct { char key; int f; } SKEYS[] = { {'w',LZ_SET_WIFI},{'b',LZ_SET_BRIGHT},{'l',LZ_SET_LOOK},{'k',LZ_SET_KEYLIGHT},
                                                   {'z',LZ_SET_ZONE},{'t',LZ_SET_TIME},{'p',LZ_SET_SAVE},{'s',LZ_SET_SYSTEM} };

bool lz_settings_key(char c)
{
    for(size_t i = 0; i < sizeof SKEYS / sizeof SKEYS[0]; i++) {
        if(SKEYS[i].key != c) continue;
        if(settings_disabled(SKEYS[i].f)) return true;
        S.focus = SKEYS[i].f;
        settings_activate(SKEYS[i].f);   /* jump there and act (cycle value / toggle / open) */
        if(SKEYS[i].f == LZ_SET_BRIGHT) lz_rebuild(); /* slider row: activate does nothing, just show focus */
        return true;
    }
    return false;
}

static void value_chevron(lv_obj_t *row, const char *value) { lq_row_value(row, value); lq_row_chevron(row); }

/* what changes while one looks at it: heard MeshCore nodes, the clock, the battery, the GPS */
enum { LIVE_MC, LIVE_CLOCK, LIVE_BATTERY, LIVE_GPS, LIVE_POS, LIVE_N };
static lv_obj_t *g_live[LIVE_N];     /* labels, NULL = that row is not built yet */
static void live_text(int what, char *out, size_t cap)
{
    if(what == LIVE_MC) {
        int n = lz_svc_node_count(LZ_NET_MC);
        if(!S.net_mc)  snprintf(out, cap, "Disabled \xC2\xB7 history kept");
        else if(n > 0) snprintf(out, cap, "%d node%s heard", n, n == 1 ? "" : "s");
        else           snprintf(out, cap, "Listening for nodes");
    } else if(what == LIVE_CLOCK) {
        char now[12];
        lz_fmt_now(now, sizeof now);
        if(lz_svc_time_source()) snprintf(out, cap, "%s \xC2\xB7 %s", now, lz_svc_time_source_name());
        else                     snprintf(out, cap, "%s", now);
    } else if(what == LIVE_GPS) {
        if(S.settings.gps) lz_gps_text(out, cap);
        else out[0] = 0;                      /* the toggle says so */
    } else if(what == LIVE_POS) {
        snprintf(out, cap, "%s", lz_position_from());
    } else {
        lz_sysinfo_t si;
        lz_svc_sysinfo(&si);
        if(si.battery_pct >= 0) snprintf(out, cap, "%s%d%% \xC2\xB7 %dC", si.battery_est ? "~" : "", si.battery_pct, si.temp_c);
        else                    snprintf(out, cap, "USB \xC2\xB7 %dC", si.temp_c);
    }
}

bool lz_settings_live(void)
{
    for(int i = 0; i < LIVE_N; i++) {
        char s[48];
        if(!g_live[i]) continue;
        live_text(i, s, sizeof s);
        if(!strcmp(s, lv_label_get_text(g_live[i]))) continue;
        lv_label_set_text(g_live[i], s);
        lz_sc_dirty(g_live[i]);               /* LVGL reports no change while it is off screen */
    }
    return true;
}

bool lz_settings_brightness_refresh(void)
{
    if(S.view != LZ_V_SETTINGS || !g_bright_fill || !g_bright_knob) return false;
    lv_obj_set_width(g_bright_fill, lv_pct(S.settings.bright));
    lv_obj_align(g_bright_knob, LV_ALIGN_LEFT_MID,
                 (96 * S.settings.bright) / 100 - 5, 0);
    return true;
}

/* one single-line row; f = its focus index */
static lv_obj_t *settings_row(lv_obj_t *card, int f)
{
    char bval[32];
    lv_obj_t *row = lq_row(card, SROWS[f].label, NULL, S.focus == f, false);
    lq_row_lead_tile(row, SROWS[f].icon, SROWS[f].tile);
    if(S.hints) for(size_t q = 0; q < sizeof SKEYS / sizeof SKEYS[0]; q++)
        if(SKEYS[q].f == f) { char key[2] = { (char)(SKEYS[q].key - 32), 0 }; lq_hint_badge(row, key, LV_ALIGN_LEFT_MID); }
    switch(f) {
        case LZ_SET_AIRTIME: {
            int pref_mt, pref_mc;
            lz_airtime_split_pct(S.settings.airtime, &pref_mt, &pref_mc);
            snprintf(bval, sizeof bval, "%s %d/%d",
                     airtime_short_label(S.settings.airtime), pref_mt, pref_mc);
            value_chevron(row, bval);
            break;
        }
        case LZ_SET_TX: value_chevron(row, TXPOW[S.settings.tx]); break;
        case LZ_SET_MC_PATH: value_chevron(row, MC_PATH[S.settings.mc_path]); break;
        case LZ_SET_MT_PRESET: value_chevron(row, mt_radio_name()); break;
        case LZ_SET_WIFI: value_chevron(row, lz_wifi_connected() ? lz_wifi_connected()
                                  : (lz_wifi_enabled() ? "On" : "Off")); break;
        case LZ_SET_SOURCE: value_chevron(row, lz_app_source_label(S.settings.app_source)); break;
        case LZ_SET_BRIGHT: {
            /* brightness slider (left/right adjusts while focused) */
            lv_obj_t *track = lz_box(row);
            lv_obj_set_size(track, 96, 4);
            lv_obj_set_style_radius(track, 2, 0);
            lv_obj_set_style_bg_color(track, LQ_C_WHITE, 0);
            lv_obj_set_style_bg_opa(track, 36, 0);
            lv_obj_add_flag(track, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
            g_bright_fill = lz_box(track);
            lv_obj_set_size(g_bright_fill, lv_pct(S.settings.bright), 4);
            lv_obj_set_style_radius(g_bright_fill, 2, 0);
            lv_obj_set_style_bg_color(g_bright_fill, LQ_C_MESH, 0);
            lv_obj_set_style_bg_opa(g_bright_fill, LV_OPA_COVER, 0);
            g_bright_knob = lz_dot(track, 11, LQ_C_WHITE);
            lz_settings_brightness_refresh();
            break;
        }
        case LZ_SET_LOOK: {
            static const char *LOOKS[3] = { "Glass", "Solid", "Outdoor" };
            int l = S.settings.look;
            if(l < 0 || l > 2) l = 0;
            value_chevron(row, LOOKS[l]);
            break;
        }
        case LZ_SET_KEYLIGHT: value_chevron(row, KBLIGHT[S.settings.kb_light]); break;
        case LZ_SET_SLEEP: value_chevron(row, TIMEOUTS[S.settings.timeout]); break;
        case LZ_SET_ZONE: { char zb[24]; snprintf(zb, sizeof zb, "%s (%s)",
                       TZ[S.settings.tz_idx].name, lz_svc_tz_abbrev());
                   value_chevron(row, zb); break; }
        case LZ_SET_TIME: case LZ_SET_SYSTEM: case LZ_SET_GPS: case LZ_SET_POS: {
            int what = f == LZ_SET_TIME ? LIVE_CLOCK : f == LZ_SET_GPS ? LIVE_GPS : f == LZ_SET_POS ? LIVE_POS : LIVE_BATTERY;
            live_text(what, bval, sizeof bval);
            lq_row_value(row, bval);
            g_live[what] = lv_obj_get_child(row, -1);
            if(f == LZ_SET_GPS) lq_row_toggle(row, S.settings.gps, false);
            else lq_row_chevron(row);
            break;
        }
        case LZ_SET_CLOCK: value_chevron(row, S.settings.clock24 ? "24-hour" : "12-hour"); break;
        case LZ_SET_SAVE: lq_row_toggle(row, S.settings.save, false); break;
        case LZ_SET_UPDATE:
            if(lz_fw_phase() == LZ_FW_RESTART) lq_row_value(row, "Restart needed");
            else if(lz_fw_running()) lq_row_value(row, "Running");
            lq_row_chevron(row);
            break;
        case LZ_SET_TOUCH: lq_row_chevron(row); break;   /* Calibrate touch (NAV) */
        case LZ_SET_DEV: lq_row_toggle(row, S.settings.developer, false); break;
    }
    lz_nav_track_lens(row, f, LQ_R_ROW);
    return row;
}

void lz_scr_settings(lv_obj_t *root)
{
    g_bright_fill = NULL;
    g_bright_knob = NULL;
    memset(g_live, 0, sizeof g_live);
    bool mt = S.net_mt, mc = S.net_mc && LZ_MESHCORE_ENABLED, both = mt && mc;
    lv_obj_t *body = lq_body(root, false);

    /* --- airtime scheduler card --- */
    int pref_mt, pref_mc;
    lz_airtime_split_pct(S.settings.airtime, &pref_mt, &pref_mc);
    lv_obj_t *air = lq_glass(body, LQ_GLASS_DARK, LQ_R_CARD);
    lv_obj_set_width(air, lv_pct(100));
    lv_obj_set_height(air, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(air, 9, 0);
    lv_obj_set_flex_flow(air, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(air, 6, 0);

    lv_obj_t *ahead = lz_box(air);
    lv_obj_set_width(ahead, lv_pct(100));
    lv_obj_set_height(ahead, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(ahead, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ahead, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lq_label(ahead, "AIRTIME SCHEDULER", LQ_F_LABEL, LQ_INK_MUTED);
    char split_label[36];
    snprintf(split_label, sizeof split_label, "SPLIT %d / %d", pref_mt, pref_mc);
    const char *alabel = both ? split_label : mt ? "MESHTASTIC 100%"
                       : mc ? "MESHCORE 100%" : "IDLE";
    lq_ink_t ink = (both || mt) ? LQ_INK_MESH : mc ? LQ_INK_CORE : LQ_INK_MUTED;
    lq_label(ahead, alabel, LQ_F_LABEL, ink);

    lv_obj_t *abar = lz_box(air);
    lv_obj_set_width(abar, lv_pct(100));
    lv_obj_set_height(abar, 6);
    lv_obj_set_style_radius(abar, 3, 0);
    lv_obj_set_style_bg_color(abar, LQ_C_WHITE, 0);
    lv_obj_set_style_bg_opa(abar, 36, 0);
    lv_obj_set_style_clip_corner(abar, true, 0);
    lv_obj_set_flex_flow(abar, LV_FLEX_FLOW_ROW);
    int mt_pct = mt ? (both ? pref_mt : 100) : 0;
    int mc_pct = mc ? (both ? pref_mc : 100) : 0;
    if(mt_pct) {
        lv_obj_t *seg = lz_box(abar);
        lv_obj_set_size(seg, lv_pct(mt_pct), lv_pct(100));
        lv_obj_set_style_bg_color(seg, LQ_C_MESH, 0);
        lv_obj_set_style_bg_opa(seg, LV_OPA_COVER, 0);
    }
    if(mc_pct) {
        lv_obj_t *seg = lz_box(abar);
        lv_obj_set_size(seg, lv_pct(mc_pct), lv_pct(100));
        lv_obj_set_style_bg_color(seg, LQ_C_CORE, 0);
        lv_obj_set_style_bg_opa(seg, LV_OPA_COVER, 0);
    }

    char note[144];
    if(both)
        snprintf(note, sizeof note, "%s split. Disable one network to give the other full airtime.",
                 lz_airtime_mode_label(S.settings.airtime));
    else if(mt || mc)
        snprintf(note, sizeof note, "One network disabled - the active radio now has full airtime.");
    else
        snprintf(note, sizeof note, "Both networks disabled. Enable one to start receiving.");
    const char *anote = note;
    lv_obj_t *noteL = lq_label(air, anote, LQ_F_META, LQ_INK_MUTED);
    lv_label_set_long_mode(noteL, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(noteL, lv_pct(100));

    /* --- NETWORKS: first-class toggles; flipping these drives the radio's
     *     time-division schedule (both = split, one = 100%) --- */
    lq_section(body, "NETWORKS", NULL, LQ_INK_MUTED);
    lv_obj_t *nets = lq_group(body);
    for(int i = 0; i < 2; i++) {
        bool is_mt = i == 0;
        bool on = is_mt ? mt : mc;
        bool locked = !is_mt && !LZ_MESHCORE_ENABLED;
        char mtsub[48], mcsub[48];
        snprintf(mtsub, sizeof mtsub, "Node %s \xC2\xB7 US \xC2\xB7 %s", lz_svc_identity()->short_name, mt_radio_name());
        live_text(LIVE_MC, mcsub, sizeof mcsub);
        const char *sub = is_mt
            ? (mt ? mtsub : "Disabled \xC2\xB7 history kept")
            : (locked ? "Coming soon" : mcsub);
        lv_obj_t *row = lq_row(nets, is_mt ? "Meshtastic" : "MeshCore", sub, S.focus == i, locked);
        if(!is_mt && !locked) g_live[LIVE_MC] = lv_obj_get_child(lv_obj_get_child(row, 0), 1);
        lq_row_lead_tile(row, is_mt ? LZ_I_HUB : LZ_I_LAN, is_mt ? LQ_TILE_CYAN : LQ_TILE_AMBER);
        lq_row_toggle(row, locked ? false : on, locked);
        lz_nav_track_lens(row, i, LQ_R_ROW);   /* make the toggle respond to touch, not just the trackball */
    }

    /* --- grouped rows --- */
    static const struct { const char *title; int first, count; } GROUPS[6] = {
        { "RADIO",   LZ_SET_AIRTIME, 4 }, { "CONNECTIVITY", LZ_SET_WIFI,   4 },
        { "DISPLAY", LZ_SET_BRIGHT,  4 }, { "TIME",         LZ_SET_ZONE,   3 },
        { "POWER",   LZ_SET_SAVE,    1 }, { "DEVICE",       LZ_SET_SYSTEM, 4 },
    };
    for(int g = 0; g < 6; g++) {
        lq_section(body, GROUPS[g].title, NULL, LQ_INK_MUTED);
        lv_obj_t *card = lq_group(body);
        for(int k = 0; k < GROUPS[g].count; k++) {
            int f = GROUPS[g].first + k;
            if(!settings_disabled(f)) lz_lazy_row(body, card, LQ_ROW_H1, f, settings_row);
        }
        if(g || !LZ_MESHCORE_ENABLED) continue;
        lv_obj_t *hint = lq_label(body, "Path size: use what your local mesh uses. 2 and 3 need repeaters with MeshCore 1.14 or newer.", LQ_F_META, LQ_INK_MUTED);
        lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(hint, lv_pct(100));
        lv_obj_set_style_pad_left(hint, 2, 0);      /* below the title of the section */
    }
    bool trouble = lz_store_held() != 0;
    if(trouble) {
        lq_section(body, "SD CARD", NULL, LQ_INK_MUTED);
        lv_obj_t *row = lq_row(lq_group(body), SROWS[LZ_SET_CARD].label,
                               lz_svc_card_missing() ? "Your name and keys are on a card" : "Some saved files cannot be read",
                               S.focus == LZ_SET_CARD, false);
        lq_row_lead_tile(row, SROWS[LZ_SET_CARD].icon, SROWS[LZ_SET_CARD].tile);
        lq_row_chevron(row);
        lz_nav_track_lens(row, LZ_SET_CARD, LQ_R_ROW);
    }
    /* --- ABOUT (static) --- */
    lq_section(body, "ABOUT", NULL, LQ_INK_MUTED);
    lv_obj_t *brand = lq_obj(body);
    lv_obj_set_size(brand, lv_pct(100), 46);
    lv_obj_center(lq_logo_img(brand));
    lv_obj_t *about = lq_group(body);
    const char *ks[2] = { "Device", "Firmware" };
    const char *vs[2] = { "LilyGo T-Deck", LZ_OS_VERSION };
    for(int i = 0; i < 2; i++) {
        lv_obj_t *r = lq_row(about, ks[i], NULL, false, false);
        lq_row_value(r, vs[i]);
    }

    /* header last so it draws over the scrolling body */
    lv_obj_t *hdr = lq_header(root, "Settings", NULL, true);
    lq_circle_btn(lq_header_right(hdr), LQ_G_SEARCH, false);

    lz_nav_set(1, trouble ? LZ_SET_N : LZ_SET_CARD, settings_activate);
    lz_nav_set_skip(settings_disabled);
}

/* ===== files on the card that cannot be read ===== */

static const struct { unsigned file; const char *title, *lost; } LOST[] = {
    { LZ_FILE_SETTINGS, "Settings",
      "You lose the saved settings, such as brightness and time zone. The ones in use now are saved instead." },
    { LZ_FILE_IDENTITY, "Your name",
      "You lose your saved name and short name and enter them again. Chats and keys stay." },
    { LZ_FILE_MC_KEY, "MeshCore key",
      "You lose your MeshCore key and get a new one. Others will see a new key: to them you are a new "
      "contact. They have to add you again before private messages arrive." },
    { LZ_FILE_MT_KEY, "Meshtastic key",
      "You lose your Meshtastic key and get a new one. Others will see a new key under your old name. Private "
      "messages can fail until they accept it, or remove you and add you again." },
    { LZ_FILE_THREADS, "Chat list",
      "You lose the list of older chats, except the part that could be read. The messages stay on the card: "
      "a chat has them again once someone writes in it." },
    { LZ_FILE_NODES, "People and contacts",
      "You lose the saved people, their keys and your contacts, except the part that could be read. People "
      "come back when they are heard. Contacts you add again." },
    { LZ_FILE_HOME, "Home screen",
      "You lose how you arranged Home. It starts with the normal layout." },
    { LZ_FILE_CHANNELS, "Private channels",
      "You lose the keys of your private channels. To come back you need the link or the key of each one again. "
      "Until then nothing is sent or received in them." },
    { LZ_FILE_CHATS, "Channel chats",
      "You lose the list of chats in private channels. The messages stay on the card, and channels you are in keep a chat." },
    { LZ_FILE_POSITION, "My position",
      "You lose the saved position and in which channels you share it. It is shared nowhere until you turn it on again." },
};
#define LOST_N ((int)(sizeof LOST / sizeof LOST[0]))

static struct { unsigned visit, ask, row[LOST_N]; int n; const char *result; } G;
static const char *const RETRIED[] = {
    [LZ_RETRY_FAILED]     = "It still cannot be read.",
    [LZ_RETRY_SOON]       = "The card is in use. It is tried again in a moment.",
    [LZ_RETRY_INSTALLING] = "An app is being installed. Try again when it is done, or cancel it in the App Store.",
};

static void storage_activate(int idx)
{
    if(G.ask) {                          /* 0 Keep waiting, 1 Set aside */
        unsigned files = G.ask;
        G.ask = 0;
        S.focus = 0;
        if(idx == 1) G.result = lz_storage_give_up(files) ? "Done. It starts afresh." : "That did not work. Nothing was changed.";
    } else if(idx == 0) {
        if(lz_svc_card_missing()) { lz_back(); return; }
        G.result = RETRIED[lz_svc_storage_retry()];
    } else if(idx <= G.n) {
        G.ask = G.row[idx - 1];
        G.result = NULL;
        S.focus = 0;                     /* never the one that gives something up */
    }
    lz_rebuild();
}

static void storage_text(lv_obj_t *body, const char *text, lq_ink_t ink)
{
    lv_obj_t *l = lq_label(body, text, LQ_F_BODY, ink);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, lv_pct(100));
}

static void storage_row(lv_obj_t *g, int idx, const char *title, const char *sub, bool chevron)
{
    lv_obj_t *row = lq_row(g, title, sub, S.focus == idx, false);
    if(chevron) lq_row_chevron(row);
    lz_nav_track_lens(row, idx, LQ_R_ROW);
}

void lz_scr_storage(lv_obj_t *root)
{
    if(G.visit != lz_nav_visit()) { G.visit = lz_nav_visit(); G.ask = 0; G.result = NULL; }
    unsigned held = lz_store_held();
    if(G.ask & ~held) G.ask = 0;         /* it could be read after all */
    if(G.result == RETRIED[LZ_RETRY_SOON] && !lz_svc_storage_asked()) G.result = held ? RETRIED[LZ_RETRY_FAILED] : NULL;
    bool missing = lz_svc_card_missing();
    lv_obj_t *body = lq_body(root, false);
    char t[420];
    G.n = 0;
    int count = 2;
    if(G.ask) {
        const char *lost = missing ? "You go on with a new name and new keys. Others will see a new key: they may have to accept "
                                     "it or add you again before private messages arrive. Without a card nothing is kept when "
                                     "you switch off. The old name and keys stay on the card." : "", *name = "";
        for(int i = 0; i < LOST_N && !missing; i++)
            if(LOST[i].file == G.ask) { lost = LOST[i].lost; name = lz_store_file_name(G.ask); }
        if(missing) snprintf(t, sizeof t, "%s", lost);
        else snprintf(t, sizeof t, "%s\n\nThe old file is not deleted. It is renamed to %s.bad on the card.", lost, name);
        storage_text(body, t, LQ_INK_PRIMARY);
        lv_obj_t *g = lq_group(body);
        storage_row(g, 0, missing ? "No, I will insert the card" : "Keep waiting", missing ? NULL : "Nothing changes. The file may be readable later", false);
        storage_row(g, 1, missing ? "Go on without the card" : "Set this file aside", NULL, false);
    } else {
        if(G.result) storage_text(body, G.result, LQ_INK_PRIMARY);
        if(!held) {
            storage_text(body, "All files on the card can be read.", LQ_INK_PRIMARY);
            count = 0;
        } else {
            storage_text(body, missing ? "Your name and keys are on an SD card, but there is none. Switch off, insert it and switch on. "
                                         "Until then private messages are off."
                               : lz_store_card_state() == LZ_CARD_OTHER ? "This is a different SD card. Insert the first one again, or restart to use this one."
                               : lz_store_card_state() != LZ_CARD_OK ? "The SD card does not answer. Your saved files are untouched."
                               : "These files cannot be read. They are untouched, and new changes to them are not saved. "
                                 "It is tried again from time to time.", LQ_INK_MUTED);
            lv_obj_t *g = lq_group(body);
            storage_row(g, 0, missing ? "Back" : "Try again", NULL, false);
            if(missing) {
                G.row[G.n++] = held;
                storage_row(g, G.n, "I do not have the card any more", NULL, true);
            } else if(lz_store_card_state() == LZ_CARD_OK) {
                for(int i = 0; i < LOST_N; i++) {
                    if(!(held & LOST[i].file)) continue;
                    G.row[G.n++] = LOST[i].file;
                    storage_row(g, G.n, LOST[i].title, "Cannot be read", true);
                }
            }
            count = 1 + G.n;
        }
    }
    const char *title = "SD card";
    for(int i = 0; i < LOST_N; i++) if(!missing && LOST[i].file == G.ask) title = LOST[i].title;
    lq_header(root, title, NULL, true);
    lz_nav_set(1, count, count ? storage_activate : NULL);
}

/* ===== System ===== */

static lz_sysinfo_t g_sys_shown;
static lv_obj_t *g_uptime_lbl;   /* updated in place each second (no rebuild -> no scroll jump) */
static void fmt_uptime(uint32_t up, char *b, size_t n)
{
    if(up >= 86400) snprintf(b, n, "%ud %02u:%02u", up/86400, (up%86400)/3600, (up%3600)/60);
    else            snprintf(b, n, "%02u:%02u:%02u", up/3600, (up%3600)/60, up%60);
}
static void system_refresh_cb(lv_timer_t *tm)
{
    (void)tm;
    if(S.view != LZ_V_SYSTEM || !g_uptime_lbl) return;
    lz_sysinfo_t si; lz_svc_sysinfo(&si);
    if(si.usb != g_sys_shown.usb || si.battery_est != g_sys_shown.battery_est || si.battery_pct != g_sys_shown.battery_pct) {
        g_sys_shown = si;                     /* asks once */
        lz_svc_ui_later();
        return;
    }
    char upv[20]; fmt_uptime(si.uptime_s, upv, sizeof upv);
    lv_label_set_text(g_uptime_lbl, upv);     /* live tick, scroll position kept */
    lz_sc_dirty(g_uptime_lbl);                /* LVGL reports no change while it is off screen */
}
static void system_timer_del_cb(lv_event_t *e) { lv_timer_del((lv_timer_t *)lv_event_get_user_data(e)); }

void lz_scr_system(lv_obj_t *root)
{
    lv_obj_t *body = lq_body(root, false);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_column(body, 8, 0);

    /* ---- LEFT: battery ring + power summary ---- */
    lv_obj_t *left = lq_obj(body);
    lv_obj_set_size(left, 120, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(left, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(left, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(left, 4, 0);

    /* real values from the platform (sim shows demo numbers) */
    lz_sysinfo_t si; lz_svc_sysinfo(&si);
    g_sys_shown = si;
    bool have_batt = si.battery_pct >= 0;
    lv_obj_t *ring = lq_ring(left, 72, have_batt ? si.battery_pct : 0, 7);
    char rpb[8]; if(have_batt) snprintf(rpb, sizeof rpb, "%s%d%%", si.battery_est ? "~" : "", si.battery_pct);
    else snprintf(rpb, sizeof rpb, "USB");
    lv_obj_t *rp = lq_label(ring, rpb, LQ_F_HERO, LQ_INK_PRIMARY);
    lv_obj_align(rp, LV_ALIGN_CENTER, 0, -5);
    char rvb[10]; snprintf(rvb, sizeof rvb, "%.2f V", (double)si.battery_v);
    lv_obj_t *rv = lq_label(ring, rvb, LQ_F_META, LQ_INK_MUTED);
    lv_obj_align(rv, LV_ALIGN_CENTER, 0, 14);

    lq_label(left, si.usb ? "On USB power" : (have_batt ? "On battery" : "Powered"),
             LQ_F_HEAD, LQ_INK_PRIMARY);

    /* health baseline from resting voltage: a healthy LiPo sits ~3.7-4.2V under
     * light load; sustained low voltage means it needs service/charging */
    const char *health;
    if(si.usb)                    { health = "Charging over USB"; }
    else if(si.battery_v >= 3.7f) { health = "Battery healthy"; }
    else if(si.battery_v >= 3.4f) { health = "Battery OK"; }
    else if(si.battery_v >= 3.2f) { health = "Battery low"; }
    else                          { health = "Service battery"; }
    lq_chip(left, health, false, LQ_NET_NONE, NULL);

    /* ---- RIGHT: live stat card ---- */
    lv_obj_t *card = lq_glass(body, LQ_GLASS_DARK, LQ_R_CARD);
    lv_obj_set_flex_grow(card, 1);
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(card, 9, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(card, 6, 0);

    char cpuv[16], ramv[24], flashv[24], tempv[12], upv[20], utilv[12];
    snprintf(cpuv, sizeof cpuv, "%d MHz", si.cpu_mhz);
    snprintf(ramv, sizeof ramv, "%d / %d KB", si.ram_used_kb, si.ram_total_kb);
    snprintf(flashv, sizeof flashv, "%.1f / %.1f MB", si.flash_used_kb / 1024.0, si.flash_total_kb / 1024.0);
    snprintf(tempv, sizeof tempv, "%d \xC2\xB0""C", si.temp_c);
    fmt_uptime(si.uptime_s, upv, sizeof upv);
    lz_radio_stats_t rs; lz_svc_radio_stats(&rs);
    snprintf(utilv, sizeof utilv, "%.1f%%", (double)rs.util_pct);
    struct { const char *label, *value; int pct; bool bar; } rows[6] = {
        { "CPU",           cpuv,   0,  false },
        { "RAM",           ramv,   si.ram_total_kb ? si.ram_used_kb * 100 / si.ram_total_kb : 0, true },
        { "Flash",         flashv, si.flash_total_kb ? si.flash_used_kb * 100 / si.flash_total_kb : 0, true },
        { "Temperature",   tempv,  0,  false },
        { "Uptime",        upv,    0,  false },
        { "Air utilization", utilv, (int)rs.util_pct, true },
    };
    for(int i = 0; i < 6; i++) {
        lv_obj_t *st = lq_obj(card);
        lv_obj_set_width(st, lv_pct(100));
        lv_obj_set_height(st, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(st, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(st, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lq_label(st, rows[i].label, LQ_F_ROW, LQ_INK_PRIMARY);
        lv_obj_t *vlbl = lq_label(st, rows[i].value, LQ_F_ROW, LQ_INK_MUTED);
        if(i == 4) g_uptime_lbl = vlbl;   /* the per-second live tick target */
        if(!rows[i].bar) continue;
        int p = rows[i].pct; if(p < 0) p = 0; if(p > 100) p = 100;
        lq_progress(card, lv_pct(100), p);   /* full-width bar under the row */
    }

    /* header last so it draws on top of the body */
    lq_header(root, "System", "Settings", true);

    lz_nav_set(1, 0, NULL);

    /* refresh once a second so uptime + live stats keep counting on this page */
    lv_timer_t *tm = lv_timer_create(system_refresh_cb, 1000, NULL);
    lv_obj_add_event_cb(body, system_timer_del_cb, LV_EVENT_DELETE, tm);
}

/* ===== Timezone picker (scrollable list) ===== */

static void tzpick_activate(int idx)
{
    if(idx < 0 || idx >= TZ_COUNT) return;
    S.settings.tz_idx = idx;
    lz_tz_apply(idx);
    lz_settings_save();
    lz_back();
}

void lz_scr_tzpick(lv_obj_t *root)
{
    lv_obj_t *body = lq_body(root, false);
    lv_obj_t *g = lq_group(body);

    for(int i = 0; i < TZ_COUNT; i++) {
        lv_obj_t *row = lq_row(g, TZ[i].name, NULL, i == S.focus, false);
        int off = TZ[i].off_min;
        char ob[32];
        int oh = off / 60, om = (off < 0 ? -off : off) % 60;
        const char *dst = TZ[i].rule != LZ_DST_NONE ? " \xC2\xB7 DST" : "";
        if(off == 0) snprintf(ob, sizeof ob, "UTC%s", dst);
        else snprintf(ob, sizeof ob, "UTC%+d:%02d%s", oh, om, dst);
        lq_row_value(row, ob);
        if(i == S.settings.tz_idx) lq_label(row, LQ_G_CHECK, LQ_I_ROW, LQ_INK_MESH);
        lz_nav_track_lens(row, i, LQ_R_ROW);
    }

    /* header last so it draws over the scrolling body */
    char sub[64];
    snprintf(sub, sizeof sub, "%s (%s)", TZ[S.settings.tz_idx].name, lz_svc_tz_abbrev());
    lv_obj_t *hdr = lq_header(root, "Time zone", sub, true);
    lq_circle_btn(lq_header_right(hdr), LQ_G_SEARCH, false);

    lz_nav_set(1, TZ_COUNT, tzpick_activate);
}

/* ===== Manual set-time editor ===== */

static int st_y, st_mo, st_d, st_h, st_mi, st_field;   /* 0 Y,1 Mo,2 D,3 H,4 Mi */
static const int MONTH_DAYS[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };

void lz_settime_enter(void)
{
    lz_svc_get_clock(&st_y, &st_mo, &st_d, &st_h, &st_mi);
    if(st_y < 2024) st_y = 2026;          /* sane default if never synced */
    st_field = 3;                          /* start on the hour */
}

static int days_in(int y, int mo)
{
    int dd = MONTH_DAYS[(mo - 1) % 12];
    if(mo == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) dd = 29;
    return dd;
}

void lz_settime_key(lz_key_t k, char c)
{
    (void)c;
    int delta = (k == LZ_K_UP) ? 1 : (k == LZ_K_DOWN) ? -1 : 0;
    if(k == LZ_K_LEFT)  { if(st_field > 0) st_field--; else { lz_back(); return; } lz_rebuild(); return; }
    if(k == LZ_K_RIGHT) { if(st_field < 4) st_field++; lz_rebuild(); return; }
    if(k == LZ_K_DEL)   { lz_back(); return; }
    if(k == LZ_K_ENTER) { lz_svc_set_clock(st_y, st_mo, st_d, st_h, st_mi); lz_back(); return; }
    if(delta) {
        switch(st_field) {
            case 0: st_y += delta; if(st_y < 2024) st_y = 2024; if(st_y > 2099) st_y = 2099; break;
            case 1: st_mo += delta; if(st_mo < 1) st_mo = 12; if(st_mo > 12) st_mo = 1; break;
            case 2: { int dd = days_in(st_y, st_mo); st_d += delta; if(st_d < 1) st_d = dd; if(st_d > dd) st_d = 1; break; }
            case 3: st_h += delta; if(st_h < 0) st_h = 23; if(st_h > 23) st_h = 0; break;
            case 4: st_mi += delta; if(st_mi < 0) st_mi = 59; if(st_mi > 59) st_mi = 0; break;
        }
        lz_rebuild();
    }
}

void lz_scr_settime(lv_obj_t *root)
{
    lv_obj_t *body = lq_body(root, false);
    lv_obj_set_flex_align(body, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(body, 9, 0);
    lv_obj_set_style_pad_top(body, 60, 0);

    /* HH : MM */
    lv_obj_t *time_row = lq_obj(body);
    lv_obj_set_size(time_row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(time_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(time_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(time_row, 8, 0);
    int tvals[2] = { st_h, st_mi };
    for(int f = 0; f < 2; f++) {
        if(f == 1) lv_obj_set_style_pad_bottom(lq_label(time_row, ":", LQ_F_HERO, LQ_INK_MUTED), 5, 0);   /* mid-digit */
        int field = (f == 0) ? 3 : 4;
        bool focused = (st_field == field);
        char v[4]; snprintf(v, sizeof v, "%02d", tvals[f]);
        lv_obj_t *cell = lq_glass(time_row, focused ? LQ_GLASS_LIGHT : LQ_GLASS_DARK, LQ_R_CARD);
        lv_obj_set_size(cell, 54, 48);
        lv_obj_t *t = lq_label(cell, v, LQ_F_HERO, LQ_INK_PRIMARY);
        lv_obj_set_style_pad_bottom(t, 1, 0);   /* the 22 px digits sit a pixel low in their line */
        lv_obj_center(t);
        if(focused) lq_lens_target(cell, LQ_R_CARD);
    }

    /* date Mo - D - Y */
    static const char *MON[12] = { "Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec" };
    lv_obj_t *date_row = lq_obj(body);
    lv_obj_set_size(date_row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(date_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(date_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(date_row, 6, 0);
    char yb[6], db[4]; snprintf(yb, sizeof yb, "%d", st_y); snprintf(db, sizeof db, "%d", st_d);
    const char *dvals[3] = { MON[(st_mo - 1) % 12], db, yb };
    int dfields[3] = { 1, 2, 0 };
    for(int i = 0; i < 3; i++) {
        bool focused = (st_field == dfields[i]);
        lv_obj_t *cell = lq_glass(date_row, focused ? LQ_GLASS_LIGHT : LQ_GLASS_DARK, LQ_R_CAPSULE);
        lv_obj_set_size(cell, 56, 25);
        lv_obj_t *t = lq_label(cell, dvals[i], LQ_F_BODY, LQ_INK_PRIMARY);
        lv_obj_center(t);
        if(focused) lq_lens_target(cell, LQ_R_CAPSULE);
    }

    lq_label(body, "Or connect to Wi-Fi to set it automatically", LQ_F_META, LQ_INK_MUTED);

    /* header last so it draws over the body */
    static const char *const FROM[] = { "Not set yet", "From the mesh, not verified", "From Wi-Fi",
                                        "From the phone", "Set by hand" };
    lq_header(root, "Set time", FROM[lz_svc_time_source()], true);

    /* hint bar on top of everything, created last */
    static const lq_hint_t HINTS[3] = {
        { "Ball", "Roll to change" },
        { "L/R", "Move" },
        { "Click", "Save" },
    };
    lq_hintbar(root, HINTS, 3);

    lz_nav_set(1, 0, NULL);   /* keys handled by lz_settime_key */
}
