/**
 * A card that fails while it is read (part of `--selftest`): what is on it must
 * survive, and what is new must be added once it works again. See card_fault.h.
 */
#include "lvgl.h"
#include "services/mt_preset.h"
#include "ui/ui.h"
#include "ui/home_layout.h"
#include "services/mesh.h"
#include "services/app_rt.h"
#include "services/appstore.h"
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
extern void lz_store_append(const char *addr, const lz_msg_rt *m);
extern int  lz_store_load_tail(const char *addr, lz_msg_rt *ring, int cap);
extern bool lz_store_find_delivery(const char *addr, uint32_t pkt_id, lz_msg_rt *out);
extern bool lz_store_update_delivery(const char *addr, uint32_t old_pkt_id, uint32_t new_pkt_id, uint8_t status,
                                     uint8_t retries, uint8_t fail_reason);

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

extern int sim_mc_path;                /* what the radio was told */

/* start with what is on the card, as the device does */
static void boot(void)
{
    lz_svc_init(DIR, false);
    S.settings.tx = 3; S.settings.bright = 74; S.settings.look = 0; S.settings.mc_path = sim_mc_path = 0;
    lz_mt_radio_load(S.settings.mt_preset = S.settings.mt_slot = 0, 0);      /* a restart forgets them */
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
    s.net_mt = true; s.bright = 40; s.tx = 1; s.timeout = 3; s.look = 1; s.app_source = LZ_APP_SOURCE_OFFICIAL; s.mc_path = 2; s.mt_preset = 9; s.mt_slot = 45;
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
    check(lz_store_load_settings(&s) && s.bright == 40 && s.look == 1 && s.timeout == 3 && s.mc_path == 2 && s.tx == 2 && s.mt_preset == 9 && s.mt_slot == 45, t);
    snprintf(t, sizeof t, "%s: name and keys are the old ones", what);
    check(lz_store_load_identity(ln, sizeof ln, sn, sizeof sn) && !strcmp(ln, "Old Owner") &&
          lz_store_load_mc_key(k) && !memcmp(k, g_key, 32) && lz_store_load_mt_key(k2) && !memcmp(k2, g_key, 32), t);
    snprintf(t, sizeof t, "%s: Home is arranged as before", what);
    check(is("home.cfg", &g_was[HOM]), t);
}

/* somebody announces keys while the saved ones cannot be read */
static void test_keys(void)
{
    uint8_t k[32], mc[32] = { 0, 0, 0x90, 2, 7 };          /* its number is that of a Meshtastic contact */
    put_all_back();
    boot();
    lz_core_on_pubkey(0x9001, g_key);
    lz_svc_flush();
    cf_set("nodes.db", -1, 0);
    boot();
    lz_core_on_pubkey(0x9001, g_other);
    lz_core_on_mc_node(mc, "Fake", 1, 5);
    bool away = lz_store_held() && lz_svc_node_pubkey(0x9001, k) && !memcmp(k, g_other, 32);
    cf_clear();
    lz_svc_storage_retry();
    lz_svc_flush();
    lz_node_rt *n = lz_svc_node_by_num(0x9001), *c = lz_svc_node_by_num(0x9002);
    check(away && n && !memcmp(n->pubkey, g_key, 32) && n->key_state == LZ_KEY_OFFERED && !memcmp(n->key_offered, g_other, 32),
          "another key came while the saved one could not be read: the saved one counts, the user is asked");
    check(c && c->net == LZ_NET_MT && c->contact && !strcmp(c->name, "Person 2"), "...and a device of the other network does not replace a saved contact");
    boot();
    check(lz_svc_node_pubkey(0x9001, k) && !memcmp(k, g_key, 32), "...also after a restart");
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
          S.settings.mc_path == 2 && sim_mc_path == 2 && mt_radio().p->num == 9 && mt_radio().slot == 45 && !strcmp(lz_svc_identity()->long_name, "Old Owner"), t);
    check_merged(what);
}

/* ---- a setting is changed while the saved ones cannot be read ---- */

/* in the order of settings.cfg: a new one there makes this test fail until it is here, too */
#define SETTINGS(X) X(net_mt) X(net_mc) X(settings.airtime) X(settings.tx) X(settings.gps) X(settings.bright) X(settings.timeout) \
                    X(settings.kb_light) X(settings.tz_idx) X(settings.clock24) X(settings.save) X(settings.developer) \
                    X(settings.app_source) X(settings.look) X(settings.mc_path) X(settings.mt_preset) X(settings.mt_slot)
enum { N_SETTINGS = 17, PRESET = 15, SLOT };                /* these two belong together: a slot is for one preset */
static void set(int which, int v)
{
    int i = 0;
    #define X(f) if(i++ == which) S.f = v;
    SETTINGS(X)
    #undef X
}
static int line_of(char *out, const int *v)                /* the file with these */
{
    int at = sprintf(out, "5");
    for(int i = 0; i < N_SETTINGS; i++) at += sprintf(out + at, " %d", v[i]);
    return at + sprintf(out + at, "\n");
}

