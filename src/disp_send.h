#pragma once
/* The display's sender task. Included by main_tdeck.cpp only.
 *
 * The UI task fills a band, queues it and goes on; this task is the only one that
 * puts pixels on the SPI bus. It never holds the bus for longer than one block
 * (16 columns, 0.6 to 0.8 ms) and lets go in between, so the radio task always
 * gets in. It runs on the UI's core just below the radio task: giving the bus up
 * then runs a waiting radio task at once.
 *
 * Moving pictures and new screens go out by columns, the way the panel refreshes
 * itself, and at exactly its speed: block k starts no earlier than its place in
 * the refresh. Two fronts moving alike do not cross, wherever the write started,
 * so there is no tear, whatever the number of rows. Sending the same bytes as fast
 * as possible would tear in every fifth refresh. A new frame starts at the
 * earliest one refresh after the last one.
 *
 * LVGL's own bands (a clock, a focus step) go out by rows, unpaced, in pieces of
 * 12 rows: composing them by columns would take a whole refresh per band.
 *
 * Every block sets its own window, so nothing that happens on the bus between two
 * blocks can shift the picture.
 *
 * And no block can reach the radio or the SD card, whatever other code does with
 * their selects: see snd_cut(). */
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <soc/gpio_struct.h>
#include <soc/gpio_sig_map.h>
#include <esp_rom_gpio.h>

#define SND_PRIO      9                  /* loopTask 1, radio task 10; all on core 1 */
#define SND_STACK     2048               /* deepest call path 720 bytes, one interrupt frame and the vector registers 540 */
#define SND_QUEUE     28                 /* two buffers of the compositor's rectangles */
#define SND_COLS      16                 /* columns per bus hold */
#define SND_ROWS_PX   3840               /* pixels per bus hold when sending rows: 0.77 ms */
#define SND_LATE_US   200

/* how the panel reads what comes next, and how a job is sent */
enum {
    SND_BY_ROWS = 1,
    SND_LE = 2,                          /* 16-bit, low byte first: the panel swaps */
    SND_PANEL_BITS = SND_BY_ROWS | SND_LE,
    SND_WAIT = 0x10,                     /* do not start before `slot` */
    SND_PACED = 0x20,                    /* and keep every block in step from there */
    SND_LAST = 0x40,                     /* the buffer is free after this one */
};

typedef struct {
    uint32_t slot;                       /* when column x is due, micros() */
    int16_t  x, w;
    uint16_t at;                         /* its first pixel in band_mem[buf] */
    uint8_t  y[3], h[3];                 /* up to three pieces above each other in the same columns; their pixels follow each other */
    uint8_t  n : 2, buf : 1;
    uint8_t  fl;
} snd_job_t;
static_assert(sizeof(snd_job_t) == 20 && LZ_H < 256 && LZ_W * LZ_BAND_ROWS < 65536, "20 bytes, and all fits");

static QueueHandle_t      g_snd_q;
static StaticQueue_t      g_snd_qs;
static SemaphoreHandle_t  g_snd_done;
static TaskHandle_t       g_snd_task;
static esp_timer_handle_t g_snd_timer;
static volatile bool      g_snd_pending[2];
static uint32_t           g_snd_due[2];  /* UI task: about when each buffer is free */
static uint32_t           g_line_ns = LZ_PHASE_LINE_NS;
static uint8_t            g_snd_panel = 0xFF;    /* the panel's present state; 0xFF = unknown */
static struct { volatile uint32_t hold_max, wait_max, late, late_max, blocks, gap_min; } g_snd_st;

/* ---------------- the task ----------------
 * In internal RAM (1 KB): it wakes for every block, about 20 times per frame, in
 * between drawing that has pushed it out of the instruction cache. */

static void snd_timer_cb(void *) { if(g_snd_task) xTaskNotifyGive(g_snd_task); }

static void IRAM_ATTR snd_until(uint32_t t)
{
    for(;;) {
        int32_t left = (int32_t)(t - micros());
        if(left <= 0) return;
        if(left < 40) { while((int32_t)(t - micros()) > 0) { } return; }
        esp_timer_stop(g_snd_timer);     /* an old notification only means one more look at the clock */
        esp_timer_start_once(g_snd_timer, (uint64_t)(left - 15));
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(left / 1000 + 2));
    }
}

