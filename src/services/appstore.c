/**
 * The App Store engine. See appstore.h.
 *
 * Installing one app:
 *   1. download to apps/.dl-<id>-<hash>.part, sector by sector (resumable)
 *   2. read it back from the card: size and SHA-256 must match the signed list
 *   3. unpack into apps/.install-<id>/ (lzpkg.c), check the manifest
 *   4. swap it in and move the app's data over (store.c)
 * Until 4 the installed version is untouched; 4 can be interrupted anywhere and
 * is finished or undone by the next look at the apps folder.
 *
 * From start() to lz_as_poll() the job holds the card (lz_card_use()): it is not started
 * again meanwhile, which would leave open files in freed memory.
 */
#include "appstore.h"
#include "appstore_key.h"
#include "appstore_list.h"
#include "appstore_port.h"
#include "appstore_store.h"
#include "debug_trace.h"
#include "lz_http.h"
#include "lzpkg.h"
#include "mc_crypto.h"
#include "ota.h"
#include "wifi.h"
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <io.h>
#define fsync _commit
#else
#include <unistd.h>
#endif
#ifndef O_BINARY
#define O_BINARY 0
#endif

#define SECTOR       512
#define SYNC_BYTES   (32 * 1024)        /* a power cut costs at most this much download */
#define CLUSTER      (32 * 1024)        /* the usual allocation unit: what a small file really takes */
#define SPARE_BYTES  (256 * 1024)       /* messages must still fit afterwards */
#define TRIES        5                  /* in a row without any progress */
#define FRESH_MS     (60u * 60 * 1000)

extern uint32_t lz_tick_ms(void);

typedef struct {
    /* set before the task starts */
    bool        install, online;
    int         source;
    lz_as_app_t app;
    lz_app_origin_t from;
    uint32_t    known_serial;
    /* the task reports here while it runs */
    volatile int      phase;
    volatile uint32_t done, total;
    volatile bool     cancel;           /* set by the UI task */
    /* read by the UI task once `finished` is set */
    bool        finished;
    lz_as_err_t err;
    bool        fetched;
    lz_as_catalog_t *list;
    char        why[64];                /* for the log */
    uint32_t    stack_left, heap_min;
    /* working memory */
    char        base[LZ_URL_MAX], keys[260], url[LZ_URL_MAX];
    char        apps[128], part[200], path[128 + 32];
    uint8_t     sec[SECTOR];
    lz_http_t   http;
} job_t;

/* UI task only, except where noted */
static job_t           *g_job;
static lz_as_catalog_t *g_list;
static int              g_source = -1;  /* chosen in Settings; g_list is always from it */
static bool             g_wanted;       /* load its list as soon as the job is done */
static lz_as_err_t      g_list_err;
static struct { char id[24]; lz_as_err_t err; } g_app_err;
static uint32_t         g_fresh_ms;
static bool             g_fresh;
static bool             g_open;         /* an app runs */
static bool             g_card_stop;    /* the job was cancelled for the card's sake */

/* ===== on the background task (no lz_dbg_log, no UI) ===== */

static lz_as_err_t fail(job_t *j, lz_as_err_t e, const char *why)
{
    if(!j->why[0]) snprintf(j->why, sizeof j->why, "%s", why);
    return e;
}

static lz_as_err_t http_err(job_t *j, int e)
{
    switch(e) {
        case LZ_HTTP_OK:          return LZ_AS_OK;
        case LZ_HTTP_CANCELLED:   return LZ_AS_E_CANCELLED;
        case LZ_HTTP_UNREACHABLE: return lz_net_online() ? LZ_AS_E_UNREACHABLE : LZ_AS_E_NO_WIFI;
        case LZ_HTTP_UNTRUSTED:   return LZ_AS_E_UNTRUSTED;
        case LZ_HTTP_LOST:        return LZ_AS_E_LOST;
        case LZ_HTTP_STATUS:
            if(!j->why[0]) snprintf(j->why, sizeof j->why, "http %d", j->http.status);
            return LZ_AS_E_SERVER;
        default:                  return fail(j, LZ_AS_E_SERVER, "answer not understood");
    }
}

static bool read_line(FILE *f, char *out, int cap)
{
    if(!fgets(out, cap, f)) { out[0] = 0; return false; }
    out[strcspn(out, "\r\n")] = 0;
    return true;
}

