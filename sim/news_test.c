/* News from the radio, on every screen and in every look: it must show, the picture
 * must be the one a rebuild gives, also for rows that are scrolled into view later,
 * and only what allowed() says may take a rebuild. While asleep nothing is built or
 * drawn, and the light goes on over a picture that is right. A mirror sees all news
 * at once, also asleep, and a new one starts with a picture that is right. */
#include "../src/ui/ui.h"
#include "../src/ui/scroller.h"
#include "../src/ui/lq/lq.h"
#include "../src/services/debug_mirror.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NPX (LZ_W * LZ_H)
extern uint64_t sim_clock_us;
void sim_clock_set(bool own);
void focus_seed(void);
void focus_ages(void);
const char *focus_case_open(int c, int look);
void focus_case_close(int c);

static const lv_color_t *g_fb;
static const unsigned long *g_flushed;
static int g_batt = 80;

static void battery(lz_sysinfo_t *o) { memset(o, 0, sizeof *o); o->battery_pct = g_batt; o->temp_c = 31; o->battery_v = 3.9f; o->uptime_s = 100; }

static void pass(int ms)
{
    for(; ms > 0; ms -= 10) { sim_clock_us += 10000; lv_timer_handler(); lz_sc_run(); lz_idle_tick(); lz_svc_ui_poll(LZ_UI_IDLE); }
}

/* ===== what comes in ===== */
enum { E_NODE, E_NODE_NEW, E_MC, E_MC_NEW, E_CHANNEL, E_DM, E_DM_NEW, E_CLOCK, E_BATTERY, EVENTS };
static const char *const WHAT[EVENTS] = { "a node", "a new node", "a MeshCore node", "a new MeshCore node", "a channel message",
                                          "a direct message", "a new chat", "the next minute", "the battery" };
#define NODE_EVENTS (1 << E_NODE | 1 << E_NODE_NEW | 1 << E_MC | 1 << E_MC_NEW)
#define CHAT_EVENTS (1 << E_CHANNEL | 1 << E_DM | 1 << E_DM_NEW)

static void nodeinfo(uint32_t num, int no)
{
    char id[12], name[24];
    snprintf(id, sizeof id, "!%08x", (unsigned)num);
    snprintf(name, sizeof name, "Heard %d times", no);
    lz_core_on_nodeinfo(num, id, name, "HRD", 0, "T-Deck", (float)(no % 9) - 3.5f);
}

static void happens(int e)
{
    static int no, chats;
    char s[32];
    snprintf(s, sizeof s, "late news %d", ++no);
    lz_thread_rt *last = NULL;
    for(int i = 0; i < lz_svc_thread_count_all(); i++) if(!lz_svc_thread_at(i)->is_channel && lz_svc_thread_at(i)->net == LZ_NET_MT) last = lz_svc_thread_at(i);
    switch(e) {
        case E_NODE:     nodeinfo(0x7e570001u, no); break;             /* in every list, near its top */
        case E_NODE_NEW: nodeinfo(0x7e580000u + (uint32_t)no, no); break;
        case E_MC: case E_MC_NEW: {
            uint8_t pub[32] = { e == E_MC ? 2 : (uint8_t)no, e == E_MC ? 0x57 : 0x58 };
            lz_core_on_mc_node(pub, s, 1, (float)(no % 7));
            break;
        }
        case E_CHANNEL:  lz_core_on_text(0x7e570003u, LZ_BROADCAST, s, 1, -5.0f); break;
        case E_DM:       lz_core_on_text(last->node_num, lz_svc_identity()->num, s, 1, -5.0f); break;
        case E_DM_NEW:   /* not on every screen: many chats and 64-bit objects fill LVGL's 96 KB */
            if(S.view == LZ_V_MESSAGES && !S.hints && chats < 3) chats++;
            lz_core_on_text(0x7e570010u + (uint32_t)chats, lz_svc_identity()->num, s, 1, -5.0f);
            break;
        case E_CLOCK:    sim_clock_us += 60000000; lz_note_activity(); break;
        case E_BATTERY:  g_batt = g_batt > 20 ? g_batt - 7 : 93; break;
    }
}

