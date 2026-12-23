/* One task owns the I2C bus: the GT911 touch controller and the keyboard.
 *
 * The GT911 measures every 10 ms, but does not replace a report that nobody has
 * collected (GT911 Programming Guide, section 5). Read once per frame, a drag
 * therefore follows a position from the previous frame. Here every report is
 * collected as soon as the chip announces it, stamped and queued. The keyboard
 * remembers only one letter, so it is emptied from here too, also while the UI
 * is busy building a screen.
 *
 * `touch poll` switches back to reading the GT911 from the UI, once per frame. */
#ifdef LZ_TARGET_TDECK
#include <Arduino.h>
#include <Wire.h>
#include <Preferences.h>
#include "input_tdeck.h"
#include "services/debug_trace.h"

#define TOUCH_INT     16
#define KB_ADDR       0x55
#define KB_PERIOD_MS  15
#define TASK_STACK    3072          /* bytes, internal RAM; `touch chip` shows what is left */

/* GT911 registers */
#define R_CONFIG      0x8047        /* 184 bytes, then checksum and "take it" flag */
#define R_INT_MODE    0x804D        /* bits 0-1: 0 rising, 1 falling, 2 low, 3 high while a report waits */
#define R_FILTER      0x804F
#define R_AWAKE       0x8055        /* bits 0-3: seconds without touch before the slow scan */
#define R_PERIOD      0x8056        /* bits 0-3: report period 5+N ms */
#define R_CHECKSUM    0x80FF
#define R_FRESH       0x8100
#define R_PRODUCT     0x8140
#define R_STATUS      0x814E        /* bit 7 = report ready, bits 0-3 fingers; the first finger follows */
#define CONFIG_LEN    184

static SemaphoreHandle_t g_bus;     /* a clock change and the transfer after it belong together */
static TaskHandle_t      g_task;
static portMUX_TYPE      g_mux = portMUX_INITIALIZER_UNLOCKED;
static lz_touchq_t       g_q;
static char              g_keys[16];
static volatile uint8_t  g_key_head, g_key_n, g_key_lost;
static volatile uint8_t  g_addr;
static volatile bool     g_kb_seen, g_poll;
static volatile int      g_light = -1;

static volatile uint32_t g_int_us, g_int_n;
static volatile bool     g_int_new;
static uint8_t           g_reg_int, g_reg_filter, g_reg_awake, g_reg_period;

/* ---- bus ---- */
static void bus_take(uint32_t hz) { xSemaphoreTake(g_bus, portMAX_DELAY); Wire.setClock(hz); }
static void bus_give(void)        { xSemaphoreGive(g_bus); }

static bool gt_read(uint16_t reg, uint8_t *buf, int len)      /* holding the bus */
{
    Wire.beginTransmission(g_addr);
    Wire.write(reg >> 8);
    Wire.write(reg & 0xFF);
    /* not a stop: the return value says nothing yet, the transfer runs in requestFrom() */
    Wire.endTransmission(false);
    if(Wire.requestFrom((int)g_addr, len) != len) return false;
    for(int i = 0; i < len; i++) buf[i] = Wire.read();
    return true;
}

static bool gt_write8(uint16_t reg, uint8_t v)
{
    Wire.beginTransmission(g_addr);
    Wire.write(reg >> 8);
    Wire.write(reg & 0xFF);
    Wire.write(v);
    return Wire.endTransmission() == 0;
}

/* ---- touch reports ---- */
typedef struct { int16_t x, y; bool down; uint32_t us; } report_t;

static bool report_read(report_t *r)       /* false = nothing new */
{
    uint8_t b[6];                          /* status, finger id, x low/high, y low/high */
    bus_take(400000);
    bool ok = gt_read(R_STATUS, b, sizeof b) && (b[0] & 0x80);
    if(ok) gt_write8(R_STATUS, 0);         /* collected: the chip may write the next one */
    bus_give();
    if(!ok) return false;
    uint32_t now = micros();
    r->us = g_int_new && now - g_int_us < 12000 ? g_int_us : now;
    g_int_new = false;
    r->down = (b[0] & 0x0F) > 0;
    r->x = (int16_t)(b[2] | (b[3] << 8));
    r->y = (int16_t)(b[4] | (b[5] << 8));
    return true;
}