/* where the list comes from and whose signature counts */
static lz_as_err_t find_source(job_t *j)
{
    const char *url = LZ_APPSTORE_URL, *keys = LZ_APPSTORE_KEYS;
    bool http_ok = false;
#ifdef LZ_TARGET_SIM
    if(getenv("LZ_APPSTORE_URL")) { url = getenv("LZ_APPSTORE_URL"); http_ok = true; }
    if(getenv("LZ_APPSTORE_KEY")) keys = getenv("LZ_APPSTORE_KEY");
#endif
    if(j->source == LZ_APP_SOURCE_COMMUNITY) {
        /* the owner's own choice, on their card: address, then public key */
        url = keys = "";
        http_ok = true;
        bool card = lz_store_data_file("appstore.txt", j->path, sizeof j->path);
        FILE *f = card ? fopen(j->path, "r") : NULL;
        bool failed = card && !f && lz_store_look(j->path, NULL) != LZ_AT_NOTHING;
        if(f) {
            read_line(f, j->base, sizeof j->base);
            read_line(f, j->keys, sizeof j->keys);
            failed = ferror(f) != 0;
            fclose(f);
            url = j->base; keys = j->keys;
        }
        lz_port_breathe();
        if(failed) return fail(j, LZ_AS_E_CARD, "appstore.txt cannot be read");
    }
    if(!url[0]) return LZ_AS_E_NO_SOURCE;
    if(strncmp(url, "https://", 8) != 0 && !http_ok) return fail(j, LZ_AS_E_NO_SOURCE, "address is not https");
    if(!lz_as_keys_ok(keys)) return LZ_AS_E_NO_KEY;
    if(url != j->base)  snprintf(j->base, sizeof j->base, "%s", url);
    if(keys != j->keys) snprintf(j->keys, sizeof j->keys, "%s", keys);
    return LZ_AS_OK;
}

/* ---- the list ---- */

static bool list_file(job_t *j, const char *suffix)
{
    char name[32];
    snprintf(name, sizeof name, "appstore_%d.lzcat%s", j->source, suffix);
    return lz_store_data_file(name, j->path, sizeof j->path);
}

static bool write_all(job_t *j, int fd, const uint8_t *p, int n)
{
    for(int off = 0; off < n; off += SECTOR) {
        int k = n - off < SECTOR ? n - off : SECTOR;
        memcpy(j->sec, p + off, (size_t)k);
        if(!lz_port_write(fd, j->sec, k)) return false;
        lz_port_breathe();
    }
    return true;
}

/* The saved list is checked like a fresh one: a card can be changed in a PC. One that
 * cannot be read is an error: without its number an older list would be taken for new. */
static lz_as_err_t load_saved_list(job_t *j, char *buf)
{
    for(int i = 0; i < 2 && !j->list; i++) {
        if(!list_file(j, i ? ".tmp" : "")) return LZ_AS_OK;
        int fd = open(j->path, O_RDONLY | O_BINARY), n = 0, k = fd < 0 ? -1 : 0;
        if(fd < 0 && lz_store_look(j->path, NULL) == LZ_AT_NOTHING) continue;
        while(fd >= 0 && n + SECTOR <= LZ_AS_MAX_CATALOG && (k = (int)read(fd, j->sec, SECTOR)) > 0) {
            memcpy(buf + n, j->sec, (size_t)k);
            n += k;
            lz_port_breathe();
        }
        if(fd >= 0) close(fd);
        if(k < 0) return fail(j, LZ_AS_E_CARD, "the saved list cannot be read");
        lz_as_err_t e;
        j->list = lz_as_list_open(buf, n, j->keys, j->source, &e);
        if(j->list && i) {              /* cut in save_list(): finish it, the next one writes over .tmp */
            char tmp[sizeof j->path];
            snprintf(tmp, sizeof tmp, "%s", j->path);
            list_file(j, "");
            remove(j->path);
            rename(tmp, j->path);
            lz_port_breathe();
        }
    }
    return LZ_AS_OK;
}

static void save_list(job_t *j, const char *buf, int n)
{
    char tmp[sizeof j->path];
    if(!list_file(j, ".tmp")) return;
    snprintf(tmp, sizeof tmp, "%s", j->path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, 0644);
    if(fd < 0) return;
    bool ok = write_all(j, fd, (const uint8_t *)buf, n);
    if(close(fd) != 0 || !ok) { remove(tmp); return; }
    lz_port_breathe();
    list_file(j, "");
    remove(j->path);
    lz_port_breathe();
    rename(tmp, j->path);               /* cut before this: the .tmp is read instead */
    lz_port_breathe();
}

