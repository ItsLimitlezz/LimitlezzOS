/* What the radio driver and RadioLib use of the Arduino core and ESP-IDF, played by
 * the simulated board in board.cpp. The other system headers they include only
 * point here (run.sh makes them). */
#pragma once
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>

/* ---- Arduino ---- */
#define LOW     0
#define HIGH    1
#define INPUT   1
#define OUTPUT  3
#define RISING  1
#define FALLING 2
#define PROGMEM
#define PGM_P   const char *
#define F(s)    reinterpret_cast<const __FlashStringHelper *>(s)
#define pgm_read_byte(p)  (*(const uint8_t *)(p))
#define pgm_read_dword(p) (*(const uint32_t *)(p))
#define digitalPinToInterrupt(p) (p)
#define DEC 10
#define HEX 16
#define OCT 8
#define BIN 2
class __FlashStringHelper;

void     pinMode(uint8_t pin, uint8_t mode);
void     digitalWrite(uint8_t pin, uint8_t v);
int      digitalRead(uint8_t pin);
void     attachInterrupt(uint8_t pin, void (*fn)(void), int mode);
inline void detachInterrupt(uint8_t) {}
uint32_t millis(void);
uint32_t micros(void);
void     delay(uint32_t ms);
void     delayMicroseconds(uint32_t us);
void     yield(void);
inline unsigned long pulseIn(uint8_t, uint8_t, unsigned long = 0) { return 0; }
inline void   ledcAttachPin(uint8_t, uint8_t) {}
inline void   ledcDetachPin(uint8_t) {}
inline void   ledcWrite(uint8_t, uint32_t) {}
inline double ledcWriteTone(uint8_t, double) { return 0; }
inline long   random(long n) { return n ? rand() % n : 0; }
inline void   randomSeed(unsigned long) {}

class String : public std::string {
public:
    using std::string::string;
    String() {}
    String(const std::string &s) : std::string(s) {}
};

class Print {
public:
    virtual ~Print() {}
    virtual size_t write(uint8_t) { return 1; }
};
struct SerialPort {
    int printf(const char *, ...);
    void println(const char * = "") {}
    int available(void) { return 0; }
};
extern SerialPort Serial;

/* ---- SPI ---- */
#define MSBFIRST  1
#define SPI_MODE0 0
class SPISettings {
public:
    SPISettings(uint32_t hz = 1000000, uint8_t = MSBFIRST, uint8_t = SPI_MODE0) : _clock(hz) {}
    uint32_t _clock;
};
class SPIClass {
public:
    void    begin(int = -1, int = -1, int = -1, int = -1) {}
    void    end(void);
    void    beginTransaction(SPISettings s);
    void    endTransaction(void);
    uint8_t transfer(uint8_t b);
    void    transferBytes(const uint8_t *out, uint8_t *in, uint32_t n);
};
extern SPIClass SPI;

/* bytes are on the wire now? */
struct board_spi_regs_t { struct { uint32_t usr; } cmd; };
board_spi_regs_t board_spi_regs(void);
#define GPSPI2 board_spi_regs()

/* ---- FreeRTOS ---- */
typedef struct Task *TaskHandle_t;
typedef int      BaseType_t;
typedef unsigned UBaseType_t;
typedef uint32_t TickType_t;
typedef int      portMUX_TYPE;
#define pdTRUE  1
#define pdPASS  1
#define pdFALSE 0
#define portMAX_DELAY    0xFFFFFFFFu
#define pdMS_TO_TICKS(x) (x)
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(m) (void)(m)
#define portEXIT_CRITICAL(m)  (void)(m)
#define taskENTER_CRITICAL(m) (void)(m)
#define taskEXIT_CRITICAL(m)  (void)(m)
#define portYIELD_FROM_ISR(...) (void)0
BaseType_t   xTaskCreatePinnedToCore(void (*fn)(void *), const char *name, uint32_t stack, void *arg, int prio, TaskHandle_t *out, int core);
TaskHandle_t xTaskGetCurrentTaskHandle(void);
UBaseType_t  uxTaskPriorityGet(TaskHandle_t t);
void         vTaskPrioritySet(TaskHandle_t t, UBaseType_t prio);
uint32_t     ulTaskNotifyTake(BaseType_t clear, TickType_t ms);
void         xTaskNotifyGive(TaskHandle_t t);
void         vTaskNotifyGiveFromISR(TaskHandle_t t, BaseType_t *woken);
inline void     vTaskDelay(TickType_t ms) { delay(ms); }
inline uint32_t uxTaskGetStackHighWaterMark(TaskHandle_t) { return 1000; }

/* ---- the rest of ESP-IDF and libraries ---- */
#define ESP_IDF_VERSION_VAL(a, b, c) ((a) << 16 | (b) << 8 | (c))
#define ESP_IDF_VERSION ESP_IDF_VERSION_VAL(4, 4, 7)
#define IRAM_ATTR
#define ICACHE_RAM_ATTR
#define MALLOC_CAP_SPIRAM 0
#define MALLOC_CAP_8BIT   0
inline void    *heap_caps_calloc(size_t n, size_t size, uint32_t) { return calloc(n, size); }
inline uint32_t esp_random(void) { return (uint32_t)rand() * 2654435761u; }
inline void     esp_fill_random(void *p, size_t n) { while(n--) ((uint8_t *)p)[n] = (uint8_t)esp_random(); }

extern struct board_learned_t { uint8_t data[256]; size_t n; } board_learned;
class Preferences {                      /* empty, but for what the hopper has learned */
public:
    bool   begin(const char *, bool = false) { return true; }
    void   end(void) {}
    size_t getBytes(const char *key, void *to, size_t most)
    {
        if(strcmp(key, "learn2") || board_learned.n > most) return 0;       /* the real one refuses as well */
        memcpy(to, board_learned.data, board_learned.n);
        return board_learned.n;
    }
    size_t putBytes(const char *key, const void *from, size_t n)
    {
        if(!strcmp(key, "learn2") && n <= sizeof board_learned.data) memcpy(board_learned.data, from, board_learned.n = n);
        return n;
    }
};
void board_sign(uint8_t sig[64], const uint8_t *pub, const void *msg, size_t n, int ms);      /* takes so long; keys.cpp */
class Ed25519 {
public:
    static void sign(uint8_t s[64], const uint8_t *, const uint8_t *pub, const void *m, size_t n) { board_sign(s, pub, m, n, 58); }
    static bool verify(const uint8_t *s, const uint8_t *pub, const void *m, size_t n) { uint8_t t[64]; board_sign(t, pub, m, n, 97); return !memcmp(s, t, 64); }
    static void derivePublicKey(uint8_t pub[32], const uint8_t prv[32]) { memcpy(pub, prv, 32); }
    static void generatePrivateKey(uint8_t prv[32]) { memset(prv, 5, 32); }
};
