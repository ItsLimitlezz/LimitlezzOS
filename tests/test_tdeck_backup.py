#!/usr/bin/env python3
"""Tests for scripts/tdeck_backup.py: a made-up SD card in the simulator, read through a mirror
of its own (stdlib unittest only, no hardware). Needs the simulator: pio run -e native"""
import contextlib
import io
import json
import os
import random
import re
import shutil
import stat
import struct
import sys
import threading
import time
import unittest
import warnings
from pathlib import Path
from unittest import mock

sys.path[:0] = [os.path.dirname(os.path.abspath(__file__)),
                os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "scripts")]
import tdeck_backup as tb  # noqa: E402
import tdeck_mirror as tm  # noqa: E402
import test_tdeck_mirror as base  # noqa: E402

PROGRAM = tm.ROOT / ".pio" / "build" / "native" / ("program.exe" if os.name == "nt" else "program")
SECRET = "Das Losungswort heißt Zwetschgenknödel 4711. "
SENT, SENDING, FAILED = 2, 1, 3
LOG, BIG = "limitlezz/m_!a1b2c3d4.log", "Fotos von Ostern/Bär 1.bin"


def message(own, text, status=None, retries=None):
    """A record of a chat's log in the format of its time (v1, v2, v3)."""
    text = text.encode()
    if status is None:
        return struct.pack("<BIH", own, 1700000000, len(text)) + text
    if retries is None:
        return struct.pack("<BIHBI", own, 1700000000, len(text) | 0x8000, status, 77) + text
    return struct.pack("<BIHBIBB", own, 1700000000, len(text) | 0xC000, status, 77, retries, 0) + text


CARD = {
    LOG: message(0, SECRET) + message(1, SECRET * 3, SENT) + message(1, SECRET, SENDING, 1),
    "limitlezz/threads.idx": "!a1b2c3d4|0|77|170|0|1|m_!a1b2c3d4.log|Jörg|{0}\nc:0|1|0|170|2|1|m_c0.log|Public|{0}\n"
                             .format(SECRET).encode(),
    "limitlezz/nodes.db": b"v2|77|!a1b2c3d4|0|0|5|90|1|170|4|0||J|\n9|!00000009|0|0|5|90|1|170\n"
                          b"v2|8|!00000008|0|0|5|90|0|1\n",
    "limitlezz/settings.cfg": b"2|1|74|0\n",
    "limitlezz/mc_id.txt": SECRET.encode().hex().encode(),
    "limitlezz/.probe": b"LZ",
    "limitlezz/apps/demo/data/Größe & Maß (1).txt": SECRET.encode() * 200,
    "limitlezz/empty": b"",
    ".hidden/._x y": b"\0" * 4096,
    BIG: random.Random(1).randbytes(300_000),
    "all bytes": bytes(range(256)) * 16 + b"\xff",
}


