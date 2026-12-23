/**
 * Runtime for scripted local apps (API 0.2): Lua 5.4 in its own task.
 *
 * Two sides take turns, never both at once:
 *   app task   runs the script and draws into the canvas (PSRAM)
 *   main loop  everything else: input, files, the display. lz_rt_poll() pumps it.
 * The script only ever waits for the main loop, not the other way round, so a
 * script that hangs cannot stop the mesh, the UI or the way out of the app.
 *
 * Everything the script allocates comes out of one block (LZ_RT_ARENA_BYTES).
 * That block is the memory limit, and giving it back frees all of it. Stopping a
 * script is therefore one jump out of it, which it cannot catch or delay.
 */
#ifndef LZ_APP_RT_H
#define LZ_APP_RT_H

#include "mesh.h"
#include "app_gfx.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LZ_RT_ARENA_BYTES    (1024u * 1024u)   /* all of the script's memory */
#define LZ_RT_SOURCE_MAX     (96u * 1024u)     /* size of the entry file */
#define LZ_RT_FILE_MAX       (256u * 1024u)    /* a file read from the package */
/* App task, internal RAM (PSRAM stacks are off in this SDK). The samples need about
 * 3 KB and formatting a number 1.3 KB more; docs/tdeck-app-runtime.md has the sums. */
#define LZ_RT_STACK_BYTES    (16u * 1024u)
#define LZ_RT_INTERNAL_SPARE (24u * 1024u)     /* internal RAM that must stay free with an app running */
#define LZ_RT_LIMIT_START_MS 5000u             /* loading and on_start() */
#define LZ_RT_LIMIT_FRAME_MS 2000u             /* all callbacks of one frame */
#define LZ_RT_VALUE_MAX      4096u             /* one stored value */
#define LZ_RT_KEYS_MAX       64                /* stored values per app */
#define LZ_RT_WRITE_GAP_MS   250u              /* at most four writes per second */

typedef enum {
    LZ_RT_OFF,         /* nothing running, all memory given back */
    LZ_RT_LOADING,
    LZ_RT_RUNNING,
    LZ_RT_STOPPING,    /* asked to stop, the task is still unwinding */
    LZ_RT_ENDED        /* finished by itself; lz_rt_error() is "" after app.exit() */
} lz_rt_state_t;

bool          lz_rt_start(const lz_local_app_t *app, const char *data_path, uint32_t data_used);
void          lz_rt_stop(void);               /* returns at once; also clears ENDED */
void          lz_rt_poll(void);               /* call often; short: at most two 1 KB file steps */
lz_rt_state_t lz_rt_state(void);
const char   *lz_rt_error(void);              /* why the app stopped, one readable line */
unsigned      lz_rt_run_id(void);             /* changes with every start */

/* display: areas changed by the finished frame, in canvas coordinates. The next
 * frame starts only after lz_rt_frame_shown(). */
const lv_color_t *lz_rt_canvas(void);         /* NULL when no app runs */
int           lz_rt_take_dirty(lv_area_t *out, int cap);
void          lz_rt_frame_shown(void);

/* input. False = the app does not take it (not running, no permission, or stuck) */
bool          lz_rt_key(const char *name);    /* "up" "down" "left" "right" "ok" "back" or one character */
bool          lz_rt_touch(const char *kind, int x, int y);   /* "down" "move" "up" */
bool          lz_rt_wants_back(void);         /* the script left "back" to the OS (reads once) */

typedef struct {
    bool started;                             /* false = refused before any of its code ran */
    uint32_t mem_used, mem_peak;              /* bytes of the arena */
    uint32_t stack_free;                      /* least ever free on the app stack */
    uint32_t frames;                          /* finished ones */
    uint64_t script_us;                       /* the script's time for all of them */
    uint32_t script_max_us;                   /* and for the slowest */
    uint32_t awake_ms;                        /* longest time the app task did not sleep */
} lz_rt_stats_t;
void          lz_rt_stats(lz_rt_stats_t *out);    /* of the current or last run */
#ifdef LZ_TARGET_SIM
extern uint32_t lz_rt_sim_internal;           /* tests: free internal RAM */
extern int      lz_rt_sim_deaf, lz_rt_sim_shared, lz_rt_sim_deep;
extern uint32_t lz_rt_sim_gap;
uint32_t        lz_rt_sim_cpu_us(void);       /* used by the calling thread */
#endif

/* ---- port: src/app_rt_tdeck.cpp, sim/app_rt_sim.c ---- */
void    *lz_rt_port_alloc(size_t n);          /* PSRAM */
void     lz_rt_port_free(void *p);
uint32_t lz_rt_port_internal(uint32_t *largest);   /* free internal RAM, and its largest block */
bool     lz_rt_port_run(void (*fn)(void), size_t stack);   /* start the app task */
void     lz_rt_port_wait(void);               /* app task: sleep until woken */
void     lz_rt_port_wake(void);               /* main loop: wake the app task */
void     lz_rt_port_breathe(void);            /* app task: let lower priorities run */
bool     lz_rt_port_join(uint32_t *stack_free);   /* main loop: true once the task is gone */
void     lz_rt_port_share(void);              /* main loop: the app has not slept for long, let the idle task run too */
void     lz_rt_port_halt(void);               /* main loop: the app task never runs again... */
void     lz_rt_port_remove(uint32_t *stack_free);  /* ...and a moment later: delete it */
uint32_t lz_rt_port_us(void);
uint32_t lz_rt_port_random(void);

#ifdef __cplusplus
}
#endif

#endif
