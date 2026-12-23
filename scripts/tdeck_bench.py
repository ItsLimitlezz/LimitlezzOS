#!/usr/bin/env python3
"""
Speed test for the LimitlezzOS UI on a real T-Deck.

Walks a fixed tour of the screens over the USB console and prints how long each
one takes to open, to move the focus and to scroll, and the worst stall.

    python3 scripts/tdeck_bench.py --json before.json
    python3 scripts/tdeck_bench.py --json after.json --compare before.json
    python3 scripts/tdeck_bench.py --sim        # dry run in the simulator

It only navigates. The firmware takes '@key' only while the screen mirror is on,
so the mirror is switched on to check the current screen, and the key is sent
together with '@off': the key is handled, and drawn, with the mirror off.

A running tdeck_mirror.py lets go of the T-Deck meanwhile and takes it back at the end.

What the numbers mean: docs/tdeck-debugging.md. Needs Python 3.8+ and pyserial.
"""
from __future__ import annotations

import argparse
import atexit
import json
import re
import shutil
import statistics
import sys
import tempfile
import time
from datetime import datetime
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from tdeck_mirror import HTTP_PORT, ROOT, Borrow, OldMirror, PortTaken, SerialLink, SimLink  # noqa: E402
from tdeck_monitor import LineBuffer, MIRROR_BYTE, PROMPT, parse_line  # noqa: E402

CATS = "ui input perf"
KEEPALIVE_S = 2.0          # the firmware drops the mirror after 6 s of silence
SLOW_LOG_GAP_S = 1.1       # the firmware reports at most one slow loop a second
SLOW_LOOP_MS = 200         # and only those longer than this
STEPS = 5
IDLE_S = 30
# Rows start at x=8 on every screen, so a finger here touches only the list
# itself: it scrolls, and can never press a row or a button.
SCROLL_X, SCROLL_TOP, SCROLL_BOTTOM = 2, 70, 210

HOME_X, HOME_PITCH = 9, 75               # grid columns on Home

HOME = "Home"
CONVO = "Conversation"
# shown name, view name in the firmware, position in Home's dock (None = grid)
APPS = [
    ("Messages", "Messages", 0),
    ("Contacts", "Contacts", 2),
    ("Settings", "Settings", 3),
    ("Meshtastic", "Meshtastic", 1),
    ("MeshCore", "MeshCore", None),
    ("App Store", "AppStore", None),
    ("Files", "Files", None),
]
SCREENS = [HOME, "Messages", CONVO] + [a[0] for a in APPS[1:]]

COLUMNS = [                # key, heading, digits, True if a bigger number is better
    ("open_ms", "open ms", 0, False),
    ("step_ms", "step ms", 0, False),
    ("scroll_fps", "scroll/s", 1, True),
    ("scroll_ms", "ms/refresh", 1, False),
    ("scroll_max_ms", "max ms", 0, False),
    ("stall_ms", "stall ms", 0, False),
]
IDLE_ROWS = [
    ("stall_ms", "longest stall (ms)", 0),
    ("stalls_over_50ms", "stalls over 50 ms", 0),
    ("slow_loops", "loops over 200 ms", 0),
    ("rebuilds", "screen rebuilds", 0),
    ("refreshes", "refreshes", 0),
]

SHOW_RE = re.compile(r"^show (\S+) focus (-?\d+)/(\d+) \((\d+) ms\)")
FOCUS_RE = re.compile(r"^focus (-?\d+) -> (-?\d+)")
SLOW_RE = re.compile(r"^slow loop (\d+)ms \(svc (\d+), lvgl (\d+)\)")
REBUILD_RE = re.compile(r"^slow rebuild (\S+) (\d+) ms")
PERF_N_RE = re.compile(r"^refreshes (\d+) in (\d+) ms")
PERF_AVG_RE = re.compile(r"^avg ([\d.]+) ms per refresh \(max (\d+)\), avg (\d+) px")
MASK_RE = re.compile(r"^debug: ([a-z ]+?)(?:\s+\(ring.*)?$")


class BenchError(Exception):
    pass


# ---------------------------------------------------------------- parsing

