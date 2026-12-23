/* The T-Deck's SPI bus in virtual time. See sim.h. */
#include "sim.h"
#include "esp32-hal-spi.h"
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <unistd.h>
#include <algorithm>

extern "C" char CRC7(const char *data, int length);             /* the SD library's */
extern "C" unsigned short CRC16(const char *data, int length);

int g_sim_errors, g_verbose;
std::vector<std::string> *g_trace;
SerialT Serial;
void sim_error(const char *fmt, ...)
{
    va_list a; va_start(a, fmt);
    if(g_sim_errors++ < 10) { printf("ERROR at %.6f s: ", now_ns() / 1e9); vprintf(fmt, a); puts(""); }
    va_end(a);
}

/* ================= time, tasks, two cores ================= */

static const uint64_t NEVER = UINT64_MAX, SWITCH_NS = 2500;
struct Task {
    const char *name; int prio, base, core;
    bool ready = true, gone = false, alone = false;
    uint64_t left = 0, wake = NEVER, since = 0;      /* work to do; end of its wait; in this state since */
    const void *on = nullptr;
    uint32_t note = 0; int held = 0;
    std::condition_variable cv;
};
static std::mutex K;                                 /* held by the one thread that runs */
static thread_local Task *me;
static thread_local std::unique_lock<std::mutex> *mine;
static Task *g_runner, *g_cur[2];
static std::vector<Task *> g_tasks;
static std::multimap<uint64_t, std::function<void()>> g_ev;
static uint64_t g_now;
static bool g_in_event, g_yield;

uint32_t g_flash_ns, g_wake_ns;
uint64_t now_ns(void) { return g_now; }
void at(uint64_t ns, std::function<void()> f) { g_ev.emplace(ns, std::move(f)); }

static Task *next_task(void)
{
    for(;;) {
        for(int c = 0; c < 2; c++) {
            if(g_cur[c] && g_cur[c]->alone && g_cur[c]->ready) continue;
            Task *b = nullptr;
            for(Task *t : g_tasks) {
                if(t->core != c || !t->ready || t->gone) continue;
                bool first = b && t->prio == b->prio && (b == g_cur[c] && !g_yield ? false : t == g_cur[c] && !g_yield ? true : t->since < b->since);
                if(!b || t->prio > b->prio || first) b = t;
            }
            if(b != g_cur[c]) { g_cur[c] = b; if(b) b->left += SWITCH_NS + (b->prio > 1 ? g_wake_ns : 0); }
        }
        g_yield = false;
        for(int k = 0, c = rand() & 1; k < 2; k++, c ^= 1) if(g_cur[c] && !g_cur[c]->left) return g_cur[c];
        uint64_t t = NEVER;
        for(Task *c : g_cur) if(c) t = std::min(t, g_now + c->left);
        if(!g_ev.empty()) t = std::min(t, g_ev.begin()->first);
        for(Task *w : g_tasks) if(!w->ready && !w->gone) t = std::min(t, w->wake);
        if(t == NEVER) { sim_error("everybody waits for ever"); for(Task *w : g_tasks) if(!w->gone) printf("  %s waits\n", w->name); fflush(stdout); _exit(3); }
        if(t < g_now) t = g_now;
        for(Task *c : g_cur) if(c) c->left -= t - g_now;
        g_now = t;
        g_in_event = true;
        while(!g_ev.empty() && g_ev.begin()->first <= g_now) { auto f = std::move(g_ev.begin()->second); g_ev.erase(g_ev.begin()); f(); }
        g_in_event = false;
        for(Task *w : g_tasks) if(!w->ready && !w->gone && w->wake <= g_now) { w->ready = true; w->on = nullptr; w->since = g_now; }
    }
}
static void resched(void)
{
    if(g_in_event || !me) return;
    Task *t = next_task();
    if(t == me) return;
    g_runner = t;
    t->cv.notify_one();
    if(!me->gone) { Task *m = me; m->cv.wait(*mine, [m] { return g_runner == m; }); }
}
void spend(uint64_t ns) { if(g_in_event || !me) return; me->left += ns; resched(); }
/* sleeps until somebody pokes `on` or the time is over; false = time over */
static bool block(const void *on, uint64_t until)
{
    me->ready = false; me->on = on; me->wake = until; me->since = g_now;
    const uint64_t t = g_now;
    resched();
    bool poked = me->wake == 0;
    me->wake = NEVER;
    (void)t;
    return poked;
}
static void poke(const void *on)
{
    Task *b = nullptr;
    for(Task *t : g_tasks) if(!t->ready && !t->gone && t->on == on && (!b || t->prio > b->prio || (t->prio == b->prio && t->since < b->since))) b = t;
    if(b) { b->ready = true; b->on = nullptr; b->wake = 0; b->since = g_now; }
}
static uint64_t tick_end(TickType_t n) { return n == portMAX_DELAY ? NEVER : (g_now / 1000000 + n) * 1000000; }

static void start(Task *t, std::function<void()> f)
{
    g_tasks.push_back(t);
    std::thread([t, f] {
        std::unique_lock<std::mutex> l(K);
        me = t; mine = &l;
        t->cv.wait(l, [t] { return g_runner == t; });
        f();
        t->gone = true;
        resched();
    }).detach();
}
int xTaskCreatePinnedToCore(void (*f)(void *), const char *name, int, void *arg, int prio, TaskHandle_t *h, int core)
{
    Task *t = new Task; t->name = name; t->prio = t->base = prio; t->core = core; t->since = g_now;
    if(h) *h = t;
    start(t, [f, arg] { f(arg); });
    spend(20000);
    return pdPASS;
}
bool sim_main(std::function<void()> body)
{
    static std::mutex m; static std::condition_variable c; static bool done;
    done = false;
    Task *t = new Task; t->name = "loopTask"; t->prio = t->base = 1; t->core = 1;
    start(t, [body] { body(); { std::lock_guard<std::mutex> l(m); done = true; } c.notify_all(); for(;;) pause(); });
    { std::lock_guard<std::mutex> l(K); g_runner = t; g_cur[1] = t; t->cv.notify_one(); }
    std::unique_lock<std::mutex> l(m);
    c.wait(l, [] { return done; });
    return true;
}
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return me; }
UBaseType_t uxTaskPriorityGet(TaskHandle_t t) { return (t ? t : me)->prio; }
void vTaskPrioritySet(TaskHandle_t t, UBaseType_t p)
{
    if(!t) t = me;
    if(t->prio == t->base || (int)p > t->prio) t->prio = p;      /* keeps what it inherited */
    t->base = p;
    resched();
}
void noInterrupts(void) { me->alone = true; }
void interrupts(void) { me->alone = false; resched(); }
SpiDev GPSPI2;
bool g_no_cut;
int uxTaskGetStackHighWaterMark(TaskHandle_t) { return 1234; }
void vTaskDelay(TickType_t n) { if(n) block(nullptr, tick_end(n)); }
void delay(uint32_t ms) { vTaskDelay(ms); }
void yield(void) { g_yield = true; me->since = g_now; resched(); }
/* 32-bit microseconds go round after a second here, not after 71 minutes */
uint32_t micros(void) { spend(400); return (uint32_t)(g_now / 1000 + 0xFFF00000u); }
uint32_t millis(void) { spend(400); return (uint32_t)(g_now / 1000000) + 1; }
void delayMicroseconds(uint32_t us) { spend(us * 1000ull); }
uint32_t EspT::getCycleCount(void) { spend(50); return (uint32_t)(g_now * 240 / 1000); }
EspT ESP;

