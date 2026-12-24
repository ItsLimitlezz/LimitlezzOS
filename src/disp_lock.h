#pragma once
/* What the panel says about its refresh. Included by main_tdeck.cpp only, after disp_send.h.
 *
 * The T-Deck does not connect the pin with which a panel tells that it refreshes. But the
 * panel answers questions on its own data line. If a bit of an answer follows the refresh,
 * the sender task asks for it now and then, between two blocks of pixels, and frames begin
 * where the refresh is far away: `disp lock`. Off until it is asked for, and then only used
 * if the bit passes a strict check (services/disp_phase.h). Without it, all is as before.
 * `disp read` shows what the panel says. */

/* ---------------- a question ----------------
 * The answer comes back on MOSI. For that long clock and data leave the SPI peripheral and
 * are moved by hand, in the order of the datasheet (ST7789V3, 8.3.3). Our side lets go of the
 * data line while the clock of the command's last bit is still high. The panel drives it from
 * the falling edge on, until its select goes up. The bus is taken as for pixels, so the other
 * two selects stay high. */
typedef struct {
    uint8_t  cmd;
    uint8_t  bits;                       /* of the answer, 64 at most */
    uint8_t  skip;                       /* asked so many times just before */
    uint8_t  draw;                       /* after one pixel, a black one */
    uint16_t half_ns;                    /* half a clock, at least */
    uint16_t lead_us, wait_us;           /* selected so long before the command; from the command to the answer */
    int16_t  te, line;                   /* what 35h and 44h are set to meanwhile, -1: left alone */
} panel_q_t;

/* With the bus in hand and nothing on the wire. The first bit is the top one of the result;
 * *us: when the command was through. */
static __attribute__((noinline)) uint64_t panel_bits(const panel_q_t *q, int bits, uint32_t *us)
{
    const uint32_t sck = 1u << (BOARD_SPI_SCK - 32), sda = 1u << (BOARD_SPI_MOSI - 32), cs = 1u << BOARD_TFT_CS, dc = 1u << BOARD_TFT_DC;
    const uint32_t half = q->half_ns * getCpuFrequencyMhz() / 1000;
    auto rest = [half] { const uint32_t c = ESP.getCycleCount(); while(ESP.getCycleCount() - c < half) { } };
    static const uint8_t PIXEL[2] = { 0, 0 };
    uint64_t v = 0;
    if(q->draw) lcd.reg(0x2C, PIXEL, 2);
    lcd.waitDMA();
    PIN_INPUT_ENABLE(GPIO_PIN_MUX_REG[BOARD_SPI_MOSI]);
    gpio_pullup_en((gpio_num_t)BOARD_SPI_MOSI);      /* no answer reads as ones */
    const uint32_t sck_from = GPIO.func_out_sel_cfg[BOARD_SPI_SCK].val, sda_from = GPIO.func_out_sel_cfg[BOARD_SPI_MOSI].val;
    GPIO.out_w1ts = cs;                      /* nobody listens while the pins change hands */
    GPIO.out1_w1tc.val = sck | sda;
    GPIO.enable1_w1ts.val = sck | sda;
    GPIO.func_out_sel_cfg[BOARD_SPI_SCK].val = SIG_GPIO_OUT_IDX;
    GPIO.func_out_sel_cfg[BOARD_SPI_MOSI].val = SIG_GPIO_OUT_IDX;
    for(int n = q->skip; n >= 0; n--) {
        GPIO.out_w1tc = dc;
        GPIO.out_w1tc = cs;
        if(q->lead_us) delayMicroseconds(q->lead_us);
        for(int i = 7; i >= 0; i--) {
            if(q->cmd >> i & 1) GPIO.out1_w1ts.val = sda; else GPIO.out1_w1tc.val = sda;
            rest();
            GPIO.out1_w1ts.val = sck;        /* the panel takes the bit */
            rest();
            if(!i) GPIO.enable1_w1tc.val = sda;      /* the line is the panel's */
            GPIO.out1_w1tc.val = sck;
        }
        *us = micros();
        GPIO.out_w1ts = dc;
        if(q->wait_us) delayMicroseconds(q->wait_us);
        v = 0;
        for(int i = 63, end = 63 - (n ? q->bits : bits); i > end; i--) {      /* the next one comes as late as it did in the test */
            rest();
            if(GPIO.in1.val & sda) v |= 1ull << i;
            GPIO.out1_w1ts.val = sck;
            rest();
            GPIO.out1_w1tc.val = sck;        /* the panel sends the next one */
        }
        GPIO.out_w1ts = cs;                  /* and lets go */
        rest();
        GPIO.enable1_w1ts.val = sda;
    }
    GPIO.func_out_sel_cfg[BOARD_SPI_SCK].val = sck_from;
    GPIO.func_out_sel_cfg[BOARD_SPI_MOSI].val = sda_from;
    gpio_pullup_dis((gpio_num_t)BOARD_SPI_MOSI);
    GPIO.out_w1tc = cs;                      /* selected again, as LovyanGFX left it */
    return v;
}
static_assert(BOARD_SPI_SCK >= 32 && BOARD_SPI_MOSI >= 32 && BOARD_TFT_CS < 32 && BOARD_TFT_DC < 32, "panel_bits() has them in these registers");

