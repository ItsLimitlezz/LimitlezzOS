#!/usr/bin/env python3
"""
Live mirror of a LimitlezzOS T-Deck in a browser window.

Shows the T-Deck's real pixels, which page it is on, every label on it and the
debug trace, and lets you use the device with your mouse and keyboard. Each
session is recorded and can be replayed.

    python3 scripts/tdeck_mirror.py                  # T-Deck on USB
    python3 scripts/tdeck_mirror.py --compare        # T-Deck and simulator side by side
    python3 scripts/tdeck_mirror.py --sim            # simulator only, no hardware
    python3 scripts/tdeck_mirror.py --replay logs/mirror-....log
    python3 scripts/tdeck_mirror.py --shot now.png   # save one screenshot and exit

Protocol: src/services/debug_mirror.h. Needs Python 3.8+, and pyserial for USB.
"""
from __future__ import annotations

import argparse
import base64
import binascii
import json
import re
import secrets
import struct
import subprocess
import sys
import threading
import time
import webbrowser
import zlib
from collections import deque
from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse

W, H, TILE = 320, 240, 16
TX = W // TILE
TILES = TX * (H // TILE)
RS = b"\x1e"
KEEPALIVE_S = 1.5
SILENT_S = 3.0                # the device reports every second while the mirror is on
END = "end of recording"
CATS = "ui input radio perf mem err sys"
ROOT = Path(__file__).resolve().parent.parent
PAGE = Path(__file__).resolve().with_name("tdeck_mirror.html")

TRACE_RE = re.compile(r"^(\d+)\s+([A-Z]{2,4})\s+(.*)$")
KEYS = {"up", "down", "left", "right", "enter", "back", "del"}


# ---------------------------------------------------------------- decoding

def crc16(data: bytes) -> int:
    return binascii.crc_hqx(data, 0xFFFF)


def rle_decode(enc: bytes) -> bytes:
    out = bytearray()
    i = 0
    while i < len(enc):
        c = enc[i]
        i += 1
        if c < 128:
            out += enc[i:i + (c + 1) * 2]
            i += (c + 1) * 2
        else:
            out += enc[i:i + 2] * (c - 126)
            i += 2
    return bytes(out)


def png(rgb565: bytes) -> bytes:
    rows = bytearray()
    px = struct.unpack("<%dH" % (W * H), rgb565)
    for y in range(H):
        rows.append(0)
        for p in px[y * W:(y + 1) * W]:
            r, g, b = p >> 11, (p >> 5) & 63, p & 31
            rows += bytes((r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2))

    def chunk(kind: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", W, H, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(bytes(rows))) + chunk(b"IEND", b""))


class Screen:
    """Everything known about one device, built from its serial lines."""

    def __init__(self, name: str, notify=lambda name, ev: None):
        self.name = name
        self.notify = notify
        self.lock = threading.RLock()
        self.on_input = None          # called with '@' lines that repeat the device's input
        self.need_full = False        # a tile was damaged on the way
        self.link = "connecting"
        self.silent = False
        self.state: dict = {}
        self.texts: list = []
        self.perf: dict = {}
        self.trace: deque = deque(maxlen=2000)
        self._pending_texts: list = []
        self._expect_texts = 0
        self._black()

    def _black(self):
        self.fb = bytearray(W * H * 2)
        self.tcrc = [crc16(bytes(TILE * TILE * 2))] * TILES
        self.synced = False
        self.live = False

    def set_link(self, text: str):
        with self.lock:
            self.link = text
            if text not in ("connected", END):
                self.live = self.synced = False
            self._send("link", self.status())

    def status(self) -> dict:
        return {"link": self.link, "live": self.live, "synced": self.synced, "silent": self.silent}

    def set_silent(self, silent: bool):
        """No data at all: frozen, rebooting, or a companion app has the port."""
        with self.lock:
            if silent != self.silent:
                self.silent = silent
                self._send("link", self.status())

    def _send(self, kind: str, data):
        self.notify(self.name, {"src": self.name, "kind": kind, "data": data})

    def snapshot(self) -> list:
        """Events that bring a new viewer up to date."""
        with self.lock:
            tiles = [[t, base64.b64encode(self._tile(t)).decode()] for t in range(TILES)]
            return [{"src": self.name, "kind": k, "data": d} for k, d in (
                ("link", self.status()), ("tiles", tiles), ("state", self.state),
                ("texts", self.texts), ("perf", self.perf), ("trace", list(self.trace)))]

    def _tile(self, t: int) -> bytes:
        x, y = t % TX * TILE, t // TX * TILE
        return b"".join(bytes(self.fb[((y + r) * W + x) * 2:((y + r) * W + x + TILE) * 2]) for r in range(TILE))

    def feed(self, line: bytes):
        """One line from the device, without the newline."""
        with self.lock:
            text, _, mirror = line.partition(RS)
            if text.strip(b"\r "):
                self._console(text.decode("utf-8", "replace").strip("\r"))
            if mirror:
                try:
                    self._mirror(mirror.decode("utf-8", "replace").rstrip("\r"))
                except (ValueError, IndexError):   # damaged line
                    self.need_full = True

    def _console(self, text: str):
        while text.startswith("lz> "):
            text = text[4:]
        if not text.strip() or text.strip() == "lz>":
            return
        m = TRACE_RE.match(text)
        ev = [int(m[1]), m[2], m[3]] if m else [None, "", text]
        self.trace.append(ev)
        self._send("trace", [ev])

    def _mirror(self, s: str):
        op, _, rest = s.partition(" ")
        if op == "f":
            t, crc, b64 = rest.split(" ")
            t = int(t)
            raw = rle_decode(base64.b64decode(b64, validate=True))
            if len(raw) != TILE * TILE * 2 or not 0 <= t < TILES or crc16(raw) != int(crc, 16):
                raise ValueError("tile")
            x, y = t % TX * TILE, t // TX * TILE
            for r in range(TILE):
                o = ((y + r) * W + x) * 2
                self.fb[o:o + TILE * 2] = raw[r * TILE * 2:(r + 1) * TILE * 2]
            self.tcrc[t] = int(crc, 16)
            self.synced = False
            self._send("tiles", [[t, base64.b64encode(raw).decode()]])
        elif op == "h":
            self.synced = crc16(struct.pack("<%dH" % TILES, *self.tcrc)) == int(rest, 16)
            self.need_full = self.need_full or not self.synced
            self._send("link", self.status())
        elif op == "hello":
            proto, w, h = (int(v) for v in rest.split(" ")[:3])
            if (proto, w, h) != (1, W, H):
                self.set_link("this firmware speaks another mirror version (%s)" % rest)
                return
            self._black()
            self.live = True
            self.need_full = False
            self._send("hello", self.status())
        elif op == "s":
            self.state = json.loads(rest)
            self._send("state", self.state)
        elif op == "t":
            self._expect_texts = int(rest)
            self._pending_texts = []
            if not self._expect_texts:
                self.texts = []
                self._send("texts", [])
        elif op == "x":
            x, y, w, h, *t = rest.split(" ", 4)
            self._pending_texts.append([int(x), int(y), int(w), int(h), t[0] if t else ""])
            if len(self._pending_texts) == self._expect_texts:
                self.texts = self._pending_texts
                self._pending_texts = []
                self._send("texts", self.texts)
        elif op == "p":
            ms, fps, heap, batt = (int(v) for v in rest.split(" "))
            self.perf = {"ms": ms, "fps": fps, "heap": heap, "battery": batt}
            self._send("perf", self.perf)
        elif op == "k":
            name, ch, _src = rest.split(" ", 2)
            self._input("@char %s" % ch if name == "char" else "@key %s" % name)
        elif op == "d":
            self._input("@down %s" % rest)
        elif op == "m":
            self._input("@move %s" % rest)
        elif op == "u":
            x, y = rest.split(" ")
            self._input("@move %s %s" % (x, y))
            self._input("@up")
        elif op == "bye":
            self.live = self.synced = False
            self._send("link", self.status())

    def _input(self, line: str):
        if self.on_input:
            self.on_input(line)


# ---------------------------------------------------------------- transports

class Link(threading.Thread):
    """Reads a device, keeps the mirror switched on and reconnects."""

    def __init__(self, screen: Screen, record=None):
        super().__init__(daemon=True)
        self.screen, self.record = screen, record
        self.wlock = threading.Lock()
        self.stopping = False

    # subclasses: open() -> None, read() -> bytes (b"" = nothing yet), write(bytes), close()

    def send(self, line: str):
        with self.wlock:
            try:
                self.write(line.encode() + b"\n")
            except (OSError, ValueError, AttributeError):
                pass                       # not connected; the reader notices

    def run(self):
        while not self.stopping:
            try:
                self.open()
            except Exception as e:         # pylint: disable=broad-except
                self.screen.set_link("waiting: %s" % e)
                time.sleep(1)
                continue
            self.screen.set_link("connected")
            self.send("dbg on " + CATS)
            try:
                self._pump()
            except (OSError, ValueError) as e:
                self.screen.set_link("disconnected (%s)" % e)
            finally:
                self.close()
            time.sleep(0.5)

    def _pump(self):
        buf, last_on, last_full, heard = b"", 0.0, 0.0, time.monotonic()
        while not self.stopping:
            now = time.monotonic()
            if now - last_on > KEEPALIVE_S:
                last_on = now
                self.send("@on")
            if self.screen.need_full and now - last_full > 1:
                last_full = now
                self.screen.need_full = False
                self.send("@full")
            got = self.read()
            if got:
                heard = now
            self.screen.set_silent(now - heard > SILENT_S)
            buf += got
            *lines, buf = buf.split(b"\n")
            for line in lines:
                if self.record:
                    self.record.write(self.screen.name, line)
                self.screen.feed(line)


class SerialLink(Link):
    def __init__(self, screen, port, record=None):
        super().__init__(screen, record)
        self.port, self.ser = port, None

    def open(self):
        import serial
        from serial.tools import list_ports
        port = self.port
        if not port:
            found = [p for p in list_ports.comports() if p.vid is not None]
            found.sort(key=lambda p: p.vid != 0x303A)      # Espressif first
            if not found:
                raise OSError("no USB serial port, plug in the T-Deck")
            port = found[0].device
        self.ser = serial.Serial(port, 115200, timeout=0.05, write_timeout=1)

    def read(self):
        return self.ser.read(max(1, self.ser.in_waiting))

    def write(self, data):
        self.ser.write(data)

    def close(self):
        try:
            self.ser.close()
        except OSError:
            pass
        self.ser = None


class SimLink(Link):
    def __init__(self, screen, program, record=None):
        super().__init__(screen, record)
        self.program, self.proc, self.fd = program, None, None
        self.cwd = ROOT                    # its data folder is created here

    def open(self):
        if not Path(self.program).exists():
            raise OSError("simulator not built, run: pio run -e native")
        self.proc = subprocess.Popen([str(self.program), "--device"], cwd=self.cwd, stdin=subprocess.PIPE,
                                     stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, bufsize=0)
        self.q: deque = deque()
        proc, q = self.proc, self.q

        def drain():
            while True:
                b = proc.stdout.read(65536)
                q.append(b)
                if not b:
                    return
        threading.Thread(target=drain, daemon=True).start()

    def read(self):
        if not self.q:
            time.sleep(0.005)
            return b""
        b = self.q.popleft()
        if not b:
            raise OSError("simulator exited")
        return b

    def write(self, data):
        self.proc.stdin.write(data)

    def close(self):
        self.proc.kill()
        self.proc.wait()


class ReplayLink(Link):
    """Plays a recording back at its original speed."""

    def __init__(self, screen, path, speed):
        super().__init__(screen)
        self.path, self.speed = path, speed

    def send(self, line):
        pass

    def run(self):
        self.screen.set_link("connected")
        last = None
        for name, t, line in read_record(self.path):
            if name != self.screen.name:
                continue
            if last is not None and self.speed:
                time.sleep(max(0, t - last) / self.speed)
            last = t
            self.screen.feed(line)
        self.screen.set_link(END)


class Record:
    """Session file: one '<unix time> <source> <line>' per device line."""

    def __init__(self, path):
        Path(path).parent.mkdir(parents=True, exist_ok=True)
        self.f = open(path, "ab")
        self.lock = threading.Lock()

    def write(self, name, line):
        with self.lock:
            self.f.write(b"%.3f %s %s\n" % (time.time(), name.encode(), line))
            self.f.flush()


def read_record(path):
    with open(path, "rb") as f:
        for raw in f:
            t, name, line = raw.rstrip(b"\n").split(b" ", 2)
            yield name.decode(), float(t), line


# ---------------------------------------------------------------- web page

class Hub:
    """Fans events out to the open browser windows."""

    def __init__(self):
        self.lock = threading.Lock()
        self.viewers: list = []
        self.screens: dict = {}
        self.links: dict = {}

    def notify(self, _name, ev):
        with self.lock:
            for v in self.viewers:
                v.append(ev)

    def join(self) -> tuple:
        events: list = []
        # Hold every screen while joining, so no change falls between snapshot and stream.
        locks = [s.lock for s in self.screens.values()]
        for lk in locks:
            lk.acquire()
        try:
            snap = [e for s in self.screens.values() for e in s.snapshot()]
            with self.lock:
                self.viewers.append(events)
        finally:
            for lk in locks:
                lk.release()
        return snap, events

    def leave(self, events):
        with self.lock:
            self.viewers = [v for v in self.viewers if v is not events]

    def take(self, events) -> list:
        with self.lock:
            out, events[:] = list(events), []
            return out


def check_input(line) -> bool:
    """Only the mirror's own input commands and single console lines pass."""
    if not isinstance(line, str) or len(line) > 150 or not line.isprintable():
        return False
    if not line.startswith("@"):
        return bool(line.strip())
    p = line[1:].split(" ")
    if p[0] == "key":
        return len(p) == 2 and p[1] in KEYS
    if p[0] in ("up", "full"):
        return len(p) == 1
    want = {"char": 2, "down": 3, "move": 3}.get(p[0])
    return len(p) == want and all(v.isdigit() for v in p[1:])


def make_handler(hub: Hub, token: str):
    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *a):
            pass

        def _reply(self, code, body=b"", kind="text/plain; charset=utf-8", extra=()):
            self.send_response(code)
            self.send_header("Content-Type", kind)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            for k, v in extra:
                self.send_header(k, v)
            self.end_headers()
            self.wfile.write(body)

        def _allowed(self) -> bool:
            # The page controls a real device: other web pages and LAN users need the key.
            key = parse_qs(urlparse(self.path).query).get("key", [""])[0]
            if secrets.compare_digest(key.encode(), token.encode()):
                return True
            self._reply(403, b"Open the link that tdeck_mirror.py printed.")
            return False

        def do_GET(self):
            path = urlparse(self.path).path
            if path == "/favicon.ico":
                return self._reply(204)
            if not self._allowed():
                return None
            if path == "/":
                return self._reply(200, PAGE.read_bytes(), "text/html; charset=utf-8",
                                   [("Referrer-Policy", "no-referrer")])
            if path == "/shot.png":
                src = parse_qs(urlparse(self.path).query).get("src", [""])[0]
                s = hub.screens.get(src)
                if not s:
                    return self._reply(404)
                with s.lock:
                    fb = bytes(s.fb)
                return self._reply(200, png(fb), "image/png")
            if path == "/events":
                return self._events()
            return self._reply(404)

        def _events(self):
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            snap, events = hub.join()
            quiet = time.monotonic()
            try:
                self.wfile.write(b"data: " + json.dumps(snap).encode() + b"\n\n")
                while True:
                    out = hub.take(events)
                    if out:
                        self.wfile.write(b"data: " + json.dumps(out).encode() + b"\n\n")
                        quiet = time.monotonic()
                    elif time.monotonic() - quiet > 5:
                        self.wfile.write(b": still here\n\n")
                        quiet = time.monotonic()
                    time.sleep(0.03)
            except OSError:
                pass
            finally:
                hub.leave(events)

        def do_POST(self):
            if not self._allowed():
                return None
            try:
                n = int(self.headers.get("Content-Length", "0"))
                msg = json.loads(self.rfile.read(min(n, 10000)))
                link, lines = hub.links[msg["src"]], msg["lines"]
                if not all(check_input(v) for v in lines):
                    raise ValueError
            except (ValueError, KeyError, TypeError):
                return self._reply(400, b"bad input")
            for v in lines:
                link.send(v)
            return self._reply(204)
    return Handler


# ---------------------------------------------------------------- main

def selftest():
    assert crc16(b"123456789") == 0x29B1
    assert rle_decode(bytes([1, 1, 2, 3, 4, 129, 9, 8])) == bytes([1, 2, 3, 4, 9, 8, 9, 8, 9, 8])
    got = []
    s = Screen("t", lambda n, e: got.append(e))
    s.on_input = lambda line: got.append(line)
    s.feed(RS + b"hello 1 320 240")
    tile = struct.pack("<256H", *([0xF800] * 256))
    enc = base64.b64encode(bytes([255, 0, 0xF8]) + bytes([253, 0, 0xF8])).decode()
    good = "f 21 %04x %s" % (crc16(tile), enc)
    s.feed(b"lz> " + RS + good.encode())
    assert s.fb[(16 * W + 16) * 2:(16 * W + 16) * 2 + 2] == b"\x00\xf8" and not s.need_full
    crcs = [crc16(bytes(512))] * TILES
    crcs[21] = crc16(tile)
    s.feed(RS + b"h %04x" % crc16(struct.pack("<300H", *crcs)))
    assert s.synced
    s.feed(RS + good.replace("f 21 ", "f 22 ").replace("%04x" % crc16(tile), "0000").encode())
    assert s.need_full
    s.feed(b'lz> 12 KEY  enter (trackball)' + RS + b"k enter 0 trackball")
    assert list(s.trace)[-1] == [12, "KEY", "enter (trackball)"] and "@key enter" in got
    del got[:]
    for line in (b"d 5 90", b"m 5 60", b"u 5 40"):
        s.feed(RS + line)
    assert [g for g in got if isinstance(g, str)] == ["@down 5 90", "@move 5 60", "@move 5 40", "@up"]
    s.feed(RS + b"t 1")
    s.feed(RS + "x 1 2 3 4 hé llo".encode())
    assert s.texts == [[1, 2, 3, 4, "hé llo"]]
    assert check_input("@key up") and check_input("dbg screen") and check_input("@down 1 2")
    assert not check_input("@key up\n@off") and not check_input("@on") and not check_input("@down 1 x")
    assert png(bytes(W * H * 2))[:4] == b"\x89PNG"
    print("selftest ok")


def wait_synced(screen, seconds, replay=False):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        with screen.lock:
            if screen.synced and screen.state and any(screen.fb) and (screen.link == END or not replay):
                return True
        time.sleep(0.05)
    return False


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", help="serial port (default: find the T-Deck)")
    ap.add_argument("--sim", action="store_true", help="mirror the simulator, no hardware needed")
    ap.add_argument("--compare", action="store_true",
                    help="T-Deck and simulator side by side; input on the T-Deck is repeated in the simulator")
    ap.add_argument("--sim-program", default=str(ROOT / ".pio/build/native/program"), help="simulator to run")
    ap.add_argument("--replay", metavar="LOG", help="play back a recorded session")
    ap.add_argument("--speed", type=float, default=1, help="replay speed; 0 = as fast as possible")
    ap.add_argument("--log", help="recording file (default: logs/mirror-<time>.log)")
    ap.add_argument("--no-log", action="store_true", help="do not record")
    ap.add_argument("--shot", metavar="PNG", help="save one screenshot, print the page, exit")
    ap.add_argument("--bind", default="127.0.0.1",
                    help="address to serve on; 0.0.0.0 lets other computers open the link and control the T-Deck")
    ap.add_argument("--http", type=int, default=8787, help="web port (default: 8787)")
    ap.add_argument("--no-open", action="store_true", help="do not open the browser")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        selftest()
        return 0

    use_usb = not (a.sim or a.replay)
    if (a.sim or a.compare) and not Path(a.sim_program).exists():
        print("simulator not found at %s, build it with: pio run -e native" % a.sim_program)
        return 2
    if use_usb:
        try:
            import serial  # noqa: F401  pylint: disable=unused-import
        except ImportError:
            print("pip install pyserial")
            return 2

    record = None
    if not (a.no_log or a.replay or a.shot):
        path = a.log or str(ROOT / "logs" / ("mirror-%s.log" % datetime.now().strftime("%Y%m%d-%H%M%S")))
        record = Record(path)
        print("recording to %s (contains everything shown on screen)" % path)

    hub = Hub()

    def add(name, make):
        s = Screen(name, hub.notify)
        hub.screens[name] = s
        hub.links[name] = make(s)
        return s

    if a.replay:
        names = {n for n, _t, _l in read_record(a.replay)}
        for name in sorted(names, reverse=True):
            add(name, lambda s: ReplayLink(s, a.replay, 0 if a.shot else a.speed))
    if use_usb:
        dev = add("tdeck", lambda s: SerialLink(s, a.port, record))
    if a.sim or a.compare:
        add("sim", lambda s: SimLink(s, a.sim_program, record))
    if a.compare and use_usb:
        dev.on_input = hub.links["sim"].send
    if not hub.screens:
        print("the recording is empty")
        return 1

    for link in hub.links.values():
        link.start()

    if a.shot:
        s = next(iter(hub.screens.values()))
        ok = wait_synced(s, 120 if a.replay else 15, bool(a.replay))   # a replayed shot does not wait in real time
        with s.lock:
            if ok:
                Path(a.shot).write_bytes(png(bytes(s.fb)))
                print(json.dumps(s.state, ensure_ascii=False))
                for t in s.texts:
                    print("  [%d,%d %dx%d] %s" % tuple(t))
            else:
                print("no complete picture in time (%s)" % s.link)
        for link in hub.links.values():
            link.send("@off")
            link.stopping = True
        time.sleep(0.2)
        return 0 if ok else 1

    token = secrets.token_urlsafe(12)
    try:
        srv = ThreadingHTTPServer((a.bind, a.http), make_handler(hub, token))
    except OSError as e:
        print("cannot serve on %s:%d: %s (try --http <port>)" % (a.bind, a.http, e))
        return 1
    srv.daemon_threads = True
    host = "127.0.0.1" if a.bind in ("0.0.0.0", "::") else a.bind
    url = "http://%s:%d/?key=%s" % (host, srv.server_address[1], token)
    print("mirror: %s   (Ctrl+C to stop)" % url, flush=True)
    if not a.no_open:
        webbrowser.open(url)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        print("\nbye")
    for link in hub.links.values():
        link.send("@off")
        link.stopping = True
    time.sleep(0.2)
    return 0


if __name__ == "__main__":
    sys.exit(main())
