/**
 * LimitlezzOS — LilyGO T-Deck hardware target (ESP32-S3).
 *
 * Bring-up (spec phase 1.0/1.4 — UI portion):
 *   - board power rail (GPIO 10 must go HIGH before peripherals respond)
 *   - ST7789 320x240 over SPI via LovyanGFX (config below — the driver
 *     Meshtastic uses on the T-Deck; manages the shared SPI bus cleanly)
 *   - I2C keyboard (ESP32-C3 slave @ 0x55) — returns one ASCII char per poll
 *   - trackball: 4 direction pins pulse on roll; click on GPIO 0
 *   - touch: GT911 capacitive @ 0x5D (alt 0x14), INT GPIO 16
 *
 * Radio stacks, Lua VM, and the rest of the backend land behind the
 * mock data layer in src/ui/data.c (spec phases 1.3+).
 */
#ifdef LZ_TARGET_TDECK

#include <Arduino.h>
#include <Wire.h>
#include <SPI.h>
#include <soc/spi_struct.h>

/* Display speed (Liquid UI 60 FPS work). LZ_DISP_FAST=1: SPI 80 MHz, partial
 * refresh in internal-RAM bands, DMA flush. LZ_DISP_FAST=0: the proven 40 MHz
 * full-frame path (two PSRAM framebuffers).
 * Override with -D LZ_DISP_FAST=0 if a panel is unstable at 80 MHz. */
#ifndef LZ_DISP_FAST
#define LZ_DISP_FAST 1
#endif
#ifndef LZ_DISP_SPI_HZ
#define LZ_DISP_SPI_HZ (LZ_DISP_FAST ? 80000000 : 40000000)
#endif
#include <errno.h>
#include <sys/stat.h>
#include <SD.h>
#include <FFat.h>
#include <Preferences.h>
#include "loop_watchdog.h"
#include <esp_ota_ops.h>
#include <esp_timer.h>
#include <driver/gpio.h>
#include <soc/gpio_periph.h>
#include <soc/io_mux_reg.h>
#include <esp_image_format.h>
#include <esp_sntp.h>
#define LGFX_USE_V1
#include <LovyanGFX.hpp>
#include "lvgl.h"
#include "ui/ui.h"
#include "ui/scroller.h"
#include "ui/lq/lq.h"
#include "ui/perf/lz_perf.h"
#include "ui/pix/lz_pix.h"
#include "services/mesh.h"
#include "services/wifi.h"
#include "services/debug_trace.h"
#include "services/debug_mirror.h"
#include "services/disp_phase.h"
#include "input_tdeck.h"
#include "sd_bus.h"

extern "C" volatile bool lz_radio_shares_bus;    /* radio_hop.h: both networks are on */

/* device debug hooks (debug_device_tdeck.cpp) */
extern "C" void lz_dbg_device_begin(void);
extern "C" void lz_dbg_frame_done(void);
extern "C" int  lz_dbg_fps(void);
extern "C" int  lz_dbg_free_heap_kb(void);
extern "C" void lz_dbg_device_tick(uint32_t loop_ms, uint32_t svc_ms, uint32_t lvgl_ms);
extern "C" void lz_dbg_describe_point(int x, int y, char *out, size_t cap) __attribute__((weak));

/* All pins verified against LilyGO T-Deck (Xinyuan-LilyGO/T-Deck utilities.h)
 * and meshtastic/firmware variants/esp32s3/t-deck/variant.h. */
#define BOARD_POWERON      10    /* master peripheral power rail — HIGH first  */
#define BOARD_I2C_SDA      18
#define BOARD_I2C_SCL      8

/* one SPI bus shared by TFT + SD + LoRa */
#define BOARD_SPI_SCK      40
#define BOARD_SPI_MOSI     41
#define BOARD_SPI_MISO     38
#define BOARD_TFT_CS       12
#define BOARD_TFT_DC       11
#define SDCARD_CS          39
#define RADIO_CS           9

#define BOARD_BL_PIN       42    /* display backlight (LEDC PWM) */
#define BL_LEDC_CH         7
#define BL_LEDC_FREQ       44100
#define BL_LEDC_BITS       8

#define TRACKBALL_UP       3
#define TRACKBALL_DOWN     15
#define TRACKBALL_LEFT     1
#define TRACKBALL_RIGHT    2
#define TRACKBALL_CLICK    0     /* shared with BOOT strapping pin */
#define TOUCH_INT          16
#define KB_BL_PIN          46    /* keyboard backlight enable (Meshtastic KB_BL) */
#define KB_BL_TIMEOUT_MS   8000  /* Auto: stay lit this long after input */
/* lz_backend_ok / lz_backend_begin_state declared in services/mesh.h */

/* GT911 reports panel-native portrait coordinates (240x320); the display runs
 * landscape (rotation 1). The transform is runtime-adjustable so it can be
 * calibrated live over serial (`touch ...`) without reflashing. */
static int  g_touch_swap = 1;            /* swap X/Y (portrait->landscape) */
static int  g_touch_invx = 0;
static int  g_touch_invy = 1;
static bool g_touch_debug = false;       /* log raw + mapped coords per touch */
static volatile int g_touch_raw_x, g_touch_raw_y, g_touch_map_x, g_touch_map_y;

extern "C" void lz_touch_set_transform(int swap, int invx, int invy)
{
    if(swap >= 0) g_touch_swap = swap ? 1 : 0;
    if(invx >= 0) g_touch_invx = invx ? 1 : 0;
    if(invy >= 0) g_touch_invy = invy ? 1 : 0;
}
extern "C" void lz_touch_set_debug(bool on) { g_touch_debug = on; }
extern "C" int  lz_touch_info(char *buf, int n)
{
    return snprintf(buf, n, "swap=%d invx=%d invy=%d  last raw=(%d,%d) -> (%d,%d)  debug=%s",
                    g_touch_swap, g_touch_invx, g_touch_invy,
                    g_touch_raw_x, g_touch_raw_y, g_touch_map_x, g_touch_map_y,
                    g_touch_debug ? "on" : "off");
}

/* touch-calibration capture: 3 raw points (TL, TR, BL) -> swap/invert transform.
 * Tap edges are detected in touch_read_cb and processed in loop() (g_cal_pending),
 * never inside the LVGL input callback. */
extern "C" void lz_store_save_touch(int swap, int invx, int invy);
extern "C" bool lz_store_load_touch(int *swap, int *invx, int *invy);
static volatile bool g_cal_pending;
static volatile int  g_cal_px, g_cal_py;
static bool g_touch_down;
static bool g_ignore_touch;        /* swallow presses until the finger lifts (post-cal) */
static int  g_cal_rx[3], g_cal_ry[3];

static void touchcal_register(int rx, int ry)
{
    int step = (S.cal_step >= 0 && S.cal_step <= 2) ? S.cal_step : 0;
    g_cal_rx[step] = rx; g_cal_ry[step] = ry;
    if(step < 2) { S.cal_step = step + 1; lz_rebuild(); return; }

    /* derive the transform from the three taps */
    int dx_tx = g_cal_rx[1] - g_cal_rx[0], dx_ty = g_cal_ry[1] - g_cal_ry[0];  /* +screenX */
    int swap = (abs(dx_ty) > abs(dx_tx)) ? 1 : 0;
    int sxd  = swap ? dx_ty : dx_tx;
    int invx = (sxd < 0) ? 1 : 0;
    int dy_tx = g_cal_rx[2] - g_cal_rx[0], dy_ty = g_cal_ry[2] - g_cal_ry[0];  /* +screenY */
    int syd  = swap ? dy_tx : dy_ty;
    int invy = (syd < 0) ? 1 : 0;

    lz_touch_set_transform(swap, invx, invy);
    lz_store_save_touch(swap, invx, invy);
    Serial.printf("[ok] touch calibrated: swap=%d invx=%d invy=%d\n", swap, invx, invy);
    S.cal_step = 0;
    g_ignore_touch = true;          /* don't let the finishing tap click the Settings screen */
    lz_back();
}

/* ---- LovyanGFX config for the LilyGO T-Deck ST7789V (landscape 320x240) ----
 * ST7789 on the shared SPI bus (SCK40/MOSI41/MISO38), CS12/DC11, invert on,
 * bus_shared so it coexists with SD + LoRa. Matches Meshtastic's T-Deck LGFX. */
class LGFX : public lgfx::LGFX_Device {
    /* The panel has no reset line, so a restart leaves it as it was, whatever that is, and the
     * library's start list names only some of its registers. So a software reset comes first. */
    struct Panel : lgfx::Panel_ST7789 {
        const uint8_t *getInitCommands(uint8_t n) const override
        {
            static constexpr uint8_t RESET[] = { CMD_SWRESET, 0 + CMD_INIT_DELAY, 130, 0xFF, 0xFF };      /* 120 ms until it may leave sleep mode */
            return n ? lgfx::Panel_ST7789::getInitCommands(n - 1) : RESET;
        }
    } _panel;
    lgfx::Bus_SPI      _bus;
    enum { MAD_MX = 0x40, MAD_MV = 0x20, MAD_BGR = 0x08, MAD_MH = 0x04 };
    static uint32_t be(int v) { return (uint32_t)((v >> 8 & 255) | (v & 255) << 8); }
public:
    LGFX() {
        { auto c = _bus.config();
          c.spi_host    = SPI2_HOST;     /* FSPI */
          c.spi_mode    = 0;
          c.freq_write  = LZ_DISP_SPI_HZ;
          c.freq_read   = 6000000;       /* ST7789 read clock: 150 ns minimum */
          c.spi_3wire   = false;
          c.use_lock    = true;
          c.dma_channel = SPI_DMA_CH_AUTO;
          c.pin_sclk    = 40;
          c.pin_mosi    = 41;
          c.pin_miso    = 38;
          c.pin_dc      = BOARD_TFT_DC;
          _bus.config(c);
          _panel.setBus(&_bus);
        }
        { auto c = _panel.config();
          c.pin_cs          = 12;
          c.pin_rst         = -1;
          c.pin_busy        = -1;
          c.panel_width     = 240;
          c.panel_height    = 320;
          c.offset_x        = 0;
          c.offset_y        = 0;
          c.offset_rotation = 0;
          c.readable        = false;
          c.invert          = true;      /* T-Deck panel needs INVON */
          c.rgb_order       = false;
          c.dlen_16bit      = false;
          c.bus_shared      = true;      /* shares the bus with SD + LoRa */
          _panel.config(c);
        }
        setPanel(&_panel);
    }

    void reg(uint8_t cmd, const uint8_t *d, int n)
    {
        _bus.writeCommand(cmd, 8);
        for(int i = 0; i < n; i++) _bus.writeData(d[i], 8);
    }

    /* raw access for the sender task (disp_send.h). LovyanGFX does not hear of
     * the new window and layout: setRotation() before using it normally again.
     * by_rows: rotation 1, else 6 (the same picture, x and y exchanged). The
     * byte order only says how bytes are read; what is on the screen stays. */
    void layout(bool by_rows, bool low_first)
    {
        const uint8_t madctl = MAD_MX | MAD_MH | MAD_BGR | (by_rows ? MAD_MV : 0);
        const uint8_t colmod = 0x55;
        reg(0x36, &madctl, 1);
        reg(0x3A, &colmod, 1);
        order(low_first);
    }
    void order(bool low_first)              /* RAMCTRL; the datasheet has low byte first for 16-bit colour only */
    {
        const uint8_t ramctrl[] = { 0x00, (uint8_t)(low_first ? 0xC8 : 0xC0) };
        reg(0xB0, ramctrl, sizeof ramctrl);
    }
    void window(int c0, int c1, int r0, int r1)
    {
        _bus.writeCommand(0x2A, 8);
        _bus.writeData(be(c0) | be(c1) << 16, 32);
        _bus.writeCommand(0x2B, 8);
        _bus.writeData(be(r0) | be(r1) << 16, 32);
        _bus.writeCommand(0x2C, 8);
    }
    void pixels(const uint8_t *px, uint32_t bytes) { _bus.writeBytes(px, bytes, true, true); }

