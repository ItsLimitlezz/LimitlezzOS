#pragma once
/* The T-Deck's shared SPI bus on a PC, in virtual time: two cores, FreeRTOS tasks
 * with priorities, the one bus lock, and the display, the radio and the SD card
 * behind real select pins. Just enough of Arduino and ESP-IDF to compile the
 * firmware's own code, RadioLib and the SD library against it. See bus_test.cpp. */
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <math.h>
#include <functional>
#include <string>
#include <vector>

/* ---- FreeRTOS, esp_timer ---- */
typedef int BaseType_t;
typedef unsigned UBaseType_t;
typedef uint32_t TickType_t;
enum { pdFALSE = 0, pdTRUE = 1, pdPASS = 1 };
#define portMAX_DELAY 0xffffffffu
#define portTICK_PERIOD_MS 1
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
struct Obj; struct Task;
typedef Obj *SemaphoreHandle_t, *QueueHandle_t;
typedef Task *TaskHandle_t;
struct StaticQueue_t {};
SemaphoreHandle_t xSemaphoreCreateMutex(void);
SemaphoreHandle_t xSemaphoreCreateBinary(void);
int  xSemaphoreTake(SemaphoreHandle_t, TickType_t);
int  xSemaphoreGive(SemaphoreHandle_t);
void vSemaphoreDelete(SemaphoreHandle_t);
QueueHandle_t xQueueCreateStatic(int n, size_t size, uint8_t *mem, StaticQueue_t *q);
int  xQueueSend(QueueHandle_t, const void *, TickType_t);
int  xQueueReceive(QueueHandle_t, void *, TickType_t);
int  xTaskCreatePinnedToCore(void (*f)(void *), const char *name, int stack, void *arg, int prio, TaskHandle_t *h, int core);
void xTaskNotifyGive(TaskHandle_t);
uint32_t ulTaskNotifyTake(int clear, TickType_t);
TaskHandle_t xTaskGetCurrentTaskHandle(void);
UBaseType_t uxTaskPriorityGet(TaskHandle_t);
void vTaskPrioritySet(TaskHandle_t, UBaseType_t);
int  uxTaskGetStackHighWaterMark(TaskHandle_t);
void vTaskDelay(TickType_t);

typedef int esp_err_t;
enum { ESP_OK = 0, ESP_FAIL = -1, ESP_ERR_INVALID_STATE = 0x103 };
enum { ESP_TIMER_TASK };
typedef struct { void (*callback)(void *); void *arg; int dispatch_method; const char *name; bool skip_unhandled_events; } esp_timer_create_args_t;
typedef struct Timer *esp_timer_handle_t;
esp_err_t esp_timer_create(const esp_timer_create_args_t *, esp_timer_handle_t *);
esp_err_t esp_timer_start_once(esp_timer_handle_t, uint64_t us);
esp_err_t esp_timer_stop(esp_timer_handle_t);

