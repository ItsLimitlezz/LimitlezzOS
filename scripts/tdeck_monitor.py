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

try:
    import serial
    from serial.tools import list_ports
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


def parse_line(line: str) -> tuple:
    """Parse a device trace line.

    Returns (ms, tag, msg) where ms is the timestamp in milliseconds (or None),
    tag is the short tag like "KEY" (or None), and msg is the rest of the line.
    Lines that do not start with a timestamp return (None, None, line).
    """
    line = line.rstrip("\r\n")
    m = TRACE_RE.match(line)
    if not m:
        return None, None, line
    return int(m.group(1)), m.group(2), m.group(3)


def color_for(tag):
    return TAG_COLORS.get(tag, "")


def detect_port():
    """Find the T-Deck port: first /dev/ttyACM* or /dev/ttyUSB* on Linux,
    first /dev/cu.usbmodem* on macOS, otherwise the first COM port pyserial
    lists."""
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
    p.add_argument("--selftest", action="store_true", help="run the parse_line self-check and exit")
    return p


def stdin_writer(get_serial):
    """Background thread: forward typed lines from stdin to the device."""
    for line in sys.stdin:
        ser = get_serial()
        if ser is None:
            continue
        try:
            ser.write(line.encode("utf-8", errors="replace"))
        except (OSError, ValueError):
            return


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
    use_color = not args.no_color and sys.stdout.isatty()
    ser = serial.Serial(port, args.baud, timeout=CONNECT_DELAY_S)
    send_setup(ser, args.cats, args.dump_on_start)

    holder = {"ser": ser}
    writer = threading.Thread(target=stdin_writer, args=(lambda: holder["ser"],), daemon=True)
    writer.start()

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
                    if raw:
                        line = raw.decode("utf-8", errors="replace").rstrip("\r\n")
                        stamp = datetime.now().isoformat(timespec="milliseconds")
                        log.write("%s %s\n" % (stamp, line))
                        log.flush()
                        _ms, _tag, _msg = parse_line(line)
                        color = color_for(_tag) if use_color else ""
                        out = "%s%s%s" % (color, line, RESET) if color else line
                        print(out)
                    continue
                # Disconnect: notice, then retry the same port every second.
                print("--- serial disconnected, retrying %s every %.0fs ---" % (port, RETRY_DELAY_S))
                holder["ser"] = None
                while True:
                    time.sleep(RETRY_DELAY_S)
                    try:
                        ser = serial.Serial(port, args.baud, timeout=CONNECT_DELAY_S)
                        break
                    except (serial.SerialException, OSError):
                        pass
                print("--- reconnected to %s ---" % port)
                send_setup(ser, args.cats, args.dump_on_start)
                holder["ser"] = ser
        finally:
            if ser is not None:
                try:
                    ser.close()
                except (OSError, ValueError):
                    pass


def selftest():
    assert parse_line("123456 KEY  enter (trackball)") == (123456, "KEY", "enter (trackball)")
    assert parse_line("123460 UI   go Messages -> Convo (rebuild 18 ms)") == (123460, "UI", "go Messages -> Convo (rebuild 18 ms)")
    assert parse_line("42 ERR  heap low (12345 free)") == (42, "ERR", "heap low (12345 free)")
    assert parse_line("no timestamp here") == (None, None, "no timestamp here")
    assert parse_line("") == (None, None, "")
    print("selftest ok")


def main():
    args = build_arg_parser().parse_args()
    if args.selftest:
        selftest()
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
    except (serial.SerialException, OSError) as exc:
        print("could not open %s: %s" % (port, exc))
        return 1
    except KeyboardInterrupt:
        print("\nbye")
    return 0


if __name__ == "__main__":
    sys.exit(main())
