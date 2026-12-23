/* One SPI bus, three select pins: does a chip ever see bytes that were not meant for it?
 *
 * The code that uses the bus is the real one: the display code of main_tdeck.cpp and
 * disp_send.h, the radio class of backend_sx1262.cpp, RadioLib, Arduino's SPI and SD
 * libraries. Tasks, time, pins and chips are simulated (sim.cpp). Usage: run.sh. */
#include "sim.h"
#include "SPI.h"
#include <RadioLib.h>
#include "sd_diskio.h"
extern "C" {
#include "fat.h"
}
#include "lgfx.h"
#include "flags.h"
#include <algorithm>
#include <unistd.h>

/* ================= what main_tdeck.cpp expects around it ================= */

#define LZ_DISP_FAST 1
#define LZ_DISP_SPI_HZ 80000000
#define LZ_W 320
#define LZ_H 240
#define LZ_BAND_ROWS 48
#define RADIO_CS 9
#define SDCARD_CS 39
#define BOARD_TFT_CS 12
#ifndef LZ_DISP_TASK
#define LZ_DISP_TASK 1
#endif
#include "services/disp_phase.h"
#include "ui/pix/lz_pix.h"
extern "C" void lz_pix_swap(uint16_t *p, uint32_t n) { for(uint32_t i = 0; i < n; i++) p[i] = (uint16_t)(p[i] << 8 | p[i] >> 8); spend(n * 5); }
extern "C" void lz_pix_fill(uint16_t *d, int st, int w, int h, uint16_t c) { for(int y = 0; y < h; y++) for(int x = 0; x < w; x++) d[y * st + x] = c; }
typedef union { uint16_t full; } lv_color_t;
typedef int16_t lv_coord_t;
struct lv_area_t { lv_coord_t x1, y1, x2, y2; };
struct lv_disp_t { int inv_p; uint8_t inv_area_joined[32]; lv_area_t inv_areas[32]; };
struct lv_disp_drv_t { bool last; };
static lv_disp_t D;
static lv_disp_t *_lv_refr_get_disp_refreshing() { return &D; }
static uint32_t lv_area_get_size(lv_area_t *a) { return (a->x2 - a->x1 + 1) * (a->y2 - a->y1 + 1); }
static void lv_area_set(lv_area_t *a, int x1, int y1, int x2, int y2) { *a = { (short)x1, (short)y1, (short)x2, (short)y2 }; }
static bool lv_disp_flush_is_last(lv_disp_drv_t *d) { return d->last; }
static void lv_disp_flush_ready(lv_disp_drv_t *) {}
static void *lv_scr_act() { return 0; }
static void lv_obj_invalidate(void *) {}
#define LZ_STAGE(x)
#define LZ_STAGE_END(x)
#define LZ_SC_T_LVWAIT 0
#define LZ_DBG_ERR 1
static void lz_sc_time(int, uint32_t) {}
static void lz_dbg_log(int, const char *, const char *fmt, ...) { if(!g_verbose) return; va_list a; va_start(a, fmt); printf("  log %.3f s: ", now_ns() / 1e9); vprintf(fmt, a); puts(""); va_end(a); }
static bool g_rebuilt;
static bool lz_ui_take_rebuilt() { bool r = g_rebuilt; g_rebuilt = false; return r; }
static bool lz_mirror_on() { return false; }
static void lz_mirror_flush(int, int, int, int, const uint16_t *) {}
static uint32_t g_frames;
static void perf_frame(uint32_t, uint32_t) { g_frames++; }
extern "C" void lz_disp_release(void);
#include "lgfx_device.inc"
static WORD_ALIGNED_ATTR lv_color_t band_mem[2][LZ_W * LZ_BAND_ROWS];
#include "scroller.inc"
#include "display.inc"
static const lz_sc_ops_t *O = &SC_OPS;
static struct { uint32_t rows, wait; } T;
static struct { int view, v0, v1; } F_;
#define F F_
static uint32_t g_slice_us = 1500;
static bool lz_vlist_pump() { return false; }
static bool lz_lazy_pump() { return false; }
enum { AHEAD = 1 };
static bool ahead(int, int, int) { return false; }
#include "pump.inc"
#undef F
#if !HAS_SENDER
enum { DS_PACED, DS_FAST, DS_OLD };
static const int g_send = DS_OLD;
static void snd_idle(void) {}
static bool snd_start(void) { return false; }
static void send_mode(int) {}
#endif
#if !HAS_GUARD
static void snd_report(void) {}
#endif

