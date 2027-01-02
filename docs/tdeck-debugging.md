# T-Deck Debugging Guide

This guide covers how to watch and collect debug traces from a LimitlezzOS
T-Deck over USB serial. The firmware prints short trace lines while the device
runs, and `scripts/tdeck_monitor.py` is the host-side tool that reads them,
colors them by category, and saves everything to a log file.

## See The T-Deck On Your Computer

`scripts/tdeck_mirror.py` opens a browser window with the T-Deck's real screen,
the page it is on, every label on it, and the trace. It needs `pip install
pyserial` and firmware built from this branch or later.

```
python3 scripts/tdeck_mirror.py              # T-Deck on USB
python3 scripts/tdeck_mirror.py --compare    # T-Deck and simulator side by side
python3 scripts/tdeck_mirror.py --sim        # simulator only, no hardware
python3 scripts/tdeck_mirror.py --replay logs/mirror-20261222-101500.log
python3 scripts/tdeck_mirror.py --shot now.png   # one screenshot, prints the page and labels
```

`--sim` and `--compare` need the simulator: `pio run -e native`.

- **One tab, for good.** The link never changes: bookmark it, or just type
  `http://127.0.0.1:8787/` on the same computer. The page reconnects by itself
  when the script restarts, the T-Deck restarts, or new firmware is flashed, and
  says what it is waiting for. A tab is opened only if none was open in the last
  10 minutes, and never with `--no-open`. Starting the script again while it runs
  only prints the link.
- **The picture is exact.** The firmware sends every changed part of the image it
  gives the display, with checksums. The window says "exact copy"
  only when the checksum of the whole screen matches. It shows what the firmware
  drew, so a fault in the display panel itself, or the backlight, is not visible.
- **You can use the T-Deck from the window.** The mouse is a finger, the arrow
  keys are the trackball, Enter is its click, Esc goes back, other keys type.
- **Compare** repeats what you do on the T-Deck in the simulator, which runs the
  same UI code, and can mark the pixels that differ. The simulator has its own
  demo contacts and messages, so those differ. Characters you type on the T-Deck
  arrive there as `*`.
- **Everything is recorded** to `logs/mirror-<time>.log`, including messages that
  were on screen. Check it before you share it. `--no-log` turns recording off.
- **"Not answering"** means no data for 3 seconds: the T-Deck is frozen,
  restarting, or in companion mode, where an app owns the USB port. After a flash
  or a lost connection the page says "Restarting..." for the first 20 seconds.
- Only one program can use the port, so close `tdeck_monitor.py` first, or lend it
  the port (see below).
- While a list moves, the page stands still. It catches up as soon as the list rests, so
  watching does not slow the T-Deck down. Everything else is a little slower with the mirror.

The protocol is described in `src/services/debug_mirror.h`.

### Leave It Running

Do not stop the mirror to flash or measure. `tdeck_flash.py` and `tdeck_bench.py`
borrow the serial port from it and give it back. For any other program:

```
python3 scripts/tdeck_mirror.py --release "Reading the logs..."   # the page shows this text
python3 scripts/tdeck_mirror.py --resume
```

`--release` returns when the port is free. After 5 minutes the mirror takes the port
back by itself; `--for SECONDS` changes that, and repeating `--release` starts the
time again. Both also succeed when no mirror runs. The recording goes on in the same
file, with a line where the gap starts and ends; a replay skips the gap.

### Copy The SD Card

With the mirror running, this copies the whole card over USB. The card stays in the
T-Deck, is only read, and the T-Deck can be used meanwhile:

```
python3 scripts/tdeck_backup.py                      # a new folder in ~/T-Deck-Backups
python3 scripts/tdeck_backup.py --continue <backup>  # goes on with an unfinished one
python3 scripts/tdeck_backup.py --continue <backup> --patient   # and waits up to a day when it is unplugged
python3 scripts/tdeck_backup.py --compare <backup>   # is all of it still on the card?
python3 scripts/tdeck_backup.py --compare <backup> --without maps    # not this large folder
```

- **A backup holds private messages and keys.** Only you can open its folder, and the
  script refuses to put it into a repository. Nothing from the card gets into the
  mirror's recording or onto the page.
