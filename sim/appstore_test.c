/**
 * App Store tests that need no server (part of `program --selftest`).
 * The rest (downloads, damaged files, power cuts) is driven from
 * tests/test_appstore.py through `program --store`.
 */
#include "services/mesh.h"
#include "services/appstore.h"
#include "services/appstore_list.h"
#include "services/appstore_store.h"
#include "services/lz_http.h"
#include "services/lzpkg.h"
#include "services/wifi.h"
#include <SDL.h>
#include "services/ed25519.h"
#include "card_fault.h"
#include "sim_fs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#define mkdir(p, m) _mkdir(p)
#define rmdir       _rmdir
#else
#include <signal.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

#define DIR_ "lzdata_store"
static int g_fails;
static void check(bool ok, const char *what)
{
    printf("%s: app store: %s\n", ok ? "ok  " : "FAIL", what);
    if(!ok) g_fails++;
}

static void put(const char *path, const char *text)
{
    char full[256];
    snprintf(full, sizeof full, DIR_ "/apps/%s", path);
    for(char *p = full + 1; (p = strchr(p, '/')) != NULL; p++) { *p = 0; mkdir(full, 0755); *p = '/'; }
    FILE *f = fopen(full, "wb");
    if(f) { fputs(text, f); fclose(f); }
}

static bool has(const char *path, const char *text)
{
    char full[256], buf[256] = "";
    snprintf(full, sizeof full, DIR_ "/apps/%s", path);
    FILE *f = fopen(full, "rb");
    if(!f) return text == NULL;
    fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    return text && strcmp(buf, text) == 0;
}

static void app(const char *folder, const char *version)
{
    char path[128], text[200];
    snprintf(path, sizeof path, "%s/manifest.json", folder);
    snprintf(text, sizeof text, "{\"id\":\"a.b\",\"name\":\"A\",\"entry\":\"m\",\"version\":\"%s\","
             "\"permissions\":[\"display\",\"storage\"]}", version);
    put(path, text);
    snprintf(path, sizeof path, "%s/m", folder);
    put(path, version);
}

static void fresh(void) { sim_reset_dir(DIR_); lz_store_init(DIR_); }

/* version of the only app the scanner finds, "" = none */
static const char *scan(void)
{
    static lz_local_app_t a[LZ_MAX_LOCAL_APPS];
    lz_store_apps_changed();
    return lz_store_scan_apps(a, LZ_MAX_LOCAL_APPS) == 1 ? a[0].version : "";
}

static void update_tests(void)
{
    char err[48];
    fresh();
    app("a.b", "1"); put("a.b/data/save", "mine");
    app(".install-a.b", "2");
    check(lz_store_promote_app_install("a.b", NULL, err, sizeof err) && !strcmp(scan(), "2") &&
          has("a.b/data/save", "mine") && has(".previous-a.b/m", NULL), "an update keeps the app's data");

    /* power cuts between the renames of an update */
    fresh();
    app(".previous-a.b", "1"); put(".previous-a.b/data/save", "mine"); app(".install-a.b", "2");
    check(!strcmp(scan(), "1") && has("a.b/data/save", "mine"), "cut after the backup: the old version is back");
    fresh();
    app("a.b", "2"); app(".previous-a.b", "1"); put(".previous-a.b/data/save", "mine");
    check(!strcmp(scan(), "2") && has("a.b/data/save", "mine") && has(".previous-a.b/m", NULL),
          "cut before the data moved: it moves now");
    fresh();
    app("a.b", "2"); put("a.b/data/save", "mine"); put(".previous-a.b/half", "x");
    check(!strcmp(scan(), "2") && has("a.b/data/save", "mine") && has(".previous-a.b/half", NULL),
          "cut while the backup was deleted: the rest goes");

#ifndef _WIN32
    /* FAT: a cut inside a rename leaves two names for one folder */
    fresh();
    app("a.b", "1"); put("a.b/data/save", "mine");
    symlink("a.b", DIR_ "/apps/.previous-a.b");
    check(!strcmp(scan(), "1") && has("a.b/data/save", "mine"), "a doubled app folder is not deleted");
    fresh();
    app("a.b", "2"); put("a.b/data/save", "mine"); app(".previous-a.b", "1");
    symlink("../a.b/data", DIR_ "/apps/.previous-a.b/data");
    check(!strcmp(scan(), "2") && has("a.b/data/save", "mine"), "a doubled data folder is not deleted");
    fresh();
    app("a.b", "1"); put("a.b/data/save", "mine");
    symlink("a.b", DIR_ "/apps/.install-a.b");
    check(lz_store_discard_app_install("a.b", err, sizeof err) && !strcmp(scan(), "1") &&
          has("a.b/data/save", "mine"), "a staging name on an installed app does not empty it");

#endif

    /* copied by hand into a folder with another name */
    fresh();
    app("byhand", "1"); put("byhand/data/save", "mine"); app(".install-a.b", "2");
    check(lz_store_promote_app_install("a.b", NULL, err, sizeof err) && !strcmp(scan(), "2") &&
          has("a.b/data/save", "mine") && has("byhand/m", NULL) && has(".old0-a.b/m", "1"),
          "an app copied by hand is updated in place, and what was copied is kept");
    put("A copy/m", "1"); put("A copy/manifest.json", "{\"id\":\"a.b\",\"name\":\"A\",\"entry\":\"m\",\"version\":\"1\"}");
    put("zz copy/m", "1"); put("zz copy/manifest.json", "{\"id\":\"a.b\",\"name\":\"A\",\"entry\":\"m\",\"version\":\"1\"}");
    check(!strcmp(scan(), "2"), "another copy on the card does not hide it");
    sim_reset_dir(DIR_); rmdir(DIR_);
}