/* ---------------- the lock ---------------- */

/* what `disp lock` has found, in flash */
static struct { uint8_t on, bit; int16_t place; panel_q_t q; } g_lock_cfg;
static volatile bool g_lock_asks;            /* the sender task is about to, with nothing to send */
static uint32_t g_lock_us;                   /* the longest question */
static uint32_t g_lock_ms[2];                /* in step since; last corrected */

static void lock_load(void)
{
    Preferences p;
    if(!p.begin("lzboot", false)) return;
    if(p.getBytesLength("lock") == sizeof g_lock_cfg) p.getBytes("lock", &g_lock_cfg, sizeof g_lock_cfg);
    p.end();
}
static void lock_save(void)
{
    Preferences p;
    if(!p.begin("lzboot", false)) return;
    p.putBytes("lock", &g_lock_cfg, sizeof g_lock_cfg);
    p.end();
}

/* ---- in the sender task ---- */

/* the bus is ours, nothing is on the wire, and it is time (snd_take()) */
static __attribute__((noinline)) void lock_ask(void)
{
    const uint32_t t0 = micros(), fixes = g_lock.fixes;
    const uint8_t was = g_lock.state;
    uint32_t us;
    const bool v = panel_bits(&g_lock_cfg.q, g_lock_cfg.bit + 1, &us) << g_lock_cfg.bit >> 63;
    lz_lock_answer(&g_lock, us, v);
    if(g_lock.state != was) g_lock_ms[0] = millis();
    if(g_lock.fixes != fixes) g_lock_ms[1] = millis();
    us = micros() - t0;
    if(us > g_lock_us) g_lock_us = us;
}
static TickType_t lock_rest(void)            /* how long to wait for the next job */
{
    if(!g_lock.state) return portMAX_DELAY;
    const int32_t left = (int32_t)(g_lock.next - micros());
    return left < 1000 ? 0 : pdMS_TO_TICKS(left / 1000);
}
static void lock_look(void)                  /* with the bus free: asks when it is time */
{
    const uint32_t freed = g_snd_freed;
    g_lock_asks = true;
    snd_until(g_lock.next);
    g_snd_freed = 0;                         /* no block, so not in the statistics of the gaps */
    if(g_lock.state) { snd_take(); snd_give(); }
    g_snd_freed = freed;
    g_lock_asks = false;
}
static void lock_idle(void)                  /* no job came */
{
    if(!g_lock.state) return;
    if(lz_is_dimmed()) lz_lock_search(&g_lock, micros() + 200000);       /* nobody looks */
    else if((int32_t)(g_lock.next - micros()) < 1000) lock_look();
}
static void lock_until(uint32_t slot)        /* the next block is only due then */
{
    for(int32_t need; g_lock.state; ) {
        need = (int32_t)g_lock_us + 40;
        if((int32_t)(slot - micros()) < need || (int32_t)(slot - g_lock.next) < need) return;
        lock_look();
    }
}