- The folder ends with `-INCOMPLETE` until every file is there. Lost connections and
  read errors are tried again; `manifest.json` lists what is missing in the end.
- While somebody uses the T-Deck (its screen is on and shows something new) nothing is read,
  because that makes lists move badly. It goes on after 10 quiet seconds.
- `--continue` keeps the files that still have the size and date of those on the card and
  copies the rest, so the T-Deck can be unplugged or updated in between.
- Files that change while it runs are copied once more at the end.
- `--compare` reads the card again. Settings, keys, apps and everything outside
  `/limitlezz` must be the same, chats may only have grown, and no chat or contact may be
  missing. Run it right after a backup to check the backup, and after an update to check
  the card. It prints paths and sizes only.
- If a PIN is set, the card is not read while the T-Deck is locked. The copy does not keep
  the screen awake, so set "Sleep after" to "Never" first.

The protocol is described in `src/services/card_copy.h`.

### Who Can Open The Page

The page controls a real T-Deck, so every request needs the key from the link. The
key is in `~/.config/limitlezz/mirror-key`, readable only by you. Delete the file and
restart the mirror to get a new one.

The address without the key leads to the link only when the mirror listens on this
computer alone (the default), the request is addressed to `127.0.0.1` or `localhost`,
and the browser reports that no other web page caused it. Other programs on this
computer could imitate such a browser, also those of another user account. Anybody
else gets a help text.

## Flash The Firmware

```
python3 scripts/tdeck_flash.py               # build and flash tdeck-meshcore
python3 scripts/tdeck_flash.py --env tdeck
python3 scripts/tdeck_flash.py --no-build    # flash the last build
python3 scripts/tdeck_flash.py --dry-run     # show the commands only
```

It finds the T-Deck by its USB ID (or use `--port`), lets a running mirror go on
afterwards, and starts one if there is none. Settings, messages and apps stay: it
stops if an image would reach into another partition. Exit code 3 means that the
firmware was written but the T-Deck waits for a download: switch it off, unplug it,
and switch it on without touching the trackball.

## Measure The Speed

`scripts/tdeck_bench.py` walks a fixed tour of the screens and prints how fast
each one is. Run it before and after a change, on the same T-Deck with the same
contacts, messages and settings:

```
python3 scripts/tdeck_bench.py --json before.json
python3 scripts/tdeck_bench.py --json after.json --compare before.json
python3 scripts/tdeck_bench.py --sim        # dry run, no hardware
```

Close the monitor first, and do not touch the T-Deck while it runs. The mirror can
stay open: it lets go of the T-Deck during the test.

| Column       | Meaning                                                              |
|--------------|----------------------------------------------------------------------|
| `open ms`    | From the key press to the screen drawn: handling it, plus the longest refresh. |
| `step ms`    | The same for one focus step (in a chat, one scroll step).            |
| `scroll/s`   | Screen refreshes per second while a flicked list glides.             |
| `ms/refresh` | Average time to draw and send one refresh during that glide.         |
| `max ms`     | The slowest of those refreshes.                                      |
| `stall ms`   | The longest main loop. The firmware reports only those over 200 ms.  |

- **It only navigates.** Enter is pressed only on Home, Lock and the Channels
  list, after checking the current screen. It opens a channel, not a direct chat,
  because opening a direct chat can make the radio ask that node for its key.
  Opening the channel does mark it as read; `--skip Conversation` avoids that.
- **`@key` needs the mirror.** The firmware ignores it until `@on`. So the mirror
  is switched on between measurements, and `@off` is sent together with each key:
  the key is handled and drawn with the mirror off. A flick needs the mirror while
  the finger is down, so only the glide after it is counted.
- **The glide moves once per touch read**, every 16 ms.
- A conversation opens at its end, so there the flick goes back to older messages.
- `-` means not measured: the screen does not scroll far enough, is not in this
  firmware, or it is the simulator, which has no `perf` command.
- The idle test asks the console a question over and over. A late answer is a busy
  loop, so it also finds stalls shorter than 200 ms. The questions keep the screen awake.
