/**
 * The software update without a device (part of `program --selftest`): a made-up server,
 * and two program slots in memory that can lose power at any step (ota_port_sim.c).
 * tests/test_ota.py goes through `program --ota` with a real server and really signed files.
 */
#include "ota_sim.h"
#include "ota_vectors.h"            /* made by tests/test_ota.py --vectors */
#include "services/appstore.h"
#include "services/appstore_port.h"
#include "services/mc_crypto.h"
#include "services/ota.h"
#include "services/ota_boot.h"
#include "services/ota_port.h"
#include "services/wifi.h"
#include "ui/scroller.h"
#include "ui/ui.h"
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fails;
static void check(bool ok, const char *what)
{
    if(!ok) { printf("FAIL: update: %s\n", what); g_fails++; }
}

/* ===== the server ===== */

static uint8_t g_image[OTA_IMAGE_BYTES];
static struct {
    const char *manifest;
    int  manifest_n;
    int  drop_after;        /* hangs up after so many bytes of the image, every time; 0 = never */
    int  spoil;             /* this byte of the image arrives wrong; -1 = none */
    int  longer;            /* the image has so many bytes more */
    bool no_range, gone, web_page, missing, silent;
    int  cancel_at;         /* somebody presses Cancel once this much of the image was sent */
    int  asked;             /* requests for the image */
    char request[700], head[300];
    int  request_n, head_n, head_pos, pos, end;
    bool image;
} W;

static void *web_open(const char *host, uint16_t port, bool tls, int *result)
{
    (void)host; (void)port;
    *result = LZ_NET_UNREACHABLE;
    if(W.gone || !tls) return NULL;             /* all of it goes over https */
    W.request_n = W.head_n = W.head_pos = 0;
    *result = LZ_NET_OK;
    return &W;
}