def split_line(line: str) -> tuple:
    """(console text, mirror text) of one line, without the prompt; the mirror part
    is None if absent."""
    text, mark, mirror = line.rstrip("\r\n").partition(MIRROR_BYTE)
    while text.startswith(PROMPT):
        text = text[len(PROMPT):]
    return text, (mirror if mark else None)


def parse_event(text: str):
    """A trace line as a dict with kind and ms (device clock), or None."""
    ms, tag, msg = parse_line(text)
    if ms is None:
        return None
    if tag == "KEY":
        return {"kind": "key", "ms": ms, "key": msg.split(" ", 1)[0]}
    if tag == "TCH":
        return {"kind": "touch", "ms": ms, "down": msg.startswith("press")}
    m = SHOW_RE.match(msg)
    if m:
        return {"kind": "show", "ms": ms, "view": m[1], "focus": int(m[2]),
                "count": int(m[3]), "took": int(m[4])}
    m = FOCUS_RE.match(msg)
    if m:
        return {"kind": "focus", "ms": ms, "from": int(m[1]), "to": int(m[2])}
    m = SLOW_RE.match(msg)
    if m:
        return {"kind": "slow_loop", "ms": ms, "took": int(m[1]), "svc": int(m[2]), "lvgl": int(m[3])}
    m = REBUILD_RE.match(msg)
    if m:
        return {"kind": "slow_rebuild", "ms": ms, "view": m[1], "took": int(m[2])}
    return None


def parse_perf(lines):
    """The reply to `perf`, or None while it is incomplete."""
    out = {}
    for line in lines:
        m = PERF_N_RE.match(line)
        if m:
            out.update(frames=int(m[1]), window_ms=int(m[2]))
        m = PERF_AVG_RE.match(line)
        if m:
            out.update(avg_ms=float(m[1]), max_ms=int(m[2]), avg_px=int(m[3]))
    return out if "frames" in out and "avg_ms" in out else None


def scroll_result(windows):
    """Speed over consecutive (seconds, perf) windows of one scroll. The window
    in which the scroll ran out is only partly busy, so it is left out."""
    busy = []
    for seconds, p in windows:
        if not p["frames"]:
            break
        busy.append((seconds, p))
    if len(busy) < 2:
        return None                        # stopped too soon to say anything
    busy = busy[:-1]
    frames = sum(p["frames"] for _s, p in busy)
    return {"fps": frames / sum(s for s, _p in busy),
            "ms": sum(p["avg_ms"] * p["frames"] for _s, p in busy) / frames,
            "max_ms": max(p["max_ms"] for _s, p in busy)}


