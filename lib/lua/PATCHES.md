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
| `lmem.c` | no emergency collection while `lz_lua_stopping` | stopping a script stays quick |
| `lz_limits.h/.c` | new: `LZ_TICK`, `lz_lua_stack_limit`, `lz_lua_seed` | |
| `lstate.c`, `ldo.c`, `lstrlib.c` | also report "C stack overflow" by the real stack address, once per error so that the error handler can run | the app task has a small stack; counting calls alone cannot protect it |
| `lstrlib.c`, `ltablib.c` | `LZ_TICK` in loops that can run very long in C | the instruction hook does not fire inside them, so a slow pattern or `table.move` could not be stopped |

To update: unpack the new release, copy the same files, redo the table above and
run `program --selftest` (the "app runtime" part tests every one of these).