static void report_put(const report_t *r)
{
    uint32_t ms = millis() - (micros() - r->us) / 1000;
    portENTER_CRITICAL(&g_mux);
    lz_touchq_put(&g_q, r->down, r->x, r->y, ms);
    portEXIT_CRITICAL(&g_mux);
}

static void IRAM_ATTR int_isr(void)
{
    g_int_us = micros();
    g_int_n++;
    g_int_new = true;
    BaseType_t woke = pdFALSE;
    if(g_task) vTaskNotifyGiveFromISR(g_task, &woke);
    if(woke) portYIELD_FROM_ISR();
}

static bool touch_find(void)
{
    static const uint8_t addrs[2] = { 0x5D, 0x14 };
    for(int i = 0; i < 2 && !g_addr; i++) {
        bus_take(400000);
        Wire.beginTransmission(addrs[i]);
        bool here = Wire.endTransmission() == 0;
        bus_give();
        if(!here) continue;
        g_addr = addrs[i];
        bus_take(400000);
        gt_read(R_INT_MODE, &g_reg_int, 1);
        gt_read(R_FILTER, &g_reg_filter, 1);
        gt_read(R_AWAKE, &g_reg_awake, 1);
        gt_read(R_PERIOD, &g_reg_period, 1);
        bus_give();
        int mode = g_reg_int & 3;
        attachInterrupt(TOUCH_INT, int_isr, mode == 0 || mode == 3 ? RISING : FALLING);
    }
    return g_addr != 0;
}

/* ---- keeping the chip awake ----
 * After R_AWAKE seconds without a touch it scans every 40 ms instead of 10. The
 * setting is part of a block the chip only accepts with the right checksum, and
 * which it may keep: change one value, check, and put it back if anything looks
 * wrong. Only on request (`touch awake on`), then again at every start. */
enum { REQ_NONE, REQ_AWAKE, REQ_AGE, REQ_KBD };
static volatile int  g_req, g_done;        /* asked for / finished, printed by lz_input_loop() */
static volatile int  g_awake_want = -1;    /* seconds */
static int           g_awake_was = -1;     /* before we changed it */
static bool          g_awake_on;           /* the user's last wish: on or off */
static const char   *g_awake_err;

static bool config_read(uint8_t *c)        /* CONFIG_LEN + checksum; false = not to be trusted */
{
    bool ok = true;
    bus_take(400000);
    for(int i = 0; i <= CONFIG_LEN && ok; i += 32)
        ok = gt_read(R_CONFIG + i, c + i, CONFIG_LEN + 1 - i < 32 ? CONFIG_LEN + 1 - i : 32);
    bus_give();
    uint8_t sum = 0;
    for(int i = 0; i <= CONFIG_LEN; i++) sum += c[i];
    return ok && sum == 0;
}

static bool config_set_awake(uint8_t value, uint8_t checksum)
{
    bus_take(400000);
    bool ok = gt_write8(R_AWAKE, value) && gt_write8(R_CHECKSUM, checksum) && gt_write8(R_FRESH, 1);
    bus_give();
    vTaskDelay(pdMS_TO_TICKS(100));
    uint8_t c[CONFIG_LEN + 1], id[3] = { 0 };
    ok = config_read(c) && ok && c[R_AWAKE - R_CONFIG] == value;
    bus_take(400000);
    ok = gt_read(R_PRODUCT, id, 3) && ok && !memcmp(id, "911", 3);
    bus_give();
    g_reg_awake = c[R_AWAKE - R_CONFIG];
    return ok;
}

