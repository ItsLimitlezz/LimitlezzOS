#define _XOPEN_SOURCE 700                       /* for ucontext.h on macOS */
#define _DARWIN_C_SOURCE
#include "board.h"
#include <algorithm>
#include <ucontext.h>

static const ns_t NEVER = UINT64_MAX;

/* ================= tasks =================
 * Exactly one of them runs at a time. Every call of a
 * fake function costs some virtual time on the caller's core; then the task whose
 * turn it is by then goes on: the core that is behind, and on it the most important
 * task that is ready. So tasks can be interrupted between any two calls. */
struct Task {
    int         prio, core;
    void      (*fn)(void *);
    void       *arg;
    ns_t        wake = 0;                       /* ready from then on; NEVER = waits for somebody */
    uint32_t    notes = 0;
    uint64_t    waits_bus = 0;                  /* its place in the queue */
    bool        waits_note = false, gone = false;
    ucontext_t  at;                             /* where it is, while others run */
};
static std::vector<Task *> tasks;
static Task *me;
static ns_t core_time[2];
static bool in_isr;
static ns_t isr_time;

static void wire_run(ns_t t);
static void radio_run(ns_t t);
static ns_t radio_next(ns_t t);
static void low_check(ns_t t);

static Task *whose_turn(ns_t *when)
{
    Task *best = NULL;
    ns_t bt = NEVER;
    for(int c = 0; c < 2; c++) {
        Task *b = NULL;
        ns_t at = NEVER;
        for(Task *t : tasks) {
            if(t->core != c || t->gone || t->wake == NEVER) continue;
            ns_t a = std::max(t->wake, core_time[c]);
            if(!b || a < at || (a == at && t->prio > b->prio)) { b = t; at = a; }
        }
        if(b && (at < bt || (at == bt && b == me))) { best = b; bt = at; }
    }
    *when = bt;
    return best;
}

static void next_turn(void)
{
    ns_t t;
    Task *n = whose_turn(&t), *self = me;
    if(!n) { fprintf(stderr, "board: every task waits forever\n"); abort(); }
    core_time[n->core] = t;
    if(n == self) return;
    me = n;
    swapcontext(&self->at, &n->at);
}

ns_t board_now(void) { return in_isr ? isr_time : core_time[me->core]; }

void board_work(ns_t left)
{
    if(in_isr) return;
    while(left) {
        ns_t now = core_time[me->core], step = std::min(left, std::max(radio_next(now), now + US(1)) - now);
        for(Task *t : tasks) {                  /* not past the moment another one has something to do */
            if(t == me || t->gone || t->wake == NEVER) continue;
            ns_t a = std::max(t->wake, core_time[t->core]);
            if(a > now) step = std::min(step, a - now);
            else if(t->core != me->core) step = std::min(step, US(5));
        }
        core_time[me->core] = now + step;
        left -= step;
        radio_run(now + step);                  /* its interrupts come on time */
        next_turn();
    }
}
static ns_t limit = NEVER;
static void (*limit_fn)(void);
void board_limit(ns_t t, void (*fn)(void)) { limit = t; limit_fn = fn; }

/* a call of a fake function: it takes this long, then the world is as it is by then */
static ns_t tick(ns_t cost)
{
    if(in_isr) return isr_time;
    board_work(cost);
    ns_t now = board_now();
    if(now > limit) { limit = NEVER; limit_fn(); }
    wire_run(now);
    radio_run(now);
    low_check(now);
    return now;
}

void board_sleep_until(ns_t t)
{
    me->wake = t;
    next_turn();
    me->wake = 0;
}