static lz_as_err_t fetch_list(job_t *j, char *buf)
{
    int n = 0, got = 0, e = LZ_HTTP_LOST;
    for(int t = 0; t < 3 && (e == LZ_HTTP_LOST || e == LZ_HTTP_UNREACHABLE); t++) {
        if(t) lz_port_sleep(1000u << t);
        n = 0;
        e = lz_http_get(&j->http, j->base, 0, &j->cancel);
        while(!e && (e = lz_http_read(&j->http, (uint8_t *)buf + n, LZ_AS_MAX_CATALOG + 1 - n, &got)) == 0 && got) {
            n += got;
            if(n > LZ_AS_MAX_CATALOG) break;
        }
        lz_http_close(&j->http);
    }
    if(e) return http_err(j, e);
    if(n > LZ_AS_MAX_CATALOG) return fail(j, LZ_AS_E_LIST, "list too large");

    lz_as_err_t err;
    lz_as_catalog_t *c = lz_as_list_open(buf, n, j->keys, j->source, &err);
    if(!c) return err;
    uint32_t have = j->list ? j->list->serial : 0;
    if(j->known_serial > have) have = j->known_serial;
    if(c->serial < have) { free(c); return LZ_AS_E_OLD_LIST; }
    free(j->list);
    j->list = c;
    j->fetched = true;
    save_list(j, buf, n);
    return LZ_AS_OK;
}

static lz_as_err_t run_list(job_t *j)
{
    lz_as_err_t e = find_source(j);
    if(e) return e;
    char *buf = malloc(LZ_AS_MAX_CATALOG + 1);      /* PSRAM on the T-Deck */
    if(!buf) return LZ_AS_E_MEMORY;
    if(!j->known_serial) e = load_saved_list(j, buf);
    if(!e && j->online) e = fetch_list(j, buf);
    free(buf);
    return e;
}

/* ---- one app ---- */

/* what earlier, interrupted installs left behind (not this download: it continues) */
static void clean_up(job_t *j)
{
    const char *keep = strrchr(j->part, '/') + 1;
    for(int i = 0; i < 32; i++) {
        char name[80] = "";
        DIR *d = opendir(j->apps);
        if(!d) return;
        struct dirent *ent;
        while(!name[0] && (ent = readdir(d)) != NULL) {
            const char *n = ent->d_name;
            if(strncmp(n, ".install-", 9) == 0 || (strncmp(n, ".dl-", 4) == 0 && strcmp(n, keep) != 0))
                snprintf(name, sizeof name, "%s", n);
        }
        closedir(d);
        lz_port_breathe();
        if(!name[0]) return;
        char err[32], path[210];
        if(name[1] == 'i') {
            if(!lz_store_discard_app_install(name + 9, err, sizeof err)) return;
        } else {
            snprintf(path, sizeof path, "%s/%s", j->apps, name);
            if(remove(path) != 0) return;
        }
        lz_port_breathe();
    }
}

static lz_as_err_t card_err(job_t *j, const char *why)
{
    bool full = lz_card_full();         /* before errno changes */
    uint64_t room;
    int known = lz_port_room(&room);
    if(known == LZ_ROOM_NO_CARD) full = false;          /* there was one: pulled out, or it fails */
    if(known == LZ_ROOM_KNOWN && room < SPARE_BYTES / 2) full = true;
    return fail(j, full ? LZ_AS_E_NO_SPACE : LZ_AS_E_CARD, why);
}

/* from the server into the open part file, starting at *have */
static int download_run(job_t *j, int fd, uint32_t *have, lz_as_err_t *err)
{
    int e = lz_http_get(&j->http, j->url, *have, &j->cancel);
    if(e == LZ_HTTP_STATUS && j->http.status == 416 && *have)       /* "no such part": start over */
        e = lz_http_get(&j->http, j->url, *have = 0, &j->cancel);
    if(e) return e;
    if(j->http.total >= 0 && j->http.total != (int64_t)j->app.bytes) {
        *err = fail(j, LZ_AS_E_DAMAGED, "size differs from the list");
        return 0;
    }
    *have = j->http.start;                                          /* 0 when Range is not supported */
    if(lseek(fd, (off_t)*have, SEEK_SET) != (off_t)*have) { *err = card_err(j, "seek failed"); return 0; }
    uint32_t synced = *have;
    while(*have < j->app.bytes) {
        int got;
        e = lz_http_read(&j->http, j->sec, SECTOR, &got);
        /* packages are whole sectors, so a short one only comes with an error: drop it */
        if(e || got == 0) { fsync(fd); lz_port_breathe(); return e ? e : LZ_HTTP_LOST; }
        if(got != SECTOR) { *err = fail(j, LZ_AS_E_DAMAGED, "cut short"); return 0; }
        if(!lz_port_write(fd, j->sec, SECTOR)) { *err = card_err(j, "write failed"); return 0; }
        lz_port_breathe();
        j->done = *have += SECTOR;
        if(*have - synced >= SYNC_BYTES) {
            if(fsync(fd) != 0) { *err = card_err(j, "write failed"); return 0; }
            lz_port_breathe();
            synced = *have;
        }
    }
    return LZ_HTTP_OK;
}