/* ---- the card fails, is pulled out or is started again, at every single step ----
 * Whatever happens in the middle: what the user saved is still there, the app is the old
 * or the new version, and the same thing works afterwards. */

#ifndef _WIN32
extern bool lz_store_uninstall_local_app(const lz_local_app_t *app, bool keep_data, char *err, int err_cap);
extern bool lz_store_prepare_app_data(const lz_local_app_t *app, char *path_out, int path_cap, char *err, int err_cap);
extern bool lz_store_clear_app_data(const lz_local_app_t *app, char *err, int err_cap);
extern bool lz_store_start_local_app(const lz_local_app_t *app, lz_local_app_session_t *out);

#define E_ char *err, int cap
static const lz_app_origin_t FROM = { .source = LZ_APP_SOURCE_OFFICIAL, .key = { 1, 2, 3 } };
static lz_local_app_t g_app;                    /* as the screen has it */

static bool find_app(void)
{
    static lz_local_app_t a[LZ_MAX_LOCAL_APPS];
    lz_store_apps_changed();
    for(int i = 0, n = lz_store_scan_apps(a, LZ_MAX_LOCAL_APPS); i < n; i++)
        if(!strcmp(a[i].id, "a.b")) { g_app = a[i]; return true; }
    return false;
}

static void data(const char *folder)
{
    char p[96];
    snprintf(p, sizeof p, "%s/save", folder);
    put(p, "mine");
    snprintf(p, sizeof p, "%s/more/level", folder);
    put(p, "7");
}
static void b_old(void)     { app("a.b", "1"); data("a.b/data"); put(".from-a.b", "0 01020300000000000000000000000000\n"); }
static void b_update(void)  { b_old(); app(".install-a.b", "2"); }
static void b_first(void)   { app(".install-a.b", "2"); }
static void b_byhand(void)  { app("byhand", "1"); data("byhand/data"); app(".install-a.b", "2"); }
static void b_inplace(void) { app("a.b", "1"); data("a.b/data"); app(".install-a.b", "2"); }
static void b_nothing(void) { put("a.b/m", "1"); put("a.b/manifest.json", "{ not ready"); app(".install-a.b", "2"); }
static void b_other(void)   { app("a.b", "1"); put("a.b/manifest.json", "{\"id\":\"c.d\",\"name\":\"C\",\"entry\":\"m\"}");
                              put(".from-a.b", "0 01020300000000000000000000000000\n"); app(".install-a.b", "2"); }
static void b_cut1(void)    { app(".previous-a.b", "1"); data(".previous-a.b/data"); app(".install-a.b", "2"); }
static void b_cut2(void)    { app("a.b", "2"); app(".previous-a.b", "1"); data(".previous-a.b/data"); }
static void b_kept2(void)   { b_old(); put(".retained-a.b/data/save", "older"); put(".retained-a.b/name", "A"); }
static void b_kept(void)    { data(".retained-a.b/data"); put(".retained-a.b/name", "A"); put(".from-a.b", "0 01020300000000000000000000000000\n"); }
static void b_return(void)  { app("a.b", "1"); b_kept(); }

