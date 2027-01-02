/**
 * Serial command console for the T-Deck (USB CDC).
 *
 * A line-oriented control + diagnostics shell: type `help` over the serial
 * monitor. Lets you drive and inspect the OS without touching the keyboard —
 * set the clock/timezone, flip networks, send a mesh message, list heard
 * nodes, watch radio airtime, and (Stage 2) inspect the Meshtastic/MeshCore
 * time-division schedule. Doubles as the hardware test harness.
 */
#ifdef LZ_TARGET_TDECK

#include <Arduino.h>
#include "services/mt_channels.h"
#include "services/mt_preset.h"
#include "services/emergency_guard.h"
#include "services/mesh.h"
#include "services/appstore.h"
#include "services/feedback.h"
#include "services/power_policy.h"
#include "services/ota.h"
#include "services/ota_boot.h"
#include "services/ota_port.h"
#include "services/wifi.h"
#include "services/debug_trace.h"
#include "services/cold_mem.h"
#include "services/card_copy.h"
#include "services/debug_mirror.h"
#include "ui/scroller.h"
#include "ui/ui.h"
#include "ui/pix/lz_pix.h"
#include "ui/perf/lz_perf.h"
#include "sd_bus.h"
#include "loop_watchdog.h"

/* TDM / radio-profile hooks (implemented in backend_sx1262.cpp). Declared weak
 * so the console links even on builds without the scheduler. */
extern "C" void lz_backend_set_networks(bool mt, bool mc) __attribute__((weak));
extern "C" void lz_backend_set_airtime(int mode)          __attribute__((weak));
extern "C" void lz_backend_set_mc_path(int mode)          __attribute__((weak));
extern "C" int  lz_backend_tdm_info(char *buf, int n)     __attribute__((weak));
extern "C" void lz_backend_rf_front(int ocp_ma, int boost) __attribute__((weak));
extern "C" int  lz_backend_rf_dump(char *buf, int n) __attribute__((weak));
extern "C" void lz_backend_rf_wake(bool on) __attribute__((weak));
extern "C" void lz_backend_rf_slots(bool on)              __attribute__((weak));
extern "C" void lz_backend_rf_repay(int pct)              __attribute__((weak));
extern "C" void lz_backend_rf_ndet(float sym)             __attribute__((weak));
extern "C" void lz_backend_rf_relearn(void)               __attribute__((weak));
extern "C" void lz_backend_rf_crash(void)                 __attribute__((weak));
extern "C" void lz_backend_rf_cad(bool on)                __attribute__((weak));
extern "C" bool lz_backend_rf_agc(bool on)                __attribute__((weak));
extern "C" bool lz_backend_rf_agc_now(void)               __attribute__((weak));
extern "C" int  lz_backend_rf_peek(char *buf, int n)      __attribute__((weak));
extern "C" void lz_backend_rf_reset(void)                 __attribute__((weak));
extern "C" bool lz_backend_mc_tune(float freq, float bw, int sf, int cr, int sync, char *why, int n) __attribute__((weak));
extern "C" int  lz_backend_mc_id(char *buf, int n)        __attribute__((weak));
extern "C" bool lz_backend_mc_advert_now(bool flood)      __attribute__((weak));
extern "C" bool lz_backend_mc_send_public(const char *text) __attribute__((weak));
extern "C" bool lz_backend_mc_dm(const char *name, const char *text) __attribute__((weak));
extern "C" int  lz_backend_mc_peers(char *buf, int n)     __attribute__((weak));
extern "C" bool lz_backend_mc_login(const char *name, const char *password) __attribute__((weak));
extern "C" bool lz_backend_mc_cli(const char *name, const char *command)    __attribute__((weak));
extern "C" int  lz_backend_mc_sessions(char *buf, int n)                    __attribute__((weak));
extern "C" int  lz_backend_mc_selftest(char *buf, int n)  __attribute__((weak));
extern "C" int  lz_mtc_selftest(char *buf, int n)         __attribute__((weak));
extern "C" int  lz_mtc_ble_status(char *buf, int n)       __attribute__((weak));
extern "C" int  lz_mtc_ble_selftest(char *buf, int n)     __attribute__((weak));
extern "C" void lz_touch_set_transform(int swap, int invx, int invy) __attribute__((weak));
extern "C" void lz_touch_set_debug(bool on)               __attribute__((weak));
extern "C" int  lz_touch_info(char *buf, int n)           __attribute__((weak));
extern "C" int  lz_input_cmd(const char *args, char *buf, int n) __attribute__((weak));
extern "C" int  lz_mtpki_selftest(char *buf, int n)       __attribute__((weak));
extern "C" void lz_backend_set_rxlog(bool on)             __attribute__((weak));
extern "C" bool lz_backend_rxlog_enabled(void)            __attribute__((weak));
extern "C" void lz_batt_log_print(void)                  __attribute__((weak));
extern "C" bool lz_backlight_test(int level)              __attribute__((weak));
extern "C" int  lz_disp_perf(char *buf, int n)            __attribute__((weak));
extern "C" int  lz_disp_cmd(const char *args, char *buf, int n) __attribute__((weak));

#define TYPED_MAX 159
static char     g_line[LZ_CARD_LINE];    /* a '@' line can hold a path; a typed one ends at TYPED_MAX */
static uint16_t g_len;
static lz_emergency_guard_t g_emergency_guard;

static void cmd_feedback(char *args);   /* cmd_app's "notify test" echoes feedback status */
static void ota_print_decision(const lz_ota_boot_signals_t *s);  /* defined below cmd_ota */

static void prompt(void) { Serial.print("\nlz> "); }

/* Each command in a function of its own. Built into dispatch(), the buffers of all of
 * them lay below every single one: 1.7 KB of the 8 KB of stack that the main loop has. */
#define COMMAND static __attribute__((noinline)) void