static void awake_run(int seconds)
{
    uint8_t c[CONFIG_LEN + 1];
    g_awake_err = NULL;
    if(!g_addr) { g_awake_err = "no touch controller"; return; }
    if(!config_read(c)) { g_awake_err = "its settings do not read back cleanly; nothing was changed"; return; }
    uint8_t old = c[R_AWAKE - R_CONFIG], sum = c[CONFIG_LEN];
    g_awake_was = old & 0x0F;
    if(g_awake_was == seconds) return;
    uint8_t value = (uint8_t)((old & 0xF0) | seconds);
    if(config_set_awake(value, (uint8_t)(sum + old - value))) return;
    g_awake_err = config_set_awake(old, sum) ? "the chip refused it; the old setting is back"
                                             : "the chip refused it, and the old setting could not be confirmed";
}

/* ---- keyboard ---- */
static void kb_tick(void)
{
    static uint32_t last, light_ms;
    static int light = -1;
    uint32_t now = millis();
    if(now - last < KB_PERIOD_MS) return;
    last = now;
    bus_take(100000);
    int c = Wire.requestFrom(KB_ADDR, 1) == 1 ? Wire.read() : -1;
    if(c >= 0) g_kb_seen = true;
    int want = g_light;
    if(want >= 0 && want != light && now - light_ms >= 300) {     /* the LED hangs on the keyboard's own chip */
        light_ms = now;
        Wire.beginTransmission(KB_ADDR);
        Wire.write(0x01);
        Wire.write((uint8_t)want);
        if(Wire.endTransmission() == 0) light = want;             /* else again: it may still be starting */
    }
    bus_give();
    if(c <= 0) return;
    portENTER_CRITICAL(&g_mux);
    if(g_key_n < sizeof g_keys) { g_keys[(g_key_head + g_key_n) % sizeof g_keys] = (char)c; g_key_n++; }
    else g_key_lost++;
    portEXIT_CRITICAL(&g_mux);
}

/* does the keyboard's program know the raw mode (command 3)? Then it answers
 * five bytes of key matrix, all zero with no key held; an older one answers one
 * letter and the rest reads as 0xFF. Only a question, always switched back. */
static uint8_t g_kbd[3][5];
static bool    g_kbd_ok;
static void kbd_run(void)
{
    bus_take(100000);
    Wire.beginTransmission(KB_ADDR); Wire.write(0x03); g_kbd_ok = Wire.endTransmission() == 0;
    for(int k = 0; k < 3; k++) {
        vTaskDelay(pdMS_TO_TICKS(50));
        int n = Wire.requestFrom(KB_ADDR, 5);
        for(int i = 0; i < 5; i++) {
            g_kbd[k][i] = i < n ? (uint8_t)Wire.read() : 0xEE;
            if(g_kbd[k][i]) g_kbd_ok = false;
        }
    }
    Wire.beginTransmission(KB_ADDR); Wire.write(0x04); Wire.endTransmission();
    for(int k = 0; k < 6; k++) {           /* leftovers of the longer answers are not letters */
        vTaskDelay(pdMS_TO_TICKS(10));
        if(Wire.requestFrom(KB_ADDR, 1) == 1) Wire.read();
    }
    bus_give();
}

/* ---- `touch age` ----
 * Part 1, 5 s: collect like the UI used to (once per 28 ms), and right after each
 * report also the next one. If the chip kept an old report, the finger covers
 * about 25 ms of its way between the two; otherwise only one period, 10 ms.
 * Part 2, 5 s: how old reports are when the UI gets them now. */
#define AGE_MAX 160
typedef struct { report_t a, b; } age_pair_t;
static age_pair_t       *g_pairs;          /* PSRAM, only during the test */
static volatile int      g_pair_n;
static volatile bool     g_age_live;       /* part 2 is running */
static volatile uint32_t g_age_t0;
static uint32_t          g_age_sum, g_age_n, g_age_worst;

