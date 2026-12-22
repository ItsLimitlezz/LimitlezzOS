/* debug_trace: one place every part of the firmware logs debug events into.
 *
 * - Categories can be switched on/off at runtime (serial: `dbg on ui input`).
 * - Every event, enabled or not, also goes into a small RAM ring of the most
 *   recent lines, so `dbg dump` can show what happened just before a problem.
 * - Output goes to a platform "sink" (Serial on the T-Deck, stderr in the sim).
 *   No sink = ring only.
 *
 * Line format (sink and ring):  "<ms> <TAG> <message>"   e.g. "123456 KEY  enter (trackball)"
 * Portable C99: no Arduino / LVGL includes here.
 */
#ifndef LZ_DEBUG_TRACE_H
#define LZ_DEBUG_TRACE_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* categories (bit mask) */
enum {
    LZ_DBG_UI    = 1u << 0,   /* screen changes, rebuilds, focus moves          tag "UI  " */
    LZ_DBG_INPUT = 1u << 1,   /* keys, trackball, touch press/release + hit     tag "KEY " / "TCH " */
    LZ_DBG_RADIO = 1u << 2,   /* packets in/out, acks, timeouts, retunes        tag "RF  " */
    LZ_DBG_PERF  = 1u << 3,   /* slow loops, rebuild/flush times, fps           tag "PERF" */
    LZ_DBG_MEM   = 1u << 4,   /* heap / psram levels and low-water warnings     tag "MEM " */
    LZ_DBG_ERR   = 1u << 5,   /* failed checks, unexpected states (always on)   tag "ERR " */
    LZ_DBG_SYS   = 1u << 6,   /* boot, reset reason, settings, wifi, power      tag "SYS " */
    LZ_DBG_ALL   = 0x7Fu
};

#define LZ_DBG_RING_LINES 64
#define LZ_DBG_LINE_MAX   120

typedef void (*lz_dbg_sink_fn)(const char *line);   /* line has no trailing newline */
typedef uint32_t (*lz_dbg_clock_fn)(void);          /* milliseconds since boot */

void     lz_dbg_init(lz_dbg_sink_fn sink, lz_dbg_clock_fn clock);
void     lz_dbg_set_mask(uint32_t mask);             /* LZ_DBG_ERR is always kept on */
uint32_t lz_dbg_mask(void);
bool     lz_dbg_on(uint32_t cat);                    /* cheap check before building a message */

/* log one event; `tag` overrides the category's default 4-char tag when non-NULL */
void lz_dbg_log(uint32_t cat, const char *tag, const char *fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;

/* ring access: index 0 = oldest kept line; returns number of lines kept */
int         lz_dbg_ring_count(void);
const char *lz_dbg_ring_line(int i);
void        lz_dbg_ring_clear(void);

/* parse "ui input radio perf mem err sys all none" words -> mask; -1 on an unknown word */
long lz_dbg_parse_mask(const char *words);
/* mask -> "ui input radio" (or "none"); returns out */
const char *lz_dbg_mask_str(uint32_t mask, char *out, size_t cap);

/* soft assertion: logs "ERR check failed: <msg> (file:line)" and evaluates to cond */
#define LZ_DBG_CHECK(cond, msg) \
    ((cond) ? true : (lz_dbg_log(LZ_DBG_ERR, NULL, "check failed: %s (%s:%d)", (msg), __FILE__, __LINE__), false))

/* the `dbg ...` console command (serial console, simulator); see src/ui/dbg_cmd.c */
void lz_dbg_command(const char *args);
void lz_dbg_crash_dump(void);     /* `dbg last`: events from before the last reset */

int lz_dbg_selftest(char *err, int cap);   /* 0 = ok */

/* Write a line straight to the sink: no ring, no mask (for dumps). */
void lz_dbg_raw(const char *line);
/* Optional tap: called with every formatted line, enabled or not (e.g. the
 * device keeps crash breadcrumbs in RTC memory with it). NULL removes it. */
void lz_dbg_set_tap(lz_dbg_sink_fn fn);
/* Name of the input that produced the next key ("trackball", "keyboard",
 * "touch", "sim"...). Static strings only; the pointer is stored. */
void        lz_dbg_set_input_src(const char *src);
const char *lz_dbg_input_src(void);

#ifdef __cplusplus
}
#endif
#endif
