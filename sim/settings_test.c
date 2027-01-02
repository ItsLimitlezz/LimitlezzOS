/**
 * The rows of Settings (part of `program --selftest`): Enter, a row's letter and the search reach the
 * row that says so on the screen, and change what it is for and nothing else.
 */
#include "lvgl.h"
#include "ui/ui.h"
#include "ui/search.h"
#include "services/mesh.h"
#include <stdio.h>
#include <string.h>

#define VALUE(m) &S.m, sizeof S.m, LZ_V_SETTINGS
static const struct row { const char *label; const void *value; size_t size; lz_view_t opens; char key; const char *found_as; } ROW[] = {
    { "Meshtastic",         VALUE(net_mt) },
    { "MeshCore",           VALUE(net_mc) },
    { "Airtime split",      VALUE(settings.airtime), 0, "Airtime" },
    { "TX power",           VALUE(settings.tx), 0, "TX power" },
    { "MeshCore path size", VALUE(settings.mc_path), 0, "MeshCore path size" },
    { "Meshtastic preset",  NULL, 0, LZ_V_MTPRESET, 0, "Meshtastic preset" },
    { "Wi-Fi",              NULL, 0, LZ_V_WIFI, 'w' },
    { "App source",         VALUE(settings.app_source) },
    { "GPS",                VALUE(settings.gps), 0, "GPS" },
    { "My position",        NULL, 0, LZ_V_POSITION },
    { "Brightness",         NULL, 0, LZ_V_SETTINGS, 'b', "Brightness" },
    { "Look",               VALUE(settings.look), 'l', "Look" },
    { "Keyboard light",     VALUE(settings.kb_light), 'k', "Keyboard light" },
    { "Sleep after",        VALUE(settings.timeout), 0, "Sleep after" },
    { "Time zone",          NULL, 0, LZ_V_TZPICK, 'z' },
    { "Set time",           NULL, 0, LZ_V_SETTIME, 't' },
    { "Clock format",       VALUE(settings.clock24) },
    { "Power saving",       VALUE(settings.save), 'p', "Power save" },
    { "System & battery",   NULL, 0, LZ_V_SYSTEM, 's' },
    { "Software update",    NULL, 0, LZ_V_UPDATE, 0, NULL },
    { "Calibrate touch",    NULL, 0, LZ_V_TOUCHCAL },
    { "Developer Mode",     VALUE(settings.developer) },
    { "SD card trouble",    NULL, 0, LZ_V_STORAGE },       /* only there while files on the card cannot be read */
};
enum { ROWS = sizeof ROW / sizeof *ROW };

static int g_fails;
static void check(bool ok, const char *what, const char *row)
{
    if(!ok) { printf("FAIL: settings: %s \"%s\"\n", what, row); g_fails++; }
}
static bool says(const lv_obj_t *o, const char *text)
{
    if(o && lv_obj_has_class(o, &lv_label_class) && !strcmp(lv_label_get_text(o), text)) return true;
    for(uint32_t i = 0; o && i < lv_obj_get_child_cnt(o); i++) if(says(lv_obj_get_child(o, (int32_t)i), text)) return true;
    return false;
}
static bool on_row(int i) { return S.view == LZ_V_SETTINGS && S.focus == i && says(lz_nav_focus_obj(), ROW[i].label); }

static __typeof__(S) g_was;
/* `v` has another value than before and nothing else has. Puts the old one back. */
static bool only(const void *v, size_t size)
{
    size_t at = (size_t)((const char *)v - (const char *)&S);
    char *now = (char *)&S + at, *was = (char *)&g_was + at;
    bool changed = memcmp(now, was, size) != 0;
    memcpy(now, was, size);
    return changed && S.net_mt == g_was.net_mt && S.net_mc == g_was.net_mc && !memcmp(&S.settings, &g_was.settings, sizeof S.settings);
}
static void key(lz_key_t k, char c) { memcpy(&g_was, &S, sizeof S); lz_ui_key(k, c); }
static void acted(int i, const char *how)
{
    const struct row *r = &ROW[i];
    int from = g_was.focus;
    bool ok = S.view == r->opens && (r->value ? only(r->value, r->size) : !memcmp(&S.settings, &g_was.settings, sizeof S.settings));
    if(S.view != LZ_V_SETTINGS) {
        lz_back();                                 /* to where one was */
        ok = ok && on_row(from);
        S.focus = i;
    }
    lz_rebuild();
    check(ok && on_row(i), how, r->label);
}