static bool web_send(void *net, const char *data, int len)
{
    (void)net;
    if(W.request_n + len >= (int)sizeof W.request) return false;
    memcpy(W.request + W.request_n, data, (size_t)len);
    W.request[W.request_n += len] = 0;
    if(!strstr(W.request, "\r\n\r\n")) return true;
    W.image = strncmp(W.request, "GET /fw.bin ", 12) == 0;
    int all = W.image ? OTA_IMAGE_BYTES + W.longer : W.manifest_n;
    const char *range = strstr(W.request, "Range: bytes=");
    W.pos = range && !W.no_range ? atoi(range + 13) : 0;
    W.end = all;
    if(W.image) {
        W.asked++;
        if(W.drop_after && W.pos + W.drop_after < all) W.end = W.pos + W.drop_after;
    }
    if(W.missing) W.end = W.pos;
    W.head_n = W.missing ? snprintf(W.head, sizeof W.head, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n")
             : W.pos ? snprintf(W.head, sizeof W.head, "HTTP/1.1 206 OK\r\nContent-Range: bytes %d-%d/%d\r\nContent-Length: %d\r\n\r\n",
                                W.pos, all - 1, all, all - W.pos)
                     : snprintf(W.head, sizeof W.head, "HTTP/1.1 200 OK\r\nContent-Length: %d\r\n\r\n", all);
    return true;
}

static int web_recv(void *net, uint8_t *buf, int cap)
{
    (void)net;
    int n = 0;
    if(W.head_pos < W.head_n) {
        for(; n < cap && W.head_pos < W.head_n; n++) buf[n] = (uint8_t)W.head[W.head_pos++];
        return n;
    }
    for(; n < cap && W.pos < W.end && !(W.image && W.silent); n++, W.pos++) {
        buf[n] = !W.image ? (uint8_t)W.manifest[W.pos] : W.web_page ? '<' : W.pos < OTA_IMAGE_BYTES ? g_image[W.pos] : 0;
        if(W.image && W.pos == W.spoil) buf[n] ^= 1;
    }
    if(W.image && W.silent) { SDL_Delay(1); return LZ_NET_WAIT; }
    if(W.image && W.cancel_at && W.pos >= W.cancel_at) lz_fw_cancel();
    return n;                                   /* 0 = hung up */
}

static const sim_net_t WEB = { web_open, web_send, web_recv };

static void web(const char *manifest)
{
    memset(&W, 0, sizeof W);
    W.manifest = manifest;
    W.manifest_n = (int)strlen(manifest);
    W.spoil = -1;
}

/* the same bytes as in tests/test_ota.py */
static void make_image(void)
{
    static const uint8_t HEAD[36] = { 0xE9, 5, 2, 0x4F, [12] = 9, [23] = 1, [32] = 0x32, 0x54, 0xCD, 0xAB };
    for(int i = 0; i < OTA_IMAGE_BYTES - 32; i++) g_image[i] = i < 36 ? HEAD[i] : (uint8_t)(i * 7 + (i >> 8));
    lz_sha256(g_image, OTA_IMAGE_BYTES - 32, g_image + OTA_IMAGE_BYTES - 32);
}

/* ===== the user ===== */

static int g_pct;
static bool g_usb;
static void power(lz_sysinfo_t *out) { memset(out, 0, sizeof *out); out->battery_pct = g_pct; out->usb = g_usb; }

static lz_fw_err_t wait_job(void)
{
    for(int i = 0; lz_fw_running() && i < 20000; i++) { lz_fw_poll(); SDL_Delay(1); }
    return lz_fw_error();
}

static lz_fw_err_t look(const char *manifest)
{
    web(manifest);
    lz_fw_sim_reset();
    lz_fw_check();
    return wait_job();
}

static lz_fw_err_t install(void)
{
    sim_fw.size[!sim_fw.running] = OTA_IMAGE_BYTES;
    lz_fw_install();
    return wait_job();
}

static int trial(uint32_t ms, bool draws)
{
    int before = sim_fw.restarts;
    lz_fw_sim_reset();
    for(uint32_t t = 0; t <= ms && sim_fw.restarts == before; t += 200) lz_fw_boot_tick(1000 + t, t > 2000, draws && t > 2500 ? 9 : 1);
    return sim_fw.restarts - before;
}

static bool says(const char *title)
{
    const char *t, *x;
    return lz_fw_news(&t, &x) ? title && strcmp(t, title) == 0 : !title;
}

/* ===== */

static void check_tests(void)
{
    static const struct { const char *file; lz_fw_err_t err; bool newest; const char *what; } T[] = {
        { OTA_GOOD,   LZ_FW_OK,         false, "0.8 is newer" },
        { OTA_TEN,    LZ_FW_OK,         false, "0.10 is newer than 0.7" },
        { OTA_SAME,   LZ_FW_OK,         true,  "the same version is not offered" },
        { OTA_SAME0,  LZ_FW_OK,         true,  "0.7.0 is 0.7" },
        { OTA_OLDER,  LZ_FW_OK,         true,  "an older version is not offered" },
        { OTA_BOARD,  LZ_FW_E_BOARD,    false, "another board" },
        { OTA_SCHEMA, LZ_FW_E_MANIFEST, false, "an unknown schema" },
        { OTA_WORDS,  LZ_FW_E_MANIFEST, false, "a version that is no number" },
        { OTA_HTTP,   LZ_FW_E_MANIFEST, false, "firmware over plain http" },
        { OTA_STEP,   LZ_FW_E_STEP,     false, "a version in between is needed" },
        { OTA_LARGE,  LZ_FW_E_SIZE,     false, "larger than the slot" },
        { OTA_LIST,   LZ_FW_E_MANIFEST, false, "signed for something else" },
        { OTA_OTHER,  LZ_FW_E_SIGNATURE, false, "signed by somebody else" },
        { "",         LZ_FW_E_SIGNATURE, false, "an empty file" },
        { "<html>",   LZ_FW_E_SIGNATURE, false, "a web page" },
    };
    for(size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
        lz_fw_err_t e = look(T[i].file);
        check(e == T[i].err && lz_fw_newest() == T[i].newest && (lz_fw_update() != NULL) == (!e && !T[i].newest), T[i].what);
        if(!lz_fw_update()) check(!lz_fw_install() && !lz_fw_running(), "nothing to install then");
    }
    char bad[LZ_FW_MAX_FILE + 1];
    int n = (int)strlen(OTA_GOOD), passed = 0;
    lz_ota_manifest_t m;
    for(int i = 0; i < n; i++) {
        memcpy(bad, OTA_GOOD, (size_t)n);
        bad[i] ^= 1;
        passed += lz_fw_open(bad, n, OTA_PUB, &m) == LZ_FW_OK;
    }
    check(!passed, "no changed byte goes unnoticed");
    check(lz_fw_open(OTA_GOOD, n - 1, OTA_PUB, &m) == LZ_FW_E_SIGNATURE, "nor a missing one");
    check(lz_fw_open(OTA_GOOD, n, OTA_OTHER_PUB " " OTA_PUB, &m) == LZ_FW_OK && m.valid, "either of two keys counts");
    check(!strcmp(m.version, "0.8") && !strcmp(m.notes, "Quicker maps."), "what the manifest says");
    char name[40];
    lz_fw_name(&m, name, sizeof name);
    check(!strcmp(name, "Beta 0.8"), "and what it is called");

    static const char *const ZERO = "0000000000000000000000000000000000000000000000000000000000000000";
    check(lz_fw_open(OTA_GOOD, n, ZERO, &m) == LZ_FW_E_NO_KEY && lz_fw_open(OTA_GOOD, n, "", &m) == LZ_FW_E_NO_KEY, "no key, no update");
    static const char *const V_OK[] = { "0", "1.2", "0.10.3", "9999.9999.9999" }, *const V_BAD[] = { "", ".1", "1.", "1.2.3.4", "1.2b", "v1", "12345", "-1" };
    bool ok = true;
    for(size_t i = 0; i < sizeof V_OK / sizeof V_OK[0]; i++) ok = ok && lz_fw_version_ok(V_OK[i]);
    for(size_t i = 0; i < sizeof V_BAD / sizeof V_BAD[0]; i++) ok = ok && !lz_fw_version_ok(V_BAD[i]);
    check(ok, "version numbers");
}

static void power_tests(void)
{
#define LOW(on, ...) lz_fw_power_low((const int8_t[]){ __VA_ARGS__ }, (const bool[5]){ on, on, on }, 5)
    check(LOW(false, 20, 20, 20, 20, 20) && !LOW(false, 30, 30, 30, 30, 30), "30% is enough");
    check(!LOW(false, 80, 2, 80, 80, 81) && LOW(false, 10, 11, 99, 10, 9), "one wrong reading does not count");
    check(!LOW(true, 5, 5, 5, 5, 5), "USB power is enough");
    check(!LOW(false, -1, -1, -1, -1, -1), "an unknown battery is no reason to refuse");
    check(LOW(false, -1, -1, 12, -1, 13), "but a known low one is");
#undef LOW
    look(OTA_GOOD);
    g_pct = 12;
    check(!lz_fw_install() && lz_fw_error() == LZ_FW_E_BATTERY && !sim_fw.step, "a low battery stops it before anything is written");
    g_usb = true;
    lz_fw_sim_reset();
    look(OTA_GOOD);
    check(install() == LZ_FW_OK, "with USB power it goes on");
    g_pct = 80; g_usb = false;
}

static void install_tests(void)
{
    sim_fw_reset();
    look(OTA_GOOD);
    check(install() == LZ_FW_OK && lz_fw_phase() == LZ_FW_RESTART && says("Update installed"), "a good update is installed");
    check(!memcmp(sim_fw.slot[1], g_image, OTA_IMAGE_BYTES) && !sim_fw.slot[0], "into the other slot only");
    check(!lz_fw_check() && !lz_fw_install(), "then only the restart is left");
    check(sim_fw_boot() == 1 && lz_fw_boot_state() == LZ_FW_BOOT_PENDING, "it starts, on trial");
    lz_fw_sim_reset();
    check(!lz_as_app_opened() && !lz_fw_check() && lz_fw_error() == LZ_FW_E_PENDING, "no app and no next update during the trial");
    check(sim_fw_boot() == 0 && lz_fw_boot_state() == LZ_FW_BOOT_FELL_BACK, "switched off early: the old one is back");
    trial(5000, true);
    check(says("Update taken back") && !sim_fw.note[0], "and says so, once");

    struct { const char *what; int err; } bad[] = {
        { "a damaged byte", LZ_FW_E_DAMAGED }, { "more bytes than were signed", LZ_FW_E_DAMAGED }, { "fewer bytes", LZ_FW_E_DAMAGED },
        { "not a program", LZ_FW_E_IMAGE }, { "the server is gone", LZ_FW_E_UNREACHABLE }, { "flash that takes nothing", LZ_FW_E_FLASH },
        { "it never gets further", LZ_FW_E_LOST }, { "the file is not there", LZ_FW_E_SERVER },
    };
    for(int i = 0; i < (int)(sizeof bad / sizeof bad[0]); i++) {
        sim_fw_reset();
        look(OTA_GOOD);
        if(i == 0) W.spoil = 9000;
        if(i == 1) W.longer = 16;
        if(i == 2) W.longer = -16;
        if(i == 3) W.web_page = true;
        if(i == 4) W.gone = true;
        if(i == 5) sim_fw.full = true;
        if(i == 6) W.drop_after = 1000;
        if(i == 7) W.missing = true;
        check((int)install() == bad[i].err && lz_fw_phase() == LZ_FW_IDLE && says("Update stopped") && sim_fw_boot() == 0 &&
              lz_fw_boot_state() == LZ_FW_BOOT_NORMAL && !sim_fw.note[0], bad[i].what);
    }
    check(!lz_fw_update(), "after a failure like that it looks again first");
    sim_fw_reset();
    look(OTA_GOOD);
    W.drop_after = 5000;
    check(install() == LZ_FW_OK && W.asked == 5, "a connection that breaks: it goes on where it was");
    sim_fw_reset();
    look(OTA_GOOD);
    W.drop_after = 9000;
    W.no_range = true;
    check(install() == LZ_FW_E_LOST && W.asked == 6 && sim_fw_boot() == 0, "a server that always starts over does not keep it busy forever");

    for(int at = 1; at <= OTA_IMAGE_BYTES; at += 4000) {
        sim_fw_reset();
        look(OTA_GOOD);
        W.cancel_at = at;
        check(install() == LZ_FW_OK && lz_fw_phase() == LZ_FW_IDLE && lz_fw_update() && says(NULL) && sim_fw_boot() == 0 &&
              lz_fw_boot_state() == LZ_FW_BOOT_NORMAL, "cancelled: nothing changed");
    }
    W.cancel_at = 0;
    check(lz_as_app_opened() && !lz_fw_check() && lz_fw_error() == LZ_FW_E_BUSY, "not while an app is open");
    lz_as_app_closed();
    lz_fw_check();
    check(!lz_as_app_opened(), "and no app meanwhile");
    wait_job();
}

/* the power goes at every single step, one after the other; then the device is switched on */
static void power_loss_tests(void)
{
    int old = 0, new_ = 0, bricked = 0, steps = 0, second = 0;
    for(long die = 1; ; die++) {
        sim_fw_reset();
        look(OTA_GOOD);
        sim_fw.die_at = die;
        lz_fw_err_t e = install();
        steps = (int)sim_fw.step;
        bool died = sim_fw.dead;
        int slot = sim_fw_boot();
        if(slot < 0) bricked++;
        else if(slot == 0) old++;
        else new_++;
        if(slot == 1) check(!died || lz_fw_boot_state() == LZ_FW_BOOT_PENDING, "a new one is on trial");
        else check(e != LZ_FW_OK && lz_fw_boot_state() == LZ_FW_BOOT_NORMAL, "the old one just runs on");
        if(slot == 0) {                         /* and the next try works */
            look(OTA_GOOD);
            second += install() == LZ_FW_OK && sim_fw_boot() == 1;
        }
        if(!died) break;
    }
    check(!bricked && steps > 20 && old == steps && new_ == 1 && second == old, "power lost at any step: the old version starts, and the update works the next time");

    /* the same with the slots the other way round, coming from a slot 1 that is confirmed */
    for(long die = 1; ; die++) {
        sim_fw_reset();
        look(OTA_GOOD);
        install();
        sim_fw_boot();
        trial(30000, true);
        look(OTA_GOOD);
        sim_fw.step = 0;
        sim_fw.die_at = die;
        install();
        bool died = sim_fw.dead, same = !memcmp(sim_fw.slot[1], g_image, OTA_IMAGE_BYTES);
        int slot = sim_fw_boot();
        check(same && slot == (died ? 1 : 0), "from the second slot to the first one");
        if(!died) break;
        die += 3;                               /* every fourth step, and the last ones below */
        if(die < steps - 3 && die + 4 > steps - 3) die = steps - 4;
    }
}

static void trial_tests(void)
{
    sim_fw_reset();
    look(OTA_GOOD);
    install();
    sim_fw_boot();
    char to[24];
    trial(15000, true);
    check(lz_fw_pending() && says(NULL), "15 s are too short to tell");
    check(!trial(30000, true) && !lz_fw_pending() && lz_fw_boot_state() == LZ_FW_BOOT_NORMAL && !lz_fw_note_load(to, sizeof to), "it runs and draws: it stays");
    check(sim_fw_boot() == 1 && lz_fw_boot_state() == LZ_FW_BOOT_NORMAL, "also after the next start");

    sim_fw_reset();
    look(OTA_GOOD);
    install();
    sim_fw_boot();
    check(trial(700000, false) == 1 && sim_fw_boot() == 0 && lz_fw_boot_state() == LZ_FW_BOOT_FELL_BACK, "it never draws: it goes back by itself");
    trial(5000, true);
    check(says("Update taken back"), "and the old one says so");

    /* the version that the note was for: as this program is 0.7, that is a note for 0.7 */
    lz_fw_note_save("0.7");
    trial(5000, true);
    check(says("Software updated"), "a new version says that it is there");
    sim_fw_reset();
    lz_fw_note_save("0.8");                     /* flashed over USB before the restart */
    trial(5000, true);
    check(says(NULL) && !sim_fw.note[0], "another version over USB is not taken for a failed update");
}

extern uint64_t sim_clock_us;           /* main_sim.c: once set, it only moves in the tests */
extern void sim_clock_set(bool own);

static const char *const ENV[][2] = { { "LZ_OTA_URL", "https://test/m" }, { "LZ_OTA_KEY", OTA_PUB }, { "LZ_STORE_FAST", "1" } };

static void begin(void)
{
    for(int i = 0; i < 3; i++) SDL_setenv(ENV[i][0], ENV[i][1], 1);
    lz_wifi_set_enabled(true);
    lz_wifi_connect("Festival Free", "");
    for(int i = 0; i < 1000 && lz_wifi_status() != LZ_WIFI_CONNECTED; i++) {
        if(sim_clock_us) sim_clock_us += 50000; else SDL_Delay(5);
        lz_wifi_loop();
    }
    lz_set_sysinfo_cb(power);
    g_pct = 80;
    sim_net = &WEB;
    make_image();
}

static void end(bool wifi)
{
    sim_net = NULL;
    lz_set_sysinfo_cb(NULL);
    sim_fw_reset();
    lz_fw_sim_reset();
    lz_wifi_set_enabled(wifi);
#ifdef _WIN32
    for(int i = 0; i < 3; i++) SDL_setenv(ENV[i][0], "", 1);
#else
    for(int i = 0; i < 3; i++) unsetenv(ENV[i][0]);
#endif
}

int ota_selftest(void)
{
    char err[64];
    check(lz_ota_boot_selftest(err, sizeof err), err);
    check(!lz_fw_set_up() && !lz_fw_check() && lz_fw_error() == LZ_FW_E_NO_KEY, "this firmware has no key yet, so it asks nobody");
    bool wifi = lz_wifi_enabled();
    begin();
    lz_wifi_set_enabled(false);
    check(!lz_fw_check() && lz_fw_error() == LZ_FW_E_NO_WIFI, "without Wi-Fi it says so");
    begin();

    check_tests();
    power_tests();
    install_tests();
    power_loss_tests();
    trial_tests();

    end(wifi);
    printf("%s: update: %d failed\n", g_fails ? "FAIL" : "ok", g_fails);
    return g_fails;
}

/* ===== the page, by key, trackball and finger ===== */

static bool on_screen(const lv_obj_t *o, const char *text)
{
    if(lv_obj_has_class(o, &lv_label_class) && strstr(lv_label_get_text(o), text)) return true;
    for(uint32_t i = 0; i < lv_obj_get_child_cnt(o); i++) if(on_screen(lv_obj_get_child(o, (int32_t)i), text)) return true;
    return false;
}
static bool page(const char *text) { return S.view == LZ_V_UPDATE && on_screen(lz_ui_root(), text); }

static void wait_ms(int ms)
{
    for(; ms > 0; ms -= 10) {
        sim_clock_us += 10000;
        lv_timer_handler();
        lz_sc_run();
        lz_svc_ui_poll(LZ_UI_IDLE);
        SDL_Delay(1);                   /* for the job */
    }
}

static bool until(const char *text)
{
    for(int i = 0; i < 200 && !page(text); i++) wait_ms(50);
    return page(text);
}
static void press(void) { wait_ms(600); lz_ui_key(LZ_K_ENTER, 0); wait_ms(20); }

int ota_ui_selftest(void)
{
    g_fails = 0;
    bool real = !sim_clock_us;
    if(real) sim_clock_set(true);
    lz_as_app_closed();                         /* focus_selftest() leaves an app without closing it */
    bool wifi = lz_wifi_enabled();
    lz_fw_sim_reset();
    S.view = LZ_V_HOME; S.nav_depth = 0;
    lz_go_focus(LZ_V_SETTINGS, LZ_SET_UPDATE);
    lz_ui_key(LZ_K_ENTER, 0);
    check(page("Not set up yet") && page("Beta 0.7") && lz_nav_count() == 0, "without a key the page says so and offers nothing");
    lz_back();
    check(S.view == LZ_V_SETTINGS && S.focus == LZ_SET_UPDATE, "Back leaves it");

    begin();
    sim_fw_reset();
    web(OTA_SAME);
    lz_ui_key(LZ_K_ENTER, 0);
    check(page("Check now") && lz_nav_count() == 1, "with one it can look");
    press();
    check(until("This is the newest version"), "nothing newer");
    web(OTA_GOOD);
    wait_ms(600);
    lv_event_send(lz_nav_focus_obj(), LV_EVENT_SHORT_CLICKED, NULL);
    check(until("Download and install") && page("Beta 0.8") && page("Quicker maps.") && page("0.0 MB"), "a tap finds the new version");
    lz_ui_key(LZ_K_DOWN, 0);
    check(S.focus == 1, "the trackball reaches what is new");
    lz_ui_key(LZ_K_ENTER, 0);
    check(!lz_fw_running(), "which is only for reading");
    lz_ui_key(LZ_K_UP, 0);

    sim_fw.size[1] = OTA_IMAGE_BYTES;
    W.silent = true;
    press();
    check(page("Downloading 0%") && page("Cancel"), "Enter starts it");
    lz_ui_key(LZ_K_ENTER, 0);
    check(!lz_fw_cancelling(), "a second Enter at once does not cancel it");
    press();
    check(until("Download and install") && !page("Connection lost"), "but later it does");

    W.silent = false;
    press();
    lz_back();
    check(S.view == LZ_V_SETTINGS, "one can leave the page during a download");
    for(int i = 0; i < 200 && lz_fw_phase() != LZ_FW_RESTART; i++) wait_ms(50);
    wait_ms(300);
    check(on_screen(lv_layer_sys(), "Update installed"), "and is told when it is done");
    lz_go(LZ_V_UPDATE);
    check(page("Restart now") && page("leave it on for a minute"), "then it wants a restart");
    int before = sim_fw.restarts;
    lz_ui_key(LZ_K_ENTER, 0);
    check(sim_fw.restarts == before, "not by the press that was meant for Cancel");
    press();
    check(sim_fw.restarts == before + 1, "but by the next one");
    wait_ms(6500);                              /* the note goes */
    S.view = LZ_V_HOME; S.nav_depth = 0;
    lz_rebuild();
    end(wifi);
    if(real) sim_clock_set(false);
    printf("%s: update page: %d failed\n", g_fails ? "FAIL" : "ok", g_fails);
    return g_fails;
}

/* ---- program --ota check|install : no window, for tests/test_ota.py ----
 * LZ_OTA_URL, LZ_OTA_KEY   as in src/services/ota_key.h
 * LZ_OTA_CANCEL=n          cancel at n percent
 */
int ota_cli(int argc, char **argv)
{
    sim_fw_reset();
    lz_wifi_set_enabled(true);
    lz_wifi_connect("Festival Free", "");
    while(lz_wifi_status() != LZ_WIFI_CONNECTED) { SDL_Delay(5); lz_wifi_loop(); }
    lz_fw_check();
    lz_fw_err_t e = wait_job();
    const lz_ota_manifest_t *m = lz_fw_update();
    if(e) { printf("error %d %s\n", e, lz_fw_error_title(e)); return 1; }
    if(!m) { printf("newest\n"); return 0; }
    char name[48];
    lz_fw_name(m, name, sizeof name);
    printf("found %s, %lu bytes: %s\n", name, (unsigned long)m->size_bytes, m->notes);
    if(argc < 1 || strcmp(argv[0], "install") != 0) return 0;
    int n = (int)m->size_bytes, cancel = getenv("LZ_OTA_CANCEL") ? atoi(getenv("LZ_OTA_CANCEL")) : -1;
    sim_fw.size[1] = n;
    lz_fw_install();
    while(lz_fw_running()) {
        if(cancel >= 0 && lz_fw_percent() >= cancel) lz_fw_cancel();
        lz_fw_poll();
        SDL_Delay(1);
    }
    e = lz_fw_error();
    int slot = sim_fw_boot();
    if(e) printf("error %d %s, starts from %d\n", e, lz_fw_error_title(e), slot);
    else if(slot == 0) printf("cancelled, starts from 0\n");
    else {
        uint8_t sum[32];
        lz_sha256(sim_fw.slot[1], (size_t)n, sum);
        printf("installed, starts from %d: ", slot);
        for(int i = 0; i < 32; i++) printf("%02x", sum[i]);
        printf("\n");
    }
    return e != 0;
}