/* ---- the radio and the card, on the same wires ----
 * A chip reads every byte that is clocked while its select is low. Only who holds
 * the bus may pull one low. RadioLib pulled the radio's low first and asked for the
 * bus then: a block of pixels became a command, and one of them hung the radio. That
 * is mended (lz_radio_hal.h), but the next library may do it again, so:
 * - During a block both selects are cut off from their output bits and driven high.
 *   Who pulls one low meanwhile has it low once the block is through.
 * - One that is low when the sender gets the bus belongs to somebody about to ask
 *   for it. The sender gives the bus back and looks again every 0.2 ms. After 5 ms
 *   it raises the select itself: a driver lowers it again when it has the bus. */
#define SND_CUT       (SIG_IN_FUNC208_IDX | 1 << 10)     /* a constant 1; bit 10: the pin stays an output */
#define SND_DODGE_US  5000
static_assert(RADIO_CS < 32 && SDCARD_CS >= 32, "snd_low() reads one from each register");
static struct {                          /* since the start; [radio, card] */
    volatile uint32_t before[2], during[2];      /* found low before a block; pulled low during one */
    volatile uint32_t missed;            /* during a block, and the pin was connected again: bytes may have got through */
    volatile uint32_t raised, wait_max;
    uint32_t ns;                         /* what all this costs per block */
} g_snd_sel;

static inline __attribute__((always_inline)) void snd_cut(uint32_t from)
{
    GPIO.func_out_sel_cfg[RADIO_CS].val = from;
    GPIO.func_out_sel_cfg[SDCARD_CS].val = from;
}
static inline __attribute__((always_inline)) uint32_t snd_low(void)       /* wanted low: 1 the radio's, 2 the card's */
{
    return (~GPIO.out >> RADIO_CS & 1) | (~GPIO.out1.val >> (SDCARD_CS - 32) & 1) << 1;
}
static void snd_count(volatile uint32_t *n, uint32_t low) { if(low & 1) n[0]++; if(low & 2) n[1]++; }
static __attribute__((noinline)) void snd_caught(uint32_t low)
{
    snd_count(g_snd_sel.during, low);
    if((low & 1 && (GPIO.func_out_sel_cfg[RADIO_CS].val & 0x1FF) != SIG_IN_FUNC208_IDX) ||      /* pinMode() does that */
       (low & 2 && (GPIO.func_out_sel_cfg[SDCARD_CS].val & 0x1FF) != SIG_IN_FUNC208_IDX)) g_snd_sel.missed++;
}
static __attribute__((noinline)) void snd_dodge(uint32_t low)
{
    const uint32_t t0 = micros();
    snd_count(g_snd_sel.before, low);
    while(low && micros() - t0 < SND_DODGE_US) {
        lcd.endWrite();
        snd_until(micros() + 200);       /* asleep, without the bus: they get on */
        lcd.startWrite();
        low = snd_low();
    }
    if(low & 1) GPIO.out_w1ts = 1 << RADIO_CS;       /* digitalWrite() could need more stack than there is */
    if(low & 2) GPIO.out1_w1ts.val = 1 << (SDCARD_CS - 32);
    if(low) g_snd_sel.raised++;
    const uint32_t w = micros() - t0;
    if(w > g_snd_sel.wait_max) g_snd_sel.wait_max = w;
}

static bool     g_snd_held, g_snd_sending;
static uint32_t g_snd_t0, g_snd_gone;    /* bus taken; when the present transfer is through */
static uint32_t g_snd_freed;             /* bus given back; 0 = not within a frame */

static void IRAM_ATTR snd_take(void)
{
    if(g_snd_held) return;
    uint32_t t = micros();
    if(g_snd_freed && t - g_snd_freed < g_snd_st.gap_min) g_snd_st.gap_min = t - g_snd_freed;
    lcd.startWrite();
    if(uint32_t low = snd_low()) snd_dodge(low);
    snd_cut(SND_CUT);
    g_snd_t0 = micros();
    if(g_snd_t0 - t > g_snd_st.wait_max) g_snd_st.wait_max = g_snd_t0 - t;
    g_snd_held = true;
}

static void IRAM_ATTR snd_wire(void)               /* the present transfer is through */
{
    if(g_snd_sending) snd_until(g_snd_gone);
    g_snd_sending = false;
    lcd.waitDMA();
}