static bool report_wait(report_t *r, int ms)
{
    for(uint32_t t0 = millis(); millis() - t0 < (uint32_t)ms; vTaskDelay(1)) if(report_read(r)) return true;
    return false;
}

static void age_run(void)
{
    g_pair_n = 0;
    for(uint32_t t0 = millis(); millis() - t0 < 5000 && g_pair_n < AGE_MAX; ) {
        report_t a, b;
        vTaskDelay(pdMS_TO_TICKS(28));
        kb_tick();
        if(!report_read(&a)) continue;
        report_put(&a);
        if(!report_wait(&b, 12)) continue;
        report_put(&b);
        if(a.down && b.down) { g_pairs[g_pair_n].a = a; g_pairs[g_pair_n].b = b; g_pair_n = g_pair_n + 1; }
    }
    ulTaskNotifyTake(pdTRUE, 0);
}

/* ---- the task ---- */
static void touch_collect(void)
{
    static bool down, pulses;              /* pulses: reports are announced, no need to look often */
    static uint32_t last_us;
    TickType_t wait = pdMS_TO_TICKS(!down ? KB_PERIOD_MS : pulses ? 12 : 4);
    bool woken = ulTaskNotifyTake(pdTRUE, wait) > 0;
    if(!g_addr || g_poll) { down = false; return; }
    if(micros() - last_us < 1500) vTaskDelay(1);           /* a line that never rests must not take the core */
    report_t r;
    for(int i = 0; ; i++) {
        bool announced = g_int_new;
        if(report_read(&r)) {
            pulses = announced;
            if(r.down || down) report_put(&r);
            down = r.down;
            break;
        }
        if(!woken || i == 2) break;
        vTaskDelay(1);                     /* the pulse can come just before the report is there */
    }
    last_us = micros();
}

static void input_task(void *arg)
{
    (void)arg;
    uint32_t find_ms = 0;
    for(;;) {
        if(!g_addr && (!find_ms || millis() - find_ms > 500)) { find_ms = millis() | 1; touch_find(); }
        int req = g_req;
        if(req && !g_done && (g_addr || req != REQ_AWAKE || millis() > 20000)) {
            if(req == REQ_AWAKE) awake_run(g_awake_want);
            else if(req == REQ_AGE) age_run();
            else if(req == REQ_KBD) kbd_run();
            g_done = req;
        }
        touch_collect();
        kb_tick();
    }
}

/* ---- UI side ---- */
void lz_input_begin(void)
{
    g_bus = xSemaphoreCreateMutex();
    Preferences p;
    if(p.begin("lzboot", true)) {
        if(p.isKey("tp_was")) { g_awake_want = 15; g_req = REQ_AWAKE; }
        p.end();
    }
    if(xTaskCreatePinnedToCore(input_task, "input", TASK_STACK, NULL, 5, &g_task, 0) != pdPASS) {
        g_task = NULL;                     /* no memory: everything from the UI, as it used to be */
        g_poll = true;
        g_req = REQ_NONE;
        lz_dbg_log(LZ_DBG_ERR, NULL, "input task did not start; polling");
    }
}

uint8_t lz_input_touch_addr(void) { return g_addr; }
bool lz_input_kb_present(void)    { return g_kb_seen; }
void lz_input_kb_light(int duty)  { g_light = duty; }

bool lz_input_touch(lz_touch_t *t)
{
    if(!g_bus) return false;
    if(g_poll) {
        report_t r;
        if(!g_addr || !report_read(&r)) return false;
        t->x = r.x; t->y = r.y; t->ms = millis();
        t->kind = r.down ? LZ_TOUCH_MOVE : LZ_TOUCH_RELEASE;
        return true;
    }
    portENTER_CRITICAL(&g_mux);
    bool ok = lz_touchq_get(&g_q, t);
    portEXIT_CRITICAL(&g_mux);
    if(ok && g_age_live && t->kind == LZ_TOUCH_MOVE) {
        uint32_t age = millis() - t->ms;
        g_age_sum += age; g_age_n++;
        if(age > g_age_worst) g_age_worst = age;
    }
    return ok;
}
bool lz_input_polled(void)     { return g_poll; }
bool lz_input_touch_more(void) { return g_q.n > 0; }
void lz_input_touch_clear(void)
{
    portENTER_CRITICAL(&g_mux);
    lz_touchq_clear(&g_q);
    portEXIT_CRITICAL(&g_mux);
}