struct Obj { bool mutex; int n, max; Task *own; std::deque<std::vector<uint8_t>> q; size_t size; char full; };
SemaphoreHandle_t xSemaphoreCreateMutex(void)  { return new Obj{ true, 1, 1, nullptr, {}, 0, 0 }; }
SemaphoreHandle_t xSemaphoreCreateBinary(void) { return new Obj{ false, 0, 1, nullptr, {}, 0, 0 }; }
void vSemaphoreDelete(SemaphoreHandle_t) { }
int xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks)
{
    spend(900);
    const uint64_t end = tick_end(ticks);
    while(!s->n) {
        if(s->mutex && s->own == me) { sim_error("%s waits for a lock it holds itself", me->name); fflush(stdout); _exit(3); }
        if(!ticks || g_now >= end) return pdFALSE;
        if(s->mutex && s->own->prio < me->prio) s->own->prio = me->prio;       /* priority inheritance */
        if(!block(s, end) && !s->n) return pdFALSE;
    }
    s->n--;
    if(s->mutex) { s->own = me; me->held++; }
    return pdTRUE;
}
int xSemaphoreGive(SemaphoreHandle_t s)
{
    spend(600);
    if(s->mutex) {
        if(s->own != me) sim_error("%s gives back a lock it does not hold", me->name);
        s->own = nullptr;
        if(--me->held == 0) me->prio = me->base;
        s->n = 1;
    } else if(s->n < s->max) s->n++;
    poke(s);
    resched();
    return pdTRUE;
}
QueueHandle_t xQueueCreateStatic(int n, size_t size, uint8_t *, StaticQueue_t *) { return new Obj{ false, 0, n, nullptr, {}, size, 0 }; }
int xQueueSend(QueueHandle_t q, const void *p, TickType_t ticks)
{
    spend(1500);
    const uint64_t end = tick_end(ticks);
    while((int)q->q.size() >= q->max) { if(!ticks || (!block(&q->full, end) && g_now >= end)) return pdFALSE; }
    q->q.emplace_back((const uint8_t *)p, (const uint8_t *)p + q->size);
    poke(q);
    resched();
    return pdTRUE;
}
int xQueueReceive(QueueHandle_t q, void *p, TickType_t ticks)
{
    spend(1500);
    const uint64_t end = tick_end(ticks);
    while(q->q.empty()) { if(!ticks || (!block(q, end) && g_now >= end)) return pdFALSE; }
    memcpy(p, q->q.front().data(), q->size);
    q->q.pop_front();
    poke(&q->full);
    resched();
    return pdTRUE;
}
void xTaskNotifyGive(TaskHandle_t t) { spend(600); t->note++; poke(&t->note); resched(); }
uint32_t ulTaskNotifyTake(int clear, TickType_t ticks)
{
    spend(900);
    const uint64_t end = tick_end(ticks);
    while(!me->note) { if(!ticks || (!block(&me->note, end) && g_now >= end)) return 0; }
    uint32_t n = me->note;
    me->note = clear ? 0 : n - 1;
    return n;
}

struct Timer { esp_timer_create_args_t a; uint32_t run = 0; bool on = false; };
esp_err_t esp_timer_create(const esp_timer_create_args_t *a, esp_timer_handle_t *h) { *h = new Timer; (*h)->a = *a; return ESP_OK; }
esp_err_t esp_timer_stop(esp_timer_handle_t t) { spend(1000); if(!t->on) return ESP_ERR_INVALID_STATE; t->on = false; t->run++; return ESP_OK; }
esp_err_t esp_timer_start_once(esp_timer_handle_t t, uint64_t us)
{
    spend(1500);
    if(t->on) return ESP_ERR_INVALID_STATE;
    t->on = true;
    const uint32_t run = ++t->run;
    at(g_now + us * 1000 + 8000 + rand() % 12000, [t, run] { if(t->on && t->run == run) { t->on = false; t->a.callback(t->a.arg); } });
    return ESP_OK;
}

/* ================= pins and wires ================= */

struct spi_struct_t { SemaphoreHandle_t lock; uint32_t hz; bool sck, mosi, miso; };
static spi_t g_bus;
bool bus_mine(void) { return g_bus.lock && g_bus.lock->own == me; }
bool bus_free(void) { return !g_bus.lock || !g_bus.lock->own || !g_bus.lock->own->core; }      /* core 0 comes and goes: the installer */
static Task *holder(void) { return g_bus.lock ? g_bus.lock->own : nullptr; }

Fault g_fault[F_N] = {
    { "bytes sent with two chips selected" }, { "bytes sent while a chip was selected by somebody without the bus" },
    { "bytes sent without holding the bus" }, { "transfer started during another one" },
    { "display deselected in the middle of its data" }, { "bytes sent with clock or data pin detached" },
    { "display and processor both drive the data line" },
    { "chip selected without holding the bus" }, { "bus given back with a chip still selected" },
};
static void fault(int f, uint64_t bytes, bool again, const char *fmt, ...)
{
    if(again) { g_fault[f].bytes += bytes; return; }
    if(!g_fault[f].n++) {
        char b[200]; va_list a; va_start(a, fmt); vsnprintf(b, sizeof b, fmt, a); va_end(a);
        g_fault[f].first = g_now; g_fault[f].how = b;
    }
    g_fault[f].bytes += bytes;
}
uint32_t faults(void) { uint32_t n = 0; for(int i = 0; i < F_BYTES_N; i++) n += g_fault[i].n; return n; }
void faults_clear(void) { for(Fault &f : g_fault) { f.n = 0; f.bytes = f.first = 0; f.how.clear(); } }
void faults_print(const char *in)
{
    for(int i = 0; i < F_N; i++) if(g_fault[i].n) {
        printf("%s%s: %u times", in, g_fault[i].what, g_fault[i].n);
        if(g_fault[i].bytes) printf(", %llu bytes", (unsigned long long)g_fault[i].bytes);
        printf("\n%s   first at %.6f s: %s\n", in, g_fault[i].first / 1e9, g_fault[i].how.c_str());
    }
}