    /* 340 lines of 49 us = 16.66 ms: 60.0 Hz. LovyanGFX 1.3.1 leaves both
     * registers alone (older ones did not) and this panel has no reset line, so
     * they would keep whatever an earlier firmware wrote. disp_phase.h counts on
     * these values. */
    void set_timing(void)
    {
        static const uint8_t porch[] = { LZ_PHASE_TOP, LZ_PHASE_LINES - LZ_PHASE_VISIBLE - LZ_PHASE_TOP, 0x00, 0x33, 0x33 };
        static const uint8_t rate[] = { 0x0F };
        startWrite();
        reg(0xB2, porch, sizeof porch);
        reg(0xC6, rate, sizeof rate);
        endWrite();
    }
};

static LGFX lcd;
#if LZ_DISP_FAST
/* Two render bands in internal RAM: LVGL draws into one while DMA sends the
 * other. PSRAM framebuffers cost a cache-line read and write-back for every
 * layer drawn, and could not be handed to DMA, so each flush was copied and
 * waited for by the CPU. 48 rows: five bands per full frame (fewer rows = more
 * widget-tree walks), and one band stays under the 32 KB limit of a single
 * SPI transfer. Static, so no allocation can fail or split the DMA heap. */
#define LZ_BAND_ROWS 48
static_assert(LZ_W * LZ_BAND_ROWS * sizeof(lv_color_t) <= 32768, "band must fit one SPI DMA transfer");
static WORD_ALIGNED_ATTR lv_color_t band_mem[2][LZ_W * LZ_BAND_ROWS];
#else
static lv_color_t draw_buf_mem[LZ_W * 40];   /* internal-RAM fallback */
#endif

/* ---- render/flush timing for the `perf` serial command (LVGL monitor_cb) ---- */
static uint32_t g_perf_frames, g_perf_ms, g_perf_px, g_perf_t0, g_perf_max_ms;
extern "C" void lz_disp_release(void);
static void perf_frame(uint32_t time_ms, uint32_t px);

static void monitor_cb(lv_disp_drv_t *drv, uint32_t time_ms, uint32_t px)
{
    (void)drv;
    /* Without the sender task this one holds the bus: free it now, the timers
     * after it in the same lv_timer_handler() call can send a message or read the
     * card. With it there is nothing to wait for. */
    LZ_STAGE(LAST);
    lz_disp_release();
    LZ_STAGE_END(LAST);
    lz_sc_time(LZ_SC_T_LVGL, time_ms * 1000);
    lz_sc_lvgl_frame();                  /* it asks what took so long: before the next line */
    lz_prof_frame(px);
    perf_frame(time_ms, px);
}

static void perf_frame(uint32_t time_ms, uint32_t px)
{
    if(!g_perf_t0) g_perf_t0 = millis();
    g_perf_frames++;
    lz_dbg_frame_done();
    g_perf_ms += time_ms;
    g_perf_px += px;
    if(time_ms > g_perf_max_ms) g_perf_max_ms = time_ms;
}

/* report and reset: frames/s over the window, average render+flush time and
 * pixels per refresh. `perf` on the serial console. */
extern "C" int lz_disp_perf(char *buf, int n)
{
    uint32_t win = g_perf_t0 ? millis() - g_perf_t0 : 0;
    uint32_t f = g_perf_frames;
    int k = snprintf(buf, n,
        "display: %s, SPI %u MHz\n"
        "refreshes %u in %u ms (%.1f/s while drawing)\n"
        "avg %.1f ms per refresh (max %u), avg %u px (full frame = %u)\n",
        LZ_DISP_FAST ? "internal bands + DMA" : "full-frame",
        (unsigned)(LZ_DISP_SPI_HZ / 1000000), (unsigned)f, (unsigned)win,
        f && g_perf_ms ? 1000.0 * f / g_perf_ms : 0.0,
        f ? (double)g_perf_ms / f : 0.0, (unsigned)g_perf_max_ms,
        (unsigned)(f ? g_perf_px / f : 0), (unsigned)(LZ_W * LZ_H));
    g_perf_frames = g_perf_ms = g_perf_px = g_perf_max_ms = 0;
    g_perf_t0 = 0;
    return k;
}

extern "C" uint32_t lz_tick_ms(void) { return millis(); }

void lz_cli_begin(void);                 /* serial console (serial_cli.cpp) */
void lz_cli_poll(void);
extern "C" void lz_mtc_poll(void);       /* Meshtastic companion bridge (mt_companion.cpp) */
extern "C" void lz_mtc_ble_begin(void);
extern "C" void lz_mtc_ble_poll(void);
extern "C" bool lz_mcc_usb_active(void); /* MeshCore companion bridge (mc_companion.cpp) */
extern "C" void lz_mcc_usb_poll(void);

#if LZ_DISP_FAST
typedef uint32_t __attribute__((may_alias)) u32a;

/* RGB565 to the panel's byte order, in place */
static void swap_px(lv_color_t *px, uint32_t n) { lz_pix_swap((uint16_t *)px, n); }

static uint32_t g_paused_ms;             /* when this task last slept for a tick or more: loop() */
#include "disp_send.h"
/* 0: no sender task, the UI task sends the picture itself (`disp send old`) */
#ifndef LZ_DISP_TASK
#define LZ_DISP_TASK 1
#endif

/* How pixels get to the panel. `disp send` on the serial console. */
enum { DS_PACED, DS_FAST, DS_OLD, DS_COUNT };
static const char *const DS_NAME[DS_COUNT] = { "paced", "fast", "old" };
static int g_send = DS_OLD;              /* until the sender task runs */
static bool g_panel_swaps;               /* `disp swap panel`: sent as they lie in memory (with the sender task) */

static bool cpu_swaps(void) { return g_send == DS_OLD || !g_panel_swaps; }
/* finished pixels to the byte order they are sent in, in place */
static void to_panel(lv_color_t *px, uint32_t n) { if(cpu_swaps()) swap_px(px, n); }

/* ---- waiting for the wire (`disp send old`) ----
 * How long a transfer takes is known when it starts, so the task sleeps through
 * it instead of asking the chip over and over: other tasks get that time. A tick
 * is too coarse for this (1 ms), so a timer wakes the task just before the end. */
static SemaphoreHandle_t  g_nap;
static esp_timer_handle_t g_nap_timer;
static uint32_t g_sent_at, g_sent_us;    /* the running transfer */

static void nap_wake(void *) { xSemaphoreGive(g_nap); }
static void nap_init(void)
{
    esp_timer_create_args_t a = {};
    a.callback = nap_wake;
    a.name = "wire";
    g_nap = xSemaphoreCreateBinary();
    if(esp_timer_create(&a, &g_nap_timer) != ESP_OK) g_nap_timer = NULL;
}
/* sleep until the running transfer is about to end; at once if there is none */
static void disp_nap(void)
{
    if(!g_nap || !g_nap_timer || !lcd.dmaBusy()) return;
    int32_t left = (int32_t)(g_sent_at + g_sent_us - micros()) - 60;       /* 60 us: waking up */
    if(left < 100) return;
    xSemaphoreTake(g_nap, 0);
    if(esp_timer_start_once(g_nap_timer, (uint64_t)left) != ESP_OK) return;
    if(xSemaphoreTake(g_nap, pdMS_TO_TICKS(left / 1000 + 3)) != pdTRUE) esp_timer_stop(g_nap_timer);
    if(left >= 2000) g_paused_ms = millis();
}
static void disp_wait(void) { disp_nap(); lcd.waitDMA(); }
static void disp_send(int x, int y, int w, int h, lv_color_t *px)
{
    lcd.pushImageDMA(x, y, w, h, (lgfx::swap565_t *)px);
    g_sent_at = micros();
    g_sent_us = (uint32_t)((uint64_t)(w * h) * 16000000u / LZ_DISP_SPI_HZ);
}

/* ---- `disp send old`: this task sends, and holds the bus ----
 * Held from the start of a transfer to the next flush, so while LVGL draws. It
 * is always free outside a refresh: a radio or SD call on this same task would
 * otherwise wait for itself. g_hold_max: longest hold. */
static uint32_t g_hold_t0, g_hold_max;
static void disp_bus_take(void)
{
    if(lcd.getStartCount() > 0) return;
    lcd.startWrite();
    g_hold_t0 = micros();
}
static void disp_bus_drop(void)
{
    if(lcd.getStartCount() == 0) return;
    disp_wait();
    uint32_t held = micros() - g_hold_t0;
    if(held > g_hold_max) g_hold_max = held;
    lcd.endWrite();
}

/* ---- whole-frame changes (another screen) ----
 * The panel refreshes along the landscape X axis, a column at a time, while LVGL
 * draws and we send rows. A change sent that way always crosses the refresh: a
 * diagonal tear, and in bands with rendering in between it is spread over two or
 * three passes. So a refresh that covers the screen is composed in PSRAM first
 * and then sent in one go, by columns (rotation 6 is rotation 1 without the
 * row/column exchange), alongside the refresh and at nearly its speed. The two
 * then only meet if the send starts just as a pass does: disp_phase.h. There is
 * no TE pin to wait for (the T-Deck's LCD connector has none).
 * Smaller updates keep going straight out.
 *   direct  everything in bands as it is rendered (fastest, tears)
 *   whole   composed, sent by rows in one go (one diagonal tear)
 *   scan    composed, sent by columns; a few % of changes can show one tear
 *   sync    scan, plus a look at the refresh position (GSCAN) to avoid those.
 * scan is the default until the readback is proven on the panel: reading GSCAN
 * is reported to stop the refresh of a related chip (ST7796S), so it is only
 * done once `disp mode sync` asks for it. */
enum { DM_DIRECT, DM_WHOLE, DM_SCAN, DM_SYNC, DM_COUNT };
static const char *const DM_NAME[DM_COUNT] = { "direct", "whole", "scan", "sync" };
static int         g_disp_mode = DM_SCAN;
static lv_color_t *g_frame;              /* PSRAM; pixels in the order they are sent */
static bool        g_composing;          /* this refresh goes to g_frame */
static bool        g_by_columns;         /* how g_frame is laid out */
static lz_phase_cal_t g_cal_phase;
static uint32_t    g_send_us = 15700, g_wait_us, g_whole_n, g_phase_bad;

static uint32_t gscan_raw(uint32_t *us)      /* and about when */
{
    *us = micros();
    return __builtin_bswap32(lcd.getPanel()->readCommand(0x45, 0, 4));
}

/* A question to the panel on its own data line, all that many modules have: the answer comes
 * back on MOSI. For 0.1 ms clock and data leave the SPI peripheral and are moved by hand, in
 * the order of the datasheet (ST7789V3, 8.3.3). Our side lets go of the data line while the
 * clock of the command's last bit is still high. The panel drives it from the falling edge
 * on, until its select goes up. The bus is taken as for pixels, so the other two selects stay
 * high. Only with the sender idle. Returns the 32 bits after the command, the first on top;
 * *us: when the command was through. */
