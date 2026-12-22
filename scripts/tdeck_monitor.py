#!/usr/bin/env python3
"""
Host-side serial monitor for LimitlezzOS T-Deck debug traces.

Opens the T-Deck USB serial port, turns on the requested debug categories,
prints color-coded trace lines, mirrors everything to a log file, and passes
typed commands straight to the device console.

Usage:
    python3 scripts/tdeck_monitor.py
    python3 scripts/tdeck_monitor.py --cats "ui err" --log /tmp/tdeck.log
    python3 scripts/tdeck_monitor.py --selftest
"""
from __future__ import annotations

import argparse
import glob
import os
import re
import sys
import threading
import time
from datetime import datetime

def require_serial():
    """Import pyserial lazily so the module (selftest, --summary) works without it."""
    try:
        import serial
        return serial
    except ImportError:
        print("pip install pyserial")
        sys.exit(2)

DEFAULT_CATS = "ui input radio perf mem err sys"
DEFAULT_BAUD = 115200
CONNECT_DELAY_S = 0.5
RETRY_DELAY_S = 1.0

RESET = "\033[0m"
TAG_COLORS = {
    "ERR": "\033[31m",   # red
    "PERF": "\033[33m",  # yellow
    "MEM": "\033[33m",   # yellow
    "RF": "\033[35m",    # magenta
    "KEY": "\033[36m",   # cyan
    "TCH": "\033[36m",   # cyan
    "UI": "\033[32m",    # green
    "SYS": "\033[34m",   # blue
}

TRACE_RE = re.compile(r"^(\d+)\s+(\S{1,4})\s+(.*)$")
SHOW_RE = re.compile(r"^show\s+(\S+)")
SLOW_RE = re.compile(r"(\d+)\s*ms\)")
MIRROR_BYTE = "\x1e"  # mirror data for another tool: log it, do not print it
PROMPT = "lz> "


def parse_line(line: str) -> tuple:
    """Parse a device trace line.

    Returns (ms, tag, msg) where ms is the timestamp in milliseconds (or None),
    tag is the short tag like "KEY" (or None), and msg is the rest of the line.
    Console prompt prefixes ("lz> ", possibly repeated) are stripped first.
    Lines that do not start with a timestamp return (None, None, line).
    """
    line = line.rstrip("\r\n")
    while line.startswith(PROMPT):
        line = line[len(PROMPT):]
    m = TRACE_RE.match(line)
    if not m:
        return None, None, line
    return int(m.group(1)), m.group(2), m.group(3)


class LineBuffer:
    """Accumulates serial bytes and yields only complete lines ending in "\\n".

    readline() can return a partial line after its timeout, which would split
    one device line into two.
    """

    def __init__(self):
        self._buf = b""

    def feed(self, data: bytes) -> list:
        self._buf += data
        lines = []
        while b"\n" in self._buf:
            complete, self._buf = self._buf.split(b"\n", 1)
            lines.append(complete.decode("utf-8", errors="replace"))
        return lines


def color_for(tag):
    return TAG_COLORS.get(tag, "")


def detect_port():
    """Find the T-Deck port: first /dev/ttyACM* or /dev/ttyUSB* on Linux,
    first /dev/cu.usbmodem* on macOS, otherwise the first COM port pyserial
    lists."""
    require_serial()
    from serial.tools import list_ports
    if sys.platform.startswith("linux"):
        patterns = ("/dev/ttyACM*", "/dev/ttyUSB*")
    elif sys.platform == "darwin":
        patterns = ("/dev/cu.usbmodem*",)
    else:
        patterns = ()
    for pattern in patterns:
        matches = sorted(glob.glob(pattern))
        if matches:
            return matches[0]
    ports = list(list_ports.comports())
    if ports:
        return ports[0].device
    return None


def build_arg_parser():
    p = argparse.ArgumentParser(description="LimitlezzOS T-Deck serial monitor")
    p.add_argument("--port", help="serial port (default: auto-detect)")
    p.add_argument("--baud", type=int, default=DEFAULT_BAUD, help="baud rate (default: 115200)")
    p.add_argument("--cats", default=DEFAULT_CATS,
                   help="debug categories to enable, sent as 'dbg on <cats>' (default: '%s'; 'none' sends nothing)" % DEFAULT_CATS)
    p.add_argument("--log", help="log file path (default: logs/tdeck-YYYYmmdd-HHMMSS.log)")
    p.add_argument("--no-color", action="store_true", help="disable ANSI colors")
    p.add_argument("--dump-on-start", action="store_true",
                   help="send 'dbg last' then 'dbg dump' after connecting")
    p.add_argument("--summary", metavar="FILE",
                   help="read a saved log (from this tool or tdeck_mirror.py) and print a summary, then exit")
    p.add_argument("--selftest", action="store_true", help="run the parse_line self-check and exit")
    return p


