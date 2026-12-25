/**
 * Home tests: the layout (part of `--selftest`, no screen needed) and the finger
 * on Home (part of `--focustest`). Trackball steps are in focus_test.c.
 */
#include "lvgl.h"
#include "ui/ui.h"
#include "ui/home_layout.h"
#include "ui/widgets.h"
#include "ui/scroller.h"
#include "ui/lq/lq.h"
#include "services/mesh.h"
#include "sim_fs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

extern void lz_store_init(const char *datadir);

static int g_fails;
static void check(bool ok, const char *what)
{
    printf("%s: home: %s\n", ok ? "ok  " : "FAIL", what);
    if(!ok) g_fails++;
}

/* ===== layout ===== */

static lz_local_app_t g_apps[LZ_MAX_LOCAL_APPS];
static hl_env_t env_of(int sd, int appfs)          /* sd0.., then fs0.. */
{
    memset(g_apps, 0, sizeof g_apps);
    for(int i = 0; i < sd + appfs; i++) {
        bool f = i >= sd;
        snprintf(g_apps[i].id, sizeof g_apps[i].id, "%s%d.app", f ? "fs" : "sd", f ? i - sd : i);
        snprintf(g_apps[i].path, sizeof g_apps[i].path, "%s/apps/%d", f ? "/appfs" : "/sd/limitlezz", i);
    }
    return (hl_env_t){ g_apps, sd + appfs, true, true, "/appfs", false };
}

/* no item twice, every widget with all its columns, Settings somewhere */
static bool sane(const hl_t *l)
{
    if(l->pages < 1 || l->pages > HL_PAGES || hl_find(l, HL_APP, "settings") < 0) return false;
    for(int i = 0; i < hl_at(l->pages, 0); i++) {
        const hl_item_t *it = &l->cell[i];
        if(it->kind == HL_EMPTY) continue;
        if(it->kind == HL_SPAN) { if(hl_head(l, i) < 0 || hl_head(l, i) == i) return false; continue; }
        if(hl_find(l, it->kind, it->id) != i) return false;
        for(int k = 1; k < hl_width(it); k++) if(l->cell[i + k].kind != HL_SPAN) return false;
        for(int k = 0; k < l->hidden_n; k++)
            if(l->hidden[k].kind == it->kind && !strcmp(l->hidden[k].id, it->id)) return false;
    }
    return true;
}
static bool equal(const hl_t *a, const hl_t *b)
{
    return a->custom == b->custom && a->pages == b->pages && a->hidden_n == b->hidden_n &&
           memcmp(a->cell, b->cell, (size_t)hl_at(a->pages, 0) * sizeof a->cell[0]) == 0 &&
           memcmp(a->hidden, b->hidden, (size_t)a->hidden_n * sizeof a->hidden[0]) == 0;
}
static int count(const hl_t *l, int kind)
{
    int n = 0;
    for(int i = 0; i < hl_at(l->pages, 0); i++) n += l->cell[i].kind == kind;
    return n;
}

static uint32_t crc(const char *p, int n)
{
    uint32_t c = 0xFFFFFFFFu;
    while(n-- > 0) {
        c ^= (uint8_t)*p++;
        for(int k = 0; k < 8; k++) c = (c >> 1) ^ (c & 1 ? 0xEDB88320u : 0);
    }
    return ~c;
}

