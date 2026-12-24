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
#include <array>
#include <map>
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
#define BOARD_TFT_DC 11
#define BOARD_SPI_SCK 40
#define BOARD_SPI_MOSI 41
#ifndef LZ_DISP_TASK
#define LZ_DISP_TASK 1
#endif
#include "services/disp_phase.h"
#ifndef LZ_PHASE_LINE_NS
#define LZ_PHASE_LINE_NS 49000
#endif
#include "ui/pix/lz_pix.h"
extern "C" void lz_pix_swap(uint16_t *p, uint32_t n) { for(uint32_t i = 0; i < n; i++) p[i] = (uint16_t)(p[i] << 8 | p[i] >> 8); spend(n * 5); }
extern "C" void lz_pix_fill(uint16_t *d, int st, int w, int h, uint16_t c) { for(int y = 0; y < h; y++) for(int x = 0; x < w; x++) d[y * st + x] = c; }
typedef union { uint16_t full; } lv_color_t;
typedef int16_t lv_coord_t;
struct lv_area_t { lv_coord_t x1, y1, x2, y2; };
struct lv_timer_t { uint32_t period, last_run; };
struct lv_indev_t { struct { int state; } proc; struct { lv_timer_t *read_timer; } *driver; };
struct lv_disp_t { int inv_p; uint8_t inv_area_joined[32]; lv_area_t inv_areas[32]; lv_timer_t *refr_timer; };
struct lv_disp_drv_t { bool last; };
static lv_disp_t D, *g_disp = &D;
static uint32_t lv_tick_elaps(uint32_t t) { return millis() - t; }
static void lv_timer_ready(lv_timer_t *t) { t->last_run = millis() - t->period - 1; }
static lv_indev_t *lv_indev_get_next(lv_indev_t *) { return 0; }
static void *lv_indev_get_scroll_obj(lv_indev_t *) { return 0; }
enum { LV_INDEV_STATE_PRESSED = 1 };
static lv_disp_t *_lv_refr_get_disp_refreshing() { return &D; }
static uint32_t lv_area_get_size(lv_area_t *a) { return (a->x2 - a->x1 + 1) * (a->y2 - a->y1 + 1); }
static void lv_area_set(lv_area_t *a, int x1, int y1, int x2, int y2) { *a = { (short)x1, (short)y1, (short)x2, (short)y2 }; }
static bool lv_disp_flush_is_last(lv_disp_drv_t *d) { return d->last; }
static void lv_disp_flush_ready(lv_disp_drv_t *) {}
static void *lv_scr_act() { return 0; }
static bool g_invalid;
static void lv_obj_invalidate(void *) { g_invalid = true; }
#define LV_MIN(a, b) ((a) < (b) ? (a) : (b))
#define LV_MAX(a, b) ((a) > (b) ? (a) : (b))
#define LV_CLAMP(a, v, b) LV_MAX(a, LV_MIN(v, b))
#define LZ_STAGE(x)
#define LZ_STAGE_END(x)
#define LZ_STAGE_ALWAYS(x)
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
static bool lz_radio_shares_bus;             /* no radio task here: only `disp guard` asks */
static bool g_dimmed;
static bool lz_is_dimmed() { return g_dimmed; }
static std::map<std::string, uint32_t> g_flash;       /* all of it is in one namespace */
static std::map<std::string, std::string> g_flash_bytes;
struct Preferences {
    bool begin(const char *, bool) { return true; }
    void end(void) {}
    bool isKey(const char *k) { return g_flash.count(k); }
    bool remove(const char *k) { return g_flash.erase(k); }
    uint32_t getUInt(const char *k, uint32_t d) { return isKey(k) ? g_flash[k] : d; }
    size_t putUInt(const char *k, uint32_t v) { g_flash[k] = v; return 4; }
    size_t getBytesLength(const char *k) { return g_flash_bytes[k].size(); }
    size_t getBytes(const char *k, void *p, size_t n) { memcpy(p, g_flash_bytes[k].data(), n); return n; }
    size_t putBytes(const char *k, const void *p, size_t n) { g_flash_bytes[k].assign((const char *)p, n); return n; }
};
#include "lgfx_device.inc"
static WORD_ALIGNED_ATTR lv_color_t band_mem[2][LZ_W * LZ_BAND_ROWS];
#include "scroller.inc"
#ifndef LZ_SC_PARTS
#define LZ_SC_PARTS 2                        /* revisions that queue whole bands */
#endif
#include "display.inc"
static const lz_sc_ops_t *O = &SC_OPS;
static struct { uint32_t rows, wait, compose, lines; } T;
static struct { int view, v0, v1, y0, y1; bool lens; lv_area_t lens_at; } F_;
#define F F_
static uint32_t g_slice_us = 1800;
static bool lz_vlist_pump();
static bool lz_lazy_pump() { return false; }
enum { AHEAD = 1 };
static bool ahead(int, int, int);
#include "pump.inc"
#if HAS_SENDER
/* one frame of the compositor: how it cuts and queues it is the real code, what it draws is not */
enum { SW = LZ_W, SH = LZ_H };
static uint8_t g_hole[SW / HOLE_COLS][4];
static lv_area_t g_lens_was = { 0, 0, -1, -1 };
static uint32_t lz_perf_psram_lines() { return 0; }
static void compose(lv_color_t *out, int x0, int x1, int y0, int y1);
#include "strips.inc"
static uint32_t lvgl_due_ms(void) { const uint32_t ran = lv_tick_elaps(D.refr_timer->last_run); return ran >= D.refr_timer->period ? 0 : D.refr_timer->period - ran; }
#include "loop.inc"
#endif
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
#if !HAS_SENDER
static bool lz_vlist_pump() { return false; }
static bool ahead(int, int, int) { return false; }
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
void sd_end(void) { if(g_drv != 0xFF) { sdcard_unmount(g_drv); sdcard_uninit(g_drv); g_drv = 0xFF; } }     /* SDFS::end, SDFS::begin */
bool sd_begin(uint32_t hz)
{
    if(g_drv != 0xFF) return true;
    SPI.begin();
    g_drv = sdcard_init(SDCARD_CS, &SPI, hz);
    if(g_drv == 0xFF) return false;
    if(sdcard_mount(g_drv, "/sd", 5, false)) return true;
    sd_end();
    return false;
}
#if HAS_SD_BUS                               /* the firmware's own driver, card.cpp */
bool lz_sd_start(int cs);
extern "C" bool lz_store_card_restart(void);
void card_print(const char *indent);
static bool card_start(void) { return lz_sd_start(SDCARD_CS); }
static bool card_restart(void) { return lz_store_card_restart(); }
#else
static void card_print(const char *) {}
static bool card_start(void) { return sd_begin(4000000); }
static bool card_restart(void) { sd_end(); return card_start(); }
#endif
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
    full |= g_invalid;
    g_invalid = false;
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
    const int parts = queued ? LZ_SC_PARTS : 2, size = 2 * LZ_SC_TILE_PX / parts;
    int x = rnd(3) * 6, x1 = 320 - rnd(2) * 6, room = parts > 2 ? size : LZ_SC_TILE_PX / 5;
    bool sent = false;
    bi %= parts;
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
                lv_color_t *px = O->buf[0] + bi * size + used;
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
        bi = (bi + 1) % parts;
        room = std::min(room * 2, size);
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
    if(!card_start()) sim_error("the card does not start");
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
#if HAS_LOCK
static void lock_on_for(double place_off);
#endif
/* the UI loop, as in loop(): radio, card, LVGL, a moving list. How long does the radio live? */
static void run(int mode, int secs, bool both, int tx_every, bool installer)
{
    start(mode);
    faults_clear();
    R.both = both; R.tx_every = tx_every;
    R.next_tx = R.slot = millis();
    radio_air(true, RF_FREQ_MHZ, RF_SF);
#if HAS_LOCK
    if(getenv("LOCK")) lock_on_for(atof(getenv("LOCK")));
#endif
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
    card_print("  ");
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
#if HAS_LOCK
    if(getenv("LOCK")) { lock_text(b, sizeof b); printf("  %s", b); }
#endif
}