/* ---- in the UI task ---- */

static void panel_set(const panel_q_t *q, bool on)      /* what a question needs beside itself */
{
    if(q->te < 0 && q->line < 0) return;
    const uint8_t te = (uint8_t)q->te, line[2] = { (uint8_t)(on ? q->line >> 8 : 0), (uint8_t)(on ? q->line : 0) };
    lcd.startWrite();
    if(q->line >= 0) lcd.reg(0x44, line, 2);         /* turns the output on, too */
    if(!on) lcd.reg(0x34, NULL, 0);
    else if(q->te >= 0) lcd.reg(0x35, &te, 1);
    lcd.endWrite();
}
static void lock_stop(void)
{
    if(!g_lock.state) return;
    g_lock.state = LZ_LOCK_OFF;
    while(g_lock_asks) delay(1);
    panel_set(&g_lock_cfg.q, false);
}
/* begins to look for the refresh. Frames go out as without it until it is found. */
static void lock_go(void)
{
    if(!g_lock_cfg.on || g_send != DS_PACED || g_lock.state) return;
    panel_set(&g_lock_cfg.q, true);
    memset(&g_lock, 0, sizeof g_lock);
    g_lock.place = g_lock_cfg.place;
    lz_lock_search(&g_lock, micros());
    const snd_job_t wake = {};
    xQueueSend(g_snd_q, &wake, portMAX_DELAY);
}

static int lock_text(char *buf, int n)
{
    const lz_lock_t &l = g_lock;
    const uint32_t now = millis();
    char is[100];
    if(!l.state) return snprintf(buf, n, "lock: %s\n", g_lock_cfg.on ? "only while sending is paced" : "off");
    if(l.state == LZ_LOCK_ON) snprintf(is, sizeof is, "in step for %u s, frames %s; refresh %.3f ms", (unsigned)(now - g_lock_ms[0]) / 1000,
                                       l.place < 0 ? "NOT placed (disp lock place)" : "placed", l.period_ns / 1e6);
    else snprintf(is, sizeof is, "looking for the refresh, %u times in vain so far", l.tries);
    return snprintf(buf, n, "lock: %s\n  lost %u times; %u corrections, the last by %d us %u s ago; %u questions, %u us at most\n", is,
                    (unsigned)l.lost, (unsigned)l.fixes, (int)l.by, (unsigned)(now - g_lock_ms[1]) / 1000, (unsigned)l.asked, (unsigned)g_lock_us);
}

/* ---------------- what does the panel say? ---------------- */

/* The T-Deck's panel answers 45h ("get scan line") with one dummy bit, the line number in 16
 * bits, then FF 00. But the first number after a while is an old one: it seems to be the line of
 * the last question. Of other ST7789 it is said that they say 0 once after pixels. So it is asked
 * twice, and the second answer counts. While the panel is asleep the number stands still. The
 * other questions show what else there might be to build on.
 * The lock takes the first that counts lines, or else the first with a bit that will do. */