/* ---- Arduino ---- */
#define ARDUINO_ARCH_ESP32 1
#define IRAM_ATTR
#define ICACHE_RAM_ATTR
#define PROGMEM
#define PGM_P const char *
#define ESP_IDF_VERSION_VAL(a, b, c) ((a) << 16 | (b) << 8 | (c))
#define ESP_IDF_VERSION ESP_IDF_VERSION_VAL(4, 4, 7)
#define WORD_ALIGNED_ATTR __attribute__((aligned(4)))
#define F(s) (s)
#define pgm_read_byte(p)  (*(const uint8_t *)(p))
#define pgm_read_word(p)  (*(const uint16_t *)(p))
#define pgm_read_dword(p) (*(const uint32_t *)(p))
enum { DEC = 10, HEX = 16, OCT = 8, BIN = 2 };
enum { LOW = 0, HIGH = 1, INPUT = 1, OUTPUT = 3, INPUT_PULLUP = 5, RISING = 1, FALLING = 2, CHANGE = 3 };
#define SPI_HAS_TRANSACTION
#define LSBFIRST 0
#define MSBFIRST 1
enum { SS = 34, MOSI = 35, MISO = 37, SCK = 36 };
#define CONFIG_IDF_TARGET_ESP32S3 1
typedef bool boolean;
typedef uint8_t byte;
class __FlashStringHelper;
class String : public std::string { public: String(const char *s = "") : std::string(s) {} };
uint32_t micros(void);
uint32_t millis(void);
void delay(uint32_t ms);
void delayMicroseconds(uint32_t us);
void yield(void);
void pinMode(uint8_t pin, uint8_t mode);
extern "C" void digitalWrite(uint8_t pin, uint8_t v);
int  digitalRead(uint8_t pin);
#define digitalPinToInterrupt(p) (p)
void attachInterrupt(uint8_t pin, void (*)(void), int mode);
void detachInterrupt(uint8_t pin);
inline unsigned long pulseIn(uint8_t, uint8_t, unsigned long) { return 0; }
inline void ledcAttachPin(uint8_t, uint8_t) {}
inline void ledcDetachPin(uint8_t) {}
inline double ledcWriteTone(uint8_t, double) { return 0; }
inline void ledcWrite(uint8_t, uint32_t) {}
void noInterrupts(void);                     /* no other task on this core until interrupts() */
void interrupts(void);
inline long random(long a, long b) { return a + rand() % (b - a); }
inline long random(long a) { return rand() % a; }
extern int g_verbose;
struct SerialT {
    template<class... A> void printf(const char *f, A... a) { if(g_verbose) ::printf(f, a...); }
    void println(const char *s) { printf("%s\n", s); }
    void print(const char *s) { printf("%s", s); }
    bool available(void) { return false; }
};
extern SerialT Serial;
#define ARDUHAL_LOG_LEVEL 1
#define ARDUHAL_LOG_LEVEL_ERROR 1
#define log_e(...) do { if(g_verbose > 1) { printf("    " __VA_ARGS__); puts(""); } } while(0)
#define log_w log_e
#define log_i(...) do { } while(0)
#define log_d(...) do { } while(0)
#define log_v(...) do { } while(0)
inline void *heap_caps_malloc(size_t n, int) { return malloc(n); }
inline void *heap_caps_malloc_prefer(size_t n, ...) { return malloc(n); }
inline void heap_caps_free(void *p) { free(p); }
enum { MALLOC_CAP_SPIRAM = 1, MALLOC_CAP_INTERNAL = 2, MALLOC_CAP_8BIT = 4 };

/* ---- GPIO registers ---- */
struct RegOut { int bank; bool pad; operator uint32_t() const; };          /* output bits, or the pins' real levels */
struct RegSel { int pin; void operator=(uint32_t v); operator uint32_t() const; };
struct RegSet { int bank; void operator=(uint32_t v); };                  /* sets output bits */
struct RegClr { int bank; void operator=(uint32_t v); };                  /* clears them */
struct RegOen { int bank; bool on; void operator=(uint32_t v); };         /* turns outputs on or off */
struct GpioDev {
    RegSet out_w1ts{ 0 }; struct { RegSet val; } out1_w1ts{ { 1 } };
    RegClr out_w1tc{ 0 }; struct { RegClr val; } out1_w1tc{ { 1 } };
    struct { RegOen val; } enable1_w1ts{ { 1, true } }, enable1_w1tc{ { 1, false } };
    RegOut out; struct { RegOut val; } out1;
    RegOut in;  struct { RegOut val; } in1;
    struct { RegSel val; } func_out_sel_cfg[54];
    GpioDev();
};
extern GpioDev GPIO;
typedef int gpio_num_t;
struct PinMux { int operator[](int p) const { return p; } };
inline constexpr PinMux GPIO_PIN_MUX_REG;
void PIN_INPUT_ENABLE(int pin);
void gpio_pullup_en(gpio_num_t pin);
void gpio_pullup_dis(gpio_num_t pin);
enum { SIG_IN_FUNC208_IDX = 208, SIG_GPIO_OUT_IDX = 256, GPIO_MATRIX_CONST_ONE_INPUT = 0x38, GPIO_MATRIX_CONST_ZERO_INPUT = 0x3C };
void esp_rom_gpio_connect_in_signal(uint32_t gpio, uint32_t sig, bool inv);
void esp_rom_gpio_connect_out_signal(uint32_t gpio, uint32_t sig, bool inv, bool oen_inv);
bool spi_busy(void);
struct SpiDev { struct { struct { operator bool() const { return spi_busy(); } } usr; } cmd; };
extern SpiDev GPSPI2;
struct EspT { uint32_t getCycleCount(void); };
extern EspT ESP;
inline uint32_t getCpuFrequencyMhz(void) { return 240; }
extern bool g_no_cut;                        /* a pin matrix that does not do as the guard wants */

