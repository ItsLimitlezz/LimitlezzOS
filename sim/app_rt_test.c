/* Tests of the app runtime (API 0.2): what a script can do, what it cannot, and
 * that nothing of it stays behind. `--selftest` runs them, `--apptest` only these. */
#include "ui/ui.h"
#include "services/app_rt.h"
#include "sim_fs.h"
#include "sim_radio.h"
#include "card_fault.h"
#include "tlsf.h"
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#define mkdir(p, m) _mkdir(p)
#endif

extern int lz_rt_sim_blocks;
extern bool lz_rt_sim_saving(int nth);

#define DIR_ROOT "lzdata_apprt"
#define DIR_PKG  DIR_ROOT "/pkg"
#define ALL (LZ_APP_PERM_DISPLAY | LZ_APP_PERM_INPUT | LZ_APP_PERM_STORAGE | LZ_APP_PERM_SYSTEM_TIME | LZ_APP_PERM_BATTERY)

static int fails, checks;
static void check(bool ok, const char *what)
{
    checks++;
    if(!ok) { fails++; printf("FAIL: app: %s (%s)\n", what, lz_rt_error()); }
}

static void put_file(const char *path, const void *data, size_t n)
{
    FILE *f = fopen(path, "wb");
    if(f) { fwrite(data, 1, n, f); fclose(f); }
}

static bool start(const char *src, uint16_t perms)
{
    lz_local_app_t a;
    memset(&a, 0, sizeof a);
    snprintf(a.id, sizeof a.id, "t");
    snprintf(a.entry, sizeof a.entry, "main.lua");
    snprintf(a.path, sizeof a.path, DIR_PKG);
    a.permissions = perms;
    put_file(DIR_PKG "/main.lua", src, strlen(src));
    return lz_rt_start(&a, DIR_PKG "/data", 0);
}

static void tick(void)
{
    lv_area_t d[LZ_APP_DIRTY_MAX];
    lz_rt_poll();
    lz_rt_take_dirty(d, LZ_APP_DIRTY_MAX);
    lz_rt_frame_shown();
    SDL_Delay(1);
}

/* until it ends or `ms` have passed; true = it ended by itself */
static bool run_for(unsigned ms)
{
    for(uint32_t t = SDL_GetTicks(); SDL_GetTicks() - t < ms; ) {
        tick();
        if(lz_rt_state() == LZ_RT_ENDED) return true;
    }
    return false;
}

static unsigned stop_ms(void)              /* how long until everything is back */
{
    uint32_t t = SDL_GetTicks();
    lz_rt_stop();
    while(lz_rt_state() != LZ_RT_OFF && SDL_GetTicks() - t < 10000) tick();
    return SDL_GetTicks() - t;
}

/* the script must finish with app.exit() */
static void good(const char *what, uint16_t perms, const char *src)
{
    check(start(src, perms) && run_for(9000) && !lz_rt_error()[0], what);
    stop_ms();
    if(lz_rt_sim_blocks) { check(false, "memory given back"); lz_rt_sim_blocks = 0; }
}

/* the script must be stopped, with this text in the message */
static void bad(const char *what, uint16_t perms, const char *want, const char *src)
{
    bool ended = (start(src, perms) || lz_rt_state() == LZ_RT_ENDED) && run_for(9000);
    if(!ended || !strstr(lz_rt_error(), want)) printf("  wanted \"%s\"\n", want);
    check(ended && strstr(lz_rt_error(), want), what);
    stop_ms();
    if(lz_rt_sim_blocks) { check(false, "memory given back"); lz_rt_sim_blocks = 0; }
}

static void test_sandbox(void)
{
    good("no files, OS, modules, bytecode or debug library", ALL,
         "for _, n in ipairs{'io','os','debug','package','require','load','loadstring','loadfile','dofile','collectgarbage'} do\n"
         "  assert(_G[n] == nil, n) end\n"
         "assert(string.dump == nil and ('x').dump == nil)\n"
         "for k in pairs(_G) do assert(k ~= 'lz' and k ~= '_LOADED', k) end\n"
         "app.exit()");
    good("setmetatable refuses __gc, and works otherwise", ALL,
         "assert(not pcall(setmetatable, {}, {__gc=function() while true do end end}))\n"
         "for i=1,20000 do local m = {} setmetatable({}, m) m.__gc = function() while true do end end end\n"   /* added later: Lua ignores it */
         "assert(setmetatable({}, {__index=function() return 7 end}).x == 7) app.exit()");
    good("no file outside the package", ALL,
         "for _, p in ipairs{'../secret.txt','/etc/passwd','a/../../secret.txt','..','','C:/x','a\\\\b','main.lua\\0x'} do\n"
         "  assert(not pcall(app.read, p), p) assert(not pcall(gfx.image, p), p) end\n"
         "assert(app.read('main.lua'):find('secret', 1, true)) app.exit()");
    good("no storage key that is a path", ALL,
         "for _, k in ipairs{'../x','a/b','','.','a.b','a\\0b',('k'):rep(25)} do assert(not pcall(storage.set, k, 1), k) end app.exit()");
    bad("bytecode is refused", ALL, "attempt to load a binary chunk", "\x1bLua junk");
}

static void test_permissions(void)
{
    uint16_t p = LZ_APP_PERM_DISPLAY;
    bad("storage without permission", p, "storage.set needs the \"storage\" permission", "storage.set('a', 1)");
    bad("time without permission", p, "sys.time needs the \"system_time\" permission", "sys.time()");
    bad("battery without permission", p, "sys.battery needs the \"battery\" permission", "sys.battery()");
    bad("input without permission", p, "need the \"input\" permission", "function on_key() end");
    good("time and battery with permission", ALL,
         "local d = sys.date() assert(sys.time() > 1700000000 and d.year >= 2024 and d.wday >= 1 and d.wday <= 7)\n"
         "assert(sys.battery() <= 100) assert(math.type(sys.ms()) == 'integer') app.exit()");
}