static lz_as_err_t download(job_t *j, bool *resumed)
{
    uint32_t have;
    if(lz_store_look(j->part, &have) == LZ_AT_ERROR) return card_err(j, "cannot read the download");
    have = have > j->app.bytes ? 0 : have / SECTOR * SECTOR;
    lz_port_breathe();
    *resumed = have > 0;
    j->total = j->app.bytes;
    j->done = have;
    j->phase = LZ_AS_DOWNLOAD;
    if(have == j->app.bytes) return LZ_AS_OK;

    int fd = open(j->part, O_WRONLY | O_CREAT | O_BINARY | (have ? 0 : O_TRUNC), 0644);
    lz_port_breathe();
    if(fd < 0) return card_err(j, "cannot create the download");
    lz_as_err_t err = LZ_AS_OK;
    int e = LZ_HTTP_OK;
    for(int t = 0; t < TRIES; ) {
        uint32_t before = have;
        e = download_run(j, fd, &have, &err);
        lz_http_close(&j->http);
        if(err || (e != LZ_HTTP_LOST && e != LZ_HTTP_UNREACHABLE)) break;
        t = have > before ? 1 : t + 1;
        for(uint32_t ms = 500u << t; ms && !j->cancel; ms -= 250) lz_port_sleep(250);
    }
    if(close(fd) != 0 && !err && !e) err = card_err(j, "write failed");
    lz_port_breathe();
    if(!err && e) err = http_err(j, e);
    /* what we have is kept, so the next try goes on from here */
    if(have && (err == LZ_AS_E_UNREACHABLE || err == LZ_AS_E_NO_WIFI)) err = LZ_AS_E_LOST;
    return err;
}

/* what is on the card, not what came over the air */
static lz_as_err_t verify(job_t *j)
{
    j->done = 0;
    j->phase = LZ_AS_VERIFY;
    int fd = open(j->part, O_RDONLY | O_BINARY), n = 0;
    if(fd < 0) return card_err(j, "cannot read the download");
    lz_sha256_ctx c;
    lz_sha256_init(&c);
    while(!j->cancel && (n = (int)read(fd, j->sec, SECTOR)) > 0) {
        lz_sha256_update(&c, j->sec, (size_t)n);
        j->done += (uint32_t)n;
        lz_port_breathe();
    }
    close(fd);
    if(j->cancel) return LZ_AS_E_CANCELLED;
    if(n < 0) return fail(j, LZ_AS_E_CARD, "cannot read the download");
    uint8_t sum[32];
    lz_sha256_final(&c, sum);
    if(j->done != j->app.bytes || memcmp(sum, j->app.sha256, 32) != 0)
        return fail(j, LZ_AS_E_DAMAGED, "SHA-256 differs from the list");
    return LZ_AS_OK;
}

static lz_as_err_t unpack(job_t *j)
{
    const lz_as_app_t *a = &j->app;
    char err[48];
    j->done = 0;
    j->total = a->unpacked;
    j->phase = LZ_AS_UNPACK;
    if(!lz_store_prepare_app_install(a->id, j->path, sizeof j->path, NULL, 0, err, sizeof err))
        return card_err(j, err);
    int e = lzpkg_unpack(j->part, j->path, a->unpacked, j->sec, &j->cancel, &j->done, j->why, sizeof j->why);
    if(e == LZPKG_REFUSED)   return LZ_AS_E_PACKAGE;
    if(e == LZPKG_CANCELLED) return LZ_AS_E_CANCELLED;
    if(e) return card_err(j, e == LZPKG_READ ? "read failed" : "write failed");
    lz_local_app_t m;
    int usable = lz_store_staged_app(a->id, &m, err, sizeof err);
    if(usable <= 0) return fail(j, usable ? LZ_AS_E_CARD : LZ_AS_E_PACKAGE, err);
    /* what runs is what the store showed */
    if(strcmp(m.id, a->id) != 0 || strcmp(m.version, a->version) != 0 || m.permissions != a->permissions ||
       strcmp(m.name, a->name) != 0 || strcmp(m.author, a->author) != 0 || strcmp(m.entry, a->entry) != 0 ||
       strcmp(m.api_version, a->api) != 0 || strcmp(m.summary, a->summary) != 0 || strcmp(m.icon, a->icon) != 0 ||
       m.hue != a->hue)
        return fail(j, LZ_AS_E_PACKAGE, "manifest differs from the list");
    return LZ_AS_OK;
}