def stdin_writer(get_serial):
    """Background thread: forward typed lines from stdin to the device."""
    for line in sys.stdin:
        ser = get_serial()
        try:
            if ser is None:
                raise OSError("not connected")
            ser.write(line.encode("utf-8", errors="replace"))
        except (OSError, ValueError):
            print("--- not sent: the T-Deck is not connected ---", file=sys.stderr)


def connect_commands(cats, dump_on_start):
    cmds = []
    if cats and cats != "none":
        cmds.append("dbg on %s" % cats)
    if dump_on_start:
        cmds.append("dbg last")
        cmds.append("dbg dump")
    return cmds


def send_setup(ser, cats, dump_on_start):
    time.sleep(CONNECT_DELAY_S)
    for cmd in connect_commands(cats, dump_on_start):
        ser.write((cmd + "\n").encode("utf-8"))
        ser.flush()


def run_monitor(args, port, log_path):
    serial = require_serial()
    use_color = not args.no_color and sys.stdout.isatty()
    ser = serial.Serial(port, args.baud, timeout=CONNECT_DELAY_S)
    send_setup(ser, args.cats, args.dump_on_start)

    holder = {"ser": ser}
    writer = threading.Thread(target=stdin_writer, args=(lambda: holder["ser"],), daemon=True)
    writer.start()

    buf = LineBuffer()

    def log_and_print(log, complete):
        line = complete.rstrip("\r\n")
        stamp = datetime.now().isoformat(timespec="milliseconds")
        log.write("%s %s\n" % (stamp, line))
        log.flush()
        if MIRROR_BYTE in line:
            return  # mirror data for another tool: keep it in the log, do not print
        _ms, _tag, _msg = parse_line(line)
        color = color_for(_tag) if use_color else ""
        out = "%s%s%s" % (color, line, RESET) if color else line
        print(out)

    with open(log_path, "a", encoding="utf-8") as log:
        print("monitoring %s at %d baud, logging to %s (Ctrl+C to quit)" % (port, args.baud, log_path))
        try:
            while True:
                try:
                    raw = ser.readline()
                except (serial.SerialException, OSError):
                    raw = b""
                    ser = None
                if ser is not None:
                    # readline() may return a partial line after its timeout:
                    # only handle bytes up to a complete "\n".
                    for complete in buf.feed(raw):
                        log_and_print(log, complete)
                    continue
                # Disconnect: notice, then retry (auto-detecting again unless
                # --port was given: the device may come back under another name).
                print("--- serial disconnected, retrying %s every %.0fs ---" % (port, RETRY_DELAY_S))
                holder["ser"] = None
                while True:
                    time.sleep(RETRY_DELAY_S)
                    try:
                        ser = serial.Serial(port, args.baud, timeout=CONNECT_DELAY_S)
                        break
                    except (serial.SerialException, OSError):
                        if not args.port:
                            found = detect_port()
                            if found and found != port:
                                port = found
                                print("--- port gone, trying %s ---" % port)
                print("--- reconnected to %s ---" % port)
                buf = LineBuffer()  # drop any partial line from the dead port
                send_setup(ser, args.cats, args.dump_on_start)
                holder["ser"] = ser
        finally:
            if ser is not None:
                try:
                    ser.close()
                except (OSError, ValueError):
                    pass


def from_mirror(line):
    """tdeck_mirror.py recordings hold "<unix time> <source> <device line>": turn
    a T-Deck line into this tool's format, without the picture data."""
    m = re.match(r"(\d+\.\d{3}) (tdeck|sim) (.*)", line.rstrip("\r\n"))
    if not m:
        return line
    text = m[3].partition(MIRROR_BYTE)[0]
    if not text.strip() or m[2] == "sim":
        return ""
    return "%s %s" % (datetime.fromtimestamp(float(m[1])).isoformat(timespec="milliseconds"), text)


