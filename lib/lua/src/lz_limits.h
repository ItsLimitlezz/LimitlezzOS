/* LimitlezzOS: hooks that keep C code inside Lua interruptible and inside the
 * stack of the app task. See PATCHES.md. */
#ifndef lz_limits_h
#define lz_limits_h

/* Work done in C since the last check. Lua's own instruction hook never fires
 * while a library function, the collector or the parser loops, so those count
 * here. One unit is roughly a table slot, 16 bytes copied or 256 bytes read.
 *
 * lz_lua_check() may sleep for a moment, or never return: a script that is to stop
 * is left with one jump out of all of Lua, whose memory is then thrown away. That
 * is why this may stand anywhere, also where Lua itself could not raise an error. */
extern unsigned lz_lua_work;
extern void (*lz_lua_check)(void);
#define LZ_TICK(n) \
    do { if((lz_lua_work += (unsigned)(n)) >= 2048u) { lz_lua_work = 0; if(lz_lua_check) lz_lua_check(); } } while(0)

/* Randomizes string hashes and math.random; set it before lua_newstate(). */
extern unsigned lz_lua_seed;

/* Longest text read as a number. The C library takes quadratic time for more digits,
 * and memory that is not the script's. */
#define LZ_NUMERAL_MAX 200

/* Lowest address the C stack may reach before Lua reports "C stack overflow". */
extern const char *lz_lua_stack_limit;
#define LZ_STACK_CRITICAL 768                          /* below limit by this much: give up at once */
extern int lz_lua_stack_told;                          /* already reported: leave the error handler room to run */
#ifndef lz_sp
#define lz_sp()        ((const char *)__builtin_frame_address(0))
#endif
#define lz_stack_low() (lz_sp() < lz_lua_stack_limit)

#endif
