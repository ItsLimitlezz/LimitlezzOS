/**
 * App Store tests that need no server (part of `program --selftest`).
 * The rest (downloads, damaged files, power cuts) is driven from
 * tests/test_appstore.py through `program --store`.
 */
#include "services/mesh.h"
#include "services/appstore_store.h"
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
    check(lz_store_promote_app_install("a.b", err, sizeof err) && !strcmp(scan(), "2") &&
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

#endif

    /* copied by hand into a folder with another name */
    fresh();
    app("byhand", "1"); put("byhand/data/save", "mine"); app(".install-a.b", "2");
    check(lz_store_promote_app_install("a.b", err, sizeof err) && !strcmp(scan(), "2") &&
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

int appstore_selftest(void)
{
    g_fails = 0;
    signature_tests();
    update_tests();
    lz_store_init(NULL);
    return g_fails;
}
