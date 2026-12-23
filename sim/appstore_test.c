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
    snprintf(text, sizeof text, "{\"id\":\"a.b\",\"name\":\"A\",\"entry\":\"m\",\"version\":\"%s\"}", version);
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
          has("a.b/data/save", "mine") && has("byhand/m", NULL), "an app copied by hand is updated in place");
    sim_reset_dir(DIR_); rmdir(DIR_);
}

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
 * Prints "error <n> <title>" and exits 1 when something went wrong. */
extern uint32_t lz_tick_ms(void);

static void wait_job(void)
{
    int cancel_at = getenv("LZ_STORE_CANCEL") ? atoi(getenv("LZ_STORE_CANCEL")) : -1;
    while(lz_as_phase() != LZ_AS_IDLE) {
        if(cancel_at >= 0 && lz_as_installing(NULL) &&
           ((int)lz_as_phase() > LZ_AS_DOWNLOAD || lz_as_percent() >= cancel_at)) lz_as_cancel();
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

int appstore_cli(int argc, char **argv)
{
    if(argc < 2) { fprintf(stderr, "--store <folder> list|get <id>|offline|apps|remove <id> [keep]|kept|drop <id>|race\n"); return 2; }
    const char *cmd = argv[1], *id = argc > 2 ? argv[2] : "";
    int source = getenv("LZ_STORE_SOURCE") ? atoi(getenv("LZ_STORE_SOURCE")) : LZ_APP_SOURCE_OFFICIAL;
    lz_store_init(argv[0]);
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
