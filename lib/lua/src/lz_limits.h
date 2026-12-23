/* LimitlezzOS: hooks that keep C code inside Lua interruptible and inside the
 * stack of the app task. See PATCHES.md. */
#ifndef lz_limits_h
#define lz_limits_h

struct lua_State;

/* Work done in C since the last check. Lua's own instruction hook never fires
 * while a library function loops, so those loops count here. */
extern unsigned lz_lua_work;
extern void (*lz_lua_check)(struct lua_State *L);      /* raises an error to stop the script */
#define LZ_TICK(L, n) \
    do { if((lz_lua_work += (unsigned)(n)) >= 2048u) { lz_lua_work = 0; if(lz_lua_check) lz_lua_check(L); } } while(0)

/* Randomizes string hashes and math.random; set it before lua_newstate(). */
extern unsigned lz_lua_seed;

/* Set when a script is being stopped: memory requests fail on purpose then, and a
 * full collection for each of them would only hold up the end. */
extern int lz_lua_stopping;

/* Lowest address the C stack may reach before Lua reports "C stack overflow". */
extern const char *lz_lua_stack_limit;
#define LZ_STACK_CRITICAL 1536                         /* below limit by this much: give up at once */
extern int lz_lua_stack_told;                          /* already reported: leave the error handler room to run */
#define lz_sp()        ((const char *)__builtin_frame_address(0))
#define lz_stack_low() (lz_sp() < lz_lua_stack_limit)

#endif