static const panel_q_t PANEL_TRY[] = {
    /* cmd bits skip draw half_ns lead wait  te line */
    { 0x45, 24, 1, 0,  100,   0,   0, -1,  -1 },
    { 0x45, 24, 1, 0, 1000,   0,   0, -1,  -1 },     /* 70 us apart */
    { 0x45, 64, 0, 0,  100,   0,   0, -1,  -1 },
    { 0x45, 24, 1, 1,  100,   0,   0, -1,  -1 },
    { 0x45, 24, 1, 1, 1000,   0,   0, -1,  -1 },
    { 0x45, 64, 0, 1,  100,   0,   0, -1,  -1 },
    { 0x45, 64, 0, 0,  100,   0,  20, -1,  -1 },
    { 0x45, 64, 0, 0,  100,   0, 500, -1,  -1 },     /* does it count from the question on? */
    { 0x45, 64, 0, 0,  100, 500,   0, -1,  -1 },
    { 0x45, 64, 0, 0,  100,   0,   0,  0,  -1 },
    { 0x45, 64, 0, 0,  100,   0,   0,  1,  -1 },
    { 0x45, 64, 0, 0,  100,   0,   0, -1, 291 },     /* 0123h: does it send back our own number? */
    { 0x09, 48, 0, 0,  100,   0,   0, -1,  -1 },
    { 0x09, 48, 0, 0,  100,   0,   0,  0,  -1 },
    { 0x0A, 40, 0, 0,  100,   0,   0, -1,  -1 },
    { 0x0B, 40, 0, 0,  100,   0,   0, -1,  -1 },
    { 0x0C, 40, 0, 0,  100,   0,   0, -1,  -1 },
    { 0x0D, 40, 0, 0,  100,   0,   0, -1,  -1 },
    { 0x0E, 40, 0, 0,  100,   0,   0, -1,  -1 },
    { 0x0E, 40, 0, 0,  100,   0,   0,  0,  -1 },
    { 0x0F, 40, 0, 0,  100,   0,   0, -1,  -1 },
};

enum { SAY_N = 500 };
typedef struct {
    int      n;
    uint32_t t[SAY_N];
    uint64_t v[SAY_N];
    int      bit;                            /* this one follows the refresh; -1: none does */
    bool     counts;                         /* it is part of a line number */
    lz_beat_found_t beat;
} panel_says_t;

static uint64_t panel_ask(const panel_q_t *q, uint32_t *us)       /* with the sender idle and the lock stopped */
{
    snd_take();
    const uint64_t v = panel_bits(q, q->bits, us);
    snd_give();
    return v;
}

/* Asks the same for 13 refreshes, about twice per ms, and looks for a bit that follows them */
static void panel_listen(const panel_q_t *q, panel_says_t *s)
{
    uint32_t next = micros();
    panel_set(q, true);
    if(q->te >= 0 || q->line >= 0) delay(40);        /* from the next refresh on */
    for(s->n = 0; s->n < SAY_N && (s->n < 2 || s->t[s->n - 1] - s->t[0] < LZ_BEAT_US); s->n++) {
        const int32_t left = (int32_t)(next - micros());
        if(left > 0) delayMicroseconds(left);
        s->v[s->n] = panel_ask(q, &s->t[s->n]);
        next = s->t[s->n] + 400 + (s->t[s->n] & 127);
    }
    panel_set(q, false);
    s->bit = -1;
    s->counts = false;
    for(int bit = 0; bit < q->bits && !s->counts; bit++) {
        lz_beat_t b = {};
        lz_beat_found_t f;
        for(int i = 0; i < s->n; i++) lz_beat_add(&b, s->t[i], s->v[i] << bit >> 63);
        if(!lz_beat_ok(&b, &f)) continue;
        s->counts = lz_beat_counts(s->v, s->t, s->n, bit, &f);
        if(s->bit < 0 || s->counts) { s->bit = bit; s->beat = f; }
    }
    delay(10);                               /* the idle task's turn */
}

