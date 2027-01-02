/**
 * The software update. See ota.h.
 *
 *   check     fetch the manifest; its signature must be by a key in this firmware, and
 *             it must be newer than what runs
 *   download  sector by sector into the other slot. The running one is never touched, and
 *             a restart at any point starts it again
 *   verify    read the slot back: the SHA-256 must be the one in the manifest
 *   switch    the last step. ESP-IDF writes it to one of two sectors in turn, so a power
 *             cut leaves the other one, which says "start the old one"
 *   restart   the new version is on trial (lz_fw_boot_tick)
 */
#include "ota.h"
#include "../ui/data.h"
#include "appstore.h"
#include "appstore_list.h"
#include "appstore_port.h"
#include "debug_trace.h"
#include "ed25519.h"
#include "lz_http.h"
#include "mc_crypto.h"
#include "ota_boot.h"
#include "ota_key.h"
#include "ota_port.h"
#include "wifi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAGIC    "LZFW1\n"      /* signed too: nothing else that is ever signed starts like this */
#define MAGIC_N  6
#define TRIES    6              /* in a row without any progress */
#define PAUSE_MS 10             /* after each sector */
#define OLD_MS   (10u * 60 * 1000)
#define POWER_N  5
#define POWER_MIN 30            /* percent */

extern uint32_t lz_tick_ms(void);

typedef struct {
    bool        install;
    lz_ota_manifest_t m;
    volatile int      phase;
    volatile uint32_t done;
    volatile bool     cancel;   /* set by the UI task */
    bool        finished;
    lz_fw_err_t err;
    char        why[64];        /* for the log */
    uint32_t    stack_left, heap_min;
    char        file[LZ_FW_MAX_FILE + 1];
    uint8_t     sec[LZ_FW_SECTOR];
    lz_http_t   http;
} job_t;

static job_t            *g_job;
static lz_ota_manifest_t g_found;       /* .valid = newer than this version */
static bool              g_newest, g_restart;
static uint32_t          g_end_ms;      /* when the last job ended */
static lz_fw_err_t       g_err;
static struct { int8_t pct[POWER_N]; bool usb[POWER_N]; int n, at; } g_power;
static const char *g_news_title, *g_news_text;
static struct { bool begun, over; lz_ota_health_t health; } g_boot;
#ifdef LZ_TARGET_SIM
static int g_sim_phase = -1, g_sim_percent;
#endif

static const char *manifest_url(void)
{
#ifdef LZ_TARGET_SIM
    if(getenv("LZ_OTA_URL")) return getenv("LZ_OTA_URL");
#endif
    return LZ_OTA_URL;
}

static const char *keys(void)
{
#ifdef LZ_TARGET_SIM
    if(getenv("LZ_OTA_KEY")) return getenv("LZ_OTA_KEY");
#endif
    return LZ_OTA_KEYS;
}

/* ===== versions ===== */

const char *lz_fw_this(void)
{
    const char *sp = strchr(LZ_OS_VERSION, ' ');
    return sp ? sp + 1 : LZ_OS_VERSION;
}

const char *lz_fw_build(void) { return LZ_MESHCORE_ENABLED ? "LZBUILD:tdeck:meshcore" : "LZBUILD:tdeck:meshtastic"; }

static const char *this_number(void) { return LZ_OS_VERSION + strcspn(LZ_OS_VERSION, "0123456789"); }

void lz_fw_name(const lz_ota_manifest_t *m, char *out, int cap)
{
    snprintf(out, (size_t)cap, "%s %s", m->channel, m->version);
    if(out[0] >= 'a' && out[0] <= 'z') out[0] = (char)(out[0] - 32);
}

bool lz_fw_version_ok(const char *v)
{
    for(int part = 0; part < 3; part++) {
        int n = (int)strspn(v, "0123456789");
        if(n < 1 || n > 4) return false;
        v += n;
        if(!*v) return true;
        if(*v++ != '.') return false;
    }
    return false;
}

/* ===== the manifest ===== */