static bool r_promote(E_)   { return lz_store_promote_app_install("a.b", &FROM, err, cap); }
static bool r_scan(E_)      { (void)err; (void)cap; scan(); return true; }
static bool r_remove(E_)    { return lz_store_uninstall_local_app(&g_app, false, err, cap); }
static bool r_keep(E_)      { return lz_store_uninstall_local_app(&g_app, true, err, cap); }
static bool r_drop(E_)      { return lz_store_delete_kept_data("a.b", err, cap); }
static bool r_discard(E_)   { return lz_store_discard_app_install("a.b", err, cap); }
static bool r_clear(E_)     { return lz_store_clear_app_data(&g_app, err, cap); }
static bool r_open(E_)      { char p[128]; return lz_store_prepare_app_data(&g_app, p, sizeof p, err, cap); }
static bool r_start(E_)
{
    static lz_local_app_session_t s;
    bool ok = lz_store_start_local_app(&g_app, &s);
    snprintf(err, (size_t)cap, "%s", s.error);
    return ok;
}

static bool g_dup_ok;                           /* a second name of a folder may be parked */
static bool g_old_ok;                           /* what the user copied may be kept */
static int count_names(bool hidden)
{
    int n = 0;
    DIR *d = opendir(DIR_ "/apps");
    for(struct dirent *e; d && (e = readdir(d)) != NULL; ) {
        const char *s = e->d_name;
        if(!strcmp(s, ".") || !strcmp(s, "..") || (g_dup_ok && !strncmp(s, ".dup-", 5))) continue;
        if(hidden && (s[0] != '.' || !strncmp(s, ".from-", 6) || (g_old_ok && !strncmp(s, ".old", 4)))) continue;
        n++;
    }
    if(d) closedir(d);
    return n;
}
static bool ok_new(void)    { return !strcmp(scan(), "2") && !count_names(true); }
static bool ok_update(void) { return ok_new() && has("a.b/data/save", "mine") && has("a.b/data/more/level", "7"); }
static bool ok_hand(void)
{
    g_old_ok = true;
    bool ok = ok_new() && (has(".old0-a.b/m", "1") || has(".old1-a.b/m", "1"));
    g_old_ok = false;
    return ok;
}
static bool ok_hand_up(void) { return ok_hand() && has("a.b/data/save", "mine") && has("a.b/data/more/level", "7"); }
static bool ok_old(void)    { return !strcmp(scan(), "1") && has("a.b/data/save", "mine") && has("a.b/data/more/level", "7"); }
static bool ok_gone(void)   { return count_names(false) == 0; }
static bool ok_keep(void)   { return has("a.b/m", NULL) && has(".retained-a.b/data/save", "mine") && has(".from-a.b", "0 01020300000000000000000000000000\n"); }
static bool ok_clear(void)  { return !strcmp(scan(), "1") && has("a.b/data/save", NULL) && has("a.b/data/more/level", NULL) && !count_names(true); }
static bool ok_drop(void)   { return ok_gone(); }
static bool data_is_there(void)
{
    static const char *const AT[] = { "a.b", "byhand", ".retained-a.b" };
    for(int i = 0; i < 3; i++) {
        char a[64], b[64];
        snprintf(a, sizeof a, "%s/data/save", AT[i]);
        snprintf(b, sizeof b, "%s/data/more/level", AT[i]);
        if(has(a, "mine") && has(b, "7")) return true;
    }
    return false;
}

static bool copy_is_there(void)                 /* what the user copied, in its place or kept */
{
    return has("a.b/m", "1") || has("byhand/m", "1") || has(".old0-a.b/m", "1") || has(".old1-a.b/m", "1");
}

static const struct {
    const char *what, *versions;                /* what may be found after a fault; - = no app, 0 = another one */
    void (*build)(void);
    bool (*run)(E_);
    bool (*right)(void);
    bool data, alone, hand;                     /* the user's data must survive; the card must not be started again meanwhile;
                                                 * the user copied the old version by hand: it must survive as well */
} OPS[] = {
    { "an update",                         "12", b_update, r_promote, ok_update, true,  true },
    { "a first install",                   "-2", b_first,  r_promote, ok_new,    false, true },
    { "an update of an app copied by hand", "12", b_byhand, r_promote, ok_hand_up, true,  true, true },
    { "the same in its own folder",       "12", b_inplace, r_promote, ok_hand_up, true,  true, true },
    { "an install over a folder without a good manifest", "-2", b_nothing, r_promote, ok_hand, false, true, true },
    { "an install over a folder with another app", "02", b_other, r_promote, ok_hand, false, true, true },
    { "looking after a cut before the new version", "1", b_cut1, r_scan, ok_old,  true,  false },
    { "looking after a cut before the data", "2", b_cut2,  r_scan,    ok_update, true,  false },
    { "a removal",                         "1-", b_old,    r_remove,  ok_gone,   false, true },
    { "a removal that keeps the data",     "1-", b_old,    r_keep,    ok_keep,   true,  true },
    { "the same with older kept data",     "1-", b_kept2,  r_keep,    ok_keep,   true,  true },
    { "deleting kept data",                "-",  b_kept,   r_drop,    ok_drop,   false, true },
    { "cleaning up after a cancelled update", "1", b_update, r_discard, ok_old,  true,  false },
    { "opening an app",                    "1",  b_old,    r_start,   ok_old,    true,  true },
    { "opening an app whose data was kept", "1", b_return, r_start,   ok_old,    true,  true },
    { "preparing kept data",               "1",  b_return, r_open,    ok_old,    true,  false },
    { "clearing an app's data",            "1",  b_old,    r_clear,   ok_clear,  false, true },
};