- `--rounds N` repeats the tour (default 2) and reports the median, but the worst
  value for `max ms` and `stall ms`.

### Where A Frame's Time Goes

On the console, with Wi-Fi and the mirror off:

```
perf frame        # starts counting; now scroll a list for a few seconds
perf frame        # the average frame, stage by stage; starts over
perf frame off
perf empty        # redraws this screen 50 times with parts of the drawing left out
```

`perf frame` measures from the end of one refresh to the end of the next. The stages
add up to that. Frames smaller than a quarter of the screen, and the first one
after a pause, are left out. `perf empty` sends nothing to the panel: "nothing
drawn" is what the object tree, the styles and the text layout cost by themselves.

The cache misses are counted by the chip, for both cores together. "about ms" is
calculated: 1.05 us for a line from flash, 0.45 us from PSRAM. Flash data is counted
only where the chip is told that flash data lies; before that was set, the column
read 0 and those misses may have counted as PSRAM. "n/a" = still not counting.

### What Held A List Up

Two commands name what took so long in the longest gap between two pictures of a
moving list, in ms: `scrolltest` for its own run, `scroll` for the last flick.

```
  the longest gap, in ms: card writes 52.3; wait for the wire 9.8; pixels 6.1
```

The names are the stages of `perf frame`, which does not have to be on. While it is
off, "drawing by LVGL" is everything LVGL does to draw. A gap above 50 ms also goes
into the trace (`PERF`), so `dbg dump` still shows it later:

```
123456 PERF list stood still for 74 ms: card writes 52.3; wait for the wire 9.8
```

News from the radio never rebuilds the screen under a finger or while a list moves:
it waits until both are over. If `scrolltest` still says "the screen was rebuilt",
something calls `lz_rebuild()` directly and should call `lz_svc_ui_later()`.

Most news does not rebuild the screen at all: the row, the pill or the tile that
changed is replaced in place (`lz_ui_refresh()` in `ui.c`), and while the T-Deck is
asleep a change is only noted, unless a mirror is connected: that one shows it at
once. So `show Lock` in the trace means a message, not a packet. After `wake on
Lock`, `light on (15 ms)` says how long it took to bring the screen up to date
before the light went on.

### Torn Pictures

The display does not tell by itself when it refreshes. So the picture of a moving list is
sent at the pace the display should have: 49 us per line, 60 refreshes a second. The clock
in the display is not exact and differs from one T-Deck to the next. The first one that was
measured needs 49.8 us. 1 % off makes a third more torn refreshes, 3 % off twice as many.

There are two ways to do better. `disp lock on` asks the display. If its answers follow the
refresh, frames keep away from it and nothing is torn. The T-Deck that was measured answers
with the number of the line it is at, which is all that is needed. If the answers do not
follow the refresh, `disp strobe` sets at least the pace, by eye.

| Command                | What it does                                                |
|------------------------|-------------------------------------------------------------|
| `disp read`            | Asks the display about 20 different questions for 10 s. It prints the answers, which bits of them change and how often, and whether one follows the refresh. Then the screen must flicker in orange and blue for 3 s and show its page again: some displays are said to stop refreshing after such questions. If yours does, restart the device and leave the lock off. |
| `disp read 45 [half=1000] [wait=20] [te=0] ...` | One question of your own: the command in hex, half a clock in ns, a pause before the answer in us, 35h set to 0 or 1 meanwhile. Also `lead` (selected so many us before), `skip` (asked so many times just before), `draw=1` (after a pixel), `line` (44h) and `bits`. |
| `disp lock on`         | Looks for a bit that follows the refresh and stays in step with it, with about five short questions a second. Kept over a restart. `disp` shows how it goes, `disp lock off` ends it. If there is no such bit, all stays as it was. |
| `disp lock place`      | Needed once if `disp` says "frames NOT placed": then the display tells how often it refreshes, but not where it is. A white block stands on a black strip. Roll the ball sideways until the block is between the marks above and below it, and click. |
| `disp strobe [s]`      | Sets the pace by eye, on the T-Deck itself. A strip across the screen is part white, part black. If the edges move, roll the ball sideways against the movement, fast for big steps and slowly for small ones, until they stand still. A click keeps the pace; without a click the old one stays. |
| `disp line <ns>`       | Sets the pace as a number, in ns per line. Kept over a restart. `disp line 49000` goes back to the default. |
| `disp tear paced [s]`  | Orange and blue pictures in turn. A refresh that shows both is a torn one. With the lock on there must be none. |