static uint32_t panel_ask(uint8_t cmd, uint32_t *us)
{
    const uint32_t sck = 1u << (BOARD_SPI_SCK - 32), sda = 1u << (BOARD_SPI_MOSI - 32), cs = 1u << BOARD_TFT_CS, dc = 1u << BOARD_TFT_DC;
    uint32_t v = 0;
    snd_take();
    const uint32_t sck_from = GPIO.func_out_sel_cfg[BOARD_SPI_SCK].val, sda_from = GPIO.func_out_sel_cfg[BOARD_SPI_MOSI].val;
    GPIO.out_w1ts = cs;                      /* nobody listens while the pins change hands */
    GPIO.out1_w1tc.val = sck | sda;
    GPIO.enable1_w1ts.val = sck | sda;
    GPIO.func_out_sel_cfg[BOARD_SPI_SCK].val = SIG_GPIO_OUT_IDX;
    GPIO.func_out_sel_cfg[BOARD_SPI_MOSI].val = SIG_GPIO_OUT_IDX;
    GPIO.out_w1tc = dc;
    GPIO.out_w1tc = cs;
    for(int i = 7; i >= 0; i--) {
        if(cmd >> i & 1) GPIO.out1_w1ts.val = sda; else GPIO.out1_w1tc.val = sda;
        delayMicroseconds(1);
        GPIO.out1_w1ts.val = sck;            /* the panel takes the bit */
        delayMicroseconds(1);
        if(!i) GPIO.enable1_w1tc.val = sda;  /* the line is the panel's */
        GPIO.out1_w1tc.val = sck;
    }
    *us = micros();
    GPIO.out_w1ts = dc;
    for(int i = 0; i < 32; i++) {
        delayMicroseconds(1);
        v = v << 1 | (GPIO.in1.val & sda ? 1 : 0);
        GPIO.out1_w1ts.val = sck;
        delayMicroseconds(1);
        GPIO.out1_w1tc.val = sck;            /* the panel sends the next one */
    }
    GPIO.out_w1ts = cs;                      /* and lets go */
    delayMicroseconds(1);
    GPIO.enable1_w1ts.val = sda;
    GPIO.func_out_sel_cfg[BOARD_SPI_SCK].val = sck_from;
    GPIO.func_out_sel_cfg[BOARD_SPI_MOSI].val = sda_from;
    snd_give();
    return v;
}
static_assert(BOARD_SPI_SCK >= 32 && BOARD_SPI_MOSI >= 32 && BOARD_TFT_CS < 32 && BOARD_TFT_DC < 32, "panel_ask() has them in these registers");

/* sample the refresh position over ~55 ms and see if it makes sense */
static bool phase_calibrate(uint32_t (*read)(uint32_t *us))
{
    static const int N = 80;
    uint32_t *raw = (uint32_t *)malloc(2 * N * sizeof(uint32_t));
    if(!raw) return false;
    for(int i = 0; i < N; i++) {
        raw[i] = read(&raw[N + i]);
        delayMicroseconds(690);
    }
    bool ok = lz_phase_calibrate(raw, raw + N, N, &g_cal_phase);
    uint32_t gap = 0;
    for(int i = 1; i < N; i++) gap = LV_MAX(gap, raw[N + i] - raw[N + i - 1]);
    if(!ok) Serial.printf("[--] scanline readback unusable (raw %08x %08x %08x %08x, asked every %u us or less)\n",
                          (unsigned)raw[0], (unsigned)raw[1], (unsigned)raw[N / 2], (unsigned)raw[N - 1], (unsigned)gap);
    free(raw);
    return ok;
}

/* before LVGL draws: is this another screen? Scrolling also redraws everything
 * (a list's body lies under the header too), but composing would cost it a third
 * of its frame rate, so only a rebuild counts. */
static void render_start_cb(lv_disp_drv_t *drv)
{
    (void)drv;
    g_composing = false;
    if(g_send != DS_OLD) snd_idle();     /* LVGL is about to draw into the bands */
    bool rebuilt = lz_ui_take_rebuilt();
    lv_disp_t *d = _lv_refr_get_disp_refreshing();
    if(!rebuilt || g_disp_mode == DM_DIRECT || !g_frame || !d) return;
    uint32_t px = 0;
    int last = -1;
    for(int i = 0; i < d->inv_p; i++)
        if(!d->inv_area_joined[i]) { px += lv_area_get_size(&d->inv_areas[i]); last = i; }
    if(last < 0 || px < LZ_W * LZ_H * 95 / 100) return;
    /* draw it all as one area, so g_frame never holds a stale rest. It has to be
     * the last open one: LVGL has already picked that to carry the final flush. */
    for(int i = 0; i < last; i++) d->inv_area_joined[i] = 1;
    lv_area_set(&d->inv_areas[last], 0, 0, LZ_W - 1, LZ_H - 1);
    g_by_columns = g_disp_mode != DM_WHOLE;
    g_composing = true;
}

/* one full-width band into g_frame */
static void compose_band(int y0, int h, lv_color_t *px)
{
    if(!g_by_columns) {
        memcpy(g_frame + LZ_W * y0, px, LZ_W * h * sizeof *px);
        return;
    }
    for(int x = 0; x < LZ_W; x++) {
        const uint16_t *s = (const uint16_t *)px + x;
        u32a *d = (u32a *)(g_frame + LZ_H * x + y0);     /* y0 and h are even: 48-row bands */
        for(int y = 0; y < h; y += 2, s += 2 * LZ_W) *d++ = s[0] | ((uint32_t)s[LZ_W] << 16);
    }
}
static_assert(LZ_BAND_ROWS % 2 == 0 && LZ_H % LZ_BAND_ROWS == 0, "bands must tile the screen in even rows");

/* hand a filled band to the sender task */
static void snd_rows(int buf, int x, int y, int w, int h)
{
    snd_job_t j = {};
    j.x = x; j.y[0] = y; j.w = w; j.h[0] = h;
    j.n = 1; j.at = buf * LZ_W * LZ_BAND_ROWS; j.frees = SND_BAND(buf);
    j.fl = SND_BY_ROWS | (cpu_swaps() ? 0 : SND_LE);
    snd_put(&j);
}
static void snd_strip(int buf, int x, int w, uint32_t slot, bool first)     /* full height; slot: column 0 */
{
    snd_job_t j = {};
    j.x = x; j.w = w; j.h[0] = LZ_H;
    j.n = 1; j.at = buf * LZ_W * LZ_BAND_ROWS; j.frees = SND_BAND(buf);
    j.fl = (cpu_swaps() ? 0 : SND_LE) | (g_send == DS_PACED ? SND_PACED : 0) | (first ? SND_WAIT : 0);
    j.slot = slot + (uint32_t)x * g_line_ns / 1000;
    snd_put(&j);
}

/* send g_frame through the two render bands (DMA cannot read PSRAM here): one is
 * filled while the other is on the wire. The bus is offered between the pieces. */
static void send_frame(void)
{
    const uint32_t piece = LZ_W * LZ_BAND_ROWS;
    const int w = g_by_columns ? LZ_H : LZ_W, rows = (int)piece / w;
    if(g_send != DS_OLD) snd_wait(SND_BAND(0));
    memcpy(band_mem[0], g_frame, sizeof band_mem[0]);
    to_panel(band_mem[0], piece);
    g_wait_us = 0;
    if(g_disp_mode == DM_SYNC && g_cal_phase.period_us) {
        if(g_send != DS_OLD) snd_idle();
        uint32_t us;
        int line = lz_phase_line(gscan_raw(&us), g_cal_phase.shift);
        if(line < 0) g_phase_bad++;
        g_wait_us = lz_phase_wait_us(line, g_cal_phase.period_us, g_send_us);   /* 0..~2 ms */
        if(g_wait_us) delayMicroseconds(g_wait_us);       /* bus is free meanwhile */
    }
    uint32_t t0 = micros();
    g_whole_n++;
    if(g_send != DS_OLD) {
        uint32_t slot = snd_frame_start();
        for(uint32_t i = 0; i < LZ_W * LZ_H / piece; i++) {
            int b = i & 1;
            if(i) {
                snd_wait(SND_BAND(b));
                memcpy(band_mem[b], g_frame + i * piece, sizeof band_mem[0]);
                to_panel(band_mem[b], piece);
            }
            if(g_by_columns) snd_strip(b, (int)i * rows, rows, slot, i == 0);
            else snd_rows(b, 0, (int)i * rows, LZ_W, rows);
        }
        g_send_us = micros() - t0;            /* the last piece is still under way */
        return;
    }
    disp_bus_take();
    if(g_by_columns) lcd.setRotation(6);
    for(uint32_t i = 0; i < LZ_W * LZ_H / piece; i++) {
        lv_color_t *b = band_mem[i & 1];
        if(i) {
            memcpy(b, g_frame + i * piece, sizeof band_mem[0]);
            to_panel(b, piece);
            disp_bus_drop();
            disp_bus_take();
        }
        disp_send(0, (int)i * rows, w, rows, b);
    }
    disp_wait();
    if(g_by_columns) lcd.setRotation(1);
    disp_bus_drop();
    g_send_us = micros() - t0;
}

#endif

#if LZ_DISP_FAST
/* ---- the scroll compositor's output (ui/scroller.c) ----
 * Rectangles stored by landscape columns, sent in the direction the panel
 * refreshes in, like send_frame(). LVGL never draws at the same time. With the
 * sender task it fills the render bands by halves: up to three wait their turn
 * while it composes the next. Without, it fills one band while the other is on the
 * wire, and the bus is offered between two bands, so a hold is about 3.1 ms. */
static bool g_sc_cols;                      /* the panel is in column order (send old) */
static bool     g_sc_first;                 /* the next tile starts a frame */
static uint32_t g_sc_due;                   /* when the panel is past the last columns that are queued */
#define SC_PART_US 1500                     /* composing half a band takes up to 1.3 ms */

static void sc_begin(void) { g_sc_first = true; }

/* the sender task's version: rectangles above each other become one job */
static void sc_queue(const lz_sc_rect_t *r, int n, uint8_t fmt)
{
    static uint32_t slot0;
    static int x0;
    if(g_sc_first) { slot0 = snd_frame_start(); x0 = r[0].x; }
    for(int i = 0; i < n; ) {
        snd_job_t j = {};
        j.x = r[i].x; j.w = r[i].w;
        j.at = (uint16_t)(r[i].px - (lv_color_t *)band_mem);
        j.slot = slot0 + (uint32_t)(j.x - x0) * g_line_ns / 1000;
        while(i < n && j.n < 3 && r[i].x == j.x && r[i].w == j.w) {
            j.y[j.n] = r[i].y;
            j.h[j.n++] = r[i++].h;
        }
        j.fl = fmt | (g_send == DS_PACED ? SND_PACED : 0) | (g_sc_first ? SND_WAIT : 0);
        if(i == n) j.frees = 1 << j.at / LZ_SC_PART_PX;
        g_sc_first = false;
        g_sc_due = j.slot + (uint32_t)j.w * g_line_ns / 1000;
        snd_put(&j);
    }
}

static void sc_send(const lz_sc_rect_t *r, int n)
{
    if(!n) return;                          /* all hidden */
    int px = 0;
    for(int i = 0; i < n; i++) {
        const uint16_t *p = (const uint16_t *)r[i].px;
        for(int x = 0; x < r[i].w && lz_mirror_on(); x++, p += r[i].h)
            lz_mirror_flush(r[i].x + x, r[i].y, r[i].x + x, r[i].y + r[i].h - 1, p);
        px += r[i].w * r[i].h;
    }
    if(!cpu_swaps()) { sc_queue(r, n, SND_LE); return; }
    swap_px(r[0].px, px);                   /* they lie one after the other */
    if(g_send != DS_OLD) { sc_queue(r, n, 0); return; }
    disp_bus_drop();
    disp_bus_take();
    if(!g_sc_cols) { lcd.setRotation(6); g_sc_cols = true; }
    int big = n - 1;                        /* the largest last: only that one goes out while this task works on */
    for(int i = 0; i < n; i++) if(r[i].w * r[i].h > r[big].w * r[big].h) big = i;
    for(int i = 0; i < n; i++) {
        const lz_sc_rect_t *q = &r[i == n - 1 ? big : i == big ? n - 1 : i];
        if(i) disp_wait();
        disp_send(q->y, q->x, q->h, q->w, q->px);
    }
}
static bool sc_queued(void) { return g_send != DS_OLD; }
static bool sc_busy(int part) { return g_send != DS_OLD ? snd_busy(1 << part) : lcd.dmaBusy(); }
/* queued: until the next part has to be begun. It is in time then, however long the others still take */
static int  sc_left(void)     { return g_send != DS_OLD ? (int)(g_sc_due - micros()) - SC_PART_US : (int)(g_sent_at + g_sent_us - micros()); }
/* sleep until it is free, or nearly so */
static void sc_nap(int part)  { if(g_send != DS_OLD) snd_wait(1 << part); else disp_nap(); }
static void sc_finish(void)
{
    if(!g_sc_cols) return;
    disp_bus_take();
    disp_wait();
    lcd.setRotation(1);
    g_sc_cols = false;
    disp_bus_drop();
}
static void sc_frame(uint32_t us, uint32_t px) { perf_frame((us + 500) / 1000, px); }
static uint32_t sc_us(void) { return micros(); }
static void *sc_big(size_t n)  { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM); }
static void *sc_fast(size_t n) { return heap_caps_malloc_prefer(n, 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT, MALLOC_CAP_SPIRAM); }
static const lz_sc_ops_t SC_OPS = { { band_mem[0], band_mem[1] }, sc_begin, sc_send, sc_queued, sc_busy, sc_left,
                                    sc_finish, sc_frame, sc_us, sc_big, sc_fast, sc_nap };