/* may it take a rebuild here? */
static bool allowed(int e)
{
    int mask = 0;
    switch(S.view) {
        case LZ_V_ONBOARD: case LZ_V_CONTROL: case LZ_V_SEARCH: case LZ_V_SYSTEM:
        case LZ_V_CONTACT:    mask = NODE_EVENTS | CHAT_EVENTS; break;               /* the last: when its age changes */
        case LZ_V_LOCK:       mask = CHAT_EVENTS; break;                             /* the card */
        case LZ_V_CONVO:      mask = S.convo && S.convo->is_channel ? 1 << E_CHANNEL : 1 << E_DM; break;
        case LZ_V_MESSAGES:   mask = S.hints ? NODE_EVENTS | CHAT_EVENTS : 1 << E_DM_NEW; break;    /* hints: also when an age changes */
        case LZ_V_MESHTASTIC: mask = 1 << E_NODE_NEW; break;
        case LZ_V_MESHCORE:   mask = 1 << E_MC_NEW; break;
        case LZ_V_CONTACTS:   mask = 1 << E_NODE_NEW | 1 << E_MC_NEW; break;
        default: break;
    }
    return mask >> e & 1;
}

/* ===== the picture ===== */
static int g_x1, g_y1, g_x2, g_y2;              /* where */
static long differs(const lv_color_t *a, const lv_color_t *b, int limit, int *max)
{
    long n = 0;
    *max = 0;
    g_x1 = LZ_W; g_y1 = LZ_H; g_x2 = g_y2 = -1;
    for(int i = 0; i < NPX; i++) {
        if(a[i].full == b[i].full) continue;
        int d = LV_MAX3(abs(LV_COLOR_GET_R(a[i]) - LV_COLOR_GET_R(b[i])) * 8, abs(LV_COLOR_GET_G(a[i]) - LV_COLOR_GET_G(b[i])) * 4,
                        abs(LV_COLOR_GET_B(a[i]) - LV_COLOR_GET_B(b[i])) * 8);
        if(d > *max) *max = d;
        if(d <= limit) continue;
        n++;
        g_x1 = LV_MIN(g_x1, i % LZ_W); g_x2 = LV_MAX(g_x2, i % LZ_W);
        g_y1 = LV_MIN(g_y1, i / LZ_W); g_y2 = LV_MAX(g_y2, i / LZ_W);
    }
    return n;
}
static void whole(void) { lv_obj_invalidate(lv_scr_act()); lv_refr_now(NULL); }

/* what scrolls into view, then the screen against a new one */
static int check(const char *name, const char *what)
{
    static lv_color_t now[NPX];
    int bad = 0, max;
    lv_obj_t *b = lz_nav_scroll();
    int y = b ? lv_obj_get_scroll_y(b) : 0, room = b ? lv_obj_get_scroll_bottom(b) : 0;
    if(room > 60) {
        lv_obj_scroll_by(b, 0, -60, LV_ANIM_OFF);
        pass(200);
        static lv_color_t on[NPX];
        memcpy(on, g_fb, sizeof on);
        whole();
        long n = differs(on, g_fb, 40, &max);   /* the compositor rounds, see scroll_test.c */
        if(n) { bad++; printf("  %s, %s: scrolled on, %ld px in %d,%d..%d,%d are old (%d)\n", name, what, n, g_x1, g_y1, g_x2, g_y2, max); }
        lv_obj_scroll_to_y(b, (lv_coord_t)y, LV_ANIM_OFF);
    }
    pass(300);                                  /* the lens may move */
    unsigned built = lz_rebuild_count();
    lz_ui_refresh();                            /* "3m" may be over since then */
    if(lz_rebuild_count() != built) pass(300); else lv_refr_now(NULL);
    memcpy(now, g_fb, sizeof now);
    lz_rebuild();
    if((b = lz_nav_scroll()) && lv_obj_get_scroll_y(b) != y) lv_obj_scroll_to_y(b, (lv_coord_t)y, LV_ANIM_OFF);
    pass(300);
    whole();
    long n = differs(now, g_fb, 0, &max);
    /* not on Terminal, whose cursor blinks, nor on Files: the chats' logs grow */
    if(n && S.view != LZ_V_TERMINAL && S.view != LZ_V_FILES) { bad++; printf("  %s, %s: %ld px in %d,%d..%d,%d differ from a rebuild (%d)\n", name, what, n, g_x1, g_y1, g_x2, g_y2, max); }
    return bad;
}