/* ================= the radio, used the way backend_sx1262.cpp does ================= */

static volatile bool g_dio_flag;
static bool g_ok;
static int g_active;
#include "radio.inc"
static void on_dio1(void) { g_dio_flag = true; }
static struct { uint32_t sent, failed, heard, retunes, next_tx, slot, deadline, tx_every; bool both, sending; } R;
extern "C" int lz_backend_rf_dump(char *b, int n) { return snprintf(b, n, "current limit %d, receive gain %d", radio.reg(RADIOLIB_SX126X_REG_OCP_CONFIGURATION), radio.reg(RADIOLIB_SX126X_REG_RX_GAIN)); }

static int radio_begin(void)
{
    pinMode(PIN_LORA_RESET, OUTPUT);
    digitalWrite(PIN_LORA_RESET, LOW);  delay(10);
    digitalWrite(PIN_LORA_RESET, HIGH); delay(10);
    int st = radio.begin(RF_FREQ_MHZ, RF_BW_KHZ, RF_SF, RF_CR, RF_SYNCWORD, 22, RF_PREAMBLE, RF_TCXO_V);
    if(st != RADIOLIB_ERR_NONE) return st;
    radio.setCurrentLimit(140.0f);
    radio.setRxBoostedGainMode(true);
    radio.setDio2AsRfSwitch(true);
    radio.setCRC(true);
    radio.setDio1Action(on_dio1);
    g_ok = true;
    rx_start();
    return st;
}
static bool radio_tx_start(void)
{
    static uint8_t frame[40];
    radio.getRSSI(false);
    radio.standby();
    uint32_t toa = (uint32_t)(radio.getTimeOnAir(sizeof frame) / 1000);
    g_listening = false;
    int st = radio.startTransmit(frame, sizeof frame);
    R.deadline = millis() + toa + toa / 2 + 250;
    if(st == RADIOLIB_ERR_NONE) return R.sending = true;
    R.failed++;
    apply_profile(g_active);
    return false;
}
static void radio_tx_poll(void)
{
    bool late = (int32_t)(millis() - R.deadline) >= 0;
    if(!g_dio_flag && !late && digitalRead(PIN_LORA_DIO1) == LOW) return;
    g_dio_flag = false;
    if(radio.getIrqStatus() & RADIOLIB_SX126X_IRQ_TX_DONE) { radio.finishTransmit(); g_dio_flag = false; rx_start(); R.sent++; R.sending = false; }
    else if(late) { R.failed++; R.sending = false; apply_profile(g_active); }
}
static void radio_rx(void)
{
    if(!g_dio_flag && digitalRead(PIN_LORA_DIO1) == LOW) return;
    g_dio_flag = false;
    if(!(radio.getIrqStatus() & RADIOLIB_SX126X_IRQ_RX_DONE)) return;
    uint8_t buf[256];
    int len = radio.getPacketLength();
    if(len > 0 && len <= 255) radio.readData(buf, len);
    radio.getSNR();
    rx_start();
    R.heard++;
}
static void radio_service(void)
{
    if(R.sending) { radio_tx_poll(); return; }
    radio_rx();
    uint32_t now = millis();
    if(R.both && (int32_t)(now - R.slot) >= 0 && !(radio.getIrqStatus() & RADIOLIB_SX126X_IRQ_HEADER_VALID)) {
        apply_profile(1 - g_active);
        R.slot = now + 250;
        R.retunes++;
    }
    if(R.tx_every && (int32_t)(now - R.next_tx) >= 0) {
        R.next_tx = now + R.tx_every;
        if(!(radio.getIrqStatus() & (RADIOLIB_SX126X_IRQ_HEADER_VALID | RADIOLIB_SX126X_IRQ_RX_DONE))) radio_tx_start();
    }
}

/* ================= the card ================= */