static void test_limits(void)
{
    const char *mem = "It used all of its 1024 KB of memory";
    bad("memory limit, table", ALL, mem, "local t = {} while true do t[#t+1] = {} end");
    bad("memory limit, string", ALL, mem, "local s = 'x' while true do s = s .. s end");
    good("a caught memory error leaves the app usable", ALL,
         "assert(not pcall(string.rep, 'x', 5000000)) local t = {} for i=1,1000 do t[i]=i end app.exit()");
    const char *late = "without finishing";
    bad("endless loop while loading", ALL, late, "while true do end");
    bad("endless loop in a frame", ALL, "more than 2 seconds", "function on_frame() while true do end end");
    bad("endless loop inside pcall", ALL, late, "function on_frame() while true do pcall(function() while true do end end) end end");
    bad("endless loop in a coroutine", ALL, late,
        "function on_frame() while true do coroutine.wrap(function() while true do pcall(error) end end)() end end");
    bad("endless loop in __close and xpcall handler", ALL, late,
        "local function f() while true do end end\n"
        "function on_frame() local x <close> = setmetatable({}, {__close=f}) xpcall(f, f) f() end");
    /* loops that stay inside one C function */
    bad("slow pattern", ALL, late, "function on_frame() (('a'):rep(3000)):find(('a-'):rep(12)..'b') end");
    bad("table.move without end", ALL, late, "function on_frame() table.move({}, 1, 2^31-2, 1, {}) end");
    bad("table.insert with a false length", ALL, late,
        "function on_frame() table.insert(setmetatable({}, {__len=function() return 2147483000 end}), 1, 0) end");
    bad("string.rep of nothing", ALL, late, "function on_frame() while true do (''):rep(2^31-1) end end");
    bad("only drawing", ALL, late, "function on_frame() while true do gfx.clear(1) end end");
    bad("only big strings", ALL, late, "function on_frame() local a = ('x'):rep(200000) while true do pcall(function() return a..a end) end end");
    bad("only storage", ALL, late, "function on_frame() while true do storage.set('a', 1) end end");
    /* the C stack */
    bad("recursion", ALL, "stack overflow", "local function f() return 1 + f() end f()");
    bad("nested brackets", ALL, "overflow", "local s = 'x' local t = " 
        "((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((((1");
    good("recursion through C functions is an error, not a crash", ALL,
         "local n = 0 local function f(s) n = n + 1 return (s:gsub('.', f)) end\n"
         "local ok, e = pcall(f, 'x') assert(not ok and (e:find('overflow') or e:find('too complex')), e) assert(n > 2, 'depth ' .. n)\n"
         "local m = setmetatable({}, {}) getmetatable(m).__index = function(t, k) return t[k .. 'x'] end\n"
         "assert(not pcall(function() return m.a end))\n"
         "local function g() return pcall(g) end g()\n"
         "local function s() table.sort({3,2,1}, function() s() return true end) end assert(not pcall(s))\n"
         "local function c() coroutine.wrap(c)() end assert(not pcall(c))\n"
         "assert(not pcall(string.find, ('a'):rep(500), ('(a'):rep(31)..('a?'):rep(500)))\n"
         "app.exit()");
}

/* CPU time between two checks. The T-Deck needs 30 times as long for a byte loop, and
 * 1000 times for copying and comparing (its memory is that slow). */
#define GAP_US (400 * slowness())
static unsigned slowness(void)          /* 1 = the computer the limits were measured on */
{
    static unsigned s;
    for(int k = 0; k < 3 && s != 1; k++) {
        volatile unsigned x = 0;
        uint32_t t = lz_rt_sim_cpu_us();
        for(unsigned i = 0; i < 2000000; i++) x += i;
        t = (lz_rt_sim_cpu_us() - t) / 2500 + 1;
        if(!s || t < s) s = t;
    }
    return s;
}

/* Scripts that want to keep running, or keep the CPU (a busy core 0 for 5 seconds
 * makes the T-Deck's watchdog restart it). They must end when their time is up, and
 * pause often until then.
 * Other programs, and on a rented computer other customers, can make a pause look
 * longer once. One of ours is as long every time: it counts if a second and a third
 * run show it as well. */
#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define SLOW_BUILD 1
#endif
#if __has_feature(thread_sanitizer)
#define NO_SIGNALS 1                /* it delays the one that plays "halt" */
#endif
#endif
#ifndef SLOW_BUILD
#define SLOW_BUILD 0
#endif
static void hostile(const char *what, const char *src)
{
    unsigned most = GAP_US * (strstr(src, "utf8.len") || strstr(src, "s:find") || strstr(src, "8191.5") ? 10 : 1);     /* not much memory, just slow */
    bool ok = true, often = false;
    for(int run = 0; run < 3 && ok && !often; run++) {
        if(run) stop_ms();
        lz_rt_sim_shared = 0;
        ok = start(src, ALL);
        uint32_t t = SDL_GetTicks();
        ok = ok && run_for(12000) && strstr(lz_rt_error(), "without finishing");
        ok = ok && SDL_GetTicks() - t < LZ_RT_LIMIT_FRAME_MS + 2000;
        often = SLOW_BUILD || (lz_rt_sim_gap < most && !lz_rt_sim_shared);
        if(!often || getenv("LZ_GAPS")) printf("  %s: %u us between two checks\n", what, (unsigned)lz_rt_sim_gap);
    }
    check(ok, what);
    check(often, "and it is checked often");
    check(SLOW_BUILD || lz_rt_sim_deep < 3000, "and stays inside its stack");
    stop_ms();
    if(lz_rt_sim_blocks) { check(false, "memory given back"); lz_rt_sim_blocks = 0; }
}

/* the same for a script that is hard to load, and ends by itself then */
static void hard_to_load(const char *what, const char *src)
{
    bool often = false;
    for(int run = 0; run < 3 && !often; run++) {
        good(what, ALL, src);
        often = SLOW_BUILD || lz_rt_sim_gap < GAP_US;
        if(!often || getenv("LZ_GAPS")) printf("  %s: %u us between two checks\n", what, (unsigned)lz_rt_sim_gap);
    }
    check(often, "and loading it is checked often");
}