static void start_again(void) { (void)lz_store_card_again(); }

static const struct { int plan; bool restart; const char *what; } FAULTS[] = {
    { CF_READ,  false, "one read fails" },
    { CF_READS, false, "nothing can be read any more" },
    { CF_WRITE, false, "one write fails" },
    { CF_LATE,  false, "one write is done, but reports an error" },
    { CF_PULL,  false, "the card is pulled out" },
    { CF_PULL,  true,  "the card is pulled out, and started again without it" },
    { CF_HALF,  false, "a rename stops half way" },
    { CF_CALL,  true,  "the card is wanted again" },
};

static void card_tests(void)
{
    extern bool lz_store_apps_known(bool appfs);
    for(size_t f = 0; f < sizeof FAULTS / sizeof *FAULTS; f++) for(size_t o = 0; o < sizeof OPS / sizeof *OPS; o++) {
        int plan = FAULTS[f].plan, n = 1, bad = 0;
        if(plan == CF_CALL && !OPS[o].alone) continue;
        g_dup_ok = plan == CF_HALF;
        for(bool hit = true; hit && n < 2000; n++) {
            char err[64] = "", err2[64] = "", v[8];
            bool lost, open = false, known = false;
            fresh();
            cf_clear();
            cf_broken = 0;
            OPS[o].build();
            if(OPS[o].run != r_scan) find_app();
            cf_hook = start_again;
            lz_store_apps_changed();
            cf_plan(plan, n);
            bool ok = OPS[o].run(err, sizeof err);
            hit = cf_plan_hit();
            open = cf_open_files() != 0;
            if(plan == CF_PULL && FAULTS[f].restart && hit) {
                lz_store_card_again();                          /* fails: now nothing is mounted at all */
                OPS[o].run(err2, sizeof err2);
                scan();
                known = lz_store_apps_known(false);
            }
            cf_clear();
            if(plan == CF_PULL && FAULTS[f].restart) lz_store_card_again();
            cf_broken = plan == CF_CALL ? cf_broken : 0;
            snprintf(v, sizeof v, "%s", scan());
            lost = (OPS[o].data && !data_is_there()) || (OPS[o].hand && !copy_is_there());
            const char *why = !strchr(OPS[o].versions, v[0] ? v[0] : '-') ? "the app is lost" : cf_broken ? cf_broken_why :
                              open ? "a file stays open" : known ? "a card that is out counts as one without apps" :
                              ok && !OPS[o].right() ? "it said ok, but is not done" : NULL;
            if(!OPS[o].right()) {                               /* and once more, now that the card works */
                bool again = true;
                if(OPS[o].run == r_promote) {
                    again = lz_store_discard_app_install("a.b", err2, sizeof err2);
                    app(".install-a.b", "2");
                }
                if(OPS[o].run != r_scan) find_app();
                if(!again || !OPS[o].run(err2, sizeof err2) || !OPS[o].right()) why = why ? why : "the second try fails";
            }
            if(lost) why = "THE DATA IS LOST";
            else if((OPS[o].data && !data_is_there()) || (OPS[o].hand && !copy_is_there())) why = "THE DATA IS LOST in the second try";
            if(why && bad++ < 2) printf("  step %d: %s (\"%s\", then \"%s\")\n", n, why, err, err2);
            if(getenv("LZ_STOP") && why) { cf_clear(); return; }
        }
        cf_clear();
        char t[200];
        snprintf(t, sizeof t, "%s, during %s: nothing is lost (%d steps)", FAULTS[f].what, OPS[o].what, n - 2);
        check(!bad, t);
    }
    g_dup_ok = false;
    cf_hook = NULL;
    cf_broken = 0;
    sim_reset_dir(DIR_); rmdir(DIR_);
}
#else
static void card_tests(void) {}
#endif

static int unhex(const char *s, uint8_t *out)
{
    int n = 0;
    for(unsigned v; sscanf(s, "%2x", &v) == 1; s += 2) out[n++] = (uint8_t)v;
    return n;
}