static lz_as_err_t swap_in(job_t *j)
{
    char err[48];
    j->phase = LZ_AS_INSTALL;
    if(j->cancel) return LZ_AS_E_CANCELLED;
    if(!lz_store_promote_app_install(j->app.id, &j->from, err, sizeof err)) return fail(j, LZ_AS_E_CARD, err);
    return LZ_AS_OK;
}

static lz_as_err_t run_install(job_t *j)
{
    const lz_as_app_t *a = &j->app;
    lz_as_err_t e = find_source(j);
    if(e) return e;
    int card = lz_store_apps_dir(j->apps, sizeof j->apps);
    if(card <= 0) return card ? card_err(j, "cannot open the apps folder") : LZ_AS_E_NO_CARD;
    if(!lz_url_resolve(j->base, a->url, j->url, sizeof j->url)) return fail(j, LZ_AS_E_LIST, "bad package address");
    snprintf(j->part, sizeof j->part, "%s/.dl-%s-%02x%02x%02x%02x.part", j->apps, a->id,
             a->sha256[0], a->sha256[1], a->sha256[2], a->sha256[3]);
    clean_up(j);

    uint64_t room;
    uint32_t have;
    if(lz_store_look(j->part, &have) == LZ_AT_ERROR) return card_err(j, "cannot read the download");
    if(have > a->bytes) have = 0;
    int known = lz_port_room(&room);    /* not known: a full card shows when writing, and is cleaned up */
    if(known == LZ_ROOM_NO_CARD) return card_err(j, "cannot open the card");
    if(known == LZ_ROOM_KNOWN && room < (uint64_t)(a->bytes - have) + a->unpacked + (uint64_t)(a->files + 4) * CLUSTER + SPARE_BYTES)
        return LZ_AS_E_NO_SPACE;

    bool resumed;
    e = download(j, &resumed);
    if(!e) e = verify(j);
    if(e == LZ_AS_E_DAMAGED && resumed) {           /* the old half was bad: once more from zero */
        remove(j->part);
        j->why[0] = 0;
        e = download(j, &resumed);
        if(!e) e = verify(j);
    }
    if(!e) e = unpack(j);
    if(!e) e = swap_in(j);

    char err[48];
    if(e && j->cancel) e = LZ_AS_E_CANCELLED;
    if(e && j->phase >= LZ_AS_UNPACK) lz_store_discard_app_install(a->id, err, sizeof err);
    if(e != LZ_AS_E_LOST && e != LZ_AS_E_SERVER) remove(j->part);
    lz_port_breathe();
    return e;
}

static void job_main(void *arg)
{
    job_t *j = arg;
    lz_as_err_t e = j->install ? run_install(j) : run_list(j);
    if(e && j->cancel) e = LZ_AS_E_CANCELLED;
    j->err = e;
    lz_port_stats(&j->stack_left, &j->heap_min);
    __atomic_store_n(&j->finished, true, __ATOMIC_RELEASE);
}

/* ===== on the UI task ===== */

static lz_as_err_t start(job_t *j)
{
    lz_as_err_t e = lz_fw_running() ? LZ_AS_E_UPDATE : LZ_AS_OK;
    if(!e && (j->online || j->install) && !lz_port_memory_ok()) e = LZ_AS_E_MEMORY;
    bool card = !e && lz_card_use();                /* before there is a task: see the top of this file */
    if(!e && !card) e = LZ_AS_E_CARD;
    if(!e && !lz_port_run(job_main, j)) e = LZ_AS_E_MEMORY;
    if(e && card) lz_card_done();
    if(e) { free(j); return e; }
    g_card_stop = false;
    g_job = j;
    return LZ_AS_OK;
}

void lz_as_select(int source)
{
#ifdef LZ_TARGET_SIM
    if(g_source == -2) return;                      /* a list made up for a screenshot */
#endif
    if(source == g_source) return;
    free(g_list);
    g_list = NULL;
    g_source = source;
    g_fresh = g_wanted = false;
    g_list_err = LZ_AS_OK;
    if(g_job && !g_job->install) g_job->cancel = true;      /* lz_as_poll() drops what it brings */
}

bool lz_as_coming_soon(int source)
{
    const char *url = LZ_APPSTORE_URL;
#ifdef LZ_TARGET_SIM
    if(g_source == -2) return false;                /* a list made up for a screenshot */
    if(getenv("LZ_APPSTORE_URL")) url = getenv("LZ_APPSTORE_URL");
#endif
    return source != LZ_APP_SOURCE_COMMUNITY && !url[0];
}

