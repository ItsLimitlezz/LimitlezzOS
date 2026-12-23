/* The firmware's own card driver, src/sd_bus.cpp, as it is, with what it expects around
 * it. It starts the card with bus_test.cpp's copy of SD.begin(). See run.sh. */
#define LZ_TARGET_TDECK
#include "sim.h"
#include "SPI.h"
#include "sd_diskio.h"
extern "C" {
#include "fat.h"
}
bool sd_begin(uint32_t hz);
void sd_end(void);
static struct {
    bool begin(int, SPIClass &, uint32_t hz) { return sd_begin(hz); }
    void end(void) { sd_end(); }
} SD;
static uint8_t g_flash_mhz;                  /* the speed kept for the next start, 0 = none */
struct Preferences {
    bool   begin(const char *, bool) { return true; }
    void   end(void) {}
    int    getUChar(const char *, int d) { return g_flash_mhz ? g_flash_mhz : d; }
    size_t putUChar(const char *, uint8_t v) { g_flash_mhz = v; return 1; }
};
static uint32_t esp_random(void) { return (uint32_t)rand(); }
static void heap_caps_free(void *p) { free(p); }

#include "sd_bus.cpp"

extern "C" {
void lz_wdt_feed(void) {}
void lz_svc_card_drill(void) {}
void lz_dbg_log(uint32_t, const char *, const char *fmt, ...) { if(!g_verbose) return; va_list a; va_start(a, fmt); printf("  log %.3f s: ", now_ns() / 1e9); vprintf(fmt, a); puts(""); va_end(a); }
}
void card_print(const char *indent)
{
    printf("%scard: %u MHz, %u sectors read, at most %u us at a time; %u written, at most %u us; %u errors, %u sent again; waited %u us for the bus\n", indent,
           g_mhz, g_rd.sectors, g_rd.max_hold_us, g_wr.sectors, g_wr.max_hold_us, g_rd.errors + g_wr.errors, g_ws.resent, g_max_wait_us);
}