static void signature_tests(void)
{
    /* RFC 8032, 7.1: test 3 and test "SHA(abc)" */
    static const struct { const char *pub, *msg, *sig; } V[] = {
        { "fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025", "af82",
          "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac"
          "18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a" },
        { "ec172b93ad5e563bf4932c70e1245034c35467ef2efd4d64ebf819683467e2bf",
          "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
          "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f",
          "dc2a4459e7369633a52b1bf277839a00201009a3efbf3ecb69bea2186c26b589"
          "09351fc9ac90b3ecfdfbc7c66431e0303dca179c138ac17ad9bef1177331a704" },
    };
    bool good = true, bad = false;
    for(int i = 0; i < 2; i++) {
        uint8_t pub[32], msg[64], sig[64];
        unhex(V[i].pub, pub);
        unhex(V[i].sig, sig);
        int n = unhex(V[i].msg, msg);
        good = good && lz_ed25519_verify(sig, msg, (size_t)n, pub);
        for(int k = 0; k < 64; k++) {
            sig[k] ^= 4; bad = bad || lz_ed25519_verify(sig, msg, (size_t)n, pub); sig[k] ^= 4;
        }
        msg[0] ^= 1; bad = bad || lz_ed25519_verify(sig, msg, (size_t)n, pub);
    }
    check(good, "genuine signatures pass");
    check(!bad, "changed signatures and messages fail");
}

static bool resolves(const char *base, const char *ref, const char *want)
{
    char out[LZ_URL_MAX];
    bool ok = lz_url_resolve(base, ref, out, sizeof out);
    return want ? ok && strcmp(out, want) == 0 : !ok;
}

static void rules_tests(void)
{
    const char *b = "https://a.b/shop/catalog.lzcat?x=/y";
    check(resolves(b, "p/1.lzapp", "https://a.b/shop/p/1.lzapp") && resolves(b, "/p", "https://a.b/p") &&
          resolves("https://a.b", "p", "https://a.b/p") && resolves(b, "https://c/p", "https://c/p"),
          "package addresses");
    check(resolves(b, "http://a.b/p", NULL) && resolves(b, "//evil/p", NULL) && resolves(b, "file:///p", NULL) &&
          resolves(b, "p\r\nX: y", NULL) && resolves(b, "", NULL), "never from https to http, no smuggled headers");
    static const char *const GOOD[] = { "main.lua", "a/b/c/d.txt", "My File-1_2.txt", "database" };
    static const char *const BAD[] = { "", "/etc/x", "../x", "a/../x", "a//b", "a/", ".hidden", "a/.b", "x.", "x ",
        "C:x", "a\\b", "DATA~1", "data", "data/x", "Data/x", "a/b/c/d/e", "caf\xc3\xa9", "a\nb" };
    bool ok = true;
    for(unsigned i = 0; i < sizeof GOOD / sizeof *GOOD; i++) ok = ok && lzpkg_path_ok(GOOD[i]);
    for(unsigned i = 0; i < sizeof BAD / sizeof *BAD; i++) ok = ok && !lzpkg_path_ok(BAD[i]);
    check(ok, "file names inside a package");
    check(lz_as_version_cmp("1.10", "1.9.9") > 0 && lz_as_version_cmp("1.0", "1") == 0 &&
          lz_as_version_cmp("0.1.0", "0.2") < 0, "version order");
}

/* Lists that end inside a string, after enough of it to fill the buffer. Wrong bytes
 * past the buffers only show in a build with the address sanitizer. */
static void list_tests(void)
{
    char x[300];
    static const char *const KEYS[] = { "schema\":\"", "apps\":[{\"sha256\":\"", "apps\":[{\"color\":\"",
        "apps\":[{\"permissions\":[\"", "apps\":[{\"id\":\"", "apps\":[{\"glyph\":\"", "" };
    static const char *const ENDS[] = { "", "\\", "\\u12" };
    bool ok = true;
    for(unsigned i = 0; i < sizeof KEYS / sizeof *KEYS; i++)
        for(unsigned e = 0; e < 3; e++)
            for(int fill = 0; fill < 260; fill++) {
                int n = snprintf(x, sizeof x, "{\"%s", KEYS[i]);
                for(int k = 0; k < fill && n < 290; k++) x[n++] = 'a';
                n += snprintf(x + n, sizeof x - (size_t)n, "%s", ENDS[e]);
                char *exact = malloc((size_t)n);
                memcpy(exact, x, (size_t)n);
                lz_as_catalog_t *c = lz_as_list_parse(exact, n);
                ok = ok && !c;
                free(c);
                free(exact);
            }
    check(ok, "lists that end inside a string");
}