static void test_hostile(void)
{
    /* calls in which Lua's own hook is off */
    hostile("endless message handler",
            "local function deep(n) if n > 0 then deep(n - 1) end return n end\n"
            "local function f() while true do end end\n"
            "function on_frame() deep(60) xpcall(f, f) end");
    hostile("endless __close in a coroutine",
            "local function f() while true do end end\n"
            "function on_frame() coroutine.wrap(function() local x <close> = setmetatable({}, {__close=f}) f() end)() end");
    hostile("__close that starts again and again",
            "local function f() local x <close> = setmetatable({}, {__close=function() f() end}) while true do end end\n"
            "function on_frame() while true do pcall(f) end end");

    /* a chain of coroutines that already ran once: each one resumed on top of the last */
    start("local n, co, deep = 190, {}, 0\n"
          "for i = 1, n do\n"
          "  co[i] = coroutine.create(function() coroutine.yield() deep = i local t = {i}\n"
          "    if co[i + 1] then assert(coroutine.resume(co[i + 1])) end end)\n"
          "  coroutine.resume(co[i]) end\n"
          "local ok, e = coroutine.resume(co[1])\n"
          "assert(not ok and e:find('C stack overflow') and deep > 5, tostring(e) .. deep) app.exit()", ALL);
    check(run_for(3000) && !lz_rt_error()[0], "a long chain of resumed coroutines is an error");
    printf("  app: resumed coroutines got %d B below the stack limit\n", lz_rt_sim_deep);
    check(SLOW_BUILD || lz_rt_sim_deep < 3000, "that keeps the stack inside its margin");
    stop_ms();

    /* much work in one instruction */
    #define EIGHT(s) s " " s " " s " " s " " s " " s " " s " " s
    hostile("sorting one long string", "local s = ('x'):rep(500000) local t = {} for i = 1, 4000 do t[i] = s end function on_frame() while true do table.sort(t) end end");
    hostile("comparing long strings", "local h = ('x'):rep(150000) local a, b, c = h .. 'yy', h .. 'yy' function on_frame() while true do " EIGHT("c = a < b") " end end");
    hostile("comparing strings of zeros", "local h = ('\\0'):rep(150000) local a, b, c = h .. 'yy', h .. 'yy' function on_frame() while true do " EIGHT("c = a < b") " end end");
    hostile("equality of long strings", "local h = ('x'):rep(200000) local a, b, c = h .. 'yy', h .. 'yy' function on_frame() while true do " EIGHT("c = a == b") " end end");
    hostile("next over an empty table", "local t = {} for i = 1, 8000 do t[i + 0.5] = true end for i = 1, 8000 do t[i + 0.5] = nil end local n = next function on_frame() while true do " EIGHT("n(t)") " end end");
    /* a string that does not fit: a full collection first, then the error */
    hostile("full collections", "local t = {} for i = 1, 7000 do t[i] = {} end local a = ('x'):rep(200000) local function f() return a .. a .. a .. a .. a end\n"
            "local p = pcall function on_frame() while true do " EIGHT("p(f)") " end end");
    hostile("joining long strings", "local a = ('x'):rep(120000) local c function on_frame() while true do " EIGHT("c = a .. a") " end end");
    hostile("a table that is counted again for each key",
            "local t = {} for i = 1, 8192 do t[i + 0.5] = 1 end local i = 1 function on_frame() while true do t[i + 0.5] = nil i = i + 1 t[i + 8191.5] = 1 end end");
    hostile("utf8.len", "local s, f = ('a'):rep(500000), utf8.len function on_frame() while true do " EIGHT("f(s)") " end end");
    hostile("string.packsize", "local s, f = ('b'):rep(500000), string.packsize function on_frame() while true do " EIGHT("f(s)") " end end");
    hostile("text without a match", "local s, p = ('x'):rep(300000), ('y'):rep(200000) function on_frame() while true do " EIGHT("s:find(p)") " end end");
    hostile("numbers with many digits", "local s, f = ('1'):rep(200000) .. '.5', tonumber function on_frame() while true do " EIGHT("f(s)") " end end");
    hostile("unpacking", "local t = {} for i = 1, 7000 do t[i] = i end local u = table.unpack function on_frame() while true do " EIGHT("u(t)") " end end");
    good("numbers of up to 200 characters", ALL,
         "assert(tonumber(('0'):rep(195)..'12.5') == 12.5 and tonumber(('0'):rep(250)) == nil and '10' + 5 == 15) app.exit()");

    /* keys that all belong in one place of the table: each search walks the whole chain */
    hostile("a long chain in a table", "local t = {} for i = 1, 4096 do t[i * 4095] = 1 end local x function on_frame() while true do " EIGHT("x = t[7]") " end end");
    hostile("a long chain that is built again", "local N = 8192 function on_frame() while true do local t = {} for i = 1, N + 1 do t[i * 16383] = 1 end end end");
    hostile("a chain of __index", "local t = {} for i = 1, 1998 do t = setmetatable({}, {__index = t}) end local x function on_frame() while true do " EIGHT("x = t.a") " end end");
    hostile("a chain of __newindex", "local t = setmetatable({}, {__newindex = function() end}) for i = 1, 1990 do t = setmetatable({}, {__newindex = t}) end function on_frame() while true do " EIGHT("t.a = 1") " end end");
    /* copies of long argument lists, and of what they return */
    hostile("many arguments", "local t = {} for i = 1, 3500 do t[i] = i end local n = select local function f(...) local a while true do " EIGHT("a = n('#', ...)") " end end function on_frame() f(table.unpack(t)) end");
    hostile("many results", "local t = {} for i = 1, 2500 do t[i] = i end local function g(...) return ... end local function f(...) while true do " EIGHT("g(g(...))") " end end function on_frame() f(table.unpack(t)) end");
    hostile("numbers that are hard to print", "local f, s = string.format, ('%.14g'):rep(200) local t = {} for i = 1, 200 do t[i] = 1.2345e-300 end local function g(...) while true do " EIGHT("f(s, ...)") " end end function on_frame() g(table.unpack(t)) end");
    hostile("numbers that are hard to read", "local s, f = ('7'):rep(190) .. 'e-300', tonumber function on_frame() while true do " EIGHT("f(s)") " end end");

    /* errors: their text names the variable, which is searched for in the program */
    static char src[LZ_RT_SOURCE_MAX];
    size_t n = (size_t)snprintf(src, sizeof src, "local p, z = pcall, 1 local function f() if z == 1 then goto e end ");
    while(n < sizeof src - 300) n += (size_t)snprintf(src + n, sizeof src - n, "do local a = z end ");
    snprintf(src + n, sizeof src - n, "::e:: local q = nil + z end function on_frame() while true do " EIGHT("p(f)") " end end");
    hostile("errors at the end of a long function", src);
    n = (size_t)snprintf(src, sizeof src, "function on_frame() while true do local a0");
    for(int i = 1; i < 190; i++) n += (size_t)snprintf(src + n, sizeof src - n, ",a%d", i);
    n += (size_t)snprintf(src + n, sizeof src - n, " local function g() return a0");
    for(int i = 1; i < 190; i++) n += (size_t)snprintf(src + n, sizeof src - n, ",a%d", i);
    snprintf(src + n, sizeof src - n, " end while true do local h = function() return a0,a1,a2,a3,a4,a5,a6,a7,a8,a9 end end end end");
    hostile("functions that share many variables", src);

    /* the parser: little source, much work */
    n = (size_t)snprintf(src, sizeof src, "local v0");
    for(int i = 1; i < 190; i++) n += (size_t)snprintf(src + n, sizeof src - n, ",v%d", i);
    for(int f = 0; f < 14; f++) {
        n += (size_t)snprintf(src + n, sizeof src - n, " local function f() local w0");
        for(int i = 1; i < 190; i++) n += (size_t)snprintf(src + n, sizeof src - n, ",w%d", i);
    }
    while(n < sizeof src - 700) n += (size_t)snprintf(src + n, sizeof src - n, " x=x");
    for(int f = 0; f < 14; f++) n += (size_t)snprintf(src + n, sizeof src - n, " end");
    snprintf(src + n, sizeof src - n, " for i = 1, 2000 do end app.exit()");
    hard_to_load("globals inside many functions", src);
    n = (size_t)snprintf(src, sizeof src, "do goto a0 ");
    for(int i = 0; n < sizeof src - 100; i++) n += (size_t)snprintf(src + n, sizeof src - n, "::a%d:: goto a%d ", i, i + 1);
    char *last = strrchr(src, 'a');
    snprintf(last, sizeof src - (size_t)(last - src), "%s ::%s:: end for i = 1, 2000 do end app.exit()", "zz", "zz");
    hard_to_load("gotos that lead to gotos", src);

    n = (size_t)snprintf(src, sizeof src, "local a = 1 if a == 2 then ");
    while(n < sizeof src - 80) n += (size_t)snprintf(src + n, sizeof src - n, "goto a ");
    snprintf(src + n, sizeof src - n, "end ::a:: for i = 1, 2000 do end app.exit()");
    hard_to_load("many gotos", src);
    n = (size_t)snprintf(src, sizeof src, "local a = 1 local b = a");
    while(n < sizeof src - 80) n += (size_t)snprintf(src + n, sizeof src - n, " and a");
    snprintf(src + n, sizeof src - n, " for i = 1, 2000 do end app.exit()");
    hard_to_load("a long condition", src);
}