static_assert(LZ_SC_TILE_PX == LZ_W * LZ_BAND_ROWS && LZ_SC_PARTS == 4, "the compositor fills render bands");
static_assert(LZ_SC_COLS * LZ_H <= LZ_SC_PART_PX && LZ_SC_COLS % SND_COLS == 0, "a part is whole blocks");
static_assert(SND_QUEUE >= LZ_SC_PARTS * LZ_SC_RECTS, "the queue is never full");

/* ---- the `disp` command ---- */

/* The time the panel takes per line, set by hand. In flash: the card is not there yet when
 * the first frame goes out. */
enum { LINE_NS_MIN = 40000, LINE_NS_MAX = 60000 };
static void line_load(void)
{
    Preferences p;
    if(!p.begin("lzboot", false)) return;
    const uint32_t ns = p.getUInt("line_ns", LZ_PHASE_LINE_NS);
    if(ns >= LINE_NS_MIN && ns <= LINE_NS_MAX) g_line_ns = ns;
    p.end();
}
static void line_save(void)
{
    Preferences p;
    if(!p.begin("lzboot", false)) return;
    if(g_line_ns != LZ_PHASE_LINE_NS) p.putUInt("line_ns", g_line_ns);
    else if(p.isKey("line_ns")) p.remove("line_ns");
    p.end();
}

static void send_mode(int m)
{
    lz_disp_release();
    if(g_send != DS_OLD) snd_idle();
    if(m == DS_OLD) {                       /* LovyanGFX's own layout and window again */
        lcd.startWrite();
        lcd.order(false);
        lcd.endWrite();
        lcd.setRotation(1);
    } else g_snd_panel = 0xFF;
    g_send = m;
}

/* A frame of one colour below row 50, sent from one buffer over and over */
enum { TEST_TOP = 50, TEST_ROWS = LZ_H - TEST_TOP, TEST_W = 80 };
static_assert(TEST_W * TEST_ROWS <= LZ_W * LZ_BAND_ROWS && LZ_W % TEST_W == 0, "a strip fits a band");
static void test_colour(int b, uint16_t c)
{
    lz_pix_fill((uint16_t *)band_mem[b], TEST_W * TEST_ROWS, TEST_W * TEST_ROWS, 1, c);
    to_panel(band_mem[b], TEST_W * TEST_ROWS);
}
static void test_frame(int b)
{
    snd_wait(SND_BAND(b));
    const uint32_t slot = snd_frame_start();
    for(int x = 0; x < LZ_W; x += TEST_W) {
        snd_job_t j = {};
        j.x = x; j.w = TEST_W; j.y[0] = TEST_TOP; j.h[0] = TEST_ROWS;
        j.n = 1; j.at = b * LZ_W * LZ_BAND_ROWS;
        if(x + TEST_W == LZ_W) j.frees = SND_BAND(b);
        j.slot = slot + (uint32_t)x * g_line_ns / 1000;
        j.fl = (cpu_swaps() ? 0 : SND_LE) | (g_send == DS_PACED ? SND_PACED : 0) | (x ? 0 : SND_WAIT);
        snd_put(&j);
    }
}

/* Orange in one frame and blue in the next. A refresh that shows both is a torn one.
 * Blocks this task meanwhile. */
static int tear_test(int mode, int secs, char *buf, int n)
{
    const int was = g_send;
    if(!g_snd_task) return snprintf(buf, n, "[--] no display task\n");
    send_mode(mode);
    test_colour(0, 0xD3A0);
    test_colour(1, 0x4B3F);              /* about equally bright */
    uint32_t t0 = millis(), frames = 0;
    for(; millis() - t0 < (uint32_t)secs * 1000 && !Serial.available(); frames++) test_frame(frames & 1);
    snd_idle();
    uint32_t ms = millis() - t0;
    send_mode(was);
    lv_obj_invalidate(lv_scr_act());
    return snprintf(buf, n, "tear test %s: %u frames in %.1f s = %.1f/s, line %u ns\n", DS_NAME[mode],
                    (unsigned)frames, ms / 1000.0, frames * 1000.0 / (ms ? ms : 1), (unsigned)g_line_ns);
}

/* The line time by eye. A strip turns white, half a refresh later black, and so on. If the
 * panel takes as long for a refresh as we think, each of its lines meets the same colour every
 * time: a part of the strip is white, the rest black, and the edges stand still. They go to the
 * right if our number is too large and to the left if it is too small; one round in T seconds
 * is 817 / T ns. Rolling the ball sideways pushes them, a click keeps the number. Blocks this
 * task meanwhile. */
static int  ball_sideways(void);         /* its steps since the last call, + to the right */
static bool ball_clicked(void);
static int strobe_test(int secs, char *buf, int n)
{
    enum { TOP = 100, ROWS = 40 };
    const int was = g_send;
    const uint32_t line = g_line_ns;
    if(!g_snd_task) return snprintf(buf, n, "[--] no display task\n");
    send_mode(DS_FAST);
    test_colour(0, 0xFFFF);
    test_colour(1, 0x0000);
    ball_sideways();                         /* what came before does not count */
    ball_clicked();
    bool keep = false;
    const uint32_t t0 = micros() + 5000;
    uint32_t rolled = millis();
    uint64_t ns = 0;                         /* since t0; half refreshes add up without an error */
    for(int b = 0; !keep && ns < (uint64_t)secs * 1000000000u && !Serial.available(); b = !b) {
        snd_wait(SND_BAND(b));
        snd_job_t j = {};
        j.w = LZ_W; j.y[0] = TOP; j.h[0] = ROWS;
        j.n = 1; j.at = b * LZ_W * LZ_BAND_ROWS; j.frees = SND_BAND(b);
        j.slot = t0 + (uint32_t)(ns / 1000);
        j.fl = (cpu_swaps() ? 0 : SND_LE) | SND_WAIT;
        snd_put(&j);
        if(const int d = ball_sideways()) {
            const uint32_t now = millis();
            g_line_ns = LV_CLAMP(LINE_NS_MIN, (int)g_line_ns + d * (now - rolled < 60 ? 50 : 10), LINE_NS_MAX);
            rolled = now;
        }
        keep = ball_clicked();
        ns += g_line_ns * (LZ_PHASE_LINES / 2);
    }
    snd_idle();
    send_mode(was);
    lv_obj_invalidate(lv_scr_act());
    const uint32_t to = g_line_ns;
    if(keep) { line_save(); return snprintf(buf, n, "strobe test: line %u ns, kept over a restart\n", (unsigned)to); }
    g_line_ns = line;
    return snprintf(buf, n, "strobe test: no click, it was at %u ns; line %u ns as before\n", (unsigned)to, (unsigned)line);
}

/* Does the panel answer on its data line? Nothing uses this yet. */
static bool read_test(void)
{
    const int was = g_send;
    send_mode(DS_PACED);                    /* the bus is only taken for each block, and the sender has none */
    PIN_INPUT_ENABLE(GPIO_PIN_MUX_REG[BOARD_SPI_MOSI]);
    gpio_pullup_en((gpio_num_t)BOARD_SPI_MOSI);      /* no answer reads as ones */
    uint32_t us;
    Serial.printf("panel id: %08x\n", (unsigned)panel_ask(0x04, &us));
    const bool ok = phase_calibrate([](uint32_t *us) { return panel_ask(0x45, us); });
    gpio_pullup_dis((gpio_num_t)BOARD_SPI_MOSI);
    send_mode(was);
    return ok;
}

/* Breaks the rule of the bus on purpose, all the time: pulls a select low without
 * having the bus, somewhere in a block, leaves it low for a while, then reads the
 * radio's settings the way its driver does. Black frames: zeros are no command for the
 * radio or the card, should any get there. Blocks this task meanwhile. */
extern "C" int lz_backend_rf_dump(char *buf, int n);
static int guard_test(int secs, char *buf, int n)
{
    const int was = g_send;
    char want[200], is[200];
    if(!g_snd_task) return snprintf(buf, n, "[--] no display task\n");
    /* the radio's own task would talk to it while the card is selected as well */
    if(lz_radio_shares_bus) return snprintf(buf, n, "[--] turn one of the two networks off first\n");
    send_mode(DS_PACED);
    test_colour(0, 0);
    test_colour(1, 0);
    lz_backend_rf_dump(want, sizeof want);
    const auto s0 = g_snd_sel;
    uint32_t t0 = millis(), tries = 0, hits = 0;
    bool well = true;
    for(; !hits && well && millis() - t0 < (uint32_t)secs * 1000 && !Serial.available(); tries++) {
        for(int b = 0; b < 2; b++) if(!snd_busy(SND_BAND(b))) test_frame(b);
        const int pin = tries % 4 == 3 ? SDCARD_CS : RADIO_CS;
        const uint32_t hold = tries % 64 == 63 ? 8000 : tries % 8 == 6 ? 1500 : 50;
        delayMicroseconds(tries * 37 % 900);     /* every place in a block has its turn */
        digitalWrite(pin, LOW);
        for(uint32_t t = micros(); micros() - t < hold;) {
            noInterrupts();                      /* the sender cannot come between the two looks */
            hits += !digitalRead(pin) && GPSPI2.cmd.usr;     /* low while bytes go out, and they are not ours */
            interrupts();
        }
        if(pin == SDCARD_CS) digitalWrite(pin, HIGH);
        lz_backend_rf_dump(is, sizeof is);
        well = !strcmp(want, is);
    }
    snd_idle();
    const uint32_t ms = millis() - t0;
    send_mode(was);
    lv_obj_invalidate(lv_scr_act());
    const auto s = g_snd_sel;
    const bool through = hits || s.missed != s0.missed;
    if(!through) g_snd_sel = s0;                 /* `disp` counts what others do */
    return snprintf(buf, n, "guard test: %u selects without the bus in %.1f s, %u during a block, %u before one, %u raised\n%s%s\n", (unsigned)tries, ms / 1000.0,
                    (unsigned)(s.during[0] + s.during[1] - s0.during[0] - s0.during[1]),
                    (unsigned)(s.before[0] + s.before[1] - s0.before[0] - s0.before[1]), (unsigned)(s.raised - s0.raised), through ? "[!!] STOP: pixels reached a chip. Restart the device" :
                    well ? "[ok] no pixel reached the radio or the card" : "[!!] STOP: the radio does not answer as before. Restart the device. It says:\n", through || well ? "" : is);
}

static int name_of(const char *s, const char *const *names, int n)
{
    int i = 0;
    while(i < n && strcmp(s, names[i])) i++;
    return i;
}