static void task_main(void)
{
    me->fn(me->arg);
    me->gone = true;
    next_turn();
}
const char *board_no_task;
BaseType_t xTaskCreatePinnedToCore(void (*fn)(void *), const char *name, uint32_t, void *arg, int prio, TaskHandle_t *out, int core)
{
    if(board_no_task && !strcmp(name, board_no_task)) return pdFALSE;
    Task *t = new Task;
    t->prio = prio; t->core = core; t->fn = fn; t->arg = arg;
    t->wake = board_now();
    tasks.push_back(t);
    if(out) *out = t;
    getcontext(&t->at);
    t->at.uc_stack.ss_size = 1 << 20;
    t->at.uc_stack.ss_sp = malloc(t->at.uc_stack.ss_size);
    t->at.uc_link = NULL;
    makecontext(&t->at, task_main, 0);
    tick(US(20));
    return pdPASS;
}
void board_run(void (*fn)(void *))
{
    Task *t = new Task;
    t->prio = 1; t->core = 1; t->fn = fn; t->arg = NULL;
    tasks.push_back(t);
    me = t;
    fn(NULL);
}
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return me; }
UBaseType_t uxTaskPriorityGet(TaskHandle_t t) { return (UBaseType_t)(t ? t : me)->prio; }
void vTaskPrioritySet(TaskHandle_t t, UBaseType_t prio) { (t ? t : me)->prio = (int)prio; tick(US(2)); }
uint32_t ulTaskNotifyTake(BaseType_t clear, TickType_t ms)
{
    tick(US(1));
    if(!me->notes && ms) {
        me->waits_note = true;
        me->wake = ms == portMAX_DELAY ? NEVER : (board_now() / MS(1) + ms) * MS(1);
        next_turn();
        me->waits_note = false;
        me->wake = 0;
    }
    uint32_t n = me->notes;
    if(n) me->notes = clear ? 0 : n - 1;
    return n;
}
static void give_note(Task *t)
{
    t->notes++;
    if(t->waits_note) t->wake = board_now();
}
void xTaskNotifyGive(TaskHandle_t t) { give_note(t); tick(US(1)); }
void vTaskNotifyGiveFromISR(TaskHandle_t t, BaseType_t *woken) { give_note(t); if(woken) *woken = pdTRUE; }

uint32_t millis(void) { return (uint32_t)(tick(100) / MS(1)); }
uint32_t micros(void) { return (uint32_t)(tick(100) / US(1)); }
void delay(uint32_t ms) { board_sleep_until((board_now() / MS(1) + ms) * MS(1)); tick(0); }
void delayMicroseconds(uint32_t us) { tick(US(us)); }
void yield(void) { tick(US(1)); }

/* ================= pins and the bus ================= */
board_faults_t board_faults;
board_learned_t board_learned;
SPIClass SPI;
SerialPort Serial;

static uint8_t level[64], is_output[64];        /* as after a reset: inputs, output latch low */
static Task   *bus_owner;
static ns_t    bus_since;
ns_t           board_kept;
static uint32_t radio_hz;                       /* clock of the radio's own transfers */

static bool     no_radio;                       /* nothing is where the radio should be */
void board_radio_absent(void) { no_radio = true; }
void SPIClass::end(void) { board_faults.ended++; }

static bool selected(int pin) { return is_output[pin] && !level[pin]; }
static Task *radio_by;                          /* who selected the radio, and when */
static ns_t  radio_since;
static ns_t  low_since;                         /* it is low and nobody has the bus since; 0 = not so */

static struct { const uint8_t *out; uint8_t *in; uint32_t n, pos; ns_t t0, each; Task *who; } wire;
static void    radio_select(ns_t t);
static void    radio_deselect(ns_t t);
static uint8_t radio_clock(uint8_t mosi, ns_t t);
static void    radio_reset(bool low, ns_t t);

