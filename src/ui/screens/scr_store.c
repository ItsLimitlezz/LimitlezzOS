/* App Store: the list of apps and one app's page. The work is done by
 * services/appstore.c in the background; a timer here follows it. */
#include "../ui.h"
#include "../lq/lq.h"
#include "../../services/appstore.h"
#include <stdio.h>
#include <string.h>

#define DOT " \xC2\xB7 "

/* what a row of the list stands for */
enum { R_WIFI, R_RETRY, R_SETTINGS, R_STORE, R_LOCAL, R_KEPT, R_CHECK };
static struct { uint8_t kind, n; } g_rows[LZ_AS_MAX_APPS + 2 * LZ_MAX_LOCAL_APPS + 3];
static int  g_row_n;
static char g_id[24];                   /* the app whose page is open */
static bool g_ask;                      /* "Install this app?" is on that page */
static lz_kept_data_t g_drop;           /* that page asks to delete this instead */
static char g_drop_err[48];
static int  g_installed_n;

/* parts that follow a download without a rebuild; NULL when not on screen */
static lv_obj_t *g_pct_label, *g_pct_bar;

static const lz_local_app_t *installed(const char *id)
{
    const lz_local_app_t *a = lz_app_lists()->apps;
    for(int i = 0; i < g_installed_n; i++) if(strcmp(a[i].id, id) == 0) return &a[i];
    return NULL;
}

/* who made it cannot be read from the card */
static bool unknown(const lz_local_app_t *a) { return a->from.source == LZ_APP_SOURCE_UNKNOWN; }

static bool online(void) { return lz_wifi_status() == LZ_WIFI_CONNECTED; }
static bool local_only(void) { return S.settings.app_source == LZ_APP_SOURCE_LOCAL_ONLY; }

static void size_text(uint32_t bytes, char *out, size_t cap)
{
    if(bytes < 1000 * 1024) snprintf(out, cap, "%lu KB", (unsigned long)(bytes + 1023) / 1024);
    else snprintf(out, cap, "%lu.%lu MB", (unsigned long)(bytes >> 20), (unsigned long)((bytes >> 10) % 1024 * 10 / 1024));
}

static void progress_text(char *out, size_t cap)
{
    if(lz_as_cancelling()) { snprintf(out, cap, "Stopping..."); return; }
    switch(lz_as_phase()) {
        case LZ_AS_DOWNLOAD: snprintf(out, cap, "Downloading %d%%", lz_as_percent()); break;
        case LZ_AS_VERIFY:   snprintf(out, cap, "Checking %d%%", lz_as_percent()); break;
        case LZ_AS_UNPACK:   snprintf(out, cap, "Unpacking %d%%", lz_as_percent()); break;
        default:             snprintf(out, cap, "Installing..."); break;
    }
}

/* Follows the background job. Runs while one is active or a store screen is open. */
static void store_tick(lv_timer_t *t)
{
    static bool was_online;
    bool here = S.view == LZ_V_APPSTORE || S.view == LZ_V_STOREAPP;
    bool changed = lz_as_poll();
    if(here && online() != was_online) {
        was_online = online();
        if(was_online) lz_as_enter(S.settings.app_source);
        changed = true;
    }
    if(changed && (here || ((S.view == LZ_V_HOME || S.view == LZ_V_SEARCH) && lz_as_phase() == LZ_AS_IDLE))) {
        lz_svc_ui_later();              /* Home and search show the new app */
    } else if(here && g_pct_label) {
        char s[24];
        progress_text(s, sizeof s);
        if(strcmp(lv_label_get_text(g_pct_label), s) != 0) lv_label_set_text(g_pct_label, s);
        if(g_pct_bar) lv_obj_set_width(lv_obj_get_child(g_pct_bar, 0), lv_pct(lz_as_percent()));
    }
    if(!here && lz_as_phase() == LZ_AS_IDLE) lv_timer_pause(t);
}

void lz_store_follow(void)
{
    static lv_timer_t *timer;
    if(!timer) timer = lv_timer_create(store_tick, 200, NULL);
    lv_timer_resume(timer);
}

static void begin(void)
{
    lz_store_follow();
    lz_as_select(S.settings.app_source);
    g_pct_label = g_pct_bar = NULL;
    g_installed_n = lz_svc_scan_apps(lz_app_lists()->apps, LZ_MAX_LOCAL_APPS);
}