static int g_news, g_built;

static int screen(const char *name)
{
    int bad = 0;
    for(int e = 0; e < EVENTS; e++) {
        if((e == E_CLOCK || e == E_BATTERY) && S.view != LZ_V_LOCK && S.view != LZ_V_HOME && S.view != LZ_V_SETTINGS) continue;
        pass(1200);                             /* prepared, and nothing owed */
        lz_svc_ui_drawn();
        unsigned n = lz_rebuild_count();
        happens(e);
        pass(1200);
        n = lz_rebuild_count() - n;
        g_news++; g_built += (int)n;
        if(getenv("LZ_NEWS")) { lv_mem_monitor_t m; lv_mem_monitor(&m); printf("  %s, %s: %u rebuilds, %u KB free, %u in one piece, %d chats\n", name, WHAT[e], n, (unsigned)m.free_size / 1024, (unsigned)m.free_biggest_size / 1024, lz_svc_thread_count_all()); }
        if(n > allowed(e)) { bad++; printf("  %s, %s: rebuilt %u times\n", name, WHAT[e], n); }
        bad += check(name, WHAT[e]);
    }
    return bad;
}

/* ===== asleep ===== */
static int        g_light = 100, g_lit;
static lv_color_t g_seen[NPX];                  /* when the light went on */
static void backlight(int pct) { if(pct && !g_light) { g_lit++; memcpy(g_seen, g_fb, sizeof g_seen); } g_light = pct; }

static bool usb(const char *b, size_t n) { (void)b; (void)n; return true; }
static void mirror(bool on)
{
    static const lz_mirror_io_t io = { usb, lz_tick_ms, malloc };
    lz_mirror_init(&io);
    lz_mirror_line(on ? "@on" : "@off");
}

static int seen_wrong(const char *name, const char *when)      /* g_seen against a new screen */
{
    int max;
    lz_rebuild();
    whole();
    long d = differs(g_seen, g_fb, 0, &max);
    if(d) printf("  %s: %ld px in %d,%d..%d,%d were wrong: %s\n", name, d, g_x1, g_y1, g_x2, g_y2, when);
    return d != 0;
}

/* it sleeps, and a mirror watches: everything shows at once, the light stays off */
static int watched(const char *name)
{
    int bad = 0;
    for(int e = 0; e < EVENTS; e++) {
        lz_svc_ui_drawn();
        unsigned n = lz_rebuild_count();
        if(e == E_CLOCK) sim_clock_us += 60000000; else happens(e);       /* that one wakes it */
        pass(1500);
        n = lz_rebuild_count() - n;
        if(n > allowed(e)) { bad++; printf("  %s, %s: rebuilt %u times\n", name, WHAT[e], n); }
        memcpy(g_seen, g_fb, sizeof g_seen);
        bad += seen_wrong(name, WHAT[e]);
        if(!lz_is_dimmed() || g_light) { bad++; printf("  %s, %s: the light went on\n", name, WHAT[e]); }
    }
    return bad;
}