#if HAS_SENDER
/* ---- a list that moves: is every column written when it is its turn? ----
 * Composing, new lines, services and the radio take as long as on the T-Deck. The panel
 * refreshes at its own pace, with a phase nobody knows. The columns and gaps are those of
 * the simulator. ms to compose a frame without what interrupts it, us for 8 new lines and
 * for a whole new row (0: the list is short, or its rows stay). Columns on the left with
 * bubbles or pictures in them take longer: how many, and how much. */
static const struct { const char *name; int x1, y0; bool header, composer; double compose; int slice_us, row_us, left; double more; } SCREEN[] = {
    { "chat",       254,  0, true,  true,  7.3, 1300,     0, 12, 1.5 },
    { "direct",     312,  0, true,  true,  7.6, 1300,     0, 12, 1.5 },         /* a chat with one's own bubbles on the right */
    { "messages",   312, 66, false, false, 4.4,    0,     0, 48, 2 },
    { "settings",   312,  0, true,  false, 7.0, 1050,     0,  0, 1 },
    { "meshtastic", 312,  0, true,  false, 6.5, 1300,  8000,  0, 1 },
    { "meshcore",   312,  0, true,  false, 6.6, 2000,  6000,  0, 1 },
    { "appstore",   312, 45, false, false, 6.8, 1050,     0,  0, 1 },
    { "files",      312,  0, true,  false, 6.1, 2000,     0,  0, 1 } };
static double g_cost[SW];                    /* ns to compose a pixel of each column */
static uint64_t g_pieces;
static void compose(lv_color_t *out, int x0, int x1, int y0, int y1)
{
    double ns = 0;
    for(int x = x0; x < x1; x++) {
        ns += g_cost[x] * (y1 - y0);
        for(int y = y0; y < y1; y++) { uint16_t v = (uint16_t)rnd(65536); (out++)->full = v; g_want[x][y] = v; }
    }
    g_pieces++;
    spend((uint64_t)ns);
}
static void hole(int x0, int x1, int y0, int y1)             /* hidden by something opaque: not sent */
{
    for(int x = x0; x < x1; x++) { uint8_t *h = g_hole[x / HOLE_COLS] + (y0 < 120 ? 0 : 2); h[0] = (uint8_t)y0; h[1] = (uint8_t)y1; }
}
static void bar(int x0, int x1, int y0, int y1)              /* with round ends, column by column: 681cd8f and before */
{
    const double r = (y1 - y0) / 2.0;
    for(int x = x0; x < x1; x++) {
        const double d = std::min(x - x0, x1 - 1 - x) + 0.5;
        const int in = d >= r ? 0 : (int)lround(r - sqrt(r * r - (r - d) * (r - d)));
        if(!g_hole[x][y0 < 120 ? 1 : 3]) hole(x, x + 1, y0 + in, y1 - in);
    }
}
/* Work for new lines: 8 at a time, up to 40 ahead when the wire leaves time for it, and
 * a whole new row every 40. What is not ready when it comes into view goes first. */
