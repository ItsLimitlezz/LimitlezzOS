#!/usr/bin/env python3
"""Tests for the web server of scripts/tdeck_mirror.py (stdlib unittest only, no hardware)."""
import contextlib
import http.client
import io
import os
import stat
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "scripts"))
import tdeck_mirror as tm  # noqa: E402

TYPED = {"Sec-Fetch-Site": "none", "Sec-Fetch-Mode": "navigate", "Sec-Fetch-Dest": "document"}


class FakeLink(tm.SimLink):
    """A device that is always there and says nothing."""

    def __init__(self, screen, record=None):
        super().__init__(screen, "", record)
        self.is_open, self.wrote = False, []

    def open(self):
        self.is_open = True

    def read(self):
        time.sleep(0.005)
        return b""

    def write(self, data):
        self.wrote.append(data)

    def close(self):
        time.sleep(0.1)
        self.is_open = False


class Case(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name)
        old = os.environ.get("LIMITLEZZ_CONFIG_DIR")
        os.environ["LIMITLEZZ_CONFIG_DIR"] = str(self.dir / "conf")
        self.addCleanup(lambda: os.environ.pop("LIMITLEZZ_CONFIG_DIR") if old is None
                        else os.environ.update(LIMITLEZZ_CONFIG_DIR=old))


class TestKey(Case):
    def test_permanent_and_private(self):
        key = tm.load_key()
        path = self.dir / "conf" / "mirror-key"
        self.assertEqual(tm.load_key(), key)
        self.assertGreaterEqual(len(key), 32)
        self.assertEqual(os.listdir(path.parent), ["mirror-key"])
        if os.name != "nt":
            self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o600)
            path.chmod(0o644)
            self.assertEqual(tm.load_key(), key)
            self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o600)

    def test_damaged(self):
        tm.load_key()
        (self.dir / "conf" / "mirror-key").write_text("")
        self.assertGreaterEqual(len(tm.load_key()), 32)

    def test_no_server(self):
        self.assertIsNone(tm.ask("/status", 1))