/* a loop in C that never looks whether it should stop: a fault of ours, not of the script */
static void test_halt(void)
{
#ifndef NO_SIGNALS
    const char *loop = "function on_frame() while true do end end";
    lz_rt_sim_shared = 0;
    start(loop, ALL);
    run_for(200);
    __atomic_store_n(&lz_rt_sim_deaf, 1, __ATOMIC_RELAXED);
    uint32_t t = SDL_GetTicks();
    check(run_for(9000) && strstr(lz_rt_error(), "without finishing"), "a loop without checks is halted");
    check(SDL_GetTicks() - t < LZ_RT_LIMIT_FRAME_MS + 3000, "soon enough");
    check(lz_rt_sim_shared > 0, "and the idle task ran meanwhile");
    stop_ms();
    check(lz_rt_sim_blocks == 0, "its memory is given back");
    lz_rt_sim_deaf = 0;
    start(loop, ALL);
    run_for(200);
    __atomic_store_n(&lz_rt_sim_deaf, 1, __ATOMIC_RELAXED);
    check(stop_ms() < 3000 && lz_rt_state() == LZ_RT_OFF && lz_rt_sim_blocks == 0, "also when its screen is left");
    lz_rt_sim_deaf = 0;
    good("the next app runs as usual", ALL, "app.exit()");
#endif
}

static void test_heap(void)
{
    static uint64_t mem[4096];
    tlsf_t h = tlsf_create_with_pool(mem, sizeof mem);
    char *p = tlsf_malloc(h, 100);
    strcpy(p, "still here");
    check(!tlsf_realloc(h, p, tlsf_block_size_max()) && !tlsf_realloc(h, p, SIZE_MAX - 2) && tlsf_block_size(p) >= 100 &&
          !strcmp(p, "still here"), "growing a block to an impossible size fails");
}

static void test_errors(void)
{
    bad("syntax error with its line", ALL, "main.lua:2:", "local a = 1\nlocal = 2\n");
    bad("runtime error with its line", ALL, "main.lua:2: attempt to call a nil value (global 'nothing')", "function on_frame()\n nothing() end");
    bad("error value that is not text", ALL, "error value is a table", "error({})");
    bad("error in a key handler", ALL, "main.lua:1: ouch", "function on_start() app.fps(60) end function on_frame() error('ouch') end");
    bad("callback that is not a function", ALL, "on_frame must be a function", "on_frame = 5");
    bad("bad drawing arguments", ALL, "bad argument #1 to 'rect'", "gfx.rect('left', 1, 1, 1, 1)");
    bad("damaged picture", ALL, "is not a BMP image", "gfx.image('main.lua')");
    bad("missing picture", ALL, "cannot read none.bmp: there is no such file", "gfx.image('none.bmp')");
    /* pictures with lengths and sizes that lie */
    uint8_t bmp[54 + 16];
    memset(bmp, 0, sizeof bmp);
    bmp[0] = 'B'; bmp[1] = 'M'; bmp[10] = 54; bmp[18] = 2; bmp[22] = 2; bmp[28] = 24;
    bmp[54] = 255; bmp[56] = 255;                         /* bottom left: magenta */
    put_file(DIR_PKG "/ok.bmp", bmp, sizeof bmp);
    put_file(DIR_PKG "/cut.bmp", bmp, sizeof bmp - 1);
    bmp[10] = 0xF0; bmp[13] = 0xFF; put_file(DIR_PKG "/off.bmp", bmp, sizeof bmp); bmp[10] = 54; bmp[13] = 0;
    bmp[25] = 0x80; put_file(DIR_PKG "/neg.bmp", bmp, sizeof bmp); bmp[25] = 0;
    bmp[18] = 0; bmp[19] = 9; put_file(DIR_PKG "/wide.bmp", bmp, sizeof bmp);
    good("pictures", ALL,
         "local w, h = gfx.image('ok.bmp'):size() assert(w == 2 and h == 2)\n"
         "for _, n in ipairs{'cut','off','neg','wide'} do assert(not pcall(gfx.image, n..'.bmp'), n) end app.exit()");
}

static void test_room(void)
{
    uint32_t was = lz_rt_sim_internal;
    lz_rt_sim_internal = LZ_RT_STACK_BYTES + LZ_RT_INTERNAL_SPARE - 1;
    bad("no start with little internal memory", ALL, "not enough free memory", "app.exit()");
    lz_rt_sim_internal = was;
    good("starts again afterwards", ALL, "app.exit()");
}