static void IRAM_ATTR snd_give(void)
{
    if(!g_snd_held) return;
    snd_wire();
    if(uint32_t low = snd_low()) snd_caught(low);
    snd_cut(SIG_GPIO_OUT_IDX);
    uint32_t held = micros() - g_snd_t0;
    if(held > g_snd_st.hold_max) g_snd_st.hold_max = held;
    g_snd_st.blocks++;
    g_snd_held = false;
    lcd.endWrite();                      /* a waiting radio task runs here */
    g_snd_freed = micros() | 1;
}

static void snd_px(const uint8_t *px, uint32_t bytes, int c0, int c1, int r0, int r1)
{
    snd_wire();
    lcd.window(c0, c1, r0, r1);
    lcd.pixels(px, bytes);
    g_snd_gone = micros() + bytes / (LZ_DISP_SPI_HZ / 8000000);
    g_snd_sending = true;
}

static void snd_panel(uint8_t fl)
{
    fl &= SND_PANEL_BITS;
    if(fl == g_snd_panel) return;
    snd_wire();
    lcd.layout(fl & SND_BY_ROWS, fl & SND_LE);
    g_snd_panel = fl;
}

static void IRAM_ATTR snd_run(const snd_job_t *j)
{
    static int cols;                     /* columns sent since the bus was taken */
    static uint8_t was;
    if(j->fl & SND_BY_ROWS || was != (j->fl & SND_PANEL_BITS)) snd_give();
    if(!g_snd_held) cols = 0;
    was = j->fl & SND_PANEL_BITS;
    const lv_color_t *px = band_mem[j->buf] + j->at;

    if(j->fl & SND_BY_ROWS) {
        int w = j->w, step = SND_ROWS_PX / w;
        if(step < 1) step = 1;
        for(int y = 0; y < j->h[0]; y += step) {
            int n = j->h[0] - y < step ? j->h[0] - y : step;
            snd_take();
            snd_panel(j->fl);
            snd_px((const uint8_t *)(px + y * w), (uint32_t)(2 * n * w), j->x, j->x + w - 1, j->y[0] + y, j->y[0] + y + n - 1);
            snd_give();
        }
        g_snd_freed = 0;
    } else for(int x = 0; x < j->w; ) {
        int n = SND_COLS - cols;         /* narrow strips share a hold */
        if(n > j->w - x) n = j->w - x;
        if(!g_snd_held && j->fl & (SND_PACED | (x ? 0 : SND_WAIT))) {
            uint32_t slot = j->slot + (uint32_t)x * g_line_ns / 1000;
            if(j->fl & SND_WAIT && !x) g_snd_freed = 0;
            snd_until(slot);
            snd_take();
            int32_t late = (int32_t)(micros() - slot);
            if(j->fl & SND_PACED && late > SND_LATE_US) {
                g_snd_st.late++;
                if((uint32_t)late > g_snd_st.late_max) g_snd_st.late_max = late;
            }
        }
        snd_take();
        snd_panel(j->fl);
        const lv_color_t *p = px;
        for(int k = 0; k < j->n; p += j->w * j->h[k++])
            snd_px((const uint8_t *)(p + x * j->h[k]), (uint32_t)(2 * n * j->h[k]),
                   j->y[k], j->y[k] + j->h[k] - 1, j->x + x, j->x + x + n - 1);
        x += n;
        cols += n;
        if(cols >= SND_COLS) { snd_give(); cols = 0; }
    }
    if(j->fl & SND_LAST) {
        snd_give();
        g_snd_pending[j->buf] = false;
        xSemaphoreGive(g_snd_done);
    }
}

static void IRAM_ATTR snd_task(void *)
{
    snd_job_t j;
    for(;;) {
        if(xQueueReceive(g_snd_q, &j, 0) != pdTRUE) {
            snd_give();                  /* never sleep on the bus */
            xQueueReceive(g_snd_q, &j, portMAX_DELAY);
        }
        snd_run(&j);
    }
}

/* ---------------- for the UI task ---------------- */

/* Does the cut-off work, there and back, read from the pins themselves? With the bus
 * in hand and nothing clocked. If it does not, there is no sender task. */