COMMAND cmd_help(void)
{
    Serial.println(F(
        "commands:\n"
        "  help                 this list\n"
        "  time                 show clock, date, timezone, DST\n"
        "  settime Y-M-D H:M    set the clock (local wall time)\n"
        "  tz                   list timezones\n"
        "  tz <name|abbr|idx>   set timezone (e.g. tz Eastern, tz PST, tz 3)\n"
        "  net                  show network enable state\n"
        "  scroll [new|old]     how a moving list is drawn: compositor or LVGL\n"
        "  scrolltest [old|new|jump] [s] [px]  scroll the open list by itself, print fps + breakdown\n"
        "  perf                 display refresh rate + render/flush time (resets)\n"
        "  perf frame [off]     where a frame's time goes, stage by stage: call, scroll, call again\n"
        "  perf empty [n]       redraw times with parts of the drawing left out\n"
        "  disp                 how the picture is sent, timing, longest bus hold\n"
        "  disp send paced|fast|old  in step with the panel, at full speed, or without the display task\n"
        "  disp tear paced|fast [s]  test picture: two colours in one refresh = a tear (flickers)\n"
        "  disp guard [s]       test: selects radio and SD at the wrong moment; pixels must not reach them\n"
        "  disp swap cpu|panel  who swaps the two bytes of a pixel; wrong colours = the panel does not\n"
        "  disp line <ns>       time the panel takes per line, 49000 by default; kept over a restart\n"
        "  disp strobe [s]      the same by eye: roll the ball until the strip's edges stand still, click = keep\n"
        "  disp lock on|off     finds the panel's refresh in its answers and keeps frames away from it; kept over a restart\n"
        "  disp lock place      once, if `disp` says NOT placed: roll the white block between the marks, click = keep\n"
        "  disp read            test: what the panel answers, and what of it follows its refresh (10 s)\n"
        "  disp mode direct|whole|scan  how a screen change is sent (until reboot)\n"
        "  pix [on|c|off]       fast pixel routines: vector, plain C, or LVGL's own\n"
        "  pix stats            time per kind of drawing since the last call\n"
        "  pix test [n]         compare every routine with LVGL's pixels (seconds)\n"
        "  pix bench            cycles per pixel: LVGL, C, vector\n"
        "  net mt|mc on|off     enable/disable a network (drives TDM)\n"
        "  airtime [mt|balanced|mc]  show/set split preference\n"
        "  rf                   show radio profile + TDM schedule\n"
        "  rf hop | rf slots    both networks on: hop fast (default) or fixed 500 ms slots\n"
        "  rf repay <0-100>     time given back to the other network after a packet (25)\n"
        "  rf cad on|off        look for LoRa signals before sending (on)\n"
        "  rf agc on|off        reset the receiver's gain after a minute without packets (off)\n"
        "  rf agc now           test: do that once; `rf` shows how it went\n"
        "  rf peek              test: read packets from the chip while they come in\n"
        "  rf crash             test: reset the radio chip and see it recover\n"
        "  rf ndet <5-10>|auto|relearn  preamble symbols the hop windows have room for (auto)\n"
        "  rf reset             zero the radio counters\n"
        "  rf mc <f> <bw> <sf> <cr> [sync]  tune MeshCore RF, 902-928 MHz (e.g. rf mc 910.525 62.5 7 5)\n"
        "  rf dump              transmit current limit and receive gain, read from the chip\n"
        "  rf ocp 60|140        transmit current limit in mA (until reboot)\n"
        "  rf boost on|off      receive gain (until reboot)\n"
        "  rf wake on|off       test: RadioLib selects the chip without the bus again; refused, 'rf' counts it\n"
        "  mc                   show our MeshCore identity (pubkey)\n"
        "  mc advert [local]    announce me on MeshCore: whole mesh, or neighbors only\n"
        "  mc path [1|2|3]      show/set the bytes each repeater adds to the path of what we send\n"
        "  mc send <text>       send a message on the MeshCore Public channel\n"
        "  mc dm <name> <text>  send a MeshCore direct message (encrypted)\n"
        "  mc peers             list heard MeshCore peers (dm targets)\n"
        "  mc login <name> <pw> log in to a MeshCore repeater/room (remote admin)\n"
        "  mc cmd <name> <cli>  send a CLI command to a logged-in repeater\n"
        "  mc sessions          list remote-admin logins\n"
        "  mc test              build+verify our advert (proves nodes will accept it)\n"
        "  companion on|off     USB acts as a Meshtastic-app companion radio\n"
        "  companion ble on|off|test  BLE Meshtastic-app companion advertising\n"
        "  companion mc hello|status|nodes|threads|send|dm|test  MeshCore companion v0\n"
        "  companion mc usb on|off|status|test  USB speaks MeshCore MC0\n"
        "  companion test       loopback-verify the companion protocol\n"
        "  feedback status|test  feedback/app-notification diagnostics\n"
        "  app notify test      request a test app notification\n"
        "  app store [refresh|get <id>|cancel]\n"
        "  touch [cal|debug|S X Y]  touch: 'cal' runs on-screen calibration, 'debug' logs taps, 'S X Y' sets transform\n"
        "  touch chip|age|poll|queue  touch controller: settings / how old its reports are / read once per frame / collect all\n"
        "  touch awake on|off   keep the touch chip at full speed for 15 s after a touch (saved)\n"
        "  touch kbd            ask the keyboard whether its program knows the raw mode\n"
        "  feedback             show DND/priority feedback policy\n"
        "  emergency [arm|confirm|cancel]  diagnostic emergency trigger guard\n"
        "  dm status            show pending sent-DM delivery state\n"
        "  dm test|req <sc>|send <sc> <text>   PKI DM: self-test / request a node's key / send a DM\n"
        "  rxlog [on|off]       show/toggle inbound radio decode logging\n"
        "  nodes [test]         list heard nodes / test node DB schema\n"
        "  send <text>          broadcast text on the channel\n"
        "  mt preset [name]     Meshtastic radio preset: list, or change to one\n"
        "  mt slot [n]          its frequency slot, 0 = automatic\n"
        "  mt channel           list the Meshtastic channels\n"
        "  mt channel add <link>   join the channels of a share link (the link is not shown)\n"
        "  mt channel remove <n>   leave channel n, its key is deleted\n"
        "  mt trace <name|!id>  show the path to a Meshtastic device (SENDS ON THE AIR, up to 3 times)\n"
        "  stats                radio TX/RX + airtime utilization\n"
        "  ota state|check|install|cancel|restart   software update over Wi-Fi, as in Settings\n"
        "  ota [status|test]    cached OTA firmware manifest diagnostics\n"
        "  security [status|test|set <pin>|check <pin>|clear <pin>]\n"
        "  wifi [scan|on|off]   wifi status / control\n"
        "  settings [test]      persisted settings schema diagnostics\n"
        "  ota boot-policy|boot-test  OTA rollback policy diagnostics\n"
        "  sys                  battery, uptime, memory\n"
        "  sd [reset]           card errors and bus time\n"
        "  sd bench [n|crc|fail]  n x 256 KB in a test file | with spoiled blocks | with a refused one\n"
        "  sd speed 20|10|4     card speed from the next start (default 20, slower after errors)\n"
        "  sd again             start the card again now, as after read errors (one step slower until a restart)\n"
        "  power                battery warning policy and current action\n"
        "  id                   this node's identity\n"
        "  dbg [on|off <cats>]  debug trace (cats: ui input radio perf mem err sys all)\n"
        "  dbg dump|clear       recent debug events | clear them\n"
        "  dbg screen|hud|last  what's on screen | on-screen HUD | events before last reset\n"
        "  batt                 the last battery readings off the cable\n"
        "  bl <1..16>|off       test: backlight by counted pulses, to compare with the slider\n"
        "  hang yes             freeze loop() to test the watchdog (Developer mode)\n"
        "  reboot               restart the device"));
}

COMMAND cmd_time(void)
{
    char d[40], t[16];
    lz_fmt_date(d, sizeof d);
    lz_fmt_now(t, sizeof t);
    int off = lz_svc_tz();
    Serial.printf("%s  %s  %s (UTC%+d:%02d)%s  [%s%s]\n",
                  d, t, lz_svc_tz_abbrev(), off / 60, (off < 0 ? -off : off) % 60,
                  lz_svc_dst_active() ? " DST" : "",
                  lz_svc_time_source_name(), lz_svc_time_kept() ? ", kept over the restart" : "");
}

COMMAND cmd_settime(char *args)
{
    int y, mo, d, h, mi;
    if(args && sscanf(args, "%d-%d-%d %d:%d", &y, &mo, &d, &h, &mi) == 5) {
        lz_svc_set_clock(y, mo, d, h, mi);
        Serial.println("[ok] clock set");
        cmd_time();
    } else {
        Serial.println("usage: settime 2026-06-13 01:40");
    }
}