static void test_storage(void)
{
    char data[80];
    sim_reset_dir(DIR_PKG "/data");
    good("storage keeps values", ALL,
         "storage.set('n', 41) storage.set('f', 0.1) storage.set('b', false) storage.set('s', 'a\\0b\\n')\n"
         "storage.set('gone', 1) storage.set('gone', nil) app.exit()");
    good("storage after a restart", ALL,
         "assert(storage.get('n') == 41 and math.type(storage.get('n')) == 'integer' and storage.get('f') == 0.1)\n"
         "assert(storage.get('b', true) == false and storage.get('s') == 'a\\0b\\n')\n"
         "assert(storage.get('gone') == nil and storage.get('gone', 5) == 5) app.exit()");
    good("storage limits", ALL,
         "assert(not pcall(storage.set, 'x', ('x'):rep(4096))) assert(not pcall(storage.set, 'x', {}))\n"
         "function on_start() i = 0 end\n"
         "function on_frame() i = i + 1 local ok, e = pcall(storage.set, 'big'..i, ('x'):rep(4095))\n"
         "  if not ok then assert(i == 17 and e:find('64 KB'), i..' '..e) app.exit() end end");
    /* closed while a value is being saved: what the script handed over is not lost */
    int lost = 0;
    for(int i = 0; i < 40; i++) {
        char src[160], want[16], v[16] = "";
        snprintf(src, sizeof src, "function on_frame() if not done then done = true storage.set('a', %d) storage.set('v', %d) end end", i, i);
        snprintf(want, sizeof want, "n%d", i);
        start(src, ALL);
        while(!lz_rt_sim_saving(2)) tick();             /* the second one waits: four writes a second at most */
        for(int k = 0; k < i % 8; k++) tick();
        stop_ms();
        FILE *f = fopen(DIR_PKG "/data/v.kv", "rb");
        if(f) { v[fread(v, 1, sizeof v - 1, f)] = 0; fclose(f); }
        lost += strcmp(v, want) != 0;
    }
    check(!lost, "a save goes on when the app is closed");
    /* power lost after the old value was removed: the new one is still found */
    snprintf(data, sizeof data, DIR_PKG "/data/n");
    char a[96], b[96];
    snprintf(a, sizeof a, "%s.kv", data);
    snprintf(b, sizeof b, "%s.new", data);
    rename(a, b);
    good("storage after power loss while saving", ALL, "assert(storage.get('n') == 41) app.exit()");
}

/* ---- the card fails, is pulled out, or has to be started again ---- */

#define BEST DIR_PKG "/data/best"

/* The value that an app finds from now on, "" = none */
static const char *saved(void)
{
    static char v[LZ_RT_VALUE_MAX + 1];
    FILE *f = fopen(BEST ".kv", "rb");
    if(!f) f = fopen(BEST ".new", "rb");
    size_t n = f ? fread(v, 1, sizeof v - 1, f) : 0;
    if(f) fclose(f);
    v[n] = 0;
    return v;
}

static void spin(void)                     /* tick() without a rest */
{
    lv_area_t d[LZ_APP_DIRTY_MAX];
    lz_rt_poll();
    lz_rt_take_dirty(d, LZ_APP_DIRTY_MAX);
    lz_rt_frame_shown();
    SDL_Delay(0);
}

static char g_xs[3501], g_ys[3801];
static const struct {
    const char *what, *kv, *nw;            /* what is on the card before: best.kv, best.new */
    const char *src;
    const char *was, *now;                 /* the value before, and after a run without an error */
    const char *half;                      /* a save that was cut off: best.tmp */
} CASES[] = {
    { "a value is read", "n100", NULL, "assert(storage.get('best', 'none') == 100, 'LOST') app.exit()", "n100", "n100" },
    { "a value is read after an interrupted save", NULL, "n100", "assert(storage.get('best', 'none') == 100, 'LOST') app.exit()", "n100", "n100" },
    { "a lower score comes", "n100", NULL, "if 50 > storage.get('best', 0) then storage.set('best', 50) end app.exit()", "n100", "n100" },
    { "a better score is saved", "n100", NULL, "if 200 > storage.get('best', 0) then storage.set('best', 200) end app.exit()", "n100", "n200" },
    { "a score is saved after an interrupted save", NULL, "n100", "storage.set('best', 200) app.exit()", "n100", "n200" },
    { "a score is saved over a leftover", "n100", "n1", "storage.set('best', 200) app.exit()", "n100", "n200" },
    { "the first score is saved", NULL, NULL, "storage.set('best', 200) app.exit()", "", "n200" },
    { "a long value is saved", g_xs, NULL, "storage.set('best', ('y'):rep(3799)) app.exit()", g_xs, g_ys },
    { "the first long value is saved", NULL, NULL, "storage.set('best', ('y'):rep(3799)) app.exit()", "", g_ys },
    { "half of a first save is no value", NULL, NULL, "assert(storage.get('best', 'none') == 'none', 'HALF') app.exit()", "", "", "n1" },
    { "half of a save changes nothing", "n100", NULL, "assert(storage.get('best', 'none') == 100, 'LOST') app.exit()", "n100", "n100", "n1" },
    { "a score is saved over half of a save", NULL, NULL, "storage.set('best', 200) app.exit()", "", "n200", "n1" },
    { "a value is deleted", "n100", "n1", "storage.set('best', nil) app.exit()", "n100", "" },
    { "a file of the app is read", "n100", NULL, "assert(#app.read('big.txt') == 9000, 'LOST') app.exit()", "n100", "n100" },
};
#define CASE_N ((int)(sizeof CASES / sizeof CASES[0]))

static void card_case(int c)
{
    remove(BEST ".kv");
    remove(BEST ".new");
    remove(BEST ".tmp");
    if(CASES[c].half) put_file(BEST ".tmp", CASES[c].half, strlen(CASES[c].half));
    if(CASES[c].kv) put_file(BEST ".kv", CASES[c].kv, strlen(CASES[c].kv));
    if(CASES[c].nw) put_file(BEST ".new", CASES[c].nw, strlen(CASES[c].nw));
}

/* until the app is gone. `again`: at every step somebody wants to start the card again */
static bool card_run(const char *src, bool again, int *refused, int *restarted)
{
    static char text[4096];                /* more than one step to load */
    int n = snprintf(text, sizeof text, "%s\n--", src);
    memset(text + n, 'x', 3000);
    text[n + 3000] = 0;
    start(text, ALL);
    for(uint32_t t = SDL_GetTicks(); lz_rt_state() != LZ_RT_ENDED && SDL_GetTicks() - t < 8000; ) {
        spin();
        if(!again) continue;
        int r = lz_store_card_again();
        if(r < 0) ++*refused; else ++*restarted;
    }
    bool ended = lz_rt_state() == LZ_RT_ENDED;
    lz_rt_stop();
    while(lz_rt_state() != LZ_RT_OFF) spin();
    return ended;
}

/* What went wrong, or NULL */
static const char *card_wrong(int c, bool ended, bool fault)
{
    const char *e = lz_rt_error(), *v = saved();
    if(!ended) return "it never ended";
    if(strstr(e, "LOST")) return "a value counted as missing";
    if(strstr(e, "HALF")) return "half of a value counted";
    if(e[0] && !strstr(e, "SD card") && !strstr(e, "cannot be read") && !strstr(e, "not be deleted")) return "the message does not name the card";
    if(e[0] && !fault) return "it stopped";
    if(!e[0] && strcmp(v, CASES[c].now) != 0) return "told that it is saved, but it is not";
    if(strcmp(v, CASES[c].now) != 0 && strcmp(v, CASES[c].was) != 0) return "the value is lost";
    if(cf_broken) return cf_broken_why;
    if(cf_open_files() || lz_card_in_use()) return "a file is still open";
    return lz_rt_sim_blocks ? "memory is not given back" : NULL;
}