struct Chip {
    const char *name; int pin;
    bool low = false; Task *by = nullptr;            /* selected, and who did it */
    uint64_t from = 0, got = 0;                      /* within the present transfer: selected at this bit; bytes it has had */
    uint8_t hand = 0; int hands = 0;                 /* bits that came by hand */
    Chip(const char *n, int p) : name(n), pin(p) {}
    virtual void select(bool) {}
    virtual uint8_t take(uint8_t v, bool dc, bool meant) = 0;       /* a byte in, a byte out */
};
struct Pin { bool latch = true; uint32_t sel = SIG_GPIO_OUT_IDX; Task *by = nullptr; bool out = true, in = true, up = false; };
static Pin g_pin[54];
enum { PIN_DC = 11, PIN_SCK = 40, PIN_MOSI = 41, SIG_SCK = 101, SIG_MOSI = 103 };
static bool wired(void) { return g_bus.sck && g_bus.mosi && g_pin[PIN_SCK].sel == SIG_SCK && g_pin[PIN_MOSI].sel == SIG_MOSI; }
/* the display's clock */
static double g_lp = 49000, g_wobble, g_wobble_ns = 60e9;
void panel_clock(double line_ns, double wobble, double secs) { g_lp = line_ns; g_wobble = wobble; g_wobble_ns = secs * 1e9; }
double panel_lines(double ns) { const double w = 2 * M_PI / g_wobble_ns; return (ns + g_wobble / w * (1 - cos(w * ns))) / g_lp; }
double panel_when(double lines)
{
    double t = lines * g_lp;
    for(int i = 0; i < 6; i++) t += (lines - panel_lines(t)) * g_lp;
    return t;
}
/* its answer on the data line */
std::function<bool(const Asked &, uint64_t &)> g_panel_says;
uint32_t g_panel_asked;
uint64_t g_panel_ns;
static struct { bool drives, bit, asked, fresh, other; uint64_t bits, until, from, fell; Asked q; } A;
static uint32_t g_in_sel[256];
static bool level(int p)
{
    if(p == PIN_MOSI && A.drives) return A.bit;
    if(!g_pin[p].out) return g_pin[p].up || rand() & 1;      /* nobody drives it */
    if(g_pin[p].sel == SIG_GPIO_OUT_IDX) return g_pin[p].latch;
    uint32_t s = g_pin[p].sel & 0x1ff;
    if(s == SIG_GPIO_OUT_IDX) return g_pin[p].latch;
    if(s >= 208 && s <= 212 && g_in_sel[s] == GPIO_MATRIX_CONST_ONE_INPUT) return true;
    return false;                                    /* whatever else: assume the worst */
}

/* what is on the wires now */
static struct { bool on, dc, dma, mute; Task *by; const uint8_t *out; uint8_t *in, keep[8]; uint32_t n, hz; uint64_t t0, done; uint32_t told; } W;
extern Chip *const CHIPS[3];

static uint64_t g_bit_ns;                            /* when the byte came that a chip is handed */
static uint64_t bits_now(void) { return std::min<uint64_t>(W.n * 8ull, (g_now - W.t0) * W.hz / 1000000000ull); }
/* hand out the bits up to `to`; the selects have not changed since the last call */
static void account(uint64_t to)
{
    if(!W.on || to <= W.done) return;
    const uint64_t bytes = (to - W.done + 7) / 8;
    int lows = 0;
    for(Chip *c : CHIPS) lows += c->low;
    auto say = [&](int f, const char *fmt, const char *a, const char *b, const char *c) { fault(f, bytes, W.told >> f & 1, fmt, a, b, c); W.told |= 1u << f; };
    if(!W.mute && W.by != holder()) say(F_NOLOCK, "%s%s%s", W.by->name, " sends", "");
    if(W.mute) say(F_DEAD, "%s%s%s", W.by->name, " sends", "");
    if(lows > 1 && !W.mute) {
        std::string l;
        for(Chip *c : CHIPS) if(c->low) l += std::string(l.empty() ? "" : " and ") + c->name + " (by " + c->by->name + ")";
        say(F_TWO, "%s sends%s, selected: %s", W.by->name, W.dma ? " pixels" : "", l.c_str());
    }
    for(Chip *c : CHIPS) if(c->low && !W.mute) {
        if(c->by != holder()) say(F_FOREIGN, "%s sends while %s is selected by %s, which does not hold the bus", W.by->name, c->name, c->by->name);
        for(uint64_t k = c->got; c->from + 8 * k + 8 <= to; k++) {
            g_bit_ns = W.t0 + (c->from + 8 * k + 8) * 1000000000ull / W.hz;
            const uint64_t b = c->from + 8 * k;
            const int s = b & 7;
            uint8_t v = (uint8_t)(W.out[b / 8] << s);
            if(s) v |= W.out[b / 8 + 1] >> (8 - s);
            uint8_t a = c->take(v, W.dc, c->by == W.by);
            if(W.in && !s && c->by == W.by) W.in[b / 8] = a;
            c->got = k + 1;
        }
    }
    W.done = to;
}
bool spi_busy(void)
{
    if(!W.on) return false;
    uint64_t b = bits_now();
    if(b < W.n * 8ull) return true;
    account(b);
    W.on = false;
    return false;
}
void spi_wait(void) { while(spi_busy()) spend(100); }
void spi_begin_wire(const void *out, uint32_t n, uint8_t *in, uint32_t hz, bool dc, bool dma)
{
    if(spi_busy()) {
        fault(F_OVERLAP, 0, false, "%s starts one while %s sends", me->name, W.by->name);
        account(bits_now());
    }
    W.on = true; W.by = me; W.n = n; W.in = in; W.hz = hz; W.dc = dc; W.dma = dma; W.t0 = g_now; W.done = 0; W.told = 0;
    W.mute = !wired();
    if(n <= 8) { memcpy(W.keep, out, n); W.out = W.keep; } else W.out = (const uint8_t *)out;
    if(in) memset(in, 0xFF, n);
    for(Chip *c : CHIPS) c->from = c->got = 0;
    if(g_trace) {
        std::string l;
        for(Chip *c : CHIPS) if(c->low) l += c->name[0];
        uint32_t h = 2166136261u;
        for(uint32_t i = 0; i < n; i++) h = (h ^ ((const uint8_t *)out)[i]) * 16777619u;
        char b[120]; snprintf(b, sizeof b, "%s %s%s %u bytes %08x at %u kHz to [%s]", me->name, dma ? "dma " : "", dc ? "data" : "cmd", n, h, hz / 1000, l.c_str());
        g_trace->push_back(b);
    }
}