COMMAND cmd_tz(char *args)
{
    if(!args || !args[0]) {
        Serial.println("timezones:");
        for(int i = 0; i < lz_tz_count(); i++) Serial.printf("  %2d  %s\n", i, lz_tz_name(i));
        return;
    }
    int idx = -1;
    if(args[0] >= '0' && args[0] <= '9') idx = atoi(args);
    else idx = lz_tz_find(args);
    if(idx < 0 || idx >= lz_tz_count()) { Serial.println("[err] unknown timezone"); return; }
    S.settings.tz_idx = idx;
    lz_tz_apply(idx);
    lz_settings_save();
    lz_rebuild();
    Serial.printf("[ok] timezone = %s\n", lz_tz_name(idx));
    cmd_time();
}

static void apply_networks(void)
{
    if(lz_backend_set_networks) lz_backend_set_networks(S.net_mt, S.net_mc);
    lz_settings_save();
    lz_rebuild();
}

COMMAND cmd_net(char *args)
{
    char which[8] = {0}, state[8] = {0};
    if(args && sscanf(args, "%7s %7s", which, state) == 2) {
        bool on = strcmp(state, "on") == 0;
        if(strcmp(which, "mt") == 0)      S.net_mt = on;
        else if(strcmp(which, "mc") == 0) {
            if(!LZ_MESHCORE_ENABLED) { Serial.println("[err] MeshCore is gated in this build"); return; }
            S.net_mc = on;
        }
        else { Serial.println("usage: net mt|mc on|off"); return; }
        apply_networks();
    }
    Serial.printf("networks: Meshtastic %s, MeshCore %s\n",
                  S.net_mt ? "on" : "off", S.net_mc ? "on" : "off");
}

COMMAND cmd_airtime(char *args)
{
    if(args && args[0]) {
        int mode = -1;
        if(strcmp(args, "mt") == 0 || strcmp(args, "meshtastic") == 0 || strcmp(args, "mt-first") == 0)
            mode = LZ_AIRTIME_MT_FIRST;
        else if(strcmp(args, "balanced") == 0 || strcmp(args, "balance") == 0 || strcmp(args, "50") == 0)
            mode = LZ_AIRTIME_BALANCED;
        else if(strcmp(args, "mc") == 0 || strcmp(args, "meshcore") == 0 || strcmp(args, "mc-first") == 0)
            mode = LZ_AIRTIME_MC_FIRST;
        if(mode < 0) { Serial.println("usage: airtime [mt|balanced|mc]"); return; }
        S.settings.airtime = mode;
        if(lz_backend_set_airtime) lz_backend_set_airtime(mode);
        lz_settings_save();
        lz_rebuild();
        Serial.println("[ok] airtime updated");
    }
    int mt_pct, mc_pct;
    lz_airtime_split_pct(S.settings.airtime, &mt_pct, &mc_pct);
    Serial.printf("airtime: %s  MT %d%% / MC %d%%\n",
                  lz_airtime_mode_label(S.settings.airtime), mt_pct, mc_pct);
}

COMMAND cmd_rf(char *args)
{
    if(args && lz_backend_rf_front && lz_backend_rf_dump) {
        int ocp = !strcmp(args, "ocp 60") ? 60 : !strcmp(args, "ocp 140") ? 140 : -1;
        int boost = !strcmp(args, "boost on") ? 1 : !strcmp(args, "boost off") ? 0 : -1;
        if(ocp > 0 || boost >= 0) {
            lz_backend_rf_front(ocp, boost);
            Serial.println("[ok] set; check with 'rf dump'");
            return;
        }
        if(!strcmp(args, "dump")) {
            char b[200]; lz_backend_rf_dump(b, sizeof b); Serial.println(b);
            return;
        }
    }
    if(args && lz_backend_rf_wake && !strncmp(args, "wake o", 6)) lz_backend_rf_wake(!strcmp(args, "wake on"));
    if(args && args[0] && lz_backend_rf_slots) {
        int pct; float sym;
        if(!strcmp(args, "hop"))        { lz_backend_rf_slots(false); Serial.println("[ok] both networks on: hop"); }
        else if(!strcmp(args, "slots")) { lz_backend_rf_slots(true);  Serial.println("[ok] both networks on: fixed slots"); }
        else if(!strcmp(args, "reset")) { lz_backend_rf_reset(); Serial.println("[ok] radio counters reset"); }
        else if(strcmp(args, "crash") == 0 && lz_backend_rf_crash) { lz_backend_rf_crash(); Serial.println("[ok] radio chip reset; it should be back within seconds"); }
        else if(strcmp(args, "ndet auto") == 0) { lz_backend_rf_ndet(0); Serial.println("[ok] preamble symbols as learned"); }
        else if(strcmp(args, "ndet relearn") == 0 && lz_backend_rf_relearn) { lz_backend_rf_ndet(0); lz_backend_rf_relearn(); Serial.println("[ok] learning again"); }
        else if((strcmp(args, "agc on") == 0 || strcmp(args, "agc off") == 0) && lz_backend_rf_agc) {
            if(lz_backend_rf_agc(args[5] == 'n')) Serial.printf("[ok] gain control reset on a quiet network: %s\n", args + 4);
            else Serial.println("[!!] it failed since the restart: off until the next one");
        }
        else if(strcmp(args, "agc now") == 0 && lz_backend_rf_agc_now) Serial.println(lz_backend_rf_agc_now() ? "[ok] gain control reset within a second, see `rf`" : "[!!] it failed since the restart: off until the next one");
        else if(strcmp(args, "peek") == 0 && lz_backend_rf_peek) { char b[700]; lz_backend_rf_peek(b, sizeof b); Serial.println(b); return; }
        else if((strcmp(args, "cad on") == 0 || strcmp(args, "cad off") == 0) && lz_backend_rf_cad) { lz_backend_rf_cad(args[5] == 'n'); Serial.printf("[ok] LoRa check before sending: %s\n", args + 4); }
        else if(sscanf(args, "ndet %f", &sym) == 1) { lz_backend_rf_ndet(sym); Serial.println("[ok] preamble symbols set (5 to 10)"); }
        else if(sscanf(args, "repay %d", &pct) == 1) { lz_backend_rf_repay(pct); Serial.println("[ok] repayment set"); }
    }
    /* `rf mc <freq> <bw> <sf> <cr> [sync]` live-tunes the MeshCore profile */
    if(args && args[0] && lz_backend_mc_tune) {
        char sub[8] = {0}; float freq = 0, bw = 0; int sf = 0, cr = 0;
        unsigned sync = 0; int got = sscanf(args, "%7s %f %f %d %d %x", sub, &freq, &bw, &sf, &cr, &sync);
        if(got >= 1 && strcmp(sub, "mc") == 0) {
            char why[120];
            if(!lz_backend_mc_tune(freq, bw, sf, cr, got >= 6 ? (int)sync : -1, why, sizeof why)) { Serial.printf("[err] %s\n", why); return; }
            Serial.println("[ok] MeshCore RF tuned");
        }
    }
    if(lz_backend_tdm_info) {
        const int cap = 5000;
        char *buf = (char *)ps_malloc(cap);
        if(!buf) { Serial.println("[err] out of memory"); return; }
        lz_backend_tdm_info(buf, cap);
        Serial.println(buf);
        free(buf);
    } else {
        Serial.println("[--] TDM scheduler not present in this build");
    }
}