extern "C" int lz_disp_cmd(const char *args, char *buf, int n)
{
    static const char USAGE[] = "usage: disp [send paced|fast|old] [mode direct|whole|scan|sync]\n"
                                "            [swap cpu|panel] [line <ns>] [strobe [seconds]] [tear paced|fast [seconds]] [guard [seconds]] [read]\n";
    if(!strncmp(args, "mode ", 5)) {
        int m = name_of(args + 5, DM_NAME, DM_COUNT);
        if(m == DM_COUNT) return snprintf(buf, n, USAGE);
        if(m != DM_DIRECT && !g_frame) return snprintf(buf, n, "[--] no PSRAM frame: direct only\n");
        if(m == DM_SYNC && g_send != DS_OLD) snd_idle();
        if(m == DM_SYNC && !phase_calibrate(gscan_raw)) {
            g_disp_mode = DM_SCAN;
            return snprintf(buf, n, "[--] the panel's scan position cannot be read; using scan\n");
        }
        g_disp_mode = m;
    } else if(!strncmp(args, "send ", 5)) {
        int m = name_of(args + 5, DS_NAME, DS_COUNT);
        if(m == DS_COUNT) return snprintf(buf, n, USAGE);
        if(m != DS_OLD && !g_snd_task) return snprintf(buf, n, "[--] no display task\n");
        send_mode(m);
    } else if(!strcmp(args, "swap cpu") || !strcmp(args, "swap panel")) {
        if(g_send != DS_OLD) snd_idle();
        g_panel_swaps = args[5] == 'p';
        lv_obj_invalidate(lv_scr_act());    /* show at once if the panel does not do it */
    } else if(!strncmp(args, "line ", 5)) {
        int v = atoi(args + 5);
        if(v < LINE_NS_MIN || v > LINE_NS_MAX) return snprintf(buf, n, "usage: disp line %d..%d (ns per panel line)\n", LINE_NS_MIN, LINE_NS_MAX);
        g_line_ns = v;
        line_save();
    } else if(!strncmp(args, "tear ", 5)) {
        char what[8] = "";
        int secs = 10;
        sscanf(args + 5, "%7s %d", what, &secs);
        int m = name_of(what, DS_NAME, DS_OLD);
        if(m == DS_OLD || secs < 1 || secs > 60) return snprintf(buf, n, USAGE);
        return tear_test(m, secs, buf, n);
    } else if(!strncmp(args, "strobe", 6)) {
        int secs = args[6] ? atoi(args + 6) : 60;
        return secs < 1 || secs > 300 ? snprintf(buf, n, USAGE) : strobe_test(secs, buf, n);
    } else if(!strcmp(args, "read")) {
        if(!g_snd_task) return snprintf(buf, n, "[--] no display task\n");
        if(!read_test()) return snprintf(buf, n, "[--] no scan position on the panel's data line\n");
    } else if(!strncmp(args, "guard", 5)) {
        int secs = args[5] ? atoi(args + 5) : 10;
        return secs < 1 || secs > 600 ? snprintf(buf, n, USAGE) : guard_test(secs, buf, n);
    } else if(*args) return snprintf(buf, n, USAGE);

    int k = snprintf(buf, n, "sending: %s; full-screen changes: %s, %u so far, last took %.1f ms after a %.1f ms wait\n",
                     DS_NAME[g_send], DM_NAME[g_disp_mode], (unsigned)g_whole_n, g_send_us / 1000.0, g_wait_us / 1000.0);
    if(g_send == DS_OLD) k += snprintf(buf + k, n - k, "longest bus hold since last asked: %.2f ms\n", g_hold_max / 1000.0);
    else k += snprintf(buf + k, n - k,
        "since last asked: longest bus hold %.2f ms, longest wait for the bus %.2f ms\n"
        "%u blocks, %u more than %.1f ms late (worst %.1f ms), smallest gap %d us\n"
        "bytes swapped by the %s, line %u ns%s, task stack free %u bytes\n"
        "since the start, selected without the bus: radio %u times before a block, %u during one; sd %u and %u\n"
        "  not kept off the pixels: %u; longest wait %.1f ms, %u raised; guard takes %u ns a block\n",
        g_snd_st.hold_max / 1000.0, g_snd_st.wait_max / 1000.0, (unsigned)g_snd_st.blocks, (unsigned)g_snd_st.late,
        SND_LATE_US / 1000.0, g_snd_st.late_max / 1000.0, g_snd_st.gap_min == UINT32_MAX ? -1 : (int)g_snd_st.gap_min,
        cpu_swaps() ? "CPU" : "panel", (unsigned)g_line_ns, g_line_ns == LZ_PHASE_LINE_NS ? "" : " (set by hand)", (unsigned)uxTaskGetStackHighWaterMark(g_snd_task),
        (unsigned)g_snd_sel.before[0], (unsigned)g_snd_sel.during[0], (unsigned)g_snd_sel.before[1], (unsigned)g_snd_sel.during[1],
        (unsigned)g_snd_sel.missed, g_snd_sel.wait_max / 1000.0, (unsigned)g_snd_sel.raised, (unsigned)g_snd_sel.ns);
    if(g_cal_phase.period_us && k < n)
        k += snprintf(buf + k, n - k, "panel refresh measured: %.2f ms (%.1f Hz), so a line takes %u ns; %u bad position reads\n",
                      g_cal_phase.period_us / 1000.0, 1e6 / g_cal_phase.period_us, (unsigned)(g_cal_phase.period_us * 1000 / LZ_PHASE_LINES), (unsigned)g_phase_bad);
    g_hold_max = 0;
    g_snd_st.hold_max = g_snd_st.wait_max = g_snd_st.late = g_snd_st.late_max = g_snd_st.blocks = 0;
    g_snd_st.gap_min = UINT32_MAX;
    return k;
}
#endif

static void flush_cb(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *px)
{
    uint32_t w = area->x2 - area->x1 + 1;
    uint32_t h = area->y2 - area->y1 + 1;
    /* before the swap: the mirror wants native pixels. In fast mode the other band
     * is still on the wire here, so the compare overlaps that transfer. */
    LZ_STAGE(MIRROR);
    lz_mirror_flush(area->x1, area->y1, area->x2, area->y2, (const uint16_t *)px);
    LZ_STAGE_END(MIRROR);
#if LZ_DISP_FAST
    if(g_composing) {
        LZ_STAGE(SWAP);
        compose_band(area->y1, h, px);
        LZ_STAGE_END(SWAP);
        LZ_STAGE(SEND);
        if(lv_disp_flush_is_last(drv)) { g_composing = false; send_frame(); }
        LZ_STAGE_END(SEND);
        lv_disp_flush_ready(drv);
        return;
    }
    /* DMA: start the transfer and return, so LVGL renders the next area into
     * the other buffer meanwhile. The bus stays held until the next flush or
     * lz_disp_release(), so SD/LoRa never cut into a transfer. The pixels are
     * already in panel order, so LovyanGFX sends this buffer without a copy. */
    LZ_STAGE(SWAP);
    to_panel(px, w * h);                    /* overlaps the other band's transfer */
    LZ_STAGE_END(SWAP);
    LZ_STAGE(WIRE);
    uint32_t w0 = micros();
    if(g_send != DS_OLD) {
        /* queue it, then wait for the other band: LVGL draws into that one next.
         * After the last one nobody waits; render_start_cb() looks again. */
        const int b = px == band_mem[1];
        snd_rows(b, area->x1, area->y1, w, h);
        if(!lv_disp_flush_is_last(drv)) snd_wait(SND_BAND(!b));
        lz_sc_time(LZ_SC_T_LVWAIT, micros() - w0);
        LZ_STAGE_END(WIRE);
        lv_disp_flush_ready(drv);
        return;
    }
    disp_bus_drop();                        /* the other buffer's transfer must be done */
    lz_sc_time(LZ_SC_T_LVWAIT, micros() - w0);
    LZ_STAGE_END(WIRE);
    LZ_STAGE(SEND);
    disp_bus_take();
    disp_send(area->x1, area->y1, w, h, px);
    LZ_STAGE_END(SEND);
#else
    lcd.startWrite();
    lcd.setAddrWindow(area->x1, area->y1, w, h);
    lcd.writePixels((lgfx::rgb565_t *)px, w * h);
    lcd.endWrite();
#endif
    lv_disp_flush_ready(drv);
}

/* This task lets go of the shared SPI bus, so that it can use the radio or the SD
 * card. Runs after every refresh (monitor_cb), so nothing outside a refresh ever
 * finds the bus taken by its own task. With the sender task it never is: that one
 * takes and gives the bus itself, and a radio or SD call only waits its turn. */
extern "C" void lz_disp_release(void)
{
#if LZ_DISP_FAST
    if(g_send != DS_OLD) return;
    sc_finish();
    disp_bus_drop();
#endif
}

/* trackball edges counted in ISRs, consumed in loop() */
static volatile int tb_up, tb_down, tb_left, tb_right;
static void IRAM_ATTR isr_up(void)    { tb_up++; }
static void IRAM_ATTR isr_down(void)  { tb_down++; }
static void IRAM_ATTR isr_left(void)  { tb_left++; }
static void IRAM_ATTR isr_right(void) { tb_right++; }

/* whole focus steps rolled since the last loop, at most `max`. Pulses that came
 * in during a slow loop count as well, instead of being thrown away */
static int tb_take(volatile int *n, int step, int max)
{
    noInterrupts();
    int steps = *n / step;
    if(steps > max) { steps = max; *n = 0; }
    else *n -= steps * step;
    interrupts();
    return steps;
}

/* a click that starts and ends between two loops: loop() only samples the level.
 * Shorter than 8 ms is contact bounce or noise */
static volatile bool tb_clicked;
static void IRAM_ATTR isr_click(void)
{
    static uint32_t fell;
    static bool low;
    uint32_t now = millis();
    if(digitalRead(TRACKBALL_CLICK) == LOW) { fell = now; low = true; }
    else { if(low && now - fell >= 8) tb_clicked = true; low = false; }
}

#if LZ_DISP_FAST
/* for a test that blocks loop(): what it takes is gone for the UI */
static int ball_sideways(void)
{
    noInterrupts();
    const int n = tb_right - tb_left;
    tb_up = tb_down = tb_left = tb_right = 0;
    interrupts();
    return n;
}
static bool ball_clicked(void)
{
    const bool c = tb_clicked;
    tb_clicked = false;
    return c;
}
#endif

/* ---- touch: the reports come from input_tdeck.cpp ---- */
static lv_indev_t *g_touch_indev;

static uint32_t g_touch_ms;            /* when the position handed to LVGL was measured */

static void touch_poll(lv_indev_data_t *data);
static void touch_read_cb(lv_indev_drv_t *drv, lv_indev_data_t *data)
{
    (void)drv;
    LZ_STAGE(TOUCH);
    uint32_t t0 = micros();
    g_touch_ms = millis();
    touch_poll(data);
    lz_sc_time(LZ_SC_T_TOUCH, micros() - t0);
    LZ_STAGE_END(TOUCH);
    lz_press_aim(g_touch_indev, data);
    lz_glide_step(g_touch_indev, data->state == LV_INDEV_STATE_PRESSED, g_touch_ms);
}