/* clock all bytes that are through by t into whatever is selected */
static void wire_run(ns_t t)
{
    while(wire.pos < wire.n && wire.t0 + (wire.pos + 1) * wire.each <= t) {
        bool r = selected(PIN_RADIO), c = selected(PIN_CARD);
        if(!r && !wire.in) {                    /* nobody we care about */
            wire.pos = (uint32_t)std::min<ns_t>(wire.n, (t - wire.t0) / wire.each);
            return;
        }
        ns_t at = wire.t0 + (wire.pos + 1) * wire.each;
        uint8_t miso = 0xFF;
        if(r) {
            if(!no_radio) miso &= radio_clock(wire.out ? wire.out[wire.pos] : 0xFF, at);
            if(wire.who != radio_by || wire.t0 < radio_since) board_faults.foreign++;
            if(c) board_faults.fights++;
        }
        if(wire.in) wire.in[wire.pos] = miso;
        wire.pos++;
    }
}
static void wire_start(const uint8_t *out, uint8_t *in, uint32_t n, uint32_t hz)
{
    ns_t now = tick(200);
    if(wire.pos < wire.n) board_faults.clashes++;
    wire = { out, in, n, 0, now, 8000000000ull / hz, me };
}
void board_send(const uint8_t *out, uint32_t n, uint32_t hz) { wire_start(out, NULL, n, hz); }
ns_t board_sent_at(void) { return wire.t0 + wire.n * wire.each; }
board_spi_regs_t board_spi_regs(void)
{
    tick(100);
    return { { wire.pos < wire.n } };
}

static void low_check(ns_t now)
{
    bool bad = selected(PIN_RADIO) && !bus_owner;
    if(low_since) board_faults.low = std::max(board_faults.low, now - low_since);
    low_since = bad ? (low_since ? low_since : now) : 0;
}
void board_bus_take(void)
{
    static uint64_t place;
    tick(US(1));
    while(bus_owner) {
        if(bus_owner == me) { fprintf(stderr, "board: a task waits for the bus it holds itself\n"); abort(); }
        me->waits_bus = ++place;
        me->wake = NEVER;
        next_turn();
        me->waits_bus = 0;
        me->wake = 0;
    }
    low_check(board_now());
    bus_owner = me;
    bus_since = board_now();
    low_check(board_now());
}
void board_bus_give(void)
{
    tick(500);
    if(bus_owner != me) { fprintf(stderr, "board: a task gives back a bus it does not hold\n"); abort(); }
    if(me == tasks[0]) board_kept = std::max(board_kept, board_now() - bus_since);
    bus_owner = NULL;
    low_check(board_now());
    Task *next = NULL;                          /* one is woken: the most important, then who waits longest */
    for(Task *t : tasks)
        if(t->waits_bus && (!next || t->prio > next->prio || (t->prio == next->prio && t->waits_bus < next->waits_bus))) next = t;
    if(next) next->wake = board_now();
    tick(500);
}

void SPIClass::beginTransaction(SPISettings s) { board_bus_take(); radio_hz = s._clock; }
void SPIClass::endTransaction(void) { board_bus_give(); }
void SPIClass::transferBytes(const uint8_t *out, uint8_t *in, uint32_t n)
{
    std::vector<uint8_t> o(out, out + n);       /* out and in may be the same */
    wire_start(o.data(), in, n, radio_hz);
    while(wire.pos < wire.n) tick(board_sent_at() - board_now());
}
uint8_t SPIClass::transfer(uint8_t b)
{
    uint8_t in;
    transferBytes(&b, &in, 1);
    tick(US(1));
    return in;
}

static void pin_changed(int pin, bool was, ns_t now)
{
    bool is = selected(pin);
    if(pin != PIN_RADIO || is == was) return;
    if(is) {
        radio_by = me; radio_since = now;
        if(bus_owner != me) board_faults.early++;
        radio_select(now);
    } else radio_deselect(now);
    low_check(now);
}
void pinMode(uint8_t pin, uint8_t mode)
{
    ns_t now = tick(US(1));
    bool was = selected(pin);
    is_output[pin] = mode == OUTPUT;
    pin_changed(pin, was, now);
}
void digitalWrite(uint8_t pin, uint8_t v)
{
    ns_t now = tick(100);
    bool was = selected(pin);
    if(pin == PIN_RESET && level[pin] != v) radio_reset(!v, now);
    level[pin] = v;
    pin_changed(pin, was, now);
}

/* ================= the SX1262 =================
 * Commands as in the datasheet, as far as the driver uses them. What an unknown
 * command does is not documented; on the device a stray one hung the chip with BUSY
 * and DIO1 high until the next reset, so that is what happens here. */
