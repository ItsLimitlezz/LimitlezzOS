/**
 * A card that fails while it is read (part of `--selftest`): what is on it must
 * survive, and what is new must be added once it works again. See card_fault.h.
 */
#include "lvgl.h"
#include "ui/ui.h"
#include "ui/home_layout.h"
#include "services/mesh.h"
#include "card_fault.h"
#include "sim_fs.h"
#include "services/debug_trace.h"
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DIR "lzdata_card"
extern void lz_store_init(const char *datadir);
extern void lz_store_save_settings(const lz_user_settings_t *s);
extern bool lz_store_load_settings(lz_user_settings_t *s);
extern void lz_store_save_identity(const char *longn, const char *shortn);
extern bool lz_store_load_identity(char *longn, int ln, char *shortn, int sn);
extern void lz_store_save_mc_key(const uint8_t *k);
extern bool lz_store_load_mc_key(uint8_t *k);
extern void lz_store_save_mt_key(const uint8_t *k);
extern bool lz_store_load_mt_key(uint8_t *k);
extern int  lz_store_load_nodes(lz_node_rt *out, int cap);
extern int  lz_store_load_threads(lz_thread_rt *out, int cap);

static int g_fails;
static void check(bool ok, const char *what)
{
    printf("%s: card: %s\n", ok ? "ok  " : "FAIL", what);
    if(!ok) g_fails++;
    fflush(stdout);
}

enum { SET, ID, MC, MT, THR, NOD, HOM, N_FILES };
static const char *const NAME[N_FILES] = { "settings.cfg", "identity.txt", "mc_id.txt", "mt_pki.txt",
                                           "threads.idx", "nodes.db", "home.cfg" };
typedef struct { char *b; long n; } blob_t;
static blob_t g_was[N_FILES];

static blob_t slurp(const char *name)              /* n = -1: no such file */
{
    char path[80];
    snprintf(path, sizeof path, DIR "/%s", name);
    blob_t r = { NULL, -1 };
    FILE *f = fopen(path, "rb");
    if(!f) return r;
    r.b = calloc(1, 1 << 17);
    r.n = (long)fread(r.b, 1, (1 << 17) - 1, f);
    fclose(f);
    return r;
}
static bool is(const char *name, const blob_t *want)
{
    blob_t now = slurp(name);
    bool ok = now.n == want->n && (now.n < 0 || memcmp(now.b, want->b, (size_t)now.n) == 0);
    free(now.b);
    return ok;
}
static void put(const char *name, const char *b, long n)
{
    char path[80];
    snprintf(path, sizeof path, DIR "/%s", name);
    FILE *f = fopen(path, "wb");
    if(f) { fwrite(b, 1, (size_t)n, f); fclose(f); }
}
static void put_all_back(void)
{
    sim_reset_dir(DIR);
    system("mkdir -p " DIR);
    for(int i = 0; i < N_FILES; i++) put(NAME[i], g_was[i].b, g_was[i].n);
}

/* start with what is on the card, as the device does */
static void boot(void)
{
    lz_svc_init(DIR, false);
    S.settings.tx = 3; S.settings.bright = 74; S.settings.look = 0;      /* a restart forgets them */
    lz_ui_ready();
    S.view = LZ_V_HOME;
    lz_rebuild();                          /* reads home.cfg */
}

static uint8_t g_key[32], g_other[32];