static bool list_job(bool online)
{
    if(g_source == LZ_APP_SOURCE_LOCAL_ONLY) return false;
    if(g_open) { g_list_err = LZ_AS_E_OPEN; return false; }
    if(g_job) {                                     /* one at a time: this one comes next */
        if(!g_list && (g_job->install || g_job->cancel)) g_wanted = true;
        return false;
    }
    g_wanted = false;
    g_list_err = LZ_AS_OK;
    job_t *j = calloc(1, sizeof *j);
    if(!j) { g_list_err = LZ_AS_E_MEMORY; return false; }
    j->source = g_source;
    j->online = online;
    j->phase = LZ_AS_LIST;
    j->known_serial = g_list ? g_list->serial : 0;
    g_list_err = start(j);
    return g_list_err == LZ_AS_OK;
}

void lz_as_enter(int source)
{
#ifdef LZ_TARGET_SIM
    if(g_source == -2) return;                      /* a list made up for a screenshot */
#endif
    lz_as_select(source);
    if(lz_as_coming_soon(source)) { g_list_err = LZ_AS_E_NO_SOURCE; return; }
    bool wifi = lz_wifi_status() == LZ_WIFI_CONNECTED;
    bool stale = !g_fresh || lz_tick_ms() - g_fresh_ms > FRESH_MS;
    if(!g_list || (wifi && stale)) list_job(wifi);
}

bool lz_as_refresh(int source)
{
    lz_as_select(source);
    if(lz_wifi_status() != LZ_WIFI_CONNECTED) { g_list_err = LZ_AS_E_NO_WIFI; return false; }
    return list_job(true);
}

static bool too_many(const char *id)
{
    lz_local_app_t *a = malloc(LZ_MAX_LOCAL_APPS * sizeof *a);
    if(!a) return false;
    int n = lz_store_scan_apps(a, LZ_MAX_LOCAL_APPS);
    bool full = n >= LZ_MAX_LOCAL_APPS;
    for(int i = 0; i < n && full; i++) if(strcmp(a[i].id, id) == 0) full = false;
    free(a);
    return full;
}

/* An app of this name, or the data of one, that is not from the people of this list */
static lz_as_err_t taken(const char *id)
{
    lz_app_origin_t from;
    int owned = lz_store_app_owner(id, &from);
    if(owned < 0) return LZ_AS_E_CARD;
    if(!owned || lz_as_list_may_replace(g_list, &from)) return LZ_AS_OK;
    lz_kept_data_t *k = malloc(LZ_MAX_LOCAL_APPS * sizeof *k);
    bool kept = false;
    for(int i = 0, n = k ? lz_store_kept_data(k, LZ_MAX_LOCAL_APPS) : 0; i < n; i++)
        if(strcmp(k[i].id, id) == 0) kept = true;
    free(k);
    return kept ? LZ_AS_E_OTHER_DATA : LZ_AS_E_OTHER_APP;
}

bool lz_as_same_publisher(const lz_local_app_t *have)
{
    return g_list && lz_as_list_may_replace(g_list, &have->from);
}

bool lz_as_install(int source, const lz_as_app_t *app)
{
    if(g_job || !g_list || source != g_list->from.source ||
       app < g_list->apps || app >= g_list->apps + g_list->n) return false;     /* NULL too */
    snprintf(g_app_err.id, sizeof g_app_err.id, "%s", app->id);
    char dir[128];
    lz_as_err_t e = LZ_AS_OK;
    int card = lz_store_apps_dir(dir, sizeof dir);
    if(app->too_new) e = LZ_AS_E_TOO_NEW;
    else if(card <= 0) e = card ? LZ_AS_E_CARD : LZ_AS_E_NO_CARD;
    else if(lz_wifi_status() != LZ_WIFI_CONNECTED) e = LZ_AS_E_NO_WIFI;
    else if(g_open) e = LZ_AS_E_OPEN;
    else if(too_many(app->id)) e = LZ_AS_E_TOO_MANY;
    else e = taken(app->id);
    job_t *j = e ? NULL : calloc(1, sizeof *j);
    if(!e && !j) e = LZ_AS_E_MEMORY;
    if(!e) {
        j->install = true;
        j->source = g_source;
        j->app = *app;
        j->from = g_list->from;
        j->total = app->bytes;
        j->phase = LZ_AS_DOWNLOAD;
        e = start(j);
    }
    g_app_err.err = e;
    if(!e) lz_dbg_log(LZ_DBG_SYS, NULL, "appstore: get %s %s, %lu bytes", app->id, app->version,
                      (unsigned long)app->bytes);
    return e == LZ_AS_OK;
}