static void test_card(void)
{
    static const struct { int plan; const char *what; } FAULTS[] = {
        { CF_READ, "one read fails" }, { CF_READS, "nothing can be read any more" }, { CF_WRITE, "one write fails" },
        { CF_LATE, "one write is done, but reports an error" }, { CF_PULL, "the card is pulled out" },
        { CF_PULL, "the card is pulled out, and started again without it" },
    };
    char t[200], big[9000];
    memset(big, 'b', sizeof big);
    put_file(DIR_PKG "/big.txt", big, sizeof big);
    memset(g_xs, 'x', sizeof g_xs - 1); g_xs[0] = 's';
    memset(g_ys, 'y', sizeof g_ys - 1); g_ys[0] = 's';
    cf_clear();
    cf_broken = 0;
    for(int c = 0; c < CASE_N; c++) {
        int refused = 0, restarted = 0;
        card_case(c);
        bool ended = card_run(CASES[c].src, true, &refused, &restarted);
        const char *wrong = card_wrong(c, ended, false);
        if(!wrong && (!refused || !restarted)) wrong = "nothing was tried";
        snprintf(t, sizeof t, "%s, and the card is wanted at every step: %s", CASES[c].what, wrong ? wrong : "");
        check(!wrong, t);
        cf_broken = 0;
        for(unsigned f = 0; f < sizeof FAULTS / sizeof FAULTS[0]; f++) {
            bool gone = f == sizeof FAULTS / sizeof FAULTS[0] - 1;
            wrong = NULL;
            int n = 1;
            for(; !wrong && n < 200; n++) {
                card_case(c);
                cf_plan(FAULTS[f].plan, n);
                ended = card_run(CASES[c].src, false, NULL, NULL);
                bool hit = cf_plan_hit();
                if(gone) lz_store_card_again();         /* fails: nothing is mounted now */
                cf_clear();
                if(gone && lz_store_card_again() <= 0) wrong = "the card does not start again";
                if(!wrong) wrong = card_wrong(c, ended, true);
                cf_broken = 0;
                if(!hit) break;
            }
            snprintf(t, sizeof t, "%s, and %s, step %d: %s", CASES[c].what, FAULTS[f].what, n, wrong ? wrong : "");
            check(!wrong, t);
        }
    }

    /* a script that takes an error for "no value": what cannot be read is not replaced */
    card_case(0);
    cf_set("best.kv", -1, 0);
    bool ended = card_run("local ok, v = pcall(storage.get, 'best', 0) if not ok then v = 0 end\n"
                          "local set, e = pcall(storage.set, 'best', 50) assert(not ok and not set and e:find('cannot be read'), e) app.exit()", false, NULL, NULL);
    cf_clear();
    check(ended && !lz_rt_error()[0] && !strcmp(saved(), "n100"), "a value that cannot be read is not replaced");
#ifndef _WIN32
    cf_set("best.kv", 0, 0);               /* it can be opened, but gives nothing */
    ended = card_run("assert(not pcall(storage.get, 'best')) assert(not pcall(storage.set, 'best', 50)) app.exit()", false, NULL, NULL);
    cf_clear();
    check(ended && !lz_rt_error()[0] && !strcmp(saved(), "n100"), "also when it only fails while it is read");
#endif
    cf_set("best.kv", 0, 0);
    ended = card_run("storage.set('best', nil) assert(storage.get('best') == nil) app.exit()", false, NULL, NULL);
    cf_clear();
    check(ended && !lz_rt_error()[0] && !saved()[0], "but the script can delete it");
    cf_set("big.txt", -1, 0);
    bad("a file of the app that cannot be read says why", ALL, "big.txt: the SD card cannot be read", "app.read('big.txt')");
    cf_clear();

    /* loop() waits for the card for longer than a frame may take: that is not the script's time */
    start("function on_frame() if done then app.exit() end done = true storage.set('a', 1) end", ALL);
    while(!lz_rt_sim_saving(1)) tick();
    cf_restart_ms = LZ_RT_LIMIT_FRAME_MS + 500;
    check(lz_store_card_again() == 1, "the card is started again before a save");
    cf_restart_ms = 0;
    check(run_for(3000) && !lz_rt_error()[0], "and the app is not stopped for it");
    stop_ms();
    cf_clear();
}

static void test_drawing(void)
{
    /* every call with positions far outside, then exact pixels of a few shapes */
    check(start("function on_start()\n"
                "  local far = {-1e9, -4000, -7, 0, 5, 319, 320, 1e9, 0/0, 1/0}\n"
                "  local s = gfx.sprite({'ab','b.'}, {a=0xFFFFFF, b=0xFF00FF})\n"
                "  for _, x in ipairs(far) do for _, y in ipairs(far) do for _, w in ipairs(far) do\n"
                "    gfx.rect(x, y, w, w, 1) gfx.frame(x, y, w, w, 1) gfx.round(x, y, w, w, w, 1) gfx.circle(x, y, w, 1)\n"
                "    end gfx.line(x, y, y, x, 1) gfx.text(x, y, 'Ag\\xC3\\n\\xFF', 1, 40) gfx.draw(s, x, y, 16) end end\n"
                "  gfx.clear(0) gfx.rect(10, 20, 3, 2, 0xFF0000) gfx.draw(s, 100, 100) gfx.clip(200, 0, 5, 5) gfx.clear(0x00FF00) gfx.clip()\n"
                "  gfx.text(20, 60, 'Hello', 0xFFFFFF, 20)\n"
                "end", ALL), "drawing starts");
    check(!run_for(1500), "drawing far outside the canvas");
    const lv_color_t *c = lz_rt_canvas();
    #define PX(x, y) (c ? c[(y) * LZ_APP_W + (x)].full : 1)
    check(PX(10, 20) == 0xF800 && PX(12, 21) == 0xF800 && !PX(13, 20) && !PX(10, 22) && !PX(9, 20), "rectangle pixels");
    check(PX(100, 100) == 0xFFFF && PX(101, 100) == 0xF81E && !PX(101, 101), "sprite pixels, one see-through");
    check(PX(200, 0) == 0x07E0 && PX(204, 4) == 0x07E0 && !PX(205, 0) && !PX(199, 0), "clip area");
    int ink = 0;
    for(int y = 60; y < 85; y++) for(int x = 20; x < 80; x++) ink += PX(x, y) != 0;
    check(ink > 150 && ink < 800, "text");
    stop_ms();
}