/* 20 people, 3 of them with a chat, a contact, and everything else set */
static void fill(void)
{
    sim_reset_dir(DIR);
    system("mkdir -p " DIR);
    lz_svc_init(DIR, false);
    lz_svc_set_identity("Old Owner", "OLD");
    uint32_t me = lz_svc_identity()->num;
    for(uint32_t i = 1; i <= 20; i++) {
        char id[16], name[24], sc[8];
        snprintf(id, sizeof id, "!%08x", 0x9000u + i);
        snprintf(name, sizeof name, "Person %u", i);
        snprintf(sc, sizeof sc, "P%u", i);
        lz_core_on_nodeinfo(0x9000u + i, id, name, sc, 0, "TBEAM", -5.0f);
    }
    lz_svc_node_by_num(0x9002)->contact = true;
    for(uint32_t i = 1; i <= 3; i++) lz_core_on_text(0x9000u + i, me, "hello from before", 0, -5.0f);
    lz_svc_flush();
    lz_user_settings_t s;
    memset(&s, 0, sizeof s);
    s.net_mt = true; s.bright = 40; s.tx = 1; s.timeout = 3; s.look = 1; s.app_source = LZ_APP_SOURCE_OFFICIAL;
    lz_store_save_settings(&s);
    for(int i = 0; i < 32; i++) { g_key[i] = (uint8_t)(i + 1); g_other[i] = (uint8_t)(99 - i); }
    lz_store_save_mc_key(g_key);
    lz_store_save_mt_key(g_key);
    lz_ui_ready();
    S.view = LZ_V_HOME;
    lz_rebuild();
    hl_t *l = calloc(1, sizeof *l);
    hl_env_t env = { NULL, 0, true, true, "/appfs", false };
    hl_default(l, &env);
    l->custom = true;
    hl_move(l, hl_find(l, HL_APP, "settings"), 1);
    check(hl_save(l), "a layout to begin with");
    free(l);
    for(int i = 0; i < N_FILES; i++) { free(g_was[i].b); g_was[i] = slurp(NAME[i]); }
    bool all = true;
    for(int i = 0; i < N_FILES; i++) all = all && g_was[i].n > 0;
    check(all, "all files are there to begin with");
}

/* what a user and a mesh do in an hour */
static void use_it(void)
{
    uint32_t me = lz_svc_identity()->num;
    lz_core_on_nodeinfo(0xA001, "!0000a001", "Newcomer", "NEW", 0, "TBEAM", -5.0f);
    lz_core_on_text(0xA001, me, "hello from now", 0, -5.0f);
    lz_core_on_text(0x9001, me, "me again", 0, -5.0f);
    S.settings.tx = 2;
    lz_settings_save();
    if(!lz_store_held()) return;
    lz_store_save_mc_key(g_other);
    lz_store_save_mt_key(g_other);
}

static int people(const lz_node_rt *n, int c)
{
    int k = 0;
    for(int i = 0; i < c; i++) k += n[i].num > 0x9000 && n[i].num <= 0x9000 + 20 && strncmp(n[i].name, "Person ", 7) == 0;
    return k;
}

static int people_now(void)
{
    const lz_node_rt *n;
    int c = lz_svc_nodes(&n);
    return people(n, c);
}

/* is everything from before and from now on the card? read by a new start */
static void check_merged(const char *what)
{
    static lz_node_rt nd[LZ_MAX_NODES];
    static lz_thread_rt th[LZ_MAX_THREADS];
    char ln[24] = "", sn[6] = "", t[120];
    uint8_t k[32], k2[32];
    lz_user_settings_t s;
    memset(&s, 0, sizeof s);
    lz_store_init(DIR);
    int n = lz_store_load_nodes(nd, LZ_MAX_NODES), c = lz_store_load_threads(th, LZ_MAX_THREADS);
    bool contact = false, newcomer = false;
    for(int i = 0; i < n; i++) { contact |= nd[i].num == 0x9002 && nd[i].contact; newcomer |= nd[i].num == 0xA001; }
    snprintf(t, sizeof t, "%s: everyone is still there, the contact and the newcomer too", what);
    check(people(nd, n) == 20 && contact && newcomer, t);
    int old = 0, fresh = 0, again = 0;
    for(int i = 0; i < c; i++) {
        old += th[i].node_num == 0x9002 || th[i].node_num == 0x9003;
        fresh += th[i].node_num == 0xA001 && !strcmp(th[i].last_text, "hello from now");
        again += th[i].node_num == 0x9001 && !strcmp(th[i].last_text, "me again");
    }
    snprintf(t, sizeof t, "%s: old chats, the new chat and the newest line are there, once each", what);
    check(old == 2 && fresh == 1 && again == 1, t);
    snprintf(t, sizeof t, "%s: the saved settings, with the one the user changed", what);
    check(lz_store_load_settings(&s) && s.bright == 40 && s.look == 1 && s.timeout == 3 && s.tx == 2, t);
    snprintf(t, sizeof t, "%s: name and keys are the old ones", what);
    check(lz_store_load_identity(ln, sizeof ln, sn, sizeof sn) && !strcmp(ln, "Old Owner") &&
          lz_store_load_mc_key(k) && !memcmp(k, g_key, 32) && lz_store_load_mt_key(k2) && !memcmp(k2, g_key, 32), t);
    snprintf(t, sizeof t, "%s: Home is arranged as before", what);
    check(is("home.cfg", &g_was[HOM]), t);
}