void lz_as_cancel(void) { if(g_job) g_job->cancel = true; }

bool lz_as_busy(void) { return g_job || g_open; }

void lz_as_card_stop(void)
{
    if(g_job && !g_job->cancel) g_card_stop = true;
    lz_as_cancel();
}

bool lz_as_poll(void)
{
    static int last = LZ_AS_IDLE;
    job_t *j = g_job;
    if(!j) return false;
    if(!__atomic_load_n(&j->finished, __ATOMIC_ACQUIRE)) {
        int phase = j->phase;
        bool changed = phase != last;
        last = phase;
        return changed;
    }
    g_job = NULL;
    lz_card_done();
    last = LZ_AS_IDLE;
    if(g_card_stop && j->err == LZ_AS_E_CANCELLED) j->err = fail(j, LZ_AS_E_CARD, "stopped, the card must be started again");
    if(j->install) {
        lz_store_apps_changed();
        g_app_err.err = j->err == LZ_AS_E_CANCELLED ? LZ_AS_OK : j->err;
    } else if(j->source != g_source) {
        free(j->list);                  /* another source was chosen meanwhile */
    } else {
        g_list_err = j->err == LZ_AS_E_CANCELLED ? LZ_AS_OK : j->err;
        if(j->list) { free(g_list); g_list = j->list; }
        if(j->fetched) { g_fresh = true; g_fresh_ms = lz_tick_ms(); }
    }
    lz_dbg_log(j->err && j->err != LZ_AS_E_CANCELLED ? LZ_DBG_ERR : LZ_DBG_SYS, NULL,
               "appstore: %s %s: %s%s%s", j->install ? "install" : "list", j->app.id,
               j->err ? lz_as_error_title(j->err) : "ok", j->why[0] ? " - " : "", j->why);
    lz_dbg_log(LZ_DBG_MEM, NULL, "appstore: task stack left %lu, internal heap low %lu",
               (unsigned long)j->stack_left, (unsigned long)j->heap_min);
    free(j);
    if(g_wanted && !g_open) list_job(lz_wifi_status() == LZ_WIFI_CONNECTED);
    return true;
}

const lz_as_catalog_t *lz_as_catalog(void) { return g_list; }

const lz_as_app_t *lz_as_find(const char *id)
{
    for(int i = 0; g_list && i < g_list->n; i++)
        if(strcmp(g_list->apps[i].id, id) == 0) return &g_list->apps[i];
    return NULL;
}

lz_as_phase_t lz_as_phase(void) { return g_job ? (lz_as_phase_t)g_job->phase : LZ_AS_IDLE; }

bool lz_as_installing(const char *id)
{
    return g_job && g_job->install && (!id || strcmp(g_job->app.id, id) == 0);
}

int lz_as_percent(void)
{
    if(!g_job || !g_job->total) return 0;
    uint32_t p = (uint32_t)((uint64_t)g_job->done * 100 / g_job->total);
    return p > 100 ? 100 : (int)p;
}

bool lz_as_cancelling(void) { return g_job && g_job->cancel; }

lz_as_err_t lz_as_list_error(void) { return g_list_err; }
lz_as_err_t lz_as_app_error(const char *id)
{
    return strcmp(id, g_app_err.id) == 0 ? g_app_err.err : LZ_AS_OK;
}

bool lz_as_app_opened(void)
{
    if(lz_as_installing(NULL) || lz_fw_running() || lz_fw_pending()) return false;
    lz_as_cancel();                     /* a refresh of the list can wait */
    return g_open = true;
}
void lz_as_app_closed(void) { g_open = false; }