static struct { double ahead; int rows, slice_us, row_us, speed, y; uint32_t late_rows; } N;
static bool lz_vlist_pump()
{
    if(!N.rows) return false;
    N.rows--;
    spend(N.row_us * 1000ull);
    return true;
}
static bool ahead(int, int, int)
{
    if(N.ahead >= 5 || !N.speed) return false;
    N.ahead++;
    const uint32_t us = N.slice_us * (rnd(4) ? 7 : 19) / 10;                 /* some have much more in them than others */
    g_slice_us = (g_slice_us * 3 + us) / 4;
    spend(us * 1000ull);
    return true;
}
static void new_lines(void)
{
    N.ahead -= N.speed / 8.0;
    N.y += N.speed;
    if(N.y >= 40) { N.y -= 40; if(N.row_us) N.rows++; }
    while(N.rows > 1) { N.late_rows++; lz_vlist_pump(); }
    while(N.ahead < 0) ahead(0, 0, 0);
}
/* both networks on: a task of the radio's own changes the channel. As measured on the T-Deck: 20
 * times a second, and it has the bus for 0.41 ms, in 3 of 100 for 1.1 ms */
static struct { int every_us; volatile bool stop; uint32_t n; double hold; uint32_t seed = 7; } HX;
static int hrnd(int n) { HX.seed = HX.seed * 1103515245u + 12345u; return (int)((HX.seed >> 12) % n); }
static void hopper(void *)
{
    for(;;) {
        const uint32_t due = micros() + HX.every_us * (HX.n & 1 ? 16 : 4) / 10 - 3000 + hrnd(6000);
        while((int32_t)(due - micros()) > 0) delay((due - micros()) / 1000 + 1);
        if(HX.stop) for(;;) delay(1000);
        SPI.beginTransaction(SPISettings(16000000, MSBFIRST, SPI_MODE0));
        const uint32_t us = hrnd(100) < 3 ? 1100 : 250 + hrnd(310);
        spend(us * 1000ull);
        SPI.endTransaction();
        HX.n++; HX.hold += us;
    }
}
static double env(const char *k, double d) { const char *v = getenv(k); return v ? atof(v) : d; }
static void list(int mode, const std::string &what, double ms, double beside, int speed, int row_us)
{
    const auto *c = SCREEN;
    while(what != c->name) if(++c == std::end(SCREEN)) { sim_error("no screen %s", what.c_str()); return; }
    const int x0 = 8, x1 = c->x1, y0 = c->y0, secs = 20;
    if(ms <= 0) ms = c->compose;
    if(beside <= 0) beside = 3.2;
    if(!c->slice_us) speed = 0;
    if(row_us < 0) row_us = c->row_us;
    start(mode);
    faults_clear();
    g_flash_ns = 8000; g_wake_ns = 12000;                    /* as measured: composing takes 7 to 11 % longer with the sender at work */
    N = { 0, 0, c->slice_us, row_us, speed, 0, 0 };
    g_slice_us = c->slice_us;
    memset(g_hole, 0, sizeof g_hole);
    if(HOLE_COLS == 2) { if(c->header) hole(20, 300, 6, 39); if(c->composer) hole(20, 300, 200, 233); }
    else {
        if(c->header) bar(6, 314, 6, 39);
        if(c->composer) { bar(6, 59, 178, 195); bar(64, 141, 178, 195); bar(146, 235, 178, 195); bar(59, 314, 200, 233); }
    }
    F_ = {}; F_.y0 = F_.v0 = y0; F_.y1 = F_.v1 = 240;
    double all = 0;
    for(int k = 0; k < 2; k++) for(int x = x0; x < x1; x++) {
        const uint8_t *h = g_hole[x / HOLE_COLS];
        const double w = x < x0 + c->left ? c->more : 1;
        if(k) g_cost[x] = ms * 1e6 * w / all;
        else all += (240 - y0 - (h[1] - h[0]) - (h[3] - h[2])) * w;
    }
    /* what a bar parts from the rest is a picture of its own: first and last row of each */
    std::vector<std::pair<int, int>> part;
    if(!c->header) part = { { y0, 239 } };
    else { part = { { 45, c->composer ? HOLE_COLS == 2 ? 195 : 170 : 239 }, { 0, 5 } }; if(c->composer) part.push_back({ 233, 239 }); }
    /* the display's own clock: so many per cent slower than we think, and to and fro in a minute */
    const double slow = env("CLOCK", 0) / 100, wobble = env("WOBBLE", 0) / 100;
    panel_clock(LZ_PHASE_LINE_NS * (1 + slow), wobble);
#if HAS_LOCK
    if(getenv("LOCK")) lock_on_for(atof(getenv("LOCK")));
#endif
    static std::vector<uint64_t> col[3][2][320], read;
    g_on_px = [&](int x, int y, uint64_t t) { for(size_t k = 0; k < part.size(); k++) { if(y == part[k].first) col[k][0][x].push_back(t); if(y == part[k].second) col[k][1][x].push_back(t); } };
    char b[1200];
    lz_disp_cmd("", b, sizeof b);                            /* its counts start again */
    g_frames = 0; T = {}; g_pieces = 0;
    HX.every_us = (int)env("HOPS", 0);
    R.both = !HX.every_us;
    if(HX.every_us) xTaskCreatePinnedToCore(hopper, "hop", 0, nullptr, 10, nullptr, 1);
    R.slot = millis();
    if(R.both) radio_air(true, RF_FREQ_MHZ, RF_SF);
    const uint64_t t0 = now_ns();
    static lv_timer_t pic = { 16, 0 };
    D.refr_timer = &pic;
    while(now_ns() - t0 < secs * 1000000000ull) {            /* loop() */
        const uint32_t began = millis();
        lz_disp_release();
        radio_service();
        spend((uint64_t)((beside - 1.2) * 1e6));
        if(!lvgl_due_ms()) {
            pic.last_run = millis();
            read.push_back(now_ns());                        /* the finger */
            spend(1200000);
            const uint32_t t1 = millis();
            new_lines();
            strips(x0, x1, 240 - y0);
            frame_over(t1);
            lz_disp_release();
        }
        snd_report();
        loop_pause(began);
    }
    snd_idle();
    if(mode == DS_OLD) SC_OPS.finish();
    const double s = (now_ns() - t0) / 1e9;
    g_on_px = nullptr;
    HX.stop = true;
    check("list");
    radio_air(false, 0, 0);
    if(HX.n) printf("  %.1f hops a second, each has the bus for %.2f ms\n", HX.n / s, HX.hold / HX.n / 1000);
    const size_t n = col[0][1][x0].size();
    double off = 0, begin = 0, middle = 0;
    std::vector<double> each;
    for(size_t f = 0; f < n; f++) {
        double lo = 1e18, hi = -1e18;
        for(int x = x0; x < x1; x++) { lo = std::min(lo, (double)col[0][0][x][f] - x * 49000.0); hi = std::max(hi, (double)col[0][1][x][f] - x * 49000.0); }
        off += hi - lo; each.push_back((hi - lo) / 1e6);
        begin += col[0][0][x0][f] - read[f]; middle += col[0][1][(x0 + x1) / 2][f] - read[f];
    }
    std::sort(each.begin(), each.end());
    printf("%s, %s, %d px a frame, %.1f ms composing, %.1f beside: %.1f frames a second, %.1f pieces a frame; composing takes %.1f ms, %.1f waiting\n", MODE[mode], c->name, speed, ms, beside, g_frames / s, (double)g_pieces / g_frames, T.compose / 1000.0 / g_frames, T.wait / 1000.0 / g_frames);
    printf("  finger to first column %.1f ms, to the middle %.1f; off the panel's pace by %.2f ms a frame, 1 in 20 by %.2f, worst %.2f\n", begin / n / 1e6, middle / n / 1e6, off / n / 1e6, each[n * 19 / 20], each.back());
    if(mode != DS_OLD) printf("  late blocks: %.1f of %.1f a frame, by up to %.1f ms; longest hold %.2f ms\n", (double)g_snd_st.late / g_frames, (double)g_snd_st.blocks / g_frames, g_snd_st.late_max / 1000.0, g_snd_st.hold_max / 1000.0);
    if(mode == DS_PACED && !HX.every_us && g_snd_st.late * 100 > g_snd_st.blocks) { printf("  more than 1 block in 100 is late\n"); g_fail = true; }
    /* torn: a refresh in which one part of the list shows two frames. at(x): when it shows column x */
    size_t a[3][320], d[3][320];                             /* frames begun, done */
    auto again = [&] { memset(a, 0, sizeof a); memset(d, 0, sizeof d); };
    auto refresh = [&](auto at, uint32_t *torn) {
        bool any = false;
        for(size_t k = 0; k < part.size(); k++) {
            size_t lo = SIZE_MAX, hi = 0;
            for(int x = x0; x < x1; x += 2) {
                const uint64_t t = (uint64_t)at(x);
                while(a[k][x] < n && col[k][0][x][a[k][x]] <= t) a[k][x]++;
                while(d[k][x] < n && col[k][1][x][d[k][x]] <= t) d[k][x]++;
                lo = std::min(lo, d[k][x]); hi = std::max(hi, a[k][x]);
            }
            if(lo != hi) { any = true; if(!k) torn[0]++; }
        }
        torn[1] += any;
    };
    const double till = t0 + s * 1e9 - 5e7;
    if(slow || wobble || getenv("LOCK")) {                   /* on the display that was there */
        uint32_t torn[2] = {}, refreshes = 0;
        again();
        for(double r = ceil(panel_lines(t0) / LZ_PHASE_LINES) + 1; panel_when((r + 1) * LZ_PHASE_LINES) < till; r++, refreshes++)
            refresh([&](int x) { return panel_when(r * LZ_PHASE_LINES + LZ_PHASE_TOP + x); }, torn);
        const double secs = (till - t0) / 1e9;
        printf("  on this display, %+.1f %% and %.0f %% to and fro, %s: torn refreshes a second %.2f, in the list or beside a bar %.2f\n", slow * 100, wobble * 100,
               getenv("LOCK") ? "in step with it" : "without the lock", torn[0] / secs, torn[1] / secs);
#if HAS_LOCK
        if(getenv("LOCK")) { lock_text(b, sizeof b); printf("  %s", b); if(torn[1]) g_fail = true; }
#endif
        return;
    }
    printf("  torn refreshes a second, in the list (or in a line beside a bar):");
    for(double e : { 0.0, 0.01, -0.01, 0.03 }) {
        const double lp = LZ_PHASE_LINE_NS / (1 + e), per = lp * LZ_PHASE_LINES;
        uint32_t torn[2] = {}, refreshes = 0;
        for(int ph = 0; ph < 48; ph++) {
            again();
            for(double base = t0 + per * (2 + ph / 48.0); base + per < till; base += per, refreshes++)
                refresh([&](int x) { return base + (LZ_PHASE_TOP + x) * lp; }, torn);
        }
        printf("%s %.1f (%.1f)", e ? "," : "", torn[0] / (refreshes * per / 1e9), torn[1] / (refreshes * per / 1e9));
        if(e) printf(" at %+.0f %%", e * 100);
    }
    puts("");
    if(g_verbose) { lz_disp_cmd("", b, sizeof b); printf("%s", b); }
}
#endif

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
        { "card restart", [] { if(!card_restart()) C.bad++; } },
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
            else snd_strip(0, 0, 64, micros(), true);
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
#if GUARD_ASKS
    lz_radio_shares_bus = true;              /* both networks on: it must not even begin */
    lz_disp_cmd("guard 1", b, sizeof b);
    lz_radio_shares_bus = false;
    if(strncmp(b, "[--]", 4)) { g_fail = true; printf("both networks on, and it ran: %s", b); }
