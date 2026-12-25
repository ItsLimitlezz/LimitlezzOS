#include "app_rt.h"
#include "debug_trace.h"
#include "wifi.h"
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "tlsf.h"
#include <dirent.h>
#include <errno.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef LZ_TARGET_SIM
#define CF_REPLACE
#include "../../sim/card_fault.h"      /* a card that fails on demand, for the tests */
#endif

#define EVENTS_MAX    32
#define STACK_MARGIN  6144          /* kept free for C functions and error messages: the worst case takes 4.3 KB */
#define STACK_USABLE  (LZ_RT_STACK_BYTES - STACK_MARGIN)
#ifdef __has_feature
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#undef STACK_USABLE
#define STACK_USABLE  (128u * 1024u)   /* test builds: several times larger frames, on a larger stack */
#endif
#endif
#define FILE_STEP     1024          /* ~2 ms on the 4 MHz card bus */
#define LOG_LINES     4
#define STUCK_MS      700           /* after this "back" no longer waits for the script */
#define PAUSE_MS      100           /* a busy script sleeps for a moment this often */
#define SHARE_MS      1000          /* no such pause for this long: see lz_rt_port_share() */
#define HALT_MS       2000          /* told to stop, and still running after this: taken off the CPU */
#define HALTED_MS     50            /* from then until its memory is freed: it is off for certain */

enum { TURN_HOST, TURN_APP };
enum { KILL_NO, KILL_LEAVE, KILL_TIME };
enum { REQ_NONE, REQ_FRAME, REQ_GET, REQ_SET, REQ_STAT, REQ_READ, REQ_END };

typedef struct { char kind[6]; bool touch; int16_t x, y; } event_t;   /* kind: key name or touch kind */

typedef struct {
    /* fixed while the app runs */
    char     dir[112], entry[48], data[112];
    uint16_t perms;
    uint8_t *arena;
    tlsf_t   heap;
    char    *src;
    size_t   src_len, src_cap;
    lv_color_t *px;

    /* shared, but only touched by the side whose turn it is */
    lz_gfx_t gfx;
    event_t  ev[EVENTS_MAX];
    int      ev_n;
    int      dt, fps;
    int      battery;               /* -1 unknown */
    bool     charging;
    uint32_t epoch;                 /* 0 = clock not set */
    int      date[7];               /* year month day hour min sec weekday (1 = Sunday) */
    int      req;
    bool     ok;
    char     name[64];              /* storage key or package file */
    char    *buf;
    size_t   len, cap;
    char     io[LZ_RT_VALUE_MAX + 1];
    bool     want_back;
    char     log[LOG_LINES][88];
    int      log_n;
    char     err[200];
    bool     oom;
    uint32_t back_ms;               /* when the script's turn ended */

    /* app side only */
    size_t   used, peak;
    jmp_buf  out;                   /* leaves the script, from wherever it is */
    uint32_t frame_us;              /* how long the last frame took the script */

    /* host side only */
    lz_rt_state_t state;
    event_t  q[EVENTS_MAX];
    int      qn;
    FILE    *f;                     /* see file_open() */
    char     old[FILE_STEP];
    int      step;
    size_t   pos, old_size;
    size_t   data_used;
    int      data_keys;
    uint32_t given_ms, ran_ms, frame_ms, last_write_ms;
    bool     started, shown, wrote, late;
    bool     away;                  /* the script had its turn since the last look */
    bool     halted;
    uint32_t kill_ms;               /* since when it could have stopped; later, when it was halted */
} rt_t;

static rt_t      *R;                 /* PSRAM, NULL = off */
static int        g_turn, g_kill;    /* the only things both sides use at once... */
static uint32_t   g_pause_ms;        /* ...and when the app task last slept */
static char       g_err[200];
static bool       g_ended;
static unsigned   g_run;
static bool       g_back;
static lz_rt_stats_t g_stats;

static int  turn_get(void)   { return __atomic_load_n(&g_turn, __ATOMIC_ACQUIRE); }
static void turn_set(int t)  { __atomic_store_n(&g_turn, t, __ATOMIC_RELEASE); }
static int  kill_get(void)   { return __atomic_load_n(&g_kill, __ATOMIC_RELAXED); }
static void paused(void)     { __atomic_store_n(&g_pause_ms, lz_tick_ms(), __ATOMIC_RELAXED); }
static uint32_t awake_ms(void) { return lz_tick_ms() - __atomic_load_n(&g_pause_ms, __ATOMIC_RELAXED); }
#ifdef LZ_TARGET_SIM
int lz_rt_sim_deaf;                  /* tests: play a loop in C that has no checks */
int lz_rt_sim_deep;                  /* tests: how far below its limit the C stack got */
uint32_t lz_rt_sim_gap;              /* tests: most CPU time between two checks, us */
#endif

/* ================= app side: runs on the app task =================
 *
 * Nothing here takes a lock, opens a file or calls the UI. The main loop relies on
 * that: it may delete this task at any point (halt() below). */

/* Called about every 1000 instructions, and from LZ_TICK in everything that can run
 * long in C. Once the app is to stop, this leaves the script for good. It is not an
 * error, so no pcall, __close or message handler of the script sees it. */
static void rt_check(void)
{
#ifdef LZ_TARGET_SIM
    if(__atomic_load_n(&lz_rt_sim_deaf, __ATOMIC_RELAXED)) return;
    static uint32_t last;
    uint32_t cpu = lz_rt_sim_cpu_us();
    if(cpu > last && cpu - last > lz_rt_sim_gap) lz_rt_sim_gap = cpu - last;
    last = cpu;
#endif
    if(kill_get()) longjmp(R->out, 1);
    if(awake_ms() >= PAUSE_MS) {
        lz_rt_port_breathe();
        paused();
    }
}