static void panel_print(const panel_q_t *q, const panel_says_t *s)
{
    Serial.printf("%02xh, half a clock %u ns", q->cmd, q->half_ns);
    if(q->lead_us) Serial.printf(", selected %u us before", q->lead_us);
    if(q->wait_us) Serial.printf(", %u us before the answer", q->wait_us);
    if(q->skip) Serial.printf(", answer %u in a row", q->skip + 1);
    if(q->draw) Serial.printf(", after a pixel");
    if(q->te >= 0) Serial.printf(", 35h = %d", q->te);
    if(q->line >= 0) Serial.printf(", 44h = %04xh", q->line);
    uint64_t moves = 0;
    int runs = 0;
    for(int i = 0; i < s->n; i++) moves |= s->v[i] ^ s->v[0];
    Serial.printf(": %d answers in %.1f ms\n ", s->n, (s->t[s->n - 1] - s->t[0]) / 1000.0);
    for(int i = 0; i < s->n; i++) {
        if(i && s->v[i] == s->v[i - 1]) continue;
        if(++runs <= 12) Serial.printf(" %08x%08x at %.1f", (unsigned)(s->v[i] >> 32), (unsigned)s->v[i], (s->t[i] - s->t[0]) / 1000.0);
    }
    if(runs > 12) Serial.printf(" ... %d more", runs - 12);
    Serial.println("");
    for(int bit = 0, told = 0; bit < q->bits; bit++) {
        if(!(moves << bit >> 63)) continue;
        if(++told > 12) { Serial.println("  and more bits"); break; }
        int high = 0, rises = 0;
        uint32_t first = 0, last = 0, lo = UINT32_MAX, hi = 0;
        for(int i = 0; i < s->n; i++) {
            const bool v = s->v[i] << bit >> 63;
            high += v;
            if(!i || !v || s->v[i - 1] << bit >> 63) continue;
            if(rises++) { lo = LV_MIN(lo, s->t[i] - last); hi = LV_MAX(hi, s->t[i] - last); }
            else first = s->t[i];
            last = s->t[i];
        }
        Serial.printf("  bit %d: high %d %% of the time, goes up %d times", bit, high * 100 / s->n, rises);
        if(rises > 1) Serial.printf(", every %.2f ms (%.1f to %.1f)", (last - first) / 1000.0 / (rises - 1), lo / 1000.0, hi / 1000.0);
        Serial.println("");
    }
    if(s->bit >= 0) Serial.printf("  >> bit %d FOLLOWS THE REFRESH: %.3f ms, %u ns a line%s\n", s->bit, s->beat.period_ns / 1e6,
                                  (unsigned)(s->beat.period_ns / LZ_PHASE_LINES), s->counts ? ", and counts its lines" : "");
}

static panel_says_t *panel_paper(void) { return (panel_says_t *)heap_caps_malloc_prefer(sizeof(panel_says_t), 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_8BIT); }