/* ---- the simulation's own ---- */
void spend(uint64_t ns);                     /* the task works for this long */
uint64_t now_ns(void);
void at(uint64_t ns, std::function<void()>);
bool sim_main(std::function<void()> body);   /* runs body as loopTask: core 1, priority 1 */
void spi_begin_wire(const void *out, uint32_t n, uint8_t *in, uint32_t hz, bool dc, bool dma);     /* returns at once */
void spi_wait(void);
bool bus_mine(void);                         /* this task holds the bus lock */
bool bus_free(void);
void sim_error(const char *fmt, ...) __attribute__((format(printf, 1, 2)));       /* a failure of the test itself */
extern int g_sim_errors;
extern uint32_t g_flash_ns, g_wake_ns;       /* what fetching code from flash adds to a window of the display, and to waking up */

/* what must never happen on the bus, and what happens on the way there */
enum { F_TWO, F_FOREIGN, F_NOLOCK, F_OVERLAP, F_CUT, F_DEAD, F_FIGHT, F_BYTES_N,     /* bytes went where they must not */
       F_EARLY = F_BYTES_N, F_LEFT, F_N };
struct Fault { const char *what; uint32_t n; uint64_t bytes, first; std::string how; };
extern Fault g_fault[F_N];
uint32_t faults(void);                       /* of the kinds that matter */
void faults_clear(void);
void faults_print(const char *indent);

/* the bus as a text, one line per step, without times */
extern std::vector<std::string> *g_trace;

/* the radio: `real` gets every bit that is clocked while its select is low, `ideal`
 * only those meant for it. They differ = something else reached the radio. */
bool radio_ok(void);
const char *radio_state(void);               /* what is wrong, or "" */
bool radio_listens(void);                    /* the real one would hear a packet now */
uint32_t radio_heard(bool ideal), radio_sent(bool ideal), radio_bad(void), radio_frames(void);
void radio_air(bool on, float freq, uint8_t sf);        /* packets for this setting arrive now and then */
void radio_power(bool on);                   /* off: no chip answers */
void radio_hang(bool on);                    /* BUSY stays high */
void card_init(uint32_t sectors);
void card_fail(int percent);                 /* so many answers are damaged */
bool card_same(uint32_t sector, const uint8_t *data);
bool panel_dark(void);                       /* its clock or data pin is not connected */
/* The display refreshes by a clock of its own: so many ns a line, and up to `wobble` (a share of it)
 * more or less, to and fro in so many seconds. */
void panel_clock(double line_ns, double wobble = 0, double secs = 60);
double panel_lines(double ns);               /* lines it has shown until then, 340 a refresh */
double panel_when(double lines);
/* What it answers when it is asked on its data line: the first bit on top; false = nothing.
 * `first`: something else was sent since it was last asked for its line, 45h. Its TE output: -1 off, else what 35h said. */
struct Asked { uint8_t cmd; double lines; bool first; int te, tear_line; double wait_us; };
extern std::function<bool(const Asked &, uint64_t &)> g_panel_says;
extern uint32_t g_panel_asked;               /* so many questions so far, */
extern uint64_t g_panel_ns;                  /* and the display was selected so long for them */
extern uint16_t g_panel[320][240];           /* what it shows, [x][y], as RGB565 */
extern std::function<void(int x, int y, uint64_t ns)> g_on_px;       /* called for every pixel, with the time it came */