The device does nothing else during these tests, and any key on the console ends them.

## Measure The Touch Screen

Type these on the serial console:

| Command       | What it does                                                         |
|---------------|----------------------------------------------------------------------|
| `touch age`   | Keep one finger moving in circles for 10 s. It first measures whether the touch chip holds old reports, then how old the positions are that the screens get. |
| `touch chip`  | Shows the settings of the touch chip, and how much stack the input task has left. |
| `touch poll`  | Reads the touch chip once per frame, as before, to feel the difference. Until the next restart. |
| `touch queue` | Collects every report again (normal).                                 |
| `touch awake on` | Keeps the touch chip at full speed for 15 s after a touch, instead of the time shown by `touch chip`. Saved, and applied at every start. It changes one value in the settings of the chip, checks them, and puts the old ones back if the chip refuses. |
| `touch awake off` | Back to the value from before.                                    |
| `touch kbd`   | Asks the keyboard whether its program knows the raw mode (key positions instead of letters). Nothing uses that mode yet. |

## The Radio And The Shared Bus

The display, the SD card and the radio hang on the same wires. A chip takes every byte
that is sent while its select line is low, no matter for whom it was. So the radio may
only be selected by the task that has the bus. RadioLib broke that rule before every
receive and transmit. As soon as another task sent pixels, they reached the radio as
commands. It hung after a few minutes, until the next restart.

`src/lz_radio_hal.h` refuses such a select, and `rf` shows how often that happened:

```
select outside the lock: refused 0 times, 0 of them while the bus was busy
```

It must stay at 0. `rf wake on` lets RadioLib try again. That is safe, because it is
still refused, but counted. The second number says how often it would have hit the radio:
it only grows when another task uses the bus. `rf wake off` ends it.

The display has a guard of its own (`src/disp_send.h`). While pixels go out, the select
lines of the radio and the card are held high, whatever other code does with them. If
one is low before a block of pixels, the display waits for up to 5 ms, then raises it.
`disp` shows how often that happened, and the log gets a line. All of it should be 0;
"not kept off the pixels" must be. `disp guard 60` proves the guard on the device: it
selects both chips at the wrong moment, thousands of times, and reads the radio's
settings each time. It ends with `[ok]`, or at the first fault with `[!!] STOP`. It only
runs with one network on. With both, the radio has a task of its own, and the commands
that task sends would reach the card while the test has it selected.

`tests/bus/run.sh` runs the display code, the radio class, the card driver, RadioLib and
the SD library on a simulated bus with real select lines, and with a display that refreshes
by a clock of its own and answers questions; see `usage()` in `bus_test.cpp`.

`tests/radio_bus/run.sh` runs the radio driver with the real RadioLib on a simulated
board, where the screen scrolls, the card is written to and the radio hangs. It needs a
firmware build first, for the libraries, and takes less than a minute. Give it the path
of an older source tree to see that one fail. With the name of a scenario and a number of
seconds it counts how much is heard of random traffic, the same for every source tree:

```
tests/radio_bus/run.sh . "both networks, a task sends" 5400
```

`RADIO_SENT=<file>` writes every frame that was sent into a file. Run it for two source
trees and compare the files to see whether a change touches what goes on the air.

