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

The link never changes, and an open page reconnects by itself. Leave the mirror
running and borrow the serial port from it when something else needs the T-Deck:

    python3 scripts/tdeck_mirror.py --release "Updating the T-Deck..."
    python3 scripts/tdeck_mirror.py --resume

Protocol: src/services/debug_mirror.h. Needs Python 3.8+, and pyserial for USB.
"""
from __future__ import annotations

import argparse
import base64
import binascii
import codecs
import hashlib
import http.client
import ipaddress
import json
import os
import queue
import re
import secrets
import signal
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
FAVICON = Path(__file__).resolve().with_name("favicon.ico")   # made by tools/gen_logo.py

TRACE_RE = re.compile(r"^(\d+)\s+([A-Z]{2,4})\s+(.*)$")
KEYS = {"up", "down", "left", "right", "enter", "back", "del"}

HTTP_PORT = 8787
APP_HEADER = "X-TDeck-Mirror"
OLD_REPLY = b"Open the link that tdeck_mirror.py printed"   # what versions without a permanent link say
NOTE = b"--- "                # lines the mirror itself adds to a recording
CARD = b"\x1eB "               # a line about the SD card, see src/services/card_copy.h
CARD_S = 5.0                  # the device is given up when its next line takes longer
CARD_RE = re.compile(r"(ls|get \d{1,10} \d{1,3}) [^\0-\x1f]*")
MANUAL = "manual"             # who holds the port after --release
RELEASE_S = 300               # a released port is taken back after this long
RELEASE_MAX_S = 3600
UPDATING = "Updating the T-Deck..."
SEEN_RECENT_S = 600           # a page this fresh is still open, or was closed on purpose
RECONNECT_S = 6               # an open page finds a restarted server within this time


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

    def details(self) -> dict:
        with self.lock:
            return dict(self.status(), state=self.state, texts=self.texts)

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

def only_text(line: bytes) -> bytes:
    """Leaves out what may be the rest of a torn line with a piece of the SD card: there
    every byte has its top bit set, and unlike a name it is not UTF-8."""
    def check(m):
        try:
            codecs.getincrementaldecoder("utf-8")().decode(m[0])     # its end may be cut off
            return m[0]
        except UnicodeDecodeError:
            return b"?"
    return re.sub(rb"[\x80-\xff]{8,}", check, line)


class Link(threading.Thread):
    """Reads a device, keeps the mirror switched on and reconnects."""

    def __init__(self, screen: Screen, record=None):
        super().__init__(daemon=True)
        self.screen, self.record = screen, record
        self.wlock = threading.Lock()
        self.stopping = False
        self.cond = threading.Condition()
        self.held = False             # somebody else needs the device
        self.busy = False             # it is open, or being opened
        self.card_lock = threading.Lock()
        self.card_id = secrets.randbelow(1 << 30)
        self.card_to = None           # who waits for lines about the SD card

    # subclasses: open() -> None, read() -> bytes (b"" = nothing yet), write(bytes), close()

    def send(self, line: str):
        with self.wlock:
            try:
                self.write(line.encode() + b"\n")
            except (OSError, ValueError, AttributeError):
                pass                       # not connected; the reader notices

    def card(self, what: str) -> list:
        """Asks for a part of the SD card and returns the lines of the answer. These are
        private files: nobody else gets to see them, neither the page nor the recording."""
        with self.card_lock:
            self.card_id += 1
            got, lines = [], queue.Queue()
            self.card_to = (b"%d " % self.card_id, lines)
            self.send("@sd %d %s" % (self.card_id, what))
            try:
                while not got or got[-1][:1] not in (b"z", b"e"):
                    got.append(lines.get(timeout=CARD_S))
            except queue.Empty:
                pass
            self.card_to = None
            return got

    def _take(self, line: bytes):
        """One line from the device."""
        line, about_card, rest = line.partition(CARD)
        to = self.card_to
        if about_card and to and rest.startswith(to[0]):
            to[1].put(rest[len(to[0]):])
        if about_card and not line:
            return
        line = only_text(line)
        if self.record:
            self.record.write(self.screen.name, line)
        self.screen.feed(line)

    def hold(self, seconds: float) -> bool:
        """Close the device and keep it closed. True once it is really closed."""
        with self.cond:
            self.held = True
            return self.cond.wait_for(lambda: not self.busy, seconds)

    def unhold(self):
        with self.cond:
            self.held = False
            self.cond.notify_all()

    def note(self, text: str):
        """A remark in the trace and the recording, for example about a gap."""
        line = NOTE + text.encode() + b" ---"
        if self.record:
            self.record.write(self.screen.name, line)
        self.screen.feed(line)

    def run(self):
        while not self.stopping:
            with self.cond:
                if self.held:
                    self.cond.wait(0.5)
                    continue
                self.busy = True
            try:
                pause = self._session()
            finally:
                with self.cond:
                    self.busy = False
                    self.cond.notify_all()
            if not self.held:
                time.sleep(pause)

    def _session(self) -> float:
        """One connection, until it breaks or is given away. Returns the pause after it."""
        try:
            self.open()
        except Exception as e:             # pylint: disable=broad-except
            self.screen.set_link("waiting: %s" % e)
            return 1
        try:
            self.screen.set_link("connected")
            self.send("dbg on " + CATS)
            self._pump()
            self.send("@off")
            self.screen.set_link("released")
        except Exception as e:             # pylint: disable=broad-except
            self.screen.set_link("disconnected (%s)" % e)   # unplugged: pyserial raises many types
        finally:
            with self.wlock:               # no write may be under way
                self.close()
        return 0.5

    def _pump(self):
        buf, last_on, last_full, heard = b"", 0.0, 0.0, time.monotonic()
        while not self.stopping and (self.card_to or not self.held):      # a piece of the card first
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
                self._take(line)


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
        # exclusive: a second mirror gets an error instead of half of the bytes
        self.ser = serial.Serial(port, 115200, timeout=0.05, write_timeout=1, exclusive=True)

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
        last, gap = None, False
        for name, t, line in read_record(self.path):
            if name != self.screen.name:
                continue
            if last is not None and self.speed:
                wait = max(0, t - last)
                time.sleep((min(wait, 2) if gap else wait) / self.speed)
            last, gap = t, line.startswith(NOTE)       # do not sit through a released port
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
        self.server = {"version": "", "released": None}
        self.on_seen = lambda: None           # a page is open

    def set_released(self, reason):
        with self.lock:
            self.server = dict(self.server, released=reason)
            ev = {"src": "", "kind": "server", "data": self.server}
            for v in self.viewers:
                v.append(ev)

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
                snap.insert(0, {"src": "", "kind": "server", "data": self.server})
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


class PortTaken(Exception):
    pass


class Releases:
    """Lets other programs borrow the T-Deck's port. The mirror takes it back when all
    of them are done, or when their time is up, so a crashed one cannot keep it.
    `store` remembers them: a mirror restarted during a flash must not take the port."""

    def __init__(self, hub: Hub, store: Path):
        self.hub, self.store = hub, store
        self.lock = threading.RLock()
        self.holders: dict = {}               # who -> (until, reason)

    def restore(self):
        """Before the links start."""
        try:
            for who, (until, reason) in json.loads(self.store.read_text("utf-8")).items():
                if 0 < until - time.time() <= RELEASE_MAX_S and self._links():
                    self.holders[str(who)] = (until, str(reason))
        except (OSError, ValueError, TypeError, AttributeError):
            pass
        for k in self._links() if self.holders else []:
            k.hold(0)
            k.screen.set_link("released")
        self._show()

    def _links(self) -> list:
        links = self.hub.links.values()
        return ([k for k in links if isinstance(k, SerialLink)]
                or [k for k in links if isinstance(k, SimLink)])

    def take(self, who: str, reason: str, seconds: float):
        """Returns once the port is free. Asking again extends the time."""
        with self.lock:
            others = [v[1] for k, v in self.holders.items() if k not in (who, MANUAL)]
            if others and who != MANUAL:
                raise PortTaken("another program is using the T-Deck: %s" % others[-1])
            links, first = self._links(), not self.holders
            if not links:
                return
            self.holders.pop(who, None)       # the newest reason is the one shown
            self.holders[who] = (time.time() + seconds, reason)
            self._show()
            if not all([k.hold(8) for k in links]):
                self.give(who)
                raise PortTaken("the mirror could not close the port")
            if first:
                for k in links:
                    k.note("port released, nothing is recorded: " + reason)

    def give(self, who: str, why="port taken back"):
        with self.lock:
            if self.holders.pop(who, None) and not self.holders:
                for k in self._links():
                    k.note(why)
                    k.unhold()
            self._show()

    def _show(self):
        reason = list(self.holders.values())[-1][1] if self.holders else None
        if reason != self.hub.server["released"]:
            self.hub.set_released(reason)
        try:
            self.store.write_text(json.dumps(self.holders), "utf-8")
        except OSError:
            pass

    def expire(self):
        with self.lock:
            for who, (until, _reason) in list(self.holders.items()):
                if time.time() > until:
                    self.give(who, "port taken back, the time was up")

    def watch(self):
        while True:
            time.sleep(0.5)
            self.expire()

    def status(self):
        with self.lock:
            return [{"who": k, "reason": r, "seconds": round(u - time.time())}
                    for k, (u, r) in self.holders.items()]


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


def may_have_link(bound: str, port: int, headers) -> bool:
    """May this visitor without a key be sent to the link with the key? Only somebody at
    this computer who typed the address, or a click on our own page:
    - the server listens on this computer only,
    - Host is ours: a foreign name that was pointed at 127.0.0.1 (DNS rebinding) is not,
    - the browser itself says that no other web page caused the visit. Pages cannot
      set or change Sec-Fetch-*; a browser that does not send it gets the help text."""
    return (ipaddress.ip_address(bound).is_loopback
            and headers.get("Host", "") in ["%s:%d" % (h, port) for h in ("127.0.0.1", "localhost", "[::1]")]
            and headers.get("Sec-Fetch-Site") in ("none", "same-origin")
            and headers.get("Sec-Fetch-Mode") == "navigate"
            and headers.get("Sec-Fetch-Dest") == "document")


HELP_PAGE = b"""<!doctype html><html lang="en"><meta charset="utf-8"><title>T-Deck mirror</title>
<style>body{background:#14171b;color:#e8ebee;font:16px/1.5 system-ui,sans-serif;max-width:60ch;margin:15vh auto;padding:0 20px}a{color:#7fb2ff}</style>
<h1>T-Deck mirror</h1><p>This address needs its key, because the page controls a real T-Deck.</p>
<p><a href="/">Open the mirror</a> (works on the computer the T-Deck is connected to).</p>
<p>If you come back here, run <code>python3 scripts/tdeck_mirror.py</code> in a terminal and open the link it prints.
The link stays the same, so you can bookmark it.</p></html>"""


def make_handler(hub: Hub, token: str, releases: "Releases", page: bytes, about: dict):
    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *a):
            pass

        def _reply(self, code, body=b"", kind="text/plain; charset=utf-8", extra=()):
            self.send_response(code)
            self.send_header("Content-Type", kind)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.send_header(APP_HEADER, "1")
            for k, v in extra:
                self.send_header(k, v)
            self.end_headers()
            self.wfile.write(body)

        def _allowed(self) -> bool:
            # The page controls a real device: other web pages and LAN users need the key.
            key = parse_qs(urlparse(self.path).query).get("key", [""])[0]
            if secrets.compare_digest(key.encode(), token.encode()):
                return True
            u = urlparse(self.path)
            if self.command == "GET" and u.path == "/" and not key:
                bound, port = self.server.server_address[:2]
                if may_have_link(bound, port, self.headers):
                    self._reply(302, extra=[("Location", "/?key=" + token), ("Referrer-Policy", "no-referrer")])
                else:
                    self._reply(403, HELP_PAGE, "text/html; charset=utf-8", [("X-Frame-Options", "DENY")])
                return False
            self._reply(403, b"Wrong key. Run tdeck_mirror.py again, it prints the link.")
            return False

        def _json(self, code, data):
            self._reply(code, json.dumps(data).encode(), "application/json")

        def _status(self):
            self._json(200, dict(about, viewers=len(hub.viewers), released=releases.status(),
                                 screens={n: s.details() for n, s in hub.screens.items()}))

        def do_GET(self):
            path = urlparse(self.path).path
            if path == "/favicon.ico":
                return self._reply(200, FAVICON.read_bytes(), "image/x-icon") if FAVICON.is_file() else self._reply(204)
            if not self._allowed():
                return None
            if path == "/":
                return self._reply(200, page, "text/html; charset=utf-8",
                                   [("Referrer-Policy", "no-referrer")])
            if path == "/shot.png":
                src = parse_qs(urlparse(self.path).query).get("src", [""])[0]
                s = hub.screens.get(src)
                if not s:
                    return self._reply(404)
                with s.lock:
                    fb = bytes(s.fb)
                return self._reply(200, png(fb), "image/png")
            if path == "/status":
                return self._status()
            if path == "/events":
                return self._events()
            return self._reply(404)

        def _events(self):
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            snap, events = hub.join()
            quiet = seen = time.monotonic()
            try:
                hub.on_seen()
                self.wfile.write(b"retry: 1000\ndata: " + json.dumps(snap).encode() + b"\n\n")
                while True:
                    out = hub.take(events)
                    if out:
                        self.wfile.write(b"data: " + json.dumps(out).encode() + b"\n\n")
                        quiet = time.monotonic()
                    elif time.monotonic() - quiet > 5:
                        self.wfile.write(b"data: []\n\n")     # so the page can tell that we are alive
                        quiet = time.monotonic()
                    if time.monotonic() - seen > 5:
                        seen = time.monotonic()
                        hub.on_seen()
                    time.sleep(0.03)
            except OSError:
                pass
            finally:
                hub.leave(events)
                hub.on_seen()

        def do_POST(self):
            if not self._allowed():
                return None
            try:
                n = int(self.headers.get("Content-Length", "0"))
                msg = json.loads(self.rfile.read(min(n, 10000)))
                path = urlparse(self.path).path
                if path in ("/release", "/resume"):
                    return self._port(path, msg)
                if path == "/sd":
                    return self._card(hub.links[msg["src"]], msg["what"])
                link, lines = hub.links[msg["src"]], msg["lines"]
                if not all(check_input(v) for v in lines):
                    raise ValueError
            except (ValueError, KeyError, TypeError):
                return self._reply(400, b"bad input")
            for v in lines:
                link.send(v)
            return self._reply(204)

        def _is_here(self) -> bool:
            peer = self.client_address[0]
            if ipaddress.ip_address(peer).is_loopback or peer == self.connection.getsockname()[0]:
                return True
            self._reply(403, b"only on the computer that runs the mirror")
            return False

        def _card(self, link, what):
            """The SD card for tdeck_backup.py, never over the network."""
            if not self._is_here():
                return None
            if not CARD_RE.fullmatch(what) or len(what.encode()) > 300:
                raise ValueError
            if link.held or link.screen.link != "connected":
                return self._reply(409, ("the T-Deck is " + link.screen.link).encode())
            return self._reply(200, b"\n".join(link.card(what)), "application/octet-stream")

        def _port(self, path, msg):
            if not self._is_here():
                return None
            who = msg["who"]
            if not (isinstance(who, str) and 0 < len(who) < 40):
                raise ValueError
            if path == "/resume":
                releases.give(who)
            else:
                reason, seconds = msg["reason"], float(msg["seconds"])
                if not (isinstance(reason, str) and 0 < len(reason) <= 120 and reason.isprintable()
                        and 1 <= seconds <= RELEASE_MAX_S):
                    raise ValueError
                try:
                    releases.take(who, reason, seconds)
                except PortTaken as e:
                    return self._json(409, {"error": str(e)})
            return self._status()
    return Handler


class Server(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = os.name != "nt"      # on Windows this would allow two servers on one port

    def handle_error(self, request, client_address):
        if not isinstance(sys.exc_info()[1], ConnectionError):      # a closed tab is not an error
            super().handle_error(request, client_address)


# ---------------------------------------------------------------- one mirror per user

def config_dir() -> Path:
    return Path(os.environ.get("LIMITLEZZ_CONFIG_DIR") or Path.home() / ".config" / "limitlezz")


def load_key() -> str:
    """The permanent key in the link. Readable by this user only."""
    path = config_dir() / "mirror-key"
    path.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
    for _ in range(3):
        try:
            if path.stat().st_mode & 0o077 and os.name != "nt":
                path.chmod(0o600)
            key = path.read_text("ascii", "replace").strip()
            if re.fullmatch(r"[A-Za-z0-9_-]{16,}", key):
                return key
            path.unlink()                      # empty or damaged
        except FileNotFoundError:
            pass
        tmp = path.with_name("mirror-key.%s" % secrets.token_hex(6))
        fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        with os.fdopen(fd, "w") as f:
            f.write(secrets.token_urlsafe(24) + "\n")
        try:
            os.link(tmp, path)                 # never replaces the key of a mirror started at the same time
        except FileExistsError:
            pass
        finally:
            tmp.unlink()
    raise OSError("cannot keep the key in %s" % path)


class OldMirror(Exception):
    """A tdeck_mirror.py from before the permanent link has the port."""

    def __init__(self, http_port):
        super().__init__("an old tdeck_mirror.py is running on port %d. Stop it once (Ctrl+C in its "
                         "terminal, or: pkill -f tdeck_mirror.py)" % http_port)


def ask(path: str, http_port=HTTP_PORT, body=None, host="127.0.0.1", timeout=15):
    """Talk to this user's running mirror: (HTTP status, reply), or None if none runs."""
    host = "127.0.0.1" if host in ("0.0.0.0", "::") else host
    con = http.client.HTTPConnection(host, http_port, timeout=timeout)      # no proxy, unlike urllib
    try:
        con.request("GET" if body is None else "POST", "%s%skey=%s" % (path, "&" if "?" in path else "?", load_key()),
                    None if body is None else json.dumps(body))
        res = con.getresponse()
        data = res.read()
    except TimeoutError:                       # it may still have the serial port
        raise OSError("the mirror on port %d does not answer; stop it" % http_port) from None
    except (OSError, http.client.HTTPException):
        return None
    finally:
        con.close()
    if not res.getheader(APP_HEADER):
        if data.startswith(OLD_REPLY):
            raise OldMirror(http_port)
        return None
    if res.status == 403:
        raise OSError("the mirror on port %d belongs to another user or has another key; restart it" % http_port)
    return res.status, json.loads(data) if res.getheader("Content-Type") == "application/json" else data


def ask_release(who, reason, seconds, http_port=HTTP_PORT, host="127.0.0.1"):
    """The running mirror's status once the port is free, or None if none runs."""
    got = ask("/release", http_port, {"who": who, "reason": reason, "seconds": seconds}, host)
    if got and got[0] != 200:
        raise PortTaken(got[1]["error"] if got[0] == 409 else "bad release request")
    return got and got[1]


class Borrow:
    """`with Borrow("bench", "Measuring the speed..."):` the T-Deck's port is free inside.
    Does nothing if no mirror runs. If this program dies, the mirror takes the port
    back after `seconds`."""

    def __init__(self, name, reason, http_port=HTTP_PORT, seconds=60.0):
        self.who = "%s-%d" % (name, os.getpid())
        self.reason, self.http_port, self.seconds = reason, http_port, seconds
        self.mirror = None                     # its status, None if none runs
        self.done = threading.Event()

    def __enter__(self):
        self.mirror = ask_release(self.who, self.reason, self.seconds, self.http_port)
        if self.mirror:
            threading.Thread(target=self._renew, daemon=True).start()
        return self

    def _renew(self):
        while not self.done.wait(self.seconds / 4):
            try:
                ask_release(self.who, self.reason, self.seconds, self.http_port)
            except (OSError, PortTaken, OldMirror):
                pass
            if self.done.is_set():             # ended meanwhile: do not leave it released
                self._resume()

    def _resume(self):
        try:
            ask("/resume", self.http_port, {"who": self.who})
        except (OSError, OldMirror):
            pass

    def __exit__(self, *exc):
        self.done.set()
        if self.mirror:
            self._resume()


def code_version() -> str:
    return hashlib.sha256(Path(__file__).read_bytes() + PAGE.read_bytes()).hexdigest()[:12]


def report_running(st: dict, wanted: set) -> int:
    print("mirror: %s   (already running, process %d)" % (st["url"], st["pid"]), flush=True)
    for h in st["released"]:
        print("the T-Deck's port is released for %d s: %s" % (h["seconds"], h["reason"]))
    if st["code"] != code_version():
        print("it runs another version of this script; to update it, stop it and start it again. "
              "The open page stays.")
    if not wanted <= set(st["screens"]):
        print("it shows only: %s. For another view, stop it or add --http %d"
              % (", ".join(st["screens"]), HTTP_PORT + 1))
        return 1
    return 0


def should_open(seen_ago, viewers: int):
    """Open a browser tab? None = decide after RECONNECT_S, when an open page had its chance."""
    if viewers or (seen_ago is not None and seen_ago < SEEN_RECENT_S):
        return False
    return True if seen_ago is None else None


def open_page(url, seen: Path, hub: Hub):
    try:
        ago = max(0.0, time.time() - seen.stat().st_mtime)
    except OSError:
        ago = None
    want = should_open(ago, len(hub.viewers))
    if want is None:
        time.sleep(RECONNECT_S)
        want = not hub.viewers
    if want:
        webbrowser.open(url)
    elif not hub.viewers:
        print("no new tab: the page was open a moment ago and reconnects by itself", flush=True)


def shot_from_running(st: dict, a) -> int:
    end = time.monotonic() + 15
    while not (st["screens"]["tdeck"]["synced"] and st["screens"]["tdeck"]["state"]):
        if st["released"] or time.monotonic() > end:
            print("no complete picture in time (%s)" % (st["released"][-1]["reason"] if st["released"]
                                                        else st["screens"]["tdeck"]["link"]))
            return 1
        time.sleep(0.2)
        got = ask("/status", a.http, host=a.bind)
        if not got:
            print("the mirror stopped")
            return 1
        st = got[1]
    got = ask("/shot.png?src=tdeck", a.http, host=a.bind)
    if not got or got[0] != 200:
        print("the mirror stopped")
        return 1
    Path(a.shot).write_bytes(got[1])
    print_screen(st["screens"]["tdeck"]["state"], st["screens"]["tdeck"]["texts"])
    return 0


def print_screen(state, texts):
    print(json.dumps(state, ensure_ascii=False))
    for t in texts:
        print("  [%d,%d %dx%d] %s" % tuple(t))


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
    here = {"Host": "127.0.0.1:8787", "Sec-Fetch-Site": "none", "Sec-Fetch-Mode": "navigate",
            "Sec-Fetch-Dest": "document"}
    assert may_have_link("127.0.0.1", 8787, here)
    assert not may_have_link("0.0.0.0", 8787, here)
    assert not may_have_link("127.0.0.1", 8787, dict(here, Host="evil.example:8787"))
    assert not may_have_link("127.0.0.1", 8787, dict(here, **{"Sec-Fetch-Site": "cross-site"}))
    assert should_open(None, 0) and should_open(60, 0) is False and should_open(9999, 1) is False
    assert should_open(9999, 0) is None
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
    ap.add_argument("--http", type=int, default=HTTP_PORT, help="web port (default: %(default)s)")
    ap.add_argument("--no-open", action="store_true", help="do not open the browser")
    ap.add_argument("--release", nargs="?", const=UPDATING, metavar="REASON",
                    help="make the running mirror close the serial port, and show REASON on the page; "
                         "returns when the port is free. Repeat it to extend the time")
    ap.add_argument("--for", dest="seconds", type=float, default=RELEASE_S, metavar="SECONDS",
                    help="with --release: take the port back after this long (default: %(default)s)")
    ap.add_argument("--resume", action="store_true", help="make the running mirror take the port back")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        selftest()
        return 0
    try:
        return serve(a)
    except (OldMirror, PortTaken, OSError) as e:
        print(e)
        return 1


def release_or_resume(a) -> int:
    if a.release is None:
        got = ask("/resume", a.http, {"who": MANUAL}, a.bind)
        st = got and got[1]
    else:
        if not (0 < len(a.release) <= 120 and a.release.isprintable() and 1 <= a.seconds <= RELEASE_MAX_S):
            print("the reason can have 120 characters, and --for goes from 1 to %d seconds" % RELEASE_MAX_S)
            return 2
        st = ask_release(MANUAL, a.release, a.seconds, a.http, a.bind)
    if not st:
        print("no mirror is running on port %d" % a.http)
    elif a.release is not None:
        print("the port is free for %d s" % a.seconds)
    elif st["released"]:
        print("not yet, another program is using the T-Deck: %s" % st["released"][-1]["reason"])
    else:
        print("the mirror has the port again")
    return 0


def serve(a) -> int:
    if a.release is not None or a.resume:
        return release_or_resume(a)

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

    wanted = {"tdeck"} if use_usb else set()
    if a.sim or a.compare:
        wanted.add("sim")
    if a.replay:
        wanted.add("the recording")            # never what a running mirror shows
    if use_usb or not a.shot:
        running = ask("/status", a.http, host=a.bind)
        if running and not a.shot:
            return report_running(running[1], wanted)
        if running and "tdeck" in running[1]["screens"]:
            return shot_from_running(running[1], a)

    srv = None
    hub = Hub()
    if not a.shot:                             # before the device: only one mirror may have it
        token = load_key()
        page = PAGE.read_bytes()
        hub.server["version"] = version = hashlib.sha256(page).hexdigest()[:12]
        about = {"pid": os.getpid(), "code": code_version(), "card": True}      # knows /sd
        releases = Releases(hub, config_dir() / ("mirror-released-%d" % a.http))
        try:
            srv = Server((a.bind, a.http), make_handler(
                hub, token, releases, page.replace(b"@PAGE_VERSION@", version.encode()), about))
        except OSError as e:
            running = ask("/status", a.http, host=a.bind)      # started at the same moment
            if running:
                return report_running(running[1], wanted)
            print("cannot serve on %s:%d: %s (try --http <port>)" % (a.bind, a.http, e))
            return 1
        host = "127.0.0.1" if a.bind in ("0.0.0.0", "::") else a.bind
        about["url"] = url = "http://%s:%d/?key=%s" % (host, srv.server_address[1], token)

    record = None
    if not (a.no_log or a.replay or a.shot):
        path = a.log or str(ROOT / "logs" / ("mirror-%s.log" % datetime.now().strftime("%Y%m%d-%H%M%S")))
        record = Record(path)
        print("recording to %s (contains everything shown on screen)" % path)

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

    if srv:
        releases.restore()
    for link in hub.links.values():
        link.start()

    if a.shot:
        s = next(iter(hub.screens.values()))
        ok = wait_synced(s, 120 if a.replay else 15, bool(a.replay))   # a replayed shot does not wait in real time
        with s.lock:
            if ok:
                Path(a.shot).write_bytes(png(bytes(s.fb)))
                print_screen(s.state, s.texts)
            else:
                print("no complete picture in time (%s)" % s.link)
        for link in hub.links.values():
            link.send("@off")
            link.stopping = True
        time.sleep(0.2)
        return 0 if ok else 1

    seen = config_dir() / ("mirror-seen-%d" % srv.server_address[1])

    def on_seen():
        try:
            seen.touch()
        except OSError:
            pass
    print("mirror: %s   (Ctrl+C to stop)" % url, flush=True)
    if not a.no_open:
        threading.Thread(target=open_page, args=(url, seen, hub), daemon=True).start()
    hub.on_seen = on_seen
    threading.Thread(target=releases.watch, daemon=True).start()

    def stop(*_):
        raise KeyboardInterrupt
    signal.signal(signal.SIGTERM, stop)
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