static void test_fault(long at, const char *what)
{
    char t[120];
    put_all_back();
    cf_set(NULL, at, 0);                   /* every file */
    boot();
    snprintf(t, sizeof t, "%s: no first start, and the user is told", what);
    check(!lz_svc_needs_onboarding() && lz_svc_storage_note(), t);
    uint8_t k[32];
    lz_store_load_mc_key(k); lz_store_load_mt_key(k);
    use_it();
    lz_svc_flush();
    hl_t *l = calloc(1, sizeof *l);
    hl_env_t env = { NULL, 0, true, true, "/appfs", false };
    hl_default(l, &env);
    if(g_was[HOM].n > at) hl_save(l);
    free(l);
    lz_svc_storage_retry();                /* and it still fails */
    lz_svc_flush();
    /* the card works again, but nobody has read it yet: saving now would be too early */
    cf_clear();
    lz_settings_save();
    lz_svc_flush();
    lz_store_save_mc_key(g_other);
    for(int i = 0; i < N_FILES; i++) {
        if(g_was[i].n <= at) continue;     /* got all of it */
        snprintf(t, sizeof t, "%s: %s is untouched", what, NAME[i]);
        check(is(NAME[i], &g_was[i]), t);
    }
    lz_svc_storage_retry();
    lz_store_load_mc_key(k); lz_store_load_mt_key(k);      /* the radio backend does this on the device */
    lz_svc_flush();
    snprintf(t, sizeof t, "%s: after that all is well", what);
    check(!lz_store_held() && !lz_svc_storage_note() && S.settings.bright == 40 && S.settings.tx == 2 &&
          !strcmp(lz_svc_identity()->long_name, "Old Owner"), t);
    check_merged(what);
}