@unittest.skipUnless(PROGRAM.exists(), "needs the simulator: pio run -e native")
class TestBackup(base.Case):
    def setUp(self):
        super().setUp()
        warnings.simplefilter("ignore", ResourceWarning)     # the simulator's pipes
        self.addCleanup(os.umask, os.umask(0o022))
        for where, what, value in ((os.environ, "SDL_VIDEODRIVER", "dummy"), (tb.FILE_S, "cannot be read", 0.5)):
            patch = mock.patch.dict(where, {what: value})
            patch.start()
            self.addCleanup(patch.stop)
        patch = mock.patch.object(tb, "QUIET_S", 0)
        patch.start()
        self.addCleanup(patch.stop)
        self.card = self.dir / "lzdata_device"          # the simulator's SD card
        for path, data in CARD.items():
            self.put(path, data)
            old = time.time() - 10       # a change in the same second, of the same size, cannot be seen
            os.utime(self.card / path, (old, old))
        self.out, self.said = self.dir / "out", ""

    def put(self, path, data, mode="wb"):
        (self.card / path).parent.mkdir(parents=True, exist_ok=True)
        with open(self.card / path, mode) as f:
            f.write(data)

    def start(self):
        everything, self.ends, ask = tb.Card.listing, [], tb.Card._ask

        def listing(card, *without):
            """Without the simulator's own files, which it goes on writing."""
            return {p: v for p, v in everything(card, *without).items() if "/" in p or p in CARD or p == "late"}

        def noted(card, what):
            got = ask(card, what)
            self.ends.append(got[-1])
            return got
        for name, new in (("listing", listing), ("_ask", noted)):
            patch = mock.patch.object(tb.Card, name, new)
            patch.start()
            self.addCleanup(patch.stop)
        hub, self.log = tm.Hub(), self.dir / "mirror.log"
        self.screen = hub.screens["sim"] = tm.Screen("sim", hub.notify)
        record = tm.Record(self.log)
        self.link = hub.links["sim"] = tm.SimLink(self.screen, PROGRAM, record)
        self.link.cwd = self.dir
        releases = tm.Releases(hub, self.dir / "released")
        srv = tm.Server(("127.0.0.1", 0), tm.make_handler(hub, tm.load_key(), releases, b"PAGE",
                                                          {"pid": 1, "url": "u", "code": "c", "card": True}))
        self.port = srv.server_address[1]
        for clean in (record.f.close, srv.server_close, srv.shutdown, lambda: self.link.join(5),
                      lambda: setattr(self.link, "stopping", True)):
            self.addCleanup(clean)
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        self.link.start()
        self.wait(lambda: self.screen.live and self.screen.state)

    def wait(self, cond):
        end = time.monotonic() + 20
        while not cond():
            self.assertLess(time.monotonic(), end)
            time.sleep(0.01)

    def ask(self, what):
        return tm.ask("/sd", self.port, {"src": "sim", "what": what})

    def run_it(self, *args):
        """Exit code of the script; what it printed is in self.said."""
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            rc = tb.main(["--sim", "--http", str(self.port), *map(str, args)])
        self.said = out.getvalue()
        self.no_secrets()
        return rc

    def no_secrets(self):
        """Nothing from the card may be in the recording, on the page or on the console."""
        log = self.log.read_bytes()
        seen = log + self.said.encode() + json.dumps(list(self.screen.trace), ensure_ascii=False).encode()
        for word in (b"Zwetschgen", b"Losungswort", SECRET.encode().hex()[:24].encode(), tm.CARD):
            self.assertNotIn(word, seen)
        self.assertNotIn(b"Ostern", log)                     # not even names
        for line in log.splitlines():
            self.assertEqual(tm.only_text(line), line)

    def backup(self, *args):
        rc = self.run_it("--to", self.out, *args)
        self.folder = max(self.out.iterdir(), key=lambda d: d.stat().st_mtime)
        self.manifest = json.loads((self.folder / "manifest.json").read_text("utf-8"))
        return rc

    def same(self, *but):
        files = {f["path"]: f for f in self.manifest["files"]}
        for path in CARD.keys() - set(but):
            data = (self.card / path).read_bytes()
            self.assertEqual((self.folder / "sd" / path).read_bytes(), data, path)
            self.assertEqual((files[path]["size"], files[path]["sha256"]),
                             (len(data), tb.hashlib.sha256(data).hexdigest()), path)

    def test_copy(self):
        self.put(BIG, random.Random(2).randbytes(5_000_000))
        self.start()

        def state():
            return {p: ((self.card / p).read_bytes(), (self.card / p).stat().st_mtime_ns) for p in CARD}
        before = state()
        self.assertEqual(self.backup(), 0, self.said)
        self.same()
        self.assertEqual(state(), before)                    # only read
        self.assertRegex(self.said, r"^\d+ files, 5\.\d MB on the card\n")
        self.assertNotIn("INCOMPLETE", self.said + self.folder.name)
        self.assertTrue(self.manifest["complete"])
        if os.name != "nt":
            self.assertEqual({stat.S_IMODE(p.stat().st_mode) for p in self.out.rglob("*")}, {0o600, 0o700})
            self.assertEqual(stat.S_IMODE(self.out.stat().st_mode), 0o700)
        self.assertEqual(self.screen.link, "connected")      # the mirror went on
        self.assertTrue(self.screen.live)
        self.assertEqual(self.run_it("--compare", self.folder), 0, self.said)
        self.assertIn("everything from the backup is on the card", self.said)

    def test_changes_meanwhile(self):
        self.put(LOG, CARD[LOG] * 500)                       # more than one request
        self.start()
        ask, asked = tb.Card._ask, []

        def grow(card, what):
            asked.append(what)
            if asked.count("get 65536 16 " + LOG) == 1 and what == asked[-1]:       # half of it is copied
                self.put(LOG, message(0, SECRET), "ab")
            if what == "get 0 16 limitlezz/threads.idx":     # the log and the settings are copied already
                self.put(LOG, message(0, SECRET), "ab")
                self.put("limitlezz/settings.cfg", b"2|1|99|0\n")
                self.put("late", b"new")
            return ask(card, what)
        with mock.patch.object(tb.Card, "_ask", grow):
            self.assertEqual(self.backup(), 0, self.said)
        self.same()
        self.assertEqual((self.folder / "sd" / "late").read_bytes(), b"new")
        self.assertIn("3 files are new or changed meanwhile", self.said)
        self.assertGreater(asked.count("get 0 16 " + LOG), 2)

    def test_read_error(self):
        os.environ["LZ_CARD_FAIL"] = "20 21"                 # two pieces of the large file
        self.start()
        take, hurt = tm.Link._take, []

        def damaged(link, line):
            if b" b 81920 4096 " in line and not hurt:       # and one is damaged on the way
                hurt.append(line)
                line = line[:-9] + bytes([line[-9] ^ 4]) + line[-8:]
            take(link, line)
        with mock.patch.object(tm.Link, "_take", damaged):
            self.assertEqual(self.backup(), 0, self.said)
        self.same()
        self.assertEqual((self.ends.count(("e", b"cannot be read")), len(hurt)), (2, 1))

    def test_unreadable_file(self):
        self.start()
        ask = tb.Card._ask

        def broken(card, what):
            return [("e", b"cannot be read")] if what.endswith("bytes") else ask(card, what)
        with mock.patch.object(tb.Card, "_ask", broken):
            self.assertEqual(self.backup(), 1)
        self.assertTrue(self.folder.name.endswith("-INCOMPLETE"))
        self.assertIs(self.manifest["complete"], False)
        self.assertEqual(self.manifest["missing"], {"all bytes": "cannot be read"})
        self.assertIn("NOT COPIED: all bytes (cannot be read)\nINCOMPLETE", self.said)
        self.same("all bytes")
        self.assertEqual(self.run_it("--compare", self.folder), 1)
        self.assertIn("INCOMPLETE", self.said)

    def test_changed_and_unreadable(self):
        """Copied, then changed, and now it cannot be read: the copy is not what is on the card."""
        self.start()
        ask, changed = tb.Card._ask, []

        def broken(card, what):
            if what == "get 0 16 limitlezz/threads.idx" and not changed:     # the log is copied already
                changed.append(what)
                self.put(LOG, message(0, SECRET), "ab")
            return [("e", b"cannot be read")] if changed and what.endswith(" " + LOG) else ask(card, what)
        with mock.patch.object(tb.Card, "_ask", broken):
            self.assertEqual(self.backup(), 1, self.said)
        self.assertTrue(self.folder.name.endswith("-INCOMPLETE"))
        self.assertIs(self.manifest["complete"], False)
        self.assertEqual(self.manifest["missing"], {LOG: "only an older copy, cannot be read"})
        self.same(LOG)
        self.assertEqual((self.folder / "sd" / LOG).read_bytes(), CARD[LOG])

    def test_folder_with_an_error(self):
        self.start()
        ask = tb.Card._ask

        def broken(card, what):
            return [("e", b"cannot be read")] if what == "ls limitlezz/apps" else ask(card, what)
        with mock.patch.object(tb.Card, "_ask", broken):
            self.assertEqual(self.backup(), 1)
        self.assertEqual(list(self.manifest["missing"]), ["limitlezz/apps/"])

    def test_connection_lost(self):
        self.start()
        ask, first = tb.Card._ask, self.link.proc

        def cut(card, what):
            if "get 131072 " in what and self.link.proc is first:
                threading.Timer(0.02, first.kill).start()    # in the middle of the answer
            return ask(card, what)
        with mock.patch.object(tb.Card, "_ask", cut), mock.patch.object(tm, "CARD_S", 1):
            self.assertEqual(self.backup(), 0, self.said)
        self.assertIsNot(self.link.proc, first)
        self.same()

    def test_connection_stays_lost(self):
        self.start()
        ask = tb.Card._ask

        def cut(card, what):
            if "get 131072 " in what:
                self.link.program = self.dir / "gone"
                self.link.proc.kill()
            return ask(card, what)
        with mock.patch.object(tb.Card, "_ask", cut), mock.patch.object(tm, "CARD_S", 1), \
                mock.patch.dict(tb.CARD_S, {"": 2}):
            self.assertEqual(self.backup(), 1)
        self.assertTrue(self.folder.name.endswith("-INCOMPLETE"))
        self.assertIn("waiting: ", self.said)
        self.assertEqual(self.manifest["missing"][BIG], "not reached")

    def test_patient(self):
        """Unplugged for longer than it waits otherwise: it goes on as if nothing had been."""
        self.start()
        ask, program, first = tb.Card._ask, self.link.program, self.link.proc

        def cut(card, what):
            if "get 131072 " in what and self.link.proc is first and self.link.program == program:
                self.link.program = self.dir / "gone"
                first.kill()
                threading.Timer(4, lambda: setattr(self.link, "program", program)).start()
            return ask(card, what)
        with mock.patch.object(tb.Card, "_ask", cut), mock.patch.object(tm, "CARD_S", 1), \
                mock.patch.dict(tb.CARD_S, {"": 2}):
            self.assertEqual(self.backup("--patient"), 0, self.said)
        self.assertIn("waiting: ", self.said)
        self.same()

    def test_gives_way(self):
        """Nothing is read while the screen shows that somebody uses the T-Deck."""
        self.start()
        ask, seen, early = tm.ask, [0], []

        def used(path, *args, **more):
            if path != "/status":
                early.extend([path] * (seen[0] < 6))
                return ask(path, *args, **more)
            seen[0] += 1                         # the first one is asked by main()
            state = {"asleep": False, "texts": [[0, 0, 9, 9, str(min(seen[0], 5))]]}
            return 200, {"card": True, "screens": {"sim": {"state": state}}}
        with mock.patch.object(tm, "ask", used), mock.patch.object(tb, "QUIET_S", 0.4):
            self.assertEqual(self.backup(), 0, self.said)
        self.assertEqual(early, [])
        self.assertEqual(self.said.count("waiting: the T-Deck is being used"), 1)
        self.same()

    def test_continue(self):
        """A copy that was killed, so without a manifest: only what is missing is copied."""
        for path in CARD:
            self.put(path, CARD[path])
            os.utime(self.card / path, (1766500000,) * 2)
        os.utime(self.card / "all bytes", (315532800,) * 2)  # 1980: saved while the clock was not set
        self.start()
        self.assertEqual(self.backup(), 0, self.said)
        done, torn = self.folder, "limitlezz/apps/demo/data/Größe & Maß (1).txt"
        self.folder = done.rename(done.parent / (done.name + "-INCOMPLETE"))
        self.assertEqual(self.run_it("--continue", done), 1)
        self.assertIn("is not an unfinished backup", self.said)
        (self.folder / "manifest.json").unlink()
        (self.folder / "sd" / torn).write_bytes(CARD[torn][:4096])               # it was killed here
        (self.folder / "sd" / "limitlezz" / "nodes.db").unlink()
        self.put("limitlezz/settings.cfg", b"2|1|99|0\n")     # another value since then, as long as the old one
        self.put("limitlezz/mc_id.txt", CARD["limitlezz/mc_id.txt"])             # saved again
        ask, asked = tb.Card._ask, []
        with mock.patch.object(tb.Card, "_ask", lambda card, what: asked.append(what) or ask(card, what)):
            self.assertEqual(self.run_it("--continue", self.folder), 0, self.said)
        self.assertEqual({w.split(" ", 3)[3] for w in asked if w.startswith("get")} - {"late"},
                         {torn, "limitlezz/nodes.db", "limitlezz/settings.cfg", "limitlezz/mc_id.txt", "all bytes"})
        self.folder = done
        self.assertEqual(list(self.out.iterdir()), [done])
        self.manifest = json.loads((done / "manifest.json").read_text("utf-8"))
        self.assertTrue(self.manifest["complete"])
        self.same()
        self.assertRegex(self.said, r"%d of them are there already, 0.0 MB to go" % (len(CARD) - 5))
        self.assertEqual(self.run_it("--compare", done), 0, self.said)

    def test_only_the_card(self):
        self.start()
        (self.dir / "outside").write_text(SECRET)
        for path in ("..", "../outside", "limitlezz/../../outside", "limitlezz\\..\\..\\outside", "./empty", "",
                     str(self.dir / "outside"), "limitlezz//empty", "limitlezz/", "limitlezz/.."):
            for what in ("get 0 1 ", "ls ")[:1 + bool(path)]:
                self.assertEqual(self.ask(what + path)[1][:10], b"e bad path", path)
        self.assertTrue(self.ask("ls ")[1].startswith(b"s 0 0 \n"))
        for what in ("rm x", "get 0 1", "get -1 1 x", "ls x\n@off", "ls " + "x" * 300, 5):
            self.assertEqual(self.ask(what)[0], 400, what)
        self.no_secrets()

    def test_locked(self):
        self.put("identity.txt", b"Test|TS\n")               # or it would start with the setup
        self.put("security.cfg", b"1|pin-sha256|1000|%s|%s\n" % (b"0" * 16, b"0" * 64))
        self.start()
        self.assertEqual(self.screen.state["view"], "Lock")
        with mock.patch.dict(tb.CARD_S, {"": 1.5}):
            self.assertEqual(self.run_it("--to", self.out), 1)
        self.assertIn("waiting: the T-Deck is locked\nstopped: the T-Deck is locked", self.said)
        self.assertFalse(self.out.exists())
        self.link.send("@key enter")
        self.wait(lambda: self.screen.state["view"] != "Lock")
        self.assertEqual(self.backup(), 0, self.said)

    def test_released(self):
        """Somebody borrows the port in the middle: the answer comes to its end first."""
        self.start()
        got = []
        t = threading.Thread(target=lambda: got.extend(self.link.card("get 0 60 " + BIG)))
        t.start()
        self.wait(lambda: self.link.card_to)
        self.assertTrue(self.link.hold(8))
        t.join(1)
        self.assertEqual((len(got), got[-1][:1]), (62, b"z"))
        self.assertEqual(self.ask("ls ")[0], 409)

    def test_compare(self):
        self.start()
        self.assertEqual(self.backup(), 0, self.said)
        sent = bytearray(CARD[LOG])
        at = len(CARD[LOG]) - len(message(1, SECRET, SENDING, 1)) + 7
        sent[at:at + 7] = struct.pack("<BIBB", FAILED, 78, 3, 2)
        self.put(LOG, bytes(sent) + message(0, SECRET))
        self.put("limitlezz/threads.idx", CARD["limitlezz/threads.idx"] + b"x|1|0|1|0|1|m_x.log|X|y\n")
        self.put("limitlezz/.probe", b"zz")
        self.put("limitlezz/m_new.log", message(0, SECRET))
        self.assertEqual(self.run_it("--compare", self.folder), 0, self.said)
        self.assertRegex(self.said, r"longer, the old part is there +\d+ -> \d+ +%s\n" % re.escape(LOG))
        self.assertRegex(self.said, r"changed, all chats are there .*threads.idx\n")
        self.assertRegex(self.said, r"new +- -> \d+ +limitlezz/m_new.log\n")

        self.put("limitlezz/threads.idx", CARD["limitlezz/threads.idx"].splitlines(True)[1])
        self.put("limitlezz/settings.cfg", b"other")
        self.put("limitlezz/nodes.db.tmp", b"half")
        shutil.rmtree(self.card / "limitlezz" / "apps")
        self.put("limitlezz/apps/.previous-demo/manifest.json", b"{}")
        self.assertEqual(self.run_it("--compare", self.folder), 1)
        for line in (r"1 CHATS MISSING .*threads.idx", r"DIFFERENT .*settings.cfg", r"MISSING .*Maß \(1\).txt",
                     r"left over from an interrupted save: new .*nodes.db.tmp",
                     r"left over from an interrupted save: new .*/.previous-demo/manifest.json",
                     r"LOOK AT the 3 lines"):
            self.assertRegex(self.said, line)
        (self.folder / "sd" / "all bytes").write_bytes(b"?")
        self.run_it("--compare", self.folder)
        self.assertRegex(self.said, r"DAMAGED IN THE BACKUP .*all bytes")

    def test_compare_without(self):
        self.put("maps/5/1/2.bin", b"tile")
        self.put("mapsheet/1.txt", b"another folder")
        self.start()
        self.assertEqual(self.backup(), 0, self.said)
        shutil.rmtree(self.card / "maps")
        self.assertEqual(self.run_it("--compare", self.folder), 1)
        self.assertEqual(self.run_it("--compare", self.folder, "--without", "maps/"), 0, self.said)
        self.assertRegex(self.said, r"not looked at: maps\n")
        self.put("maps/6/1/2.bin", b"new")
        self.assertEqual(self.run_it("--compare", self.folder, "--without", "maps"), 0, self.said)
        self.assertNotIn("maps/", self.said)
        (self.card / "mapsheet" / "1.txt").unlink()
        self.assertEqual(self.run_it("--compare", self.folder, "--without", "maps"), 1)
        self.assertRegex(self.said, r"MISSING .*mapsheet/1.txt")

    def test_place(self):
        self.start()
        for to in (tm.ROOT, tm.ROOT / "logs" / "x"):
            self.assertEqual(self.run_it("--to", to), 1)
            self.assertIn("inside a repository", self.said)
        self.assertFalse((tm.ROOT / "logs" / "x").exists())
        with mock.patch.object(tb, "datetime") as clock:     # two in the same second
            clock.now().strftime.return_value, clock.fromtimestamp().isoformat.return_value = "now", "then"
            self.assertEqual(self.backup(), 0)
            self.assertEqual(self.backup(), 1)
        self.assertEqual({d.name for d in self.out.iterdir()}, {"now", "now-INCOMPLETE"})