/* 128 hex digits, newline, then what they sign: "LZFW1", newline, the manifest */
lz_fw_err_t lz_fw_open(const char *file, int len, const char *k, lz_ota_manifest_t *out)
{
    uint8_t sig[64], key[32];
    memset(out, 0, sizeof *out);
    if(!lz_as_keys_ok(k)) return LZ_FW_E_NO_KEY;
    if(len <= 129 + MAGIC_N || len > LZ_FW_MAX_FILE || file[128] != '\n' || !lz_as_unhex(file, sig, 64)) return LZ_FW_E_SIGNATURE;
    const char *body = file + 129;
    int n = len - 129;
    bool genuine = false;
    while(!genuine && lz_as_next_key(&k, key) > 0) genuine = lz_ed25519_verify(sig, (const uint8_t *)body, (size_t)n, key);
    if(!genuine) return LZ_FW_E_SIGNATURE;
    if(memcmp(body, MAGIC, MAGIC_N) != 0) return LZ_FW_E_MANIFEST;

    char *json = calloc(1, (size_t)n);
    if(!json) return LZ_FW_E_MEMORY;
    memcpy(json, body + MAGIC_N, (size_t)(n - MAGIC_N));
    bool ok = lz_store_ota_manifest_parse(json, out);
    free(json);
    if(!ok) return strcmp(out->error, "unsupported board") == 0 ? LZ_FW_E_BOARD
                 : strcmp(out->error, "bad size") == 0 ? LZ_FW_E_SIZE : LZ_FW_E_MANIFEST;
    out->valid = false;                 /* until all of it is right */
    if(!lz_fw_version_ok(out->version) || (out->min_version[0] && !lz_fw_version_ok(out->min_version))) return LZ_FW_E_MANIFEST;
    out->valid = true;
    return LZ_FW_OK;
}

/* ===== on the background task (no lz_dbg_log, no UI) ===== */

static lz_fw_err_t fail(job_t *j, lz_fw_err_t e, const char *why)
{
    if(!j->why[0]) snprintf(j->why, sizeof j->why, "%s", why);
    return e;
}

static lz_fw_err_t http_err(job_t *j, int e)
{
    switch(e) {
        case LZ_HTTP_OK:          return LZ_FW_OK;
        case LZ_HTTP_CANCELLED:   return LZ_FW_E_CANCELLED;
        case LZ_HTTP_UNREACHABLE: return lz_net_online() ? LZ_FW_E_UNREACHABLE : LZ_FW_E_NO_WIFI;
        case LZ_HTTP_UNTRUSTED:   return LZ_FW_E_UNTRUSTED;
        case LZ_HTTP_LOST:        return lz_net_online() ? LZ_FW_E_LOST : LZ_FW_E_NO_WIFI;
        case LZ_HTTP_STATUS:
            if(!j->why[0]) snprintf(j->why, sizeof j->why, "http %d", j->http.status);
            return LZ_FW_E_SERVER;
        default:                  return fail(j, LZ_FW_E_SERVER, "answer not understood");
    }
}

static bool again(int e) { return e == LZ_HTTP_LOST || e == LZ_HTTP_UNREACHABLE; }

static void job_wait(job_t *j, int tries)
{
    for(uint32_t ms = 1000u << tries; ms && !j->cancel; ms -= 200) lz_port_sleep(200);
}

static lz_fw_err_t run_check(job_t *j)
{
    int n = 0, got = 0, e = LZ_HTTP_LOST;
    for(int t = 0; t < 3 && again(e); t++) {
        if(t) job_wait(j, t - 1);
        n = 0;
        e = lz_http_get(&j->http, manifest_url(), 0, &j->cancel);
        while(!e && n < (int)sizeof j->file &&
              (e = lz_http_read(&j->http, (uint8_t *)j->file + n, (int)sizeof j->file - n, &got)) == 0 && got) n += got;
        lz_http_close(&j->http);
    }
    if(e == LZ_HTTP_STATUS && j->http.status == 404) return LZ_FW_E_NONE;
    if(e) return http_err(j, e);
    if(n > LZ_FW_MAX_FILE) return fail(j, LZ_FW_E_MANIFEST, "too large");
    lz_fw_err_t err = lz_fw_open(j->file, n, keys(), &j->m);
    return err ? fail(j, err, j->m.error) : LZ_FW_OK;
}

/* esp_image_header_t, one segment header, esp_app_desc_t */
bool lz_fw_image_ok(const uint8_t *p, int n)
{
    static const uint8_t APP[4] = { 0x32, 0x54, 0xCD, 0xAB };
    return n >= 288 && p[0] == 0xE9 && p[1] >= 1 && p[1] <= 16 &&
           p[12] == 9 && p[13] == 0 &&          /* ESP32-S3 */
           p[23] == 1 &&                        /* a SHA-256 at its end, for the bootloader */
           memcmp(p + 32, APP, 4) == 0;
}