board_radio_t board_radio;
enum { R_OFF, R_SLEEP, R_RC, R_XOSC, R_RX, R_TX, R_CAD, R_HUNG };
enum { I_TX = 1, I_RX = 2, I_PREAMBLE = 4, I_HEADER = 0x10, I_CAD = 0x80 };
static struct {
    int      mode = R_OFF;
    bool     cold = true;                       /* its settings are gone when it wakes up */
    ns_t     busy_to = 0;
    std::vector<uint8_t> in;                    /* the command that is coming in */
    uint8_t  regs[65536], ram[256];
    uint16_t irq, irq_mask, dio_mask;
    bool     dio1;
    uint8_t  type, fallback, tx_base, rx_base, len, rx_len;
    float    mhz, khz;
    int      sf, preamble, cr, ldro;
    ns_t     tcxo;                              /* its start-up time */
    ns_t     until;                             /* the transmit or channel check ends */
    ns_t     since;                             /* listening on this channel since */
    int      hears;                             /* index of the packet it is locked on to, -1 = none */
    int      step;                              /* what comes next: preamble, header, end */
    size_t   gone;                              /* packets before this one are over */
    bool     fresh;                             /* its buffer was written since the last transmit */
    uint8_t  wrote;                             /* where that went */
    size_t   wrote_n;
    uint8_t  cmd[16];                           /* what the commands so far have left where it keeps them */
    bool     nonsense;                          /* it takes no command, and says so */
    bool     slow, missed;                      /* busy until a command has come, which is lost */
} R;
static uint8_t hang_op, restart_op;             /* 0 = none */
static int nonsense_after, nonsense_n;
static bool slow_next;
static void (*dio1_isr)(void);
void attachInterrupt(uint8_t, void (*fn)(void), int) { dio1_isr = fn; }

static int sync_word(void) { return (R.regs[0x0740] & 0xF0) | R.regs[0x0741] >> 4; }
static double sym_ns(int sf, float khz) { return (double)(1u << sf) / khz * 1e6; }
ns_t radio_airtime(const radio_packet_t &p)
{
    double ts = sym_ns(p.sf, p.khz);
    int de = (p.ldro < 0 ? ts >= 16e6 : p.ldro) ? 2 : 0, per = 4 * (p.sf - de);
    int bits = 8 * (int)p.data.size() + 16 - 4 * p.sf + 28;
    if(bits < 0) bits = 0;
    return (ns_t)((p.preamble + 12.25 + (bits + per - 1) / per * p.cr) * ts);
}

static void dio_update(ns_t t)
{
    bool now = R.mode == R_HUNG || (R.irq & R.dio_mask);
    if(now && !R.dio1 && dio1_isr) {
        R.dio1 = true;
        bool was = in_isr;
        in_isr = true; isr_time = t;
        dio1_isr();
        in_isr = was;
    }
    R.dio1 = now;
}
static void irq_raise(uint16_t what, ns_t t) { R.irq |= what & R.irq_mask; dio_update(t); }
static void go(int mode, ns_t t)
{
    R.mode = mode;
    R.hears = -1;
    R.since = t;
}
static void hang(ns_t t) { go(R_HUNG, t); board_radio.hangs++; dio_update(t); }
void board_radio_hang(void)    { hang(board_now()); }
void board_radio_hang_at(uint8_t op) { hang_op = op; }
void board_radio_restart_at(uint8_t op) { restart_op = op; }
void board_radio_slow(void) { slow_next = true; }
void board_radio_nonsense(int after, int n) { nonsense_after = after; nonsense_n = n; }
bool board_radio_sleeps(void)  { return R.mode == R_SLEEP; }
bool board_radio_hung(void)    { return R.mode == R_HUNG; }
bool board_radio_listens(void) { return R.mode == R_RX && R.type == 1; }