static lv_obj_t *para(lv_obj_t *parent, const char *text, const lv_font_t *font, lq_ink_t ink)
{
    lv_obj_t *l = lq_label(parent, text, font, ink);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, lv_pct(100));
    lv_obj_set_style_pad_hor(l, 6, 0);
    return l;
}

/* ===== the list ===== */

void lz_store_open(const char *id)
{
    snprintf(g_id, sizeof g_id, "%s", id);
    g_ask = false;
    g_drop.id[0] = 0;
    lz_go(LZ_V_STOREAPP);
}

static void list_activate(int i)
{
    if(i < 0 || i >= g_row_n) return;
    const lz_as_catalog_t *c = lz_as_catalog();
    int n = g_rows[i].n;
    switch(g_rows[i].kind) {
        case R_WIFI:     lz_go(LZ_V_WIFI); break;
        case R_SETTINGS: lz_go(LZ_V_SETTINGS); break;
        case R_RETRY:
        case R_CHECK:    lz_as_refresh(S.settings.app_source); lz_rebuild(); break;
        case R_STORE:    if(c && n < c->n) lz_store_open(c->apps[n].id); break;
        case R_LOCAL:    lz_open_app_details(&lz_app_lists()->apps[n]); break;
        case R_KEPT:
            lz_store_open(lz_app_lists()->kept[n].id);
            g_drop = lz_app_lists()->kept[n];
            g_drop_err[0] = 0;
            lz_rebuild();
            break;
    }
}

static lv_obj_t *list_row(lv_obj_t *parent, int i)
{
    bool focused = S.focus == i;
    int n = g_rows[i].n;
    lv_obj_t *row;
    switch(g_rows[i].kind) {
        case R_WIFI:
            row = lq_row(parent, "Connect to Wi-Fi", lz_as_catalog() ? "to update this list and get apps" : "to see and get apps", focused, false);
            lq_row_lead_tile(row, LZ_I_WIFI, LQ_TILE_BLUE);
            lq_row_chevron(row);
            break;
        case R_RETRY:
            row = lq_row(parent, "Try again", NULL, focused, false);
            break;
        case R_SETTINGS:
            row = lq_row(parent, "Open Settings", NULL, focused, false);
            lq_row_chevron(row);
            break;
        case R_CHECK:
            row = lq_row(parent, "Check for new apps", NULL, focused, false);
            break;
        case R_LOCAL: {
            const lz_local_app_t *a = &lz_app_lists()->apps[n];
            char sub[52];
            snprintf(sub, sizeof sub, "%s" DOT "%s", a->version, a->author);
            row = lq_row(parent, a->name, sub, focused, false);
            lq_row_lead_tile(row, lz_app_icon_glyph(a->icon), lq_tile_for_hue(a->hue));
            lq_row_chevron(row);
            break;
        }
        case R_KEPT:
            row = lq_row(parent, lz_app_lists()->kept[n].name, lz_app_lists()->kept[n].id, focused, false);
            lq_row_lead_tile(row, LZ_I_FOLDER, LQ_TILE_SLATE);
            lq_row_chevron(row);
            break;
        default: {
            const lz_as_app_t *a = &lz_as_catalog()->apps[n];
            const lz_local_app_t *have = installed(a->id);
            bool foreign = have && !lz_as_same_publisher(have);
            bool update = have && !foreign && lz_as_version_cmp(a->version, have->version) > 0;
            char sub[80];
            snprintf(sub, sizeof sub, "%s", a->summary);
            if(update) snprintf(sub, sizeof sub, "Update from %s to %s", have->version, a->version);
            if(a->too_new && !have) snprintf(sub, sizeof sub, "%s", lz_as_error_text(LZ_AS_E_TOO_NEW));
            if(lz_as_installing(a->id)) progress_text(sub, sizeof sub);
            row = lq_row(parent, a->name, sub, focused, false);
            lq_row_lead_tile(row, lz_app_icon_glyph(a->icon), lq_tile_for_hue(a->hue));
            if(lz_as_installing(a->id)) {
                /* lq_row: child 0 is the lead tile now, the text column follows; its child 1 is the subtitle */
                lv_obj_t *col = lv_obj_get_child(row, 1);
                if(col) g_pct_label = lv_obj_get_child(col, 1);
            }
            else if(update && !a->too_new) lq_row_pill(row, "Update", LQ_INK_MESH);
            else if(have) lq_row_value(row, unknown(have) ? "SD card problem" : foreign ? "Name in use" : "Installed");
            else if(!a->too_new) lq_row_pill(row, "Get", LQ_INK_MESH);
            break;
        }
    }
    lz_nav_track_lens(row, i, LQ_R_ROW);
    return row;
}