int home_layout_selftest(void)
{
    static hl_t a, b;
    static char text[HL_TEXT_MAX + 64];
    g_fails = 0;

    /* the built-in layout is what Home always looked like */
    hl_env_t env = env_of(5, 0);
    hl_default(&a, &env);
    check(sane(&a) && a.pages == 2 && !a.custom && hl_find(&a, HL_APP, "messages") == 0 && hl_find(&a, HL_APP, "settings") == 3,
          "default: dock as before");
    check(hl_find(&a, HL_WIDGET, "meshtastic") == hl_at(0, 0) && hl_find(&a, HL_WIDGET, "messages") == hl_at(0, 2) &&
          hl_find(&a, HL_APP, "meshcore") == hl_at(0, 4) && hl_find(&a, HL_LOCAL, "sd0.app") == hl_at(0, 7) &&
          hl_find(&a, HL_LOCAL, "sd1.app") == hl_at(1, 0) && hl_find(&a, HL_LOCAL, "sd4.app") == hl_at(1, 3) &&
          hl_find(&a, HL_APP, "appstore") >= 0 && count(&a, HL_APP) + count(&a, HL_LOCAL) == 7 + 5,
          "default: widgets, then apps in the old order");
    env.developer = true; hl_reconcile(&a, &env);
    check(hl_find(&a, HL_APP, "terminal") >= 0, "developer mode brings Terminal");
    env.developer = false; hl_reconcile(&a, &env);
    check(hl_find(&a, HL_APP, "terminal") < 0, "and takes it away");

    /* moving */
    a.custom = true;
    int at = hl_move(&a, hl_at(0, 5), hl_at(1, 5));
    check(at == hl_at(1, 5) && a.cell[hl_at(0, 5)].kind == HL_EMPTY && sane(&a), "move to a free cell of another page");
    at = hl_move(&a, at, 1);
    check(at == 1 && hl_find(&a, HL_APP, "meshtastic") == hl_at(1, 5) && sane(&a), "into the dock: swaps places");
    check(hl_move(&a, hl_at(0, 0), 2) == -1, "a widget does not fit into the dock");
    at = hl_move(&a, hl_at(0, 0), hl_at(1, 3));
    check(at == hl_at(1, 2) && a.cell[hl_at(1, 3)].kind == HL_SPAN && sane(&a) &&
          hl_page(hl_find(&a, HL_LOCAL, "sd4.app")) == 0 && hl_page(hl_find(&a, HL_LOCAL, "sd3.app")) == 0,
          "a widget at the right edge moves in, what was there takes its place");
    at = hl_move(&a, at, hl_at(1, 1));
    check(at == hl_at(1, 1) && sane(&a), "a widget moves by one column over itself");
    int apps = count(&a, HL_APP) + count(&a, HL_LOCAL);
    srand(7);
    bool all = true;
    for(int i = 0; i < 4000; i++) {
        int f = rand() % hl_at(a.pages, 0), t = rand() % hl_at(a.pages, 0);
        if(hl_head(&a, f) != f) continue;
        if(rand() % 8 == 0 && a.pages < HL_PAGES) { memset(&a.cell[hl_at(a.pages, 0)], 0, HL_CELLS * sizeof a.cell[0]); t = hl_at(a.pages++, rand() % 8); }
        hl_move(&a, f, t);
        hl_prune(&a);
        all = all && sane(&a) && count(&a, HL_WIDGET) == 2 && count(&a, HL_APP) + count(&a, HL_LOCAL) == apps;
        for(int p = 0; p < a.pages; p++) all = all && !hl_page_empty(&a, p);
    }
    check(all, "4000 random moves lose nothing and leave no empty page");

    /* removing */
    check(!hl_remove(&a, hl_find(&a, HL_APP, "settings")), "Settings cannot be removed");
    hl_remove(&a, hl_find(&a, HL_LOCAL, "sd2.app"));
    hl_remove(&a, hl_find(&a, HL_WIDGET, "messages"));
    hl_reconcile(&a, &env);
    check(hl_find(&a, HL_LOCAL, "sd2.app") < 0 && a.hidden_n == 1 && hl_find(&a, HL_WIDGET, "messages") < 0,
          "a hidden app and a removed widget stay away");

    /* file */
    int n = hl_format(&a, text, sizeof text);
    check(n > 0 && hl_parse(&b, text, n) && equal(&a, &b), "file: round trip");
    int bad = 0;
    for(int i = 0; i < n; i++) {
        char keep = text[i];
        text[i] ^= 1 << (i % 7);
        memset(&b, 0x55, sizeof b);
        if(hl_parse(&b, text, n) || ((uint8_t *)&b)[9] != 0x55) bad++;
        text[i] = keep;
        if(hl_parse(&b, text, i)) bad++;
    }
    check(bad == 0, "file: every flipped bit and every cut is noticed, the layout in use stays");
    memset(text, 'x', sizeof text);
    check(!hl_parse(&b, text, sizeof text) && !hl_parse(&b, "", 0) && !hl_parse(&b, "LZHOME 2\nend 0\n", 15), "file: garbage, empty, newer version");

    /* a file from when Home also had "Get apps" ('g'): on a page, alone on one, in
     * the dock, hidden. Only that tile goes, the rest stays where it was */
    static const struct { const char *g, *what; int pages; } OLD[] = {
        { "0 6 g store\n", "on a page", 2 },   { "1 4 g store\n", "alone on a page", 2 },
        { "d 1 g store\n", "in the dock", 2 }, { "h 0 g store\n", "hidden", 2 },
        { "", "not in it", 2 },
    };
    for(unsigned i = 0; i < sizeof OLD / sizeof OLD[0]; i++) {
        int len = snprintf(text, sizeof text, "LZHOME 1\nd 0 b settings\nd 2 b messages\n%s0 0 w clock\n0 5 p sd0.app\n"
                           "2 3 b files\nh 0 b appstore\n", OLD[i].g);
        len += snprintf(text + len, sizeof text - (size_t)len, "end %08lx\n", (unsigned long)crc(text, len));
        memset(&b, 0, sizeof b);
        char what[80];
        snprintf(what, sizeof what, "old file: \"Get apps\" %s", OLD[i].what);
        check(hl_parse(&b, text, len) && b.pages == OLD[i].pages && sane(&b) && b.hidden_n == 1 &&
              hl_find(&b, HL_APP, "settings") == 0 && b.cell[1].kind == HL_EMPTY && hl_find(&b, HL_APP, "messages") == 2 &&
              hl_find(&b, HL_WIDGET, "clock") == hl_at(0, 0) && hl_find(&b, HL_LOCAL, "sd0.app") == hl_at(0, 5) &&
              hl_find(&b, HL_APP, "files") == hl_at(1, 3) && count(&b, HL_APP) + count(&b, HL_LOCAL) == 4, what);
    }

    /* on the card */
    sim_reset_dir("lzdata_home");
    system("mkdir -p lzdata_home");
    lz_store_init(NULL);
    b = a;
    check(hl_load(&b) == HL_NO_STORAGE && !hl_save(&a) && equal(&a, &b), "store: no card, nothing read or written");
    lz_store_init("lzdata_home");
    check(hl_load(&b) == HL_NO_FILE, "store: first start, no file");
    memset(&b, 0, sizeof b);
    check(hl_save(&a) && hl_load(&b) == HL_LOADED && equal(&a, &b), "store: saved and read back");
    rename("lzdata_home/home.cfg", "lzdata_home/home.cfg.tmp");
    memset(&b, 0, sizeof b);
    check(hl_load(&b) == HL_LOADED, "store: power lost while replacing the file");
    FILE *f = fopen("lzdata_home/home.cfg", "wb");
    if(f) { fputs("LZHOME 1\n0 0 b mess", f); fclose(f); }
    check(hl_load(&b) == HL_DAMAGED, "store: half a file is damaged");
    lz_store_init(NULL);
    sim_reset_dir("lzdata_home");

    /* apps come, go, and are not there yet */
    env = env_of(3, 2);
    hl_default(&a, &env);
    a.custom = true;
    hl_move(&a, hl_find(&a, HL_LOCAL, "fs0.app"), 2);
    b = a;
    int fs1 = hl_find(&a, HL_LOCAL, "fs1.app"), sd0 = hl_find(&a, HL_LOCAL, "sd0.app");
    hl_env_t boot = env_of(3, 0);
    boot.appfs_ok = false;                                  /* SD card is up, appfs is not */
    check(!hl_reconcile(&a, &boot) && equal(&a, &b), "boot: apps on appfs keep their place until it is mounted");
    boot = env_of(0, 0);
    boot.sd_ok = boot.appfs_ok = false;
    check(!hl_reconcile(&a, &boot) && equal(&a, &b), "boot: without any storage nothing moves");
    n = hl_format(&a, text, sizeof text);
    check(hl_parse(&b, text, n) && hl_find(&b, HL_LOCAL, "fs0.app") == 2 && b.cell[2].appfs, "file: remembers where an app lives");
    env = env_of(3, 2);
    check(!hl_reconcile(&a, &env) && hl_find(&a, HL_LOCAL, "fs1.app") == fs1, "boot: all mounted, still nothing moved");
    env = env_of(2, 2);
    check(hl_reconcile(&a, &env) && hl_find(&a, HL_LOCAL, "sd2.app") < 0 && hl_find(&a, HL_LOCAL, "sd0.app") == sd0 && sane(&a),
          "an uninstalled app disappears, the others stay");
    int hole = -1;
    for(int i = HL_DOCK; hole < 0; i++) if(i == hl_at(a.pages, 0) || a.cell[i].kind == HL_EMPTY) hole = i;
    env = env_of(4, 2);
    hl_reconcile(&a, &env);
    check(hl_find(&a, HL_LOCAL, "sd2.app") == hole && hl_find(&a, HL_LOCAL, "sd3.app") > hole && sane(&a), "new apps take the first free places");

    /* full */
    env = env_of(LZ_MAX_LOCAL_APPS, 0);
    hl_default(&a, &env);
    a.custom = true;
    while(a.pages < HL_PAGES) {                             /* one app alone on every other page */
        memset(&a.cell[hl_at(a.pages, 0)], 0, HL_CELLS * sizeof a.cell[0]);
        a.pages++;
    }
    int filled = 0;
    for(int i = HL_DOCK; i < HL_PLACES; i++) if(a.cell[i].kind == HL_EMPTY) {
        a.cell[i].kind = HL_LOCAL;
        snprintf(a.cell[i].id, sizeof a.cell[i].id, "x%d", i);
        filled++;
    }
    hl_item_t w = { .kind = HL_WIDGET, .id = "clock" };
    b = a;
    check(filled > 0 && hl_add(&a, &w, 0) == -1 && equal(&a, &b), "full: adding fails and changes nothing");
    check(hl_format(&a, text, HL_TEXT_MAX) > 0, "full: still fits into the file");
    check(hl_move(&a, hl_at(1, 0), 0) == 0 && sane(&a), "full: swapping still works");
    hl_remove(&a, hl_at(2, 0));
    int one = hl_find(&a, HL_LOCAL, "sd1.app");
    b = a;
    check(hl_move(&a, hl_at(0, 0), one) >= 0 || equal(&a, &b), "full: a move that does not fit is undone");
    check(sane(&a), "full: layout intact");

    /* a layout someone broke by hand still has Settings */
    memset(&a, 0, sizeof a);
    a.custom = true; a.pages = 1;
    for(int i = 0; i < HL_DOCK; i++) { a.cell[i].kind = HL_APP; snprintf(a.cell[i].id, 24, "%s", LZ_APPS[i].id); }
    env = env_of(0, 0);
    hl_reconcile(&a, &env);
    check(sane(&a), "Settings comes back if a layout lacks it");
    a.hidden[a.hidden_n].kind = HL_APP; snprintf(a.hidden[a.hidden_n++].id, 24, "settings");
    memset(&a.cell[hl_find(&a, HL_APP, "settings")], 0, sizeof a.cell[0]);
    hl_reconcile(&a, &env);
    check(sane(&a), "also when it was marked as hidden");

    for(int i = 0; i < LZ_WIDGET_COUNT; i++)
        if(strlen(LZ_WIDGETS[i].id) > 23 || strchr(LZ_WIDGETS[i].id, ' ') || LZ_WIDGETS[i].cols < 1 || LZ_WIDGETS[i].cols > 2 ||
           lz_widget_find(LZ_WIDGETS[i].id) != &LZ_WIDGETS[i]) check(false, LZ_WIDGETS[i].id);
    return g_fails;
}