/* a pin may have changed: tell the chips */
static void by_hand(void);
static void pins_changed(void)
{
    for(Chip *c : CHIPS) {
        bool low = !level(c->pin);
        if(low == c->low) { if(low) c->by = g_pin[c->pin].by; continue; }
        if(spi_busy()) {
            account(bits_now());
            if(c == CHIPS[0] && !low) fault(F_CUT, 0, false, "%s, while %s sends", me ? me->name : "?", W.by->name);
        }
        c->low = low;
        c->by = g_pin[c->pin].by;
        if(low) { c->from = W.on ? bits_now() : 0; c->got = 0; c->hands = 0; }
        c->select(low);
    }
    by_hand();
}
/* Clock and data moved by hand: a selected chip takes a bit when the clock rises, the display
 * puts one of its answer on the line when it falls. */
static void by_hand(void)
{
    static bool was;
    const Pin &sck = g_pin[PIN_SCK], &sda = g_pin[PIN_MOSI];
    const bool clk = sck.sel == SIG_GPIO_OUT_IDX && sck.out && sck.latch;
    if(clk && !was) {
        int lows = 0;
        for(Chip *c : CHIPS) lows += c->low;
        if(holder() != me) fault(F_NOLOCK, 0, false, "%s moves the clock by hand", me->name);
        if(lows > 1) fault(F_TWO, 0, false, "%s moves the clock by hand", me->name);
        for(Chip *c : CHIPS) if(c->low) {
            if(c->by != holder()) fault(F_FOREIGN, 0, false, "%s moves the clock by hand while %s is selected by %s", me->name, c->name, c->by->name);
            c->hand = (uint8_t)(c->hand << 1 | level(PIN_MOSI));
            if(++c->hands == 8) { c->hands = 0; c->take(c->hand, level(PIN_DC), c->by == me); }
        }
    }
    if(!clk && was && A.asked) {
        if(A.drives) { A.bit = A.bits >> 63; A.bits <<= 1; }
        else { A.drives = A.fresh = true; A.bit = false; A.fell = g_now; }      /* the first bit is a dummy one, or the top of a small number */
    }
    if(clk && !was && A.fresh) {                         /* only now it is known how long it has had for the rest */
        A.fresh = false;
        A.q.wait_us = (g_now - A.fell) / 1e3;
        if(!g_panel_says(A.q, A.bits)) A.bits = ~0ull;
        A.bits <<= 1;
    }
    was = clk;
    if((A.drives || g_now < A.until) && (sda.out || sda.sel != SIG_GPIO_OUT_IDX)) fault(F_FIGHT, 0, false, "%s", me->name);
}
static void radio_latch(bool low);
static void radio_reset_pin(void);
void digitalWrite(uint8_t p, uint8_t v)
{
    spend(150);
    Chip *c = nullptr;
    for(Chip *k : CHIPS) if(k->pin == p) c = k;
    if(c && g_trace && g_pin[p].latch != (bool)v) g_trace->push_back(std::string(me->name) + (v ? " deselects " : " selects ") + c->name);
    if(c && !v && !bus_mine()) fault(F_EARLY, 0, false, "%s by %s", c->name, me->name);
    if(!v) g_pin[p].by = me;
    if(c == CHIPS[1] && g_pin[p].latch != (bool)v) radio_latch(!v);
    if(p == 17 && v && !g_pin[p].latch) radio_reset_pin();
    g_pin[p].latch = v;
    pins_changed();
}
void pinMode(uint8_t p, uint8_t) { spend(1500); g_pin[p].sel = SIG_GPIO_OUT_IDX; pins_changed(); }

RegOut::operator uint32_t() const
{
    spend(60);
    uint32_t v = 0;
    for(int i = 0; i < 32 && bank * 32 + i < 54; i++) if(pad ? g_pin[bank * 32 + i].in && level(bank * 32 + i) : g_pin[bank * 32 + i].latch) v |= 1u << i;
    return v;
}
void RegSet::operator=(uint32_t v) { for(int i = 0; i < 32; i++) if(v >> i & 1) digitalWrite(bank * 32 + i, HIGH); }
void RegClr::operator=(uint32_t v) { for(int i = 0; i < 32; i++) if(v >> i & 1) digitalWrite(bank * 32 + i, LOW); }
void RegOen::operator=(uint32_t v) { spend(30); for(int i = 0; i < 32; i++) if(v >> i & 1) g_pin[bank * 32 + i].out = on; pins_changed(); }
void PIN_INPUT_ENABLE(int p) { g_pin[p].in = true; }
void gpio_pullup_en(gpio_num_t p)  { g_pin[p].up = true; }
void gpio_pullup_dis(gpio_num_t p) { g_pin[p].up = false; }
void RegSel::operator=(uint32_t v) { spend(30); if(!g_no_cut) g_pin[pin].sel = v; pins_changed(); }
RegSel::operator uint32_t() const { spend(60); return g_pin[pin].sel; }
GpioDev::GpioDev() : out{ 0, false }, out1{ { 1, false } }, in{ 0, true }, in1{ { 1, true } } { for(int i = 0; i < 54; i++) func_out_sel_cfg[i].val.pin = i; }
GpioDev GPIO;
void esp_rom_gpio_connect_in_signal(uint32_t gpio, uint32_t sig, bool) { g_in_sel[sig] = gpio; pins_changed(); }
void esp_rom_gpio_connect_out_signal(uint32_t gpio, uint32_t sig, bool, bool) { g_pin[gpio].sel = sig; pins_changed(); }