#endif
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
#if HAS_STROBE
/* ---- somebody who looks at the screen and rolls the ball ---- */
static struct {
    uint16_t col[320]; uint32_t m[320], m0;              /* now in the display's memory; the next refresh of this line */
    std::vector<std::array<uint16_t, 320>> seen;         /* what each refresh showed */
    bool hands, place, click; int left, dir, still; uint64_t next, every, look;
} E;
static void eyes(int x, uint64_t t)
{
    for(uint32_t &m = E.m[x]; panel_when(((double)E.m0 + m) * LZ_PHASE_LINES + LZ_PHASE_TOP + x) <= t; m++) {
        if(E.seen.size() <= m) E.seen.resize(m + 100);
        E.seen[m][x] = E.col[x];
    }
}
static void eyes_open(bool hands, bool place)
{
    E = {};
    E.m0 = (uint32_t)(panel_lines(now_ns()) / LZ_PHASE_LINES) + 1;
    E.hands = hands; E.place = place;
    g_on_px = [](int x, int y, uint64_t t) { if(y == 120) { eyes(x, t); E.col[x] = g_panel[x][y]; } };
}
static int eyes_now(void)                                /* up to this refresh all has been seen */
{
    for(int x = 0; x < 320; x++) eyes(x, now_ns());
    return *std::min_element(E.m, E.m + 320);
}
static double drift(int refreshes)                       /* of the edges, in pixels a second, + to the right */
{
    const int to = eyes_now();
    double sum = 0; int n = 0, was[2] = { -1, -1 };
    for(int m = std::max(0, to - refreshes); m < to; m++) {
        int at[2] = { -1, -1 };
        for(int x = 1; x < 320; x++) if(E.seen[m][x] != E.seen[m][x - 1]) at[!E.seen[m][x]] = x;
        for(int k = 0; k < 2; k++) {
            if(at[k] >= 0 && was[k] >= 0 && abs(at[k] - was[k]) < 110) { sum += at[k] - was[k]; n++; }
            was[k] = at[k];
        }
    }
    const double now = now_ns();
    return n ? sum / n * 1e9 / (panel_when(panel_lines(now) + LZ_PHASE_LINES) - now) : 1e9;
}
static double white_at(void)                             /* the middle of the white block; -1: there is none */
{
    const int to = eyes_now();
    double sum = 0; int n = 0;
    for(int m = std::max(0, to - 20); m < to; m++) for(int x = 0; x < 320; x++) if(E.seen[m][x] == 0xFFFF) { sum += x; n++; }
    return n > 200 ? sum / n : -1;
}
static int ball_sideways(void)
{
    const uint64_t t = now_ns();
    if(!E.hands) return 0;
    if(E.left) { if(t < E.next) return 0; E.left--; E.next += E.every; E.look = t + 800000000; return E.dir; }
    if(t < E.look) return 0;
    if(!E.look) { E.look = t + 800000000; return 0; }
    E.look = t + 800000000;
    const double v = E.place ? white_at() < 0 ? -200 : white_at() - 159.5 : drift(40), a = fabs(v);
    E.still = a < 3 ? E.still + 1 : 0;
    E.click = E.still == 2;
    if(E.still) return 0;
    E.dir = v > 0 ? -1 : 1;
    E.next = t;
    E.left = a > 60 ? std::min(15.0, a / 30) : 1 + a / 8;        /* a flick, or slowly */
    E.every = a > 60 ? 30000000 : 150000000;
    return 0;
}
static bool ball_clicked(void) { const bool c = E.click; E.click = false; return c; }
/* `disp strobe`: the ball is rolled against the movement and clicked when the strip stands
 * still, for displays that are faster or slower than we think. */
