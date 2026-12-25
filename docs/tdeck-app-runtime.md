# App runtime: apps that run code

Local apps with `"api_version": "0.2"` are programs written in Lua. This page
records why Lua was chosen, how the runtime works and what it costs. How to
write an app is in [`tdeck-app-developer-guide.md`](tdeck-app-developer-guide.md).

Labels: **measured** (build output or a run on a Mac), **published** (somebody
else's measurement), **calculated**. Nothing here was measured on a T-Deck yet.

## Decision

**Lua 5.4.9, in the source tree, with small patches.** It is the only option
where an author needs nothing but a text editor and the firmware can still limit
memory, time and access. A WebAssembly interpreter is about four times faster but
asks every author for a compiler toolchain. Native code is faster still and
cannot be contained at all.

Lua 5.4.9 and not 5.5.1: on the day of the choice (December 2026) the
[bug list](https://www.lua.org/bugs.html) had 12 open entries for 5.5.1, some of
them memory errors, and none for 5.4.9. The other side of that: 5.4 is a finished
series, so a new bug may have to be fixed here.

## Comparison

| | Lua 5.4 | wasm3 | WAMR | Native ELF (Espressif `elf_loader`) |
| --- | --- | --- | --- | --- |
| Interpreter code | 119 KB `-Os`, 131 KB `-O2` (measured) | 167 / 188 KB (measured, without its WASI file) | about 56-59 KB on Cortex-M4F, about 480 KB on ESP32-C6 (both published, very different set-ups) | small |
| Speed | 1x | about 4x Lua: fib(40) 3.8 s against 16.7 s for Lua 5.1 on a PC (published) | 48x slower than native on a Raspberry Pi Pico; wasm3 was 11x slower on an ESP32-C6 (published, different chips and tests) | about 70x Lua on a PC (published) |
| Memory limit | yes, through its allocator | yes, in 64 KB pages | yes, in 64 KB pages | no |
| Stop an endless loop | yes, instruction hook | hook at calls only; loops need a patch | yes | no |
| Isolation | no pointers in the language | strong, by design | strong, by design | none: same address space |
| For authors | a text editor | C, Rust or AssemblyScript toolchain | the same | Xtensa toolchain, rebuilt for firmware changes |
| License | MIT | MIT | Apache-2.0 with LLVM exception | not checked |
| Maintenance | finished series, few bugs | "minimal maintenance phase" (its README) | active, 2.4.6 in November 2026 | active |

Sources: [Lua](https://www.lua.org/versions.html),
[wasm3](https://github.com/wasm3/wasm3) with `docs/Performance.md`,
[WAMR](https://github.com/bytecodealliance/wasm-micro-runtime),
[elf_loader](https://components.espressif.com/components/espressif/elf_loader),
[arXiv 2512.00035](https://arxiv.org/abs/2512.00035) for WebAssembly on small
chips. The code sizes marked measured were compiled with the firmware's own
compiler and are before linking.

Rejected because:

- **wasm3**: authors need a toolchain, and it is barely maintained. If games ever
  need more speed, this family is the next step; the canvas, input and storage
  layers here do not depend on Lua's insides.
- **WAMR**: the same toolchain problem and more to configure. The best choice if
  WebAssembly is ever wanted.
- **Native ELF**: one wrong pointer reboots the device, and an app could read the
  PIN and the keys. Not acceptable for apps from a store.

## How it works

```text
main loop (core 1)                       task "app" (core 0, priority 1)
  input, files, display  -- your turn ->   Lua: on_key, on_touch, on_frame
  lz_rt_poll() every 4 ms <- my turn ---   draws into the canvas (PSRAM)
```

The two sides take strict turns, so script and firmware never touch the same data
at once. The main loop never waits for the script. A script that hangs therefore
stops nothing else.

- **Display**: the app draws into a 320 x 216 canvas. Only changed areas (up to
  eight rectangles) go through LVGL and the normal fast path.
- **Files**: the main loop does them, 1 KB per step and at most two steps per
  round, so the shared SPI bus is held for about 2 ms (calculated, card at 4 MHz).
- **Source**: `src/services/app_rt.*` runtime, `app_gfx.*` drawing,
  `src/app_rt_tdeck.cpp` task and memory, `src/ui/screens/scr_app_run.c` screen,
  `lib/lua` (see its `PATCHES.md`), `lib/tlsf` allocator.

### Memory

| What | Size | Where | When |
| --- | --- | --- | --- |
| Task stack | 16 KB | internal | only while an app runs |
| Task record, runtime variables | about 0.7 KB | internal | |
| Script memory, the hard cap | 1 MB | PSRAM | only while an app runs |
| Canvas | 135 KB | PSRAM | only while an app runs |
| Program text, runtime state | up to 96 KB, a few KB | PSRAM | only while an app runs |

The stack must be internal: this SDK is built without support for stacks in PSRAM.

**Why 16 KB.** Not guessed: the test suite ran with the stack frame sizes of the real
T-Deck build added up along every call. Both samples need about 3.2 KB, most of it
while the program is read. Lua may use 10 KB; a script that goes deeper gets the error
"C stack overflow". The last 6 KB are for what still runs then: error handlers and C
functions. The worst script found recurses to the limit and, in its error handler,
calls `string.gsub` with a wrong argument, so that yet another error message is put
together: 14,544 of the 16,384 bytes. With about 0.6 KB for the start of the task and
interrupts (an estimate), some 1.2 KB stay free. So 16 KB is needed, and 12 KB would
not be enough. The log shows the real figure after each run.

**Room.** An app starts only if 40 KB of internal RAM are free (16 KB stack plus
24 KB that stay free for Wi-Fi and the system) and the stack fits in one block. The
check runs when the app is opened and again right before its task is created. A
refused app says what to switch off.

**An app and an install never run at the same time.** One rule for both directions:
`lz_as_app_opened()` in `appstore.c`. Whatever starts an app asks it first; it says
no while something is installed, and stops a mere refresh of the list. From then
until `lz_as_app_closed()` no install and no refresh starts. A Lua app counts as
closed only when its task has ended and its memory is back.

**The SD card may be started again while an app is open.** That happens after read
errors, and it makes every open file worthless. So the app side never opens a file: the
main loop does, one small piece at a time, and holds `lz_card_use()` for exactly as long
as the file is open. The restart takes the same lock the other way round and does not
happen while anybody holds it. It waits up to a minute for the app or the install to
end. After that an install is stopped, and for an app the next moment without an open
file is good enough, so a long game does not keep the card from working again.

**Not readable is not the same as not there.** A value, a package file or a folder that
cannot be read is an error with a clear text, never "nothing saved". A new value goes to
a second file first and replaces the old one only after the old one could be read.

### Limits

| Limit | Value | What happens |
| --- | --- | --- |
| Memory | 1 MB | "not enough memory" error |
| Start (`on_start` included) | 5 s | stopped with a message |
| One frame, all callbacks | 2 s | stopped with a message |
| Program file | 96 KB | does not start |
| File read from the package | 256 KB | error |
| Storage | 64 KB, 64 keys, 4095 characters each, 4 writes/s | error, or the write waits |

### Stopping

A script can't hold on. Stopping is not an error that Lua code could catch: one jump
leaves the whole interpreter, and its memory is thrown away in one piece. The request
is looked at every 1000 instructions, and by counters inside the C functions whose
work a script can multiply: comparing and joining strings, patterns, sorting, garbage
collection, growing a table, searching one whose keys all fall into the same place,
chains of `__index` and `__newindex`, calls with thousands of values, reading a
program. Text of more than 200 characters is never read as a number, because the C
library needs time squared to the length for that.

What has no counter is a single pass over memory the app already has, such as
`utf8.len` or a search for plain text. The app has 1 MB, so that ends by itself. The
longest one in the tests, `utf8.len` of 500,000 characters, takes 2.4 ms on a computer;
everything else there is looked at within 0.4 ms. The T-Deck is slower, by an estimated
50 times, and has not been measured yet. That still leaves a stop far below the 2
seconds of the next paragraph.

If the task still has not ended 2 seconds after a stop, the main loop removes it: it
suspends the task, waits 50 ms, deletes it and frees its memory. That is safe because
the app side holds nothing that others wait for. It takes no locks, opens no files
and never touches the SPI bus; the main loop does all of that. The log then says
`had to be halted`. No known script gets there.

The watchdog restarts the device when the idle task of core 0 gets no time for 15
seconds. So the app sleeps for a tick every 100 ms of work. If it has not slept for a
second, the main loop lowers its priority to that of the idle task, and the two share
the core.

### What a script cannot reach

No files, OS, modules, debug library, compiled code (`load`, `string.dump` and
bytecode are out), `__gc`, radio, messages, network or other apps. The code of the
file, OS, module and debug libraries is not in the firmware.

This is a limit in software, not in hardware. The ESP32-S3 has no memory
protection between tasks here, so a bug in Lua or in our C functions could still
crash the device. Store signatures and review remain useful.

### Leaving

Tap the bar at the top, press Backspace (an app can use it itself, but not when it
is stuck), or lock the device. An app that fails shows why, with file and line, and
a Close button.

## Cost

| `tdeck` build, all measured | firmware.bin | static RAM |
| --- | --- | --- |
| Runtime alone, against 863dd2c | +170,704 B | +344 B |
| Runtime and App Store, against 33ee895 | +209,936 B, now 2,782,736 B | -2,696 B, now 204,060 B |

The CI limit was 3,000,000 B then and is 3,200,000 B now. The app slot holds 5 MB.
The runtime's growth is Lua, the maths functions it needs, the 20 px font (used by no screen
before) and about 20 KB of our own code. Text size 40 is the 20 px font doubled: a
real 48 px font would add 92 KB.

Other numbers:

- 100 starts and stops in the simulator: all memory returned each time (measured).
- Sending a full canvas takes about 14 ms at 80 MHz (calculated), so full-screen
  redraws end near 30-60 fps. Apps that redraw only what changed do better.
- Interpreter speed on a Mac: about 180-380 million Lua instructions per second
  (measured). The T-Deck's speed is unknown until it runs there.

At the end of each run the firmware logs frames, script time per frame, peak
memory and the least free stack (tag `APP`). Those lines are the device test.

## Sending mesh messages: proposal, not built

`mesh_send` stays reserved. An app that asks for it today can start but finds no
function. Proposed rules:

1. **The person confirms every message.** `mesh.compose(text)` opens a sheet drawn
   by the OS, not by the app: app name, network, recipient, full text, Send and
   Cancel. The person picks the recipient. The app learns only "sent" or "not sent".
2. The sheet ignores input for its first 500 ms and starts on Cancel, so an app
   cannot trick a tap meant for a game into sending.
3. **Rate limit by the OS**: one sheet per 10 s, 10 messages per hour and app, on
   top of the duty cycle rules of the radio. Two Cancels in a row end it until the
   app is opened again. The counters survive a restart.
4. Text only, at most the length of a normal message. Broadcasts show a warning.
   No raw packets, no channel keys, no node list.
5. "Always allow for this chat" may come later, for one app and one chat, visible
   and removable in Settings. Never for broadcasts.
6. Reading messages is a separate permission with its own question, limited to
   messages that start with the app's own tag.

## Not tested on a T-Deck

The steps are in [`tdeck-apps-device-test.md`](tdeck-apps-device-test.md).

Script speed and frame rate, PSRAM and cache load next to the UI, the real stack
use, free internal RAM with Wi-Fi on, SD timing, the watchdog, receiving messages
while an app runs, and how touch and trackball feel.