/* From the server into the slot, starting at *have, which is always a whole sector. */
static int pull(job_t *j, uint32_t *have, lz_fw_err_t *err)
{
    uint32_t size = j->m.size_bytes;
    int e = lz_http_get(&j->http, j->m.firmware_url, *have, &j->cancel);
    if(e) return e;
    if(j->http.total >= 0 && j->http.total != (int64_t)size) {
        *err = fail(j, LZ_FW_E_DAMAGED, "size differs from the manifest");
        return 0;
    }
    j->done = *have = j->http.start;            /* 0 when Range is not supported */
    while(*have < size) {
        int want = size - *have < LZ_FW_SECTOR ? (int)(size - *have) : LZ_FW_SECTOR, got;
        e = lz_http_read(&j->http, j->sec, want, &got);
        if(e || got < want) return e ? e : LZ_HTTP_LOST;
        if(j->cancel) return LZ_HTTP_CANCELLED;
        if(*have == 0 && !lz_fw_image_ok(j->sec, want)) { *err = LZ_FW_E_IMAGE; return 0; }
        memset(j->sec + want, 0xFF, (size_t)(LZ_FW_SECTOR - want));
        if(!lz_fw_slot_erase(*have) || !lz_fw_slot_write(*have, j->sec, LZ_FW_SECTOR)) {
            *err = fail(j, LZ_FW_E_FLASH, "write failed");
            return 0;
        }
        j->done = *have += (uint32_t)want;
        lz_port_sleep(PAUSE_MS);
    }
    return LZ_HTTP_OK;
}

static lz_fw_err_t download(job_t *j)
{
    uint32_t have = 0;
    for(int tries = 0; ; ) {
        uint32_t was = have;
        lz_fw_err_t err = LZ_FW_OK;
        int e = pull(j, &have, &err);
        lz_http_close(&j->http);
        if(err || !e) return err;
        if(!again(e)) return http_err(j, e);
        if(have > was) tries = 0;
        if(++tries >= TRIES) return http_err(j, e);
        job_wait(j, tries - 1);
        if(j->cancel) return LZ_FW_E_CANCELLED;
    }
}

static lz_fw_err_t verify(job_t *j)
{
    uint8_t want[32], is[32];
    if(!lz_as_unhex(j->m.sha256, want, 32)) return LZ_FW_E_MANIFEST;
    j->done = 0;
    j->phase = LZ_FW_VERIFY;
    lz_sha256_ctx c;
    lz_sha256_init(&c);
    for(uint32_t at = 0; at < j->m.size_bytes; ) {
        uint32_t n = j->m.size_bytes - at < LZ_FW_SECTOR ? j->m.size_bytes - at : LZ_FW_SECTOR;
        if(j->cancel) return LZ_FW_E_CANCELLED;
        if(!lz_fw_slot_read(at, j->sec, (int)n)) return fail(j, LZ_FW_E_FLASH, "read failed");
        if(at == 0 && !lz_fw_image_ok(j->sec, (int)n)) return LZ_FW_E_DAMAGED;
        lz_sha256_update(&c, j->sec, n);
        j->done = at += n;
        lz_port_sleep(1);
    }
    lz_sha256_final(&c, is);
    return memcmp(is, want, 32) == 0 ? LZ_FW_OK : fail(j, LZ_FW_E_DAMAGED, "hash differs");
}

static lz_fw_err_t run_install(job_t *j)
{
    if(j->m.size_bytes > lz_fw_slot_size()) return LZ_FW_E_SIZE;
    lz_fw_err_t e = download(j);
    if(!e) e = verify(j);
    if(e) return e;
    if(j->cancel) return LZ_FW_E_CANCELLED;
    if(!lz_fw_slot_switch()) return fail(j, LZ_FW_E_FLASH, "switch refused");
    lz_fw_note_save(j->m.version);      /* only for the message after the restart */
    return LZ_FW_OK;
}

static void job_main(void *arg)
{
    job_t *j = arg;
    j->err = j->install ? run_install(j) : run_check(j);
    lz_port_stats(&j->stack_left, &j->heap_min);
    __atomic_store_n(&j->finished, true, __ATOMIC_RELEASE);
}

