/* Where a frame's time goes: `perf frame` and `perf empty` on the serial console,
 * and what took so long in the longest gap of a moving list (`scrolltest`, `scroll`).
 *
 * The UI task is always in exactly one stage. A stage that starts inside another
 * one takes over the clock and hands it back at the end, so the stages add up to
 * the whole time from one frame to the next. Interrupts and other tasks on the
 * same core count towards the stage they interrupt.
 *
 * Only for the UI task: code that moves to another task must lose its markers.
 * The coarse stages are always timed, a few dozen markers per frame. The details of
 * drawing (LZ_P_DETAIL) only while `perf frame` is on: off, such a marker is one
 * load and one branch. Without LZ_PROF nothing is left. */
#ifndef LZ_PERF_H
#define LZ_PERF_H
#include <stdint.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    /* the refresh */
    LZ_P_WALK,          /* object tree, events, widget code: whatever is not below */
    LZ_P_LAYOUT,
    LZ_P_STYLE,         /* style lookups */
    LZ_P_TEXT,          /* lines and widths, glyph positions */
    LZ_P_LETTERS,
    LZ_P_RECTS,         /* rectangles: set-up, rounded corner rows */
    LZ_P_IMAGES,
    LZ_P_MASKS,
    LZ_P_BLEND,         /* pixels */
    LZ_P_SWAP,
    LZ_P_WIRE,          /* waiting for a band still being sent */
    LZ_P_SEND,          /* starting a transfer; a screen change sent whole */
    LZ_P_LAST,          /* waiting for the last band */
    /* around it */
    LZ_P_TIMERS,        /* LVGL's other timers: scrolling, animations */
    LZ_P_TOUCH,
    LZ_P_KEYS,          /* keyboard, trackball and what a key does */
    LZ_P_SERVICES,      /* console, Wi-Fi, clock: what is not below */
    LZ_P_RADIO,         /* mesh: packets, and saving a message that came in */
    LZ_P_CARD,          /* delayed saves */
    LZ_P_REBUILD,       /* building a screen, wherever it is called from */
    LZ_P_MIRROR,
    LZ_P_DELAY,
    LZ_P_LOOP,          /* the rest of the loop */
    LZ_P_N
} lz_stage_t;
#define LZ_P_DETAIL (1u << LZ_P_LAYOUT | 1u << LZ_P_STYLE | 1u << LZ_P_TEXT | 1u << LZ_P_LETTERS | 1u << LZ_P_RECTS \
                   | 1u << LZ_P_IMAGES | 1u << LZ_P_MASKS | 1u << LZ_P_BLEND | 1u << LZ_P_SWAP)

/* lines read from PSRAM since boot, by both cores (0 in the simulator) */
uint32_t lz_perf_psram_lines(void);

typedef void (*lz_perf_out_t)(const char *line);

#if LZ_PROF
typedef struct {
    volatile uint8_t on;
    uint8_t  cur;
    uint32_t last;                  /* cycle counter when cur took over */
    uint32_t cyc[LZ_P_N], calls[LZ_P_N];
} lz_prof_t;
extern lz_prof_t lz_prof;

#ifdef __XTENSA__
static inline __attribute__((always_inline)) uint32_t lz_prof_now(void) { uint32_t c; __asm__ volatile("rsr.ccount %0" : "=a"(c)); return c; }
#else
uint32_t lz_prof_now(void);         /* simulator: nanoseconds */
#endif
static inline __attribute__((always_inline)) uint8_t lz_prof_to(uint8_t stage)
{
    uint32_t c = lz_prof_now();
    uint8_t was = lz_prof.cur;
    lz_prof.cyc[was] += c - lz_prof.last;
    lz_prof.last = c;
    lz_prof.cur = stage;
    return was;
}
static inline __attribute__((always_inline)) uint8_t lz_prof_in(lz_stage_t stage, bool always)
{
    if(!always && __builtin_expect(!lz_prof.on, 1)) return LZ_P_N;
    lz_prof.calls[stage]++;
    return lz_prof_to((uint8_t)stage);
}
static inline __attribute__((always_inline)) void lz_prof_out(uint8_t was)
{
    if(__builtin_expect(was != LZ_P_N, 0)) lz_prof_to(was);
}
/* LZ_STAGE(name) ... LZ_STAGE_END(name), in one block */
#define LZ_STAGE(s)     const uint8_t prof_##s = lz_prof_in(LZ_P_##s, !(LZ_P_DETAIL >> LZ_P_##s & 1))
#define LZ_STAGE_ALWAYS(s) const uint8_t prof_##s = lz_prof_in(LZ_P_##s, true)      /* a detail, but rare here */
#define LZ_STAGE_END(s) lz_prof_out(prof_##s)
#define LZ_STAGE_SET(s) lz_prof_to(LZ_P_##s)
void lz_prof_frame(uint32_t px);    /* a frame is finished, px pixels were sent */
void lz_prof_refresh(void);         /* a frame begins that LVGL does not draw */
/* the longest stages since the last lz_prof_frame(): "card writes 52.3 ms, ..." */
void lz_prof_longest(char *b, int n);
#else
#define LZ_STAGE(s)     do { } while(0)
#define LZ_STAGE_ALWAYS(s) do { } while(0)
#define LZ_STAGE_END(s) do { } while(0)
#define LZ_STAGE_SET(s) do { } while(0)
static inline void lz_prof_frame(uint32_t px) { (void)px; }
static inline void lz_prof_refresh(void) { }
static inline void lz_prof_longest(char *b, int n) { if(n > 0) b[0] = 0; }
#endif

/* `perf frame`: average frame since the last report, then starts over */
void lz_perf_frame(const char *args, lz_perf_out_t out);
/* `perf empty [n]`: redraws the screen n times with parts of the drawing left
 * out and nothing sent. The time without any drawing is the tree's own cost. */
void lz_perf_empty(int n, lz_perf_out_t out);

#ifdef __cplusplus
}
#endif
#endif