static void test_input(void)
{
    good("no input before it is asked for", ALL, "app.exit()");
    check(start("log = '' function on_key(k) log = log..k..' ' return k == 'back' and #log < 30 end\n"
                "function on_touch(k,x,y) log = log..k..x..','..y..' '\n"
                "  if k == 'up' then assert(log == 'a back down5,6 move9,9 up9,9 ', log) app.exit() end end", ALL), "input starts");
    run_for(200);
    lz_rt_key("a"); lz_rt_key("back"); lz_rt_touch("down", 5, 6); lz_rt_touch("move", 7, 7); lz_rt_touch("move", 9, 9); lz_rt_touch("up", 9, 9);
    check(run_for(1000) && !lz_rt_error()[0] && !lz_rt_wants_back(), "keys and touches in order, moves joined");
    stop_ms();
    start("function on_key() end", ALL);
    run_for(200);
    lz_rt_key("back"); run_for(150);
    check(lz_rt_wants_back() && !lz_rt_wants_back(), "back that the script does not take goes to the OS");
    stop_ms();
    start("function on_key() return true end function on_frame() if sys.ms() then while true do end end end", ALL);
    run_for(900);
    check(!lz_rt_key("back"), "back leaves a script that hangs");
    check(stop_ms() < 500, "a hanging script is gone at once when left");
    check(lz_rt_sim_blocks == 0, "and its memory too");
}

static void test_repeat(void)
{
    unsigned worst = 0;
    lz_rt_stats_t first = { 0 }, s = { 0 };
    for(int i = 0; i < 100; i++) {
        start("local t = {} for i=1,3000 do t[i] = {i} end function on_frame() gfx.clear(sys.ms()) end", ALL);
        run_for(i % 10 == 0 ? 60 : 10);                    /* also stopped while loading and starting */
        unsigned ms = stop_ms();
        if(ms > worst) worst = ms;
        lz_rt_stats(&s);
        if(i == 0) first = s;
    }
    check(lz_rt_sim_blocks == 0 && worst < 500, "100 starts: everything given back, quickly");
    printf("  app: 100 starts, slowest stop %u ms, peak %u KB (first %u KB)\n", worst,
           (unsigned)(s.mem_peak / 1024), (unsigned)(first.mem_peak / 1024));
}

/* ---- the samples, through the real UI ---- */

static void copy_file(const char *from, const char *to)
{
    FILE *a = fopen(from, "rb"), *b = a ? fopen(to, "wb") : NULL;
    int c;
    while(b && (c = fgetc(a)) != EOF) fputc(c, b);
    if(b) fclose(b);
    if(a) fclose(a);
}

static void ui_tick(void)
{
    lz_svc_loop();
    lz_svc_ui_poll(false);
    lv_timer_handler();
    SDL_Delay(2);
}
static void ui_run(unsigned ms) { for(uint32_t t = SDL_GetTicks(); SDL_GetTicks() - t < ms; ) ui_tick(); }

static const char *g_more;                 /* a few lines for the end of its program */

static bool open_sample(const char *datadir, const char *folder, const char *id)
{
    char dir[160], from[200], to[200];
    snprintf(dir, sizeof dir, "%s/apps/%s", datadir, folder);
    mkdir(dir, 0755);
    static const char *const files[] = { "main.lua", "manifest.json" };
    for(int i = 0; i < 2; i++) {
        snprintf(from, sizeof from, "examples/local-apps/%s/%s", folder, files[i]);
        snprintf(to, sizeof to, "%s/%s", dir, files[i]);
        copy_file(from, to);
        FILE *f = !i && g_more ? fopen(to, "ab") : NULL;
        if(f) { fputs(g_more, f); fclose(f); }
    }
    lz_svc_apps_rescan();
    lz_local_app_t *l = lz_app_lists()->apps;
    int n = lz_svc_scan_apps(l, LZ_MAX_LOCAL_APPS);
    for(int i = 0; i < n; i++) if(!strcmp(l[i].id, id)) {
        S.view = LZ_V_HOME; S.nav_depth = 0; S.focus = 0;
        lz_rebuild();
        lz_open_local_app(&l[i]);
        for(int k = 0; k < 500 && !lz_rt_canvas(); k++) ui_tick();
        ui_run(200);
        return true;
    }
    return false;
}

static void typed(const char *s) { for(; *s; s++) lz_ui_key(LZ_K_CHAR, *s); ui_run(120); }

static void shot(void (*bmp)(const char *), const char *dir, const char *name)
{
    char p[512];
    if(!bmp) return;
    snprintf(p, sizeof p, "%s/%s.bmp", dir, name);
    bmp(p);
    printf("wrote %s\n", p);
}