/* ===== finger ===== */

extern uint64_t sim_clock_us;             /* main_sim.c: only moves in run(), so a slow computer sees the same touches */
void sim_clock_set(bool own);

static void (*g_finger)(int x, int y, bool down);
static void run(int ms)
{
    for(const uint64_t end = sim_clock_us + (uint64_t)ms * 1000; sim_clock_us < end; sim_clock_us += 2000) { lv_timer_handler(); lz_sc_run(); }
}
static void swipe(int x1, int y1, int x2, int y2)
{
    g_finger(x1, y1, true); run(40);
    for(int i = 1; i <= 8; i++) { g_finger(x1 + (x2 - x1) * i / 8, y1 + (y2 - y1) * i / 8, true); run(32); }
    g_finger(x2, y2, false); run(300);
}
static void tap(int x, int y)  { g_finger(x, y, true); run(60); g_finger(x, y, false); run(120); }
static void home(void)
{
    remove("lzdata_shots/home.cfg");
    lz_home_storage_ready();
    S.view = LZ_V_HOME; S.nav_depth = 0; S.home_page = 0; S.focus = LZ_HOME_FOCUS; S.hints = false;
    lz_rebuild(); run(400);
}
static bool saved_has(const char *s)
{
    static char buf[HL_TEXT_MAX + 1];
    int n = lz_store_load_file("home.cfg", buf, HL_TEXT_MAX);
    if(n < 0) return false;
    buf[n] = 0;
    return strstr(buf, s) != NULL;
}