char lz_input_key(void)
{
    if(!g_key_n) return 0;
    portENTER_CRITICAL(&g_mux);
    char c = g_keys[g_key_head];
    g_key_head = (g_key_head + 1) % sizeof g_keys;
    g_key_n--;
    portEXIT_CRITICAL(&g_mux);
    return c;
}

static int cmp_f(const void *a, const void *b) { float d = *(const float *)a - *(const float *)b; return d < 0 ? -1 : d > 0; }

static void age_print(void)
{
    float *lag = (float *)(g_pairs + AGE_MAX);   /* ms of finger movement between the two reports */
    int n = 0;
    Serial.println("\n[touch age] part 1, read once per 28 ms:");
    for(int i = 1; i < g_pair_n; i++) {
        const age_pair_t *p = &g_pairs[i], *q = &g_pairs[i - 1];
        float dt = (p->b.us - q->b.us) / 1000.0f;
        if(dt > 100) continue;             /* finger was lifted in between */
        float way = hypotf(p->b.x - q->b.x, p->b.y - q->b.y), gap = hypotf(p->b.x - p->a.x, p->b.y - p->a.y);
        float speed = way / dt;            /* px per ms */
        if(speed < 0.15f) continue;
        lag[n] = gap / speed;
        if(n % 8 == 0) Serial.printf("  (%d,%d) then (%d,%d): %.0f px apart at %.0f px/s = %.0f ms\n",
                                     p->a.x, p->a.y, p->b.x, p->b.y, gap, speed * 1000, lag[n]);
        n++;
    }
    if(n < 15) { Serial.printf("  only %d usable readings: move the finger all the time, faster\n", n); return; }
    qsort(lag, n, sizeof *lag, cmp_f);
    float m = lag[n / 2];
    Serial.printf("  middle of %d: %.0f ms. %s\n", n, m,
                  m >= 19 ? "The chip holds old reports: collecting them all helps."
                : m <= 14 ? "The chip does NOT hold old reports: `touch poll` should feel the same."
                          : "Not clear: repeat with a steady, fast movement.");
}

static void prefs_awake(bool on)
{
    Preferences p;
    if(!p.begin("lzboot", false)) return;
    if(!on) p.remove("tp_was");
    else if(!p.isKey("tp_was")) p.putUChar("tp_was", (uint8_t)g_awake_was);   /* what `awake off` returns to */
    p.end();
}