static void test_samples(const char *datadir, void (*bmp)(const char *), const char *dir)
{
    char path[200], v[64] = "";
    check(open_sample(datadir, "pocket-calc", "calc.pocket") && S.view == LZ_V_LOCALAPP_RUN && lz_rt_canvas(), "Pocket Calc opens");
    check(!S.local_app_run.error[0], "without an error from the 0.1 limits");
    typed("(1.5+2)*-4/0.7");
    shot(bmp, dir, "app-calc-typing");
    lz_ui_key(LZ_K_ENTER, 0);
    ui_run(600);
    shot(bmp, dir, "app-calc-result");
    snprintf(path, sizeof path, "%s/apps/pocket-calc/data/last.kv", datadir);
    FILE *f = fopen(path, "rb");
    if(f) { v[fread(v, 1, sizeof v - 1, f)] = 0; fclose(f); }
    check(strcmp(v, "s-20") == 0, "Pocket Calc: (1.5+2)*-4/0.7 = -20, saved");
    lz_ui_key(LZ_K_UP, 0); lz_ui_key(LZ_K_LEFT, 0); ui_run(100);
    typed("");
    shot(bmp, dir, "app-calc-focus");
    typed("C1/0"); lz_ui_key(LZ_K_ENTER, 0); ui_run(200);
    shot(bmp, dir, "app-calc-error");
    typed("C5"); lz_ui_key(LZ_K_DEL, 0); ui_run(150);
    check(S.view == LZ_V_LOCALAPP_RUN, "backspace deletes a digit");
    lz_ui_key(LZ_K_DEL, 0); ui_run(150);
    check(S.view == LZ_V_HOME && lz_rt_state() == LZ_RT_OFF && lz_rt_sim_blocks == 0, "and leaves when there is none");

    check(open_sample(datadir, "brick-out", "bricks.game") && lz_rt_canvas(), "Brick Out opens");
    shot(bmp, dir, "app-bricks-serve");
    lz_ui_key(LZ_K_ENTER, 0);
    unsigned built = lz_rebuild_count();
    lz_rt_stats_t a, b;
    lz_rt_stats(&a);
    uint32_t t0 = SDL_GetTicks();
    ui_run(900);
    shot(bmp, dir, "app-bricks-play");
    int threads = lz_svc_thread_count_all();
    sim_inject_mt_channel_text("hello from the ridge");
    sim_inject_mt_dm_to_us("Ridge Hiker", "still there?");
    ui_run(1000);
    lz_rt_stats(&b);
    unsigned fps = (b.frames - a.frames) * 1000u / (SDL_GetTicks() - t0);
    printf("  app: Brick Out %u fps in the simulator, %u KB used, peak %u KB\n", fps, (unsigned)(b.mem_used / 1024), (unsigned)(b.mem_peak / 1024));
    check(fps >= 40, "Brick Out runs smoothly");
    check(lz_svc_thread_count_all() >= threads && lz_rebuild_count() == built && lz_rt_state() == LZ_RT_RUNNING,
          "messages arrive while the app runs, and do not disturb it");
    lz_lock();
    ui_run(200);
    check(S.view == LZ_V_LOCK && lz_rt_state() == LZ_RT_OFF && lz_rt_sim_blocks == 0, "locking ends the app");

    /* an app that fails shows why, and one key goes home */
    snprintf(path, sizeof path, "%s/apps/brick-out", datadir);
    open_sample(datadir, "brick-out", "bricks.game");
    lz_ui_key(LZ_K_BACK, 0);
    ui_run(100);
    snprintf(path, sizeof path, "%s/apps/brick-out/main.lua", datadir);
    put_file(path, "function on_frame()\n  score = score + 1\nend", 43);
    lz_open_local_app(&S.local_app_sel);
    ui_run(400);
    check(S.view == LZ_V_LOCALAPP_RUN && lz_rt_state() == LZ_RT_ENDED && strstr(lz_rt_error(), "main.lua:2"), "a failed app says where");
    shot(bmp, dir, "app-error");
    lz_ui_key(LZ_K_ENTER, 0);
    ui_run(50);
    check(S.view == LZ_V_HOME && lz_rt_state() == LZ_RT_OFF, "and closes to Home");
    put_file(path, "function on_key() return true end\nfunction on_frame() while true do end end", 75);
    lz_open_local_app(&S.local_app_sel);
    ui_run(300);
    lz_ui_key(LZ_K_BACK, 0);
    check(S.view == LZ_V_HOME, "an endless loop can be left at once");
    lz_open_local_app(&S.local_app_sel);                /* the old one is still closing */
    ui_run(4000);
    check(lz_rt_state() == LZ_RT_ENDED && strstr(lz_rt_error(), "2 seconds"), "and opened again, it is stopped by the limit");
    shot(bmp, dir, "app-endless");
    lz_ui_key(LZ_K_DEL, 0);
    ui_run(50);
    check(S.view == LZ_V_HOME && lz_rt_sim_blocks == 0, "nothing left behind");
}

#ifndef _WIN32
/* The best score is 100 and cannot be read. A game with one ball begins with `score`. */
static void bricks(const char *datadir, int score, bool heals, bool saves, const char *what)
{
    char path[200], more[400], v[16] = "";
    snprintf(more, sizeof more, "\nscore, lives, level, pad_w = %d, 1, 40, 2\nlocal f, n = on_frame, 0\n"
             "function on_frame(dt) f(dt) n = n + 1\n  if state == 'serve' and n > 60 then on_key('ok') move_to(400) end\n"
             "  if state == 'over' then app.exit() end\nend\n", score);
    snprintf(path, sizeof path, "%s/apps/brick-out/data/best.kv", datadir);
    put_file(path, "n100", 4);
    cf_clear();
    cf_set("best.kv", 0, 0);
    g_more = more;
    check(open_sample(datadir, "brick-out", "bricks.game") && lz_rt_canvas(), "Brick Out opens without its best score");
    g_more = NULL;
    if(heals) cf_clear();
    for(uint32_t t = SDL_GetTicks(); S.view != LZ_V_HOME && SDL_GetTicks() - t < 6000; ) ui_tick();
    cf_clear();
    FILE *f = fopen(path, "rb");
    if(f) { v[fread(v, 1, sizeof v - 1, f)] = 0; fclose(f); }
    check(S.view == LZ_V_HOME && v[0] == 'n' && (saves ? atoi(v + 1) >= score : !strcmp(v, "n100")), what);
}

static void test_samples_card(const char *datadir)
{
    bricks(datadir, 500, false, false, "Brick Out: a best score that cannot be read is not replaced");
    bricks(datadir, -900, true, false, "Brick Out: nor by a lower one when the card works again");
    bricks(datadir, 500, true, true, "Brick Out: a better one is saved then");

    char path[200], v[16] = "";
    snprintf(path, sizeof path, "%s/apps/pocket-calc/data/last.kv", datadir);
    put_file(path, "s-20", 4);
    cf_set("last.kv", 0, 0);
    check(open_sample(datadir, "pocket-calc", "calc.pocket") && lz_rt_canvas(), "Pocket Calc opens without its last result");
    typed("1+1");
    lz_ui_key(LZ_K_ENTER, 0);
    ui_run(200);
    check(S.view == LZ_V_LOCALAPP_RUN && lz_rt_state() == LZ_RT_RUNNING, "and calculates");
    lz_lock();
    ui_run(200);
    cf_clear();
    FILE *f = fopen(path, "rb");
    if(f) { v[fread(v, 1, sizeof v - 1, f)] = 0; fclose(f); }
    check(!strcmp(v, "s-20"), "and leaves the last one alone");
}
#endif

int app_rt_selftest(const char *datadir, void (*bmp)(const char *), const char *shot_dir)
{
    bool card_only = getenv("LZ_CARD_ONLY") != NULL;       /* a quick look at what a failing card does */
    if(!bmp) {
        sim_reset_dir(DIR_ROOT);
        mkdir(DIR_PKG, 0755);
        mkdir(DIR_PKG "/data", 0755);
        put_file(DIR_ROOT "/secret.txt", "secret", 6);
        test_card();
    }
    if(!bmp && !card_only) {
        test_sandbox();
        test_permissions();
        test_limits();
        test_hostile();
        test_halt();
        test_heap();
        test_errors();
        test_room();
        test_storage();
        test_drawing();
        test_input();
        test_repeat();
    }
    if(!bmp) sim_reset_dir(DIR_ROOT);
    test_samples(datadir, bmp, shot_dir);
#ifndef _WIN32
    if(!bmp) test_samples_card(datadir);
#endif
    if(fails) printf("\nAPP RUNTIME: %d of %d FAILED\n", fails, checks);
    else printf("\nAPP RUNTIME: all passed (%d checks)\n", checks);
    return fails;
}