COMMAND cmd_mc(char *args)
{
    if(args && (strncmp(args, "advert", 6) == 0 || strncmp(args, "announce", 8) == 0)) {
        bool flood = strstr(args, "local") == NULL;   /* "advert local" = zero-hop */
        if(lz_backend_mc_advert_now && lz_backend_mc_advert_now(flood))
            Serial.printf("[ok] MeshCore %s advert sent\n", flood ? "flood" : "zero-hop");
        else
            Serial.println("[err] advert not sent (radio off?)");
        return;
    }
    if(args && (strcmp(args, "path") == 0 || strncmp(args, "path ", 5) == 0)) {
        int n = args[4] ? atoi(args + 5) : S.settings.mc_path + 1;
        if(n < 1 || n > 3) { Serial.println("usage: mc path [1|2|3]"); return; }
        if(args[4]) {
            S.settings.mc_path = n - 1;
            if(lz_backend_set_mc_path) lz_backend_set_mc_path(n - 1);
            lz_settings_save();
            lz_rebuild();
            Serial.println("[ok] MeshCore path size updated");
        }
        Serial.printf("MeshCore path size: %d byte%s\n", n, n == 1 ? "" : "s");
        return;
    }
    if(args && strcmp(args, "test") == 0) {
        if(lz_backend_mc_selftest) { char b[160]; lz_backend_mc_selftest(b, sizeof b); Serial.println(b); }
        else Serial.println("[--] not present");
        return;
    }
    if(args && strncmp(args, "send ", 5) == 0) {       /* mc send <text> -> Public channel */
        const char *text = args + 5;
        if(lz_backend_mc_send_public && lz_backend_mc_send_public(text))
            Serial.println("[ok] sent on MeshCore Public");
        else
            Serial.println("[err] not sent (MeshCore off / radio down)");
        return;
    }
    if(args && strncmp(args, "dm ", 3) == 0) {         /* mc dm <peer-name> <text> */
        char *p = args + 3; char *sp = strchr(p, ' ');
        if(!sp) { Serial.println("usage: mc dm <peer-name> <text>"); return; }
        *sp = 0; const char *text = sp + 1;
        if(lz_backend_mc_dm && lz_backend_mc_dm(p, text))
            Serial.printf("[ok] DM sent to %s\n", p);
        else
            Serial.println("[err] DM not sent (unknown peer? try 'mc peers')");
        return;
    }
    if(args && strcmp(args, "peers") == 0) {
        if(lz_backend_mc_peers) { char b[700]; lz_backend_mc_peers(b, sizeof b); Serial.print(b); }
        else Serial.println("[--] MeshCore peers not present");
        return;
    }
    if(args && strncmp(args, "login ", 6) == 0) {           /* mc login <peer> <pw> */
        char *p = args + 6; char *sp = strchr(p, ' ');
        if(!sp) { Serial.println("usage: mc login <peer-name> <password>"); return; }
        *sp = 0;
        if(lz_backend_mc_login && lz_backend_mc_login(p, sp + 1))
            Serial.printf("[ok] login sent to %s (watch for '[mc] <peer>> login OK')\n", p);
        else
            Serial.println("[err] login not sent (unknown peer? try 'mc peers')");
        return;
    }
    if(args && strncmp(args, "cmd ", 4) == 0) {             /* mc cmd <peer> <command> */
        char *p = args + 4; char *sp = strchr(p, ' ');
        if(!sp) { Serial.println("usage: mc cmd <peer-name> <command>"); return; }
        *sp = 0;
        if(lz_backend_mc_cli && lz_backend_mc_cli(p, sp + 1))
            Serial.printf("[ok] command sent to %s\n", p);
        else
            Serial.println("[err] command not sent (not logged in? try 'mc login', or 'mc sessions')");
        return;
    }
    if(args && strcmp(args, "sessions") == 0) {
        if(lz_backend_mc_sessions) { char b[300]; lz_backend_mc_sessions(b, sizeof b); Serial.print(b); }
        else Serial.println("[--] not present");
        return;
    }
    if(lz_backend_mc_id) {
        char buf[100]; lz_backend_mc_id(buf, sizeof buf);
        Serial.println(buf);
        Serial.println("(use 'mc advert' to broadcast a self-advert now)");
    } else {
        Serial.println("[--] MeshCore not present in this build");
    }
}

COMMAND cmd_dm(char *args)
{
    if(args && strcmp(args, "test") == 0) {
        if(lz_mtpki_selftest) { char b[160]; lz_mtpki_selftest(b, sizeof b); Serial.println(b); }
        else Serial.println("[--] PKI not present");
        return;
    }
    if(args && strcmp(args, "status") == 0) {
        char b[700];
        lz_svc_delivery_diag(b, sizeof b);
        Serial.print(b);
        return;
    }
    if(args && strncmp(args, "req ", 4) == 0) {           /* dm req <shortcode> */
        lz_node_rt *n = lz_svc_node_by_shortcode(args + 4);
        if(n) { lz_backend_request_nodeinfo(n->num); Serial.printf("[ok] requested NodeInfo from %s\n", n->name); }
        else Serial.println("[err] node not found");
        return;
    }
    if(args && strncmp(args, "send ", 5) == 0) {          /* dm send <shortcode> <text> */
        char *p = args + 5; char *sp = strchr(p, ' ');
        if(!sp) { Serial.println("usage: dm send <shortcode> <text>"); return; }
        *sp = 0; const char *text = sp + 1;
        lz_node_rt *n = lz_svc_node_by_shortcode(p);
        if(!n) { Serial.println("[err] node not found"); return; }
        lz_thread_rt *t = lz_svc_thread_for_node(n);
        uint8_t k[32];
        bool keyed = lz_svc_node_pubkey(n->num, k);
        if(t && lz_svc_send_text(t, text))
            Serial.printf("[ok] DM sent to %s (%s)\n", n->name, keyed ? "PKI" : "PSK fallback - no key yet");
        else Serial.println("[err] send failed");
        return;
    }
    Serial.println("usage: dm status | dm test | dm req <shortcode> | dm send <shortcode> <text>");
}

COMMAND cmd_touch(char *args)
{
    if(args && strcmp(args, "cal") == 0) {
        S.cal_step = 0; lz_go(LZ_V_TOUCHCAL); lz_rebuild();
        Serial.println("[ok] calibration: tap the 3 green dots on the screen");
        return;
    }
    if(args && strcmp(args, "debug") == 0) {
        static bool on = false; on = !on;
        if(lz_touch_set_debug) lz_touch_set_debug(on);
        Serial.printf("[ok] touch debug %s (tap the screen to see coords)\n", on ? "on" : "off");
        return;
    }
    if(args && lz_input_cmd) {
        char b[480];
        if(lz_input_cmd(args, b, sizeof b) > 0) { Serial.print(b); return; }
    }
    int sw, ix, iy;
    if(args && sscanf(args, "%d %d %d", &sw, &ix, &iy) == 3) {
        if(lz_touch_set_transform) lz_touch_set_transform(sw, ix, iy);
        Serial.println("[ok] touch transform set");
    }
    if(lz_touch_info) { char b[120]; lz_touch_info(b, sizeof b); Serial.println(b); }
    else Serial.println("[--] touch not present");
}