static bool snd_cut_works(void)
{
    bool ok = true;
    esp_rom_gpio_connect_in_signal(GPIO_MATRIX_CONST_ONE_INPUT, SIG_IN_FUNC208_IDX, false);
    lcd.startWrite();
    for(uint8_t pin : { RADIO_CS, SDCARD_CS }) {
        ok = ok && digitalRead(pin);
        snd_cut(SND_CUT);
        digitalWrite(pin, LOW);
        delayMicroseconds(1);
        ok = ok && digitalRead(pin);
        snd_cut(SIG_GPIO_OUT_IDX);
        delayMicroseconds(1);
        ok = ok && !digitalRead(pin);
        digitalWrite(pin, HIGH);
        delayMicroseconds(1);
        ok = ok && digitalRead(pin);
    }
    const uint32_t c = ESP.getCycleCount();
    for(int i = 0; i < 16; i++) { snd_low(); snd_cut(SND_CUT); snd_low(); snd_cut(SIG_GPIO_OUT_IDX); }
    g_snd_sel.ns = (ESP.getCycleCount() - c) * 1000 / 16 / getCpuFrequencyMhz();
    lcd.endWrite();
    if(!ok) Serial.println("[!!] the radio's and the card's select cannot be held high");
    return ok;
}

static bool snd_start(void)
{
    if(g_snd_task) return true;
    if(!snd_cut_works()) return false;
    const esp_timer_create_args_t a = { .callback = snd_timer_cb, .arg = NULL, .dispatch_method = ESP_TIMER_TASK,
                                        .name = "lz_disp", .skip_unhandled_events = true };
    g_snd_st.gap_min = UINT32_MAX;
    if(!g_snd_q) {                       /* only tasks touch it, so PSRAM will do */
        void *mem = heap_caps_malloc_prefer(SND_QUEUE * sizeof(snd_job_t), 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_8BIT);
        if(mem) g_snd_q = xQueueCreateStatic(SND_QUEUE, sizeof(snd_job_t), (uint8_t *)mem, &g_snd_qs);
    }
    if(!g_snd_done) g_snd_done = xSemaphoreCreateBinary();
    if(!g_snd_timer && esp_timer_create(&a, &g_snd_timer) != ESP_OK) g_snd_timer = NULL;
    return g_snd_q && g_snd_done && g_snd_timer &&
           xTaskCreatePinnedToCore(snd_task, "lz_disp", SND_STACK, NULL, SND_PRIO, &g_snd_task, 1) == pdPASS;
}

static inline bool snd_busy(int buf) { return g_snd_pending[buf]; }
static void snd_wait(int buf)            /* asleep all the while */
{
    if(!g_snd_pending[buf]) return;
    uint32_t t0 = micros();
    while(g_snd_pending[buf]) xSemaphoreTake(g_snd_done, pdMS_TO_TICKS(5));
    if(micros() - t0 >= 2000) g_paused_ms = millis();     /* the sender only wakes between blocks, so the idle task ran */
}
static void snd_idle(void)     { snd_wait(0); snd_wait(1); }     /* the bus is free of us, too */
static int  snd_left_us(int buf)
{
    int32_t left = (int32_t)(g_snd_due[buf] - micros());
    return !g_snd_pending[buf] ? 0 : left > 0 ? left : 0;
}

static void snd_put(const snd_job_t *j)
{
    if(j->fl & SND_LAST) g_snd_pending[j->buf] = true;
    xQueueSend(g_snd_q, j, portMAX_DELAY);
}

/* the start of a frame that goes out by columns: now, or one refresh after the
 * last one started. Faster frames would never be seen, only skipped unevenly. */
static uint32_t snd_frame_start(void)
{
    static uint32_t last;
    const uint32_t period = (uint32_t)((uint64_t)g_line_ns * LZ_PHASE_LINES / 1000);
    uint32_t now = micros(), t = last + period;
    /* the last one may itself still be waiting its turn: two buffers, so up to two
     * refreshes ahead. More than that is a clock that has gone round. */
    if((int32_t)(t - now) < 0 || t - now > 3 * period) t = now;
    return last = t;
}

/* loop(): somebody pulled a select low without the bus. Kept off, but tell */
static void snd_report(void)
{
    static uint32_t told, at;
    const uint32_t n = g_snd_sel.before[0] + g_snd_sel.before[1] + g_snd_sel.during[0] + g_snd_sel.during[1];
    if(n == told || millis() - at < 5000) return;
    told = n;
    at = millis();
    lz_dbg_log(LZ_DBG_ERR, NULL, "selected without the bus: radio %u, sd %u times; %u not kept off the pixels",
               (unsigned)(g_snd_sel.before[0] + g_snd_sel.during[0]), (unsigned)(g_snd_sel.before[1] + g_snd_sel.during[1]),
               (unsigned)g_snd_sel.missed);
}