static const struct { const char *title, *text; } TEXTS[LZ_AS_E_COUNT] = {
    [LZ_AS_OK]            = { "", "" },
    [LZ_AS_E_CANCELLED]   = { "Cancelled", "Nothing was changed." },
    [LZ_AS_E_NO_SOURCE]   = { "No app source", "This source has no address yet. Pick another one in Settings, App source." },
    [LZ_AS_E_NO_KEY]      = { "No signing key", "Without the publisher's key, apps cannot be checked. Nothing will be installed." },
    [LZ_AS_E_NO_WIFI]     = { "No Wi-Fi", "Connect to Wi-Fi to get apps." },
    [LZ_AS_E_NO_CARD]     = { "No SD card", "Apps are kept on the SD card. Insert one and restart." },
    [LZ_AS_E_NO_SPACE]    = { "SD card is full", "Delete something you no longer need, then try again." },
    [LZ_AS_E_MEMORY]      = { "Not enough memory", "Restart the device, then try again." },
    [LZ_AS_E_UNREACHABLE] = { "Can't reach the store", "Wi-Fi is on, but the store does not answer. Try again later." },
    [LZ_AS_E_UNTRUSTED]   = { "Connection not safe", "This Wi-Fi may be changing the connection. Sign in to it, or use another one." },
    [LZ_AS_E_SERVER]      = { "The store has a problem", "The server did not send the file. Check for new apps, then try again." },
    [LZ_AS_E_LOST]        = { "Connection lost", "Try again to continue where it stopped." },
    [LZ_AS_E_LIST]        = { "App list is damaged", "The store sent a list that cannot be read. Try again later." },
    [LZ_AS_E_SIGNATURE]   = { "App list is not genuine", "It is not signed by the publisher, so it was not used." },
    [LZ_AS_E_OLD_LIST]    = { "App list is out of date", "The server sent an older list than before, so it was not used." },
    [LZ_AS_E_DAMAGED]     = { "Download is damaged", "The file is not what the publisher signed. Nothing was installed." },
    [LZ_AS_E_PACKAGE]     = { "App can't be installed", "Its package is not made correctly. Nothing was changed." },
    [LZ_AS_E_CARD]        = { "SD card problem", "The card could not be read or written. Nothing was changed." },
    [LZ_AS_E_TOO_MANY]    = { "Too many apps", "Remove an app you no longer use, then try again." },
    [LZ_AS_E_OPEN]        = { "An app is open", "Close it, then try again." },
    [LZ_AS_E_TOO_NEW]     = { "Needs an update", "This app needs a newer version of LimitlezzOS." },
    [LZ_AS_E_OTHER_APP]   = { "Name already in use", "The app with this ID on your device is not from this publisher. To get this one, first remove that app and its data." },
    [LZ_AS_E_OTHER_DATA]  = { "Name already in use", "An app with this ID from another publisher left its data here. You can delete that data at the end of the App Store list." },
    [LZ_AS_E_UPDATE]      = { "Software update is running", "Wait until it is done, then try again." },
};
const char *lz_as_error_title(lz_as_err_t e) { return TEXTS[e < LZ_AS_E_COUNT ? e : 0].title; }
const char *lz_as_error_text(lz_as_err_t e)  { return TEXTS[e < LZ_AS_E_COUNT ? e : 0].text; }

static int version_part(const char **p)
{
    int v = 0;
    for(; **p >= '0' && **p <= '9'; (*p)++) if(v < 100000) v = v * 10 + (**p - '0');
    if(**p == '.') (*p)++;
    return v;
}

int lz_as_version_cmp(const char *a, const char *b)
{
    for(int i = 0; i < 3; i++) {
        int x = version_part(&a), y = version_part(&b);
        if(x != y) return x > y ? 1 : -1;
    }
    return 0;
}

int lz_as_diag(char *buf, int n)
{
    static const char *const PHASE[] = { "idle", "list", "download", "verify", "unpack", "install" };
    return snprintf(buf, (size_t)n, "source=%d apps=%d serial=%lu phase=%s app=%s percent=%d list=\"%s\" last=%s \"%s\"",
                    g_source, g_list ? g_list->n : 0, g_list ? (unsigned long)g_list->serial : 0ul,
                    PHASE[lz_as_phase()], g_job && g_job->install ? g_job->app.id : "-", lz_as_percent(),
                    g_list_err ? lz_as_error_title(g_list_err) : "ok", g_app_err.id[0] ? g_app_err.id : "-",
                    g_app_err.err ? lz_as_error_title(g_app_err.err) : "ok");
}

#ifdef LZ_TARGET_SIM
void lz_as_sim_list(const char *json)
{
    free(g_list);
    g_list = json ? lz_as_list_parse(json, (int)strlen(json)) : NULL;
    g_source = json ? -2 : -1;              /* "" = an empty store that asks nobody; else "Official" */
    lz_as_sim_state(LZ_AS_IDLE, NULL, 0, LZ_AS_OK);
}

void lz_as_sim_state(lz_as_phase_t phase, const char *id, int percent, lz_as_err_t err)
{
    static job_t j;
    memset(&j, 0, sizeof j);
    j.phase = phase;
    j.install = id != NULL;
    j.done = (uint32_t)percent;
    j.total = 100;
    if(id) snprintf(j.app.id, sizeof j.app.id, "%s", id);
    g_job = phase == LZ_AS_IDLE ? NULL : &j;
    if(id) { snprintf(g_app_err.id, sizeof g_app_err.id, "%s", id); g_app_err.err = err; }
    else { g_list_err = err; g_app_err.id[0] = 0; }
}
#endif