COMMAND cmd_emergency(char *args)
{
    uint32_t now = millis();
    if(args && strcmp(args, "arm") == 0) {
        if(lz_emergency_guard_arm(&g_emergency_guard, now, LZ_EMERGENCY_HOLD_MS))
            Serial.println("[ok] emergency guard armed; run 'emergency confirm' within the window");
        else
            Serial.println("[err] emergency guard did not arm");
    } else if(args && strcmp(args, "confirm") == 0) {
        if(lz_emergency_guard_confirm(&g_emergency_guard, now))
            Serial.println("[ok] emergency guard would trigger beacon; SOS TX is not wired yet");
        else
            Serial.println("[err] emergency guard not armed or expired");
    } else if(args && strcmp(args, "cancel") == 0) {
        lz_emergency_guard_reset(&g_emergency_guard);
        Serial.println("[ok] emergency guard cancelled");
    }
    char b[220];
    lz_emergency_guard_diag(&g_emergency_guard, now, b, sizeof b);
    Serial.print(b);
}

COMMAND cmd_companion(char *args)
{
    enum { OUT = 780 };
    static char *b;                      /* not on the stack: the self tests go deep */
    if(!b) b = (char *)lz_cold_calloc(1, OUT);
    if(!b) { Serial.println("[err] out of memory"); return; }
    if(args && strncmp(args, "mc", 2) == 0 && (args[2] == 0 || args[2] == ' ')) {
        char *sub = args + 2;
        while(*sub == ' ') sub++;
        if(strncmp(sub, "usb", 3) == 0 && (sub[3] == 0 || sub[3] == ' ')) {
            char *state = sub + 3;
            while(*state == ' ') state++;
            if(!state[0] || strcmp(state, "status") == 0) {
                lz_mcc_usb_status(b, OUT); Serial.println(b);
                return;
            }
            if(strcmp(state, "test") == 0) {
                lz_mcc_usb_selftest(b, OUT); Serial.println(b);
                return;
            }
            if(strcmp(state, "on") == 0) {
                lz_mcc_usb_set_active(true);
                if(lz_mcc_usb_active()) {
                    Serial.println("[ok] MeshCore MC0 USB companion mode ON");
                    Serial.println("     send 'MC0 1 EXIT' to return to the text console");
                } else {
                    Serial.println("[err] MeshCore MC0 USB companion could not allocate line buffer");
                }
                return;
            }
            if(strcmp(state, "off") == 0) {
                lz_mcc_usb_set_active(false);
                Serial.println("[ok] MeshCore MC0 USB companion mode OFF");
                return;
            }
            Serial.println("usage: companion mc usb on|off|status|test");
            return;
        }
        if(!sub[0] || strcmp(sub, "status") == 0) {
            lz_svc_mc_companion_status(b, OUT); Serial.print(b);
            return;
        }
        if(strcmp(sub, "hello") == 0) {
            lz_svc_mc_companion_hello(b, OUT); Serial.print(b);
            return;
        }
        if(strcmp(sub, "nodes") == 0) {
            lz_svc_mc_companion_nodes(b, OUT); Serial.print(b);
            return;
        }
        if(strcmp(sub, "threads") == 0) {
            lz_svc_mc_companion_threads(b, OUT); Serial.print(b);
            return;
        }
        if(strcmp(sub, "test") == 0) {
            char *h = b, *st = b + 220, *nodes = b + 440, *proto = b + 660;
            lz_svc_mc_companion_hello(h, 220);
            lz_svc_mc_companion_status(st, 220);
            lz_svc_mc_companion_nodes(nodes, 220);
            lz_svc_mc_companion_selftest(proto, 120);
            bool ok = strstr(h, "mccomp: hello") && strstr(st, "mccomp: status") &&
                      strstr(nodes, "mccomp-node:") && strstr(proto, "PASS");
            Serial.printf("MeshCore companion v0 selftest: %s\n", ok ? "PASS" : "FAIL");
            Serial.println(proto);
            return;
        }
        if(strncmp(sub, "send ", 5) == 0) {
            const char *text = sub + 5;
            if(lz_svc_mc_companion_send_public(text))
                Serial.println("[ok] mc companion public send queued");
            else
                Serial.println("[err] mc companion public send failed");
            return;
        }
        if(strncmp(sub, "dm ", 3) == 0) {
            char *p = sub + 3; char *sp = strchr(p, ' ');
            if(!sp) { Serial.println("usage: companion mc dm <peer-name> <text>"); return; }
            *sp = 0; const char *text = sp + 1;
            if(lz_svc_mc_companion_send_dm(p, text))
                Serial.printf("[ok] mc companion DM queued to %s\n", p);
            else
                Serial.println("[err] mc companion DM failed");
            return;
        }
        Serial.println("usage: companion mc hello|status|nodes|threads|send <text>|dm <peer> <text>|test|usb on|off|status|test");
        return;
    }
    if(args && strncmp(args, "ble", 3) == 0) {
        char state[8] = {0};
        if(sscanf(args, "ble %7s", state) == 1) {
            if(strcmp(state, "on") == 0)  { lz_mcc_usb_set_active(false); lz_mtc_ble_set_enabled(true); }
            if(strcmp(state, "off") == 0) lz_mtc_ble_set_enabled(false);
            if(strcmp(state, "test") == 0 && lz_mtc_ble_selftest) {
                lz_mtc_ble_selftest(b, OUT); Serial.println(b);
            }
        }
        if(lz_mtc_ble_status) { lz_mtc_ble_status(b, OUT); Serial.println(b); }
        else Serial.println("[--] BLE companion not present");
        return;
    }
    if(args && strcmp(args, "test") == 0) {
        if(lz_mtc_selftest) { lz_mtc_selftest(b, OUT); Serial.println(b); }
        if(lz_mtc_ble_selftest) { lz_mtc_ble_selftest(b, OUT); Serial.println(b); }
        if(lz_mtc_ble_status) { lz_mtc_ble_status(b, OUT); Serial.println(b); }
        else Serial.println("[--] not present");
        return;
    }
    if(args && strcmp(args, "on") == 0) {
        lz_mcc_usb_set_active(false);
        Serial.println("[ok] companion mode ON - USB now speaks the Meshtastic app protocol");
        Serial.println("     (text console returns after 'companion off' or reboot)");
        lz_mtc_set_active(true);
        return;
    }
    if(args && strcmp(args, "off") == 0) { lz_mtc_set_active(false); Serial.println("[ok] companion mode OFF"); return; }
    Serial.printf("USB companion mode: %s  (on|off|test)\n", lz_mtc_active() ? "ON" : "off");
    if(lz_mtc_ble_status) { lz_mtc_ble_status(b, OUT); Serial.println(b); }
}

COMMAND cmd_app(char *args)
{
    if(args && strcmp(args, "notify test") == 0) {
        lz_svc_feedback_notify("serial-app", "App notification", "SDK notify smoke");
        Serial.println("[ok] app notification requested");
        cmd_feedback((char *)"status");
        return;
    }
    if(!args || !args[0] || strcmp(args, "store") == 0) {
        char b[240];
        lz_as_diag(b, sizeof b);
        Serial.println(b);
        return;
    }
    if(strcmp(args, "store refresh") == 0) {
        Serial.println(lz_as_refresh(S.settings.app_source) ? "[ok] fetching the app list" : "[err] busy, or no Wi-Fi");
        lz_store_follow();
        return;
    }
    if(strncmp(args, "store get ", 10) == 0) {
        const lz_as_app_t *a = lz_as_find(args + 10);
        Serial.println(!a ? "[err] not in the list" : lz_as_install(S.settings.app_source, a) ? "[ok] installing" : "[err] see: app store");
        lz_store_follow();
        return;
    }
    if(strcmp(args, "store cancel") == 0) { lz_as_cancel(); Serial.println("[ok]"); return; }
    Serial.println("usage: app notify test | app store [refresh|get <id>|cancel]");
}