static void radio_run(ns_t t)
{
    if((R.mode == R_TX || R.mode == R_CAD) && R.until <= t) {
        ns_t at = R.until;
        int what = R.mode == R_TX ? I_TX : I_CAD;
        go(what == I_TX && R.fallback == 0x30 ? R_XOSC : R_RC, at);
        irq_raise(what, at);
    }
    auto &air = board_radio.air;
    while(R.gone < air.size() && air[R.gone].start + radio_airtime(air[R.gone]) < t && (int)R.gone != R.hears) R.gone++;
    for(size_t i = R.gone; R.mode == R_RX && R.hears < 0 && i < air.size() && air[i].start <= t; i++) {
        const radio_packet_t &p = air[i];
        double ts = sym_ns(p.sf, p.khz);
        ns_t from = std::max(p.start, R.since);
        if(fabsf(p.mhz - R.mhz) > 0.01f || p.sf != R.sf || p.khz != R.khz) continue;
        if((p.sync >= 0 && p.sync != sync_word()) || (p.ldro >= 0 && p.ldro != R.ldro)) continue;
        if(from + p.need * ts > p.start + p.preamble * ts || t < from + p.need * ts) continue;      /* it needs its symbols */
        R.hears = (int)i;
        R.step = 0;
    }
    while(R.mode == R_RX && R.hears >= 0) {
        const radio_packet_t &p = air[R.hears];
        double ts = sym_ns(p.sf, p.khz);
        ns_t at = R.step == 0 ? std::max(p.start, R.since) + (ns_t)(p.need * ts)
                : R.step == 1 ? p.start + (ns_t)((p.preamble + 12.25) * ts) : p.start + radio_airtime(p);
        if(at > t) break;
        if(R.step == 2) {
            for(size_t k = 0; k < p.data.size(); k++) R.ram[(uint8_t)(R.rx_base + k)] = (uint8_t)p.data[k];
            R.rx_len = (uint8_t)p.data.size();
            board_radio.heard++;
            R.hears = -1;
            R.since = at;
            irq_raise(I_RX, at);
            break;
        }
        irq_raise(R.step++ ? I_HEADER : I_PREAMBLE, at);
    }
}

/* when the next thing can happen in there */
static ns_t radio_next(ns_t t)
{
    if(R.mode == R_TX || R.mode == R_CAD) return R.until;
    if(R.mode != R_RX) return NEVER;
    auto &air = board_radio.air;
    ns_t at = NEVER;
    for(size_t i = R.hears < 0 ? R.gone : R.hears; i < air.size(); i++) {
        const radio_packet_t &p = air[i];
        double ts = sym_ns(p.sf, p.khz);
        if(R.hears >= 0 && R.step) return p.start + (R.step == 1 ? (ns_t)((p.preamble + 12.25) * ts) : radio_airtime(p));
        ns_t seen = std::max(p.start, R.since) + (ns_t)(p.need * ts) + 1;
        if(seen >= t) at = std::min(at, seen);
        if(p.start > t) break;
    }
    return at;
}

/* as it comes out of a reset */
static void defaults(ns_t t)
{
    go(R_RC, t);
    R.irq = R.irq_mask = R.dio_mask = 0;
    dio_update(t);
    memset(R.regs, 0, sizeof R.regs);
    memcpy(R.regs + 0x0320, "SX1261 V2D 2D02", 16);
    R.regs[0x0740] = 0x14; R.regs[0x0741] = 0x24;
    R.regs[0x08E7] = 0x38; R.regs[0x08AC] = 0x94; R.regs[0x0889] = 4;
    R.type = 0; R.fallback = 0x20; R.tcxo = 0; R.mhz = R.khz = 0; R.sf = R.len = R.ldro = 0; R.cr = 5;
    R.fresh = R.slow = R.missed = false;
}
static void radio_reset(bool low, ns_t t)
{
    if(low) {
        board_radio.resets++;
        go(R_OFF, t);
        R.cold = true;
        R.irq = R.irq_mask = R.dio_mask = 0;
        dio_update(t);
        return;
    }
    defaults(t);
    R.nonsense = nonsense_after ? nonsense_after--, false : nonsense_n ? nonsense_n--, true : false;
    R.busy_to = R.nonsense ? t : t + MS(3.5);
}