def home_cell(texts, name, dock_at):
    """Focus index of an app in the lower row on Home's first page, found by its label.
    The mirror's "focus_text" is not used: it is stale after a focus move that does
    not rebuild the screen."""
    for x, y, w, _h, text in texts:
        if text == name and 95 <= y < 170:       # below the widgets, above the dock
            cell = (x + w // 2 - HOME_X) // HOME_PITCH
            return dock_at - 4 + cell if 0 <= cell < 4 else None
    return None


def handling_ms(events, k_to_bye_ms=None):
    """How long the UI spent on the key just sent: from the key's trace line to the
    rebuild it caused, all before the mirror's goodbye. A focus move on Home rebuilds nothing; then
    the host's timing of the lines around the key is used."""
    kinds = [e["kind"] for e in events]
    if "bye" in kinds:
        events = events[:kinds.index("bye")]
    keys = [e for e in events if e["kind"] == "key"]
    if not keys:
        return None
    shows = [e for e in events if e["kind"] == "show" and e["ms"] >= keys[0]["ms"]]
    return shows[0]["ms"] - keys[0]["ms"] if shows else k_to_bye_ms


def key_allowed(name, state) -> bool:
    """Last check before a key is sent. Enter only where it opens a screen: anywhere
    else it could send a message, change a setting or install an app. Left and
    right change the brightness in Settings."""
    view = state.get("view")
    if name == "enter":
        return view in (HOME, "Lock") or (view == "Messages" and state.get("tab") == 1)
    if name in ("left", "right"):
        return view in (HOME, "Messages")
    return name in ("up", "down", "back")


def median(values):
    values = [v for v in values if v is not None]
    return round(statistics.median(values), 1) if values else None


def summarize(samples):
    """{measure: [values]} of one screen -> one number per column."""
    row = {k: median(samples.get(k, [])) for k, _h, _d, _b in COLUMNS}
    for k in ("scroll_max_ms", "stall_ms"):        # a worst case, not a typical one
        values = [v for v in samples.get(k, []) if v is not None]
        row[k] = max(values) if values else None
    return row


# ---------------------------------------------------------------- output

def fmt(value, digits=0):
    return "-" if value is None else "%.*f" % (digits, value)


def fmt_stall(value):
    return "<%d" % SLOW_LOOP_MS if value == 0 else fmt(value)


def cell(key, digits, value):
    return fmt_stall(value) if key == "stall_ms" else fmt(value, digits)


def format_table(result, old=None) -> str:
    """The report as text. With an old result every cell reads "before > after"."""
    width = 14 if old else 10
    lines = ["%-13s" % "screen" + "".join(("%%%ds" % (width + 1)) % h for _k, h, _d, _b in COLUMNS)]
    better = worse = 0
    for name, row in result["screens"].items():
        before = (old or {}).get("screens", {}).get(name, {})
        text = "%-13s" % name
        for key, _h, digits, up in COLUMNS:
            new, was = row.get(key), before.get(key)
            c = cell(key, digits, new)
            if old:
                c = "%s > %s" % (cell(key, digits, was), c)
                if new is not None and was is not None and abs(new - was) > max(2, 0.1 * was):
                    good = (new > was) == up
                    better, worse = better + good, worse + (not good)
                    c += "+" if good else "!"
                else:
                    c += " "
            text += " " + c.rjust(width)
        lines.append(text + ("  " + row["note"] if row.get("note") else ""))
    if old:
        lines.append("before > after; + better, ! worse (more than 10%% and 2): %d better, %d worse"
                     % (better, worse))
    idle = result.get("idle")
    if idle:
        lines += ["", "idle on Home, %d s" % idle["seconds"]]
        was = (old or {}).get("idle") or {}
        for key, label, digits in IDLE_ROWS:
            value = fmt(idle.get(key), digits)
            if old:
                value = "%s > %s" % (fmt(was.get(key), digits), value)
            lines.append("  %-20s %s" % (label, value))
    return "\n".join(lines)


# ---------------------------------------------------------------- device

class Device:
    """The console, plus '@key' with the mirror off while the key is handled."""

    def __init__(self, link):
        self.link = link
        self.buf = LineBuffer()
        self.state: dict = {}
        self.texts: list = []              # (x, y, w, h, label) on screen
        self.hello = self.synced = False
        self.last_mirror = 0.0             # when the mirror last sent something
        self.last_slow = 0.0
        self.events: list = []
        self.console: list = []
        self.mirror: list = []             # (host time, line)
        self.has_perf = True
        self.perf_lost = False

    def write(self, *lines):
        self.link.write("".join(x + "\n" for x in lines).encode())

    def pump(self):
        data = self.link.read()
        now = time.monotonic()
        for line in self.buf.feed(data):
            text, mirror = split_line(line)
            if mirror is not None:
                self._mirror(mirror, now)
            ev = parse_event(text)
            if ev:
                if ev["kind"] == "slow_loop":
                    self.last_slow = now
                self.events.append(ev)
            elif text:
                self.console.append(text)

    def _mirror(self, s, now):
        kind, _, rest = s.partition(" ")
        if kind != "p":                    # "p" comes every second, busy or not
            self.last_mirror = now
        self.mirror.append((now, s))
        if kind == "hello":
            self.hello, self.synced = True, False
        elif kind == "f":
            self.synced = False
        elif kind == "h":
            self.synced = True
        elif kind == "bye":                # what follows was not caused by the key
            self.events.append({"kind": "bye"})
        elif kind == "t":
            self.texts = []
        elif kind == "x":
            x, y, w, h, text = (rest.split(" ", 4) + [""] * 5)[:5]
            if h.isdigit():
                self.texts.append((int(x), int(y), int(w), int(h), text))
        elif kind == "s":
            try:
                self.state = json.loads(rest)
            except ValueError:
                pass                       # cut on the way; the next one replaces it

    def forget(self):
        self.events, self.console, self.mirror = [], [], []

    def wait(self, done, seconds) -> bool:
        end = time.monotonic() + seconds
        while not done():
            if time.monotonic() > end:
                return False
            self.pump()
        return True

    def rest(self, seconds):
        self.wait(lambda: False, seconds)

    def look(self) -> dict:
        """Mirror on, wait until the screen is still, return which page it is."""
        self.write("@off")                 # a fresh start always sends the state
        self.rest(0.02)
        self.forget()
        self.hello = self.synced = False
        self.state, self.texts = {}, []
        self.write("@on")
        if not self.wait(lambda: self.hello, 3):
            raise BenchError("no answer to '@on'. Is a companion app using the USB port, or is the "
                             "firmware older than the screen mirror?")
        beat = time.monotonic()

        def still():
            nonlocal beat
            now = time.monotonic()
            if now - beat > KEEPALIVE_S:
                beat = now
                self.write("@on")
            return self.synced and self.state and now - self.last_mirror > 0.2
        if not self.wait(still, 10):
            raise BenchError("the screen never came to rest (last page: %s)" % self.state.get("view", "?"))
        # a slow loop caused by switching the mirror on must not hide the next one
        self.rest(max(0.0, self.last_slow + SLOW_LOG_GAP_S - time.monotonic()))
        self.write("@on")
        return self.state

    def perf(self):
        """Read and reset the refresh counters; None in the simulator."""
        if not self.has_perf:
            return None
        self.console = []
        self.perf_lost = False

        def answered():
            return parse_perf(self.console) or any("only knows 'dbg'" in x or "not present" in x
                                                   for x in self.console)
        for _ in range(4):                 # the USB console loses a line now and then
            self.write("perf")
            if self.wait(answered, 2):
                break
            self.perf_lost = True          # and with it the count so far
        else:
            raise BenchError("no answer to 'perf'")
        got = parse_perf(self.console)
        self.has_perf = got is not None
        return got

    def key(self, name, settle=0.5) -> dict:
        """Press a key. Call look() first. Returns what the key cost."""
        if not key_allowed(name, self.state):
            raise BenchError("refused to press %s on %s" % (name, self.state.get("view")))
        for attempt in range(3):
            self.perf()
            self.forget()
            self.write("@key " + name, "@off")
            if self.wait(lambda: any(s.startswith("bye") for _t, s in self.mirror), 8):
                break
            if any(e["kind"] == "key" for e in self.events):
                break                      # handled, only the mirror's lines got lost
            # The mirror had stopped by itself, so the key was ignored. Press it
            # again, but only if the screen is still the same one.
            was = [self.state.get(k) for k in ("view", "tab", "focus")]
            now = self.look()
            if attempt == 2 or was != [now.get(k) for k in ("view", "tab", "focus")]:
                raise BenchError("no answer to '@key %s'" % name)
        self.rest(settle)
        events = list(self.events)
        at = {s.split(" ", 1)[0]: t for t, s in self.mirror}
        host = (at["bye"] - at["k"]) * 1000 if "k" in at and "bye" in at else None
        p = self.perf()
        if self.perf_lost:
            p = None
        shows = [e for e in events if e["kind"] == "show"]
        build = handling_ms(events, host)
        return {"view": shows[-1]["view"] if shows else None,
                "moved": bool(shows) or any(e["kind"] == "focus" for e in events),
                "frames": p["frames"] if p else None,
                # the first refresh redraws the most, so it is the longest one
                "ms": None if build is None or self.perf_lost else build + (p["max_ms"] if p else 0),
                "stall": worst_loop(events)}

    def fling(self, back=False):
        """Flick the list up, or back down, and time the glide after the finger
        lifts, which runs with the mirror off. Returns (windows, worst loop). Call
        look() first."""
        self.forget()
        y, end, step = (SCROLL_TOP, SCROLL_BOTTOM, 20) if back else (SCROLL_BOTTOM, SCROLL_TOP, -20)
        self.write("@down %d %d" % (SCROLL_X, y))
        try:
            if not self.wait(lambda: any(e["kind"] == "touch" for e in self.events), 3):
                raise BenchError("no answer to '@down'")
            while y != end:
                y += step
                self.write("@move %d %d" % (SCROLL_X, y))
                self.rest(0.022)           # touch is read every 30 ms: move in between
        finally:
            self.write("@up")
        if not self.wait(lambda: any(e["kind"] == "touch" and not e["down"] for e in self.events), 3):
            raise BenchError("no answer to '@up'")
        self.write("@off")
        windows = []
        if self.perf() is None:
            self.rest(1.0)
        else:
            self.events = []               # so far the mirror was on
            t = time.monotonic()
            while len(windows) < 30:
                self.rest(0.1)
                p = self.perf()
                if self.perf_lost:
                    windows = []           # a hole in this scroll: do not count it
                    break
                now = time.monotonic()
                windows.append((now - t, p))
                t = now
                if not p["frames"]:
                    break
        return windows, worst_loop(self.events)


def worst_loop(events):
    return max([e["took"] for e in events if e["kind"] == "slow_loop"], default=0)


class Bench:
    def __init__(self, dev, skip=(), say=lambda s: None, sim=False):
        self.dev, self.skip, self.say, self.sim = dev, skip, say, sim
        self.samples = {s: {} for s in SCREENS if s not in skip}
        self.notes: dict = {}

    def add(self, screen, **values):
        for k, v in values.items():
            self.samples.get(screen, {}).setdefault(k, []).append(v)

    def start(self):
        st = self.dev.look()
        if st["view"] == "Onboard" and self.sim:
            self.dev.write("@char 66", "@key enter", "@char 66", "@key enter", "@key down", "@key down",
                           "@key enter", "@key enter")
            self.dev.rest(0.5)
            st = self.dev.look()
        if st["view"] == "Onboard":
            raise BenchError("finish the setup on the T-Deck first")
        if st.get("draft_len"):
            raise BenchError("a message is being written on the T-Deck: send or clear it first")
        self.go_home()

    def go_home(self):
        for _ in range(12):
            st = self.dev.look()
            view = st["view"]
            if st.get("asleep"):
                self.dev.key("up")         # only wakes the screen
            elif view == HOME:
                if not st.get("page") and not st.get("hints"):
                    return st
                if st.get("hints"):
                    self.dev.key("back")
                elif st["count"] - st["focus"] <= 4:
                    self.dev.key("up")     # out of the dock
                else:
                    self.dev.key("left")   # back to the first page
            elif view == "Lock":
                self.dev.key("enter")      # unlocks
            elif view == "Onboard":
                break
            else:
                self.dev.key("back")
        raise BenchError("could not get back to Home")

    # -- Home

    def focus_on(self, name, dock):
        """Move the focus to an app; False if it is not there. On success the state
        was read from the device just now, with the focus on that app."""
        for _ in range(10):
            st = self.dev.look()
            if st["view"] != HOME or st.get("page") or st.get("hints"):
                st = self.go_home()
            here, cols, dock_at = st["focus"], st["cols"], st["count"] - 4
            goal = dock_at + dock if dock is not None else home_cell(self.dev.texts, name, dock_at)
            if goal is None:
                return False
            if here == goal:
                return True
            sideways = here % cols != goal % cols
            # The first grid row can hold a disabled app, which the focus cannot
            # enter, and its ends flip the page: move sideways in the dock.
            if here < dock_at and (dock is not None or sideways):
                key = "down"
            elif sideways:
                key = "right" if goal % cols > here % cols else "left"
            else:
                key = "up"
            if not self.dev.key(key, 0.1)["moved"]:
                return False               # disabled in this firmware
        return False

    def bench_home_steps(self):
        if not self.focus_on("Messages", 0):
            raise BenchError("no dock on Home")
        for key in ("right", "right", "right", "left", "left", "left"):    # along the dock
            r = self.dev.key(key)
            if r["moved"]:
                self.add(HOME, step_ms=r["ms"], stall_ms=r["stall"])
            self.dev.look()

    # -- the other screens

    def steps(self, screen, view):
        """Move the focus down the list; without one, as in a chat, down scrolls the page."""
        for _ in range(STEPS):
            if self.dev.look()["view"] != view:
                self.notes[screen] = "left the screen by itself"
                return
            r = self.dev.key("down")
            if not r["moved"] and r["frames"] == 0:      # the end
                return
            self.add(screen, step_ms=r["ms"], stall_ms=r["stall"])

    def scroll(self, screen, view):
        for _ in range(2):
            if self.dev.look()["view"] != view:
                return
            windows, stall = self.dev.fling(back=screen == CONVO)      # a chat opens at its end
            r = scroll_result(windows)
            self.add(screen, stall_ms=stall)
            if r:
                self.add(screen, scroll_fps=r["fps"], scroll_ms=r["ms"], scroll_max_ms=r["max_ms"])

    def measure(self, screen, view, opened):
        self.say("  " + screen)
        self.add(screen, open_ms=opened["ms"], stall_ms=opened["stall"])
        self.scroll(screen, view)          # first: a new screen starts at one end
        self.steps(screen, view)

    def back(self, screen_after, view_after):
        st = self.dev.look()
        if st["view"] in (HOME, "Lock"):
            return
        r = self.dev.key("back", 0.8)
        if r["view"] == view_after and screen_after:
            self.add(screen_after, open_ms=r["ms"], stall_ms=r["stall"])

    def convo(self):
        """Opens a channel, never a direct chat: opening one of those can make the
        radio ask the other node for its key."""
        st = self.dev.look()
        tab = st.get("tab")
        if tab == 0:
            self.dev.key("right")
            st = self.dev.look()
        if st["view"] == "Messages" and st.get("tab") == 1 and st["count"] > 0:
            opened = self.dev.key("enter", 0.8)
            if opened["view"] == "Convo":
                self.measure(CONVO, "Convo", opened)
                self.back(None, "Messages")
            else:
                self.notes[CONVO] = "did not open"
        else:
            self.notes[CONVO] = "no channel to open"
        st = self.dev.look()
        if tab == 0 and st["view"] == "Messages" and st.get("tab") == 1:
            self.dev.key("left")

    def round(self):
        self.go_home()
        if HOME not in self.skip:
            self.say("  " + HOME)
            self.bench_home_steps()
        for name, view, dock in APPS:
            wanted = name not in self.skip
            if not wanted and not (name == "Messages" and CONVO not in self.skip):
                continue
            if not self.focus_on(name, dock):
                self.notes[name] = "not available on this T-Deck"
                continue
            opened = self.dev.key("enter", 0.8)
            if opened["view"] != view:
                self.notes[name] = "opened %s instead" % (opened["view"] or "nothing")
            else:
                if wanted:
                    self.measure(name, view, opened)
                if name == "Messages" and CONVO not in self.skip:
                    self.convo()
            self.back(HOME, HOME)

    def idle(self, seconds):
        """Mirror off, nothing pressed. A question to the console is answered once per
        loop, so a late answer is a loop that was busy with something else."""
        dev = self.dev
        self.go_home()
        dev.write("@off")
        dev.rest(1.2)
        dev.perf()
        dev.forget()
        delays = []
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            dev.console = []
            t = time.monotonic()
            dev.write("dbg hud")           # only asks; also keeps the screen awake
            if not dev.wait(lambda: any(x.startswith("hud:") for x in dev.console), 10):
                raise BenchError("the T-Deck stopped answering for 10 s")
            delays.append((time.monotonic() - t) * 1000)
            dev.rest(0.02)
        events = list(dev.events)
        p = dev.perf()
        usual = statistics.median(delays)
        stalls = [d - usual for d in delays]
        return {"seconds": seconds,
                "stall_ms": round(max(max(stalls), worst_loop(events)), 1),
                "stalls_over_50ms": sum(d > 50 for d in stalls),
                "slow_loops": sum(e["kind"] == "slow_loop" for e in events),
                "rebuilds": sum(e["kind"] == "show" for e in events),
                "refreshes": p["frames"] if p else None}

    def screens(self):
        out = {}
        for name, samples in self.samples.items():
            out[name] = summarize(samples)
            if self.notes.get(name):
                out[name]["note"] = self.notes[name]
        return out


def debug_categories(dev):
    """Which trace categories are on now, to put them back afterwards."""
    dev.console = []
    dev.write("", "dbg")                   # "" ends a half-typed command
    found = []

    def answered():
        found[:] = [m[1] for m in map(MASK_RE.match, dev.console) if m]
        return bool(found)
    if not dev.wait(answered, 5):
        raise BenchError("no answer on the console. Is this LimitlezzOS, and is no other "
                         "program (monitor, companion app) using the port?")
    return found[0]


def run(link, args, say) -> dict:
    link.open()
    dev = Device(link)
    before = None
    try:
        dev.rest(0.5)
        before = debug_categories(dev)
        dev.write("dbg on " + CATS)
        dev.rest(0.2)
        bench = Bench(dev, args.skip, say, args.sim)
        bench.start()
        for n in range(args.rounds):
            say("round %d of %d" % (n + 1, args.rounds))
            bench.round()
        idle = None
        if args.idle:
            say("idle for %d s, do not touch the T-Deck" % args.idle)
            idle = bench.idle(args.idle)
        return {"version": 1, "source": "sim" if args.sim else "tdeck",
                "time": datetime.now().isoformat(timespec="seconds"),
                "rounds": args.rounds, "screens": bench.screens(), "idle": idle}
    finally:
        try:
            dev.write("@off")
            if before is not None:
                dev.write("dbg none", "dbg on " + before if before != "none" else "")
            dev.rest(0.2)
        except (OSError, ValueError):
            pass                           # unplugged
        link.close()


def build_arg_parser():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--port", help="serial port (default: find the T-Deck)")
    p.add_argument("--sim", action="store_true", help="dry run in the simulator, no hardware needed")
    p.add_argument("--sim-program", default=str(ROOT / ".pio/build/native/program"), help="simulator to run")
    p.add_argument("--http", type=int, default=HTTP_PORT,
                   help="web port of the mirror that has to let go of the T-Deck (default: %(default)s)")
    p.add_argument("--json", metavar="FILE", help="also save the numbers here")
    p.add_argument("--compare", metavar="OLD.json", help="show before and after")
    p.add_argument("--rounds", type=int, default=2, help="times to repeat the tour (default: 2)")
    p.add_argument("--idle", type=int, default=IDLE_S, help="seconds of idle test, 0 = none (default: 30)")
    p.add_argument("--skip", action="append", default=[], choices=SCREENS, metavar="SCREEN",
                   help="leave a screen out, can be repeated: " + ", ".join(SCREENS))
    return p


def main() -> int:
    args = build_arg_parser().parse_args()
    args.rounds = max(1, args.rounds)
    old = None
    if args.compare:                       # first: a bad file should not cost a whole run
        try:
            old = json.loads(Path(args.compare).read_text(encoding="utf-8"))
            old["screens"].items()
        except (OSError, ValueError, KeyError, TypeError, AttributeError) as e:
            print("cannot read %s: %s" % (args.compare, e))
            return 2
    if args.sim:                           # a new data folder: the same demo content every run
        scratch = tempfile.mkdtemp(prefix="tdeck_bench_")
        atexit.register(shutil.rmtree, scratch, ignore_errors=True)
        link = SimLink(None, str(Path(args.sim_program).resolve()))
        link.cwd = scratch
    else:
        try:
            import serial  # noqa: F401  pylint: disable=unused-import
        except ImportError:
            print("pip install pyserial")
            return 2
        link = SerialLink(None, args.port)
    try:
        def say(text):
            print(text, file=sys.stderr, flush=True)
        if args.sim:
            result = run(link, args, say)
        else:
            with Borrow("bench", "Measuring the speed...", args.http):
                result = run(link, args, say)
    except (BenchError, OldMirror, PortTaken, OSError) as e:     # serial.SerialException is an OSError
        print("stopped: %s" % e)
        return 1
    except KeyboardInterrupt:
        print("\nstopped")
        return 1
    if args.json:
        Path(args.json).write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print(format_table(result, old))
    if args.sim:
        print("\nsimulator: no refresh counters, and a computer's speed. Not a measurement of the T-Deck.")
    if old and old.get("source") != result["source"]:
        print("\nwarning: %s is from the %s, this run is from the %s"
              % (args.compare, old.get("source"), result["source"]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