static void touch_poll(lv_indev_data_t *data)
{
    static int16_t last_x, last_y;
    static uint32_t held_ms, last_ms, press_ms;  /* last report: read at, measured at; touch-down */
    static bool held;                            /* it had a finger the UI may see */
    data->point.x = last_x;
    data->point.y = last_y;
    data->state = LV_INDEV_STATE_RELEASED;
    {   /* the USB mirror's mouse acts as a finger; like a real one, the touch
         * that wakes the screen does nothing else */
        static bool mir_down, mir_wake;
        int mx, my; bool down;
        if(lz_mirror_pointer(&mx, &my, &down)) {
            if(down && !mir_down) mir_wake = lz_is_dimmed();
            if(down != mir_down) {
                lz_dbg_set_input_src("mirror");
                lz_dbg_log(LZ_DBG_INPUT, "TCH ", "%s %d,%d (mirror)", down ? "press" : "release", mx, my);
                lz_mirror_note_touch(down, mx, my);
                mir_down = down;
            }
            lz_note_activity();
            lz_input_touch_clear();              /* a real finger does not count meanwhile */
            g_touch_down = held = false;
            last_x = mx; last_y = my;
            data->point.x = mx; data->point.y = my;
            if(down && !mir_wake && S.view != LZ_V_TOUCHCAL) data->state = LV_INDEV_STATE_PRESSED;
            return;
        }
        mir_down = false;
    }

    lz_touch_t t;
    if(!lz_input_touch(&t)) {
        /* no fresh report: the finger is where it was, not lifted. The timeouts
         * cover a controller that stops reporting */
        uint32_t quiet = millis() - held_ms;
        if(held && quiet < 100 && !g_ignore_touch && S.view != LZ_V_TOUCHCAL) {
            data->state = LV_INDEV_STATE_PRESSED;
            if(!lz_input_polled()) g_touch_ms = last_ms;
        }
        if(g_touch_down && quiet > 1000) g_touch_down = g_ignore_touch = false;
        return;
    }
    held = false;
    held_ms = millis();
    g_touch_ms = last_ms = t.ms;

    if(t.kind != LZ_TOUCH_RELEASE) {
        int tx = t.x, ty = t.y;
        int sx = g_touch_swap ? ty : tx;
        int sy = g_touch_swap ? tx : ty;
        if(g_touch_invx) sx = LZ_W - 1 - sx;
        if(g_touch_invy) sy = LZ_H - 1 - sy;
        if(sx < 0) sx = 0; if(sx >= LZ_W) sx = LZ_W - 1;
        if(sy < 0) sy = 0; if(sy >= LZ_H) sy = LZ_H - 1;
        g_touch_raw_x = tx; g_touch_raw_y = ty;
        g_touch_map_x = sx; g_touch_map_y = sy;
        if(g_touch_debug) {
            static uint32_t last_log;
            if(millis() - last_log > 150) { last_log = millis();
                Serial.printf("[touch] raw=(%d,%d) -> screen=(%d,%d)\n", tx, ty, sx, sy); }
        }
        /* calibration: capture the raw coord once per touch-down */
        bool cal = (S.view == LZ_V_TOUCHCAL);
        if(cal && !g_touch_down && !g_cal_pending) {
            g_cal_px = tx; g_cal_py = ty; g_cal_pending = true;
        }
        if(!g_touch_down) {                  /* press edge */
            press_ms = t.ms;
            lz_mirror_note_touch(true, sx, sy);
            lz_dbg_set_input_src("touch");
            if(lz_is_dimmed()) {
                lz_dbg_log(LZ_DBG_INPUT, "TCH ", "press %d,%d (wake)", sx, sy);
            } else {
                char desc[40] = "?";
                if(lz_dbg_describe_point) lz_dbg_describe_point(sx, sy, desc, sizeof desc);
                lz_dbg_log(LZ_DBG_INPUT, "TCH ", "press %d,%d -> %s", sx, sy, desc);
            }
        } else {
            lz_mirror_note_move(sx, sy);
        }
        g_touch_down = true;
        /* tap-to-wake: if the screen is asleep, swallow this ENTIRE gesture
         * (until the finger lifts), not just the first frame — otherwise the
         * next poll, now awake, delivers a real press/click that would open
         * the notification card or a chat row. Lift + tap again to act. */
        if(lz_is_dimmed()) g_ignore_touch = true;
        lz_note_activity();                  /* wake the screen + keep it awake */
        /* don't deliver calibration taps (or the lingering post-cal / wake
         * press) to the UI — they would otherwise click whatever's underneath */
        if(!cal && !g_ignore_touch) {
            last_x = sx;
            last_y = sy;
            data->point.x = sx;
            data->point.y = sy;
            data->state = LV_INDEV_STATE_PRESSED;
            held = true;
            /* a long press is as long as the finger was down, not as long as
             * the UI took to look */
            if(g_touch_indev->proc.state == LV_INDEV_STATE_PRESSED)
                g_touch_indev->proc.pr_timestamp = lv_tick_get() - (t.ms - press_ms);
        }
        data->continue_reading = lz_input_touch_more();
    } else {
        if(g_touch_down) {                          /* release edge */
            char desc[40] = "?";
            if(lz_dbg_describe_point) lz_dbg_describe_point(g_touch_map_x, g_touch_map_y, desc, sizeof desc);
            lz_dbg_log(LZ_DBG_INPUT, "TCH ", "release %d,%d -> %s", g_touch_map_x, g_touch_map_y, desc);
            lz_mirror_note_touch(false, g_touch_map_x, g_touch_map_y);
        }
        g_touch_down = false;                    /* finger lifted */
        g_ignore_touch = false;                  /* clear the post-cal swallow */
        /* what this tap does happens after this read: the next one waits for it */
        if(lz_input_touch_more()) lv_timer_ready(g_touch_indev->driver->read_timer);
    }
}

/* display backlight via LEDC PWM (Arduino-ESP32 core 2.x API) */
static bool g_bl_pulsed;                 /* the test below has the pin */
static void backlight_set(int pct)
{
    if(g_bl_pulsed) {                    /* slider, sleep or wake: back to normal */
        g_bl_pulsed = false;
        ledcAttachPin(BOARD_BL_PIN, BL_LEDC_CH);
    }
    if(pct < 0) pct = 0; if(pct > 100) pct = 100;
    ledcWrite(BL_LEDC_CH, (pct * 255) / 100);
}

/* `bl <1..16>`: drive the AW9364 the way its data sheet says, to compare with the
 * slider by eye. It starts at full, and every short low pulse is one of its 16
 * steps down; a low of more than 2.5 ms turns it off. */
extern "C" bool lz_backlight_test(int level)
{
    static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
    if(level == 0) { backlight_set(0); lz_apply_brightness(); return true; }
    if(level < 1 || level > 16) return false;
    if(!g_bl_pulsed) {
        g_bl_pulsed = true;
        ledcDetachPin(BOARD_BL_PIN);
        pinMode(BOARD_BL_PIN, OUTPUT);
    }
    digitalWrite(BOARD_BL_PIN, LOW);
    delay(4);
    portENTER_CRITICAL(&mux);            /* under 0.2 ms; an interrupt in a pulse could switch it off */
    digitalWrite(BOARD_BL_PIN, HIGH);
    delayMicroseconds(40);
    for(int i = level; i < 16; i++) {
        digitalWrite(BOARD_BL_PIN, LOW);
        delayMicroseconds(3);
        digitalWrite(BOARD_BL_PIN, HIGH);
        delayMicroseconds(3);
    }
    portEXIT_CRITICAL(&mux);
    return true;
}

/* real system info for the System screen + status bar (no fake 87%) */
#define BATTERY_PIN     4        /* ADC1 GPIO4, 2:1 divider (Meshtastic T-Deck) */
#define BATTERY_MULT    2.11f
extern "C" uint8_t temprature_sens_read();   /* legacy fallback */
static void tdeck_sysinfo(lz_sysinfo_t *o)
{
    /* Every status bar asks for this, on every rebuild. Setting up the ADC,
     * starting the temperature sensor and walking the heap take far longer than
     * drawing the result, so measure every 2 s and answer from memory. */
    static lz_sysinfo_t c;
    static uint32_t at;
    static bool have;
    if(!have) {
        /* cannot change while running. For the image the header is enough:
         * getSketchSize() verifies all of it (~190 ms), and the first frame's
         * status bar would wait for that */
        c.ram_total_kb   = ESP.getHeapSize() / 1024;
        c.flash_total_kb = ESP.getFlashChipSize() / 1024;
        const esp_partition_t *app = esp_ota_get_running_partition();
        esp_image_metadata_t img;
        esp_partition_pos_t pos = { app ? app->address : 0, app ? app->size : 0 };
        if(app && esp_image_get_metadata(&pos, &img) == ESP_OK) c.flash_used_kb = img.image_len / 1024;
    }
    if(!have || millis() - at >= 2000) {
        have = true;
        at = millis();
        /* battery via ADC; T-Deck has no charge-detect line, so report voltage */
        int mv = analogReadMilliVolts(BATTERY_PIN);
        float v = (mv / 1000.0f) * BATTERY_MULT;
        c.battery_v = v;
        /* Li-ion 3.3V(0%)..4.2V(100%) rough curve */
        int pct = (int)((v - 3.3f) / (4.2f - 3.3f) * 100.0f);
        if(pct < 0) pct = 0; if(pct > 100) pct = 100;
        c.battery_pct = (v > 2.5f) ? pct : -1;    /* <2.5V => no/over-USB, unknown */
        c.usb = (v < 2.5f) || (v > 4.3f);
        c.charging = false;
        c.temp_c = (int)temperatureRead();        /* on-die temp (approx) */
        c.ram_used_kb = c.ram_total_kb - ESP.getFreeHeap() / 1024;
    }
    *o = c;
    o->cpu_mhz = getCpuFrequencyMhz();
    o->uptime_s = millis() / 1000;
}

/* in companion mode the USB link carries a binary protocol (MC0 / Stream API):
 * text lines would corrupt it, so the sink goes silent (the ring still keeps
 * every event). Prototypes for both modes are visible via services/mesh.h. */
static void dbg_serial_sink(const char *line)
{
    if(lz_mcc_usb_active() || lz_mtc_active()) return;
    Serial.println(line);
}
static uint32_t dbg_millis(void) { return millis(); }

/* screen mirror over the same port; false (stop) once the host stops reading
 * or a companion app owns the USB stream */
static bool mirror_write(const char *b, size_t n)
{
    if(lz_mcc_usb_active() || lz_mtc_active()) return false;
    return Serial.write((const uint8_t *)b, n) == n;
}
static void *mirror_alloc(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM); }

/* The settings live on the SD card, which is not mounted yet when the first
 * frame is drawn: keep a copy of the look and brightness in flash. */
static void boot_look_load(int *look, int *bright)
{
    Preferences p;
    if(!p.begin("lzboot", false)) return;
    *look = p.getUChar("look", (uint8_t)*look);
    *bright = p.getUChar("bright", (uint8_t)*bright);
    p.end();
}
static void boot_look_save(void)         /* cheap to call often: writes only on a change */
{
    static int look = -1, bright = -1;
    if(look == S.settings.look && bright == S.settings.bright) return;
    if(lz_store_held() & LZ_FILE_SETTINGS) return;      /* these are only the defaults */
    look = S.settings.look; bright = S.settings.bright;
    Preferences p;
    if(!p.begin("lzboot", false)) return;
    if(p.getUChar("look", 255) != S.settings.look) p.putUChar("look", (uint8_t)S.settings.look);
    if(p.getUChar("bright", 0) != S.settings.bright) p.putUChar("bright", (uint8_t)S.settings.bright);
    p.end();
}