/* the SD library's free(): sdcard_uninit() reads the card's record once more after it */
extern "C" void late_free(void *) {}
static const ff_diskio_impl_t *g_disk[FF_VOLUMES];
esp_err_t ff_diskio_get_drive(BYTE *p) { for(int i = 0; i < FF_VOLUMES; i++) if(!g_disk[i]) { *p = i; return ESP_OK; } *p = 0xFF; return ESP_OK; }
void ff_diskio_register(BYTE p, const ff_diskio_impl_t *d) { g_disk[p] = d; }
esp_err_t esp_vfs_fat_register(const char *, const char *, size_t, FATFS **fs) { static FATFS f; *fs = &f; return ESP_OK; }
esp_err_t esp_vfs_fat_unregister_path(const char *) { return ESP_OK; }
FRESULT f_mount(FATFS *fs, const char *drv, BYTE)
{
    static uint8_t b[512];
    int p = drv[0] - '0';
    if(!fs) return FR_OK;
    return !(g_disk[p]->init(p) & STA_NOINIT) && g_disk[p]->read(p, b, 0, 1) == RES_OK ? FR_OK : FR_DISK_ERR;
}
FRESULT f_mkfs(const char *, BYTE, DWORD, void *, UINT) { return FR_DISK_ERR; }

static uint8_t g_drv = 0xFF;
static void sd_end(void) { if(g_drv != 0xFF) { sdcard_unmount(g_drv); sdcard_uninit(g_drv); g_drv = 0xFF; } }     /* SDFS::end, SDFS::begin */
static bool sd_begin(uint32_t hz)
{
    if(g_drv != 0xFF) return true;
    SPI.begin();
    g_drv = sdcard_init(SDCARD_CS, &SPI, hz);
    if(g_drv == 0xFF) return false;
    if(sdcard_mount(g_drv, "/sd", 5, false)) return true;
    sd_end();
    return false;
}
static struct { uint32_t n, bad; } C;
static int rnd(int n);
/* writes 1 to 8 sectors, reads them back */
static void card_round(uint32_t base)
{
    uint8_t a[8 * 512], b[8 * 512];
    if(g_drv == 0xFF) return;
    int n = 1 + rnd(8);
    uint32_t s = base + rnd(100) * 8;
    for(uint8_t &v : a) v = (uint8_t)rnd(256);
    C.n++;
    if(g_disk[g_drv]->write(g_drv, a, s, n) != RES_OK || g_disk[g_drv]->read(g_drv, b, s, n) != RES_OK || memcmp(a, b, n * 512)) C.bad++;
}

/* ================= pictures ================= */