int card_selftest(void)
{
    lz_view_t view = S.view;
    cf_clear();
    fill();

    test_fault(-1, "cannot be opened");
#ifndef _WIN32
    test_fault(0, "opens, but gives nothing");
    test_fault(9, "stops in the first line");
    test_fault(120, "stops in the middle");
#endif

    /* the long ones alone, cut in the middle of a line: what was read is shown */
    put_all_back();
#ifndef _WIN32
    cf_set("nodes.db", g_was[NOD].n / 2, 0);
    boot();
    int some = people_now();
    check(some > 3 && some < 20, "half of nodes.db: the people read so far are shown");
    use_it();
    lz_svc_flush();
    check(is("nodes.db", &g_was[NOD]) && !is("threads.idx", &g_was[THR]), "half of nodes.db: only that file is held");
    cf_clear();
    lz_svc_storage_retry();
    lz_svc_flush();
    check_merged("half of nodes.db");
#endif

    /* it fails for a moment, or until the card is started again */
    put_all_back();
    cf_set(NULL, 5, 2);
    boot();
    use_it();
    lz_svc_flush();
    check(!lz_store_held() && !lz_svc_storage_note(), "a short failure at the start: nobody notices");
    check_merged("a short failure at the start");
    put_all_back();
    cf_clear();
    cf_set(NULL, -1, 0);
    cf_heal_after = 2;
    boot();
    check(!lz_store_held() && cf_restarts == 2, "a card that needs two restarts gets them");
    use_it();
    lz_svc_flush();
    check_merged("a card that needs two restarts");

    /* a restart that fails leaves nothing mounted: then every file is "missing" */
    put_all_back();
    cf_clear();
    cf_state = LZ_CARD_GONE;
    boot();
    check(!lz_svc_needs_onboarding() && lz_store_held(), "no card behind the folder: not a first start");
    use_it();
    lz_svc_flush();
    cf_state = LZ_CARD_OTHER;
    lz_svc_storage_retry();
    check(lz_store_held() && lz_svc_storage_note() && strstr(lz_svc_storage_note(), "Different"), "another card: said, and left alone");
    cf_clear();
    lz_svc_storage_retry();
    lz_store_save_mc_key(g_key); lz_store_save_mt_key(g_key);
    lz_svc_flush();
    check_merged("no card for a while");

    /* the user picks a name while the old one is unreadable: the newest wins */
    put_all_back();
    cf_set("identity.txt", -1, 0);
    boot();
    lz_svc_set_identity("New Owner", "NEW");
    bool kept = is("identity.txt", &g_was[ID]);
    cf_clear();
    lz_svc_storage_retry();
    char ln[24] = "", sn[6] = "";
    check(kept && lz_store_load_identity(ln, sizeof ln, sn, sizeof sn) && !strcmp(ln, "New Owner"),
          "a name given meanwhile is saved once the card works");

    /* the loop does it by itself */
    put_all_back();
    cf_set("nodes.db", -1, 0);
    boot();
    cf_clear();
    for(int i = 0; i < 1300 && lz_store_held(); i++) { lz_svc_loop(); SDL_Delay(10); }
    check(!lz_store_held() && people_now() == 20, "the main loop tries again without being asked");

    /* the only good copy is a .tmp that cannot be read */
    put_all_back();
    rename(DIR "/settings.cfg", DIR "/settings.cfg.tmp");
    rename(DIR "/nodes.db", DIR "/nodes.db.tmp");
    rename(DIR "/threads.idx", DIR "/threads.idx.tmp");
    cf_set(".tmp", -1, 0);
    boot();
    use_it();
    lz_svc_flush();
    check(is("settings.cfg.tmp", &g_was[SET]) && is("nodes.db.tmp", &g_was[NOD]) && is("threads.idx.tmp", &g_was[THR]),
          "an interrupted save that cannot be read is not overwritten");
    cf_clear();
    lz_svc_storage_retry();
    lz_svc_flush();
    check_merged("an interrupted save");

    /* a .tmp from a failed save is older than the file: never put it in front */
    put_all_back();
    put("nodes.db.tmp", "v2|1|!00000001|0|", 17);
    cf_set("nodes.db", -1, 0);
    boot();
    lz_svc_flush();
    cf_clear();
    check(is("nodes.db", &g_was[NOD]), "a leftover .tmp does not replace a file that cannot be read");

    /* damaged: kept as .bad, and what can be read is used */
    put_all_back();
    blob_t bad[N_FILES];
    static const int LONG[3] = { THR, NOD, HOM };
    for(int i = 0; i < 3; i++) {
        int f = LONG[i];
        bad[f].n = g_was[f].n;
        bad[f].b = calloc(1, (size_t)g_was[f].n + 1);
        memcpy(bad[f].b, g_was[f].b, (size_t)g_was[f].n);
        memset(bad[f].b + g_was[f].n / 2, 0, 40);
        put(NAME[f], bad[f].b, bad[f].n);
    }
    bad[SET] = (blob_t){ (char *)"5 1 0", 5 };
    put("settings.cfg", bad[SET].b, bad[SET].n);
    boot();
    check(lz_svc_storage_note() && !lz_store_held() && people_now() >= 15, "damaged files: the rest is used, the user is told");
    use_it();
    lz_svc_flush();
    hl_t *l = calloc(1, sizeof *l);
    hl_env_t env = { NULL, 0, true, true, "/appfs", false };
    hl_default(l, &env);
    check(hl_save(l), "damaged files: a new layout can be saved");
    free(l);
    check(is("threads.idx.bad", &bad[THR]) && is("nodes.db.bad", &bad[NOD]) && is("home.cfg.bad", &bad[HOM]) &&
          is("settings.cfg.bad", &bad[SET]), "damaged files: kept as they were, as .bad");
    boot();
    check(!lz_svc_storage_note() && people_now() >= 15, "damaged files: the next start is a normal one");
    for(int i = 0; i < 3; i++) free(bad[LONG[i]].b);

    /* nothing there: the normal first start */
    sim_reset_dir(DIR);
    system("mkdir -p " DIR);
    boot();
    check(lz_svc_needs_onboarding() && !lz_store_held() && !lz_svc_storage_note(), "an empty card is a first start");
    lz_svc_set_identity("First", "1ST");
    lz_settings_save();
    lz_svc_flush();
    check(slurp("identity.txt").n > 0 && slurp("nodes.db").n > 0 && slurp("settings.cfg").n > 0, "and everything is saved on it");

    cf_clear();
    lz_store_init(NULL);
    sim_reset_dir(DIR);
    S.view = view;
    printf("CARD SELFTEST: %s\n", g_fails ? "FAILED" : "all passed");
    return g_fails;
}