int digitalRead(uint8_t pin)
{
    ns_t now = tick(100);
    if(pin == PIN_BUSY) return !no_radio && (R.mode == R_OFF || R.mode == R_SLEEP || R.mode == R_HUNG || R.slow || now < R.busy_to);
    if(pin == PIN_DIO1) return R.dio1;
    return is_output[pin] ? level[pin] : HIGH;
}

static void radio_select(ns_t t)
{
    R.in.clear();
    if(R.mode == R_SLEEP) {
        go(R_RC, t);
        R.busy_to = t + (R.cold ? MS(3.5) : US(340));
        R.regs[0x08AC] = 0x94;                  /* the receive gain is lost in sleep */
    }
}
/* one byte in, and the one that comes out at the same time */
static uint8_t radio_clock(uint8_t mosi, ns_t t)
{
    if(R.mode == R_OFF || R.mode == R_HUNG || t < R.busy_to) { R.in.clear(); return 0xFF; }
    static const uint8_t MODE[] = { 0, 0, 0x20, 0x30, 0x50, 0x60, 0x50, 0 };
    uint8_t status = MODE[R.mode] | 2, a[4] = {};
    if(R.nonsense) return 0x2A;
    if(R.slow) { R.missed = true; return status; }
    size_t k = R.in.size();
    R.in.push_back(mosi);
    if(restart_op && k == 0 && mosi == restart_op) { restart_op = 0; board_radio.restarts++; defaults(t); }
    const std::vector<uint8_t> &c = R.in;
    switch(c[0]) {
        case 0x1D: return k < 4 ? status : R.regs[(uint16_t)((c[1] << 8 | c[2]) + k - 4)];
        case 0x1E: return k < 3 ? status : R.ram[(uint8_t)(c[1] + k - 3)];
        case 0x11: a[0] = R.type; break;
        case 0x12: a[0] = R.irq >> 8; a[1] = (uint8_t)R.irq; break;
        case 0x13: a[0] = R.rx_len; a[1] = R.rx_base; break;
        case 0x14: a[0] = 180; a[1] = (uint8_t)board_radio.snr; a[2] = 180; break;
        case 0x15: a[0] = 220; break;           /* -110 dBm */
        case 0x17: break;                       /* no errors */
        default: return status;
    }
    return k < 2 ? status : k < 6 ? a[k - 2] : 0;
}
/* how many bytes must follow (datasheet, chapter 13), with the status and at least one byte
 * of data where there are any; -1 = it knows no such command */