void setup()
{
    lz_svc_seed_random();                /* before anything uses the ADC, Wi-Fi or Bluetooth */
    Serial.setTxBufferSize(2048);        /* the mirror sends bursts; default is 256 */
    Serial.setRxBufferSize(512);         /* its lines can hold a path (card_copy.h); default is 256 */
    Serial.begin(115200);
    lz_dbg_init(dbg_serial_sink, dbg_millis);
    static const lz_mirror_io_t mirror_io = { mirror_write, dbg_millis, mirror_alloc };
    lz_mirror_init(&mirror_io);
    lz_dbg_device_begin();
    lz_dbg_log(LZ_DBG_SYS, NULL, "boot: LimitlezzOS starting");
    /* Do not wait for a USB host: the port buffers these lines until one opens
     * it, and on battery the wait only kept the screen dark for a second. */
    Serial.println("\n=== LimitlezzOS boot ===");

    /* 1) master power rail FIRST — without this the display/SD/radio/keyboard
     *    are unpowered and the board looks bricked */
    pinMode(BOARD_POWERON, OUTPUT);
    digitalWrite(BOARD_POWERON, HIGH);
    delay(100);
    Serial.println("[ok] peripheral power (GPIO10) HIGH");

    /* 2) deselect ALL SPI devices before touching the bus (the #1 cause of a
     *    dead first flash is a floating/low CS corrupting another transfer) */
    pinMode(BOARD_TFT_CS, OUTPUT); digitalWrite(BOARD_TFT_CS, HIGH);
    pinMode(SDCARD_CS,    OUTPUT); digitalWrite(SDCARD_CS,    HIGH);
    pinMode(RADIO_CS,     OUTPUT); digitalWrite(RADIO_CS,     HIGH);
    pinMode(BOARD_SPI_MISO, INPUT_PULLUP);

    /* 3) one shared SPI bus (SCK, MISO, MOSI) for SD + LoRa; TFT_eSPI runs
     *    its own instance on the same physical pins */
    SPI.begin(BOARD_SPI_SCK, BOARD_SPI_MISO, BOARD_SPI_MOSI);
    Serial.println("[ok] shared SPI bus up (SCK40/MISO38/MOSI41)");

    /* 4) display (LovyanGFX owns the bus transactions; bus_shared=true) */
    lcd.init();
    lcd.set_timing();
    lcd.setRotation(1);                  /* landscape 320x240, keyboard at bottom */
    lcd.fillScreen(0x0000);
    /* backlight: LEDC is the SOLE owner of GPIO42, set up AFTER the display so
     * nothing else can detach it (the dual-owner bug). Full on now — before
     * SD/radio init — so a later stall never looks like a dead screen. */
    ledcSetup(BL_LEDC_CH, BL_LEDC_FREQ, BL_LEDC_BITS);
    ledcAttachPin(BOARD_BL_PIN, BL_LEDC_CH);
    backlight_set(0);                    /* lit once the first frame is on the panel */
    Serial.println("[ok] ST7789 display init");

#if LZ_DISP_FAST
    nap_init();
#endif
    lv_init();
    static lv_disp_draw_buf_t draw_buf;
    static lv_disp_drv_t disp_drv;
    lv_disp_drv_init(&disp_drv);
#if LZ_DISP_FAST
    /* redraw and send only the changed areas, in bands (see band_mem) */
    lv_disp_draw_buf_init(&draw_buf, band_mem[0], band_mem[1], LZ_W * LZ_BAND_ROWS);
    Serial.printf("[ok] LVGL draw buffers: 2 x %d rows in internal RAM, DMA flush\n", LZ_BAND_ROWS);
    g_frame = (lv_color_t *)heap_caps_malloc(LZ_W * LZ_H * sizeof(lv_color_t), MALLOC_CAP_SPIRAM);
    if(!g_frame) { g_disp_mode = DM_DIRECT; Serial.println("[--] no PSRAM frame: screen changes go out in bands"); }
    line_load();
    if(LZ_DISP_TASK && snd_start()) g_send = DS_PACED;
    else Serial.println("[--] no display task: sending from the UI task");
    disp_drv.render_start_cb = render_start_cb;
#else
    /* Two full-frame buffers in PSRAM + full_refresh = each frame is composed
     * whole and pushed in one DMA transfer, so you never see a half-updated
     * frame (the panel has no TE/vsync line, so this is the practical fix for
     * the tearing). Falls back to a small internal-RAM buffer if PSRAM is out. */
    size_t fb_px = (size_t)LZ_W * LZ_H;
    lv_color_t *b1 = (lv_color_t *)heap_caps_malloc(fb_px * sizeof(lv_color_t), MALLOC_CAP_SPIRAM);
    lv_color_t *b2 = (lv_color_t *)heap_caps_malloc(fb_px * sizeof(lv_color_t), MALLOC_CAP_SPIRAM);
    if(b1 && b2) {
        lv_disp_draw_buf_init(&draw_buf, b1, b2, fb_px);
        disp_drv.full_refresh = 1;
        Serial.println("[ok] LVGL double full-frame buffers in PSRAM (tear-free)");
    } else {
        if(b1) heap_caps_free(b1);
        if(b2) heap_caps_free(b2);
        lv_disp_draw_buf_init(&draw_buf, draw_buf_mem, NULL, LZ_W * 40);
        Serial.println("[--] PSRAM framebuffers unavailable; partial buffer");
    }
#endif
    disp_drv.hor_res = LZ_W;
    disp_drv.ver_res = LZ_H;
    disp_drv.flush_cb = flush_cb;
    disp_drv.monitor_cb = monitor_cb;
    disp_drv.draw_buf = &draw_buf;
#if LZ_DISP_FAST
    lz_sc_init(lv_disp_drv_register(&disp_drv), &SC_OPS);
#else
    lv_disp_drv_register(&disp_drv);
#endif

    /* 5) I2C peripherals: keyboard (0x55) + GT911 touch */
    Wire.begin(BOARD_I2C_SDA, BOARD_I2C_SCL);
    pinMode(TOUCH_INT, INPUT);           /* touch + keyboard: input_tdeck.cpp, from boot_core() */
    static lv_indev_drv_t touch_drv;
    lv_indev_drv_init(&touch_drv);
    touch_drv.type = LV_INDEV_TYPE_POINTER;
    touch_drv.read_cb = touch_read_cb;
    touch_drv.feedback_cb = lz_press_feedback;
    touch_drv.scroll_limit = 6;          /* px before a touch becomes a drag; LVGL's 10 is felt */
    touch_drv.scroll_throw = 1;          /* lz_glide_step() slows the glide instead */
    g_touch_indev = lv_indev_drv_register(&touch_drv);
    lv_timer_set_period(touch_drv.read_timer, 16);   /* a drag follows the finger every frame */

    /* 6) trackball on main-MCU GPIOs (active-low pulse trains) */
    pinMode(TRACKBALL_UP, INPUT_PULLUP);
    pinMode(TRACKBALL_DOWN, INPUT_PULLUP);
    pinMode(TRACKBALL_LEFT, INPUT_PULLUP);
    pinMode(TRACKBALL_RIGHT, INPUT_PULLUP);
    pinMode(TRACKBALL_CLICK, INPUT_PULLUP);
    attachInterrupt(TRACKBALL_UP, isr_up, FALLING);
    attachInterrupt(TRACKBALL_DOWN, isr_down, FALLING);
    attachInterrupt(TRACKBALL_LEFT, isr_left, FALLING);
    attachInterrupt(TRACKBALL_RIGHT, isr_right, FALLING);
    attachInterrupt(TRACKBALL_CLICK, isr_click, CHANGE);
    Serial.println("[ok] trackball + keyboard input");

    /* 7) first frame, from what is known without the SD card. Everything else
     * loads from loop(), one boot_step() at a time, with the UI running. */
    uint8_t mac[6]; esp_read_mac(mac, ESP_MAC_WIFI_STA);
    uint32_t nodenum = ((uint32_t)mac[2] << 24) | ((uint32_t)mac[3] << 16) |
                       ((uint32_t)mac[4] << 8)  |  (uint32_t)mac[5];
    lz_svc_set_node_num(nodenum);        /* node id from the chip MAC, like Meshtastic */
    Serial.printf("[ok] node id !%08x\n", (unsigned)nodenum);
    lz_set_sysinfo_cb(tdeck_sysinfo);
    int look = 0, bright = 74;
    boot_look_load(&look, &bright);
    lz_ui_init_early(lv_scr_act(), look, bright);
    lv_refr_now(NULL);
    lz_disp_release();
#if LZ_DISP_FAST
    if(g_send != DS_OLD) snd_idle();     /* the picture first, then the light */
#endif
    lz_set_backlight_cb(backlight_set);
    lz_apply_brightness();
    lz_dbg_log(LZ_DBG_SYS, NULL, "boot: screen on");
    lz_wdt_start();
}

/* ---- staged boot ----
 * The screen comes up first; these steps then run from loop(), at most one per
 * pass, so frames and input keep going in between. */
enum { BOOT_CORE, BOOT_HISTORY, BOOT_RADIO, BOOT_WIFI, BOOT_APPFS, BOOT_PROBES, BOOT_WALLPAPER, BOOT_DONE };
static int g_boot_stage = BOOT_CORE;
static const char *g_datadir;            /* message store root, NULL = no card */

/* card, settings, names and chat list: all the UI needs to be usable */
static void boot_core(void)
{
    /* The Arduino SD lib is rooted at the card (VFS mount "/sd"), so mkdir is
     * SD-relative ("/limitlezz") while POSIX fopen uses the VFS path
     * ("/sd/limitlezz/..."). Getting this wrong = writes silently fail and
     * messages vanish on reopen. RAM-only if the card is absent. */
    digitalWrite(RADIO_CS, HIGH);
    /* it tries more than once: giving up on a slow card would show onboarding
     * and hide the user's messages for the whole session */
    bool card = lz_sd_start(SDCARD_CS);
    if(card) {
        g_datadir = "/sd/limitlezz";
        struct stat st;
        for(int i = 0; i < 3 && stat(g_datadir, &st) != 0; i++) {
            if(errno == ENOENT && lz_store_card_state() == LZ_CARD_OK) {      /* really not there */
                if(!SD.mkdir("/limitlezz")) g_datadir = "/sd";     /* fall back to the card root */
                break;
            }
            lz_store_card_restart();     /* cannot be read: no reason to start over elsewhere */
        }
    }
    Serial.printf("[%s] microSD %s\n", g_datadir ? "ok" : "--",
                  g_datadir ? g_datadir : "absent (RAM-only this session)");
    lz_dbg_log(LZ_DBG_SYS, NULL, "sd %s", g_datadir ? "ok" : "absent");
    digitalWrite(SDCARD_CS, HIGH);

    lz_svc_init_core(g_datadir, false);         /* false = no demo contacts/messages */
    lz_svc_set_dirty_cb(lz_ui_refresh);
    int sw, ix, iy;                      /* apply a saved touch calibration, if any */
    if(lz_store_load_touch(&sw, &ix, &iy)) {
        lz_touch_set_transform(sw, ix, iy);
        Serial.printf("[ok] touch calibration loaded: swap=%d invx=%d invy=%d\n", sw, ix, iy);
    }
    lz_input_begin();                    /* after the calibration: no touch lands wrong */
    lz_ui_ready();
    lz_cli_begin();                      /* serial command console */
    lz_dbg_log(LZ_DBG_SYS, NULL, "boot: usable");
}

/* write then read a file so the boot log proves the message store really
 * round-trips on this card */
static void sd_probe(void)
{
    if(!g_datadir) return;
    char probe[64]; snprintf(probe, sizeof probe, "%s/.probe", g_datadir);
    FILE *pf = fopen(probe, "wb");
    bool wrote = pf && fwrite("LZ", 1, 2, pf) == 2; if(pf) fclose(pf);
    char rb[3] = {0}; FILE *rf = fopen(probe, "rb");
    bool read_ok = rf && fread(rb, 1, 2, rf) == 2 && rb[0] == 'L' && rb[1] == 'Z';
    if(rf) fclose(rf);
    Serial.printf("[%s] message store read/write\n", (wrote && read_ok) ? "ok" : "FAIL");
    if(!wrote || !read_ok) lz_dbg_log(LZ_DBG_ERR, NULL, "sd read/write probe failed");
}

static void boot_step(void)
{
    switch(g_boot_stage) {
    case BOOT_CORE:
        boot_core();
        g_boot_stage++;
        break;
    case BOOT_HISTORY:                   /* one chat per pass */
        if(!lz_svc_init_history_step()) g_boot_stage++;
        break;
    case BOOT_RADIO:
        lz_svc_init_radio();
        Serial.printf("[%s] SX1262 radio (RadioLib begin=%d)\n",
                      lz_backend_ok() ? "ok" : "FAIL", lz_backend_begin_state());
        if(!lz_backend_ok()) lz_dbg_log(LZ_DBG_ERR, NULL, "radio init failed (%d)", lz_backend_begin_state());
        g_boot_stage++;
        break;
    case BOOT_WIFI:
        /* BLE is NOT started here: the NimBLE controller holds internal DMA RAM that
         * WiFi needs, so the two are mutually exclusive. BLE is brought up lazily
         * only when the user enables the companion (lz_mtc_ble_set_enabled), which
         * turns WiFi off first. Boot default = WiFi available, BLE off. */
        lz_wifi_init();
        g_boot_stage++;
        break;
    case BOOT_APPFS: {
        bool ok = FFat.begin(false, "/appfs", 3, "appfs");
        if(ok && !FFat.exists("/apps")) FFat.mkdir("/apps");
        Serial.printf("[%s] appfs %s\n", ok ? "ok" : "--", ok ? "/appfs" : "not mounted");
        if(ok) lz_svc_set_appfs_root("/appfs");
        if(ok && (S.view == LZ_V_FILES || S.view == LZ_V_APPSTORE)) lz_svc_ui_later();
        g_boot_stage++;
        break; }
    case BOOT_PROBES:
        Serial.printf("[%s] GT911 touch%s\n", lz_input_touch_addr() ? "ok" : "--",
                      lz_input_touch_addr() ? (lz_input_touch_addr() == 0x5D ? " @0x5D" : " @0x14") : " (not found)");
        if(!lz_input_touch_addr()) lz_dbg_log(LZ_DBG_ERR, NULL, "touch controller not found");
        Serial.printf("[%s] keyboard @0x55\n", lz_input_kb_present() ? "ok" : "--");
        if(!lz_input_kb_present()) lz_dbg_log(LZ_DBG_ERR, NULL, "keyboard not found");
        sd_probe();
        boot_look_save();
        g_boot_stage++;
        lz_dbg_log(LZ_DBG_SYS, NULL, "boot: all services up");
        Serial.println("=== boot complete ===");
        break;
    case BOOT_WALLPAPER:                 /* only faster drawing, so it comes last */
        if(!lq_wallpaper_step()) {
            g_boot_stage++;
            lz_dbg_log(LZ_DBG_SYS, NULL, "boot: wallpapers ready");
        }
        break;
    }
}

