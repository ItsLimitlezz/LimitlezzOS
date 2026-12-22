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
  restarting, or in companion mode, where an app owns the USB port.
- Only one program can use the port, so close `tdeck_monitor.py` first.
- While the mirror runs, the UI is a little slower. Turn it off to measure speed.

The protocol is described in `src/services/debug_mirror.h`.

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
| `sys`              | System status (versions, uptime, reset reason).         |
| `perf`             | Performance counters.                                   |
| `stats`            | Radio and mesh statistics.                              |
| `rxlog on`         | Log incoming radio packets.                             |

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