static uint32_t g_seed = 1;                  /* the test's own numbers: the same whatever the timing */
static int rnd(int n) { g_seed = g_seed * 1103515245u + 12345u; return (int)((g_seed >> 12) % n); }
static uint16_t g_want[320][240];
static uint32_t g_pictures, g_wrong;
static bool g_rogue;                         /* somebody else may have the bus at any time */
static void check(const char *what)
{
    snd_idle();
    if(!g_rogue && !bus_free()) sim_error("%s: the bus is still taken", what);
    int bad = 0;
    for(int x = 0; x < 320; x++) for(int y = 0; y < 240; y++) if(g_panel[x][y] != g_want[x][y] && !bad++ && g_verbose) printf("  %s: (%d,%d) %04x, not %04x\n", what, x, y, g_panel[x][y], g_want[x][y]);
    g_pictures++;
    if(bad) { g_wrong++; memcpy(g_want, g_panel, sizeof g_want); }
}
static void lvgl_frame(bool full)
{
    lv_disp_drv_t drv{};
    D = {};
    int na = full ? 1 : 1 + rnd(3);
    for(int i = 0; i < na; i++) {
        int x = full ? 0 : rnd(320), y = full ? 0 : rnd(240), w = full ? 320 : 1 + rnd(320 - x), h = full ? 240 : 1 + rnd(240 - y);
        lv_area_set(&D.inv_areas[i], x, y, x + w - 1, y + h - 1);
    }
    D.inv_p = na;
    g_rebuilt = full && rnd(2);
    static int b;
    render_start_cb(&drv);
    for(int i = 0; i < na; i++) {
        lv_area_t a = D.inv_areas[i];
        int w = a.x2 - a.x1 + 1, rmax = g_composing ? 48 : 15360 / w;
        for(int y = a.y1; y <= a.y2; y += rmax) {
            int h = std::min(rmax, a.y2 - y + 1);
            lv_color_t *px = band_mem[b];
            for(int r = 0; r < h; r++) for(int c = 0; c < w; c++) { uint16_t v = (uint16_t)rnd(65536); px[r * w + c].full = v; g_want[a.x1 + c][y + r] = v; }
            spend(100000 + w * h * (40 + rnd(80)));
            lv_area_t s{ a.x1, (short)y, a.x2, (short)(y + h - 1) };
            drv.last = i == na - 1 && y + h > a.y2;
            flush_cb(&drv, &s, px);
            b ^= 1;
        }
    }
    lz_disp_release();                       /* monitor_cb() */
}
/* lz_sc_run(): one frame of a moving list */
static void scroll_frame(int ns_px)
{
    static int bi;
#if !HAS_SENDER
    uint32_t sent_at = 0, sent_px = 0;
    #define PUMP(w) do { if(sent) pump(sent_at, sent_px, w); } while(0)
    const bool queued = false;
#else
    #define PUMP(w) pump(bi, w)
    const bool queued = O->queued();
#endif
    O->begin();
    int x = rnd(3) * 6, x1 = 320 - rnd(2) * 6, room = LZ_SC_TILE_PX / 5;
    bool sent = false;
    while(x < x1) {
        lz_sc_rect_t r[LZ_SC_RECTS];
        int k = 0, used = 0;
        if(queued) PUMP(true);
        while(x < x1 && k + 3 <= LZ_SC_RECTS) {
            /* below the header, all columns or with up to two gaps */
            int sp = rnd(3) ? 1 : 2 + rnd(2), w = std::min(2 + 2 * (rnd(2) * rnd(45)), x1 - x), y = 26, tot = 0, ys[3], hs[3];
            for(int i = 0; i < sp; i++) { ys[i] = y; hs[i] = i == sp - 1 ? 240 - y : 20 + rnd(50); y += hs[i] + 1 + rnd(9); tot += hs[i]; }
            if(used + w * tot > room) break;
            for(int i = 0; i < sp; i++) {
                lv_color_t *px = O->buf[bi] + used;
                r[k++] = { (short)x, (short)ys[i], (short)w, (short)hs[i], px };
                for(int c = 0; c < w; c++) for(int q = 0; q < hs[i]; q++) { uint16_t v = (uint16_t)rnd(65536); px[c * hs[i] + q].full = v; g_want[x + c][ys[i] + q] = v; }
                used += w * hs[i];
            }
            x += w;
        }
        if(!k) continue;
        spend(used * ns_px);
        if(!queued) PUMP(true);
        O->send(r, k);
#if !HAS_SENDER
        sent_at = O->us(); sent_px = (uint32_t)(r[k - 1].w * r[k - 1].h);
#endif
        sent = true;
        bi ^= 1;
        room = std::min(room * 2, (int)LZ_SC_TILE_PX);
    }
    PUMP(false);
    O->frame(0, 0);
}
#undef PUMP

/* ================= the runs ================= */

static bool g_fail;
static const char *const MODE[] = { "paced", "fast", "old" };
static int g_mode = DS_PACED;
static bool g_mix;
static bool start(int mode)
{
    pinMode(BOARD_TFT_CS, OUTPUT); pinMode(SDCARD_CS, OUTPUT); pinMode(RADIO_CS, OUTPUT);
    SPI.begin(40, 38, 41);
    card_init(4096);
    g_frame = (lv_color_t *)malloc(LZ_W * LZ_H * 2);
    nap_init();
    lcd.setRotation(1);
    g_mode = mode;
    bool task = mode == DS_OLD || snd_start();
    if(!task) printf("no display task: the firmware sends from the UI task\n");
#if HAS_SENDER
    g_send = task ? mode : DS_OLD;
#endif
    lvgl_frame(true);
    check("start");
    if(!sd_begin(4000000)) sim_error("the card does not start");
    int st = radio_begin();
    if(st) sim_error("the radio does not start: %d", st);
    if(!radio_ok()) sim_error("after the start: %s", radio_state());
    return task;
}
static void result(const char *name, bool want_faults)
{
    bool bad = faults() || !radio_ok() || C.bad || g_wrong;
    if(bad != want_faults) g_fail = true;
    printf("%s: %s\n", name, bad ? "FAULTS" : "clean");
}