static uint32_t g_last_input_ms;     /* for the keyboard-light Auto timeout */

static void kb_backlight_update(void)
{
    int want;
    switch(S.settings.kb_light) {
        case 1: want = 200; break;                                   /* On      */
        case 2: want = 0; break;                                     /* Off     */
        default: want = (millis() - g_last_input_ms) < KB_BL_TIMEOUT_MS ? 200 : 0; break; /* Auto */
    }
    lz_input_kb_light(want);
}

/* finger down (also one that LVGL has not seen yet), or a list that moves */
static bool ui_touch_busy(void) { return lz_sc_busy() || g_touch_down || lz_input_touch_more(); }

/* Redraws for what the radio brought in wait while the user is busy: one takes
 * 80-140 ms, and the next key or touch would wait for it. At most 2 s after a key,
 * but never in the middle of a drag or while a list moves: it would stop there. */
#define INPUT_QUIET_MS 400
#define INPUT_HOLD_MS  2000
static uint32_t g_last_touch_ms;
static void redraw_poll(void)
{
    static uint32_t since;               /* when the wait began, 0 = not waiting */
    uint32_t now = millis();
    if(g_touch_down) g_last_touch_ms = now;
    bool hold = now - g_last_input_ms < INPUT_QUIET_MS || now - g_last_touch_ms < INPUT_QUIET_MS;
    const bool moves = ui_touch_busy();
    if(!hold || moves) since = 0;
    else if(!since) since = now | 1;
    else if((int32_t)(now - since) > INPUT_HOLD_MS) hold = false;
    if(lz_svc_ui_poll(moves ? LZ_UI_MOVES : hold ? LZ_UI_INPUT : LZ_UI_IDLE)) since = 0;
}

/* SNTP answers in the background; pick the time up once it is there */
static bool g_ntp_wait;
static void ntp_poll(void)
{
    if(!g_ntp_wait) return;
    if(!lz_svc_time_wants_ntp()) { g_ntp_wait = false; return; }   /* set by hand meanwhile */
    /* time() alone does not tell: after a restart it goes on from the last answer at
     * once, measured with a rough oscillator, and may be minutes off */
    if(sntp_get_sync_status() != SNTP_SYNC_STATUS_COMPLETED) return;
    g_ntp_wait = false;
    time_t t = time(NULL);
    lz_svc_set_time((uint32_t)t);
    struct tm tmv;
    gmtime_r(&t, &tmv);
    Serial.printf("[ok] time synced via NTP: %04d-%02d-%02d %02d:%02d UTC\n",
                  tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min);
}

/* until one of LVGL's timers is due, 0 = now */
static uint32_t lvgl_due_ms(void)
{
    uint32_t due = UINT32_MAX;
    for(lv_timer_t *t = lv_timer_get_next(NULL); t; t = lv_timer_get_next(t)) {
        if(t->paused) continue;
        uint32_t ran = lv_tick_elaps(t->last_run), left = ran >= t->period ? 0 : t->period - ran;
        if(left < due) due = left;
    }
    return due;
}

void loop()
{
    LZ_STAGE_SET(LOOP);
    LZ_STAGE(LAST);
    lz_disp_release();                   /* finish display DMA before radio/SD use the bus */
    LZ_STAGE_END(LAST);
    /* trackball roll: 2 pulses per focus step debounces jitter; a strong left
     * flick (many pulses at once) is a deliberate back gesture */
    /* vertical is responsive; horizontal has a bigger deadzone so left/right
     * (tab switch / back / column move) isn't twitchy */
    static const int STEP_V = 2, STEP_H = 3;
    static uint32_t boot_gap_ms;
    uint32_t boot_gap = millis() - boot_gap_ms;
    if(g_boot_stage != BOOT_DONE &&      /* a finger on the screen delays a step, but not forever */
       (g_boot_stage == BOOT_CORE || (boot_gap > 30 && (boot_gap > 1500 || !ui_touch_busy())))) {
        int stage = g_boot_stage;
        uint32_t b0 = millis();
        lz_wdt_at("boot step");
        boot_step();
        boot_gap_ms = millis();
        if(boot_gap_ms - b0 > 30)
            lz_dbg_log(LZ_DBG_PERF, NULL, "boot step %d took %u ms", stage, (unsigned)(boot_gap_ms - b0));
    }
    uint32_t t0 = millis();
    lz_wdt_at("input");
    LZ_STAGE(KEYS);
    bool input = false;
    for(int n = tb_take(&tb_up, STEP_V, 3); n > 0; n--)    { lz_dbg_set_input_src("trackball"); lz_ui_key(LZ_K_UP, 0);    input = true; }
    for(int n = tb_take(&tb_down, STEP_V, 3); n > 0; n--)  { lz_dbg_set_input_src("trackball"); lz_ui_key(LZ_K_DOWN, 0);  input = true; }
    /* sideways one step per loop: left is also "back", one flick must not leave twice */
    if(tb_take(&tb_left, STEP_H, 1))  { lz_dbg_set_input_src("trackball"); lz_ui_key(LZ_K_LEFT, 0);  input = true; }
    if(tb_take(&tb_right, STEP_H, 1)) { lz_dbg_set_input_src("trackball"); lz_ui_key(LZ_K_RIGHT, 0); input = true; }

    static bool click_was = false;
    bool missed = tb_clicked;
    tb_clicked = false;
    bool click = digitalRead(TRACKBALL_CLICK) == LOW;
    if(!click_was && (click || missed)) { lz_dbg_set_input_src("trackball"); lz_ui_key(LZ_K_ENTER, 0); input = true; }
    click_was = click;

    while(char c = lz_input_key()) {     /* all letters typed since the last pass */
        input = true;
        lz_dbg_set_input_src("keyboard");
        if(c == '\r' || c == '\n') lz_ui_key(LZ_K_ENTER, 0);
        else if(c == 8 || c == 127) lz_ui_key(LZ_K_DEL, 0);   /* backspace = delete char / back */
        else { lz_ui_key(LZ_K_CHAR, c); continue; }
        break;                           /* the next key belongs to what this one leaves on screen */
    }
    if(input) g_last_input_ms = millis();
    kb_backlight_update();
    lz_input_loop();
    LZ_STAGE_END(KEYS);

    lz_wdt_at("usb/ble");
    LZ_STAGE(SERVICES);
    lz_mtc_ble_poll();                   /* BLE advert/connection maintenance */
    if(lz_mcc_usb_active()) lz_mcc_usb_poll(); /* MeshCore companion mode: USB speaks MC0 text */
    else if(lz_mtc_active()) lz_mtc_poll();    /* Meshtastic companion mode: USB speaks Stream API */
    else lz_cli_poll();                        /* otherwise: the text command console */
    uint32_t t1 = millis();
    lz_wdt_at("services");
    if(g_boot_stage > BOOT_RADIO) lz_svc_loop();
    uint32_t t2 = millis();
    static int last_wifi = -1;
    bool wifi_up = g_boot_stage > BOOT_WIFI;
    lz_wdt_at("wifi");
    if(wifi_up) lz_wifi_loop();
    if(wifi_up && lz_wifi_status() != last_wifi) {
        int now = lz_wifi_status();
        /* on first WiFi connect, auto-sync the clock from NTP (UTC) */
        if(now == LZ_WIFI_CONNECTED && last_wifi != LZ_WIFI_CONNECTED && lz_svc_time_wants_ntp()) {
            configTime(0, 0, "pool.ntp.org", "time.nist.gov");
            g_ntp_wait = true;
        }
        lz_dbg_log(LZ_DBG_SYS, NULL, "wifi status %d -> %d", last_wifi, now);
        last_wifi = now;
        if(S.view == LZ_V_WIFI && !S.wifi_pw_mode) lz_svc_ui_later();
    }
    /* the scan completes asynchronously; refresh the open WiFi screen when fresh
     * results land — status alone may not change (e.g. a re-scan while connected),
     * so a status-only trigger would leave the list empty. */
    static uint32_t last_scan_gen;
    uint32_t scan_gen = lz_wifi_scan_gen();
    if(scan_gen != last_scan_gen) {
        last_scan_gen = scan_gen;
        if(S.view == LZ_V_WIFI && !S.wifi_pw_mode) lz_svc_ui_later();
    }
    /* opening the WiFi screen kicks a fresh scan so the list is current */
    static int last_view = -1;
    if(S.view != last_view) {
        if(S.view == LZ_V_WIFI && lz_wifi_enabled()) lz_wifi_scan();
        last_view = S.view;
    }

    /* Power saving: drop the CPU to 80 MHz (min for WiFi) when enabled */
    static int last_save = -1;
    if((int)S.settings.save != last_save) {
        last_save = S.settings.save;
        setCpuFrequencyMhz(S.settings.save ? 80 : 240);
        lz_dbg_log(LZ_DBG_SYS, NULL, "cpu %d MHz", S.settings.save ? 80 : 240);
    }

    /* touch-calibration tap captured in the input callback — apply it here,
     * outside LVGL's input processing (touchcal_register may rebuild) */
    if(g_cal_pending) { g_cal_pending = false; touchcal_register(g_cal_px, g_cal_py); }

    ntp_poll();
    lz_wdt_at("card/idle");
    lz_sd_poll(g_datadir);
    static uint32_t look_ms;             /* keep the first frame's copy of the settings fresh */
    if(g_boot_stage == BOOT_DONE && millis() - look_ms > 5000) { look_ms = millis(); boot_look_save(); }
    lz_idle_tick();                      /* sleep-after: dim + lock when idle */
    redraw_poll();                       /* at most one redraw for everything above */
    LZ_STAGE_END(SERVICES);
    uint32_t t3 = millis();
    lz_wdt_at("drawing");
    LZ_STAGE(TIMERS);
    /* LVGL refreshes before it moves its animations: move them first when a
     * refresh is due, or every frame shows the step before */
    lv_timer_t *refr = _lv_disp_get_refr_timer(NULL);
    if(refr && lv_tick_elaps(refr->last_run) >= refr->period) lv_anim_refr_now();
    lv_timer_handler();
    lz_disp_release();
    lz_sc_run();                         /* a list that moves; its last piece is still being sent below */
    LZ_STAGE_END(TIMERS);
    uint32_t t4 = millis();
    lz_wdt_at("mirror");
    LZ_STAGE(MIRROR);
    lz_mirror_poll(t4 - t3 >= 5 ? 2 : 6); /* screen mirror: catches up between frames, so that
                                           * watching the screen does not slow it down */
    LZ_STAGE_END(MIRROR);
    lz_dbg_device_tick(t4 - t0, t2 - t1, t4 - t3);
#if LZ_DISP_FAST
    {
        LZ_STAGE(LAST);
        lz_disp_release();               /* the pause below is also for whoever waits for the bus */
        LZ_STAGE_END(LAST);
    }
    snd_report();
#endif
    LZ_STAGE(DELAY);
#if LZ_DISP_FAST
    /* No pause while LVGL is behind (a list moves and its next frame is due), just
     * a turn for tasks of the same priority. But this core's idle task must run too:
     * it frees the memory of finished tasks. So at least one whole tick per 100 ms,
     * counting that the next pass takes as long as this one. */
    uint32_t due = lvgl_due_ms();        /* asked now: a compositor frame came after LVGL's timers */
    if(due == 0 && 2 * millis() - t0 - g_paused_ms < 100) yield();
    else {
        delay(due ? 1 : 2);              /* 2: the first tick may be nearly over */
        g_paused_ms = millis();
    }
#else
    delay(5);
#endif
    LZ_STAGE_END(DELAY);
}

#endif /* LZ_TARGET_TDECK */