static int sleeping(int look)
{
    int bad = 0;
    static const struct { const char *name; int events; unsigned builds; bool mirror; } NIGHT[] = {
        { "a quiet night", 0, 0, false }, { "nodes", NODE_EVENTS, 0, false }, { "nodes and messages", NODE_EVENTS | CHAT_EVENTS, 1, false },
        { "a night with a mirror", NODE_EVENTS | CHAT_EVENTS, 0, true },
    };
    for(int k = 0; k < 4; k++) {
        S.settings.look = look; lq_set_look((lq_look_t)look);
        S.view = LZ_V_HOME; S.focus = 5; S.home_page = 0; S.nav_depth = 0; S.settings.timeout = 0;
        lz_rebuild();
        lz_note_activity();
        pass(1000);
        pass(15000);
        if(!lz_is_dimmed() || g_light || S.view != LZ_V_LOCK) { printf("  %s: it does not sleep\n", NIGHT[k].name); return 1; }
        pass(300);
        unsigned n = lz_rebuild_count();
        unsigned long px = *g_flushed;
        for(int i = 0; i < 40; i++) { for(int e = 0; e < E_CLOCK; e++) if(NIGHT[k].events >> e & 1) happens(e); pass(1500); }
        if(lz_rebuild_count() != n || *g_flushed != px) { bad++; printf("  %s: %u rebuilds and %lu px while asleep\n", NIGHT[k].name, lz_rebuild_count() - n, *g_flushed - px); }
        if(!lz_is_dimmed() || g_light) { bad++; printf("  %s: news switched the light on\n", NIGHT[k].name); }
        if(NIGHT[k].mirror) {
            mirror(true);
            lv_refr_now(NULL);
            memcpy(g_seen, g_fb, sizeof g_seen);
            bad += seen_wrong(NIGHT[k].name, "in its first picture") + watched(NIGHT[k].name);
            n = lz_rebuild_count();
        }
        g_lit = 0;
        lz_note_activity();
        if(g_light) { bad++; printf("  %s: light before the picture\n", NIGHT[k].name); }
        lz_idle_tick();
        if(!g_light || g_lit != 1) { bad++; printf("  %s: no light\n", NIGHT[k].name); }
        n = lz_rebuild_count() - n;
        if(n != NIGHT[k].builds) { bad++; printf("  %s: %u rebuilds on wake-up, not %u\n", NIGHT[k].name, n, NIGHT[k].builds); }
        bad += seen_wrong(NIGHT[k].name, "when the light went on");
        if(NIGHT[k].mirror) mirror(false);
    }
    return bad;
}

int news_selftest(const lv_color_t *fb, const unsigned long *flushed, bool prepared)
{
    static const char *const LOOKS[3] = { "Glass", "Solid", "Outdoor" };
    int fails = 0;
    setvbuf(stdout, NULL, _IOLBF, 0);
    g_fb = fb; g_flushed = flushed;
    if(!prepared) { lz_note_activity(); focus_seed(); }
    lz_set_sysinfo_cb(battery);
    lz_set_backlight_cb(backlight);
    sim_clock_set(true);
    lz_sc_enable(true);
    int timeout = S.settings.timeout;
    S.settings.timeout = 4;
    for(int look = 0; look < 3; look++) {
        int bad = 0;
        const char *name;
        g_news = g_built = 0;
        for(int c = 0; (name = focus_case_open(c, look)); c++) { bad += screen(name); focus_case_close(c); }
        focus_case_open(0, look);
        S.focus = 8;                            /* Messages, the first in the dock */
        lz_rebuild();
        bad += screen("Home, on the dock");
        S.view = LZ_V_LOCK; S.focus = 0;
        lz_rebuild();
        bad += screen("Lock");
        for(int k = 0; k < 2; k++) {
            lz_thread_rt *t = lz_svc_channel_thread();
            for(int i = 0; k && i < lz_svc_thread_count_all(); i++) if(!lz_svc_thread_at(i)->is_channel && lz_svc_thread_at(i)->net == LZ_NET_MT) t = lz_svc_thread_at(i);
            S.view = LZ_V_HOME; S.nav_depth = 0;
            lz_open_convo(t);
            bad += screen(k ? "Chat, open" : "Channel, open");
        }
        printf("%s: news: %s: %d times on all screens, %d rebuilds, and every picture is as after one\n", bad ? "FAIL" : "ok  ", LOOKS[look], g_news, g_built);
        fails += bad != 0;
        bad = sleeping(look);
        printf("%s: news: %s: asleep nothing is built or drawn, then once, before the light goes on; a mirror sees it at once\n", bad ? "FAIL" : "ok  ", LOOKS[look]);
        fails += bad != 0;
        S.settings.timeout = 4;
    }
    S.settings.timeout = timeout;
    sim_clock_set(false);
    focus_ages();
    lz_set_sysinfo_cb(NULL);
    lz_set_backlight_cb(NULL);
    return fails;
}