#if HAS_GUARD
static void guard_print(void)
{
    printf("  selected without the bus: radio %u times before a block, %u during one, card %u and %u; %u not kept off, %u raised, longest wait %.1f ms\n",
           g_snd_sel.before[0], g_snd_sel.during[0], g_snd_sel.before[1], g_snd_sel.during[1], g_snd_sel.missed, g_snd_sel.raised, g_snd_sel.wait_max / 1000.0);
}
#endif
/* the UI loop, as in loop(): radio, card, LVGL, a moving list. How long does the radio live? */
static void run(int mode, int secs, bool both, int tx_every, bool installer)
{
    start(mode);
    faults_clear();
    R.both = both; R.tx_every = tx_every;
    R.next_tx = R.slot = millis();
    radio_air(true, RF_FREQ_MHZ, RF_SF);
    if(installer) xTaskCreatePinnedToCore([](void *) { for(;;) { card_round(2000); delay(1 + rnd(20)); } }, "appstore", 0, nullptr, 1, nullptr, 0);
    const uint64_t t0 = now_ns();
    uint64_t broken = 0, longest = 0, seen = 0, deaf = 0;
    std::string how;
    uint32_t next_card = millis() + 500;
    for(uint32_t i = 0; now_ns() - t0 < secs * 1000000000ull; i++) {
        uint64_t p0 = now_ns();
        lz_disp_release();
        radio_service();
        if(!installer && (int32_t)(millis() - next_card) >= 0) { next_card = millis() + 700; card_round(1000); }
        if(i % 40 == 7) lvgl_frame(false);
        if(i % 40 == 9) radio.getIrqStatus();                   /* an LVGL timer that asks the radio, after the refresh */
        lz_disp_release();
        scroll_frame(25);
        lz_disp_release();
        snd_report();
        if(i % 25 == 24) check("scroll");
#if HAS_SENDER
        if(g_mix && i % 60 == 59) { g_mode = rnd(3); send_mode(g_mode); lvgl_frame(rnd(2)); }      /* `disp send` while everything moves */
#endif
        if(i % 6 == 5) delay(1); else yield();
        longest = std::max(longest, now_ns() - p0);
        if(!radio_ok() && !broken) { broken = now_ns() - t0; how = radio_state(); }
        /* deaf: it should listen and does not, for 2 s */
        if(radio_ok() || radio_listens() || R.sending) seen = now_ns();
        else if(now_ns() - seen > 2000000000ull && !deaf) deaf = seen - t0;
    }
    snd_idle();
    printf("%s, %s, a message every %d s%s, %d s: %u frames (longest pass %.1f ms), %u of %u pictures wrong\n", g_mix ? "all three in turn" : MODE[mode], both ? "two networks" : "one network", tx_every / 1000,
           installer ? ", installer on core 0" : "", secs, g_frames, longest / 1e6, g_wrong, g_pictures);
    printf("  radio: %u commands, %u retunes, %u sent and %u failed, heard %u of %u, %u garbage commands; card: %u rounds, %u bad\n",
           radio_frames(), R.retunes, R.sent, R.failed, radio_heard(false), radio_heard(true), radio_bad(), C.n, C.bad);
    faults_print("  ");
    if(broken) printf("  radio wrong for the first time after %.3f s: %s\n", broken / 1e9, how.c_str());
    if(deaf) printf("  radio DEAF from %.3f s on\n", deaf / 1e9);
    if(!radio_ok()) printf("  radio at the end: %s\n", radio_state());
#if HAS_GUARD
    guard_print();
#endif
#if HAS_SENDER
    char b[1200];
    if(g_verbose) { lz_disp_cmd("", b, sizeof b); printf("%s", b); }
#endif
}