`tests/app_link/run.sh` lets the official Meshtastic Python package talk to the phone link of
the firmware over TCP, with a simulated radio: it reads the channels, and sends and receives
on them, and changes settings (`app_settings_test.py`) and the position (`position_test.py`).
`bluetooth_test.py` is a phone at the Bluetooth link that is not paired, and then is.
`meshcore_app_test.py` is the official MeshCore package as the phone at that link. They need
both packages (`PYTHON=<python of a venv>`) and no device. `.pio/build/native/program --phonetest` tests who
may connect over Bluetooth, the PIN card and the note. The real Bluetooth library needs a device:
`companion` shows `paired=` and the state (for the MeshCore app also `mc=` messages that wait for
it + packets on their way / sent - lost), and the trace has a line for each failed pairing and
each change from the app. The PIN, names and keys are never in the trace.
`tests/app_link/stock_firmware_test.py` puts the official firmware, built for this computer, on
the other side of the simulated radio. Its header says how to build that.
`tests/app_link/stock_position_test.py` compares positions and their rounding with it.
`tests/app_link/stock_presets_test.py` talks to it on each radio preset and compares the
frequency, the slot and the unit of the waits. The ports are parameters, so that several can run.

If the radio hangs all the same, the driver notices it within 20 ms of its next command,
resets the chip and sets it up again. That takes about 0.15 s, and the screen stands
still for less than 50 ms. `rf` counts it ("radio chip: ok, reset 1 times"), and
`rf crash` resets the chip behind the driver's back to try it out.

Does anybody hear us? Neighbours repeat our packets, and `rf` counts how many came back:
"our own packets repeated by others: Meshtastic 12 of 14, MeshCore 5 of 6". Acks are not
counted. If none of our last 8 packets came back while packets of others were repeated, one
line goes into the error log. To try it on MeshCore, send an advert to all with `mc advert`:
the next line of `rf` says how many repeaters passed it on.

`mc path` shows how many bytes of its key each repeater adds to the path of what we send on
MeshCore; `mc path 1`, `mc path 2` and `mc path 3` set it, like "MeshCore path size" in
Settings. MeshCore's own name for it is `path.hash.mode`, which counts from 0. When nobody
repeats us any more with 2 or 3 bytes, look at the repeaters nearby: MeshCore 1.13 and older
drops such packets.

`mt preset` shows Meshtastic's radio preset, the frequency and the list; `mt preset MediumFast`
changes to one at once, like the page in Settings. `mt slot 7` sets the frequency slot by hand,
`mt slot 0` makes it automatic again. When nobody is heard after a change, compare the
frequency with that of the others: `rf` has it in the line "Meshtastic:". Direct messages that
still wait for an answer fail at that moment ("dm ... failed" in the error log). What the hopping has
learned about preambles begins anew with each change. If `rf` says "sharing: slots (they hear
more with this preset)", that was calculated and is no fault.

`mt trace Bob` asks for the way to a Meshtastic device, like "Trace route" on its contact page,
and prints the answer when it comes: one line per device with the signal it heard. It sends on
the air. With a slow preset it can take a few minutes. If nobody answers, `rf` tells whether
others repeat us at all. A device that shows up as "Unknown device" did not add itself.

`rf dump` reads two of the chip's settings. The answer "(change pending)" means: not
now, ask again. It comes while a new setting waits, and during a gain control reset
(`rf agc`).

## What The Trace Is

The firmware console runs at 115200 baud over USB serial. Debug trace lines
look like this:

```
123456 KEY  enter (trackball)
123460 UI   go Messages -> Convo (rebuild 18 ms)
123470 TCH  press 210,118 -> 'Send'
```

Each line has three parts: the device uptime in milliseconds, a short tag,
and a message. The tags map to debug categories:

| Tag    | Category word | What it logs                                        |
|--------|---------------|-----------------------------------------------------|
| `UI`   | `ui`          | Screen transitions, focus changes, UI rebuilds      |
| `KEY`  | `input`       | Key presses (trackball, keyboard, side buttons)     |
| `TCH`  | `input`       | Touch events: coordinates and the target they hit   |
| `RF`   | `radio`       | Radio traffic: sends, receives, mesh events         |
| `PERF` | `perf`        | Timing measurements and performance spikes          |
| `MEM`  | `mem`         | Memory and heap usage                               |
| `ERR`  | `err`         | Errors and failure paths                            |
| `SYS`  | `sys`         | System lifecycle: boot, reset, mode changes         |

## Quick Start