/* `disp read`, and one question of one's own: `disp read 45 half=100 wait=0 lead=0 skip=0 draw=0 te=-1 line=-1 bits=64` */
static int read_test(const char *args, char *buf, int n)
{
    static const char ASKS[] = "\x04\x09\x0A\x0B\x0C\x0D\x0E\x0F\x45\x52\x54\xDA\xDB\xDC";      /* all these only read */
    static const char *const NAME[] = { "bits", "skip", "draw", "half", "lead", "wait", "te", "line" };
    int cmd = 0, val[] = { 64, 0, 0, 100, 0, 0, -1, -1 };
    const bool one = sscanf(args, "%x", (unsigned *)&cmd) == 1;
    for(const char *p = args; (p = strchr(p, ' ')); ) {
        p++;
        for(int i = 0; i < 8; i++) if(!strncmp(p, NAME[i], strlen(NAME[i])) && p[strlen(NAME[i])] == '=') val[i] = atoi(p + strlen(NAME[i]) + 1);
    }
    if(one && (cmd > 255 || !cmd || !strchr(ASKS, cmd))) return snprintf(buf, n, "[--] reads 04 09..0f 45 52 54 da db dc\n");
    const panel_q_t own = { (uint8_t)cmd, (uint8_t)LV_CLAMP(8, val[0], 64), (uint8_t)LV_CLAMP(0, val[1], 9), (uint8_t)!!val[2], (uint16_t)LV_CLAMP(80, val[3], 9000),
                            (uint16_t)LV_CLAMP(0, val[4], 900), (uint16_t)LV_CLAMP(0, val[5], 900), (int16_t)LV_CLAMP(-1, val[6], 1), (int16_t)LV_CLAMP(-1, val[7], 511) };
    const panel_q_t *q = one ? &own : PANEL_TRY, *const end = q + (one ? 1 : sizeof PANEL_TRY / sizeof *PANEL_TRY);
    panel_says_t *s = panel_paper();
    if(!s) return snprintf(buf, n, "[--] no memory\n");
    const int was = g_send;
    send_mode(DS_PACED);                     /* the bus is only taken for each block, and the sender has none */
    lock_stop();
    static const panel_q_t ID = { 0x04, 40, 0, 0, 1000, 0, 0, -1, -1 }, POWER = { 0x0A, 40, 0, 0, 1000, 0, 0, -1, -1 };
    uint32_t us;
    const unsigned id = (unsigned)(panel_ask(&ID, &us) >> 32), power = (unsigned)(panel_ask(&POWER, &us) >> 32);
    Serial.printf("panel id: %08x; power mode: %08x (9c or 4e first = awake and on). Bit 0 is the first after the command\n", id, power);
    if((power >> 24 & 0x94) != 0x94 && (power >> 23 & 0x94) != 0x94) Serial.println("[!!] It says that it is asleep or off. Then it does not refresh, and the rest tells nothing");
    panel_q_t best = {};
    int bit = -1;
    bool counts = false, still = true;
    for(; q < end; q++) {
        panel_listen(q, s);
        panel_print(q, s);
        if(s->bit >= 0 && (bit < 0 || (s->counts && !counts))) { best = *q; bit = s->bit; counts = s->counts; }
    }
    lcd.set_timing();                        /* what it was told before, once more; the layout comes with the next frame */
    if(bit >= 0) { panel_listen(&best, s); still = s->bit == bit; }
    heap_caps_free(s);
    /* some panels are said to stop refreshing after 45h. It would show here */
    Serial.println("LOOK AT THE SCREEN: it must flicker orange and blue for 3 s now, then show its page again.\n"
                   "If the picture stands still or fades, the panel has stopped refreshing: restart the device, and tell.");
    tear_test(DS_PACED, 3, buf, n);
    send_mode(was);
    if(bit < 0) return snprintf(buf, n, "[--] nothing it says follows its refresh\n");
    return snprintf(buf, n, "[ok] %02xh, bit %d follows the refresh%s. %s\n", best.cmd, bit, counts ? " and counts its lines" : "",
                    still ? "It still did after the test, so the panel refreshes. `disp lock on` uses it" : "[!!] But no longer at the end: does the panel still refresh?");
}

/* ---------------- `disp lock` ---------------- */

/* Looks for a bit that follows the refresh, and builds on it. A line number is best: it says
 * where the refresh is when the bit goes up. While a list moves every question comes after
 * pixels, so each is tried after one. */
static int lock_on(char *buf, int n)
{
    panel_says_t *s = panel_paper();
    if(!s) return snprintf(buf, n, "[--] no memory\n");
    const auto old = g_lock_cfg;
    const int was = g_send;
    send_mode(DS_PACED);
    lock_stop();
    memset(&g_lock_cfg, 0, sizeof g_lock_cfg);
    for(int i = old.q.cmd ? -1 : 0; i < (int)(sizeof PANEL_TRY / sizeof *PANEL_TRY); i++) {
        panel_q_t q = i < 0 ? old.q : PANEL_TRY[i];
        if(q.draw) continue;                 /* the same as another one here */
        q.draw = 1;
        panel_listen(&q, s);
        q.draw = 0;                          /* it would show */
        if(s->bit < 0 || (g_lock_cfg.on && !s->counts)) continue;
        g_lock_cfg = { 1, (uint8_t)s->bit, (int16_t)(s->counts ? LZ_PHASE_LINES + LZ_PHASE_TOP - 256 : -1), q };
        if(i < 0 && s->bit == old.bit) { g_lock_cfg.place = old.place; break; }      /* as last time */
        if(s->counts) break;
    }
    heap_caps_free(s);
    lv_obj_invalidate(lv_scr_act());         /* those pixels */
    lock_save();
    send_mode(was);
    if(!g_lock_cfg.on) return snprintf(buf, n, "[--] nothing the panel says follows its refresh. Frames go out as before\n");
    for(int i = 0; i < 100 && g_lock.state == LZ_LOCK_SEARCH; i++) delay(10);
    return lock_text(buf, n);
}
static void lock_off(void)
{
    lock_stop();
    g_lock_cfg.on = 0;
    lock_save();
}