/* ================= esp32-hal-spi ================= */

uint32_t spiFrequencyToClockDiv(uint32_t hz) { return hz > 80000000 ? 80000000 : hz; }     /* here the divider is the frequency */
uint32_t spiClockDivToFrequency(uint32_t div) { return div; }
spi_t *spiStartBus(uint8_t, uint32_t div, uint8_t, uint8_t) { if(!g_bus.lock) g_bus.lock = xSemaphoreCreateMutex(); g_bus.hz = div; return &g_bus; }
static void lock(void)   { xSemaphoreTake(g_bus.lock, portMAX_DELAY); if(g_trace) g_trace->push_back(std::string(me->name) + " takes the bus"); }
static void unlock(void)
{
    for(Chip *c : CHIPS) if(c->low && c->by == me) fault(F_LEFT, 0, false, "%s by %s", c->name, me->name);
    if(spi_busy()) fault(F_OVERLAP, 0, false, "%s gives the bus back while it sends", me->name);
    if(g_trace) g_trace->push_back(std::string(me->name) + " gives the bus back");
    xSemaphoreGive(g_bus.lock);
}
void spiStopBus(spi_t *) { lock(); unlock(); }
void spiAttachSCK(spi_t *, int8_t p)  { g_bus.sck = true; g_pin[p].sel = SIG_SCK; }
void spiAttachMISO(spi_t *, int8_t) { g_bus.miso = true; }
void spiAttachMOSI(spi_t *, int8_t p) { g_bus.mosi = true; g_pin[p].sel = SIG_MOSI; g_pin[p].in = false; }
void spiDetachSCK(spi_t *, int8_t)  { if(g_trace) g_trace->push_back(std::string(me->name) + " detaches the clock pin"); account(bits_now()); g_bus.sck = false;  W.mute = true; }
void spiDetachMISO(spi_t *, int8_t) { g_bus.miso = false; }
void spiDetachMOSI(spi_t *, int8_t) { g_bus.mosi = false; }
void spiAttachSS(spi_t *, uint8_t, int8_t) {}
void spiDetachSS(spi_t *, int8_t) {}
void spiSSEnable(spi_t *) {}
void spiSSDisable(spi_t *) {}
uint32_t spiGetClockDiv(spi_t *) { return g_bus.hz; }
void spiSetClockDiv(spi_t *, uint32_t d) { lock(); g_bus.hz = d; unlock(); }
void spiSetDataMode(spi_t *, uint8_t) {}
void spiSetBitOrder(spi_t *, uint8_t) {}
void spiTransaction(spi_t *s, uint32_t div, uint8_t, uint8_t) { if(!s) return; lock(); spend(800); g_bus.hz = div; }
void spiSimpleTransaction(spi_t *s) { if(s) lock(); }
void spiEndTransaction(spi_t *s) { if(s) unlock(); }
void spiTransferBytesNL(spi_t *s, const void *out, uint8_t *in, uint32_t n)
{
    if(!s) return;
    static const std::vector<uint8_t> ones(64, 0xFF);
    const uint8_t *o = (const uint8_t *)out;
    while(n) {                                       /* the chip's buffer: 64 bytes */
        uint32_t k = std::min(n, 64u);
        uint8_t part[64], back[64];
        memcpy(part, o ? o : ones.data(), k);
        spend(300);
        spi_begin_wire(part, k, back, g_bus.hz, true, false);
        spend(k * 8000000000ull / g_bus.hz);
        spi_wait();
        if(in) { memcpy(in, back, k); in += k; }
        if(o) o += k;
        n -= k;
    }
}
template<class T> static T xfer(spi_t *s, T v, int bytes, bool own)
{
    if(!s) return 0;
    uint8_t o[4], i[4] = {};
    for(int k = 0; k < bytes; k++) o[k] = (uint8_t)(v >> 8 * (bytes - 1 - k));
    if(own) lock();
    spiTransferBytesNL(s, o, i, bytes);
    if(own) unlock();
    T r = 0;
    for(int k = 0; k < bytes; k++) r = (T)(r << 8 | i[k]);
    return r;
}
uint8_t  spiTransferByteNL(spi_t *s, uint8_t v)   { return xfer<uint8_t>(s, v, 1, false); }
uint16_t spiTransferShortNL(spi_t *s, uint16_t v) { return xfer<uint16_t>(s, v, 2, false); }
uint32_t spiTransferLongNL(spi_t *s, uint32_t v)  { return xfer<uint32_t>(s, v, 4, false); }
uint8_t  spiTransferByte(spi_t *s, uint8_t v)     { return xfer<uint8_t>(s, v, 1, true); }
uint16_t spiTransferWord(spi_t *s, uint16_t v)    { return xfer<uint16_t>(s, v, 2, true); }
uint32_t spiTransferLong(spi_t *s, uint32_t v)    { return xfer<uint32_t>(s, v, 4, true); }
void spiTransferBytes(spi_t *s, const uint8_t *o, uint8_t *i, uint32_t n) { if(!s) return; lock(); spiTransferBytesNL(s, o, i, n); unlock(); }
void spiTransferBits(spi_t *, uint32_t, uint32_t *, uint8_t) {}
void spiTransferBitsNL(spi_t *, uint32_t, uint32_t *, uint8_t) {}
void spiWriteByteNL(spi_t *s, uint8_t v)   { spiTransferByteNL(s, v); }
void spiWriteShortNL(spi_t *s, uint16_t v) { spiTransferShortNL(s, v); }
void spiWriteLongNL(spi_t *s, uint32_t v)  { spiTransferLongNL(s, v); }
void spiWriteByte(spi_t *s, uint8_t v)     { spiTransferByte(s, v); }
void spiWriteWord(spi_t *s, uint16_t v)    { spiTransferWord(s, v); }
void spiWriteLong(spi_t *s, uint32_t v)    { spiTransferLong(s, v); }
void spiWriteNL(spi_t *s, const void *p, uint32_t n) { spiTransferBytesNL(s, p, nullptr, n); }
void spiWritePixelsNL(spi_t *s, const void *p, uint32_t n) { spiTransferBytesNL(s, p, nullptr, n); }

/* ================= the panel (ST7789) ================= */