COMMAND cmd_nodes(char *args)
{
    if(args && strcmp(args, "test") == 0) {
        char err[64];
        bool ok = lz_store_nodes_selftest(err, sizeof err);
        Serial.printf("Node DB schema selftest: %s version=%u",
                      ok ? "PASS" : "FAIL", (unsigned)LZ_NODE_DB_SCHEMA_VERSION);
        if(err[0]) Serial.printf(" %s", err);
        Serial.println();
        return;
    }
    const lz_node_rt *nodes;
    int n = lz_svc_nodes(&nodes);
    if(n == 0) { Serial.println("(no nodes heard yet)"); return; }
    Serial.printf("%d node(s):\n", n);
    char ago[12];
    for(int i = 0; i < n; i++) {
        const lz_node_rt *nd = &nodes[i];
        lz_fmt_ago(nd->last_heard, ago, sizeof ago);
        char extra[48] = {0};
        size_t ex = 0;
        if(nd->pos_flags & LZ_NODE_POS_VALID)
            ex += snprintf(extra + ex, sizeof extra - ex, " gps");
        if((nd->telem_flags & LZ_NODE_TEL_VOLT) && ex < sizeof extra)
            ex += snprintf(extra + ex, sizeof extra - ex, " %.2fV",
                           (double)nd->voltage_mv / 1000.0);
        if((nd->telem_flags & LZ_NODE_TEL_TEMP) && ex < sizeof extra)
            ex += snprintf(extra + ex, sizeof extra - ex, " %.1fC",
                           (double)nd->temp_c10 / 10.0);
        Serial.printf("  [%-4s] %-10s %-15s %s SNR %.1f %s%s%s%s\n",
                      nd->shortcode, nd->id, nd->name, nd->net == LZ_NET_MC ? "MC" : "MT",
                      nd->snr, ago, nd->has_key ? " key" : "",
                      nd->contact ? " *contact" : "", extra);
    }
}

COMMAND cmd_send(char *args)
{
    if(!args || !args[0]) { Serial.println("usage: send <text>"); return; }
    lz_thread_rt *t = lz_svc_channel_thread();
    if(t && lz_svc_send_text(t, args)) Serial.println("[ok] sent on channel");
    else Serial.println("[err] send failed");
}

COMMAND cmd_stats(void)
{
    lz_radio_stats_t st;
    lz_svc_radio_stats(&st);
    Serial.printf("radio: TX %u  RX %u  airtime util %.2f%%\n",
                  (unsigned)st.tx_count, (unsigned)st.rx_count, st.util_pct);
}

static void ota_print_state(void)
{
    static const char *const PHASE[] = { "idle", "check", "download", "verify", "restart needed" };
    static const char *const BOOT[] = { "normal", "on trial", "other slot was given up" };
    const lz_ota_manifest_t *m = lz_fw_update();
    Serial.printf("update: this=\"%s\" %s key=%s boot=%s phase=%s percent=%d found=%s newest=%d error=\"%s\"\n",
                  lz_fw_this(), lz_fw_build(), lz_fw_set_up() ? "set" : "none", BOOT[lz_fw_boot_state()], PHASE[lz_fw_phase()], lz_fw_percent(),
                  m ? m->version : "-", lz_fw_newest(), lz_fw_error_title(lz_fw_error()));
}

COMMAND cmd_ota(char *args)
{
    if(args && (!strcmp(args, "check") || !strcmp(args, "install"))) {
        bool ok = args[0] == 'c' ? lz_fw_check() : lz_fw_install();
        lz_update_follow();
        if(ok) Serial.println("[ok] started, see 'ota state'");
        else   Serial.printf("[err] %s\n", lz_fw_error() ? lz_fw_error_title(lz_fw_error()) : "nothing to do: first 'ota check'");
        return;
    }
    if(args && !strcmp(args, "cancel")) { lz_fw_cancel(); Serial.println("[ok] cancelled, if one was running"); return; }
    if(args && !strcmp(args, "restart")) {
        if(lz_fw_phase() == LZ_FW_RESTART) lz_fw_restart();
        Serial.println("[err] no update is waiting for a restart");
        return;
    }
    if(args && !strcmp(args, "state")) { ota_print_state(); return; }
    if(args && strcmp(args, "boot-test") == 0) {
        char err[64];
        bool ok = lz_ota_boot_selftest(err, sizeof err);
        Serial.printf("OTA boot policy selftest: %s", ok ? "PASS" : "FAIL");
        if(err[0]) Serial.printf(" %s", err);
        Serial.println();
        return;
    }
    if(args && strncmp(args, "boot-policy", 11) == 0) {
        char *mode = args + 11;
        while(*mode == ' ') mode++;
        lz_ota_boot_signals_t s = {0};
        if(strcmp(mode, "pending") == 0) {
            s.pending_verify = true;
            s.boot_selftest_passed = true;
        } else if(strcmp(mode, "confirmed") == 0) {
            s.pending_verify = true;
            s.boot_selftest_passed = true;
            s.user_confirmed = true;
        } else if(strcmp(mode, "fault") == 0) {
            s.pending_verify = true;
            s.boot_selftest_passed = true;
            s.critical_fault = true;
        } else if(strcmp(mode, "selftest-fail") == 0) {
            s.pending_verify = true;
        }
        ota_print_decision(&s);
        return;
    }
    if(args && strcmp(args, "test") == 0) {
        char b[160];
        lz_svc_ota_manifest_selftest(b, sizeof b);
        Serial.println(b);
        return;
    }
    if(args && args[0] && strcmp(args, "status") != 0) {
        Serial.println("usage: ota [state|check|install|cancel|restart|status|test|boot-policy ...|boot-test]");
        return;
    }

    lz_ota_manifest_t m;
    lz_svc_ota_manifest_status(&m);
    if(!m.found) {
        Serial.println("ota manifest: no cached manifest");
    } else if(!m.valid) {
        Serial.printf("ota manifest: invalid source=%s error=\"%s\"\n",
                      m.source, m.error);
    } else {
        Serial.printf("ota manifest: valid version=%s channel=%s board=%s size=%lu source=%s\n",
                      m.version, m.channel, m.board,
                      (unsigned long)m.size_bytes, m.source);
        Serial.printf("firmware: %s\n", m.firmware_url);
    }
    }
