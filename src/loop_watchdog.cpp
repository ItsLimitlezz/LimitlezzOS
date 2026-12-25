/**
 * The task watchdog of ESP-IDF only covers the idle task of core 0, so a loop()
 * that never returns froze the device until someone pulled the power. Here
 * loop() is watched as well. The timeout is shared with the idle task.
 *
 * Not taken for a hang: a slow or failing SD card (sd_bus.cpp feeds) and console
 * commands (paused). Downloads have a task of their own.
 *
 * That task uses the card too, and loop() waits for it: 10 s in FatFs, without a
 * limit in the file system above. So its progress with the card counts for a waiting
 * loop() as well, for LEND_MAX_MS. If neither gets on, it is a deadlock.
 */
#ifdef LZ_TARGET_TDECK

#include <Arduino.h>
#include <esp_attr.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <string.h>
#include "loop_watchdog.h"
#include "services/debug_trace.h"

#define AT_MAGIC 0x4C5A5744u

#define LEND_AFTER_MS  3000         /* loop() has been silent for this long */
#define LEND_EVERY_MS  1000
#define LEND_MAX_MS   60000         /* reading the whole FAT of a large card can take 30 s */

RTC_NOINIT_ATTR static struct { uint32_t magic; char where[16]; } g_at;     /* survives the restart */
static TaskHandle_t g_loop_task;
static int g_paused;
static bool g_test_hang;
static portMUX_TYPE g_mux = portMUX_INITIALIZER_UNLOCKED;   /* g_paused, g_own_ms and loop()'s place on the list */
static uint32_t g_own_ms;           /* loop() itself was heard */

void lz_wdt_start(void)
{
    esp_reset_reason_t why = esp_reset_reason();
    if((why == ESP_RST_TASK_WDT || why == ESP_RST_INT_WDT || why == ESP_RST_WDT || why == ESP_RST_PANIC) &&
       g_at.magic == AT_MAGIC) {
        g_at.where[sizeof g_at.where - 1] = 0;
        for(char *p = g_at.where; *p; p++) if(*p < 32 || *p > 126) *p = '?';
        lz_dbg_log(LZ_DBG_ERR, NULL, "%s, loop() was in: %s",
                   why == ESP_RST_PANIC ? "crashed" : "watchdog restart", g_at.where);
    }
    g_at.magic = AT_MAGIC;
    lz_wdt_at("start");
    bool ok = esp_task_wdt_init(LZ_WDT_SECONDS, true) == ESP_OK && esp_task_wdt_add(NULL) == ESP_OK;
    g_own_ms = millis();
    if(ok) g_loop_task = xTaskGetCurrentTaskHandle();
    lz_dbg_log(ok ? LZ_DBG_SYS : LZ_DBG_ERR, NULL, ok ? "watchdog on, %d s" : "watchdog failed (%d s)", LZ_WDT_SECONDS);
}

static void feed_own(void)
{
    portENTER_CRITICAL(&g_mux);
    g_own_ms = millis();
    /* not on the list: there was no memory to put it back */
    if(!g_paused && esp_task_wdt_reset() != ESP_OK) esp_task_wdt_add(NULL);
    portEXIT_CRITICAL(&g_mux);
}

/* From the other task that uses the card. Only a task itself can report to the
 * watchdog, but anyone can take it off the list and put it back, which counts as one. */
static void feed_for_loop(void)
{
    static uint32_t last_ms;
    portENTER_CRITICAL(&g_mux);
    uint32_t now = millis(), silent = now - g_own_ms;
    bool due = now - last_ms >= LEND_EVERY_MS;
    if(due) last_ms = now;
    if(due && !g_paused && silent >= LEND_AFTER_MS && silent < LEND_MAX_MS) {
        esp_task_wdt_delete(g_loop_task);
        esp_task_wdt_add(g_loop_task);
    }
    portEXIT_CRITICAL(&g_mux);
    if(due) vTaskDelay(2);          /* core 0's idle task is on the list too and needs a turn */
}

void lz_wdt_feed(void)
{
    if(!g_loop_task) return;
    if(xTaskGetCurrentTaskHandle() == g_loop_task) feed_own();
    else feed_for_loop();
}

void lz_wdt_at(const char *where)
{
    strncpy(g_at.where, where, sizeof g_at.where - 1);
    lz_wdt_feed();
    if(g_test_hang && !g_paused) {
        strncpy(g_at.where, "test hang", sizeof g_at.where - 1);
        for(;;) delay(10);
    }
}

void lz_wdt_test_hang(void) { g_test_hang = true; }

void lz_wdt_pause(bool on)
{
    if(!g_loop_task || xTaskGetCurrentTaskHandle() != g_loop_task) return;
    portENTER_CRITICAL(&g_mux);
    if(on) {
        if(g_paused++ == 0) esp_task_wdt_delete(NULL);
    } else if(g_paused > 0 && --g_paused == 0) {
        g_own_ms = millis();
        esp_task_wdt_add(NULL);
    }
    portEXIT_CRITICAL(&g_mux);
}

#endif /* LZ_TARGET_TDECK */