uint16_t g_panel[320][240];
std::function<void(int, int, uint64_t)> g_on_px;
static struct Panel : Chip {
    Panel() : Chip("display", 12) {}
    uint8_t cmd = 0, a[4], hi = 0; int n = 0, c0 = 0, c1 = 0, r0 = 0, r1 = 0, c = 0, r = 0; bool rows = true, le = true, half = false;
    bool bits16 = false, on = false; uint64_t reset = 0;       /* what it is like after a restart nobody knows */
    int te = -1, tear_line = 0;
    void select(bool l) override
    {
        if(l) { A.from = g_now; return; }
        if(A.drives) { A.until = g_now + 50; g_panel_asked++; g_panel_ns += g_now - A.from; }
        A.drives = A.asked = A.fresh = false;
    }
    uint8_t take(uint8_t v, bool dc, bool) override
    {
        if(!dc) {
            cmd = v; n = 0; half = false;
            if(reset && g_now - reset < 5000000) sim_error("a command %.1f ms after the display's reset", (g_now - reset) / 1e6);
            if(v == 0x01) { rows = le = bits16 = on = false; te = -1; tear_line = 0; reset = g_now; }
            if(v == 0x11) { if(reset && g_now - reset < 120000000) sim_error("the display leaves sleep mode %.1f ms after its reset", (g_now - reset) / 1e6); on = true; }
            if(v == 0x2C) { c = c0; r = r0; }
            if(v == 0x34) te = -1;
            const bool ask = v == 0x04 || (v >= 0x09 && v <= 0x0F) || v == 0x45;
            if(ask && g_panel_says) { A.asked = true; A.q = { v, panel_lines(g_now), A.other, te, tear_line, 0 }; }
            A.other = !ask;
            return 0xFF;
        }
        if(cmd == 0x2C) {
            if(!half) { hi = v; half = true; return 0xFF; }
            if(!on || !bits16) sim_error("pixels for a display that is %s", on ? "not set to 16 bits" : "asleep");
            half = false;
            uint16_t px = le ? hi | v << 8 : hi << 8 | v;
            int x = rows ? c : r, y = rows ? r : c;
            if(r > r1 || x < 0 || x > 319 || y < 0 || y > 239) sim_error("a pixel outside the display's window");
            else {
                g_panel[x][y] = px;
                if(g_on_px) g_on_px(x, y, g_bit_ns);
            }
            if(++c > c1) { c = c0; r++; }
            return 0xFF;
        }
        if(n < 4) a[n] = v;
        n++;
        if(cmd == 0x36) rows = v & 0x20;
        else if(cmd == 0x3A) bits16 = v == 0x55;
        else if(cmd == 0xB0 && n == 2) le = v & 8;
        else if(cmd == 0x35) te = v & 1;
        else if(cmd == 0x44 && n == 2) { tear_line = a[0] << 8 | a[1]; te = 0; }
        else if(cmd == 0x2A && n == 4) { c0 = a[0] << 8 | a[1]; c1 = a[2] << 8 | a[3]; }
        else if(cmd == 0x2B && n == 4) { r0 = a[0] << 8 | a[1]; r1 = a[2] << 8 | a[3]; }
        return 0xFF;
    }
} g_disp;
bool panel_dark(void) { return !wired(); }

/* ================= the radio (SX1262) ================= */

