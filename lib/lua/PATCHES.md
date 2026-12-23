# Lua 5.4.9, as used by LimitlezzOS

Source: https://www.lua.org/ftp/lua-5.4.9.tar.gz
SHA-256: `2335b6c582a52654f94612bf10d2f4672805d05329aa6568b1d8cd9e5c6fb8e6`

Left out: `lua.c`, `luac.c`, `linit.c`, `loadlib.c`, `liolib.c`, `loslib.c`,
`ldblib.c`. Apps must not reach files, the OS, modules or the debug library, so
that code is not in the firmware at all.

Changes (all in the files named here; compare with the tarball to see them):

| File | Change | Why |
| --- | --- | --- |
| `luaconf.h` | 32-bit integers, floats stay `double` | fast integers on the ESP32-S3, no surprises with decimals |
| `luaconf.h` | `LUAI_MAXSTACK` 1000000 -> 8000 | endless recursion gives "stack overflow" instead of eating the app's memory |
| `luaconf.h`, `lmathlib.c` | random seed comes from `lz_lua_seed` | the clock may not be set |
| `luaconf.h` | `table.sort` picks its pivot with `lz_lua_seed`, not `time()` and `clock()` | the C library's `time()` takes a lock; a task that is deleted while it holds one would block everybody |
| `lz_limits.h/.c` | new: `LZ_TICK`, `lz_lua_stack_limit`, `lz_lua_seed`, `LZ_NUMERAL_MAX` | |
| `lstate.c`, `ldo.c`, `lstrlib.c`, `ltablib.c` | also report "C stack overflow" by the real stack address (in `lua_resume` too), once per error so that the error handler can run | the app task has a small stack; counting calls alone cannot protect it |
| `lapi.c`, `lcode.c`, `ldebug.c`, `ldo.c`, `lfunc.c`, `lgc.c`, `lobject.c`, `lparser.c`, `lstring.c`, `lstrlib.c`, `ltable.c`, `ltablib.c`, `ltm.c`, `lvm.c` | `LZ_TICK(n)` in every loop whose length a script can multiply: string comparison and joining, patterns, sorting, garbage collection, the parser, keys that share one place in a table, tables that grow, chains of `__index` and `__newindex`, long lists of arguments and results, numbers to text and back | the instruction hook does not fire there, so a script could not be stopped and the watchdog would restart the device |
| `lobject.c` | text longer than 200 characters is not a number | `strtod` needs time squared to the length, and memory outside the app's own |

`LZ_TICK` may leave the whole of Lua with one `longjmp`: the app is over then, and
its memory is thrown away as a whole. That is why it can stand anywhere, and why
a script has no way to catch it. It needs no `lua_State`.

Every change carries `LimitlezzOS` or a name with `LZ_`/`lz_`. Checked
on 2026-12-22 against the archive above: nothing else differs.

To update: unpack the new release, copy the same files, redo the table above and
run `program --selftest` (the "app runtime" part tests every one of these).