static bool g_awake_said;                  /* by the user, not at start */
void lz_input_loop(void)
{
    if(!g_task && g_bus) { if(!g_addr) { static uint32_t t; if(millis() - t > 1000) { t = millis(); touch_find(); } } kb_tick(); }
    if(g_age_live && millis() - g_age_t0 > 5000) {
        g_age_live = false;
        Serial.println("[touch age] part 2, as the UI gets them now:");
        if(g_age_n) Serial.printf("  %u positions, on average %.1f ms old, at most %u\n",
                                  (unsigned)g_age_n, (double)g_age_sum / g_age_n, (unsigned)g_age_worst);
        else Serial.println("  no movement seen");
        Serial.printf("  interrupt pulses since start: %u\n", (unsigned)g_int_n);
    }
    if(!g_done) return;
    if(g_done == REQ_AGE) {
        age_print();
        free(g_pairs); g_pairs = NULL;
        g_age_sum = g_age_n = g_age_worst = 0;
        g_age_t0 = millis();
        g_age_live = true;
    } else if(g_done == REQ_KBD) {
        for(int k = 0; k < 3; k++) Serial.printf("  %02x %02x %02x %02x %02x\n", g_kbd[k][0], g_kbd[k][1], g_kbd[k][2], g_kbd[k][3], g_kbd[k][4]);
        Serial.printf("[%s] keyboard %s the raw mode\n", g_kbd_ok ? "ok" : "--", g_kbd_ok ? "seems to know" : "does not know");
    } else if(g_done == REQ_AWAKE) {
        if(!g_awake_err && g_awake_said) prefs_awake(g_awake_on);
        if(g_awake_err) lz_dbg_log(LZ_DBG_ERR, NULL, "touch awake: %s", g_awake_err);
        if(g_awake_said) {
            if(g_awake_err) Serial.printf("[err] %s\n", g_awake_err);
            else Serial.printf("[ok] touch chip stays awake %d s (was %d)\n", (int)g_awake_want, g_awake_was);
        }
        g_awake_said = false;
    }
    g_req = REQ_NONE;
    g_done = REQ_NONE;
}

int lz_input_cmd(const char *args, char *buf, int n)
{
    if(!strcmp(args, "poll") || !strcmp(args, "queue")) {
        if(args[0] == 'q' && !g_task) return snprintf(buf, n, "[err] the input task is not running\n");
        g_poll = args[0] == 'p';
        lz_input_touch_clear();
        return snprintf(buf, n, "[ok] touch: %s (until restart)\n", g_poll ? "read by the UI once per frame" : "every report collected");
    }
    if(!strcmp(args, "chip"))
        return snprintf(buf, n,
            "touch controller 0x%02x, %s\n"
            "interrupt mode (804D) %02x, filter (804F) %02x, awake (8055) %02x = %d s, period (8056) %02x = %d ms\n"
            "interrupt pulses %u, touches lost %u, letters lost %u, task stack free %u of %u\n",
            g_addr, g_poll ? "read by the UI once per frame" : "every report collected",
            g_reg_int, g_reg_filter, g_reg_awake, g_reg_awake & 15, g_reg_period, 5 + (g_reg_period & 15),
            (unsigned)g_int_n, (unsigned)g_q.lost, (unsigned)g_key_lost,
            g_task ? (unsigned)uxTaskGetStackHighWaterMark(g_task) : 0, TASK_STACK);

    bool age = !strcmp(args, "age"), kbd = !strcmp(args, "kbd"), on = !strcmp(args, "awake on"), off = !strcmp(args, "awake off");
    if(!age && !kbd && !on && !off) return 0;
    if(!g_task || g_req || g_age_live) return snprintf(buf, n, "[err] %s\n", g_task ? "a test is still running" : "the input task is not running");
    if(age) {
        if(g_poll) return snprintf(buf, n, "[err] first: touch queue\n");
        g_pairs = (age_pair_t *)ps_malloc(AGE_MAX * (sizeof *g_pairs + sizeof(float)));
        if(!g_pairs) return snprintf(buf, n, "[err] out of memory\n");
        g_req = REQ_AGE;
        return snprintf(buf, n, "[..] keep one finger moving in circles for 10 s\n");
    }
    if(kbd) { g_req = REQ_KBD; return snprintf(buf, n, "[..] asking the keyboard; hold no key\n"); }
    int want = 15;
    if(off) {
        Preferences p;
        bool have = p.begin("lzboot", true) && p.isKey("tp_was");
        want = have ? p.getUChar("tp_was", 0) : 0;
        p.end();
        if(!have) return snprintf(buf, n, "[ok] it was never changed\n");
    }
    g_awake_want = want;
    g_awake_on = on;
    g_awake_said = true;
    g_req = REQ_AWAKE;
    return snprintf(buf, n, "[..] setting the touch chip\n");
}
#endif /* LZ_TARGET_TDECK */