struct Sx {
    enum Mode { SLEEP, RC = 2, XOSC, FS, RX, TX };
    bool ideal;
    uint8_t reg[4096], buf[256], ptype, frf[4], mod[8], pkt[9], pa[4], txp[2], base[2], dio2, tcxo[4], regu, fall, irqp[8];
    Mode mode; bool cold; uint8_t stat; uint16_t irq, len_rx;
    uint64_t busy_until; uint32_t run, heard, sent, bad, frames;
    std::vector<uint8_t> f; bool low;
    void lost(void)                                  /* everything back to how it is after a reset */
    {
        memset(reg, 0, sizeof reg); memset(buf, 0, sizeof buf);
        memcpy(reg + 0x320, "SX1261 V2D 2D02", 16);
        reg[0x740] = 0x14; reg[0x741] = 0x24; reg[0x8E7] = 0x18; reg[0x8AC] = 0x94; reg[0x8D8] = 0xC8; reg[0x736] = 0x0D; reg[0x889] = 0x04;
        ptype = 0; dio2 = regu = 0; fall = 0x20; irq = 0; stat = 0;
        memset(frf, 0, 4); memset(mod, 0, 8); memset(pkt, 0, 9); memset(pa, 0, 4); memset(txp, 0, 2); memset(base, 0, 2); memset(tcxo, 0, 4); memset(irqp, 0, 8);
    }
    void reset(void) { lost(); mode = RC; busy_until = g_now + 1000000; run++; f.clear(); }
    bool busy(void) { return mode == SLEEP || g_now < busy_until; }
    bool dio1(void) { return irq & (irqp[2] << 8 | irqp[3]); }
    void work(uint64_t us) { busy_until = std::max(busy_until, g_now + us * 1000); }
    void raise(uint16_t b);
    uint8_t status(void) { return (uint8_t)(mode << 4 | stat << 1); }
    void select(bool l)
    {
        if(l == low) return;
        low = l;
        if(l) { f.clear(); if(mode == SLEEP) { if(cold) lost(); mode = RC; busy_until = g_now + (cold ? 3500000 : 400000); } }
        else if(!f.empty()) exec();
    }
    uint8_t take(uint8_t v)
    {
        size_t i = f.size();
        if(i < 9000) f.push_back(v);
        switch(f[0]) {
            case 0x1D: return i >= 4 ? reg[((f[1] << 8 | f[2]) + i - 4) & 4095] : status();
            case 0x1E: return i >= 3 ? buf[(f[1] + i - 3) & 255] : status();
            case 0x12: return i == 2 ? irq >> 8 : i == 3 ? (uint8_t)irq : status();
            case 0x13: return i == 2 ? (uint8_t)len_rx : i == 3 ? base[1] : status();
            case 0x14: return i == 2 ? 80 : i == 3 ? 40 : i == 4 ? 80 : status();
            case 0x15: return i == 2 ? 230 : status();
            case 0x11: return i == 2 ? ptype : status();
            case 0x17: return i == 2 || i == 3 ? 0 : status();
            default:   return i ? status() : status();
        }
    }
    void set(uint8_t *d, size_t n) { for(size_t i = 0; i < n && i + 1 < f.size(); i++) d[i] = f[1 + i]; }
    void exec(void)
    {
        frames++;
        stat = 0;
        work(2);
        switch(f[0]) {
            case 0x84: mode = SLEEP; cold = f.size() < 2 || !(f[1] & 4); run++; break;
            case 0x80: mode = f.size() > 1 && f[1] & 1 ? XOSC : RC; run++; work(30); break;
            case 0xC1: mode = FS; run++; work(50); break;
            case 0x82: mode = RX; run++; work(tcxo[0] ? 60 : 45); break;
            case 0x83: tx(60); break;
            case 0xD1: case 0xD2: mode = TX; run++; break;
            case 0x9F: case 0xA0: case 0x07: break;
            case 0xC5: { mode = RC; uint32_t r = ++run; at(g_now + 5000000, [this, r] { if(r == run) raise(0x80); }); break; }
            case 0x96: set(&regu, 1); break;
            case 0x89: mode = RC; run++; work(3500); break;
            case 0x98: work(2500); break;
            case 0x95: set(pa, 4); break;
            case 0x93: set(&fall, 1); break;
            case 0x0D: for(size_t i = 3; i < f.size(); i++) reg[((f[1] << 8 | f[2]) + i - 3) & 4095] = f[i]; break;
            case 0x0E: for(size_t i = 2; i < f.size(); i++) buf[(f[1] + i - 2) & 255] = f[i]; break;
            case 0x08: set(irqp, 8); break;
            case 0x02: if(f.size() > 2) irq &= (uint16_t)~(f[1] << 8 | f[2]); break;
            case 0x9D: set(&dio2, 1); break;
            case 0x97: set(tcxo, 4); break;
            case 0x86: set(frf, 4); work(20); break;
            case 0x8A: set(&ptype, 1); break;
            case 0x8E: set(txp, 2); break;
            case 0x8B: set(mod, ptype ? 4 : 8); break;
            case 0x8C: set(pkt, ptype ? 6 : 9); break;
            case 0x88: break;
            case 0x8F: set(base, 2); break;
            case 0xC0: case 0x10: case 0x11: case 0x12: case 0x13: case 0x14: case 0x15: case 0x17: case 0x1D: case 0x1E: break;
            default: bad++; stat = 4;                /* no such command */
        }
    }
    void tx(uint32_t ms)
    {
        mode = TX; work(60);
        uint32_t r = ++run;
        at(g_now + ms * 1000000ull, [this, r] { if(r == run && mode == TX) { mode = fall == 0x30 ? XOSC : RC; sent++; raise(1); } });
    }
    /* everything that decides whether it hears packets, and how it sends */
    std::vector<uint8_t> state(void)
    {
        std::vector<uint8_t> s = { (uint8_t)mode, ptype, dio2, regu, fall };
        for(auto [p, n] : { std::pair<uint8_t *, int>{ frf, 4 }, { mod, 4 }, { pkt, 6 }, { pa, 4 }, { txp, 2 }, { base, 2 }, { tcxo, 4 }, { irqp, 8 }, { reg, 4096 } }) s.insert(s.end(), p, p + n);
        return s;
    }
};
static Sx g_real, g_ideal;
static bool g_radio_on = true, g_hang;
static void (*g_isr)(void);
void Sx::raise(uint16_t b)
{
    bool was = dio1();
    irq |= b & (irqp[0] << 8 | irqp[1]);
    if(!ideal && !was && dio1() && g_isr) g_isr();
}
static struct RadioChip : Chip {
    RadioChip() : Chip("radio", 9) {}
    void select(bool l) override { g_real.select(l); }
    uint8_t take(uint8_t v, bool, bool meant) override
    {
        if(!g_radio_on) return 0xFF;
        if(meant && by == holder()) g_ideal.take(v);
        return g_real.take(v);
    }
} g_radio;
static void radio_latch(bool low) { g_ideal.select(low); }
bool radio_ok(void) { return g_real.state() == g_ideal.state(); }
bool radio_listens(void) { return g_real.mode == Sx::RX && g_real.ptype == 1; }
const char *radio_state(void)
{
    static std::string s;
    static const char *const M[] = { "asleep", "?", "standby", "standby", "idle", "listening", "sending" };
    s.clear();
    if(g_real.mode != g_ideal.mode) s += std::string("it is ") + M[g_real.mode] + " instead of " + M[g_ideal.mode] + "; ";
    if(g_real.ptype != g_ideal.ptype) s += "it is in the wrong modem mode; ";
    if(memcmp(g_real.frf, g_ideal.frf, 4)) s += "frequency; ";
    if(memcmp(g_real.mod, g_ideal.mod, 4)) s += "modulation; ";
    if(memcmp(g_real.pkt, g_ideal.pkt, 6)) s += "packet format; ";
    if(memcmp(g_real.irqp, g_ideal.irqp, 8)) s += "interrupts; ";
    if(memcmp(g_real.base, g_ideal.base, 2)) s += "buffer; ";
    int r = 0;
    for(int i = 0; i < 4096; i++) r += g_real.reg[i] != g_ideal.reg[i];
    if(r) s += std::to_string(r) + " registers; ";
    if(memcmp(g_real.pa, g_ideal.pa, 4) || memcmp(g_real.txp, g_ideal.txp, 2) || g_real.dio2 != g_ideal.dio2 || g_real.regu != g_ideal.regu ||
       g_real.fall != g_ideal.fall || memcmp(g_real.tcxo, g_ideal.tcxo, 4)) s += "power, crystal or antenna settings; ";
    if(s.size()) s.resize(s.size() - 2);
    return s.c_str();
}
uint32_t radio_heard(bool i) { return (i ? g_ideal : g_real).heard; }
uint32_t radio_sent(bool i)  { return (i ? g_ideal : g_real).sent; }
uint32_t radio_bad(void)     { return g_real.bad; }
uint32_t radio_frames(void)  { return g_real.frames; }
void radio_power(bool on) { g_radio_on = on; }
void radio_hang(bool on) { g_hang = on; }
/* packets of 40 ms, 0.1 to 0.9 s apart */
static struct { bool on; uint32_t frf; uint8_t sf; } g_air;
static void packet(void)
{
    if(g_air.on) for(Sx *x : { &g_real, &g_ideal }) {
        uint32_t f = (uint32_t)x->frf[0] << 24 | x->frf[1] << 16 | x->frf[2] << 8 | x->frf[3];
        if(x->mode != Sx::RX || x->ptype != 1 || x->mod[0] != g_air.sf || abs((int)(f - g_air.frf)) > 64) continue;
        uint32_t r = x->run;
        x->raise(0x14);                              /* preamble, header */
        at(g_now + 40000000, [x, r] { if(r != x->run || x->mode != Sx::RX) return; x->len_rx = 32; for(int i = 0; i < 32; i++) x->buf[(x->base[1] + i) & 255] = (uint8_t)(i * 7); x->heard++; x->raise(2); });
    }
    at(g_now + 100000000 + rand() % 800000000, packet);
}
void radio_air(bool on, float freq, uint8_t sf)
{
    static bool started;
    g_air = { on, (uint32_t)((double)freq * 33554432.0 / 32.0), sf };
    if(!started) { started = true; at(g_now + 50000000, packet); }
}
static void radio_reset_pin(void) { g_real.reset(); g_ideal.reset(); }