/* ===== on the UI task ===== */

bool lz_fw_set_up(void) { return lz_as_keys_ok(keys()) && manifest_url()[0]; }

bool lz_fw_running(void) { return g_job != NULL; }
bool lz_fw_pending(void) { return !g_boot.over && lz_fw_boot_state() == LZ_FW_BOOT_PENDING; }

static lz_fw_err_t start(bool install)
{
    if(!lz_fw_set_up()) return LZ_FW_E_NO_KEY;
    if(lz_fw_pending()) return LZ_FW_E_PENDING;
    if(lz_wifi_status() != LZ_WIFI_CONNECTED) return LZ_FW_E_NO_WIFI;
    if(lz_as_busy()) return LZ_FW_E_BUSY;
    if(install) {
        for(int i = g_power.n; i < 3; i++) lz_fw_watch_power();
        if(lz_fw_power_low(g_power.pct, g_power.usb, g_power.n)) return LZ_FW_E_BATTERY;
    }
    if(!lz_port_memory_ok()) return LZ_FW_E_MEMORY;
    job_t *j = calloc(1, sizeof *j);
    if(!j) return LZ_FW_E_MEMORY;
    j->install = install;
    j->phase = install ? LZ_FW_DOWNLOAD : LZ_FW_CHECK;
    if(install) j->m = g_found;
    if(!lz_port_run(job_main, j)) { free(j); return LZ_FW_E_MEMORY; }
    g_job = j;
    return LZ_FW_OK;
}

void lz_fw_enter(void)
{
    if(g_job || g_restart || lz_tick_ms() - g_end_ms < OLD_MS) return;
    memset(&g_found, 0, sizeof g_found);
    g_newest = false;
    g_err = LZ_FW_OK;
}

bool lz_fw_check(void)
{
    if(g_job || g_restart) return false;
    g_newest = false;
    g_err = start(false);
    return g_err == LZ_FW_OK;
}

bool lz_fw_install(void)
{
    if(g_job || g_restart || !g_found.valid) return false;
    g_err = start(true);
    if(!g_err) lz_dbg_log(LZ_DBG_SYS, NULL, "update: get %s, %lu bytes", g_found.version, (unsigned long)g_found.size_bytes);
    return g_err == LZ_FW_OK;
}

void lz_fw_cancel(void) { if(g_job) g_job->cancel = true; }

/* what a check brought */
static lz_fw_err_t look_at(const lz_ota_manifest_t *m)
{
    /* the version first: an old manifest for another board is no trouble */
    if(lz_as_version_cmp(m->version, this_number()) <= 0) { g_newest = true; return LZ_FW_OK; }
    if(m->min_version[0] && lz_as_version_cmp(this_number(), m->min_version) < 0) return LZ_FW_E_STEP;
    if(strncmp(m->firmware_url, "https://", 8) != 0 && strncmp(manifest_url(), "https://", 8) == 0) return LZ_FW_E_MANIFEST;
    if(m->size_bytes > lz_fw_slot_size()) return LZ_FW_E_SIZE;
    g_found = *m;
    return LZ_FW_OK;
}

bool lz_fw_poll(void)
{
    static int last;
    job_t *j = g_job;
    if(!j) return false;
    if(!__atomic_load_n(&j->finished, __ATOMIC_ACQUIRE)) {
        bool changed = j->phase != last;
        last = j->phase;
        return changed;
    }
    g_job = NULL;
    last = 0;
    g_err = j->err;
    g_end_ms = lz_tick_ms();
    if(!j->install) {
        /* a check that failed says nothing about what an earlier one found */
        if(!g_err) { memset(&g_found, 0, sizeof g_found); g_err = look_at(&j->m); }
    } else if(!g_err) {
        g_restart = true;
        g_news_title = "Update installed";
        g_news_text = "Restart to use it: Settings, Software update.";
    } else if(g_err != LZ_FW_E_CANCELLED) {
        g_news_title = "Update stopped";
        g_news_text = lz_fw_error_title(g_err);
        /* the file is not what was signed, or not there: look again, there may be another one */
        if(g_err == LZ_FW_E_DAMAGED || g_err == LZ_FW_E_IMAGE || g_err == LZ_FW_E_SERVER) memset(&g_found, 0, sizeof g_found);
    }
    if(g_err == LZ_FW_E_CANCELLED) g_err = LZ_FW_OK;
    lz_dbg_log(g_err ? LZ_DBG_ERR : LZ_DBG_SYS, NULL, "update: %s: %s%s%s", j->install ? "install" : "check",
               j->err ? lz_fw_error_title(j->err) : g_err ? lz_fw_error_title(g_err) : "ok", j->why[0] ? " - " : "", j->why);
    lz_dbg_log(LZ_DBG_MEM, NULL, "update: task stack left %lu, internal heap low %lu",
               (unsigned long)j->stack_left, (unsigned long)j->heap_min);
    free(j);
    return true;
}