int home_touch_test(void (*finger)(int, int, bool))
{
    g_fails = 0;
    g_finger = finger;
    S.settings.look = 0; lq_set_look(LQ_LOOK_GLASS); S.settings.developer = false;
    lz_note_activity();
    sim_clock_set(true);

    home();
    unsigned rb = lz_rebuild_count();
    swipe(250, 120, 60, 124);
    check(S.home_page == 1 && S.view == LZ_V_HOME, "swipe left over a tile shows page 2, opens nothing");
    swipe(60, 120, 250, 120);
    check(S.home_page == 0, "swipe right goes back");
    swipe(60, 120, 250, 120);
    check(S.home_page == 0, "nothing before the first page");
    g_finger(200, 120, true); run(40);
    for(int x = 190; x >= 150; x -= 10) { g_finger(x, 120, true); run(17); }
    g_finger(150, 120, false); run(300);
    check(S.home_page == 1, "a short flick is enough");
    g_finger(200, 120, true); run(40);
    g_finger(230, 120, true); run(40);
    g_finger(240, 120, true); run(200);
    g_finger(240, 120, false); run(300);
    check(S.home_page == 1, "a short slow drag springs back");
    swipe(120, 60, 124, 150);
    check(S.home_page == 1 && S.view == LZ_V_HOME, "an up and down swipe does nothing");
    tap(140, 166);
    check(S.home_page == 0, "tap left of the current dot");
    tap(180, 166);
    check(S.home_page == 1, "tap right of the current dot");
    check(lz_rebuild_count() == rb, "none of that rebuilt the screen");

    home();
    lz_go(LZ_V_SETTINGS); run(60);
    swipe(160, 190, 160, 110);
    const __typeof__(S.settings) was = S.settings;
    tap(20, 43);
    check(S.view == LZ_V_HOME && !memcmp(&was, &S.settings, sizeof was), "a finger just below the back arrow goes back and changes no setting");

    home();
    tap(120, 115);
    check(S.view == LZ_V_APPSTORE, "tap opens the app");
    home();
    tap(240, 60);
    check(S.view == LZ_V_MESSAGES, "tap opens a widget");

    home();
    g_finger(120, 115, true); run(800);
    check(lz_home_editing(), "holding a tile starts editing");
    g_finger(200, 60, true); run(60);
    g_finger(46, 200, true); run(80);            /* over the first dock slot */
    g_finger(46, 200, false); run(200);
    check(lz_home_editing() && !saved_has("LZHOME"), "nothing is saved while editing");
    lz_ui_key(LZ_K_BACK, 0); run(50);
    check(!lz_home_editing() && saved_has("d 0 b appstore\n") && saved_has("0 5 b messages\n"), "the same hold dragged it into the dock; saved when done");
    lz_home_storage_ready(); lz_rebuild(); run(50);
    tap(46, 205);
    check(S.view == LZ_V_APPSTORE, "after a restart it is still there");

    home();
    g_finger(46, 200, true); run(700); g_finger(46, 200, false); run(100);
    check(lz_home_editing() && S.view == LZ_V_HOME, "holding a dock tile starts editing, opens nothing");
    swipe(120, 115, 160, 12);
    swipe(80, 60, 160, 12);
    swipe(270, 205, 160, 12);
    tap(288, 12); run(100);                      /* Done */
    check(!lz_home_editing() && saved_has("h 0 b appstore\n") && !saved_has("w meshtastic") && saved_has("d 3 b settings\n"),
          "dropped on the top bar: app hidden, widget gone, Settings refuses");

    home();
    S.focus = 7; lz_rebuild();                   /* an installed app: hide it, search it, open it */
    lz_ui_key(LZ_K_CHAR, '2'); lz_ui_key(LZ_K_CHAR, 'x'); lz_ui_key(LZ_K_BACK, 0); run(50);
    bool hid = saved_has("h 0 p ") || saved_has("h 0 f ");
    for(const char *k = "offline"; *k; k++) lz_ui_key(LZ_K_CHAR, *k);
    lz_ui_key(LZ_K_ENTER, 0); run(50);
    check(hid && S.view == LZ_V_LOCALAPP_RUN, "a hidden installed app is found by search");

    home();
    S.focus = 5; lz_rebuild();                   /* the same with the App Store: there is no second tile for it */
    lz_ui_key(LZ_K_CHAR, '2'); lz_ui_key(LZ_K_CHAR, 'x'); lz_ui_key(LZ_K_BACK, 0); run(50);
    hid = saved_has("h 0 b appstore\n");
    for(const char *k = "app store"; *k; k++) lz_ui_key(LZ_K_CHAR, *k);
    lz_ui_key(LZ_K_ENTER, 0); run(50);
    check(hid && S.view == LZ_V_APPSTORE, "a hidden App Store is found by search");
    S.view = LZ_V_HOME; S.nav_depth = 0; S.home_page = 0; S.focus = LZ_HOME_FOCUS; lz_rebuild();
    lz_ui_key(LZ_K_CHAR, '2'); lz_ui_key(LZ_K_CHAR, 'a');
    for(int i = 0; i < 30; i++) lz_ui_key(LZ_K_DOWN, 0);      /* the only app not on Home: the last row */
    lz_ui_key(LZ_K_ENTER, 0); lz_ui_key(LZ_K_BACK, 0); run(50);
    check(!lz_home_editing() && saved_has(" b appstore\n") && !saved_has("h 0 b appstore\n"), "and Add puts it back");

    home();
    lz_ui_key(LZ_K_CHAR, '2'); run(300);
    g_finger(120, 115, true); run(40);
    g_finger(200, 115, true); run(40);
    g_finger(314, 60, true); run(800);
    check(S.home_page == 1, "held at the edge: next page");
    g_finger(120, 60, true); run(60);
    g_finger(120, 60, false); run(200);
    lz_ui_key(LZ_K_BACK, 0); run(100);
    check(saved_has("1 1 b appstore\n"), "and dropped there");
    home();
    sim_clock_set(false);
    return g_fails;
}