class TestRules(unittest.TestCase):
    def test_log(self):
        old = CARD[LOG]
        starts = [0, len(message(0, SECRET)), len(message(0, SECRET) + message(1, SECRET * 3, SENT))]
        self.assertIsNone(tb.log_change(old, old + b"more"))
        self.assertIsNone(tb.log_change(old[:-3], old))                         # the power was cut in a message
        self.assertIsNone(tb.log_change(b"", old))
        for at in range(len(old)):
            new = bytearray(old)
            new[at] ^= 1
            free = starts[2] + 7 <= at < starts[2] + 14                         # the result of the one being sent
            self.assertEqual(tb.log_change(old, bytes(new)), None if free else max(s for s in starts if s <= at), at)
        for n in range(len(old)):
            self.assertIsNotNone(tb.log_change(old, old[:n]), n)                # shorter
        other = message(0, SECRET, SENDING, 1)                                  # not our own message
        self.assertEqual(tb.log_change(other, other.replace(struct.pack("<BI", 1, 77), struct.pack("<BI", 2, 77))), 0)

    def test_names(self):
        self.assertEqual(len(tb.contacts(CARD["limitlezz/nodes.db"])), 2)
        self.assertEqual(len(tb.chats(CARD["limitlezz/threads.idx"])), 2)
        nodes = CARD["limitlezz/nodes.db"]
        self.assertEqual(tb.verdict("limitlezz/nodes.db", nodes, nodes.split(b"\n", 1)[1]), "1 CONTACTS MISSING")
        for path in ("x.tmp", "limitlezz/home.cfg.bad", "limitlezz/home.cfg.bad3", "limitlezz/apps/.install-a/b/c",
                     "limitlezz/apps/.previous-a/x"):
            self.assertTrue(tb.LEFT_OVER.fullmatch(path), path)
        for path in ("limitlezz/apps/tmp/x", "x.bad.txt", "limitlezz/m_x.log", "a.previous-b/c"):
            self.assertFalse(tb.LEFT_OVER.fullmatch(path), path)

    def test_no_way_out(self):
        for path in ("../x", "a/../../x", "/x", "a//b", "a/", "", "."):
            with self.assertRaises(tb.Unreadable):
                tb.local(Path("b"), path)
        self.assertEqual(tb.local(Path("b"), "a b/ü"), Path("b/sd/a b/ü"))