int digitalRead(uint8_t p)
{
    spend(150);
    if(p == 13) return !g_radio_on ? 0 : g_hang || g_real.busy();
    if(p == 45) return g_radio_on && g_real.dio1();
    return level(p);
}
void attachInterrupt(uint8_t p, void (*f)(void), int) { if(p == 45) g_isr = f; }
void detachInterrupt(uint8_t p) { if(p == 45) g_isr = nullptr; }

/* ================= the card, SPI mode, SDHC ================= */

static struct Card : Chip {
    Card() : Chip("SD card", 39) {}
    std::vector<uint8_t> mem; std::deque<uint8_t> out; std::vector<uint8_t> in; uint64_t busy = 0;
    enum { CMD, TOKEN, DATA } st = CMD; bool multi = false, app = false, idle = true, crc = false, reading = false; uint32_t sec = 0; int tries = 0, damage = 0;
    void select(bool l) override { if(l) { in.clear(); } else { out.clear(); reading = false; if(st != CMD && !multi) st = CMD; in.clear(); } }
    void block(uint32_t s)
    {
        if((s + 1) * 512ull > mem.size()) { out.push_back(0x09); return; }
        out.insert(out.end(), { 0xFF, 0xFF, 0xFE });
        const uint8_t *d = &mem[s * 512];
        out.insert(out.end(), d, d + 512);
        uint16_t c = CRC16((const char *)d, 512);
        if(damage && rand() % 100 < damage) c ^= 1;
        out.push_back(c >> 8); out.push_back((uint8_t)c);
    }
    uint8_t take(uint8_t v, bool, bool) override
    {
        uint8_t o = 0xFF;
        if(mem.empty()) return 0xFF;                 /* no card */
        if(out.empty() && reading) block(sec++);
        if(!out.empty()) { o = out.front(); out.pop_front(); }
        else if(g_now < busy) o = 0;
        if(st == TOKEN) {
            if(v == (multi ? 0xFC : 0xFE)) { st = DATA; in.clear(); return o; }
            if(multi && v == 0xFD) { st = CMD; multi = false; in.clear(); busy = g_now + 700000; return o; }
            if(v == 0xFF) return o;
            if((v & 0xC0) != 0x40) return o;
            st = CMD; in.clear();
        }
        if(st == DATA) {
            in.push_back(v);
            if(in.size() < 514) return o;
            bool good = CRC16((const char *)in.data(), 512) == (in[512] << 8 | in[513]) && !(damage && rand() % 100 < damage);
            if(good && (sec + 1) * 512ull <= mem.size()) memcpy(&mem[sec * 512], in.data(), 512);
            out.push_back(good ? 0xE5 : 0xEB);
            if(good) { sec++; busy = g_now + 300000 + rand() % 1500000; }
            in.clear();
            st = multi ? TOKEN : CMD;
            return o;
        }
        if(in.empty() && (v & 0xC0) != 0x40) return o;
        in.push_back(v);
        if(in.size() == 6) { command(); in.clear(); }
        return o;
    }
    void command(void)
    {
        int c = in[0] & 63; uint32_t a = (uint32_t)in[1] << 24 | in[2] << 16 | in[3] << 8 | in[4];
        out.clear(); reading = false;
        out.push_back(0xFF);
        if(c == 12) out.push_back(0xFF);
        if((crc || c == 0 || c == 8) && (uint8_t)(CRC7((const char *)in.data(), 5) << 1 | 1) != in[5]) { out.push_back(0x08 | idle); return; }
        bool acmd = app; app = false;
        if(damage && c && rand() % 400 < damage) return;         /* no answer */
        auto r1 = [&](uint8_t r) { out.push_back(r | idle); };
        switch(c) {
            case 0:  idle = true; crc = false; tries = 0; multi = false; out.push_back(1); break;
            case 8:  r1(0); out.insert(out.end(), { 0, 0, 1, 0xAA }); break;
            case 58: r1(0); out.insert(out.end(), { (uint8_t)(idle ? 0x00 : 0xC0), 0xFF, 0x80, 0 }); break;
            case 59: crc = a & 1; r1(0); break;
            case 55: app = true; r1(0); break;
            case 41: if(acmd && ++tries > 5) idle = false; r1(0); break;
            case 42: case 23: case 16: r1(0); break;
            case 13: r1(0); out.push_back(0); break;
            case 9:  { r1(0); uint32_t n = (uint32_t)(mem.size() >> 19) - 1; uint8_t d[18] = { 0x40, 0xE, 0, 0x32, 0x5B, 0x59, 0, (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n, 0x7F, 0x80, 0x0A, 0x40, 0, 1 };
                       uint16_t k = CRC16((const char *)d, 16); d[16] = k >> 8; d[17] = (uint8_t)k; out.insert(out.end(), { 0xFF, 0xFE }); out.insert(out.end(), d, d + 18); break; }
            case 17: r1(0); block(a); break;
            case 18: r1(0); sec = a; reading = true; break;
            case 12: r1(0); break;
            case 24: r1(0); sec = a; st = TOKEN; multi = false; break;
            case 25: r1(0); sec = a; st = TOKEN; multi = true; break;
            default: r1(4);
        }
    }
} g_card;
Chip *const CHIPS[3] = { &g_disp, &g_radio, &g_card };
void card_init(uint32_t sectors) { g_card.mem.assign(sectors * 512ull, 0); g_ideal.ideal = true; radio_reset_pin(); }
void card_fail(int p) { g_card.damage = p; }
bool card_same(uint32_t s, const uint8_t *d) { return !memcmp(&g_card.mem[s * 512], d, 512); }