static void *rt_alloc(void *ud, void *ptr, size_t osize, size_t nsize)
{
    (void)ud;
#ifdef LZ_TARGET_SIM
    if(lz_lua_stack_limit - lz_sp() > lz_rt_sim_deep) lz_rt_sim_deep = (int)(lz_lua_stack_limit - lz_sp());
#endif
    LZ_TICK(1 + nsize / 16);
    if(nsize == 0) {
        if(ptr) { R->used -= tlsf_block_size(ptr); tlsf_free(R->heap, ptr); }
        return NULL;
    }
    bool grow = !ptr || nsize > osize;
    size_t before = ptr ? tlsf_block_size(ptr) : 0;
    void *p = ptr ? tlsf_realloc(R->heap, ptr, nsize) : tlsf_malloc(R->heap, nsize);
    if(!p) {
        if(!grow) return ptr;                 /* Lua relies on shrinking never failing */
        R->oom = true;
        return NULL;
    }
    R->used += tlsf_block_size(p) - before;
    if(R->used > R->peak) R->peak = R->used;
    return p;
}

static void count_hook(lua_State *L, lua_Debug *ar) { (void)L; (void)ar; rt_check(); }

/* hand over to the main loop and wait for the answer */
static void host_call(int req)
{
    R->req = req;
    R->ok = false;
    R->back_ms = lz_tick_ms();
    turn_set(TURN_HOST);
    while(turn_get() != TURN_APP) lz_rt_port_wait();
    paused();
    rt_check();
}

static int denied(lua_State *L)
{
    return luaL_error(L, "%s needs the \"%s\" permission in manifest.json",
                      lua_tostring(L, lua_upvalueindex(1)), lua_tostring(L, lua_upvalueindex(2)));
}

/* add a function to the table on the stack, or a stand-in that says what is missing */
static void add_fn(lua_State *L, const char *lib, const char *name, lua_CFunction fn, uint16_t perm)
{
    if(!perm || (R->perms & perm)) lua_pushcfunction(L, fn);
    else {
        lua_pushfstring(L, "%s.%s", lib, name);
        lua_pushstring(L, perm == LZ_APP_PERM_STORAGE ? "storage" :
                          perm == LZ_APP_PERM_BATTERY ? "battery" : "system_time");
        lua_pushcclosure(L, denied, 2);
    }
    lua_setfield(L, -2, name);
}

/* ---- app ---- */
static int exit_mark;                 /* its address is the "error" that ends the app */

static int a_exit(lua_State *L)
{
    lua_pushlightuserdata(L, &exit_mark);
    return lua_error(L);
}

static int a_fps(lua_State *L)
{
    int n = (int)luaL_checknumber(L, 1);
    R->fps = n < 1 ? 1 : n > 60 ? 60 : n;
    return 0;
}