class TestServer(Case):
    def setUp(self):
        super().setUp()
        self.hub = tm.Hub()
        self.screen = self.hub.screens["sim"] = tm.Screen("sim", self.hub.notify)
        self.log = self.dir / "x.log"
        rec = tm.Record(self.log)
        self.addCleanup(rec.f.close)
        self.link = self.hub.links["sim"] = FakeLink(self.screen, rec)
        self.releases = tm.Releases(self.hub, self.dir / "released")
        self.key = tm.load_key()
        self.srv = tm.Server(("127.0.0.1", 0), tm.make_handler(self.hub, self.key, self.releases, b"PAGE",
                                                               {"pid": 1, "url": "u", "code": "c"}))
        self.port = self.srv.server_address[1]
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()
        self.link.start()
        self.addCleanup(self.srv.server_close)
        self.addCleanup(self.srv.shutdown)
        self.addCleanup(self.link.join, 2)
        self.addCleanup(setattr, self.link, "stopping", True)
        self.wait(lambda: self.link.is_open)

    def wait(self, cond):
        end = time.monotonic() + 5
        while not cond():
            self.assertLess(time.monotonic(), end)
            time.sleep(0.01)

    def get(self, path, method="GET", **headers):
        con = http.client.HTTPConnection("127.0.0.1", self.port, timeout=5)
        con.request(method, path, headers={k.replace("_", "-"): v for k, v in headers.items()})
        res = con.getresponse()
        body = res.read()
        con.close()
        return res, body

    def test_key_needed(self):
        for path in ("/status", "/events", "/shot.png?src=sim", "/?key=wrong", "/status?key="):
            res, body = self.get(path, **TYPED)
            self.assertEqual(res.status, 403, path)
            self.assertNotIn(self.key.encode(), body)
        for path in ("/input", "/release", "/resume", "/"):
            self.assertEqual(self.get(path, "POST", **TYPED)[0].status, 403)
        self.assertEqual(self.get("/?key=" + self.key)[1], b"PAGE")

    def test_favicon(self):
        res, body = self.get("/favicon.ico")
        self.assertEqual((res.status, res.getheader("Content-Type")), (200, "image/x-icon"))
        self.assertEqual(body[:6], b"\0\0\1\0\3\0")       # an icon file with three sizes
        self.assertNotIn(self.key.encode(), body)

    def test_plain_address(self):
        res, _ = self.get("/", **TYPED)
        self.assertEqual((res.status, res.getheader("Location")), (302, "/?key=" + self.key))
        self.assertEqual(self.get("/", Host="localhost:%d" % self.port, **TYPED)[0].status, 302)
        self.assertEqual(self.get("/", **dict(TYPED, **{"Sec-Fetch-Site": "same-origin"}))[0].status, 302)
        for bad in ({}, dict(TYPED, Host="evil.example:%d" % self.port), dict(TYPED, Host="127.0.0.1"),
                    dict(TYPED, **{"Sec-Fetch-Site": "cross-site"}), dict(TYPED, **{"Sec-Fetch-Site": "same-site"}),
                    dict(TYPED, **{"Sec-Fetch-Mode": "cors"}), dict(TYPED, **{"Sec-Fetch-Dest": "iframe"})):
            res, body = self.get("/", **bad)
            self.assertEqual(res.status, 403, bad)
            self.assertIsNone(res.getheader("Location"))
            self.assertNotIn(self.key.encode(), body)

    def test_release_and_resume(self):
        st = tm.ask_release(tm.MANUAL, "Testing", 60, self.port)
        self.assertFalse(self.link.is_open)            # free as soon as the call returns
        self.assertEqual(self.link.wrote[-1], b"@off\n")
        self.assertEqual(st["released"][0]["reason"], "Testing")
        self.assertEqual(self.hub.server["released"], "Testing")
        time.sleep(0.7)
        self.assertFalse(self.link.is_open)
        tm.ask("/resume", self.port, {"who": tm.MANUAL})
        self.wait(lambda: self.link.is_open)
        self.assertIsNone(self.hub.server["released"])
        notes = [line for _n, _t, line in tm.read_record(self.log) if line.startswith(tm.NOTE)]
        self.assertEqual(notes, [b"--- port released, nothing is recorded: Testing ---", b"--- port taken back ---"])

    def test_time_is_up(self):
        tm.ask_release(tm.MANUAL, "Testing", 1, self.port)
        tm.ask_release(tm.MANUAL, "Testing", 60, self.port)          # renewed
        time.sleep(1.1)
        self.releases.expire()
        self.assertTrue(self.link.held)
        tm.ask_release(tm.MANUAL, "Testing", 1, self.port)
        time.sleep(1.1)
        self.releases.expire()
        self.wait(lambda: self.link.is_open)

    def test_restart_during_release(self):
        tm.ask_release("flash-1", "Updating", 60, self.port)
        hub = tm.Hub()
        hub.links["sim"] = link = FakeLink(tm.Screen("sim"))
        again = tm.Releases(hub, self.dir / "released")
        again.restore()
        self.assertTrue(link.held)
        self.assertEqual(hub.server["released"], "Updating")
        again.give("flash-1")
        self.assertFalse(link.held)
        third = tm.Releases(hub, self.dir / "released")
        third.restore()
        self.assertFalse(third.holders)

    def test_two_programs(self):
        with tm.Borrow("flash", "Updating", self.port):
            with self.assertRaises(tm.PortTaken):
                tm.ask_release("bench-1", "Measuring", 60, self.port)
            tm.ask_release(tm.MANUAL, "By hand", 60, self.port)
            tm.ask("/resume", self.port, {"who": tm.MANUAL})
            self.assertTrue(self.link.held)            # the flash is not over
            self.assertEqual(self.hub.server["released"], "Updating")
        self.wait(lambda: self.link.is_open)

    def test_bad_release(self):
        for body in ({"who": "x", "reason": "a\nb", "seconds": 5}, {"who": "x", "reason": "a", "seconds": 1e9},
                     {"who": "x", "reason": "a", "seconds": float("nan")}, {"who": "", "reason": "a", "seconds": 5},
                     {"who": "x"}, []):
            self.assertEqual(tm.ask("/release", self.port, body)[0], 400, body)
        self.assertTrue(self.link.is_open)

    def test_page_gets_version_and_release(self):
        snap, events = self.hub.join()
        self.assertEqual(snap[0]["kind"], "server")
        self.releases.take("x", "Testing", 60)
        self.assertIn("Testing", [e["data"].get("released") for e in self.hub.take(events) if e["kind"] == "server"])

    def test_second_start(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(tm.report_running(tm.ask("/status", self.port)[1], {"sim"}), 0)
            self.assertEqual(tm.report_running(tm.ask("/status", self.port)[1], {"tdeck"}), 1)
        self.assertIn("already running", out.getvalue())


class TestReplay(Case):
    def test_gap_is_skipped(self):
        log = self.dir / "gap.log"
        log.write_bytes(b"100.000 sim 1 UI   a\n101.000 sim --- port released ---\n"
                        b"900.000 sim --- port taken back ---\n901.000 sim 2 UI   b\n")
        s = tm.Screen("sim")
        t = time.monotonic()
        tm.ReplayLink(s, log, 20).run()
        self.assertLess(time.monotonic() - t, 2)
        self.assertEqual(len(s.trace), 4)


if __name__ == "__main__":
    unittest.main()