class TestTorn(base.Case):
    """What is left of a line after the port was closed, or the T-Deck's buffer was full."""

    def test_not_recorded(self):
        data, bits = SECRET.encode() * 3, "".join("{:08b}".format(b) for b in SECRET.encode() * 3)
        packed = bytes(0x80 | int(bits[i:i + 7].ljust(7, "0"), 2) for i in range(0, len(bits), 7))
        self.assertEqual(tb.unpack(packed, len(data)), data)
        line = b"\x1eB 5 b 0 %d 12345678 " % len(data) + packed
        record = tm.Record(self.dir / "x.log")
        self.addCleanup(record.f.close)
        link = base.FakeLink(tm.Screen("sim"), record)
        for at in range(len(line)):
            link._take(line[at:])                            # its start is missing
            link._take(line[:at] + b"123 UI   tap")          # its end is missing
            link._take(b"lz> " + line[at:] + line)
        names = ["123 UI   Jörg \U0001F469\u200D\U0001F680\U0001F469\u200D\U0001F680 Привет".encode(),
                 "123 UI   \U0001F680\U0001F680\U0001F680".encode()[:-1]]
        for name in names:
            link._take(name)
        with open(self.dir / "x.log", "rb") as f:
            lines = [ln.rstrip(b"\n").split(b" ", 2)[2] for ln in f]
        self.assertEqual(lines[-2:], names)
        for got in lines[:-2]:
            self.assertLess(sum(b > 0x7F for b in got), 8, got)
        self.assertIn(b"123 UI   tap", lines)


if __name__ == "__main__":
    unittest.main()