static void add_row(lv_obj_t *body, lv_obj_t *group, int kind, int n)
{
    int i = g_row_n++;
    g_rows[i].kind = (uint8_t)kind;
    g_rows[i].n = (uint8_t)n;
    bool two_lines = kind == R_WIFI || kind == R_STORE || kind == R_LOCAL || kind == R_KEPT;
    lz_lazy_row(body, group, two_lines ? 32 : 27, i, list_row);
}

/* one line above the apps on the card, large when there are none */
static void coming_soon(lv_obj_t *body, bool alone)
{
    static const char TITLE[] = "Coming soon", TEXT[] = "Get new apps over Wi-Fi, right on this device.";
    if(!alone) {
        lq_row_lead_tile(lq_row(lq_group(body), TITLE, TEXT, false, false), LZ_I_STOREFRONT, LQ_TILE_PURPLE);
        return;
    }
    lv_obj_t *box = lz_box(body);
    lv_obj_set_size(box, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(box, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_ver(box, 36, 0);
    lv_obj_set_style_pad_row(box, 8, 0);
    lq_tile(box, LQ_TILE_GRID, LZ_I_STOREFRONT, LQ_TILE_PURPLE, NULL, false, 0, false);
    lq_label(box, TITLE, LQ_F_HEAD, LQ_INK_PRIMARY);
    lq_label(box, TEXT, LQ_F_META, LQ_INK_MUTED);
}

void lz_scr_appstore(lv_obj_t *root)
{
    static unsigned visit;
    begin();
    if(visit != lz_nav_visit()) {       /* once per visit, not on every rebuild */
        visit = lz_nav_visit();
        lz_as_enter(S.settings.app_source);
    }
    g_row_n = 0;
    bool soon = lz_as_coming_soon(S.settings.app_source), local = soon || local_only();
    const lz_as_catalog_t *c = local ? NULL : lz_as_catalog();
    bool loading = !soon && lz_as_phase() == LZ_AS_LIST;
    lz_as_err_t err = local || loading ? LZ_AS_OK : lz_as_list_error();

    lv_obj_t *body = lq_body(root, false);
    lq_header(root, "App Store", soon ? NULL : loading ? "Checking for new apps..." : lz_app_source_label(c ? c->from.source : S.settings.app_source), true);

    int kept = lz_svc_kept_data(lz_app_lists()->kept, LZ_MAX_LOCAL_APPS);
    if(soon) coming_soon(body, !g_installed_n && !kept);
    if(err && err != LZ_AS_E_CANCELLED && err != LZ_AS_E_NO_WIFI) {
        para(body, lz_as_error_title(err), LQ_F_HEAD, LQ_INK_DANGER);
        para(body, lz_as_error_text(err), LQ_F_META, LQ_INK_MUTED);
        if(err == LZ_AS_E_NO_SOURCE) add_row(body, lq_group(body), R_SETTINGS, 0);
        else if(online() && err != LZ_AS_E_NO_KEY) add_row(body, lq_group(body), R_RETRY, 0);
    }
    if(!local && !online() && err != LZ_AS_E_NO_SOURCE && err != LZ_AS_E_NO_KEY)
        add_row(body, lq_group(body), R_WIFI, 0);
    if(!soon && local) para(body, "Only apps on the SD card are shown. To get more, pick another App source in Settings.", LQ_F_META, LQ_INK_MUTED);

    if(c) {
        lq_section(body, "APPS", NULL, LQ_INK_MUTED);
        lv_obj_t *g = lq_group(body);
        for(int i = 0; i < c->n; i++) add_row(body, g, R_STORE, i);
        if(!c->n) para(g, "The store is empty.", LQ_F_META, LQ_INK_MUTED);
    } else if(loading) para(body, "Loading apps...", LQ_F_META, LQ_INK_MUTED);

    lv_obj_t *g = NULL;
    for(int i = 0; i < g_installed_n; i++) {
        if(c && lz_as_find(lz_app_lists()->apps[i].id)) continue;
        if(!g) { lq_section(body, "ON THIS DEVICE", NULL, LQ_INK_MUTED); g = lq_group(body); }
        add_row(body, g, R_LOCAL, i);
    }

    if(kept) lq_section(body, "DATA OF REMOVED APPS", NULL, LQ_INK_MUTED);
    g = kept ? lq_group(body) : NULL;
    for(int i = 0; i < kept; i++) add_row(body, g, R_KEPT, i);

    if(S.settings.developer) {
        lz_local_app_issue_t *it = lz_app_lists()->issues;
        int n = lz_svc_scan_app_issues(it, LZ_MAX_LOCAL_APP_ISSUES);
        if(n) lq_section(body, "REJECTED", NULL, LQ_INK_MUTED);
        g = n ? lq_group(body) : NULL;
        for(int i = 0; i < n; i++) {
            lv_obj_t *row = lq_row(g, it[i].package, it[i].reason, false, false);
            lq_row_lead_tile(row, LZ_I_DESCRIPTION, LQ_TILE_SLATE);
        }
    }

    if(c && online() && !loading && !err) add_row(body, lq_group(body), R_CHECK, 0);
    lz_nav_set(1, g_row_n, list_activate);
}

/* ===== one app ===== */

enum { B_NONE, B_GET, B_UPDATE, B_OPEN, B_CANCEL, B_WIFI };
static int g_button, g_button_n, g_manage;

static void get(void)
{
    lz_as_install(S.settings.app_source, lz_as_find(g_id));
}

/* Cancel is first: pressing Enter twice on "Get" must not install */
static void ask_activate(int i)
{
    g_ask = false;
    if(i == 1) get();
    S.focus = 0;
    lz_rebuild();
}

static void page_activate(int i)
{
    if(i == g_manage) {
        const lz_local_app_t *have = installed(g_id);
        if(have) lz_open_app_details(have);
        return;
    }
    if(i != 0 || !g_button_n) return;   /* the other rows are only for reading */
    switch(g_button) {
        case B_GET:
        case B_UPDATE:
            /* anybody can make a Community list: look at what it wants first */
            if(S.settings.app_source == LZ_APP_SOURCE_COMMUNITY) g_ask = true; else get();
            lz_rebuild();
            break;
        case B_CANCEL: lz_as_cancel(); lz_rebuild(); break;
        case B_WIFI:   lz_go(LZ_V_WIFI); break;
        case B_OPEN: {
            const lz_local_app_t *have = installed(g_id);
            if(have) lz_open_local_app(have);
            break;
        }
    }
}

static const struct { uint16_t bits; const char *glyph, *text; } ACCESS[] = {
    { LZ_APP_PERM_DISPLAY | LZ_APP_PERM_INPUT, LZ_I_DESCRIPTION, "Use the screen and the keys" },
    { LZ_APP_PERM_STORAGE,       LZ_I_FOLDER,    "Keep its own files" },
    { LZ_APP_PERM_MESH_READ,     LZ_I_CHAT,      "Read your messages" },
    { LZ_APP_PERM_MESH_SEND,     LZ_I_CAMPAIGN,  "Send messages for you" },
    { LZ_APP_PERM_NETWORK_WIFI,  LZ_I_WIFI,      "Use Wi-Fi" },
    { LZ_APP_PERM_NOTIFICATIONS, LZ_I_STAR,      "Show notifications" },
    { LZ_APP_PERM_SYSTEM_TIME,   LZ_I_SCHEDULE,  "Read the clock" },
    { LZ_APP_PERM_BATTERY,       LZ_I_BOLT,      "Read the battery level" },
};

/* "Cancel" and what it is about */
static void two_buttons(lv_obj_t *body, const char *yes, void (*activate)(int))
{
    lv_obj_t *btns = lz_box(body);
    lv_obj_set_size(btns, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(btns, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(btns, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(btns, 10, 0);
    lv_obj_set_style_pad_all(btns, 4, 0);
    for(int i = 0; i < 2; i++) {
        lv_obj_t *b = lq_button(btns, i ? yes : "Cancel", i == 1, NULL, NULL);
        if(S.focus == i) lq_lens_target(b, LQ_R_CAPSULE);
        lz_nav_track_lens(b, i, LQ_R_CAPSULE);
    }
    lz_nav_set(2, 2, activate);
}

static void drop_activate(int i)
{
    if(i == 1 && !lz_svc_delete_kept_data(g_drop.id, g_drop_err, sizeof g_drop_err)) {
        S.focus = 0;
        lz_rebuild();
        return;
    }
    lz_back();
}

/* the data of a removed app */
static void drop(lv_obj_t *root)
{
    char s[160];
    lv_obj_t *body = lq_body(root, false);
    lq_header(root, "Delete this data?", NULL, true);
    snprintf(s, sizeof s, "%s" DOT "%s", g_drop.name, g_drop.id);
    para(body, s, LQ_F_HEAD, LQ_INK_PRIMARY);
    snprintf(s, sizeof s, "You removed %s and kept its data. If you get the app again, it finds this data.", g_drop.name);
    para(body, s, LQ_F_META, LQ_INK_MUTED);
    para(body, "Deleted data can't be brought back.", LQ_F_META, LQ_INK_DANGER);
    if(g_drop_err[0]) {
        snprintf(s, sizeof s, "Not deleted: %s", g_drop_err);
        para(body, s, LQ_F_META, LQ_INK_DANGER);
    }
    two_buttons(body, "Delete", drop_activate);
}

static void ask(lv_obj_t *root, const lz_as_app_t *a, bool update)
{
    char s[320];
    lv_obj_t *body = lq_body(root, false);
    lq_header(root, update ? "Update this app?" : "Install this app?", lz_app_source_label(lz_as_catalog()->from.source), true);
    snprintf(s, sizeof s, "%s" DOT "%s", a->name, a->author);
    para(body, s, LQ_F_HEAD, LQ_INK_PRIMARY);
    para(body, "LimitlezzOS does not check Community apps. Only continue if you trust who made it.", LQ_F_META, LQ_INK_DANGER);
    int n = snprintf(s, sizeof s, "It can: ");
    bool first = true;
    for(unsigned i = 0; i < sizeof ACCESS / sizeof *ACCESS; i++) {
        if(!(a->permissions & ACCESS[i].bits)) continue;
        n += snprintf(s + n, sizeof s - (size_t)n, "%s%c%s", first ? "" : ", ", ACCESS[i].text[0] + 32, ACCESS[i].text + 1);
        first = false;
    }
    snprintf(s + n, sizeof s - (size_t)n, ".");
    para(body, s, LQ_F_BODY, LQ_INK_PRIMARY);

    two_buttons(body, update ? "Update" : "Install", ask_activate);
}

void lz_scr_store_app(lv_obj_t *root)
{
    static unsigned visit;
    if(visit != lz_nav_visit()) g_ask = false;      /* left and came back */
    visit = lz_nav_visit();
    begin();
    if(g_drop.id[0]) { drop(root); return; }
    const lz_as_app_t *a = lz_as_find(g_id);
    if(!a) {                            /* a new list without it arrived meanwhile */
        lq_body(root, false);
        lq_header(root, "App", NULL, true);
        lv_obj_t *l = lq_label(root, "This app is no longer in the store.", LQ_F_BODY, LQ_INK_MUTED);
        lv_obj_center(l);
        g_manage = -1; g_button = B_NONE;
        lz_nav_set(1, 0, NULL);
        return;
    }
    const lz_local_app_t *have = installed(a->id);
    bool foreign = have && !lz_as_same_publisher(have);
    bool update = have && !foreign && lz_as_version_cmp(a->version, have->version) > 0;
    bool busy = lz_as_installing(a->id), other = !busy && lz_as_installing(NULL);
    lz_as_err_t err = busy ? LZ_AS_OK : lz_as_app_error(a->id);
    if(err == LZ_AS_E_NO_WIFI && online()) err = LZ_AS_OK;
    if(a->too_new && !have) err = LZ_AS_E_TOO_NEW;
    if(foreign) err = unknown(have) ? LZ_AS_E_CARD : LZ_AS_E_OTHER_APP;

    static const char *const LABEL[] = { "", "Get", "Update", "Open", "Cancel", "Wi-Fi" };
    g_button = busy ? (lz_as_phase() == LZ_AS_INSTALL || lz_as_cancelling() ? B_NONE : B_CANCEL)
             : foreign ? B_NONE
             : have && (!update || a->too_new) ? B_OPEN
             : a->too_new || other ? B_NONE
             : !online() ? B_WIFI
             : update ? B_UPDATE : B_GET;
    bool again = err && (g_button == B_GET || g_button == B_UPDATE);
    if(g_ask && (g_button == B_GET || g_button == B_UPDATE)) { ask(root, a, update); return; }
    g_ask = false;

    lv_obj_t *body = lq_body(root, false);
    lq_header(root, a->name, NULL, true);

    /* --- icon, who made it, the button --- */
    lv_obj_t *top = lz_box(body);
    lv_obj_set_size(top, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(top, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(top, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(top, 9, 0);
    lv_obj_set_style_pad_all(top, 4, 0);
    lq_tile(top, 36, lz_app_icon_glyph(a->icon), lq_tile_for_hue(a->hue), NULL, false, 0, false);
    lv_obj_t *col = lz_box(top);
    lv_obj_set_flex_grow(col, 1);
    lv_obj_set_height(col, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_t *l = lq_label(col, a->name, LQ_F_HEAD, LQ_INK_PRIMARY);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    lv_obj_set_width(l, lv_pct(100));
    lv_obj_set_height(l, lv_font_get_line_height(LQ_F_HEAD));
    char size[16], sub[64];
    size_text(a->bytes, size, sizeof size);
    snprintf(sub, sizeof sub, "%s" DOT "%s", a->author, size);
    lq_label(col, sub, LQ_F_META, LQ_INK_MUTED);

    int nav = 0;
    g_button_n = 0;
    if(g_button != B_NONE) {
        lv_obj_t *b = lq_button(top, again ? "Try again" : LABEL[g_button], g_button != B_CANCEL, NULL, NULL);
        if(S.focus == 0) lq_lens_target(b, LQ_R_CAPSULE);
        lz_nav_track_lens(b, 0, LQ_R_CAPSULE);
        g_button_n = nav = 1;
    }

    /* --- what is going on --- */
    if(busy) {
        char s[24];
        progress_text(s, sizeof s);
        g_pct_label = para(body, s, LQ_F_META, LQ_INK_MESH);
        g_pct_bar = lq_progress(body, 290, lz_as_percent());
        lv_obj_set_style_translate_x(g_pct_bar, 6, 0);
        if(lz_as_phase() == LZ_AS_INSTALL) lv_obj_add_flag(g_pct_bar, LV_OBJ_FLAG_HIDDEN);
    } else if(err) {
        para(body, lz_as_error_title(err), LQ_F_HEAD, LQ_INK_DANGER);
        para(body, lz_as_error_text(err), LQ_F_META, LQ_INK_MUTED);
    } else if(g_button == B_WIFI) para(body, "Connect to Wi-Fi to get this app.", LQ_F_META, LQ_INK_MESH);
    else if(other) para(body, "Another app is being installed. Please wait.", LQ_F_META, LQ_INK_MUTED);
    if(a->about[0]) para(body, a->about, LQ_F_BODY, LQ_INK_PRIMARY);

    /* --- access; an update that wants more says so --- */
    uint16_t more = update ? a->permissions & (uint16_t)~have->permissions : 0;
    lq_section(body, "THIS APP CAN", more ? "Asks for more than before" : NULL, LQ_INK_DANGER);
    lv_obj_t *g = lq_group(body);
    lv_obj_t *row;
    for(unsigned i = 0; i < sizeof ACCESS / sizeof *ACCESS; i++) {
        if(!(a->permissions & ACCESS[i].bits)) continue;
        row = lq_row(g, ACCESS[i].text, NULL, S.focus == nav, false);
        lq_row_lead_tile(row, ACCESS[i].glyph, LQ_TILE_SLATE);
        if(more & ACCESS[i].bits) lq_row_pill(row, "New", LQ_INK_DANGER);
        lz_nav_track_lens(row, nav++, LQ_R_ROW);        /* focus only scrolls the page */
    }

    lq_section(body, "DETAILS", NULL, LQ_INK_MUTED);
    g = lq_group(body);
    row = lq_row(g, "Source", NULL, S.focus == nav, false);
    lq_row_value(row, lz_app_source_label(lz_as_catalog()->from.source));
    lz_nav_track_lens(row, nav++, LQ_R_ROW);
    row = lq_row(g, "Version", NULL, S.focus == nav, false);
    snprintf(sub, sizeof sub, "%s", a->version);
    if(have && !foreign && strcmp(have->version, a->version) != 0) snprintf(sub, sizeof sub, "%s installed, %s in store", have->version, a->version);
    lq_row_value(row, sub);
    lz_nav_track_lens(row, nav++, LQ_R_ROW);
    size_text(a->unpacked, size, sizeof size);
    row = lq_row(g, "Space on the SD card", NULL, S.focus == nav, false);
    lq_row_value(row, size);
    lz_nav_track_lens(row, nav++, LQ_R_ROW);
    g_manage = -1;
    if(have) {
        g_manage = nav;
        row = lq_row(g, foreign ? "The app you have" : "Data and removal", NULL, S.focus == nav, false);
        lq_row_chevron(row);
        lz_nav_track_lens(row, nav++, LQ_R_ROW);
    }
    lz_nav_set(1, nav, page_activate);
}