#if HAS_SENDER
/* every place in a block where a call can begin */
static void sweep(int mode)
{
    start(mode);
    radio_air(false, 0, 0);
    static uint8_t sec[1024];
    struct { const char *name; std::function<void()> f; } ops[] = {
        { "standby()", [] { radio.standby(); } },
        { "getIrqStatus()", [] { radio.getIrqStatus(); } },
        { "startReceive()", [] { rx_start(); } },
        { "retune", [] { apply_profile(1 - g_active); } },
        { "send", [] { radio_tx_start(); while(R.sending) { delay(1); radio_tx_poll(); } } },
        { "card read", [] { if(g_disk[g_drv]->read(g_drv, sec, 100, 2) != RES_OK) C.bad++; } },
        { "card write", [] { if(g_disk[g_drv]->write(g_drv, sec, 200, 2) != RES_OK) C.bad++; } },
        { "card restart", [] { sd_end(); if(!sd_begin(4000000)) C.bad++; } },
    };
    for(auto &o : ops) {
        int hit = 0, broke = 0, n = 0;
        const int step = o.name[0] == 'c' || o.name[0] == 'r' ? 7000 : 1000;
        for(uint64_t at = 0; at < 1700000; at += step, n++) {
            snd_idle();
            faults_clear();
            for(int x = 0; x < LZ_W * LZ_BAND_ROWS; x++) band_mem[0][x].full = (uint16_t)rnd(65536);
            spend(rnd(1000));
            if(mode == DS_OLD) disp_bus_take(), disp_send(0, 0, 64, 240, band_mem[0]), disp_bus_drop();
            else snd_strip(0, 0, 64, snd_frame_start(), true);
            spend(at);
            o.f();
            snd_idle();
            if(faults()) hit++;
            if(!radio_ok()) { broke++; radio_begin(); rx_start(); }
        }
        printf("%-5s %-15s begun at %4d places in two blocks: %4d with bytes in the wrong chip, radio changed %4d times\n", MODE[mode], o.name, n, hit, broke);
        if(hit || broke || C.bad) g_fail = true;
    }
}
#endif

#if HAS_GUARD
/* `disp guard`, as on the device. broken: with a pin matrix that ignores the guard */
static void guard(int secs, bool broken)
{
    char cmd[20], b[1200];
    start(DS_PACED);
    faults_clear();
    g_no_cut = broken;
    snprintf(cmd, sizeof cmd, "guard %d", secs);
    lz_disp_cmd(cmd, b, sizeof b);
    printf("%s", b);
    faults_print("  ");
    const bool says = !strstr(b, "[ok]"), is = faults();
    if(says != is || is != broken || (!broken && (g_snd_sel.before[0] || g_snd_sel.during[0] || g_snd_sel.raised))) g_fail = true;
    if(broken && !g_fail) { printf("found, as it should be: "); _exit(!(fflush(stdout), puts("ok") >= 0)); }
}
/* A task that never heard of the bus lock, on either core and at any priority, pulls
 * the selects low while a list moves; every eighth time for good. */