static void strobe(void)
{
    char b[1200];
    start(DS_PACED);
    radio_air(true, RF_FREQ_MHZ, RF_SF);
    faults_clear();
    for(double e : { 0.0, 0.002, -0.002, 0.01, -0.01, 0.05, -0.05 }) {
        double way = 0;
        const double lp = 49000 * (1 + e);
        panel_clock(lp);
        for(bool hands : { false, true }) {
            eyes_open(hands, false);
            const uint64_t t0 = now_ns();
            lz_disp_cmd(hands ? "strobe 120" : "strobe 3", b, sizeof b);
            if(!hands) { way = drift(100); if(g_line_ns != LZ_PHASE_LINE_NS) g_fail = true; continue; }
            const uint32_t is = g_line_ns;
            g_line_ns = LZ_PHASE_LINE_NS;
            line_load();                                 /* as after a restart */
            const bool ok = fabs(is - lp) < 15 && g_line_ns == is && (!e || (way < 0) == (e > 0)) && !strstr(b, "no click");
            printf("a display that takes %.0f ns a line: the edge goes %+.0f px a second; %u after %.0f s of rolling, %u after a restart%s\n", lp, way, is, (now_ns() - t0) / 1e9, g_line_ns, ok ? "" : ", WRONG");
            if(!ok) g_fail = true;
            lz_disp_cmd("line 49000", b, sizeof b);
            if(!g_flash.empty() || g_line_ns != 49000) { puts("the default is not back"); g_fail = true; }
        }
    }
    g_on_px = nullptr;
    lvgl_frame(true);
    check("after the strip");
    faults_print("  ");
    guard_print();
}
#endif
#if HAS_LOCK
/* ---- displays that answer in all sorts of ways ---- */
static uint64_t one_bit(bool v) { return (uint64_t)v << 47 | 0xFFull << 39; }      /* 0000ff80 or 00007f80: what the T-Deck's said while its glass was black */
static uint64_t number(int n, int after) { return (uint64_t)n << (48 - after); }
static uint64_t noise(void) { return (uint64_t)rand() << 62 ^ (uint64_t)rand() << 31 ^ rand(); }
/* rises: the bit goes up when the display is at this line, counted from vsync; -1: none follows the refresh */
static const struct { const char *name; int rises; bool counts; std::function<uint64_t(const Asked &, int line)> says; } PANEL[] = {
    { "one bit, high from line 0 to 255",             0, false, [](const Asked &, int l) { return one_bit(l < 256); } },
    { "one bit, high from line 256 on",             256, false, [](const Asked &, int l) { return one_bit(l >= 256); } },
    { "one bit, low in the porch",                   10, false, [](const Asked &, int l) { return one_bit(l >= 10 && l < 330); } },
    { "one bit, high in the porch",                 330, false, [](const Asked &, int l) { return one_bit(l < 10 || l >= 330); } },
    { "one bit that turns in every refresh",          0, false, [](const Asked &q, int) { return one_bit((int)(q.lines / 340) & 1); } },
    { "one bit, and only with 35h",                 100, false, [](const Asked &q, int l) { return one_bit(q.te < 0 || (l >= 100 && l < 200)); } },
    { "line numbers after 1 bit",                   256, true,  [](const Asked &, int l) { return number(l, 1); } },
    { "line numbers after 1 bit, 0 in the porch",   256, true,  [](const Asked &, int l) { return number(l < 10 || l >= 330 ? 0 : l, 1) | 0xFFull << 39; } },
    { "line numbers after 0 bits",                  256, true,  [](const Asked &, int l) { return number(l, 0); } },
    { "line numbers after 9 bits, the rest noise",  256, true,  [](const Asked &, int l) { return number(l, 9) | (noise() & 0x7FFFFFFFFFull); } },
    { "the T-Deck's: the line of the last question", 256, true, [](const Asked &, int l) { static int last; const int is = last; last = l < 10 || l >= 330 ? 0 : l; return number(is, 1) | 0xFFull << 39; } },
    { "line numbers, but once 0 after pixels",      256, true,  [](const Asked &q, int l) { return number(q.first ? 0 : l, 1); } },      /* said of other ST7789 */
    { "line numbers, but 0 until 50 us after that", 256, true,  [](const Asked &q, int l) { static uint64_t t; if(q.first) t = now_ns(); return number(now_ns() - t < 50000 ? 0 : l, 1); } },
    { "one bit, but once low after pixels",           0, false, [](const Asked &q, int l) { return one_bit(l < 256 && !q.first); } },
    { "never answers",                               -1, false, nullptr },
    { "one bit, always high",                        -1, false, [](const Asked &, int) { return one_bit(true); } },
    { "one bit, low for the first question",         -1, false, [](const Asked &q, int) { return one_bit(!q.first); } },
    { "lines since the question",                    -1, false, [](const Asked &q, int) { return number((int)(q.wait_us / 49), 1); } },
    { "our own 44h",                                 -1, false, [](const Asked &q, int) { return number(q.tear_line, 1); } },
    { "nonsense",                                    -1, false, [](const Asked &, int) { return noise(); } },
    { "one bit, every 10 ms",                        -1, false, [](const Asked &, int) { return one_bit(now_ns() / 5000000 & 1); } },
    { "one bit, every 25 ms",                        -1, false, [](const Asked &, int) { return one_bit(now_ns() / 12500000 & 1); } },
    { "one bit, 1 of 20 answers wrong",              -1, false, [](const Asked &, int l) { return one_bit((l < 256) ^ !(rand() % 20)); } },
    { "one bit, up to 2 ms early or late",           -1, false, [](const Asked &q, int l) { return one_bit(l > 100 + (int)((uint32_t)(q.lines / 340) * 2654435761u >> 26) && l < 300); } },
};
static void panel_is(int i)
{
    const auto says = PANEL[i].says;
    if(!says) { g_panel_says = nullptr; return; }
    g_panel_says = [says](const Asked &q, uint64_t &b) {
        b = q.cmd == 0x04 ? 0x858552ull << 39 : q.cmd == 0x45 ? says(q, (int)fmod(q.lines, 340)) : 0x9C00ull << 48;
        return true;
    };
}
static int panel_place(int i) { return ((LZ_PHASE_TOP - PANEL[i].rises) % 340 + 340) % 340; }      /* lines from the rise to the first visible line */
/* how far beside the truth the lock is, in lines */
static double lock_off_by(int i)
{
    const uint32_t us = micros();
    const double lines = panel_lines((double)now_ns() - (double)(int32_t)(us - g_lock.rise) * 1000) - PANEL[i].rises;
    return lines - round(lines / 340) * 340;
}
enum { T_DECK = 10 };
static void lock_on_for(double place_off)                /* its display, and the place of the refresh is this wrong */
{
    char b[1200];
    panel_is(T_DECK);
    lz_disp_cmd("lock on", b, sizeof b);
    lvgl_frame(false);                                   /* it has left a pixel */
    snd_idle();
    if(g_lock.state != LZ_LOCK_ON) sim_error("no lock: %s", b);
    g_lock.place = (int16_t)(((int)(panel_place(T_DECK) + place_off) % 340 + 340) % 340);
}
/* `disp read`, `disp lock on` and `place` with each of them, by clocks that are right or not. The
 * frames after that must keep away from the refresh, and the picture must be right. */