COMMAND cmd_security(char *args)
{
    if(args && strcmp(args, "test") == 0) {
        char b[120];
        lz_svc_security_selftest(b, sizeof b);
        Serial.println(b);
        return;
    }
    if(args && strncmp(args, "set ", 4) == 0) {
        char err[64] = {0};
        if(lz_svc_security_set_pin(args + 4, err, sizeof err))
            Serial.println("[ok] device PIN verifier set (data encryption not enabled yet)");
        else
            Serial.printf("[err] %s\n", err[0] ? err : "PIN not set");
        return;
    }
    if(args && strncmp(args, "check ", 6) == 0) {
        Serial.println(lz_svc_security_check_pin(args + 6) ? "[ok] PIN accepted" : "[err] PIN rejected");
        return;
    }
    if(args && strncmp(args, "clear ", 6) == 0) {
        char err[64] = {0};
        if(lz_svc_security_clear_pin(args + 6, err, sizeof err))
            Serial.println("[ok] device PIN verifier cleared");
        else
            Serial.printf("[err] %s\n", err[0] ? err : "PIN not cleared");
        return;
    }
    if(args && args[0] && strcmp(args, "status") != 0) {
        Serial.println("usage: security [status|test|set <pin>|check <pin>|clear <pin>]");
        return;
    }

    lz_security_status_t st;
    lz_svc_security_status(&st);
    if(st.configured && st.valid) {
        Serial.printf("security: PIN set rounds=%lu salt=%s encrypted-store=not-enabled\n",
                      (unsigned long)st.rounds, st.salt);
    } else if(st.configured && !st.valid) {
        Serial.printf("security: invalid verifier error=\"%s\"\n", st.error);
    } else {
        Serial.printf("security: no device PIN set (%s); encrypted-store=not-enabled\n",
                      st.error[0] ? st.error : "not configured");
    }
}

static void print_wifi_text(const char *text)
{
    if(!text || !text[0]) { Serial.print("(none)"); return; }
    for(int i = 0; i < 32 && text[i]; i++) Serial.write((uint8_t)text[i]);
}

COMMAND cmd_wifi(char *args)
{
    if(args && strcmp(args, "scan") == 0) { if(!lz_wifi_enabled()) lz_wifi_set_enabled(true); else lz_wifi_scan(); Serial.println("[ok] scanning"); return; }
    if(args && strcmp(args, "on") == 0)   { lz_wifi_set_enabled(true);  Serial.println("[ok] wifi on");  return; }
    if(args && strcmp(args, "off") == 0)  { lz_wifi_set_enabled(false); Serial.println("[ok] wifi off"); return; }
    static const char *S_[] = { "off", "idle", "scanning", "connecting", "connected", "failed" };
    int s = lz_wifi_status();
    const char *conn = lz_wifi_connected();
    const char *saved = lz_wifi_saved_ssid();
    const lz_wifi_net *nets; int nn = lz_wifi_results(&nets);
    Serial.print("wifi: ");
    Serial.print((s >= 0 && s <= 5) ? S_[s] : "?");
    if(conn) { Serial.print(" -> "); print_wifi_text(conn); }
    Serial.print("  saved=");
    print_wifi_text(saved);
    Serial.print("  auto-connect=");
    Serial.print(lz_wifi_autoconnect() ? "on" : "off");
    Serial.print("  cred=");
    print_wifi_text(lz_wifi_credential_store());
    Serial.print("  nets=");
    Serial.println(nn);
}

COMMAND cmd_settings(char *args)
{
    if(args && strcmp(args, "test") == 0) {
        char err[64];
        bool ok = lz_store_settings_selftest(err, sizeof err);
        Serial.printf("Settings schema selftest: %s version=%d",
                      ok ? "PASS" : "FAIL", LZ_SETTINGS_SCHEMA_VERSION);
        if(err[0]) Serial.printf(" %s", err);
        Serial.println();
        return;
    }
    Serial.printf("settings: schema=%d mt=%s mc=%s airtime=%s mcpath=%d bright=%d timeout=%d kb=%d tz=%s clock=%s developer=%s\n",
                  LZ_SETTINGS_SCHEMA_VERSION,
                  S.net_mt ? "on" : "off",
                  S.net_mc ? "on" : "off",
                  lz_airtime_mode_label(S.settings.airtime),
                  S.settings.mc_path + 1,
                  S.settings.bright,
                  S.settings.timeout,
                  S.settings.kb_light,
                  lz_svc_tz_abbrev(),
                  S.settings.clock24 ? "24h" : "12h",
                  S.settings.developer ? "on" : "off");
}

COMMAND cmd_feedback(char *args)
{
    if(args && strcmp(args, "test") == 0) {
        char b[120];
        lz_svc_feedback_selftest(b, sizeof b);
        Serial.println(b);
        return;
    }
    /* default/status: notification-service diag + the DND/priority policy matrix */
    char b[760];
    lz_svc_feedback_diag(b, sizeof b);
    Serial.print(b);
    lz_feedback_policy_diag(b, sizeof b);
    Serial.print(b);
}

COMMAND cmd_sys(void)
{
    lz_sysinfo_t si;
    lz_svc_sysinfo(&si);
    Serial.printf("battery: %s%d%% (%.2fV)%s  cpu %dMHz  ram %d/%dKB  up %us\n",
                  si.battery_est ? "~" : "", si.battery_pct, si.battery_v,
                  si.usb ? (si.charging ? " charging" : " USB") : "",
                  si.cpu_mhz, si.ram_used_kb, si.ram_total_kb, (unsigned)si.uptime_s);
    char full[24] = "unknown yet", rate[24] = "unknown yet";
    if(si.battery_full_mv) snprintf(full, sizeof full, "%d mV", si.battery_full_mv);
    if(si.battery_rate) snprintf(rate, sizeof rate, "%d%% an hour", si.battery_rate);
    Serial.printf("this battery: full: %s, charging: %s\n", full, rate);
    Serial.printf("main loop: %u of %u bytes of stack never used\n",
                  (unsigned)uxTaskGetStackHighWaterMark(NULL), (unsigned)getArduinoLoopTaskStackSize());
}

COMMAND cmd_power(void)
{
    lz_sysinfo_t si;
    lz_svc_sysinfo(&si);
    int mv = si.battery_v > 0.0f ? (int)(si.battery_v * 1000.0f + 0.5f) : 0;
    char b[360];
    lz_power_policy_diag(b, sizeof b, si.battery_pct, mv, si.charging, si.usb);
    Serial.print(b);
    }
static void ota_print_decision(const lz_ota_boot_signals_t *s)
{
    lz_ota_boot_decision_t d;
    lz_ota_boot_decide(s, &d);
    Serial.printf("ota boot policy: action=%s apps=%s updates=%s reason=\"%s\"\n",
                  lz_ota_boot_action_name(d.action),
                  d.allow_app_launch ? "allow" : "hold",
                  d.allow_new_update ? "allow" : "hold",
                  d.reason);
}

COMMAND cmd_id(void)
{
    const lz_identity_t *id = lz_svc_identity();
    Serial.printf("identity: %s  \"%s\" (%s)  node !%08x\n",
                  id->id, id->long_name, id->short_name, (unsigned)id->num);
}

static void pix_line(const char *l) { Serial.println(l); }

COMMAND cmd_pix(char *args)
{
    if(!strcmp(args, "on")) lz_pix_set_mode(LZ_PIX_VECTOR);
    else if(!strcmp(args, "c")) lz_pix_set_mode(LZ_PIX_C);
    else if(!strcmp(args, "off")) lz_pix_set_mode(LZ_PIX_LVGL);
    else if(!strcmp(args, "stats")) { lz_pix_stats(pix_line); return; }
    else if(!strcmp(args, "bench")) { lz_pix_bench(pix_line); return; }
    else if(!strncmp(args, "test", 4)) { int n = atoi(args + 4); lz_pix_selftest(n > 0 ? n : 500, pix_line); return; }
    static const char *const M[] = { "off (LVGL)", "plain C", "on (vector)" };
    Serial.printf("pixel routines: %s\n", M[lz_pix_mode()]);
}