static void manifest_tests(void)
{
    static lz_local_app_t a[2];
    fresh();
    put("x/m", "x"); put("x/evil", "x");
    put("x/manifest.json",
        "{\"x\":{\"id\":\"other.id\",\"name\":\"Settings\",\"entry\":\"evil\",\"permissions\":[\"mesh_send\"]},"
        "\"n\":\"\\\"entry\\\":\\\"evil\\\"\",\"l\":[\"name\",{\"name\":\"L\"}],"
        "\"id\":\"a.b\",\"name\":\"Caf\xc3\xa9\",\"entry\":\"evil\",\"entry\":\"m\",\"permissions\":[\"display\"]}");
    lz_store_apps_changed();
    int n = lz_store_scan_apps(a, 2);
    check(n == 1 && !strcmp(a[0].id, "a.b") && !strcmp(a[0].name, "Caf\xc3\xa9") && !strcmp(a[0].entry, "m") &&
          a[0].permissions == LZ_APP_PERM_DISPLAY, "only the outer fields of a manifest count, and the last of two");
    static const char *const BAD[] = { "Chess", "a.", ".a", "a..b", "a b", "a/b", "caf\xc3\xa9", "", "a.tmp", "a.b.tmp" };
    bool ok = lz_store_safe_app_id("chess-2_x.mesh") && lz_store_safe_app_id("a.tmp.b") && lz_store_safe_app_id("tmp");
    for(unsigned i = 0; i < sizeof BAD / sizeof *BAD; i++) ok = ok && !lz_store_safe_app_id(BAD[i]);
    check(ok, "ids: lower case, and nothing FAT would change");
}

int appstore_selftest(void)
{
    g_fails = 0;
    list_tests();
    manifest_tests();
    rules_tests();
    signature_tests();
    update_tests();
    card_tests();
    lz_store_init(NULL);
    return g_fails;
}

/* ---- program --store <data folder> <command>... : no window, for tests/test_appstore.py ----
 *   list            fetch the list, print it
 *   get <id>        fetch the list, install the app, print how it ended
 *   offline         what the saved list says, without network
 *   apps            what the app scanner finds
 *   remove <id> [keep]
 *   kept            data that removed apps left behind
 *   drop <id>       delete it
 *   race            the user's own list is still loading when Official is chosen; then
 *                   "get" of the first app shown
 *   tests           the ones of --selftest that are in this file
 * Prints "error <n> <title>" and exits 1 when something went wrong.
 *
 * LZ_CARD=<read|reads|write|late|pull|hold>:<n>   something happens at the n-th access to
 *                   the card, see card_fault.h
 * LZ_CARD_SICK=1    a file is held and the card has to be started again for it. The main
 *                   loop runs, and at "hold" somebody presses "Try again" as well. In the
 *                   end the card is put back
 * LZ_CARD_WAIT=ms   how long the restart waits for the store
 * Exits 78 if the card was started again with a file open. */
extern uint32_t lz_tick_ms(void);
extern uint32_t lz_storage_first_ms, lz_storage_wait_ms;
static bool g_sick;

static void sick_loop(void)
{
    lz_svc_loop();
    if(!cf_holding()) return;
    for(int i = 0; i < 5; i++) lz_svc_loop();
    if(lz_as_installing(NULL)) lz_svc_storage_retry();
    lz_svc_loop();
    cf_release();
}

static void wait_job(void)
{
    int cancel_at = getenv("LZ_STORE_CANCEL") ? atoi(getenv("LZ_STORE_CANCEL")) : -1;
    while(lz_as_phase() != LZ_AS_IDLE) {
        if(cancel_at >= 0 && lz_as_installing(NULL) &&
           ((int)lz_as_phase() > LZ_AS_DOWNLOAD || lz_as_percent() >= cancel_at)) lz_as_cancel();
        if(g_sick) sick_loop();
        SDL_Delay(1);
        lz_as_poll();
    }
}

static int outcome(lz_as_err_t e)
{
    if(!e) { printf("ok\n"); return 0; }
    printf("error %d %s\n", e, lz_as_error_title(e));
    return 1;
}

