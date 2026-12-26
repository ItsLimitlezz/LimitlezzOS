#include "ui_debug.h"
#include "../services/debug_trace.h"
#include <stdio.h>
#include <string.h>

const char *lz_view_name(lz_view_t v)
{
    static const char *const N[] = {
        "Onboard", "Lock", "Home", "Messages", "Convo",
        "Meshtastic", "MeshCore", "AppStore",
        "LocalApp", "LocalAppRun", "Contacts", "Contact", "Settings",
        "System", "Terminal", "Files", "WiFi", "SetTime", "TZPick",
        "TouchCal", "Control", "Search", "Storage", "StoreApp", "Channel", "ChannelAdd", "Companion", "Position", "MtPreset", "Trace", "Update",
    };
    _Static_assert(sizeof N / sizeof N[0] == LZ_V_COUNT, "name every view");
    return (unsigned)v < LZ_V_COUNT ? N[v] : "?";
}

const char *lz_key_name(lz_key_t k)
{
    static const char *const N[] = { "up", "down", "left", "right", "enter", "back", "char", "del" };
    _Static_assert(sizeof N / sizeof N[0] == LZ_K_DEL + 1, "name every key");
    return (unsigned)k <= LZ_K_DEL ? N[k] : "?";
}

bool lz_dbg_typing(void)
{
    return S.view == LZ_V_CONVO || S.view == LZ_V_ONBOARD || S.view == LZ_V_TERMINAL ||
           S.view == LZ_V_SEARCH || S.view == LZ_V_LOCALAPP_RUN || lz_channel_typing() || lz_position_typing() || (S.view == LZ_V_WIFI && S.wifi_pw_mode);
}

static char g_last_input[32];
void lz_dbg_note_input(const char *what) { snprintf(g_last_input, sizeof g_last_input, "%s", what ? what : ""); }
const char *lz_dbg_last_input(void) { return g_last_input; }

/* ---- platform hooks; the T-Deck device (debug_device_tdeck.cpp) overrides
 * these with real fps/heap; the sim keeps the weak "unknown" defaults. */
__attribute__((weak)) int lz_dbg_fps(void) { return -1; }
__attribute__((weak)) int lz_dbg_free_heap_kb(void) { return -1; }

/* ---- HUD state; g_hud_label is skipped by the text walk ---- */
static lv_obj_t   *g_hud_label;
static lv_timer_t *g_hud_timer;
static bool g_hud_state;
static char g_hud_text[80];

/* Clean one label text into `out` (cap bytes incl. NUL): drop the recolor
 * markup ("#RRGGBB " prefix and closing "#"), control characters become
 * spaces, and the result is cut to cap-1 bytes on a UTF-8 boundary.
 * Returns the number of bytes written (excluding NUL). */
static size_t clean_label_text(const char *src, bool recolor, char *out, size_t cap)
{
    const char *s = src;
    size_t total = strlen(s);
    if(recolor) {
        if(total >= 8 && s[0] == '#' && s[7] == ' ') { s += 8; total -= 8; }
        if(total > 0 && s[total - 1] == '#') total--;
    }
    size_t max = cap - 1;
    size_t n = total < max ? total : max;
    size_t o = 0;
    for(size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        out[o++] = (c < 0x20 || c == 0x7F) ? ' ' : (char)c;
    }
    out[o] = '\0';
    if(n < total && ((unsigned char)s[n] & 0xC0) == 0x80) {
        /* the cut split a UTF-8 character: drop it entirely */
        size_t i = n - 1;
        while(i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80) i--;
        o = i;
        out[o] = '\0';
    }
    return o;
}

/* ---- visible-text walk ---- */

typedef struct {
    lz_dbg_text_fn fn;
    void *ctx;
    int count;
} lz_dbg_walk_ctx_t;

static void walk_one(lv_obj_t *o, lz_dbg_walk_ctx_t *w)
{
    if(lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN)) return;   /* children too */
    if(o == g_hud_label) return;
    if(lv_obj_has_class(o, &lv_label_class) && lv_obj_is_visible(o)) {
        const char *t = lv_label_get_text(o);
        if(t && t[0] != '\0') {
            char clean[64];
            if(lv_obj_has_flag(o, LZ_FLAG_SECRET)) snprintf(clean, sizeof clean, "(hidden)");
            else clean_label_text(t, lv_label_get_recolor(o), clean, sizeof clean);
            if(w->fn) {
                lv_area_t a;
                lv_obj_get_coords(o, &a);
                w->fn(w->ctx, a.x1, a.y1, a.x2 - a.x1 + 1, a.y2 - a.y1 + 1, clean);
            }
            w->count++;
        }
    }
    for(int32_t i = 0; i < (int32_t)lv_obj_get_child_cnt(o); i++)
        walk_one(lv_obj_get_child(o, i), w);
}

int lz_dbg_walk_texts(lz_dbg_text_fn fn, void *ctx)
{
    lz_dbg_walk_ctx_t w = { fn, ctx, 0 };
    lv_obj_t *root = lz_ui_root();
    if(root) walk_one(root, &w);
    walk_one(lv_layer_top(), &w);
    walk_one(lv_layer_sys(), &w);
    return w.count;
}

/* ---- `dbg screen` ---- */

typedef struct {
    int labels;   /* label lines printed so far (max 100) */
    int lines;    /* every line printed, header included */
    bool more;
} lz_dbg_dump_ctx_t;

static void dump_one(void *ctx, int x, int y, int w, int h, const char *text)
{
    lz_dbg_dump_ctx_t *d = ctx;
    if(d->labels >= 100) { d->more = true; return; }
    char line[128];
    snprintf(line, sizeof line, "  [%d,%d %dx%d] '%s'", x, y, w, h, text);
    lz_dbg_raw(line);
    d->labels++;
    d->lines++;
}