int settings_selftest(void)
{
    extern int sim_mc_path;
    __typeof__(S.settings) mine = S.settings;
    lz_settings_save();                            /* corrects what other tests have left */
    lz_store_hold(LZ_FILE_HOME, true, "home.cfg");
    S.view = LZ_V_HOME; S.nav_depth = 0;
    lz_go_focus(LZ_V_SETTINGS, 0);
    for(int i = 0; i < ROWS; i++) {
        const struct row *r = &ROW[i];
        if(!LZ_MESHCORE_ENABLED && !strncmp(r->label, "MeshCore", 8)) continue;      /* locked: the focus passes over it */
        if(i) lz_ui_key(LZ_K_DOWN, 0);
        check(on_row(i), "the next row is not", r->label);
        key(LZ_K_ENTER, 0);
        acted(i, "wrong: Enter on");
        if(r->key) { S.focus = 0; lz_rebuild(); key(LZ_K_CHAR, r->key); acted(i, "wrong: the letter of"); }
        if(!r->value && r->opens == LZ_V_SETTINGS) {      /* the slider */
            key(LZ_K_LEFT, 0);
            check(only(&S.settings.bright, sizeof S.settings.bright) && on_row(i), "wrong: the ball on", r->label);
        }
        if(!r->found_as) continue;
        lz_search_result_t res[LZ_SEARCH_MAX];
        int n = lz_search(r->found_as, res, LZ_SEARCH_MAX), k = 0;
        while(k < n && (res[k].kind != LZ_SR_SETTING || strcmp(res[k].title, r->found_as))) k++;
        S.view = LZ_V_HOME; S.nav_depth = 0;
        if(k < n) lz_search_open(&res[k]);
        check(on_row(i), "the search does not find", r->label);
    }
    check(lz_nav_count() == ROWS, "more rows than are tested after", ROW[ROWS - 1].label);
    lz_store_hold(LZ_FILE_HOME, false, "home.cfg");
    lz_rebuild();
    check(lz_nav_count() == ROWS - 1 && !says(lz_ui_root(), ROW[ROWS - 1].label), "still there without a reason:", ROW[ROWS - 1].label);

    if(LZ_MESHCORE_ENABLED) {                              /* the path size: what it says, tells the radio and keeps */
        static const char *const SAYS[] = { "1 byte", "2 bytes", "3 bytes" };
        S.settings.mc_path = 0;
        S.view = LZ_V_HOME; lz_go_focus(LZ_V_SETTINGS, LZ_SET_MC_PATH);
        for(int k = 1; k <= 5; k++) {
            lz_ui_key(LZ_K_ENTER, 0);
            check(S.settings.mc_path == k % 3 && sim_mc_path == k % 3 && says(lz_nav_focus_obj(), SAYS[k % 3]), "wrong: the path size is not", SAYS[k % 3]);
        }
        S.settings.mc_path = sim_mc_path = 0;
        lz_ui_ready();                                     /* as after a restart */
        check(S.settings.mc_path == 2 && sim_mc_path == 2, "forgotten:", "MeshCore path size");
    }
    S.settings = mine;
    lz_settings_save();
    lz_ui_ready();
    if(!g_fails) printf("ok  : settings: %d rows do what they say%s\n", ROWS, LZ_MESHCORE_ENABLED ? "" : ", MeshCore's are locked");
    return g_fails;
}