/* a file of the package, into a new userdata on the stack */
static char *package_file(lua_State *L, size_t *len)
{
    size_t n;
    const char *path = luaL_checklstring(L, 1, &n);
    luaL_argcheck(L, n > 0 && n < sizeof R->name && path[0] != '/' && !strstr(path, "..") &&
                  strspn(path, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-./") == n,
                  1, "not a file name inside this app");
    strcpy(R->name, path);
    host_call(REQ_STAT);
    if(!R->ok) luaL_error(L, "cannot read %s: %s", path, R->io);
    if(R->len > LZ_RT_FILE_MAX) luaL_error(L, "%s is larger than 256 KB", path);
    size_t size = R->len;
    char *buf = lua_newuserdatauv(L, size + 1, 0);
    strcpy(R->name, path);
    R->buf = buf;
    R->cap = size;
    host_call(REQ_READ);
    if(!R->ok) luaL_error(L, "cannot read %s: %s", path, R->io);
    *len = R->len;
    return buf;
}

static int a_read(lua_State *L)
{
    size_t n;
    const char *b = package_file(L, &n);
    lua_pushlstring(L, b, n);
    return 1;
}

static int g_image(lua_State *L)
{
    size_t n;
    const char *b = package_file(L, &n);
    LZ_TICK(n / 16);
    lz_gfx_push_bmp(L, (const uint8_t *)b, n, lua_tostring(L, 1));
    return 1;
}

static int a_print(lua_State *L)
{
    char line[sizeof R->log[0]] = "";
    size_t n = 0;
    for(int i = 1; i <= lua_gettop(L) && n + 1 < sizeof line; i++) {
        size_t sl;
        const char *s = luaL_tolstring(L, i, &sl);
        if(i > 1) line[n++] = ' ';
        for(size_t k = 0; k < sl && n + 1 < sizeof line; k++) line[n++] = (unsigned char)s[k] < 32 ? ' ' : s[k];
        lua_pop(L, 1);
    }
    line[n < sizeof line ? n : sizeof line - 1] = 0;
    if(R->log_n < LOG_LINES) strcpy(R->log[R->log_n++], line);      /* more than that per frame is dropped */
    return 0;
}

/* ---- sys ---- */
static int s_ms(lua_State *L)
{
    lua_pushinteger(L, (lua_Integer)(lz_tick_ms() & 0x7FFFFFFFu));
    return 1;
}

static int s_time(lua_State *L)
{
    if(R->epoch) lua_pushinteger(L, (lua_Integer)R->epoch); else lua_pushnil(L);
    return 1;
}

static int s_date(lua_State *L)
{
    static const char *const names[7] = { "year", "month", "day", "hour", "min", "sec", "wday" };
    if(!R->epoch) { lua_pushnil(L); return 1; }
    lua_createtable(L, 0, 7);
    for(int i = 0; i < 7; i++) { lua_pushinteger(L, R->date[i]); lua_setfield(L, -2, names[i]); }
    return 1;
}

static int s_battery(lua_State *L)
{
    if(R->battery < 0) lua_pushnil(L); else lua_pushinteger(L, R->battery);
    lua_pushboolean(L, R->charging);
    return 2;
}

/* ---- storage ----
 * One file per key in the app's data folder: a type letter, then the value. A value that
 * cannot be read is an error, never "no value": the app would start afresh and save over it. */
static void storage_key(lua_State *L)
{
    size_t n;
    const char *k = luaL_checklstring(L, 1, &n);
    luaL_argcheck(L, n >= 1 && n <= 24 &&
                  strspn(k, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == n,
                  1, "keys have 1 to 24 letters, digits, _ or -");
    strcpy(R->name, k);
}

static int st_get(lua_State *L)
{
    storage_key(L);
    host_call(REQ_GET);
    if(!R->ok) return luaL_error(L, "storage.get: %s", R->io);
    if(R->len == 0) {
        if(lua_isnoneornil(L, 2)) lua_pushnil(L); else lua_pushvalue(L, 2);
        return 1;
    }
    R->io[R->len] = 0;
    switch(R->io[0]) {
        case 's': lua_pushlstring(L, R->io + 1, R->len - 1); break;
        case 'n': if(!lua_stringtonumber(L, R->io + 1)) lua_pushnil(L); break;
        case 'b': lua_pushboolean(L, R->io[1] == '1'); break;
        default:  lua_pushnil(L);
    }
    return 1;
}

static int st_set(lua_State *L)
{
    storage_key(L);
    size_t n = 0;
    switch(lua_type(L, 2)) {
        case LUA_TNONE: case LUA_TNIL: break;                 /* deletes it */
        case LUA_TBOOLEAN: R->io[0] = 'b'; R->io[1] = lua_toboolean(L, 2) ? '1' : '0'; n = 2; break;
        case LUA_TNUMBER:
            if(lua_isinteger(L, 2)) n = (size_t)snprintf(R->io, sizeof R->io, "n%d", (int)lua_tointeger(L, 2));
            else n = (size_t)snprintf(R->io, sizeof R->io, "n%.17g", (double)lua_tonumber(L, 2));
            break;
        case LUA_TSTRING: {
            const char *s = lua_tolstring(L, 2, &n);
            luaL_argcheck(L, n < LZ_RT_VALUE_MAX, 2, "at most 4095 characters");
            R->io[0] = 's';
            memcpy(R->io + 1, s, n);
            n++;
            break; }
        default: luaL_argerror(L, 2, "only text, numbers and true/false can be stored");
    }
    R->len = n;
    host_call(REQ_SET);
    if(!R->ok) return luaL_error(L, "storage.set: %s", R->io);
    return 0;
}

/* ---- sandbox ---- */

/* __gc methods run with the instruction hook off, so an endless loop in one could
 * only be halted from outside. They have no use here: apps own nothing that needs closing. */
static int b_setmetatable(lua_State *L)
{
    int t = lua_type(L, 2);
    luaL_checktype(L, 1, LUA_TTABLE);
    luaL_argexpected(L, t == LUA_TNIL || t == LUA_TTABLE, 2, "nil or table");
    if(luaL_getmetafield(L, 1, "__metatable") != LUA_TNIL) return luaL_error(L, "cannot change a protected metatable");
    if(t == LUA_TTABLE) {
        lua_pushliteral(L, "__gc");
        if(lua_rawget(L, 2) != LUA_TNIL) return luaL_error(L, "__gc is not available to apps");
        lua_pop(L, 1);
    }
    lua_settop(L, 2);
    lua_setmetatable(L, 1);
    return 1;
}

static void open_api(lua_State *L)
{
    static const luaL_Reg libs[] = {
        { LUA_GNAME, luaopen_base }, { LUA_TABLIBNAME, luaopen_table }, { LUA_STRLIBNAME, luaopen_string },
        { LUA_MATHLIBNAME, luaopen_math }, { LUA_UTF8LIBNAME, luaopen_utf8 }, { LUA_COLIBNAME, luaopen_coroutine }
    };
    /* files, compiled code, and calls that run long without a check */
    static const char *const gone[] = { "dofile", "loadfile", "load", "collectgarbage", "warn", "require" };
    for(unsigned i = 0; i < sizeof libs / sizeof libs[0]; i++) {
        luaL_requiref(L, libs[i].name, libs[i].func, 1);
        lua_pop(L, 1);
    }
    for(unsigned i = 0; i < sizeof gone / sizeof gone[0]; i++) { lua_pushnil(L); lua_setglobal(L, gone[i]); }
    lua_getglobal(L, "string");
    lua_pushnil(L); lua_setfield(L, -2, "dump");
    lua_pop(L, 1);
    lua_pushnil(L); lua_setfield(L, LUA_REGISTRYINDEX, LUA_LOADED_TABLE);
    lua_pushcfunction(L, b_setmetatable); lua_setglobal(L, "setmetatable");
    lua_pushcfunction(L, a_print); lua_setglobal(L, "print");

    lz_gfx_open(L, &R->gfx);
    lua_pushcfunction(L, g_image); lua_setfield(L, -2, "image");
    lua_setglobal(L, "gfx");

    lua_newtable(L);
    add_fn(L, "app", "exit", a_exit, 0);
    add_fn(L, "app", "fps", a_fps, 0);
    add_fn(L, "app", "read", a_read, 0);
    lua_pushliteral(L, "0.2"); lua_setfield(L, -2, "api");
    lua_setglobal(L, "app");

    lua_newtable(L);
    add_fn(L, "sys", "ms", s_ms, 0);
    add_fn(L, "sys", "time", s_time, LZ_APP_PERM_SYSTEM_TIME);
    add_fn(L, "sys", "date", s_date, LZ_APP_PERM_SYSTEM_TIME);
    add_fn(L, "sys", "battery", s_battery, LZ_APP_PERM_BATTERY);
    lua_setglobal(L, "sys");

    lua_newtable(L);
    add_fn(L, "storage", "get", st_get, LZ_APP_PERM_STORAGE);
    add_fn(L, "storage", "set", st_set, LZ_APP_PERM_STORAGE);
    lua_setglobal(L, "storage");
}

/* push a callback the script defined; false = it has none */
static bool callback(lua_State *L, const char *name)
{
    if(lua_getglobal(L, name) == LUA_TFUNCTION) return true;
    if(!lua_isnil(L, -1)) luaL_error(L, "%s must be a function", name);
    lua_pop(L, 1);
    return false;
}

static int app_body(lua_State *L)
{
    open_api(L);
    char chunk[56];
    snprintf(chunk, sizeof chunk, "@%s", R->entry);
    if(luaL_loadbufferx(L, R->src, R->src_len, chunk, "t") != LUA_OK) return lua_error(L);   /* "t": no bytecode */
    lua_call(L, 0, 0);
    if(!(R->perms & LZ_APP_PERM_INPUT) && (callback(L, "on_key") || callback(L, "on_touch")))
        return luaL_error(L, "on_key and on_touch need the \"input\" permission in manifest.json");
    if(callback(L, "on_start")) lua_call(L, 0, 0);

    for(;;) {
        host_call(REQ_FRAME);
        uint32_t t0 = lz_rt_port_us();
        lua_settop(L, 0);
        for(int i = 0; i < R->ev_n; i++) {
            const event_t *e = &R->ev[i];
            if(e->touch) {
                if(!callback(L, "on_touch")) continue;
                lua_pushstring(L, e->kind);
                lua_pushinteger(L, e->x);
                lua_pushinteger(L, e->y);
                lua_call(L, 3, 0);
            } else {
                bool took = false;
                if(callback(L, "on_key")) {
                    lua_pushstring(L, e->kind);
                    lua_call(L, 1, 1);
                    took = lua_toboolean(L, -1);
                    lua_pop(L, 1);
                }
                if(!took && strcmp(e->kind, "back") == 0) R->want_back = true;
            }
        }
        if(callback(L, "on_frame")) {
            lua_pushinteger(L, R->dt);
            lua_call(L, 1, 0);
        }
        R->frame_us = lz_rt_port_us() - t0;
    }
}

static int message(lua_State *L)          /* make sure there is text to show */
{
    if(lua_type(L, 1) == LUA_TSTRING || lua_islightuserdata(L, 1)) return 1;
    lua_pushfstring(L, "error value is a %s, not text", luaL_typename(L, 1));
    return 1;
}

static void run_script(void)
{
    lua_State *L = lua_newstate(rt_alloc, NULL);
    int st = LUA_ERRMEM;
    if(L) {
        lua_sethook(L, count_hook, LUA_MASKCOUNT, 1000);
        lua_gc(L, LUA_GCINC, 150, 200, 11);       /* small steps: no long pauses in a game */
        lua_pushcfunction(L, message);            /* these two cannot fail: the state is new */
        lua_pushcfunction(L, app_body);
        st = lua_pcall(L, 0, 0, 1);
    }
    const char *msg = L && lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : NULL;
    if(L && st == LUA_ERRRUN && lua_touserdata(L, -1) == &exit_mark) R->err[0] = 0;
    else if(st == LUA_ERRMEM)
        snprintf(R->err, sizeof R->err, "It used all of its %u KB of memory.", (unsigned)(LZ_RT_ARENA_BYTES / 1024));
    else snprintf(R->err, sizeof R->err, "%s", msg ? msg : "It stopped with an error in its error handling.");
    /* no lua_close(): the arena goes back in one piece, and nothing in it needs closing */
}

static void app_task(void)
{
    lz_lua_stack_limit = lz_sp() - STACK_USABLE;
    lz_lua_seed = lz_rt_port_random();
    lz_lua_work = 0;
    lz_lua_stack_told = 0;
#ifdef LZ_TARGET_SIM
    lz_rt_sim_deep = 0;
#endif
    lz_lua_check = rt_check;
    paused();
    if(setjmp(R->out) == 0) {
#ifdef LZ_TARGET_SIM
        rt_check();                 /* may already leave: only from here on is there somewhere to go */
        lz_rt_sim_gap = 0;
#endif
        run_script();
    }
    lz_lua_check = NULL;
    R->req = REQ_END;
    R->back_ms = lz_tick_ms();
    turn_set(TURN_HOST);
}

/* ================= host side: runs on the main loop ================= */

lz_rt_state_t lz_rt_state(void) { return R ? R->state : g_ended ? LZ_RT_ENDED : LZ_RT_OFF; }
const char   *lz_rt_error(void) { return g_err; }
unsigned      lz_rt_run_id(void) { return g_run; }
const lv_color_t *lz_rt_canvas(void) { return R && R->state == LZ_RT_RUNNING ? R->px : NULL; }

/* R->f stays open over several polls, so while it is the card must not be started again */
static bool file_open(const char *path, const char *mode)
{
    if(!lz_card_use()) return false;          /* cannot happen: the restart runs on this task too */
    R->f = fopen(path, mode);
    if(R->f) setvbuf(R->f, NULL, _IONBF, 0);
    else lz_card_done();
    return R->f != NULL;
}

static bool file_close(void)
{
    bool ok = fclose(R->f) == 0;
    R->f = NULL;
    lz_card_done();
    return ok;
}

static void rt_free(void)
{
    if(!R) return;
    g_stats.mem_used = (uint32_t)R->used;
    g_stats.mem_peak = (uint32_t)R->peak;
    if(R->f) file_close();
    lz_rt_port_free(R->arena);
    lz_rt_port_free(R->px);
    lz_rt_port_free(R->src);
    lz_rt_port_free(R);
    R = NULL;
}

static void rt_fail(const char *msg)       /* before the task exists */
{
    snprintf(g_err, sizeof g_err, "%s", msg);
    lz_dbg_log(LZ_DBG_ERR, "APP ", "not started: %.80s", msg);
    rt_free();
    g_ended = true;
}

/* The app's stack is internal RAM, which Wi-Fi, TLS and the installer need too.
 * That no install runs is lz_as_app_opened()'s business; this is about room. */
static const char *no_room(void)
{
    uint32_t largest, free = lz_rt_port_internal(&largest);
    lz_dbg_log(LZ_DBG_MEM, "APP ", "internal RAM: %u B free, largest block %u B", (unsigned)free, (unsigned)largest);
    /* 512: task record and heap headers */
    if(free < LZ_RT_STACK_BYTES + LZ_RT_INTERNAL_SPARE || largest < LZ_RT_STACK_BYTES + 512)
        return lz_wifi_status() != LZ_WIFI_OFF ?
            "There is not enough free memory. Turn Wi-Fi off in Settings, then open the app again." :
            lz_mtc_ble_enabled() ?
            "There is not enough free memory. Turn Bluetooth off, restart the T-Deck, then open the app again." :
            "There is not enough free memory. Restart the T-Deck, then open the app again.";
    return NULL;
}

static void join(char *out, size_t n, const char *dir, const char *name, const char *ext)
{
    snprintf(out, n, "%s/%s%s", dir, name, ext);
}

static bool ends_with(const char *s, const char *end)
{
    size_t n = strlen(s), m = strlen(end);
    return n >= m && strcmp(s + n - m, end) == 0;
}

static bool count_keys(void)
{
    DIR *d = opendir(R->data);
    if(!d) return false;
    struct dirent *e;
    errno = 0;                                /* readdir() says "the end" and "an error" the same way */
    while((e = readdir(d)) != NULL) {
        if(ends_with(e->d_name, ".kv")) R->data_keys++;
        errno = 0;
    }
    bool ok = errno == 0;
    closedir(d);
    return ok;
}

bool lz_rt_start(const lz_local_app_t *app, const char *data_path, uint32_t data_used)
{
    if(R) return false;                       /* the last one is still closing: poll and try again */
    g_ended = false;
    g_err[0] = 0;
    g_back = false;
    memset(&g_stats, 0, sizeof g_stats);
    g_run++;
    const char *no = no_room();
    if(no) { rt_fail(no); return false; }
    R = lz_rt_port_alloc(sizeof *R);
    if(!R) { rt_fail("Not enough free memory for an app."); return false; }
    memset(R, 0, sizeof *R);
    R->state = LZ_RT_LOADING;
    R->perms = app->permissions;
    R->fps = 30;
    R->data_used = data_used;
    snprintf(R->dir, sizeof R->dir, "%s", app->path);
    snprintf(R->entry, sizeof R->entry, "%s", app->entry);
    snprintf(R->data, sizeof R->data, "%s", data_path ? data_path : "");
    char path[176];
    join(path, sizeof path, R->dir, R->entry, "");
    uint32_t n;
    int at = lz_store_look(path, &n);
    if(at == LZ_AT_ERROR) { rt_fail("Its program file cannot be read from the SD card."); return false; }
    if(!n) { rt_fail("Its program file is missing or empty."); return false; }
    if(n > LZ_RT_SOURCE_MAX) { rt_fail("Its program file is larger than 96 KB."); return false; }
    R->src_cap = n;
    R->src = lz_rt_port_alloc(n + 1);
    R->arena = lz_rt_port_alloc(LZ_RT_ARENA_BYTES);
    R->px = lz_rt_port_alloc(LZ_APP_W * LZ_APP_H * sizeof(lv_color_t));
    if(!R->src || !R->arena || !R->px) { rt_fail("Not enough free memory for an app."); return false; }
    if(!file_open(path, "rb")) { rt_fail("Its program file cannot be read from the SD card."); return false; }
    memset(R->px, 0, LZ_APP_W * LZ_APP_H * sizeof(lv_color_t));
    R->heap = tlsf_create_with_pool(R->arena, LZ_RT_ARENA_BYTES);
    lz_gfx_init(&R->gfx, R->px);
    return true;
}

/* the script's turn */
static void give(void)
{
    R->given_ms = R->kill_ms = lz_tick_ms();
    R->away = true;
    paused();                                 /* it slept until now */
    turn_set(TURN_APP);
    lz_rt_port_wake();
}

/* Waiting for the card is not the script's fault, but each request counts for a
 * little, so that a loop of nothing but requests runs into the limit too. */
static void answer(bool ok)
{
    R->ran_ms += R->req == REQ_SET ? 100 : 5;
    R->ok = ok;
    R->step = 0;
    R->pos = 0;
    give();
}

static void snapshot(void)          /* what sys.* will say during this frame */
{
    lz_sysinfo_t si;
    lz_svc_sysinfo(&si);
    R->battery = si.battery_pct;
    R->charging = si.charging || si.usb;
    R->epoch = lz_svc_time_synced() ? lz_svc_epoch() : 0;
    if(!R->epoch) return;
    int *d = R->date;
    lz_svc_get_clock(&d[0], &d[1], &d[2], &d[3], &d[4]);
    d[5] = (int)(R->epoch % 60u);
    static const int t[12] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };      /* Sakamoto */
    int y = d[0] - (d[1] < 3);
    d[6] = d[1] >= 1 && d[1] <= 12 ? (y + y / 4 - y / 100 + y / 400 + t[d[1] - 1] + d[2]) % 7 + 1 : 1;
}

/* Two steps of reading R->name (or the program) into buf; NULL = only to see whether it
 * can be read. 0 = more to do, -1 = it cannot. */
static int read_steps(char *buf, size_t cap)
{
    for(int i = 0; i < 2; i++) {
        size_t want = cap - R->pos;
        if(want > FILE_STEP) want = FILE_STEP;
        size_t n = want ? fread(buf ? buf + R->pos : R->old, 1, want, R->f) : 0;
        R->pos += n;
        if(n < want || R->pos == cap) {
            bool bad = ferror(R->f);
            file_close();
            return bad ? -1 : 1;
        }
    }
    return 0;
}

static const char UNREADABLE[] = "the SD card cannot be read";

/* no: the script gets an error with this text */
static void refuse(const char *msg)
{
    if(R->f) file_close();
    snprintf(R->io, sizeof R->io, "%s", msg);
    lz_dbg_log(LZ_DBG_ERR, "APP ", "%s: %.60s", R->name, msg);
    answer(false);
}

static void do_get(void)
{
    if(R->step == 0) {
        char path[200];
        join(path, sizeof path, R->data, R->name, ".kv");
        int at = lz_store_look(path, NULL);
        if(at == LZ_AT_NOTHING) {             /* power was lost between the two steps of a save? */
            join(path, sizeof path, R->data, R->name, ".new");
            at = lz_store_look(path, NULL);
        }
        if(at == LZ_AT_NOTHING) { R->len = 0; answer(true); return; }
        if(at != LZ_AT_FILE || !file_open(path, "rb")) { refuse(UNREADABLE); return; }
        R->step = 1;
        return;
    }
    int r = read_steps(R->io, LZ_RT_VALUE_MAX);
    if(!r) return;
    if(r < 0) { refuse(UNREADABLE); return; }
    R->len = R->pos;
    answer(true);
}

static bool deleted(const char *path) { return remove(path) == 0 || lz_store_look(path, NULL) == LZ_AT_NOTHING; }

/* Save under a new name, then swap: a crash leaves the old or the new value. It is written
 * as .tmp, which nobody reads, and becomes .new when it is complete: do_get() takes a .new
 * for the value. A value that cannot be read is not replaced, only deleted if the script
 * says so. */
static void do_set(void)
{
    char kv[200], nw[200], tmp[200];
    join(kv, sizeof kv, R->data, R->name, ".kv");
    join(nw, sizeof nw, R->data, R->name, ".new");
    join(tmp, sizeof tmp, R->data, R->name, ".tmp");
    switch(R->step) {
    case 0: {
        if(R->wrote && lz_tick_ms() - R->last_write_ms < LZ_RT_WRITE_GAP_MS && R->state != LZ_RT_STOPPING) return;
        uint32_t size;
        int at = lz_store_look(kv, &size);
        if(at == LZ_AT_NOTHING && R->len) {   /* is the last save still under its other name? then that is the value */
            at = lz_store_look(nw, &size);
            if(at == LZ_AT_FILE && size) {
                if(rename(nw, kv) != 0) { refuse("the SD card cannot be written"); return; }
                R->data_keys++;
            } else if(at == LZ_AT_FILE) at = LZ_AT_NOTHING;
        }
        if(at != LZ_AT_FILE && at != LZ_AT_NOTHING) { refuse(UNREADABLE); return; }
        bool old = at == LZ_AT_FILE;
        R->old_size = size;
        if(R->len == 0) {
            if(!deleted(nw) || !deleted(kv)) { refuse("it could not be deleted"); return; }      /* in this order: the other one would come back */
            remove(tmp);
            if(old) { R->data_used -= LV_MIN(R->data_used, R->old_size); R->data_keys--; }
            R->wrote = true;
            R->last_write_ms = lz_tick_ms();
            answer(true);
            return;
        }
        if(!old && R->data_keys >= LZ_RT_KEYS_MAX) { refuse("this app already stores 64 values"); return; }
        if(R->data_used - LV_MIN(R->data_used, R->old_size) + R->len > LZ_LOCAL_APP_DATA_QUOTA_BYTES) {
            refuse("this app's 64 KB of storage are full");
            return;
        }
        if(old && !file_open(kv, "rb")) { refuse(UNREADABLE); return; }
        if(!old) R->old_size = SIZE_MAX;         /* marks a new key */
        R->step = old ? 1 : 2;
        return; }
    case 1: {
        int r = read_steps(NULL, LZ_RT_VALUE_MAX);
        if(r < 0) { refuse("the value saved before cannot be read, so it is not replaced"); return; }
        if(r) { R->pos = 0; R->step = 2; }
        return; }
    case 2:
        if(!file_open(tmp, "wb")) { refuse("the SD card cannot be written"); return; }
        R->step = 3;
        return;
    case 3: {
        size_t n = R->len - R->pos;
        if(n > FILE_STEP) n = FILE_STEP;
        if(fwrite(R->io + R->pos, 1, n, R->f) != n) { refuse("the SD card is full or failed"); remove(tmp); return; }
        R->pos += n;
        if(R->pos == R->len) R->step = 4;
        return; }
    case 4:
        if(!file_close()) { refuse("the SD card is full or failed"); remove(tmp); return; }
        R->step = 5;
        return;
    case 5: {
        bool first = R->old_size == SIZE_MAX;
        if(!first) remove(nw);                /* the card does not rename onto a file */
        if(rename(tmp, first ? kv : nw) != 0) { refuse("the SD card cannot be written"); return; }
        R->step = 6;
        return; }
    default:
        if(R->old_size == SIZE_MAX) { R->data_keys++; R->old_size = 0; }
        else {
            remove(kv);
            if(rename(nw, kv) != 0) { refuse("the SD card cannot be written"); return; }
        }
        R->data_used = R->data_used - LV_MIN(R->data_used, R->old_size) + R->len;
        R->wrote = true;
        R->last_write_ms = lz_tick_ms();
        answer(true);
    }
}

#ifdef LZ_TARGET_SIM
/* tests: is the script's nth storage.set() (1 or 2) with us right now? */
bool lz_rt_sim_saving(int nth) { return R && turn_get() == TURN_HOST && R->req == REQ_SET && R->wrote == (nth > 1); }
#endif

static void do_load(void)
{
    if(R->step == 0) {
        int r = read_steps(R->src, R->src_cap);
        if(r < 0) { rt_fail("Its program file cannot be read from the SD card."); return; }
        if(r == 0) return;
        R->src_len = R->pos;
        R->pos = 0;
        R->step = 1;
        if(R->data[0] && !count_keys()) rt_fail("Its saved data cannot be read from the SD card.");
        return;
    }
    R->step = 0;
    snapshot();
    __atomic_store_n(&g_kill, KILL_NO, __ATOMIC_RELAXED);
    R->given_ms = lz_tick_ms();
    R->away = true;
    paused();
    turn_set(TURN_APP);
    const char *no = no_room();               /* the file took a moment to read: look again */
    if(no) { turn_set(TURN_HOST); rt_fail(no); return; }
    if(!lz_rt_port_run(app_task, LZ_RT_STACK_BYTES)) { turn_set(TURN_HOST); rt_fail("Not enough free memory for an app."); return; }
    g_stats.started = true;
    R->state = LZ_RT_RUNNING;
}

static void do_end(void)
{
    uint32_t stack_free = 0;
    if(R->halted) lz_rt_port_remove(&stack_free);
    else if(!lz_rt_port_join(&stack_free)) return;  /* a moment later */
    g_stats.stack_free = stack_free;
    bool stopping = R->state == LZ_RT_STOPPING;
    if(kill_get() == KILL_TIME)
        snprintf(R->err, sizeof R->err, "It ran for more than %u seconds without finishing a frame. "
                 "Look for a loop that never ends.", (unsigned)((R->late ? LZ_RT_LIMIT_FRAME_MS : LZ_RT_LIMIT_START_MS) / 1000));
    else if(kill_get()) R->err[0] = 0;
    if(!stopping) snprintf(g_err, sizeof g_err, "%s", R->err);
    lz_dbg_log(R->err[0] ? LZ_DBG_ERR : LZ_DBG_UI, "APP ", "ended: %.70s", R->err[0] ? R->err : "ok");
    if(g_stats.frames)
        lz_dbg_log(LZ_DBG_PERF, "APP ", "%u frames, script %u us on average, %u at most", (unsigned)g_stats.frames,
                   (unsigned)(g_stats.script_us / g_stats.frames), (unsigned)g_stats.script_max_us);
    lz_dbg_log(LZ_DBG_MEM, "APP ", "peak %u KB, stack left %u, longest without a pause %u ms%s", (unsigned)(R->peak / 1024),
               (unsigned)stack_free, (unsigned)g_stats.awake_ms, R->halted ? ", had to be halted" : "");
    rt_free();
    g_ended = !stopping;
}

static void next_frame(void)
{
    if(R->state == LZ_RT_STOPPING) { give(); return; }     /* the script finds out and unwinds */
    if(!R->shown) return;
    uint32_t now = lz_tick_ms(), gap = 1000u / (uint32_t)R->fps;
    if(R->started && now - R->frame_ms < gap) return;
    R->dt = R->started ? (int)LV_MIN(now - R->frame_ms, 1000u) : (int)gap;
    /* stay on the beat, unless it was missed by more than a frame */
    R->frame_ms = R->started && now - R->frame_ms < 2 * gap ? R->frame_ms + gap : now;
    R->started = true;
    snapshot();
    memcpy(R->ev, R->q, sizeof R->q[0] * (size_t)R->qn);
    R->ev_n = R->qn;
    R->qn = 0;
    R->shown = false;
    R->ran_ms = 0;
    R->late = true;                        /* past the start: the frame limit counts */
    R->gfx.dirty_n = 0;
    give();
}

static void tell_stop(int why)
{
    __atomic_store_n(&g_kill, why, __ATOMIC_RELAXED);
    R->kill_ms = lz_tick_ms();
}

/* The outer safety net, for a loop in C that never looks whether it should stop:
 * take the task off the CPU, and a moment later delete it and free its memory. It
 * holds nothing else: see the top of the app side. True = it is halted. */
static bool halt(void)
{
    if(!R->halted) {
        if(!kill_get() || lz_tick_ms() - R->kill_ms < HALT_MS) return false;
        lz_dbg_log(LZ_DBG_ERR, "APP ", "it does not stop, halting it");
        lz_rt_port_halt();
        R->halted = true;
        R->kill_ms = lz_tick_ms();
    }
    if(lz_tick_ms() - R->kill_ms >= HALTED_MS) do_end();
    return true;
}

static void check_limit(uint32_t ran)
{
    uint32_t limit = R->late ? LZ_RT_LIMIT_FRAME_MS : LZ_RT_LIMIT_START_MS;
    if(kill_get() || ran <= limit) return;
    lz_dbg_log(LZ_DBG_ERR, "APP ", "no frame within %u ms, stopping it", (unsigned)limit);
    tell_stop(KILL_TIME);
}

void lz_rt_poll(void)
{
    if(!R) return;
    if(R->state == LZ_RT_LOADING) { do_load(); return; }
    if(R->halted) { halt(); return; }
    if(turn_get() == TURN_APP) {
        uint32_t awake = awake_ms();
        if((int32_t)awake > (int32_t)g_stats.awake_ms) g_stats.awake_ms = awake;
        if((int32_t)awake > SHARE_MS) lz_rt_port_share();
        if(halt()) return;
        check_limit(R->ran_ms + (lz_tick_ms() - R->given_ms));
        return;
    }
    if(R->away) {                          /* it just handed over */
        R->away = false;
        R->ran_ms += R->back_ms - R->given_ms;     /* not until now: loop() may have waited for the card */
        if(R->req != REQ_FRAME && R->req != REQ_END) check_limit(R->ran_ms);
        for(int i = 0; i < R->log_n; i++) lz_dbg_log(LZ_DBG_UI, "APP ", "%s", R->log[i]);
        R->log_n = 0;
        if(R->want_back) { R->want_back = false; g_back = true; }
        g_stats.mem_used = (uint32_t)R->used;
        g_stats.mem_peak = (uint32_t)R->peak;
        if(R->req == REQ_FRAME && R->late) {
            g_stats.frames++;
            g_stats.script_us += R->frame_us;
            if(R->frame_us > g_stats.script_max_us) g_stats.script_max_us = R->frame_us;
        }
    }
    switch(R->req) {
        case REQ_FRAME: next_frame(); break;
        case REQ_GET:   do_get(); break;
        case REQ_SET:   do_set(); break;
        case REQ_STAT: {
            char path[200];
            join(path, sizeof path, R->dir, R->name, "");
            uint32_t n;
            int at = lz_store_look(path, &n);
            if(at != LZ_AT_FILE) { refuse(at == LZ_AT_ERROR ? UNREADABLE : "there is no such file"); break; }
            R->len = n;
            answer(true);
            break; }
        case REQ_READ: {
            if(R->step == 0) {
                char path[200];
                join(path, sizeof path, R->dir, R->name, "");
                if(!file_open(path, "rb")) { refuse(UNREADABLE); break; }
                R->step = 1;
            }
            int r = read_steps(R->buf, R->cap);
            if(!r) break;
            if(r < 0) { refuse(UNREADABLE); break; }
            R->len = R->pos;
            answer(true);
            break; }
        case REQ_END:   do_end(); break;
    }
}

void lz_rt_stop(void)
{
    g_ended = false;
    if(!R || R->state == LZ_RT_STOPPING) return;
    if(R->state == LZ_RT_LOADING) { rt_free(); return; }
    if(!kill_get()) tell_stop(KILL_LEAVE);
    R->state = LZ_RT_STOPPING;
}

int lz_rt_take_dirty(lv_area_t *out, int cap)
{
    if(!R || turn_get() != TURN_HOST || R->state != LZ_RT_RUNNING || R->req != REQ_FRAME || R->shown) return 0;
    int n = 0;
    for(int i = 0; i < R->gfx.dirty_n && n < cap; i++) out[n++] = R->gfx.dirty[i];
    R->gfx.dirty_n = 0;
    return n;
}

void lz_rt_frame_shown(void)
{
    if(R && turn_get() == TURN_HOST && R->req == REQ_FRAME) R->shown = true;
}

static bool push_event(const char *kind, bool touch, int x, int y)
{
    if(!R || R->state != LZ_RT_RUNNING || !(R->perms & LZ_APP_PERM_INPUT)) return false;
    if(touch && R->qn && kind[0] == 'm' && R->q[R->qn - 1].touch && R->q[R->qn - 1].kind[0] == 'm') R->qn--;   /* only the newest move */
    if(R->qn == EVENTS_MAX) return true;                  /* too slow to keep up: drop it */
    event_t *e = &R->q[R->qn++];
    snprintf(e->kind, sizeof e->kind, "%s", kind);
    e->touch = touch;
    e->x = (int16_t)x;
    e->y = (int16_t)y;
    return true;
}

bool lz_rt_key(const char *name)
{
    bool stuck = R && turn_get() == TURN_APP && lz_tick_ms() - R->given_ms > STUCK_MS;
    if(stuck && strcmp(name, "back") == 0) return false;
    return push_event(name, false, 0, 0);
}

bool lz_rt_touch(const char *kind, int x, int y) { return push_event(kind, true, x, y); }

bool lz_rt_wants_back(void)
{
    bool b = g_back;
    g_back = false;
    return b;
}

void lz_rt_stats(lz_rt_stats_t *out) { *out = g_stats; }