static int radio_params(uint8_t op)
{
    switch(op) {
        case 0xC1: case 0xC5: return 0;
        case 0x80: case 0x84: case 0x89: case 0x8A: case 0x93: case 0x96: case 0x9D: case 0x9F: case 0xA0: case 0xC0: return 1;
        case 0x02: case 0x07: case 0x0E: case 0x11: case 0x15: case 0x8E: case 0x8F: case 0x98: return 2;
        case 0x0D: case 0x12: case 0x13: case 0x17: case 0x1E: case 0x82: case 0x83: return 3;
        case 0x14: case 0x1D: case 0x86: case 0x8B: case 0x95: case 0x97: return 4;
        case 0x00: case 0x8C: case 0x94: return 6;
        case 0x10: case 0x88: return 7;
        case 0x08: return 8;
        default: return -1;
    }
}
static void radio_deselect(ns_t t)              /* the command is complete */
{
    std::vector<uint8_t> c;
    c.swap(R.in);
    if(R.missed) R.slow = R.missed = false;
    if(c.empty()) return;
    size_t n = c.size();
    if(hang_op && c[0] == hang_op) { hang_op = 0; hang(t); return; }
    int need = radio_params(c[0]);
    if(need < 0) { hang(t); return; }
    /* What it does if some are missing is not documented. On the device, a buffer base without its
     * addresses sent every frame from the wrong place. So here it takes what came there before. */
    if(n < 1u + need) { board_radio.cut++; board_radio.cut_op = c[0]; }
    for(size_t k = 0; k < sizeof R.cmd; k++) if(k < n) R.cmd[k] = c[k]; else c.push_back(R.cmd[k]);
    ns_t busy = US(1), start = R.mode == R_RC ? R.tcxo : 0;
    switch(c[0]) {
        case 0x80: busy = US(30) + (c[1] & 1 ? start : 0); go(c[1] & 1 ? R_XOSC : R_RC, t); break;
        case 0x82: busy = US(80) + start; go(R_RX, t); R.since = t + busy; break;
        case 0x83: {
            radio_packet_t p = { t, R.mhz, R.sf, R.khz, R.preamble, "", 6, R.cr, sync_word(), R.ldro, !(R.regs[0x0889] & 4) };
            for(int k = 0; k < R.len; k++) p.data += (char)R.ram[(uint8_t)(R.tx_base + k)];
            busy = US(100) + start;
            bool lora = R.type == 1 && R.sf;
            board_radio.wild.fsk += !lora;
            board_radio.wild.band += lora && (R.mhz - R.khz / 2000 < 902 || R.mhz + R.khz / 2000 > 928);
            board_radio.wild.old += !R.fresh;
            board_radio.wild.other += R.fresh && (R.tx_base != R.wrote || R.len != R.wrote_n);
            R.fresh = false;
            go(R_TX, t);
            R.until = t + busy + (lora ? radio_airtime(p) : MS((R.len + 10) * 8 / 4.8));
            if(lora) board_radio.sent.push_back(p);
            break; }
        case 0xC5:
            if(R.type != 1) break;              /* there is no such check in FSK mode */
            busy = US(80) + start; go(R_CAD, t); R.until = t + busy + (ns_t)(2.5 * sym_ns(R.sf, R.khz)); break;
        case 0x84: go(R_SLEEP, t); R.cold = !(c[1] & 4); board_radio.naps++; break;
        case 0x89: busy = MS(3.5); break;
        case 0x98: busy = MS(4); break;
        case 0x97: R.tcxo = (ns_t)((c[2] << 16 | c[3] << 8 | c[4]) * 15625.0); break;
        case 0x86: R.mhz = (float)((double)((uint32_t)c[1] << 24 | c[2] << 16 | c[3] << 8 | c[4]) * 32 / (1 << 25)); break;
        case 0x8A: R.type = c[1]; break;
        case 0x8B: {
            static const float KHZ[] = { 7.8f, 15.6f, 31.25f, 62.5f, 125, 250, 500, 0, 10.4f, 20.8f, 41.7f };
            if(R.type != 1) break;              /* other settings in FSK mode */
            R.sf = c[1] < 13 ? c[1] : 12; R.khz = c[2] < 11 && KHZ[c[2]] ? KHZ[c[2]] : 125;
            R.cr = 4 + c[3]; R.ldro = c[4] & 1;
            break; }
        case 0x8C: R.preamble = c[1] << 8 | c[2]; R.len = c[R.type == 1 ? 4 : 7]; break;
        case 0x8F:
            R.tx_base = c[1]; R.rx_base = c[2];
            if(slow_next && R.irq_mask & I_TX) { slow_next = false; R.slow = true; board_radio.hangs++; }
            break;
        case 0x93: R.fallback = c[1]; break;
        case 0x08: R.irq_mask = c[1] << 8 | c[2]; R.dio_mask = c[3] << 8 | c[4]; dio_update(t); break;
        case 0x02: R.irq &= ~(c[1] << 8 | c[2]); dio_update(t); break;
        case 0x0D:
            if(n > 3 + 16) { hang(t); return; } /* a long write runs through registers nobody knows */
            for(size_t k = 3; k < n; k++) R.regs[(uint16_t)((c[1] << 8 | c[2]) + k - 3)] = c[k];
            break;
        case 0x0E:
            for(size_t k = 2; k < n; k++) R.ram[(uint8_t)(c[1] + k - 2)] = c[k];
            R.fresh = true; R.wrote = c[1]; R.wrote_n = n - 2;
            break;
        default: break;                         /* it changes nothing in here */
    }
    R.busy_to = t + busy;
}
