/**
 * T-Deck device debug (debug_device_tdeck.cpp).
 *
 * - Crash breadcrumbs: every logged trace line is tapped into a ring in RTC
 *   NOINIT memory, so the last run's events survive a reset and `dbg last`
 *   can show what happened before a panic / watchdog / brownout.
 * - Reset reason: mapped from esp_reset_reason() and logged at boot; the
 *   "previous run ended by X" hint is logged for the fatal reasons.
 * - FPS / heap hooks for the HUD: lz_dbg_frame_done() counts frames,
 *   lz_dbg_fps() returns frames of the last full second,
 *   lz_dbg_free_heap_kb() the internal heap.
 * - Slow-loop + memory checks: lz_dbg_device_tick() runs once per loop()
 *   iteration; logs slow loops (rate limited), periodic heap levels and a
 *   low-heap warning.
 */
#ifdef LZ_TARGET_TDECK

#include <Arduino.h>
#include <esp_attr.h>
#include <esp_system.h>
#include <esp_heap_caps.h>
#include <string.h>
#include "services/debug_trace.h"

#define BC_MAGIC    0x4C5A4442u   /* "LZDB" */
#define BC_LINES    16
#define BC_LINE_MAX 96

/* ---- breadcrumbs (survive reset in RTC memory) ---- */
RTC_NOINIT_ATTR static struct {
    uint32_t magic;
    uint32_t head;      /* next write slot */
    uint32_t count;     /* lines kept (max BC_LINES) */
    char line[BC_LINES][BC_LINE_MAX];
} g_bc;

/* previous run's breadcrumbs, copied out at boot (oldest first) */
static char g_last[BC_LINES][BC_LINE_MAX];
static int  g_last_n;

static void bc_tap(const char *line)
{
    /* RTC memory can hold garbage after a brownout: only trust it if the
     * magic matches AND head/count are sane; otherwise start empty */
    if(g_bc.magic != BC_MAGIC || g_bc.head >= BC_LINES ||
       g_bc.count < 1 || g_bc.count > BC_LINES) {
        g_bc.magic = BC_MAGIC;
        g_bc.head = 0;
        g_bc.count = 0;
    }
    strncpy(g_bc.line[g_bc.head], line, BC_LINE_MAX - 1);
    g_bc.line[g_bc.head][BC_LINE_MAX - 1] = 0;
    g_bc.head = (g_bc.head + 1) % BC_LINES;
    if(g_bc.count < BC_LINES) g_bc.count++;
}

extern "C" void lz_dbg_device_begin(void)
{
    const char *name = "unknown";
    switch(esp_reset_reason()) {
        case ESP_RST_POWERON:    name = "poweron";   break;
        case ESP_RST_EXT:        name = "external";  break;
        case ESP_RST_SW:         name = "software";  break;
        case ESP_RST_PANIC:      name = "panic";     break;
        case ESP_RST_INT_WDT:    name = "int_wdt";   break;
        case ESP_RST_TASK_WDT:   name = "task_wdt";  break;
        case ESP_RST_WDT:        name = "wdt";       break;
        case ESP_RST_DEEPSLEEP:  name = "deepsleep"; break;
        case ESP_RST_BROWNOUT:   name = "brownout";  break;
        case ESP_RST_SDIO:       name = "sdio";      break;
        default: break;                                 /* ESP_RST_UNKNOWN etc. */
    }

    /* keep the previous run's breadcrumbs for `dbg last` (oldest first).
     * RTC memory can hold garbage after a brownout: only trust it if the magic
     * matches AND head < BC_LINES AND count is 1..BC_LINES; else treat as empty.
     * The oldest line is at (head + BC_LINES - count) % BC_LINES, and bytes may
     * be non-printable after a brownout: replace them with '?'. */
    if(g_bc.magic == BC_MAGIC && g_bc.head < BC_LINES &&
       g_bc.count >= 1 && g_bc.count <= BC_LINES) {
        uint32_t oldest = (g_bc.head + BC_LINES - g_bc.count) % BC_LINES;
        for(int i = 0; i < (int)g_bc.count; i++) {
            const char *src = g_bc.line[(oldest + i) % BC_LINES];
            for(int j = 0; j < BC_LINE_MAX - 1 && src[j]; j++)
                g_last[i][j] = ((unsigned char)src[j] < 32 || (unsigned char)src[j] > 126) ? '?' : src[j];
            g_last[i][BC_LINE_MAX - 1] = 0;
        }
        g_last_n = (int)g_bc.count;
    } else {
        g_last_n = 0;
    }

    g_bc.magic = BC_MAGIC;
    g_bc.head = 0;
    g_bc.count = 0;
    lz_dbg_set_tap(bc_tap);

    lz_dbg_log(LZ_DBG_SYS, NULL, "reset reason: %s", name);
    if(!strcmp(name, "panic") || !strcmp(name, "int_wdt") ||
       !strcmp(name, "task_wdt") || !strcmp(name, "wdt") ||
       !strcmp(name, "brownout")) {
        lz_dbg_log(LZ_DBG_ERR, NULL, "previous run ended by %s - run 'dbg last'", name);
    }
}