static void ask(void)
{
    char b[1200], r[1200];
    start(DS_PACED);
    radio_air(true, RF_FREQ_MHZ, RF_SF);
    faults_clear();
    static const double CLOCK[] = { 49000, 48510, 49490, 47530, 50470 };
    for(int i = 0; i < (int)std::size(PANEL); i++) {
        const auto &p = PANEL[i];
        const double lp = CLOCK[i % 5];
        panel_clock(lp, i % 3 == 2 ? 0.002 : 0);
        panel_is(i);
        g_flash_bytes.clear();
        memset(&g_lock_cfg, 0, sizeof g_lock_cfg);
        if(g_verbose) printf("==== %s, %.0f ns a line\n", p.name, lp);
        lz_disp_cmd("read", r, sizeof r);
        if(g_verbose) printf("%s", r);
        lz_disp_cmd("lock on", b, sizeof b);
        if(g_verbose) printf("%s", b);
        const bool want = p.rises >= 0, is = g_lock.state == LZ_LOCK_ON;
        bool ok = want == is && want == !strncmp(r, "[ok]", 4) && want == !!g_lock_cfg.on;
        printf("%-46s", p.name);
        if(is && want) {
            const double off = lock_off_by(i), line = g_lock.period_ns / 340.0;
            printf(": in step, off by %+.1f lines, %.0f ns a line (%.0f)", off, line, lp);
            ok &= fabs(off) < 8 && fabs(line - lp) < lp / 250 && (g_lock.place >= 0) == p.counts;
            if(!p.counts) {                              /* by eye */
                eyes_open(true, true);
                lz_disp_cmd("lock place", b, sizeof b);
                g_on_px = nullptr;
                if(g_verbose) printf("%s  white at %.0f\n", b, white_at());
            }
            const int place = g_lock.place;
            printf(", place %d (%d)", place, panel_place(i));
            ok &= place >= 0 && abs((place - panel_place(i) + 510) % 340 - 170) < 20 && g_lock_cfg.place == place;
            /* as after a restart */
            send_mode(DS_FAST);
            memset(&g_lock_cfg, 0, sizeof g_lock_cfg);
            lock_load();
            send_mode(DS_PACED);
            for(int k = 0; k < 40 && g_lock.state != LZ_LOCK_ON; k++) delay(10);
            ok &= g_lock.state == LZ_LOCK_ON && g_lock.place == place;
            /* lines between the refresh and the pixels that are written */
            static double lo, hi;
            lo = 340; hi = 0;
            g_on_px = [](int x, int, uint64_t t) { const double d = fmod(panel_lines(t) - LZ_PHASE_TOP - x + 340, 340); lo = std::min(lo, d); hi = std::max(hi, d); };
            for(int k = 0; k < 60; k++) { scroll_frame(25); lz_disp_release(); yield(); }
            snd_idle();
            g_on_px = nullptr;
            printf(", pixels %.0f to %.0f lines after the refresh", lo, hi);
            ok &= lo > 40 && hi < 300;
        } else {
            printf(": %s", is ? "in step" : "no lock");
            for(int k = 0; k < 5; k++) { scroll_frame(25); lz_disp_release(); }
        }
        lvgl_frame(false);
        check("after the questions");
        lz_disp_cmd("lock off", b, sizeof b);
        const uint32_t asked = g_panel_asked;
        delay(5000);
        ok &= g_panel_asked == asked && !g_lock_cfg.on && g_lock.state == LZ_LOCK_OFF;
        printf("%s\n", ok ? "" : ", WRONG");
        if(!ok) g_fail = true;
    }
    faults_print("  ");
    guard_print();
}
/* In step for a long time: the display's clock goes to and fro, the radio hops, the card is written on
 * the other core, somebody pulls the selects low, lists move and rest. Then the display stops
 * answering for a while, and the screen is dark for a while. */