static void test_settings(void)
{
    static const int START[N_SETTINGS] = { 1, 0, 0, 3, 0, 74, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    static const int SAVED[N_SETTINGS] = { 0, LZ_MESHCORE_ENABLED, 1, 1, 1, 40, 3, 2, 5, 1, 1, 1, 1, 2, 2, 9, 45 };
    char all[80], line[80], t[100];
    const blob_t want = { all, line_of(all, SAVED) };
    for(int k = 0; k <= N_SETTINGS; k++) {                 /* the last time nothing is changed */
        int card[N_SETTINGS + 1];
        memcpy(card, SAVED, sizeof SAVED);
        if(k == SLOT) continue;                            /* with PRESET */
        card[k] = START[k % N_SETTINGS];
        if(k == PRESET) card[SLOT] = START[SLOT];
        put_all_back();
        put("settings.cfg", line, line_of(line, card));
        for(int i = 0; i < N_SETTINGS; i++) set(i, START[i]);
        cf_set("settings.cfg", -1, 0);
        boot();
        if(k < N_SETTINGS) { set(k, SAVED[k]); if(k == PRESET) set(SLOT, SAVED[SLOT]); lz_settings_save(); }
        bool away = lz_store_held() == LZ_FILE_SETTINGS && !sim_mc_path;
        cf_clear();
        lz_svc_storage_retry();
        if(k < N_SETTINGS) snprintf(t, sizeof t, "setting %d changed while the others cannot be read: it stays, and they are as saved", k + 1);
        else snprintf(t, sizeof t, "settings that can be read again: all as saved, and the radio knows the 3 bytes");
        check(away && !lz_store_held() && is("settings.cfg", &want) && S.settings.mc_path == 2 && sim_mc_path == 2 && mt_radio().p->num == 9 && mt_radio().slot == 45, t);
    }
    int card[N_SETTINGS];                                  /* only the slot is changed, for LongFast: on the card is another preset */
    memcpy(card, SAVED, sizeof SAVED);
    put_all_back();
    put("settings.cfg", line, line_of(line, card));
    for(int i = 0; i < N_SETTINGS; i++) set(i, START[i]);
    cf_set("settings.cfg", -1, 0);
    boot();
    lz_mt_radio_set(0, 7);
    bool away = lz_store_held() == LZ_FILE_SETTINGS;
    cf_clear();
    lz_svc_storage_retry();
    card[PRESET] = 0; card[SLOT] = 7;
    const blob_t mixed = { line, line_of(line, card) };
    check(away && is("settings.cfg", &mixed) && mt_radio().p->num == 0 && mt_radio().slot == 7, "a frequency slot chosen meanwhile is not used with the preset on the card");
}

/* ---- the clock is corrected after a late merge ---- */

extern void lz_tk_test_restart(uint32_t build);
extern uint32_t lz_storage_first_ms;

static uint32_t ts_of(uint32_t num)
{
    for(int i = 0; i < lz_svc_thread_count_all(); i++) {
        lz_thread_rt *t = lz_svc_thread_at(i);
        if(t && t->node_num == num) return t->last_ts;
    }
    return 0;
}

static void test_late_clock(bool unset)
{
    char t[140];
    uint32_t t0 = lz_svc_epoch(), me = lz_svc_identity()->num;
    put_all_back();
    cf_set(NULL, -1, 0);
    if(unset) lz_tk_test_restart(t0 - 86400 * 3);
    boot();
    lz_core_on_text(0xA001, me, "hello from now", 0, -5.0f);
    cf_clear();
    lz_svc_storage_retry();
    uint32_t old = ts_of(0x9002), oldn = lz_svc_node_by_num(0x9005)->last_heard;
    snprintf(t, sizeof t, "late merge, clock %s: new chats are above the old ones", unset ? "unknown" : "known");
    check(old && ts_of(0xA001) > (unset ? old : old - 1), t);
    lz_svc_set_time(t0 + 500000);
    lz_svc_flush();
    static lz_thread_rt th[LZ_MAX_THREADS];
    static lz_node_rt nd[LZ_MAX_NODES];
    int c = lz_store_load_threads(th, LZ_MAX_THREADS), n = lz_store_load_nodes(nd, LZ_MAX_NODES);
    bool same = ts_of(0x9002) == old && lz_svc_node_by_num(0x9005)->last_heard == oldn;
    for(int i = 0; i < c; i++) same = same && (th[i].node_num != 0x9002 || th[i].last_ts == old);
    for(int i = 0; i < n; i++) same = same && (nd[i].num != 0x9005 || nd[i].last_heard == oldn);
    snprintf(t, sizeof t, "late merge, clock %s: setting the clock leaves the old times alone", unset ? "unknown" : "known");
    check(same, t);
    if(unset) check(ts_of(0xA001) + 100 > t0 + 500000, "late merge: and moves the new ones along");
    lz_svc_set_time(t0);
}

/* ---- anything an older version could have written ---- */

static const char *const ODD[] = {
    "", "Plain", "\xF0\x9F\x9A\x97 \xF0\x9F\x94\xA7 car", "a\nb", "a\n|b", "\n", "\n\n|", "|", "|||||||||||", "a|b",
    "\r", "a\r\nb|c", "\t\x01\x7F", "\xFF\xFE\xFD", "\n\xFF\xFF", "\n\xF8|\xF9", "v2|3", "\nv3|1|2", "#", "\n#|x",
    "123456789012345678901234567", "\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF",
    "\xF0\x9F\x9A\x97\xF0\x9F\x9A\x97\xF0\x9F\x9A\x97\xF0\x9F\x9A\x97\xF0\x9F\x9A\x97\xF0\x9F\x9A\x97\xF0\x9F\x9A",
};
#define ODD_N ((int)(sizeof ODD / sizeof ODD[0]))

static bool any_bad(void)
{
    for(int i = 0; i < N_FILES; i++) {
        char n[40];
        snprintf(n, sizeof n, "%s.bad", NAME[i]);
        blob_t b = slurp(n);
        free(b.b);
        if(b.n >= 0) { printf("     %s\n", n); return true; }
    }
    return false;
}

static void test_old_files(void)
{
    /* the exact formats of the releases before */
    put_all_back();
    bool clean = true;
    for(int k = 0; k < 2 * ODD_N; k++) {
        FILE *f = fopen(DIR "/threads.idx", "wb"), *g = fopen(DIR "/nodes.db", "wb");
        for(int i = 0; i < ODD_N; i++) {
            char prev[72];
            snprintf(prev, sizeof prev, "%s%s%s", ODD[(i + k) % ODD_N], k & 1 ? ODD[(i + 2 * k) % ODD_N] : "", k & 1 ? ODD[i] : "");
            fprintf(f, "%s|%d|%u|%u|%d|%d|%s|%s|%s\n", "!00009001", 0, 0x9100u + i, 1700000000u, 0, 1, "direct", ODD[i], prev);
            fprintf(g, "%s|%u|%s|%d|%s|%s|%d|%d|%u|%.1f|%s|%s|%s|%s|%u|%ld|%ld|%ld|%u|%u|%u|%u|%d|%u|%u|%u\n",
                    "v2", 0x9100u + i, "!00009100", 0, "Client", "TBEAM", 50, 0, 1700000000u, -5.0, "-",
                    ODD[(i + k) % ODD_N], ODD[i], "-", 0u, 0L, 0L, 0L, 0u, 0u, 0u, 0u, 0, 0u, 0u, 0u);
        }
        fclose(f); fclose(g);
        boot();
        clean = clean && !lz_svc_storage_note() && !lz_store_held();
        if(k > 1) continue;
        use_it();
        lz_svc_flush();
        clean = clean && !any_bad();
    }
    check(clean, "odd names and previews from an older version are not called damaged");

    clean = true;
    for(int i = 0; i < ODD_N; i++) {
        put_all_back();
        FILE *f = fopen(DIR "/identity.txt", "wb");
        fprintf(f, "%s|%s\n", ODD[i], "ABC");
        fclose(f);
        boot();
        clean = clean && !lz_svc_storage_note();
        lz_svc_set_identity("Me", "ME");
        clean = clean && !any_bad();
        boot();
        clean = clean && !lz_svc_needs_onboarding() && !strcmp(lz_svc_identity()->long_name, "Me");
    }
    check(clean, "an odd own name from an older version is not called damaged");

    /* and now they are written so that they can be read */
    put_all_back();
    boot();
    lz_core_on_nodeinfo(0xA002, "!0000a002", "Ev\nil|Name", "E\n|", 0, "TBEAM", -5.0f);
    lz_core_on_text(0xA002, lz_svc_identity()->num, "one\ntwo|three", 0, -5.0f);
    lz_svc_flush();
    boot();
    lz_node_rt *n = lz_svc_node_by_num(0xA002);
    lz_thread_rt *t = NULL;
    for(int i = 0; i < lz_svc_thread_count_all(); i++) if(lz_svc_thread_at(i)->node_num == 0xA002) t = lz_svc_thread_at(i);
    check(n && !strcmp(n->name, "Ev il/Name") && !strcmp(n->shortcode, "E /") && t && !strcmp(t->name, "Ev il/Name") &&
          !strcmp(t->last_text, "one two|three"), "a name with a line break or a bar in it survives a restart");
}

/* ---- more chats than fit ---- */

static int saved_here(void)
{
    int k = 0;
    for(int i = 0; i < lz_svc_thread_count_all(); i++) {
        uint32_t u = lz_svc_thread_at(i)->node_num;
        k += u > 0x9200 && u <= 0x9200 + LZ_MAX_THREADS;
    }
    return k;
}

static void full_card(void)
{
    put_all_back();
    FILE *f = fopen(DIR "/threads.idx", "wb");
    for(unsigned i = 1; i <= LZ_MAX_THREADS; i++)
        fprintf(f, "!%08x|0|%u|%u|0|1|direct|Saved %u|text\n", 0x9200 + i, 0x9200 + i, 1700000000u + i, i);
    fclose(f);
    cf_set("threads.idx", 20, 0);
    boot();
    use_it();
}

static void test_full(void)
{
    full_card();
    cf_clear();
    lz_svc_storage_retry();
    check(!lz_store_held() && saved_here() == LZ_MAX_THREADS, "a full chat list: all saved chats are back at once");
    lz_svc_flush();
    boot();
    check(!lz_store_held() && saved_here() == LZ_MAX_THREADS, "a full chat list: and after a restart");

    full_card();
    lz_thread_rt *open = lz_svc_thread_for_node(lz_svc_node_by_num(0xA001));
    S.view = LZ_V_MESSAGES; S.nav_depth = 0;
    lz_open_convo(open);
    cf_clear();
    lz_svc_storage_retry();
    check(open->node_num == 0xA001 && lz_store_held() == LZ_FILE_THREADS, "a full chat list: the open chat is not taken away");
    S.view = LZ_V_HOME; S.nav_depth = 0;
    lz_svc_storage_retry();
    lz_svc_storage_retry();
    check(!lz_store_held() && saved_here() == LZ_MAX_THREADS, "a full chat list: it is merged once the chat is closed");
}

/* ---- a full list, and somebody else writes ---- */

static lz_thread_rt *listed(uint32_t num)
{
    for(int i = 0; i < lz_svc_thread_count_all(); i++) if(lz_svc_thread_at(i)->node_num == num) return lz_svc_thread_at(i);
    return NULL;
}
static void writes(uint32_t from, const char *text) { lz_core_on_text(from, lz_svc_identity()->num, text, 0, -5.0f); }
static void reads(uint32_t num)
{
    lz_node_rt *n = lz_svc_node_by_num(num);
    if(n) lz_svc_open_thread(lz_svc_thread_for_node(n));
}

static const char *first(uint32_t num) { static char t[12]; snprintf(t, sizeof t, "from %x", (unsigned)num); return t; }

static void test_room(void)
{
    extern void sim_backend_mute(bool on);
    const lz_msg_rt *tail;
    put_all_back();
    boot();
    sim_backend_mute(true);
    uint32_t u = 0x9400;
    while(lz_svc_thread_count_all() < LZ_MAX_THREADS) u++, writes(u, first(u)), reads(u);
    lz_svc_send_text(listed(u - 1), "on its way");
    lz_svc_toggle_mute(listed(u - 2));
    listed(u - 3)->unread = 1;
    uint32_t now = lz_svc_epoch();
    for(int i = 0; i < LZ_MAX_THREADS; i++) {                  /* the later, the longer quiet. Channels most of all */
        lz_thread_rt *t = lz_svc_thread_at(i);
        t->last_ts = now + (t->is_channel ? 0 : 0x10000 - t->node_num);
    }
    lz_svc_flush();

    writes(0x9500, "hello");
    const lz_thread_rt *t = listed(0x9500);
    check(t && t->unread == 1 && !strcmp(t->last_text, "hello") && lz_svc_thread_count_all() == LZ_MAX_THREADS,
          "full list: somebody new is heard");
    check(listed(u) && listed(u - 1) && listed(u - 2) && listed(u - 3) && !listed(u - 4) && listed(u - 5) && listed(LZ_BROADCAST),
          "full list: the oldest quiet chat goes. Not one that is open, silenced, unread or being sent to, and no channel");
    boot();
    check(listed(0x9500) && listed(0x9500)->unread == 1 && !listed(u - 4), "full list: and so it is after a power cut");
    writes(u - 4, "two");
    check(listed(u - 4) && listed(u - 4)->unread == 1 && !listed(u), "full list: the old chat is back when its next message arrives");
    reads(u - 4);
    int c = lz_svc_tail(&tail);
    check(c == 2 && !strcmp(tail[0].text, first(u - 4)) && !strcmp(tail[1].text, "two"), "full list: with its history");
    reads(u);
    c = lz_svc_tail(&tail);
    check(c == 1 && !strcmp(tail[0].text, first(u)) && listed(u) && !strcmp(listed(u)->last_text, first(u)),
          "full list: or when it is opened from the contacts");
    lz_svc_flush();
    boot();
    check(listed(u) && !listed(u)->unread, "full list: which does not make old messages new");
    for(int i = 0; i < LZ_MAX_THREADS; i++) lz_svc_thread_at(i)->unread = 1;
    writes(0x9501, "hello");
    check(listed(0x9501) && lz_svc_thread_count_all() == LZ_MAX_THREADS && listed(LZ_BROADCAST) && listed(u - 1),
          "full list: with something unread in every chat one of a stranger goes, none we wrote in");
    for(int i = 0; i < LZ_MAX_THREADS; i++) {
        lz_svc_thread_at(i)->unread = 1;
        lz_svc_thread_at(i)->stranger = false;
    }
    writes(0x9502, "hello");
    check(!listed(0x9502) && lz_svc_thread_count_all() == LZ_MAX_THREADS, "full list: if we know them all nobody goes");

    put_all_back();
    boot();
    reads(0x9010);
    check(listed(0x9010), "a chat just opened from the contacts is in the list");
    sim_backend_mute(false);
}

/* ---- the rename at the end of a save fails ---- */

static void test_rename(void)
{
    put_all_back();
    boot();
    uint32_t me = lz_svc_identity()->num;
    lz_core_on_text(0x9001, me, "first", 0, -5.0f);
    lz_settings_save();
    lz_store_save_file("home.cfg", "first", 5);
    static const int F[] = { THR, NOD, HOM, SET };
    static const char *const T[] = { "threads.idx.tmp", "nodes.db.tmp", "home.cfg.tmp", "settings.cfg.tmp" };
    cf_rename_fails = 100;
    lz_svc_flush();
    lz_store_save_file("home.cfg", "second", 6);
    S.settings.tx = 1; lz_settings_save();
    blob_t only[4];
    bool ok = true;
    for(int i = 0; i < 4; i++) { only[i] = slurp(T[i]); ok = ok && only[i].n > 0 && slurp(NAME[F[i]]).n < 0; }
    check(ok, "failed renames: the .tmp files are the only copies");
    lz_core_on_text(0x9002, me, "second", 0, -5.0f);
    lz_core_on_nodeinfo(0xA003, "!0000a003", "Later", "LAT", 0, "TBEAM", -5.0f);
    lz_svc_node_by_num(0x9004)->contact = false;
    lz_svc_add_contact(lz_svc_node_by_num(0x9004));
    lz_svc_flush();
    lz_store_save_file("home.cfg", "third", 5);
    S.settings.tx = 3; lz_settings_save();
    for(int i = 0; i < 4; i++) {
        char t[100];
        snprintf(t, sizeof t, "failed renames: the next save leaves the only copy alone: %s", T[i]);
        check(is(T[i], &only[i]), t);
        free(only[i].b);
    }
    cf_clear();
    lz_core_on_text(0x9002, me, "third", 0, -5.0f);
    lz_svc_add_contact(lz_svc_node_by_num(0x9006));
    lz_svc_flush();
    lz_settings_save();
    boot();
    check(people_now() == 20 && lz_svc_node_by_num(0x9006)->contact && ts_of(0x9002) && S.settings.tx == 3 && !any_bad(),
          "failed renames: once they work everything is saved");
}

/* ---- a file that never works again ---- */

static void keys(lz_key_t a, lz_key_t b) { lz_ui_key(a, 0); if(b != a) lz_ui_key(b, 0); }

static void test_give_up(void)
{
    put_all_back();
    cf_set("nodes.db", 0, 0);
    boot();
    int before = cf_restarts;
    lz_storage_first_ms = 20;
    for(int i = 0; i < 150; i++) { lz_svc_loop(); SDL_Delay(10); }
    lz_storage_first_ms = 10000;
    check(cf_restarts == before && lz_store_held() == LZ_FILE_NODES, "one bad file: the card is not restarted over and over");
    S.settings.tx = 1; lz_settings_save();
    lz_user_settings_t s;
    check(lz_store_load_settings(&s) && s.tx == 1, "one bad file: the others are saved as usual");

    /* the user's way: Settings, last row; never set aside by just pressing on */
    lz_core_on_nodeinfo(0xA001, "!0000a001", "Newcomer", "NEW", 0, "TBEAM", -5.0f);
    S.view = LZ_V_SETTINGS; S.nav_depth = 0; S.focus = LZ_SET_CARD; lz_rebuild();
    lz_ui_key(LZ_K_ENTER, 0);
    check(S.view == LZ_V_STORAGE && S.focus == 0, "set aside: found at the end of Settings");
    for(int i = 0; i < 4; i++) lz_ui_key(LZ_K_ENTER, 0);
    check(is("nodes.db", &g_was[NOD]) && lz_store_held(), "set aside: pressing Enter again and again only tries again");
    keys(LZ_K_DOWN, LZ_K_ENTER);
    check(S.focus == 0, "set aside: the question starts at Keep waiting");
    lz_ui_key(LZ_K_ENTER, 0);
    check(is("nodes.db", &g_was[NOD]) && lz_store_held(), "set aside: Keep waiting changes nothing");
    keys(LZ_K_DOWN, LZ_K_ENTER);
    keys(LZ_K_DOWN, LZ_K_ENTER);
    lz_svc_flush();
    cf_clear();
    check(is("nodes.db.bad", &g_was[NOD]) && !lz_store_held() && !lz_svc_storage_note(), "set aside: the file is kept as .bad and the note goes");
    boot();
    check(lz_svc_node_by_num(0xA001) && people_now() == 0 && ts_of(0x9002), "set aside: that file starts afresh, the others stay");

    /* a second time: the first .bad stays */
    blob_t second = slurp("nodes.db");
    cf_set("nodes.db", 0, 0);
    boot();
    lz_storage_give_up(LZ_FILE_NODES);
    cf_clear();
    check(is("nodes.db.bad", &g_was[NOD]) && is("nodes.db.bad1", &second), "set aside twice: both are kept");
    free(second.b);

    /* name, keys, settings, chats and layout; and an unreadable .tmp */
    put_all_back();
    cf_set(NULL, 0, 0);
    boot();
    uint8_t k[32];
    lz_store_load_mc_key(k); lz_store_load_mt_key(k);
    unsigned all = lz_store_held();
    bool ok = lz_storage_give_up(all) && all == 127;
    cf_clear();
    for(int i = 0; i < N_FILES; i++) {
        char n[40];
        snprintf(n, sizeof n, "%s.bad", NAME[i]);
        ok = ok && is(n, &g_was[i]);
    }
    check(ok && !lz_store_held(), "all set aside: every file is kept as .bad");
    lz_store_save_mc_key(g_other);
    check(lz_svc_needs_onboarding() && S.view == LZ_V_ONBOARD && lz_store_load_mc_key(k) && !memcmp(k, g_other, 32),
          "all set aside: the name is asked again and a new key is saved");
    S.view = LZ_V_HOME;

    put_all_back();
    cf_set("nodes.db", 0, 0);
    boot();
    cf_rename_fails = 1;
    check(!lz_storage_give_up(LZ_FILE_NODES) && lz_store_held() == LZ_FILE_NODES && is("nodes.db", &g_was[NOD]),
          "set aside: if the card refuses, nothing changes");
    cf_clear();
}

/* ---- no card at the start ---- */

static void test_no_card(void)
{
    uint8_t k[32];
    cf_flash_on = true;
    cf_flash = 0;
    put_all_back();
    boot();
    lz_store_load_mc_key(k); lz_store_load_mt_key(k);
    unsigned kept = LZ_FILE_IDENTITY | LZ_FILE_MC_KEY | LZ_FILE_MT_KEY;
    check(cf_flash == kept, "no card: flash knows that name and keys are on one");
    lz_svc_init(NULL, false);
    lz_ui_ready();
    bool none = !lz_store_load_mc_key(k) && !lz_store_load_mt_key(k);
    check(none && lz_store_held() == kept, "no card: no new keys are made");
    check(!lz_svc_needs_onboarding() && S.view != LZ_V_ONBOARD && lz_svc_storage_note() && strstr(lz_svc_storage_note(), "missing"),
          "no card: not a first start, and the user is told");
    int before = cf_restarts;
    lz_svc_storage_retry();
    check(lz_store_held() == kept && cf_restarts == before, "no card: it needs a restart, so nothing else is tried");
    S.view = LZ_V_SETTINGS; S.nav_depth = 0; S.focus = LZ_SET_CARD; lz_rebuild();
    lz_ui_key(LZ_K_ENTER, 0);
    keys(LZ_K_DOWN, LZ_K_ENTER);
    keys(LZ_K_DOWN, LZ_K_ENTER);
    check(!lz_store_held() && lz_svc_needs_onboarding() && S.view == LZ_V_ONBOARD, "no card: the user can go on without it");
    boot();
    check(!lz_svc_needs_onboarding() && cf_flash == LZ_FILE_IDENTITY && !strcmp(lz_svc_identity()->long_name, "Old Owner"),
          "no card: with the card back everything is as before");
    sim_reset_dir(DIR);
    system("mkdir -p " DIR);
    boot();
    check(lz_svc_needs_onboarding() && !lz_store_held(), "a new, empty card is a first start");
    cf_flash_on = false;
    S.view = LZ_V_HOME;
}

/* ---- the card has to be started again, but an app or an install is at it ---- */

extern uint32_t lz_storage_wait_ms;

static bool says(const lv_obj_t *o, const char *text)
{
    if(lv_obj_has_class(o, &lv_label_class) && strstr(lv_label_get_text(o), text)) return true;
    for(uint32_t i = 0; i < lv_obj_get_child_cnt(o); i++) if(says(lv_obj_get_child(o, (int32_t)i), text)) return true;
    return false;
}

static void loops(unsigned ms)
{
    for(uint32_t t = SDL_GetTicks(); SDL_GetTicks() - t < ms; ) {
        lz_svc_loop();
        lz_svc_ui_poll(false);
        lv_timer_handler();
        SDL_Delay(1);
    }
}

/* From now on the card does not answer, until it is started again. The files of an app
 * still work: only a restart that takes them away would harm it. */
static void sick(void)
{
    lz_store_hold(LZ_FILE_NODES, false, "nodes.db");
    lz_svc_loop();                         /* a new trouble, not the old one */
    cf_restarts = 0;
    lz_store_hold(LZ_FILE_NODES, true, "nodes.db");
    cf_set(DIR, -1, 0);
    cf_heal_after = 1;
}

static void try_again(void)
{
    S.view = LZ_V_SETTINGS; S.nav_depth = 0; S.focus = LZ_SET_CARD; lz_rebuild();
    lz_ui_key(LZ_K_ENTER, 0);
    lz_ui_key(LZ_K_ENTER, 0);
}

static void test_busy(void)
{
    static char big[40000];
    static lz_local_app_t apps[LZ_MAX_LOCAL_APPS];
    put_all_back();
    cf_clear();
    system("mkdir -p " DIR "/apps/play");
    memset(big, 'b', sizeof big);
    put("apps/play/big.txt", big, sizeof big);
    static const char MANIFEST[] = "{\"id\":\"play.test\",\"name\":\"Play\",\"version\":\"1.0.0\",\"author\":\"A\",\"entry\":\"main.lua\","
        "\"api_version\":\"0.2\",\"permissions\":[\"display\",\"input\",\"storage\"]}";
    static const char PLAY[] = "function on_frame() local n = storage.get('n', 0) assert(#app.read('big.txt') == 40000)"
        " if n % 9 == 0 then storage.set('n', n + 1) end m = (m or 0) + 1 gfx.text(9, 9, m, 0xFFFFFF, 14) end";
    put("apps/play/manifest.json", MANIFEST, sizeof MANIFEST - 1);
    put("apps/play/main.lua", PLAY, sizeof PLAY - 1);
    boot();
    int n = lz_svc_scan_apps(apps, LZ_MAX_LOCAL_APPS), at = -1;
    for(int i = 0; i < n; i++) if(!strcmp(apps[i].id, "play.test")) at = i;
    if(at >= 0) lz_open_local_app(&apps[at]);
    loops(300);
    check(at >= 0 && lz_rt_state() == LZ_RT_RUNNING, "busy: an app runs and reads its files all the time");

    lz_storage_first_ms = 1;
    lz_storage_wait_ms = 400;
    sick();
    loops(200);
    check(!cf_restarts && lz_store_held(), "busy: the card is not started again at once");
    loops(500);
    check(cf_restarts && !lz_store_held() && people_now() == 20, "busy: but after a while, between two of its files");
    check(lz_rt_state() == LZ_RT_RUNNING && !cf_broken, "busy: and the app does not notice");
    lz_svc_card_drill();
    cf_restarts = 0;
    loops(200);
    n = cf_restarts;
    loops(500);
    check(!n && cf_restarts == 1 && lz_rt_state() == LZ_RT_RUNNING && !cf_broken, "drill: the same on request");
    S.view = LZ_V_HOME; S.nav_depth = 0; lz_rebuild();
    loops(100);
    cf_restarts = 0;
    cf_state = LZ_CARD_GONE;
    cf_heal_after = 2;
    lz_svc_card_drill();
    loops(200);
    check(cf_restarts == 2 && lz_store_card_works(), "drill: repeated until the card answers, then no more");

    /* the card works, but one file does not: only the user asks for a restart */
    lz_storage_first_ms = 10000;
    lz_storage_wait_ms = 60000;
    for(int heals = 0; heals < 2; heals++) {
        sick();
        cf_set("nodes.db", -1, 0);
        cf_heal_after = heals;
        lz_as_app_opened();                /* it is still closing */
        try_again();
        check(!cf_restarts && lz_svc_storage_asked() && says(lz_ui_root(), "The card is in use"), "Try again: waits for an app that is closing, and says so");
        loops(300);
        check(!cf_restarts, "Try again: for as long as it takes");
        lz_as_app_closed();
        loops(600);
        check(cf_restarts == 1 && !lz_svc_storage_asked() && !says(lz_ui_root(), "The card is in use") &&
              says(lz_ui_root(), heals ? "All files on the card can be read" : "It still cannot be read"), heals ?
              "Try again: then it is done, and the screen says that all is well" : "Try again: then it is done, and the screen says that it did not help");
    }
    sick();
    lz_as_sim_state(LZ_AS_LIST, NULL, 0, LZ_AS_OK);
    try_again();
    check(!cf_restarts && lz_as_cancelling() && says(lz_ui_root(), "The card is in use"), "Try again: ends a refresh of the store's list");
    lz_as_sim_state(LZ_AS_IDLE, NULL, 0, LZ_AS_OK);
    loops(600);
    check(cf_restarts == 1 && !lz_store_held(), "Try again: and is done after it");

    sick();
    lz_as_sim_state(LZ_AS_DOWNLOAD, "some.app", 40, LZ_AS_OK);
    try_again();
    check(!cf_restarts && !lz_as_cancelling() && says(lz_ui_root(), "An app is being installed"), "Try again: says that an app is being installed");
    lz_as_sim_state(LZ_AS_IDLE, NULL, 0, LZ_AS_OK);
    lz_ui_key(LZ_K_ENTER, 0);
    check(cf_restarts == 1 && !lz_store_held(), "Try again: works once that is done");

    /* an install that takes too long is stopped, and the restart waits for its end */
    lz_storage_first_ms = 1;
    lz_storage_wait_ms = 200;
    sick();
    lz_as_sim_state(LZ_AS_DOWNLOAD, "some.app", 40, LZ_AS_OK);
    lz_card_use();
    loops(100);
    check(!cf_restarts && !lz_as_cancelling(), "an install goes first");
    loops(400);
    check(!cf_restarts && lz_as_cancelling(), "but not for ever, and its files are closed before");
    lz_card_done();
    loops(50);
    check(cf_restarts == 1 && !lz_store_held() && !lz_card_in_use(), "then the card is started again");
    lz_as_sim_state(LZ_AS_IDLE, NULL, 0, LZ_AS_OK);
    lz_storage_first_ms = 10000;
    lz_storage_wait_ms = 60000;
    cf_clear();
    S.view = LZ_V_HOME; S.nav_depth = 0; lz_rebuild();
}

/* ---- the screens follow by themselves ---- */

static void test_screens(void)
{
    put_all_back();
    cf_set("home.cfg", -1, 0);
    boot();
    lz_storage_first_ms = 1;
    loops(100);
    unsigned n = lz_rebuild_count();
    cf_clear();
    loops(400);
    check(!lz_store_held() && lz_rebuild_count() > n, "Home is built anew when its layout can be read again");

    lz_storage_first_ms = 10000;
    put_all_back();
    cf_set("nodes.db", -1, 0);
    boot();
    S.view = LZ_V_SETTINGS; S.nav_depth = 0; S.focus = 0; lz_rebuild();
    bool row = says(lz_ui_root(), "SD card trouble");
    lz_go(LZ_V_STORAGE);
    loops(400);
    n = lz_rebuild_count();
    writes(0x9001, "news");
    loops(400);
    check(S.view == LZ_V_STORAGE && lz_rebuild_count() == n, "the page about files that cannot be read is not built anew for a message");
    cf_state = LZ_CARD_OTHER;
    loops(50);
    check(says(lz_ui_root(), "This is a different SD card"), "... but when another card is in");
    cf_state = LZ_CARD_GONE;
    loops(50);
    lz_as_app_opened();
    lz_ui_key(LZ_K_ENTER, 0);
    bool wait = says(lz_ui_root(), "The card is in use");
    lz_as_app_closed();
    loops(100);
    check(wait && says(lz_ui_root(), "It still cannot be read") && says(lz_ui_root(), "does not answer"), "... and when the card did not answer after all");
    lz_back();
    cf_clear();
    lz_storage_first_ms = 1;
    lz_store_hold(LZ_FILE_NODES, false, "nodes.db");
    loops(20);
    lz_store_hold(LZ_FILE_NODES, true, "nodes.db");
    loops(400);
    check(row && S.view == LZ_V_SETTINGS && !lz_store_held() && !says(lz_ui_root(), "SD card trouble"), "Settings: the row about them goes when all is well");

    S.view = LZ_V_LOCK; S.nav_depth = 0; lz_rebuild();
    cf_state = LZ_CARD_OTHER;
    loops(50);
    bool other = says(lz_ui_root(), "Different SD card");
    cf_state = LZ_CARD_OK;
    loops(50);
    check(other && !says(lz_ui_root(), "SD card"), "Lock: says that it is another card, until the right one is back");
    lz_storage_first_ms = 10000;
    cf_clear();
    S.view = LZ_V_HOME; lz_rebuild();
}

/* ---- messages while the card is out, dead or full ---- */

static lz_msg_rt g_ring[LZ_TAIL_MAX];
static const char *chat(uint32_t from)               /* "one|two|" */
{
    static char out[LZ_TAIL_MAX * 16];
    char addr[16];
    snprintf(addr, sizeof addr, "!%08x", (unsigned)from);
    int n = lz_store_load_tail(addr, g_ring, LZ_TAIL_MAX), at = 0;
    out[0] = 0;
    for(int i = 0; i < n; i++) at += snprintf(out + at, sizeof out - (size_t)at, "%.12s|", g_ring[i].text);
    return out;
}

static void saves(void)
{
    for(int i = 0; i < 3000 && lz_store_unsaved(); i++) { lz_svc_loop(); SDL_Delay(1); }
    lz_svc_loop();                                   /* the chat list follows them */
}

static void test_unsaved(void)
{
    lz_storage_first_ms = 1;
    bool shown = true, saved = true, listed = true;
    int k = 1;
    for(; k < 200; k++) {
        put_all_back();
        cf_clear();
        boot();
        writes(0x9001, "one");
        cf_plan(CF_PULL, k);
        writes(0x9001, "two");
        writes(0x9001, "three");
        writes(0x9007, "new here");
        if(!cf_plan_hit()) break;
        bool waits = lz_store_unsaved() > 0;         /* not when it was pulled after them */
        if(waits) shown = shown && (strstr(chat(0x9001), "three|") || strstr(chat(0x9007), "new here|"));
        cf_insert();
        saves();
        lz_store_init(DIR);                          /* switched off: what was in memory is gone */
        saved = saved && !strcmp(chat(0x9001), "one|two|three|") && !strcmp(chat(0x9007), "new here|");
        static lz_thread_rt th[LZ_MAX_THREADS];
        int n = lz_store_load_threads(th, LZ_MAX_THREADS), found = 0;
        for(int i = 0; i < n; i++) found += th[i].node_num == 0x9007;
        if(waits) listed = listed && found == 1;
    }
    check(k > 10 && k < 200 && shown, "card pulled: the chat shows the new messages all the same");
    check(saved, "card pulled, at any moment: each message is saved once and in order when it is back");
    check(listed, "card pulled: and a new chat is in the list");

    put_all_back();
    cf_clear();
    boot();
    writes(0x9001, "one");
    cf_full = true;
    writes(0x9001, "two");
    writes(0x9002, "three");
    lz_msg_rt m = { .self = true, .ts = lz_svc_epoch(), .status = LZ_MSG_SENDING, .pkt_id = 0x77 }, got;
    snprintf(m.text, sizeof m.text, "mine");
    lz_store_append("!00009001", &m);
    for(int i = 0; i < 50; i++) { lz_svc_loop(); SDL_Delay(1); }
    check(lz_store_unsaved() == 3 && !cf_restarts && !strcmp(chat(0x9001), "one|two|mine|") && lz_svc_storage_note() &&
          strstr(lz_svc_storage_note(), "new messages"), "card full: they wait, the user is told, and the card is not started again");
    check(lz_store_update_delivery("!00009001", 0x77, 0x78, LZ_MSG_DELIVERED, 1, 0) &&
          lz_store_find_delivery("!00009001", 0x78, &got) && !strcmp(got.text, "mine"), "card full: and are found when the answer comes");
    cf_full = false;
    int before = lz_store_unsaved();
    bool one = true;
    for(int i = 0; i < 3000 && lz_store_unsaved(); i++) {
        lz_svc_loop();
        one = one && before - lz_store_unsaved() <= 1;
        before = lz_store_unsaved();
        SDL_Delay(1);
    }
    check(one && !lz_svc_storage_note(), "card full: with room again they are saved, one per pass of the main loop");
    lz_store_init(DIR);
    check(!strcmp(chat(0x9002), "three|") && !strcmp(chat(0x9001), "one|two|mine|") && g_ring[2].status == LZ_MSG_DELIVERED &&
          g_ring[2].pkt_id == 0x78 && g_ring[2].retries == 1, "card full: in order, and with the state they have by then");

    /* one log that cannot be written does not hold up the others */
    put_all_back();
    boot();
    system("mkdir " DIR "/m_00009003.log");
    writes(0x9003, "stuck");
    writes(0x9004, "free");
    check(lz_store_unsaved() == 1, "one bad log: other chats are saved at once");
    cf_full = true;
    writes(0x9004, "later");
    cf_full = false;
    for(int i = 0; i < 50; i++) { lz_svc_loop(); SDL_Delay(1); }
    check(lz_store_unsaved() == 1 && !strcmp(chat(0x9004), "free|later|"), "one bad log: also when they had to wait");
    system("rmdir " DIR "/m_00009003.log");
    saves();
    lz_store_init(DIR);
    check(!strcmp(chat(0x9003), "stuck|"), "one bad log: and that one once it can be written");

    /* too many: the oldest of the busiest chat go */
    put_all_back();
    boot();
    cf_full = true;
    writes(0x9005, "private");
    for(int i = 0; i < 300; i++) {
        char t[16];
        snprintf(t, sizeof t, "no %d", i);
        lz_core_on_text(0x9006, LZ_BROADCAST, t, 0, -5.0f);
    }
    k = lz_store_unsaved();
    cf_full = false;
    saves();
    lz_store_init(DIR);
    int n = lz_store_load_tail("longfast", g_ring, LZ_TAIL_MAX);
    check(k == 200 && n == LZ_TAIL_MAX && strstr(g_ring[0].text, "no 268") && strstr(g_ring[n - 1].text, "no 299") &&
          !strcmp(chat(0x9005), "private|"), "too many for the memory: the oldest of a busy channel go, not a private one");
    lz_storage_first_ms = 10000;
    cf_clear();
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

    test_settings();
    test_keys();
    test_late_clock(false);
    test_late_clock(true);
    test_old_files();
    test_full();
    test_room();
    test_rename();
    test_give_up();
    test_busy();
    test_screens();
    test_unsaved();
    test_no_card();

    /* nothing there: the normal first start */
    sim_reset_dir(DIR);
    system("mkdir -p " DIR);
    boot();
    check(lz_svc_needs_onboarding() && !lz_store_held() && !lz_svc_storage_note(), "an empty card is a first start");
    lz_svc_set_identity("First", "1ST");
    lz_settings_save();
    lz_svc_flush();
    check(slurp("identity.txt").n > 0 && slurp("nodes.db").n > 0 && slurp("settings.cfg").n > 0, "and everything is saved on it");

    if(cf_broken) printf("     %s\n", cf_broken_why);
    check(!cf_broken && !cf_open_files(), "the card was never started again with a file open");

    cf_clear();
    lz_store_init(NULL);
    sim_reset_dir(DIR);
    S.view = view;
    printf("CARD SELFTEST: %s\n", g_fails ? "FAILED" : "all passed");
    return g_fails;
}