lz_fw_phase_t lz_fw_phase(void)
{
#ifdef LZ_TARGET_SIM
    if(g_sim_phase >= 0) return (lz_fw_phase_t)g_sim_phase;
#endif
    return g_job ? (lz_fw_phase_t)g_job->phase : g_restart ? LZ_FW_RESTART : LZ_FW_IDLE;
}

int lz_fw_percent(void)
{
#ifdef LZ_TARGET_SIM
    if(g_sim_phase >= 0) return g_sim_percent;
#endif
    return g_job && g_job->install ? (int)((uint64_t)g_job->done * 100 / g_job->m.size_bytes) : 0;
}

bool lz_fw_cancelling(void) { return g_job && g_job->cancel; }
const lz_ota_manifest_t *lz_fw_update(void) { return g_found.valid ? &g_found : NULL; }
bool lz_fw_newest(void) { return g_newest; }
lz_fw_err_t lz_fw_error(void) { return g_err; }

/* ---- power ---- */

void lz_fw_watch_power(void)
{
    lz_sysinfo_t si;
    lz_svc_sysinfo(&si);
    g_power.pct[g_power.at] = (int8_t)(si.battery_pct < 0 ? -1 : si.battery_pct);
    g_power.usb[g_power.at] = si.usb || si.charging;
    g_power.at = (g_power.at + 1) % POWER_N;
    if(g_power.n < POWER_N) g_power.n++;
}

/* One reading can be far off, so the middle one of several counts. A battery that cannot
 * be read is no reason to refuse: losing power in the middle does no harm. */
bool lz_fw_power_low(const int8_t *pct, const bool *usb, int n)
{
    int on_usb = 0, known = 0;
    int8_t v[16];
    for(int i = 0; i < n && i < 16; i++) {
        on_usb += usb[i];
        if(pct[i] < 0) continue;
        int k = known++;
        for(; k > 0 && v[k - 1] > pct[i]; k--) v[k] = v[k - 1];
        v[k] = pct[i];
    }
    return known && on_usb * 2 < n && v[known / 2] < POWER_MIN;
}

/* ===== after a restart ===== */

void lz_fw_boot_tick(uint32_t now, bool ready, uint32_t frames)
{
    if(g_boot.over) return;
    int state = lz_fw_boot_state();
    if(!g_boot.begun) {
        g_boot.begun = true;
        lz_ota_health_begin(&g_boot.health, now);
        if(state == LZ_FW_BOOT_PENDING) lz_dbg_log(LZ_DBG_SYS, NULL, "update: %s is on trial", lz_fw_this());
    }
    if(state == LZ_FW_BOOT_PENDING) {
        lz_ota_boot_decision_t d;
        lz_ota_boot_signals_t s = { .pending_verify = true };
        lz_ota_health_tick(&g_boot.health, now, ready, frames, &s);
        lz_ota_boot_decide(&s, &d);
        if(d.action == LZ_OTA_BOOT_ROLLBACK) {
            lz_dbg_log(LZ_DBG_ERR, NULL, "update: %s, going back", d.reason);
            lz_fw_boot_give_up();
        }
        if(d.action != LZ_OTA_BOOT_MARK_VALID || !lz_fw_boot_keep()) return;
        lz_dbg_log(LZ_DBG_SYS, NULL, "update: %s works and stays", lz_fw_this());
    } else if(!ready) return;
    g_boot.over = true;

    char to[24];
    if(!lz_fw_note_load(to, sizeof to)) return;
    lz_fw_note_save("");
    if(lz_as_version_cmp(to, this_number()) == 0) {
        g_news_title = "Software updated";
        g_news_text = "This is now " LZ_OS_VERSION ".";
    } else if(state == LZ_FW_BOOT_FELL_BACK) {
        static char text[160];
        snprintf(text, sizeof text, "The new version did not start properly or was switched off too early, so %s is back. "
                 "You can try the update again.", lz_fw_this());
        g_news_title = "Update taken back";
        g_news_text = text;
        lz_dbg_log(LZ_DBG_ERR, NULL, "update: %s was taken back", to);
    }                                   /* else: another version came over USB */
}