extern "C" void lz_dbg_crash_dump(void)
{
    if(g_last_n == 0) {
        lz_dbg_raw("no breadcrumbs from the last run");
        return;
    }
    char buf[LZ_DBG_LINE_MAX];
    snprintf(buf, sizeof buf, "events before the last reset (%d):", g_last_n);
    lz_dbg_raw(buf);
    for(int i = 0; i < g_last_n; i++) lz_dbg_raw(g_last[i]);
}

/* ---- fps / heap hooks for the HUD ---- */
static uint32_t g_fps_frames;      /* frames since window start */
static uint32_t g_fps_win_start;   /* window start (ms) */
static uint32_t g_fps_last_frame;  /* millis() of the most recent frame */
static int      g_fps_last;        /* frames of the last full second */

extern "C" void lz_dbg_frame_done(void)
{
    uint32_t now = millis();
    if(!g_fps_win_start) g_fps_win_start = now;
    if(now - g_fps_last_frame > 1000) {         /* first frame after a still screen: count afresh */
        g_fps_last = 1;
        g_fps_frames = 0;
        g_fps_win_start = now;
    } else if(now - g_fps_win_start >= 1000) {
        g_fps_last = (int)g_fps_frames;
        g_fps_frames = 0;
        g_fps_win_start = now;
    }
    g_fps_frames++;
    g_fps_last_frame = now;
}

extern "C" int lz_dbg_fps(void)
{
    /* the screen went idle: no frame for more than 1.5 s -> report 0 */
    if(g_fps_last_frame && millis() - g_fps_last_frame > 1500) return 0;
    return g_fps_last;
}

extern "C" int lz_dbg_free_heap_kb(void)
{
    return (int)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024);
}

/* ---- per-loop checks (called once per loop() iteration) ---- */
extern "C" void lz_dbg_device_tick(uint32_t loop_ms, uint32_t svc_ms, uint32_t lvgl_ms)
{
    static uint32_t last_slow_ms;
    static uint32_t last_mem_ms;
    static uint32_t last_low_ms;
    static bool ever_slow = false;      /* let the first slow loop log fire */
    static bool ever_low = false;       /* let the first low-heap log fire  */
    static uint32_t last_heap_ms;       /* free heap is sampled at most 1x/s */
    static unsigned free_k;
    uint32_t now = millis();

    /* slow loop: at most one log per second, but the very first one always logs */
    if(loop_ms > 200 && (!ever_slow || now - last_slow_ms >= 1000)) {
        last_slow_ms = now;
        ever_slow = true;
        lz_dbg_log(LZ_DBG_PERF, NULL, "slow loop %ums (svc %u, lvgl %u)",
                   (unsigned)loop_ms, (unsigned)svc_ms, (unsigned)lvgl_ms);
    }

    /* free heap: sample at most once per second, not on every loop() */
    if(!last_heap_ms || now - last_heap_ms >= 1000) {
        last_heap_ms = now;
        free_k = (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024);
    }

    /* heap levels every 10 s (only when the MEM category is on) */
    if(now - last_mem_ms >= 10000 && lz_dbg_on(LZ_DBG_MEM)) {
        last_mem_ms = now;
        lz_dbg_log(LZ_DBG_MEM, NULL, "heap %uK free, min %uK, psram %uK free",
                   (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                   (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024),
                   (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    }

    /* low internal heap: always logged, at most once a minute, but the very
     * first check always logs so it can fire during the first minute */
    if(free_k < 20 && (!ever_low || now - last_low_ms >= 60000)) {
        last_low_ms = now;
        ever_low = true;
        lz_dbg_log(LZ_DBG_ERR, NULL, "low heap: %uK free", free_k);
    }
}

#endif /* LZ_TARGET_TDECK */