static struct { int pins; bool mode; volatile bool stop, done; uint32_t n; } G;
static void rogue(void *)
{
    while(!G.stop) {
        delayMicroseconds(rand() % 1500);
        if(!(rand() % 4)) delay(1 + rand() % 5);
        const int pin = G.pins == 2 && rand() & 1 ? SDCARD_CS : RADIO_CS, how = rand() % 8;
        G.n++;
        if(G.mode && !(rand() % 4)) pinMode(pin, OUTPUT);
        digitalWrite(pin == RADIO_CS ? SDCARD_CS : RADIO_CS, HIGH);       /* its own bytes are not the subject */
        digitalWrite(pin, LOW);
        if(how == 7) continue;                                  /* and leaves it so */
        delayMicroseconds(how & 1 ? rand() % 100 : rand() % 3000);
        if(pin == RADIO_CS) { SPI.beginTransaction(SPISettings(2000000, MSBFIRST, SPI_MODE0)); uint8_t b[2] = { 0xC0, 0 }; SPI.transferBytes(b, b, 2); }
        digitalWrite(pin, HIGH);
        if(pin == RADIO_CS) SPI.endTransaction();
    }
    G.done = true;
    for(;;) delay(1000);
}
static void rogues(int secs)
{
    start(DS_PACED);
    g_rogue = true;
    for(int k = 0; k < 8; k++) {
        const int core = k & 1, prio = k & 2 ? 12 : 1;          /* above and below the sender (9) */
        const auto s0 = g_snd_sel.missed;
        G = { 2, k >= 4, false, false, 0 };
        faults_clear();
        g_frames = 0;
        xTaskCreatePinnedToCore(rogue, "rogue", 0, nullptr, prio, nullptr, core);
        const uint64_t t0 = now_ns();
        while(now_ns() - t0 < secs * 1000000000ull) { scroll_frame(25); check("scroll"); snd_report(); yield(); }
        G.stop = true;
        while(!G.done) delay(1);
        snd_idle();
        digitalWrite(RADIO_CS, HIGH); digitalWrite(SDCARD_CS, HIGH);
        /* pinMode() in the middle of a block opens it: nobody does that, but the sender must notice */
        const uint32_t missed = g_snd_sel.missed - s0, hit = g_fault[F_TWO].n;
        printf("core %d, priority %2d%s: %6u selects, %4u frames: %u transfers reached a chip, the sender knows of %u blocks\n", core, prio, k >= 4 ? ", and pinMode()" : "", G.n, g_frames, hit, missed);
        if(k < 4 ? hit || missed || !radio_ok() : hit && !missed) { g_fail = true; faults_print("    "); printf("    %s\n", radio_state()); }
        faults_clear();
        if(!radio_ok()) radio_begin();
    }
    guard_print();
}
#endif
/* no radio chip answers: does the start of the radio leave the display and the card alone? */
static void nochip(void)
{
    start(g_mode);
    radio_power(false);
    faults_clear();
    printf("radio start without a chip: %d\n", radio_begin());
    for(int i = 0; i < 20; i++) { scroll_frame(25); lz_disp_release(); check("scroll"); }
    card_round(1000);
    faults_print("  ");
    if(panel_dark()) { printf("  the display's clock and data pin are cut off\n"); g_fail = true; }
    radio_power(true);
    faults_clear();
    radio_begin();
}

static int usage(void)
{
    puts("bus_test run <paced|fast|old|mix> <seconds> <one|two> <ms between messages> [installer]\n"
         "         sweep <paced|fast|old> | guard <seconds> [broken] | rogue <seconds> | nochip <paced|old>");
    return 2;
}
int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IOLBF, 0);
    if(getenv("V")) g_verbose = atoi(getenv("V"));
    if(getenv("SEED")) g_seed = (uint32_t)atoi(getenv("SEED"));
    srand(g_seed);
    if(argc < 2) return usage();
    std::string w = argv[1];
    auto arg = [&](int i, const char *d) { return std::string(i < argc ? argv[i] : d); };
    auto mode = [&](const std::string &s) { return s == "old" ? (int)DS_OLD : s == "fast" ? (int)DS_FAST : (int)DS_PACED; };
    bool ok = true;
    sim_main([&] {
        g_mix = arg(2, "") == "mix";
        if(w == "run") run(mode(arg(2, "paced")), atoi(arg(3, "10").c_str()), arg(4, "one") == "two", atoi(arg(5, "10000").c_str()), arg(6, "") == "installer");
        else if(w == "nochip") g_mode = mode(arg(2, "paced")), nochip();
#if HAS_GUARD
        else if(w == "guard") guard(atoi(arg(2, "5").c_str()), arg(3, "") == "broken");
        else if(w == "rogue") rogues(atoi(arg(2, "5").c_str()));
#endif
#if HAS_SENDER
        else if(w == "sweep") sweep(mode(arg(2, "paced")));
#endif
        else ok = false;
    });
    if(!ok) { usage(); fflush(stdout); _exit(2); }
    bool bad = g_fail || faults() || C.bad || g_wrong || g_sim_errors || !radio_ok();
    printf("%s\n", bad ? "FAILED" : "ok");
    fflush(stdout);
    _exit(bad);
}