static void card_begin(const char *dir)
{
    static const struct { const char *name; int plan; } WHAT[] = {
        { "read:", CF_READ }, { "reads:", CF_READS }, { "write:", CF_WRITE }, { "late:", CF_LATE }, { "pull:", CF_PULL }, { "hold:", CF_HOLD },
    };
    const char *what = getenv("LZ_CARD"), *s = strrchr(dir, '/');
    for(unsigned i = 0; what && i < sizeof WHAT / sizeof *WHAT; i++)
        if(strncmp(what, WHAT[i].name, strlen(WHAT[i].name)) == 0) cf_plan(WHAT[i].plan, atoi(strchr(what, ':') + 1));
    if(!(g_sick = getenv("LZ_CARD_SICK") != NULL)) return;
    lz_store_hold(LZ_FILE_NODES, true, "nodes.db");
    cf_set(s ? s : dir, -1, 0);
    cf_heal_after = 1;
    lz_storage_first_ms = 1;
    if(getenv("LZ_CARD_WAIT")) lz_storage_wait_ms = (uint32_t)atoi(getenv("LZ_CARD_WAIT"));
}

static int card_end(int rc)
{
    if(getenv("LZ_CARD")) fprintf(stderr, "card %s\n", cf_plan_hit() ? "hit" : "missed");
    if(g_sick) {
        cf_insert();
        for(int i = 0; i < 3000 && lz_store_held(); i++) { lz_svc_loop(); SDL_Delay(1); }
        fprintf(stderr, "held %x restarts %d\n", lz_store_held(), cf_restarts);
    }
    if(!cf_broken) return rc;
    fprintf(stderr, "broken: %s\n", cf_broken_why);
    return 78;
}

static int run_command(int argc, char **argv);

int appstore_cli(int argc, char **argv)
{
    if(argc < 2) { fprintf(stderr, "--store <folder> list|get <id>|offline|apps|remove <id> [keep]|kept|drop <id>|race|tests\n"); return 2; }
    if(strcmp(argv[1], "tests") == 0) return appstore_selftest() != 0;
    if(getenv("LZ_CARD_SICK")) lz_svc_init(argv[0], false); else lz_store_init(argv[0]);
    card_begin(argv[0]);
    return card_end(run_command(argc, argv));
}

static int run_command(int argc, char **argv)
{
    const char *cmd = argv[1], *id = argc > 2 ? argv[2] : "";
    int source = getenv("LZ_STORE_SOURCE") ? atoi(getenv("LZ_STORE_SOURCE")) : LZ_APP_SOURCE_OFFICIAL;
#ifndef _WIN32
    if(getenv("LZ_STORE_FULL")) {           /* the card refuses to grow a file past this */
        struct rlimit r = { (rlim_t)atol(getenv("LZ_STORE_FULL")), RLIM_INFINITY };
        signal(SIGXFSZ, SIG_IGN);
        setrlimit(RLIMIT_FSIZE, &r);
    }
#endif
    if(strcmp(cmd, "apps") == 0) {
        extern void sim_store_begin(void);
        static lz_local_app_t a[LZ_MAX_LOCAL_APPS];
        sim_store_begin();
        int n = lz_store_scan_apps(a, LZ_MAX_LOCAL_APPS);
        for(int i = 0; i < n; i++)
            printf("%s %s name=[%s] author=[%s] entry=[%s] api=%s perms=%x\n", a[i].id, a[i].version, a[i].name,
                   a[i].author, a[i].entry, a[i].api_version, a[i].permissions);
        return 0;
    }
    if(strcmp(cmd, "remove") == 0) {
        extern bool lz_store_uninstall_local_app(const lz_local_app_t *app, bool keep_data, char *err, int err_cap);
        static lz_local_app_t a[LZ_MAX_LOCAL_APPS];
        char err[48] = "not found";
        bool ok = false;
        int n = lz_store_scan_apps(a, LZ_MAX_LOCAL_APPS);
        for(int i = 0; i < n; i++)
            if(strcmp(a[i].id, id) == 0) ok = lz_store_uninstall_local_app(&a[i], argc > 3, err, sizeof err);
        printf("%s\n", ok ? "ok" : err);
        return !ok;
    }
    if(strcmp(cmd, "kept") == 0) {
        lz_kept_data_t k[LZ_MAX_LOCAL_APPS];
        int n = lz_store_kept_data(k, LZ_MAX_LOCAL_APPS);
        for(int i = 0; i < n; i++) printf("%s [%s]\n", k[i].id, k[i].name);
        return 0;
    }
    if(strcmp(cmd, "drop") == 0) {
        extern void sim_store_begin(void);
        char err[48];
        sim_store_begin();
        bool ok = lz_store_delete_kept_data(id, err, sizeof err);
        printf("%s\n", ok ? "ok" : err);
        return !ok;
    }
    if(strcmp(cmd, "offline") != 0) {
        lz_wifi_set_enabled(true);
        lz_wifi_connect("Festival Free", "");
        while(lz_wifi_status() != LZ_WIFI_CONNECTED) { SDL_Delay(5); lz_wifi_loop(); }
    }
    if(getenv("LZ_STORE_HEAD_MS")) lz_http_head_ms = (uint32_t)atoi(getenv("LZ_STORE_HEAD_MS"));
    if(strcmp(cmd, "race") == 0) {
        lz_as_enter(LZ_APP_SOURCE_COMMUNITY);
        SDL_Delay(200);
        lz_as_poll();
        lz_as_enter(LZ_APP_SOURCE_OFFICIAL);
        wait_job();
        const lz_as_catalog_t *c = lz_as_catalog();
        printf("%s:", lz_app_source_label(LZ_APP_SOURCE_OFFICIAL));
        for(int i = 0; c && i < c->n; i++) printf(" %s", c->apps[i].id);
        printf("\n");
        if(!c || !c->n) return 0;
        lz_as_install(LZ_APP_SOURCE_OFFICIAL, &c->apps[0]);
        wait_job();
        return outcome(lz_as_app_error(c->apps[0].id));
    }
    lz_as_enter(source);
    wait_job();
    if(strcmp(cmd, "get") != 0) {
        const lz_as_catalog_t *c = lz_as_catalog();
        for(int i = 0; c && i < c->n; i++)
            printf("%s %s perms=%x hue=%d%s | %s\n", c->apps[i].id, c->apps[i].version, c->apps[i].permissions,
                   c->apps[i].hue, c->apps[i].too_new ? " too-new" : "", c->apps[i].about);
        return outcome(lz_as_list_error());
    }
    const lz_as_app_t *app = lz_as_find(id);
    if(!app) { outcome(lz_as_list_error()); printf("not in the list\n"); return 1; }
    if(getenv("LZ_STORE_OPEN")) lz_as_app_opened();
    lz_as_install(source, app);
    bool cancel = getenv("LZ_STORE_CANCEL") != NULL;
    wait_job();
    lz_as_err_t e = lz_as_app_error(id);
    return outcome(cancel && !e ? LZ_AS_E_CANCELLED : e);
}