def summarize(lines):
    """Pure summary of a saved monitor log.

    Each entry in lines is "<iso time> <device line>". Returns a dict with:
      duration  seconds between the first and last line (None if unknown)
      tags      {tag: count}
      screens   view names from UI "show <View> ..." lines, consecutive
                repeats merged, in order
      slowest   up to 10 (ms, iso, msg) tuples of "show ... (N ms)" lines,
                slowest first
      errors    (iso, rest of log line) for every ERR line
    """
    result = {"duration": None, "tags": {}, "screens": [], "slowest": [], "errors": []}
    first_t = last_t = None
    for raw in lines:
        raw = raw.rstrip("\n")
        if not raw.strip():
            continue
        iso, _, rest = raw.partition(" ")
        try:
            t = datetime.fromisoformat(iso)
        except ValueError:
            continue
        if first_t is None:
            first_t = t
        last_t = t
        line = rest
        while line.startswith(PROMPT):
            line = line[len(PROMPT):]
        _ms, tag, msg = parse_line(line)
        if tag:
            result["tags"][tag] = result["tags"].get(tag, 0) + 1
        if tag == "ERR":
            result["errors"].append((iso, rest))
        m = SHOW_RE.match(msg or "")
        if m and tag in ("UI", None):
            view = m.group(1)
            if not result["screens"] or result["screens"][-1] != view:
                result["screens"].append(view)
            sm = SLOW_RE.search(msg)
            if sm:
                result["slowest"].append((int(sm.group(1)), iso, msg))
    if first_t is not None and last_t is not None:
        result["duration"] = (last_t - first_t).total_seconds()
    result["slowest"] = sorted(result["slowest"], key=lambda e: -e[0])[:10]
    return result


def print_summary(d):
    """Pretty-print the dict returned by summarize()."""
    if d["duration"] is not None:
        print("duration: %.1f s" % d["duration"])
    print("lines per tag:")
    for tag, n in sorted(d["tags"].items()):
        print("  %s: %d" % (tag, n))
    print("screens visited:")
    for view in d["screens"]:
        print("  %s" % view)
    print("slowest show lines:")
    for ms, iso, msg in d["slowest"]:
        print("  %5d ms  %s  %s" % (ms, iso, msg))
    print("errors:")
    for iso, rest in d["errors"]:
        print("  %s %s" % (iso, rest))


def selftest():
    assert parse_line("123456 KEY  enter (trackball)") == (123456, "KEY", "enter (trackball)")
    assert parse_line("123460 UI   go Messages -> Convo (rebuild 18 ms)") == (123460, "UI", "go Messages -> Convo (rebuild 18 ms)")
    assert parse_line("42 ERR  heap low (12345 free)") == (42, "ERR", "heap low (12345 free)")
    assert parse_line("no timestamp here") == (None, None, "no timestamp here")
    assert parse_line("") == (None, None, "")
    assert parse_line("lz> 123456 KEY  enter (trackball)") == (123456, "KEY", "enter (trackball)")
    assert parse_line("lz> lz> 42 ERR  heap low") == (42, "ERR", "heap low")
    assert parse_line("lz> ") == (None, None, "")
    buf = LineBuffer()
    assert buf.feed(b"123 KE") == []
    assert buf.feed(b"Y x\n456 UI y\n") == ["123 KEY x", "456 UI y"]
    print("selftest ok")


def main():
    args = build_arg_parser().parse_args()
    if args.selftest:
        selftest()
        return 0

    if args.summary:
        with open(args.summary, encoding="utf-8", errors="replace", newline="\n") as f:
            print_summary(summarize(from_mirror(line) for line in f))
        return 0

    port = args.port or detect_port()
    if not port:
        print("no serial port found; plug in the T-Deck or pass --port")
        return 1

    if args.log:
        log_path = args.log
    else:
        stamp = datetime.now().strftime("%Y%m%d-%H%M%S")
        log_path = os.path.join("logs", "tdeck-%s.log" % stamp)
    log_dir = os.path.dirname(log_path)
    if log_dir:
        os.makedirs(log_dir, exist_ok=True)

    try:
        run_monitor(args, port, log_path)
    except OSError as exc:  # serial.SerialException is an OSError subclass
        print("could not open %s: %s" % (port, exc))
        return 1
    except KeyboardInterrupt:
        print("\nbye")
    return 0


if __name__ == "__main__":
    sys.exit(main())