COMMAND cmd_perf(char *args)
{
    if(!strncmp(args, "frame", 5)) lz_perf_frame(args + 5 + (args[5] == ' '), pix_line);
    else if(!strncmp(args, "empty", 5)) { int n = atoi(args + 5); lz_perf_empty(n > 0 ? n : 50, pix_line); }
    else if(lz_disp_perf) { char b[220]; lz_disp_perf(b, sizeof b); Serial.print(b); }
    else Serial.println("[--] display perf not present");
}

COMMAND cmd_disp(char *args)
{
    if(lz_disp_cmd) { char b[960]; lz_disp_cmd(args, b, sizeof b); Serial.print(b); }
    else Serial.println("[--] display modes not present");
}

static void dispatch(char *line)
{
    while(*line == ' ') line++;
    if(!*line) return;
    char *args = strchr(line, ' ');
    if(args) { *args++ = 0; while(*args == ' ') args++; }
    else args = (char *)"";          /* no args: point at "" (never NULL) */

    if(!strcmp(line, "help") || !strcmp(line, "?")) cmd_help();
    else if(!strcmp(line, "time"))    cmd_time();
    else if(!strcmp(line, "settime")) cmd_settime(args);
    else if(!strcmp(line, "tz"))      cmd_tz(args);
    else if(!strcmp(line, "net"))     cmd_net(args);
    else if(!strcmp(line, "perf"))    cmd_perf(args);
    else if(!strcmp(line, "disp"))    cmd_disp(args);
    else if(!strcmp(line, "scroll") || !strcmp(line, "scrolltest")) {
        char b[60];
        snprintf(b, sizeof b, "%s %s", line, args);
        lz_sc_command(b);
    }
    else if(!strcmp(line, "pix"))     cmd_pix(args);
    else if(!strcmp(line, "airtime")) cmd_airtime(args);
    else if(!strcmp(line, "rf"))      cmd_rf(args);
    else if(!strcmp(line, "mc"))      cmd_mc(args);
    else if(!strcmp(line, "mt")) {
        if(!lz_mt_radio_command(args, S.net_mt && S.net_mc ? S.settings.airtime : -1, pix_line)) lz_chan_command(args, pix_line);
    }
    else if(!strcmp(line, "companion")) cmd_companion(args);
    else if(!strcmp(line, "feedback")) cmd_feedback(args);
    else if(!strcmp(line, "app"))     cmd_app(args);
    else if(!strcmp(line, "touch"))   cmd_touch(args);
    else if(!strcmp(line, "emergency")) cmd_emergency(args);
    else if(!strcmp(line, "dm"))      cmd_dm(args);
    else if(!strcmp(line, "rxlog")) {
        if(!args || !args[0]) {
            if(lz_backend_rxlog_enabled)
                Serial.printf("rx logging: %s\n", lz_backend_rxlog_enabled() ? "on" : "off");
            else
                Serial.println("rx logging: unavailable");
        } else if(!strcmp(args, "on") || !strcmp(args, "off")) {
            bool on = !strcmp(args, "on");
            if(lz_backend_set_rxlog) lz_backend_set_rxlog(on);
            Serial.printf("[ok] rx logging %s\n", on ? "on" : "off");
        } else {
            Serial.println("usage: rxlog [on|off]");
        }
    }
    else if(!strcmp(line, "nodes"))   cmd_nodes(args);
    else if(!strcmp(line, "send"))    cmd_send(args);
    else if(!strcmp(line, "stats"))   cmd_stats();
    else if(!strcmp(line, "ota"))     cmd_ota(args);
    else if(!strcmp(line, "security")) cmd_security(args);
    else if(!strcmp(line, "wifi"))    cmd_wifi(args);
    else if(!strcmp(line, "settings")) cmd_settings(args);
    else if(!strcmp(line, "sys"))     cmd_sys();
    else if(!strcmp(line, "sd"))      lz_sd_command(args);
    else if(!strcmp(line, "power"))   cmd_power();
    else if(!strcmp(line, "batt") && lz_batt_log_print) lz_batt_log_print();
    else if(!strcmp(line, "id"))      cmd_id();
    else if(!strcmp(line, "dbg"))     lz_dbg_command(args);
    else if(!strcmp(line, "bl")) {
        char *end;
        long v = strcmp(args, "off") ? strtol(args, &end, 10) : 0;
        if((strcmp(args, "off") && (end == args || v < 1)) || !lz_backlight_test || !lz_backlight_test((int)v))
            Serial.println("usage: bl <1..16>   backlight by pulses | bl off   back to the slider");
        else if(v) Serial.printf("[ok] backlight step %ld of 16 by pulses; the slider or sleep ends it\n", v);
        else       Serial.println("[ok] backlight follows the slider again");
    }
    else if(!strcmp(line, "hang")) {
        if(!S.settings.developer) Serial.println("[err] only with Developer mode on (Settings)");
        else if(strcmp(args, "yes")) Serial.println("usage: hang yes   freezes the device to test the watchdog");
        else { Serial.printf("[ok] freezing now, restart expected in %d s\n", LZ_WDT_SECONDS); lz_svc_flush(); lz_wdt_test_hang(); }
    }
    else if(!strcmp(line, "reboot"))  { Serial.println("[ok] rebooting"); lz_svc_flush(); delay(50); ESP.restart(); }
    else Serial.printf("[err] unknown command '%s' (try help)\n", line);
}

void lz_cli_begin(void)
{
    Serial.println("[ok] serial console ready - type 'help'");
    prompt();
}

void lz_cli_poll(void)
{
    while(Serial.available()) {
        char c = (char)Serial.read();
        if(c == '\r') continue;
        /* '@' lines come from the screen mirror (tdeck_mirror.py): no echo, no
         * prompt, and its keep-alive must not hold the screen awake */
        if(g_len ? g_line[0] == '@' : c == '@') {
            if(c == '\n') { g_line[g_len] = 0; g_len = 0; lz_mirror_line(g_line); }
            else if(g_len < sizeof g_line - 1) g_line[g_len++] = c;
            continue;
        }
        lz_note_activity();                /* serial use keeps the device awake */
        if(c == '\n') {
            Serial.println();
            g_line[g_len] = 0;
            int secret = lz_chan_secret_at(g_line);
            if(secret >= 0 && g_len == sizeof g_line - 1) {      /* part of it is missing */
                Serial.println("[err] this link is too long for the console, add it on the device");
                g_line[0] = 0;
            }
            lz_wdt_pause(true);            /* long lists wait for a slow terminal */
            dispatch(g_line);
            lz_wdt_pause(false);
            if(secret >= 0) memset(g_line, 0, sizeof g_line);
            g_len = 0;
            prompt();
        } else if(c == 8 || c == 127) {        /* backspace */
            if(g_len) { g_len--; Serial.print("\b \b"); }
        } else {
            g_line[g_len] = 0;
            bool secret = lz_chan_secret_at(g_line) >= 0;       /* a link holds the key: longer lines, no echo */
            if(g_len >= (secret ? (int)sizeof g_line - 1 : TYPED_MAX)) continue;
            g_line[g_len++] = c;
            Serial.print(secret && c != ' ' ? '*' : c);         /* echo */
        }
    }
}

#endif /* LZ_TARGET_TDECK */