/* ---- a made-up store for screenshots and focus tests: no network ---- */
void sim_store_demo(void)
{
#define APP(id, name, ver, icon, hue, perms, sum) \
    "{\"id\":\"" id "\",\"name\":\"" name "\",\"version\":\"" ver "\",\"author\":\"Limitless\",\"summary\":\"" sum \
    "\",\"description\":\"" sum ". Works without a phone, a computer or the internet, and keeps your data on the SD card.\"," \
    "\"icon\":\"" icon "\",\"hue\":" hue ",\"api_version\":\"0.1\",\"permissions\":[\"display\",\"input\"" perms "]," \
    "\"url\":\"p\",\"sha256\":\"0000000000000000000000000000000000000000000000000000000000000000\"," \
    "\"bytes\":148480,\"unpacked\":141000,\"files\":9}"
    lz_as_sim_list("{\"schema\":\"limitlezz.app.catalog.v2\",\"serial\":1,\"apps\":["
        APP("aprs.bridge", "APRS Bridge", "0.1.0", "satellite", "200", ",\"mesh_read\",\"mesh_send\",\"network_wifi\"", "Link the mesh to APRS") ","
        APP("calc.local", "Calculator", "0.1.0", "calculate", "40", "", "Offline field calculator") ","
        APP("tide.clock", "Tide Clock", "1.2.0", "clock", "210", ",\"system_time\"", "High and low water for your coast") ","
        APP("notes.local", "Field Notes", "0.2.0", "notes", "95", ",\"storage\"", "Write things down") ","
        APP("chess.mesh", "LoRa Chess", "0.1.0", "game", "18", ",\"mesh_send\",\"mesh_read\"", "Play over the mesh") ","
        APP("bbs.mesh", "Mesh BBS", "0.3.0", "bbs", "280", ",\"storage\",\"mesh_read\",\"mesh_send\"", "A message board for your area") ","
        APP("maps.local", "Offline Maps", "0.2.0", "map", "150", ",\"storage\"", "Maps from your SD card") ","
        APP("scope.local", "Signal Scope", "0.2.0", "scope", "330", "", "See what is on the air") ","
        APP("star.map", "Star Map", "1.0.0", "star", "250", ",\"system_time\"", "What is up tonight") ","
        APP("trail.log", "Trail Log", "2.1.0", "route", "120", ",\"storage\",\"battery\"", "Record where you walked") ","
        APP("weather.mesh", "Weather Mesh", "0.2.0", "weather", "48", ",\"storage\",\"notifications\",\"network_wifi\",\"mesh_read\"", "Weather reports from the mesh") ","
        APP("morse.key", "Morse Trainer", "1.0.0", "campaign", "0", "", "Learn the code") "]}");
#undef APP
}