1. Flash the firmware and plug the T-Deck in over USB (use a data cable).
2. Run the monitor from the repository root:

   ```sh
   python3 scripts/tdeck_monitor.py
   ```

   It auto-detects the port (`/dev/ttyACM*` or `/dev/ttyUSB*` on Linux,
   `/dev/cu.usbmodem*` on macOS, first COM port on Windows). Override with
   `--port` if needed.
3. Trace lines appear color-coded in the terminal. Everything is also written
   to the log file, by default `logs/tdeck-YYYYmmdd-HHMMSS.log` (the folder is
   created automatically). Choose another file with `--log PATH`.

Useful flags:

- `--cats "ui input radio perf mem err sys"` — categories to enable on connect
  (sent as `dbg on <cats>`; `none` sends nothing).
- `--dump-on-start` — send `dbg last` and `dbg dump` right after connecting.
- `--no-color` — plain terminal output (also automatic when the output is not
  a terminal).
- `--baud 115200` — baud rate; leave it alone.

While the monitor runs, anything you type in the terminal is sent to the
device, so you can type the commands below directly. If the T-Deck resets or
unplugs, the monitor reconnects to the same port every second and re-sends the
`dbg on` command. Press Ctrl+C to quit.

`python3 scripts/tdeck_monitor.py --summary <log>` sums up a saved log, from this
tool or from the mirror: screens visited, slowest screens and every error.

## Useful Commands

| Command            | What it does                                            |
|--------------------|---------------------------------------------------------|
| `dbg`              | Show the debug status (which categories are on).        |
| `dbg on <cats>`    | Turn categories on, e.g. `dbg on ui input radio`.       |
| `dbg off <cats>`   | Turn categories off.                                    |
| `dbg all`          | Turn all categories on.                                 |
| `dbg none`         | Turn all categories off.                                |
| `dbg dump`         | Print the recent events kept in the ring buffer.        |
| `dbg clear`        | Clear the ring buffer.                                  |
| `dbg screen`       | Print what is currently on the screen.                  |
| `dbg hud on\|off`  | Show or hide the on-screen debug overlay.               |
| `dbg last`         | Print events saved from before the last reset or crash. |
| `sys`              | Battery, memory, uptime, and the main loop's stack that was never used. |
| `perf`             | Performance counters.                                   |
| `scroll`           | The compositor for lists and Home's pages, the last flick and its longest gap; `scroll old\|new` switches it. |
| `scrolltest`       | Scrolls the open list and measures it; `scrolltest [old\|new\|jump] [seconds] [pixels per frame]`. |
| `disp`             | How the picture is sent, longest bus hold, late blocks; `disp send paced\|fast\|old`, `disp lock on\|off\|place`, `disp strobe [s]`, `disp line <ns>`, `disp tear paced\|fast [s]`, `disp read`, `disp guard [s]`. |
| `stats`            | Radio and mesh statistics.                              |
| `rxlog on`         | Log incoming radio packets.                             |
| `mt channel`       | List the Meshtastic channels; `mt channel add <link>` joins, `mt channel remove <n>` leaves. A typed link is shown as `*`, keys are never printed. |
| `mt trace <name>` | The way to a Meshtastic device and back, by name, short name or `!id`. **Sends on the air**, up to 3 times. |
| `mt position`      | Our own position, where it is from, and how precisely each channel gets it. The only place outside the screen that prints it: the log, the trace and `dbg screen` never do. |

The log never contains typed characters or message text. `dbg screen` does print
everything visible, including messages and a password being typed, so check its
output before you share it.

## When Something Goes Wrong

1. When the problem happens, run `dbg last` and `dbg dump` right away.
   `dbg last` shows what happened before the last reset or crash; `dbg dump`
   shows the recent events in the buffer.
2. Save the monitor's log file (it is already on disk under `logs/`) and
   attach it to the GitHub issue.
3. Say what you pressed or touched before the problem, and what screen you
   were on. `dbg screen` prints the current screen if you need to check.

## The On-Screen HUD

`dbg hud on` shows a small overlay on the device screen with the current
screen name, FPS, free memory, and the last input event. It is useful for
watching behavior live, without a computer attached. `dbg hud off` hides it.