int lz_dbg_screen_dump(void)
{
    lz_dbg_dump_ctx_t d = { 0, 1, false };
    char line[96];
    snprintf(line, sizeof line, "screen %s focus %d/%d",
             lz_view_name(S.view), S.focus, lz_nav_count());
    lz_dbg_raw(line);
    lz_dbg_walk_texts(dump_one, &d);
    if(d.more) { lz_dbg_raw("  ... (more)"); d.lines++; }
    return d.lines;
}

/* ---- tap description ---- */

/* Tap lines go into the trace, which outlives a reset. Only quote labels on
 * screens that never show messages, typed text, file or app contents. */
static bool labels_are_safe(void)
{
    switch(S.view) {
        case LZ_V_HOME: case LZ_V_MESHTASTIC: case LZ_V_MESHCORE: case LZ_V_APPSTORE:
        case LZ_V_LOCALAPP: case LZ_V_CONTACTS: case LZ_V_CONTACT: case LZ_V_SETTINGS:
        case LZ_V_SYSTEM: case LZ_V_SETTIME: case LZ_V_TZPICK: case LZ_V_TOUCHCAL:
        case LZ_V_CONTROL: case LZ_V_STORAGE: case LZ_V_STOREAPP: case LZ_V_COMPANION: case LZ_V_MTPRESET: case LZ_V_TRACE:
        case LZ_V_UPDATE:
            return true;
        case LZ_V_WIFI:
            return !S.wifi_pw_mode;
        default:
            return false;
    }
}

/* depth-first: the first label at or below `o` that is words, not an icon
 * (icons are private-use U+E000..F8FF), or NULL */
static lv_obj_t *find_first_label(lv_obj_t *o)
{
    if(!o) return NULL;
    if(lv_obj_has_class(o, &lv_label_class)) {
        const char *t = lv_label_get_text(o);
        if(t && t[0] && (unsigned char)t[0] != 0xEE && (unsigned char)t[0] != 0xEF) return o;
    }
    for(int32_t i = 0; i < (int32_t)lv_obj_get_child_cnt(o); i++) {
        lv_obj_t *f = find_first_label(lv_obj_get_child(o, i));
        if(f) return f;
    }
    return NULL;
}

void lz_dbg_describe_point(int x, int y, char *out, size_t cap)
{
    lv_point_t pt;
    pt.x = (lv_coord_t)x;
    pt.y = (lv_coord_t)y;
    lv_obj_t *o = lv_indev_search_obj(lv_layer_sys(), &pt);
    if(o && o != lv_layer_sys()) { snprintf(out, cap, "the phone's PIN"); return; }     /* never what it says */
    o = lv_indev_search_obj(lv_layer_top(), &pt);
    if(!o) {
        lv_obj_t *root = lz_ui_root();
        if(root) o = lv_indev_search_obj(root, &pt);
    }
    if(!o || o == lz_ui_root() || o == lv_layer_top()) {
        snprintf(out, cap, "nothing");
        return;
    }
    lv_obj_t *lab = labels_are_safe() ? find_first_label(o) : NULL;
    if(lab) {
        char clean[25];
        clean_label_text(lv_label_get_text(lab), lv_label_get_recolor(lab), clean, sizeof clean);
        snprintf(out, cap, "'%s'", clean);
    } else {
        lv_area_t a;
        lv_obj_get_coords(o, &a);
        snprintf(out, cap, "<%dx%d at %d,%d>", a.x2 - a.x1 + 1, a.y2 - a.y1 + 1, a.x1, a.y1);
    }
}

/* ---- on-screen HUD ---- */

static void hud_refresh(lv_timer_t *t)
{
    (void)t;
    if(!g_hud_label) return;
    int fps = lz_dbg_fps();
    int heap = lz_dbg_free_heap_kb();
    char fb[12], hb[12], buf[80];
    if(fps < 0) snprintf(fb, sizeof fb, "--"); else snprintf(fb, sizeof fb, "%d", fps);
    if(heap < 0) snprintf(hb, sizeof hb, "--"); else snprintf(hb, sizeof hb, "%d", heap);
    snprintf(buf, sizeof buf, "%s f%d %sfps %sK %s",
             lz_view_name(S.view), S.focus, fb, hb, lz_dbg_last_input());
    if(strcmp(buf, g_hud_text) != 0) {
        snprintf(g_hud_text, sizeof g_hud_text, "%s", buf);
        lv_label_set_text(g_hud_label, buf);
    }
}

void lz_dbg_hud_set(bool on)
{
    if(on == g_hud_state) return;
    if(on) {
        g_hud_label = lv_label_create(lv_layer_top());
        lv_obj_set_style_text_font(g_hud_label, LZ_F_MONO, 0);
        lv_obj_set_style_text_color(g_hud_label, lv_color_white(), 0);
        lv_obj_set_style_bg_color(g_hud_label, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(g_hud_label, 170, 0);
        lv_obj_set_style_pad_all(g_hud_label, 2, 0);
        lv_obj_set_pos(g_hud_label, 0, 0);
        lv_obj_clear_flag(g_hud_label, LV_OBJ_FLAG_CLICKABLE);   /* taps pass through */
        g_hud_text[0] = '\0';
        g_hud_timer = lv_timer_create(hud_refresh, 250, NULL);
        hud_refresh(g_hud_timer);
        g_hud_state = true;
    } else {
        g_hud_state = false;
        if(g_hud_timer) { lv_timer_del(g_hud_timer); g_hud_timer = NULL; }
        if(g_hud_label) { lv_obj_del(g_hud_label); g_hud_label = NULL; }
    }
}

bool lz_dbg_hud_on(void) { return g_hud_state; }