/* Where is the refresh when a lone bit goes up? By eye, once. In every refresh a strip turns
 * white and 2.5 ms later black. The part that the refresh passes in between shows as a white
 * block. It stands still, for the bit does too, and is in the middle if `place` is right.
 * Rolling the ball sideways moves it, a click keeps it. Blocks this task meanwhile. */
static int place_test(int secs, char *buf, int n)
{
    enum { TOP = 96, ROWS = 16, WHITE_US = 2500, WRITE_US = 900 };       /* the last: until half of the strip is written */
    if(g_lock.state != LZ_LOCK_ON) return snprintf(buf, n, "[--] not in step with the refresh: `disp lock on`\n");
    const int16_t was = g_lock.place;
    const int high = g_lock.high;            /* bit 8 of a line number? The same turned round? Only in the porch? */
    int at = was >= 0 ? was : high > 20 && high < 30 ? LZ_PHASE_LINES - 256 + LZ_PHASE_TOP : high > 70 && high < 80 ? LZ_PHASE_TOP : high < 10 ? 2 * LZ_PHASE_TOP : 0;
    snd_idle();
    uint16_t *px = (uint16_t *)band_mem[0];
    lz_pix_fill(px, LZ_W, LZ_W, LZ_BAND_ROWS, 0);
    for(int x : { 123, 195 }) for(int y : { 0, 34 }) lz_pix_fill(px + y * LZ_W + x, LZ_W, 2, 14, 0xFFFF);      /* the block fits in between */
    to_panel(band_mem[0], LZ_W * LZ_BAND_ROWS);
    snd_rows(0, 0, TOP, LZ_W, LZ_BAND_ROWS);
    snd_idle();
    test_colour(0, 0xFFFF);
    test_colour(1, 0x0000);
    ball_sideways();
    ball_clicked();
    bool keep = false;
    uint32_t last = 0, rolled = millis();
    for(const uint32_t t0 = millis(); !keep && millis() - t0 < (uint32_t)secs * 1000 && !Serial.available() && g_lock.state == LZ_LOCK_ON;) {
        g_lock.place = (int16_t)at;
        lz_lock_start(&g_lock, LZ_W / 2 - (LZ_LOCK_BEHIND_US + WHITE_US / 2 + WRITE_US) / 49, micros(), &last);
        test_strip(0, TOP + ROWS, ROWS, last);
        test_strip(1, TOP + ROWS, ROWS, last + WHITE_US);
        if(const int d = ball_sideways()) {
            at = (at + d * (millis() - rolled < 60 ? 20 : 4) + 20 * LZ_PHASE_LINES) % LZ_PHASE_LINES;
            rolled = millis();
        }
        keep = ball_clicked();
    }
    snd_idle();
    g_lock.place = keep ? (int16_t)at : was;
    lv_obj_invalidate(lv_scr_act());
    if(!keep) return snprintf(buf, n, "%s\n", g_lock.state == LZ_LOCK_ON ? "no click: as before" : "[!!] lost the refresh meanwhile");
    g_lock_cfg.place = (int16_t)at;
    lock_save();
    return snprintf(buf, n, "[ok] the refresh begins %d lines after the bit goes up, kept over a restart. Frames keep away from it now\n", at);
}