bool lz_fw_news(const char **title, const char **text)
{
    if(!g_news_title) return false;
    *title = g_news_title;
    *text = g_news_text;
    g_news_title = NULL;
    return true;
}

/* ===== texts ===== */

static const struct { const char *title, *text; } TEXTS[LZ_FW_E_COUNT] = {
    [LZ_FW_OK]            = { "", "" },
    [LZ_FW_E_CANCELLED]   = { "Cancelled", "Nothing was changed." },
    [LZ_FW_E_NO_KEY]      = { "Not set up yet", "This version cannot get updates over Wi-Fi yet. New versions are installed over USB." },
    [LZ_FW_E_NO_WIFI]     = { "No Wi-Fi", "Connect to Wi-Fi to get updates." },
    [LZ_FW_E_BATTERY]     = { "Battery is low", "Charge it to 30%, or connect USB power, then try again." },
    [LZ_FW_E_BUSY]        = { "Something is still running", "Close the app or wait for the App Store, then try again." },
    [LZ_FW_E_PENDING]     = { "Just updated", "This version is still being checked. Try again in a minute." },
    [LZ_FW_E_MEMORY]      = { "Not enough memory", "Restart the device, then try again." },
    [LZ_FW_E_UNREACHABLE] = { "Can't reach the server", "Wi-Fi is on, but the server does not answer. Try again later." },
    [LZ_FW_E_UNTRUSTED]   = { "Connection not safe", "This Wi-Fi may be changing the connection. Sign in to it, or use another one." },
    [LZ_FW_E_SERVER]      = { "The server has a problem", "It did not send the file. Check again later." },
    [LZ_FW_E_NONE]        = { "No updates yet", "Nothing has been published so far." },
    [LZ_FW_E_LOST]        = { "Connection lost", "Nothing was changed. Try again closer to the Wi-Fi." },
    [LZ_FW_E_SIGNATURE]   = { "Update is not genuine", "It is not signed by the makers of LimitlezzOS, so it was not used." },
    [LZ_FW_E_MANIFEST]    = { "Update can't be read", "This version does not understand it. It may have to be installed over USB." },
    [LZ_FW_E_BOARD]       = { "Not for this device", "The update is for another device, so it was not used." },
    [LZ_FW_E_STEP]        = { "Too far behind", "The newest version can't be installed from this one. Install it over USB." },
    [LZ_FW_E_SIZE]        = { "Update is too large", "It does not fit. It has to be installed over USB." },
    [LZ_FW_E_DAMAGED]     = { "Download is damaged", "It is not what was signed, so it is not used. Check again." },
    [LZ_FW_E_IMAGE]       = { "Not a program for this device", "The file is not used. Nothing was changed." },
    [LZ_FW_E_FLASH]       = { "Could not be saved", "The device's memory did not take it. This version stays. Try again." },
};
const char *lz_fw_error_title(lz_fw_err_t e) { return TEXTS[e < LZ_FW_E_COUNT ? e : 0].title; }
const char *lz_fw_error_text(lz_fw_err_t e)  { return TEXTS[e < LZ_FW_E_COUNT ? e : 0].text; }

#ifdef LZ_TARGET_SIM
void lz_fw_sim_reset(void)
{
    memset(&g_found, 0, sizeof g_found);
    memset(&g_power, 0, sizeof g_power);
    memset(&g_boot, 0, sizeof g_boot);
    g_newest = g_restart = false;
    g_err = LZ_FW_OK;
    g_news_title = NULL;
    g_sim_phase = -1;
}

/* a page for a screenshot; `json` = the update that was found */
void lz_fw_sim_state(lz_fw_phase_t phase, int percent, lz_fw_err_t err, bool newest, const char *json)
{
    lz_fw_sim_reset();
    g_sim_phase = phase;
    g_sim_percent = percent;
    g_end_ms = lz_tick_ms();
    g_err = err;
    g_newest = newest;
    if(json) lz_store_ota_manifest_parse(json, &g_found);
}
#endif