static void lock(int secs)
{
    static volatile bool card, writes;
    char b[1200];
    start(DS_PACED);
    faults_clear();
    HX.every_us = 50000;
    xTaskCreatePinnedToCore(hopper, "hop", 0, nullptr, 10, nullptr, 1);
    xTaskCreatePinnedToCore([](void *) { for(;;) { writes = card; if(writes) card_round(2000); writes = false; delay(1 + rnd(20)); } }, "appstore", 0, nullptr, 1, nullptr, 0);
    G = { 2, false, false, false, 0 };
    auto stretch = [&](const char *name, int i, double seconds, double most, int clear) {        /* so many lines between the pixels and the refresh; 0: somebody else keeps the bus too long */
        const uint64_t t0 = now_ns(), ns = g_panel_ns;
        const uint32_t asked = g_panel_asked, lost = g_lock.lost;
        double worst = 0, on = 0, n = 0, lo = 340, hi = 0;
        static bool placed;                              /* frames that began while it was in step */
        placed = false;
        g_on_px = [&](int x, int, uint64_t t) { if(!placed) return; const double d = fmod(panel_lines(t) - LZ_PHASE_TOP - x + 340, 340); lo = std::min(lo, d); hi = std::max(hi, d); };
        while(now_ns() - t0 < seconds * 1e9) {
            const bool in = g_lock.state == LZ_LOCK_ON && g_panel_says;
            n++; on += in;
            if(in) worst = std::max(worst, fabs(lock_off_by(i)));
            if(!in) placed = false;
            if((now_ns() / 3000000000ull) & 1) { scroll_frame(25); if(in) { snd_idle(); placed = true; } }
            else delay(5);
            if(rnd(100) == 0) { snd_idle(); placed = false; lvgl_frame(false); snd_idle(); }      /* these bands go by rows */
            if(rnd(100) == 0) check(name);
        }
        snd_idle();
        g_on_px = nullptr;
        const double s = (now_ns() - t0) / 1e9;
        const bool ok = worst < most && (!clear || (lo > clear && hi < 340 - clear));
        printf("%-46s %4.0f s: in step %3.0f %%, off by %4.1f lines at most, lost %u times; %.1f questions a second, %.2f ms a second; pixels %.0f to %.0f lines after the refresh%s\n",
               name, s, 100 * on / n, worst, g_lock.lost - lost, (g_panel_asked - asked) / s, (g_panel_ns - ns) / 1e6 / s, lo, hi, ok ? "" : ", WRONG");
        if(!ok) g_fail = true;
        return on / n;
    };
    static const struct { int panel; double clock; } RUN[] = { { 0, 0.988 }, { 2, 1 }, { 7, 1.03 }, { T_DECK, 1.016 } };      /* the last as measured */
    for(const auto &run : RUN) {
        const int i = run.panel;
        printf("%s\n", PANEL[i].name);
        panel_clock(49000 * run.clock);
        panel_is(i);
        lz_disp_cmd("lock on", b, sizeof b);
        lvgl_frame(false);
        g_lock.place = g_lock_cfg.place = (int16_t)panel_place(i);
        if(stretch("  at a steady pace", i, secs, 25, 40) < 1) g_fail = true;
        card = true;
        if(stretch("  the card is written", i, secs, 25, 0) < 1) g_fail = true;
        card = false;
        while(writes) delay(1);
        if(faults()) { faults_print("  "); g_fail = true; }
        G.stop = G.done = false;
        xTaskCreatePinnedToCore(rogue, "rogue", 0, nullptr, 12, nullptr, 1);
        g_rogue = true;
        if(stretch("  and somebody pulls the selects low", i, 10, 40, 0) < 0.2) g_fail = true;       /* it may lose it: the bus is hardly ever free */
        G.stop = true;
        while(!G.done) delay(1);
        digitalWrite(RADIO_CS, HIGH); digitalWrite(SDCARD_CS, HIGH);
        g_rogue = false;
        if(g_fault[F_TWO].n || g_snd_sel.missed) { faults_print("  "); g_fail = true; }
        faults_clear();                                  /* the others are what it did itself */
        if(!radio_ok()) { sim_error("radio: %s", radio_state()); radio_begin(); }
        g_panel_says = nullptr;
        if(stretch("  no answer", i, 20, 1e9, 0) > 0 || g_lock.state == LZ_LOCK_ON) g_fail = true;
        panel_is(i);
        for(int k = 0; k < 6000 && g_lock.state != LZ_LOCK_ON; k++) delay(10);
        if(stretch("  it answers again", i, 10, 25, 40) < 1) g_fail = true;
        g_dimmed = true;
        delay(3000);
        const uint32_t asked = g_panel_asked;
        delay(20000);
        if(g_panel_asked != asked) { printf("  %u questions in the dark, WRONG\n", g_panel_asked - asked); g_fail = true; }
        g_dimmed = false;
        delay(700);
        if(stretch("  after the dark", i, 10, 25, 40) < 1) g_fail = true;
        if(g_verbose) { lz_disp_cmd("", b, sizeof b); printf("%s", b); }
        lz_disp_cmd("lock off", b, sizeof b);
    }
    panel_clock(49000, 0.01, 60);
    panel_is(0);
    lz_disp_cmd("lock on", b, sizeof b);
    lvgl_frame(false);
    g_lock.place = (int16_t)panel_place(0);
    puts("one bit, and the clock goes 1 % to and fro in a minute");
    if(stretch("  120 s", 0, 120, 40, 20) < 1) g_fail = true;
    faults_print("  ");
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
         "         list <paced|fast|old> [screen] [ms composing] [ms beside it] [px per frame] [us per new row]\n"
         "         sweep <paced|fast|old> | guard <seconds> [broken] | rogue <seconds> | nochip <paced|old> | strobe | ask | lock [seconds]\n"
         "list: HOPS=50000 lets a task of the radio's own change the channel, CLOCK=1 WOBBLE=1 a display that is 1 % slower and goes\n"
         "1 % to and fro. list and run: LOCK=0 `disp lock` with a place that is 0 lines wrong");
    return 2;
}
int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IOLBF, 0);
    if(getenv("V")) g_verbose = atoi(getenv("V"));
    if(getenv("SEED")) g_seed = (uint32_t)atoi(getenv("SEED"));
    if(getenv("FLASH_NS")) g_flash_ns = (uint32_t)atoi(getenv("FLASH_NS"));
    if(getenv("WAKE_NS")) g_wake_ns = (uint32_t)atoi(getenv("WAKE_NS"));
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
#if HAS_LOCK
        else if(w == "ask") ask();
        else if(w == "lock") lock(atoi(arg(2, "20").c_str()));
#endif
#if HAS_STROBE
        else if(w == "strobe") strobe();
#endif
#if HAS_SENDER
        else if(w == "sweep") sweep(mode(arg(2, "paced")));
        else if(w == "list") list(mode(arg(2, "paced")), arg(3, "chat"), atof(arg(4, "0").c_str()), atof(arg(5, "0").c_str()), atoi(arg(6, "6").c_str()), atoi(arg(7, "-1").c_str()));
#endif
        else ok = false;
    });
    if(!ok) { usage(); fflush(stdout); _exit(2); }
    bool bad = g_fail || faults() || C.bad || g_wrong || g_sim_errors || !radio_ok();
    if(bad) printf("FAILED:%s%s%s%s%s%s\n", g_fail ? " a result" : "", faults() ? " bus faults" : "", C.bad ? " the card" : "", g_wrong ? " the picture" : "",
                   g_sim_errors ? " the simulation" : "", radio_ok() ? "" : " the radio");
    else puts("ok");
    fflush(stdout);
    _exit(bad);
}
