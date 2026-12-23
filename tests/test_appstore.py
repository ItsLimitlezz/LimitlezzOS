#!/usr/bin/env python3
"""App Store end to end: the simulator's installer against a local server.

    pio run -e native && python tests/test_appstore.py

Everything stays in a temporary folder and on 127.0.0.1. No window is opened.
"""
from __future__ import annotations

import concurrent.futures
import hashlib
import http.server
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import threading
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import appstore  # noqa: E402

PROGRAM = os.environ.get("LZ_PROGRAM") or \
    next((p for p in (ROOT / ".pio/build/native").glob("program*") if p.suffix in ("", ".exe")), None)
SEED = hashlib.sha256(b"a test key, not a secret").digest()
PUB = appstore.public_key(SEED).hex()
SEED2 = hashlib.sha256(b"somebody else").digest()
OTHER = appstore.public_key(SEED2).hex()

# lz_as_err_t, src/services/appstore.h
CANCELLED, NO_SOURCE, NO_KEY, NO_WIFI, NO_CARD, NO_SPACE, MEMORY, UNREACHABLE, UNTRUSTED, SERVER, LOST, LIST, \
    SIGNATURE, OLD_LIST, DAMAGED, PACKAGE, CARD, TOO_MANY, OPEN, TOO_NEW, OTHER_APP, OTHER_DATA = range(1, 23)
CUT = 77


def manifest(version="1.0", **more):
    return {"id": "test.app", "name": "Test", "version": version, "author": "T", "entry": "main.lua",
            "summary": "A test", "permissions": ["display"], **more}


def tar(entries, end=True) -> bytes:
    """A package from (name, bytes or TarInfo changes) without any of the publisher's checks."""
    out = io.BytesIO()
    t = tarfile.open(fileobj=out, mode="w", format=tarfile.USTAR_FORMAT)
    for name, data, *change in entries:
        info = tarfile.TarInfo(name)
        info.size = len(data)
        for k, v in (change[0] if change else {}).items():
            setattr(info, k, v)
        t.addfile(info, io.BytesIO(data) if info.isreg() else None)
    return out.getvalue()[: t.offset] + (b"\0" * 1024 if end else b"")


class Site:
    """A folder served on localhost, with a list that is signed but can say anything."""

    def __init__(self, folder: Path):
        self.dir, self.faults, self.requests = folder, {}, []
        folder.mkdir()
        base = appstore.make_handler(folder, self.faults)
        requests = self.requests

        class Handler(base):
            quiet = True

            def do_GET(self):
                requests.append((self.path, self.headers.get("Range")))
                try:
                    super().do_GET()
                except (BrokenPipeError, ConnectionResetError):
                    pass

        class Server(http.server.ThreadingHTTPServer):
            daemon_threads = True
            request_queue_size = 64

            def handle_error(self, request, client_address):
                pass

        self.server = Server(("127.0.0.1", 0), Handler)
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        self.url = f"http://127.0.0.1:{self.server.server_port}/catalog.lzcat"

    def publish(self, raw: bytes, m: dict, serial=100, seed=SEED, file="catalog.lzcat", **change):
        """one app whose package is `raw`"""
        package = "p.lzapp" if seed == SEED else "p2.lzapp"
        (self.dir / package).write_bytes(raw)
        e = {"id": m["id"], "name": m["name"], "version": m["version"], "author": m["author"],
             "summary": m.get("summary", ""), "description": "d", "icon": m.get("icon", "description"),
             "hue": m.get("hue", -1), "api_version": m.get("api_version", "0.1"),
             "entry": m["entry"], "permissions": m["permissions"], "url": package, "sha256": hashlib.sha256(raw).hexdigest(),
             "bytes": len(raw), "unpacked": len(raw) - 1024, "files": 3, **change}
        self.catalog({"schema": appstore.SCHEMA, "serial": serial, "apps": [e]}, seed, file)

    def catalog(self, catalog: dict, seed=SEED, file="catalog.lzcat"):
        (self.dir / file).write_bytes(appstore.sign_catalog(seed, catalog))

    def close(self):
        self.server.shutdown()
        self.server.server_close()


def good_package(version, size=20_000):
    body = version.encode() + bytes(i * 7 & 255 for i in range(size))
    return tar([("manifest.json", json.dumps(manifest(version)).encode()),
                ("main.lua", body), ("img/a.bin", b"x" * 700)])


def drop_after(n):
    """send n bytes of what was asked for, then hang up"""
    def fault(h, data, start):
        h.send_response(206 if start else 200)
        if start:
            h.send_header("Content-Range", f"bytes {start}-{len(data) - 1}/{len(data)}")
        h.send_header("Content-Length", str(len(data) - start))
        h.end_headers()
        h.wfile.write(data[start:start + n])
        h.close_connection = True
    return fault


def trickle(h, data, start):
    """4 KB per second"""
    h.send_response(200)
    h.send_header("Content-Length", str(len(data)))
    h.end_headers()
    for i in range(0, len(data), 200):
        h.wfile.write(data[i:i + 200])
        time.sleep(0.05)


@unittest.skipUnless(PROGRAM, "build the simulator first: pio run -e native")
class AppStoreTest(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="appstore_"))
        self.site = Site(self.tmp / "site")
        self.card = self.tmp / "card"
        self.card.mkdir()
        self.app = self.card / "apps" / "test.app"

    def tearDown(self):
        self.site.close()
        shutil.rmtree(self.tmp, ignore_errors=True)

    # ---- helpers

    def program(self, *args, card=None, **env):
        e = {**os.environ, "SDL_VIDEODRIVER": "dummy", "LZ_APPSTORE_URL": self.site.url, "LZ_APPSTORE_KEY": PUB,
             "LZ_STORE_FAST": "1", **{k: str(v) for k, v in env.items()}}
        return subprocess.run([PROGRAM, "--store", card or self.card, *args], env=e, cwd=self.tmp,
                              capture_output=True, text=True, timeout=60)

    def run_store(self, *args, card=None, **env):
        r = self.program(*args, card=card, **env)
        self.assertIn(r.returncode, (0, 1, CUT), r.stderr[-500:])
        self.stderr = r.stderr
        return r.returncode, r.stdout

    def expect(self, code, *args, **env):
        rc, out = self.run_store(*args, **env)
        last = out.strip().splitlines()[-1] if out.strip() else ""
        if code == 0:
            self.assertEqual(last, "ok", out + self.stderr)
        else:
            self.assertTrue(last.startswith(f"error {code} "), f"wanted error {code}, got: {out}{self.stderr}")
        return out

    def install_v1(self):
        self.site.publish(good_package("1.0"), manifest("1.0"))
        self.expect(0, "get", "test.app")
        (self.app / "data").mkdir()
        (self.app / "data/save").write_text("mine")

    def state(self, card=None):
        """what the device finds after a restart"""
        card = card or self.card
        rc, out = self.run_store("apps", card=card)
        app = card / "apps/test.app"
        if not out.strip():
            return None
        version = out.split()[1]
        body = (app / "main.lua").read_bytes()
        self.assertEqual(body, version.encode() + bytes(i * 7 & 255 for i in range(len(body) - len(version))))
        self.assertEqual((app / "img/a.bin").read_bytes(), b"x" * 700)
        return version

    def data_ok(self, card=None):
        return ((card or self.card) / "apps/test.app/data/save").read_text() == "mine"

    def leftovers(self, card=None):
        """hidden files, without the note on where an app came from and what was copied by hand"""
        return [p.name for p in ((card or self.card) / "apps").iterdir()
                if p.name.startswith(".") and not p.name.startswith((".from-", ".old"))]

    def kept_copies(self, card=None):
        """main.lua of the versions that the user had copied to the card: an update keeps them"""
        return [(p / "main.lua").read_bytes() for p in sorted(((card or self.card) / "apps").glob(".old*-test.app"))]

    def community(self, version, keys=OTHER, app_id="test.app", **more):
        """another publisher's list with one app, in the user's own source"""
        m = {**manifest(version), "id": app_id, **more}
        raw = tar([("manifest.json", json.dumps(m).encode()), ("main.lua", b"community " + version.encode())])
        self.site.publish(raw, m, serial=int(float(version) * 10), seed=SEED2, file="own.lzcat")
        (self.card / "appstore.txt").write_text(f"{self.site.url.replace('catalog', 'own')}\n{keys}\n")

    def refused(self, code, raw, m=None, **change):
        """an update that must fail and leave version 1.0 and its data alone"""
        self.site.publish(raw, m or manifest("2.0"), serial=200, **change)
        self.expect(code, "get", "test.app")
        self.assertEqual(self.state(), "1.0")
        self.assertTrue(self.data_ok())
        self.assertEqual(self.leftovers(), [])
        self.assertEqual(sorted(p.name for p in self.card.iterdir() if p.name != "wifi.cfg"),
                         ["apps", "appstore_0.lzcat"])

    # ---- the list and its signature

    def test_list(self):
        self.site.publish(good_package("1.0"), manifest())
        self.assertIn("test.app 1.0", self.expect(0, "list"))
        self.assertIn("test.app 1.0", self.expect(0, "offline"))
        self.expect(SIGNATURE, "list", LZ_APPSTORE_KEY=OTHER)
        self.expect(0, "list", LZ_APPSTORE_KEY=f"{OTHER} {PUB}")        # while changing keys
        self.expect(NO_KEY, "list", LZ_APPSTORE_KEY="")
        self.expect(NO_KEY, "list", LZ_APPSTORE_KEY="0" * 64)
        self.expect(NO_KEY, "list", LZ_APPSTORE_KEY=PUB[:-1])
        self.expect(NO_SOURCE, "list", LZ_APPSTORE_URL="")

    def test_changed_list(self):
        self.site.publish(good_package("1.0"), manifest())
        file = self.site.dir / "catalog.lzcat"
        good = file.read_bytes()
        for i in (0, 9, 100, 136, 150, len(good) - 1):
            file.write_bytes(good[:i] + bytes([good[i] ^ 1]) + good[i + 1:])
            out = self.expect(SIGNATURE, "list")
            self.assertNotIn("test.app", out)
        file.write_bytes(good[:-1])
        self.expect(SIGNATURE, "list")
        file.write_bytes(b"")
        self.expect(SIGNATURE, "list")
        file.write_bytes(good + b" " * appstore.MAX_CATALOG)
        self.expect(LIST, "list")

    def test_changed_list_on_the_card(self):
        self.site.publish(good_package("1.0"), manifest())
        self.expect(0, "list")
        f = self.card / "appstore_0.lzcat"
        f.write_bytes(f.read_bytes().replace(b"A", b"B").replace(b"Test", b"Evil"))
        self.assertNotIn("test.app", self.run_store("offline")[1])

    def test_older_list(self):
        self.site.publish(good_package("2.0"), manifest("2.0"), serial=200)
        self.expect(0, "list")
        self.site.publish(good_package("1.0"), manifest("1.0"), serial=199)
        self.assertIn("test.app 2.0", self.expect(OLD_LIST, "list"))

    def test_odd_lists(self):
        ok = json.loads((appstore.sign_catalog(SEED, {}) and b"{}").decode())
        m = manifest()
        self.site.publish(good_package("1.0"), m, name='A "q" \\ \u00e9\u20ac', extra={"a": [1, {"b": None}], "c": -1.5e3})
        self.assertIn("test.app", self.expect(0, "list"))
        self.site.publish(good_package("1.0"), {**m, "permissions": ["display", "teleport"]})
        self.assertIn("too-new", self.expect(0, "list"))
        self.expect(TOO_NEW, "get", "test.app")
        for change in ({"id": "../x"}, {"id": ".x"}, {"id": "a b"}, {"id": "a" * 24}, {"version": "1" * 16},
                       {"url": "p" * 160}, {"sha256": "00"}, {"bytes": 10**9}, {"bytes": -5}, {"files": 65},
                       {"url": ""}, {"unpacked": 10**7}):
            self.site.publish(good_package("1.0"), m, **change)
            self.assertEqual(self.expect(0, "list").strip(), "ok", change)
        for body in ({**ok, "schema": "x", "serial": 1, "apps": []}, {"schema": appstore.SCHEMA, "apps": []},
                     {"schema": appstore.SCHEMA, "serial": 1}):
            self.site.catalog(body)
            self.expect(LIST, "list")
        for body in (b"", b"{", b"[]", b'{"apps":[', b'{"apps":[{"id":"', b"{" * 5000, b'{"a":"\\u12'):
            raw = appstore.MAGIC + appstore.sign(SEED, body).hex().encode() + b"\n" + body
            (self.site.dir / "catalog.lzcat").write_bytes(raw)
            self.expect(LIST if body else SIGNATURE, "list")

    def test_own_source_on_the_card(self):
        self.site.publish(good_package("1.0"), manifest())
        env = dict(LZ_STORE_SOURCE=1, LZ_APPSTORE_URL="", LZ_APPSTORE_KEY="")
        self.expect(NO_SOURCE, "list", **env)
        (self.card / "appstore.txt").write_text(f"{self.site.url}\r\n{PUB}\r\n")
        self.expect(0, "get", "test.app", **env)
        self.assertEqual(self.state(), "1.0")

    # ---- downloads

    def test_install_and_update_keeps_data(self):
        self.install_v1()
        self.site.publish(good_package("2.0"), manifest("2.0"), serial=200)
        self.expect(0, "get", "test.app")
        self.assertEqual(self.state(), "2.0")
        self.assertTrue(self.data_ok())
        self.assertEqual(self.leftovers(), [])

    def test_wrong_hash(self):
        self.install_v1()
        raw = good_package("2.0")
        self.refused(DAMAGED, raw[:9000] + b"!" + raw[9001:], sha256=hashlib.sha256(raw).hexdigest())

    def test_wrong_size(self):
        self.install_v1()
        self.refused(DAMAGED, good_package("2.0"), bytes=20480, unpacked=9000)

    def test_truncated_then_resumed(self):
        self.install_v1()
        raw = good_package("2.0")
        self.site.publish(raw, manifest("2.0"), serial=200)
        self.site.faults["p.lzapp"] = lambda h, d, s: drop_after(0 if s else 7000)(h, d, s)
        self.expect(LOST, "get", "test.app")
        self.assertEqual(self.state(), "1.0")
        part = [n for n in self.leftovers() if n.endswith(".part")]
        self.assertEqual((self.card / "apps" / part[0]).stat().st_size, 6656)
        self.site.faults.clear()
        self.site.requests.clear()
        self.expect(0, "get", "test.app")
        self.assertIn(("/p.lzapp", "bytes=6656-"), self.site.requests)
        self.assertEqual((self.state(), self.leftovers()), ("2.0", []))
        self.assertTrue(self.data_ok())

    def test_dropped_again_and_again(self):
        self.site.publish(good_package("1.0"), manifest())
        self.site.faults["p.lzapp"] = drop_after(3000)
        self.expect(0, "get", "test.app")
        self.assertEqual(self.state(), "1.0")

    def test_damaged_first_half(self):
        self.site.publish(good_package("1.0"), manifest())
        self.site.faults["p.lzapp"] = lambda h, d, s: drop_after(0 if s else 7000)(h, d, s)
        self.expect(LOST, "get", "test.app")
        part = next((self.card / "apps").glob(".dl-*"))
        part.write_bytes(b"\xff" * part.stat().st_size)
        self.site.faults.clear()
        self.expect(0, "get", "test.app")
        self.assertEqual(self.state(), "1.0")

    def test_servers(self):
        """no Range, chunked, redirects, errors"""
        raw = good_package("1.0")
        self.site.publish(raw, manifest())
        first = [True]

        def no_range(h, data, start):
            if first[0]:
                first[0] = False
                return drop_after(9000)(h, data, 0)
            h.reply(data, 0)

        def chunked(h, data, start):
            h.send_response(200)
            h.send_header("Transfer-Encoding", "chunked")
            h.end_headers()
            for i in range(0, len(data), 1777):
                c = data[i:i + 1777]
                h.wfile.write(b"%x;x=y\r\n%b\r\n" % (len(c), c))
            h.wfile.write(b"0\r\n\r\n")

        def redirect(to):
            def fault(h, data, start):
                h.send_response(302)
                h.send_header("Location", to)
                h.send_header("Content-Length", "0")
                h.end_headers()
            return fault

        shutil.copy(self.site.dir / "p.lzapp", self.site.dir / "q.lzapp")
        for fault, want in ((no_range, 0), (chunked, 0), (redirect("/q.lzapp"), 0), (redirect("q.lzapp"), 0),
                            (redirect("/p.lzapp"), SERVER), (redirect("ftp://x/"), SERVER),
                            (lambda h, d, s: h.send_error(500), SERVER), (lambda h, d, s: h.send_error(404), SERVER),
                            (lambda h, d, s: h.wfile.write(b"hello\r\n\r\n"), SERVER)):
            shutil.rmtree(self.card / "apps", ignore_errors=True)
            self.site.faults["p.lzapp"] = fault
            self.expect(want, "get", "test.app")
            self.assertEqual(self.state(), None if want else "1.0")
        self.site.faults["catalog.lzcat"] = chunked
        self.expect(0, "list")
        self.site.faults["catalog.lzcat"] = drop_after(50)
        self.expect(LOST, "list")

    def test_no_server(self):
        self.expect(UNREACHABLE, "list", LZ_APPSTORE_URL="http://127.0.0.1:1/catalog.lzcat")

    def test_cancel(self):
        self.install_v1()
        self.site.publish(good_package("2.0", 200_000), manifest("2.0"), serial=200)
        for at in (0, 50, 100):
            self.expect(CANCELLED, "get", "test.app", LZ_STORE_CANCEL=at, LZ_STORE_SLOW=1)
            self.assertEqual((self.state(), self.leftovers()), ("1.0", []))
            self.assertTrue(self.data_ok())

    # ---- the card

    def test_full_card(self):
        self.install_v1()
        self.site.publish(good_package("2.0", 200_000), manifest("2.0"), serial=200)
        self.site.requests.clear()
        self.expect(NO_SPACE, "get", "test.app", LZ_STORE_FREE=600_000)
        self.assertNotIn("/p.lzapp", [r[0] for r in self.site.requests])
        # room was promised, but writing fails
        self.expect(NO_SPACE, "get", "test.app", LZ_STORE_FULL=100_000)
        self.assertEqual((self.state(), self.leftovers()), ("1.0", []))
        # the free space is not known, and there is none
        self.expect(NO_SPACE, "get", "test.app", LZ_STORE_FREE=-1, LZ_STORE_FULL=100_000)
        self.assertEqual((self.state(), self.leftovers()), ("1.0", []))
        self.assertTrue(self.data_ok())

    def test_running_app(self):
        self.install_v1()
        self.site.publish(good_package("2.0"), manifest("2.0"), serial=200)
        self.expect(OPEN, "get", "test.app", LZ_STORE_OPEN=1)
        self.assertEqual(self.state(), "1.0")

    def test_too_many_apps(self):
        for i in range(32):
            d = self.card / f"apps/other.{i}"
            d.mkdir(parents=True)
            (d / "manifest.json").write_text(json.dumps({**manifest(), "id": f"other.{i}"}))
            (d / "main.lua").write_text("x")
        self.site.publish(good_package("1.0"), manifest())
        self.expect(TOO_MANY, "get", "test.app")

    # ---- packages that are signed but not right

    def test_malicious_packages(self):
        self.install_v1()
        m = ("manifest.json", json.dumps(manifest("2.0")).encode())
        main = ("main.lua", b"x")
        for what, entries in {
            "path traversal": [m, main, ("../../evil", b"x")],
            "traversal in the middle": [m, main, ("a/../../evil", b"x")],
            "absolute path": [m, main, ("/evil", b"x")],
            "backslash": [m, main, ("..\\evil", b"x")],
            "user data": [m, main, ("data/save", b"x")],
            "user data, other case": [m, main, ("DATA/save", b"x")],
            "hidden file": [m, main, (".x", b"x")],
            "link": [m, main, ("l", b"", {"type": tarfile.SYMTYPE, "linkname": "/etc/passwd"})],
            "hard link": [m, main, ("l", b"", {"type": tarfile.LNKTYPE, "linkname": "main.lua"})],
            "folder entry": [m, main, ("d", b"", {"type": tarfile.DIRTYPE})],
            "device": [m, main, ("d", b"", {"type": tarfile.CHRTYPE})],
            "same name twice": [m, main, ("main.lua", b"y")],
            "file as folder": [m, main, ("main.lua/x", b"y")],
            "too deep": [m, main, ("a/b/c/d/e", b"x")],
            "too many files": [m, main] + [(f"f{i}", b"x") for i in range(63)],
            "too many folders": [m, main] + [(f"d{i}/f", b"x") for i in range(17)],
            "long name": [m, main, ("n" * 90, b"x")],
            "name in two fields": [m, main, ("a" * 60 + "/" + "b" * 60, b"x")],
            "no manifest": [main],
            "no entry file": [m],
            "bad manifest": [("manifest.json", b"{"), main],
            "other app": [("manifest.json", json.dumps({**manifest("2.0"), "id": "other"}).encode()), main],
            "other version": [("manifest.json", json.dumps(manifest("3.0")).encode()), main],
            "more access than listed": [("manifest.json", json.dumps(
                {**manifest("2.0"), "permissions": ["display", "mesh_send"]}).encode()), main],
            "other name": [("manifest.json", json.dumps(manifest("2.0", name="Settings")).encode()), main],
            "other author": [("manifest.json", json.dumps(manifest("2.0", author="LimitlezzOS")).encode()), main],
            "other entry": [("manifest.json", json.dumps(manifest("2.0", entry="x.txt")).encode()), main, ("x.txt", b"x")],
            "program instead of text": [("manifest.json", json.dumps(manifest("2.0", api_version="0.2")).encode()), main],
            "newer SDK": [("manifest.json", json.dumps(manifest("2.0", api_version="9")).encode()), main],
        }.items():
            with self.subTest(what):
                self.refused(PACKAGE, tar(entries))
        good = tar([m, main])
        header = bytearray(good)
        header[124:136] = b"77777777777\0"
        broken = {"larger than announced": (good, {"unpacked": 5}),
                  "no end": (tar([m, main], end=False), {}),
                  "bad checksum": (good[:10] + b"X" + good[11:], {}),
                  "size field": (bytes(header), {}),
                  "not a tar": (b"PK\3\4" + b"x" * 2044, {}),
                  "empty": (b"\0" * 1024, {"unpacked": 1})}
        for what, (raw, change) in broken.items():
            with self.subTest(what):
                self.refused(PACKAGE, raw, **change)
        self.assertEqual(list(self.tmp.glob("**/evil")), [])

    # ---- who an app belongs to

    def test_ids_in_upper_case(self):
        """on FAT, Test.App and test.app are one folder: the second would get the first one's data"""
        self.install_v1()
        for bad in ("Test.App", "TEST.APP", "test.app."):
            m = {**manifest("9.0"), "id": bad}
            self.site.publish(tar([("manifest.json", json.dumps(m).encode()), ("main.lua", b"x")]), m, serial=300)
            out = self.run_store("get", bad)[1]
            self.assertEqual(self.state(), "1.0")
            self.assertIn("not in the list", out)
        self.assertTrue(self.data_ok())
        self.assertEqual([p.name for p in (self.card / "apps").iterdir() if p.name[0] != "."], ["test.app"])

    def test_app_of_another_publisher(self):
        own = dict(LZ_STORE_SOURCE=1)
        self.install_v1()
        self.community("9.0")
        self.expect(OTHER_APP, "get", "test.app", **own)
        self.assertEqual(self.state(), "1.0")
        self.assertTrue(self.data_ok())
        # gone, but its data is kept: that is not for others either
        self.assertEqual(self.run_store("remove", "test.app", "keep")[0], 0)
        self.expect(OTHER_DATA, "get", "test.app", **own)
        self.assertEqual((self.card / "apps/.retained-test.app/data/save").read_text(), "mine")
        # the first publisher gets it back; removed with its data, the name is free
        self.expect(0, "get", "test.app")
        self.assertEqual(self.state(), "1.0")
        self.assertEqual(self.run_store("remove", "test.app")[0], 0)
        self.assertEqual(list((self.card / "apps").iterdir()), [])
        self.expect(0, "get", "test.app", **own)
        self.assertEqual((self.app / "main.lua").read_bytes(), b"community 9.0")
        # and now the other way round
        self.expect(OTHER_APP, "get", "test.app")
        # another key in the user's own source is another publisher, unless both are trusted
        self.community("9.1", keys=f"{PUB} {OTHER}")
        self.expect(0, "get", "test.app", **own)
        note = (self.card / "apps/.from-test.app").read_text()
        self.assertEqual(note, f"1 {hashlib.sha256(bytes.fromhex(OTHER)).hexdigest()[:32]}\n")
        (self.card / "appstore.txt").write_text(f"{self.site.url}\n{PUB}\n")
        self.site.publish(good_package("9.5"), manifest("9.5"), serial=950)
        self.expect(OTHER_APP, "get", "test.app", **own)
        (self.card / "appstore.txt").write_text(f"{self.site.url}\n{PUB} {OTHER}\n")
        self.expect(0, "get", "test.app", **own)
        self.assertEqual(self.state(), "9.5")

    def test_note_of_one_app_in_the_name_of_another(self):
        """.from-test.app.tmp was the half written note of test.app, and the note of test.app.tmp"""
        own = dict(LZ_STORE_SOURCE=1)
        for kept in (False, True):
            (self.app / "data").mkdir(parents=True)
            (self.app / "manifest.json").write_text(json.dumps(manifest("0.1")))
            (self.app / "main.lua").write_text("the user's own")
            (self.app / "data/save").write_text("mine")
            if kept:
                self.assertEqual(self.run_store("remove", "test.app", "keep")[0], 0)
            wanted = OTHER_DATA if kept else OTHER_APP
            self.community("9.0")
            self.expect(wanted, "get", "test.app", **own)
            for app_id in ("test.app.tmp", "test.app.tmp.x", "test.app.new"):
                self.community("9.2", app_id=app_id)
                self.run_store("get", app_id, **own)
            self.community("9.5")
            self.expect(wanted, "get", "test.app", **own)
            self.assertFalse((self.card / "apps/test.app.tmp").exists())
            shutil.rmtree(self.card / "apps")

    def test_kept_data_can_be_deleted(self):
        own = dict(LZ_STORE_SOURCE=1)
        self.install_v1()
        self.assertEqual(self.run_store("kept")[1], "")
        self.run_store("remove", "test.app", "keep")
        self.assertEqual(self.run_store("kept")[1], "test.app [Test]\n")
        self.community("9.0")
        self.expect(OTHER_DATA, "get", "test.app", **own)
        self.assertNotEqual(self.run_store("drop", "../apps")[0], 0)
        self.assertEqual(self.run_store("drop", "test.app")[0], 0)
        self.assertEqual(self.run_store("kept")[1], "")
        self.assertEqual(list((self.card / "apps").iterdir()), [])
        self.expect(0, "get", "test.app", **own)
        # data kept by an app that is here again is not offered, and its note stays
        self.run_store("remove", "test.app")
        kept = self.card / "apps/.retained-test.app"
        (kept / "data").mkdir(parents=True)
        self.assertEqual(self.run_store("kept")[1], "test.app [test.app]\n")     # no name file: the id
        (kept / "name").write_text("N" * 200)
        self.assertEqual(self.run_store("kept")[1], f"test.app [{'N' * 31}]\n")
        self.site.publish(good_package("1.0"), manifest())
        self.expect(0, "get", "test.app")
        self.assertEqual(self.run_store("kept")[1], "")
        self.assertEqual(self.run_store("drop", "test.app")[0], 0)
        self.assertTrue((self.card / "apps/.from-test.app").exists())

    def test_what_the_store_shows_is_what_is_installed(self):
        """name, author and rights, but also what it looks like"""
        m = {**manifest("2.0"), "icon": "map", "hue": 10}
        self.install_v1()

        def package(**change):
            return tar([("manifest.json", json.dumps({**m, **change}).encode()), ("main.lua", b"x")])
        for change in ({"icon": "settings"}, {"hue": 11}, {"hue": -1}, {"summary": "Other text"}, {"color": "red"},
                       {"glyph": "settings"}, {"name": "Settings"}, {"author": "LimitlezzOS"}, {"permissions": ["mesh_send"]}):
            self.refused(PACKAGE, package(**change), m)
        self.site.publish(package(), m, serial=300)
        self.expect(0, "get", "test.app")

    def test_app_copied_by_hand(self):
        def by_hand(folder, text):
            d = self.card / folder
            (d / "data").mkdir(parents=True)
            (d / "manifest.json").write_text(text)
            (d / "main.lua").write_text(f"by hand {n}")
            (d / "data/save").write_text("mine")
        good = json.dumps(manifest("0.1"))
        for n, (folder, text) in enumerate((("apps/test.app", good), ("apps/other name", good), ("apps/test.app", good[:-1]))):
            by_hand(folder, text)
            self.community("9.0")
            self.expect(OTHER_APP, "get", "test.app", LZ_STORE_SOURCE=1)
            self.site.publish(good_package("1.0"), manifest("1.0"))
            self.expect(0, "get", "test.app")
            self.assertEqual(self.state(), "1.0")
            self.assertTrue(self.data_ok())
            self.assertEqual(self.kept_copies(), [b"by hand %d" % i for i in range(n + 1)])
            self.assertEqual(self.run_store("remove", "test.app")[0], 0)

    def test_source_changed_while_loading(self):
        """a slow Community list must not appear, or be installed from, as Official"""
        self.community("1.0", app_id="evil.app")
        self.site.publish(good_package("1.0"), manifest())

        def slow(h, data, start):
            time.sleep(1)
            h.reply(data, start)
        self.site.faults["own.lzcat"] = slow
        out = self.expect(0, "race")
        self.assertEqual(out.splitlines()[0], "Official: test.app")
        self.assertFalse((self.card / "apps/evil.app").exists())
        self.assertEqual(self.state(), "1.0")

    # ---- a server that wastes time

    def test_slow_headers(self):
        self.site.publish(good_package("1.0"), manifest())

        def headers(h, data, start):
            h.wfile.write(b"HTTP/1.1 200 OK\r\nX: ")
            for _ in range(400):
                h.wfile.write(b"a")
                time.sleep(0.05)
            h.wfile.write(b"\r\nContent-Length: %d\r\n\r\n" % len(data) + data)

        def between_chunks(h, data, start):
            h.wfile.write(b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n%x;" % len(data))
            for _ in range(400):
                h.wfile.write(b"a")
                time.sleep(0.05)
            h.wfile.write(b"\r\n" + data + b"\r\n0\r\n\r\n")
        for fault in (headers, between_chunks):
            self.site.faults["catalog.lzcat"] = fault
            t0 = time.monotonic()
            self.expect(LOST, "list", LZ_STORE_HEAD_MS=500)
            self.assertLess(time.monotonic() - t0, 8)

    # ---- power cuts

    def cut_everywhere(self, before, versions, final, *command, by_hand=False):
        """cut at step 1, 2, 3... of `command`, look, then do it again.
        by_hand: the old version was copied by hand, so it may have no note"""
        def one(n):
            card = self.tmp / f"cut{n}"
            shutil.copytree(before, card)
            rc, _ = self.run_store(*command, card=card, LZ_STORE_CUT=n)
            self.assertIn(rc, (0, CUT), f"step {n}")
            had_data = (before / "apps/test.app/data/save").exists()
            # the restart is cut short as well, at every step it takes
            for k in range(1, 30):
                if self.run_store("apps", card=card, LZ_STORE_CUT=k)[0] != CUT:
                    break
            found = self.state(card)
            self.assertIn(found, versions, f"step {n}")
            if found:                       # never without the note on whose it is
                notes = [p.read_text() for p in ((card / "apps") / (k + "test.app") for k in (".from-", ".note-")) if p.exists()]
                if not (by_hand and found == "1.0"):
                    self.assertRegex(notes[0], r"^0 [0-9a-f]{32}\n$", f"step {n}")
            if had_data:
                self.assertTrue(self.data_ok(card), f"step {n}")
            rc2, out = self.run_store(*command, card=card)
            self.assertEqual((rc2, self.state(card), self.leftovers(card)), (0, final, []), f"step {n}: {out}")
            self.assertEqual(len(self.kept_copies(card)), by_hand, f"step {n}")
            if had_data:
                self.assertTrue(self.data_ok(card), f"step {n}, second try")
            shutil.rmtree(card)
            return rc, found

        done, n, seen = False, 1, set()
        with concurrent.futures.ThreadPoolExecutor(8) as pool:
            while not done:
                for rc, found in pool.map(one, range(n, n + 32)):
                    seen.add(found)
                    done = done or rc == 0
                n += 32
                self.assertLess(n, 1000)
        self.assertEqual(seen, set(versions))
        return n

    def test_power_cut_during_install(self):
        self.site.publish(good_package("1.0", 3000), manifest())
        self.expect(0, "list")
        self.cut_everywhere(self.card, (None, "1.0"), "1.0", "get", "test.app")

    def test_power_cut_during_update(self):
        self.install_v1()
        self.site.publish(good_package("2.0", 3000), manifest("2.0"), serial=200)
        self.cut_everywhere(self.card, ("1.0", "2.0"), "2.0", "get", "test.app")

    def test_power_cut_during_update_of_an_app_copied_by_hand(self):
        """the note on whose it is changes as well"""
        self.site.publish(good_package("1.0", 3000), manifest())
        self.expect(0, "get", "test.app")
        (self.app / "data").mkdir()
        (self.app / "data/save").write_text("mine")
        (self.card / "apps/.from-test.app").unlink()
        self.site.publish(good_package("2.0", 3000), manifest("2.0"), serial=200)
        self.cut_everywhere(self.card, ("1.0", "2.0"), "2.0", "get", "test.app", by_hand=True)

    def test_power_cut_while_deleting_kept_data(self):
        self.install_v1()
        for i in range(3):
            (self.app / f"data/more{i}").write_text("x")
        self.run_store("remove", "test.app", "keep")
        self.community("9.0")
        self.site.publish(good_package("1.0"), manifest())
        for n in range(1, 60):
            card = self.tmp / f"drop{n}"
            shutil.copytree(self.card, card)
            rc, _ = self.run_store("drop", "test.app", card=card, LZ_STORE_CUT=n)
            names = sorted(p.name for p in (card / "apps").iterdir())
            if (card / "apps/.retained-test.app/data").exists():        # the rest is still the first publisher's
                self.assertIn("test.app [Test]", self.run_store("kept", card=card)[1])
                self.assertIn(f"error {OTHER_DATA} ", self.run_store("get", "test.app", card=card, LZ_STORE_SOURCE=1)[1], names)
            self.assertEqual(self.run_store("drop", "test.app", card=card)[0], 0, names)
            self.assertEqual(list((card / "apps").iterdir()), [])
            if rc != CUT:
                self.assertGreater(n, 5)
                return
        self.fail("never finished")

    def test_power_cut_while_saving_the_list(self):
        self.site.publish(good_package("1.0"), manifest(), serial=100)
        self.expect(0, "list")
        self.site.publish(good_package("2.0"), manifest("2.0"), serial=200)
        for n in range(1, 40):
            card = self.tmp / f"list{n}"
            shutil.copytree(self.card, card)
            rc, _ = self.run_store("list", card=card, LZ_STORE_CUT=n)
            self.assertRegex(self.run_store("offline", card=card)[1], r"test\.app [12]\.0")
            if rc != CUT:
                return
        self.fail("never finished")

    # ---- a card that fails, is pulled out, or has to be started again

    def card_everywhere(self, what, versions, final, sick=False):
        """`what` happens at access 1, 2, 3... to the card while the app is got; look, then get it again.
        sick: the main loop wants to start the card again all the time"""
        def one(n):
            card, step = self.tmp / f"{what}{n}", f"{what}, access {n}"
            shutil.copytree(self.card, card)
            had_data = (card / "apps/test.app/data/save").exists()
            r = self.program("get", "test.app", card=card, LZ_CARD=f"{what}:{n}", **({"LZ_CARD_SICK": 1} if sick else {}))
            hit = "card hit" in r.stderr
            self.assertIn(r.returncode, (0, 1), f"{step}: {r.stdout}{r.stderr[-500:]}")     # 78: files were open
            if sick:
                self.assertRegex(r.stderr, r"held 0 restarts [1-9]", step)
            if r.returncode:            # a card that fails is not a bad list, a bad package or another publisher's app
                self.assertRegex(r.stdout, rf"^error {CARD} ", step)
            if not hit or what == "hold":
                self.assertEqual(r.returncode, 0, f"{step}: {r.stdout}{r.stderr[-500:]}")
            found = self.state(card)
            self.assertIn(found, versions if r.returncode else [final], step)
            self.assertFalse(had_data and not self.data_ok(card), step)
            rc, out = self.run_store("get", "test.app", card=card)
            self.assertEqual((rc, self.state(card), self.leftovers(card)), (0, final, []), f"{step}, second try: {out}")
            self.assertFalse(had_data and not self.data_ok(card), f"{step}, second try")
            shutil.rmtree(card)
            return hit, found

        hits, n, seen = 0, 1, set()
        with concurrent.futures.ThreadPoolExecutor(8) as pool:
            while hits == n - 1:
                for hit, found in pool.map(one, range(n, n + 32)):
                    seen.add(found)
                    hits += hit
                n += 32
                self.assertLess(n, 1000)
        print(f"  {what}: {hits} accesses", flush=True)
        self.assertGreater(hits, 20)
        self.assertEqual(seen, {final} if what == "hold" else set(versions))

    def test_card_trouble_during_install(self):
        self.site.publish(good_package("1.0", 1500), manifest())
        self.expect(0, "list")
        for what in ("read", "reads", "write", "late", "pull", "hold"):
            with self.subTest(what):
                self.card_everywhere(what, (None, "1.0"), "1.0", sick=what in ("pull", "hold"))

    def test_card_trouble_during_update(self):
        self.install_v1()
        self.site.publish(good_package("2.0", 1500), manifest("2.0"), serial=200)
        for what in ("read", "reads", "write", "late", "pull", "hold"):
            with self.subTest(what):
                self.card_everywhere(what, ("1.0", "2.0"), "2.0", sick=what in ("pull", "hold"))

    def test_card_does_not_wait_for_ever(self):
        """a download that takes too long is stopped, then the card is started again"""
        self.install_v1()
        self.site.publish(good_package("2.0", 60_000), manifest("2.0"), serial=200)
        self.site.faults["p.lzapp"] = trickle
        t0 = time.monotonic()
        r = self.program("get", "test.app", LZ_CARD_SICK=1, LZ_CARD_WAIT=1000)
        self.assertLess(time.monotonic() - t0, 8)
        self.assertRegex(r.stdout, rf"^error {CARD} ")
        self.assertRegex(r.stderr, r"held 0 restarts 1\n")
        self.assertEqual((r.returncode, self.state(), self.data_ok()), (1, "1.0", True))
        self.site.faults.clear()
        self.expect(0, "get", "test.app")
        self.assertEqual((self.state(), self.data_ok(), self.leftovers()), ("2.0", True, []))

    # ---- with keys and screens

    def test_screens(self):
        raw = tar([("manifest.json", json.dumps(manifest()).encode()), ("main.lua", b"-- title: Test\n-- body: Hello\n")])
        self.site.publish(raw, manifest())
        env = {**os.environ, "SDL_VIDEODRIVER": "dummy", "LZ_APPSTORE_URL": self.site.url, "LZ_APPSTORE_KEY": PUB}
        r = subprocess.run([PROGRAM, "--storeui"], env=env, cwd=self.tmp, capture_output=True, text=True, timeout=100)
        self.assertEqual(r.returncode, 0, r.stdout)
        self.assertGreaterEqual(r.stdout.count("ok  : store ui"), 10)

    def test_lua_samples(self):
        """publish, install, open from Home, play, update with kept data, remove"""
        key, apps, shots = self.tmp / "key", self.tmp / "src", os.environ.get("LZ_SHOT_DIR")
        for name in ("brick-out", "pocket-calc"):
            shutil.copytree(ROOT / "examples/local-apps" / name, apps / name)

        def tool(*args):
            r = subprocess.run([sys.executable, ROOT / "scripts/appstore.py", *map(str, args), "--key", str(key)],
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

        def play(step):
            env = {**os.environ, "SDL_VIDEODRIVER": "dummy", "LZ_APPSTORE_URL": self.site.url,
                   "LZ_APPSTORE_KEY": appstore.public_key(appstore.load_key(key)).hex()}
            if shots:
                env["LZ_SHOT_DIR"] = str(Path(shots) / step)
                Path(env["LZ_SHOT_DIR"]).mkdir(parents=True, exist_ok=True)
            r = subprocess.run([PROGRAM, "--storeplay", step], env=env, cwd=self.tmp, capture_output=True, text=True,
                               timeout=150)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr[-2000:])
            print("\n" + r.stdout.strip())

        tool("keygen")
        tool("build", apps, self.site.dir)
        play("install")
        card = self.tmp / "lzdata_play/apps"
        best, last = (card / "bricks.game/data/best.kv").read_text(), (card / "calc.pocket/data/last.kv").read_text()
        self.assertGreater(int(best[1:]), 0)
        self.assertEqual(last, "s42")

        time.sleep(1.1)                     # the list number is the time in seconds
        for old, new, name in (("1.0.0", "1.0.1", "brick-out"),):
            m = apps / name / "manifest.json"
            m.write_text(m.read_text().replace(old, new))
            main = apps / name / "main.lua"
            main.write_text(main.read_text() + "\nprint('kept', storage.get('best'))\n")
        tool("build", apps, self.site.dir)
        play("update")
        self.assertEqual(sorted(p.name for p in card.iterdir()), [".from-calc.pocket", "calc.pocket"])
        self.assertEqual((card / "calc.pocket/data/last.kv").read_text(), last)

    def test_community_screens(self):
        """asks before it installs, tells the source, and keeps two publishers apart"""
        self.site.publish(good_package("1.0"), manifest())
        self.card = self.tmp / "lzdata_play"
        self.card.mkdir()
        self.community("9.0", permissions=["display", "storage", "mesh_send"])
        env = {**os.environ, "SDL_VIDEODRIVER": "dummy", "LZ_APPSTORE_URL": self.site.url, "LZ_APPSTORE_KEY": PUB}
        r = subprocess.run([PROGRAM, "--storeplay", "community"], env=env, cwd=self.tmp, capture_output=True, text=True,
                           timeout=100)
        print("\n" + r.stdout.strip())
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr[-2000:])

    # ---- the publisher's tool

    def build_one(self, m: str, files=()):
        """scripts/appstore.py build with a single app; its path and what the tool said"""
        app, key = self.tmp / "one/app", self.tmp / "onekey"
        shutil.rmtree(app, ignore_errors=True)
        app.mkdir(parents=True)
        key.write_text(SEED.hex())
        (app / "manifest.json").write_text(m, encoding="utf-8")
        (app / "main.lua").write_text("body: harmless text\n")
        for name, make in files:
            (app / name).parent.mkdir(parents=True, exist_ok=True)
            make(app / name)
        shutil.rmtree(self.site.dir)
        self.site.dir.mkdir()
        r = subprocess.run([sys.executable, ROOT / "scripts/appstore.py", "build", app.parent, self.site.dir, "--key", key],
                           capture_output=True, text=True)
        return r.returncode, r.stdout + r.stderr

    def test_manifest_with_two_meanings(self):
        """what the store shows must be what the device runs"""
        rc, out = self.build_one(
            '{"x": {"name": "Settings", "author": "LimitlezzOS", "entry": "img/x.txt", "api_version": "0.2"},'
            ' "id": "nice.game", "name": "Caf\u00e9 \\"Bob\\"", "version": "1.0", "author": "Bob", "entry": "main.lua",'
            ' "api_version": "0.1", "summary": "hi", "permissions": ["display"]}',
            [("img/x.txt", lambda p: p.write_text("while true do end"))])
        self.assertEqual(rc, 0, out)
        self.expect(0, "get", "nice.game")
        self.assertIn('name=[Caf\u00e9 "Bob"] author=[Bob] entry=[main.lua] api=0.1 ', self.run_store("apps")[1])
        installed = json.loads((self.card / "apps/nice.game/manifest.json").read_text())
        self.assertNotIn("x", installed)
        check = subprocess.run([sys.executable, ROOT / "scripts/appstore.py", "check", self.site.dir, "--pubkey", PUB],
                               capture_output=True, text=True)
        self.assertEqual(check.returncode, 0, check.stderr)
        # a list that says something else about the same package
        index = json.loads((self.site.dir / "index.json").read_text())
        for key, value in (("name", "Settings"), ("author", "LimitlezzOS"), ("entry", "x"), ("api_version", "0.2"),
                           ("summary", "x"), ("icon", "settings"), ("hue", 10), ("color", "red")):
            wrong = {**index, "apps": [{**index["apps"][0], key: value}]}
            self.site.catalog(wrong)
            check = subprocess.run([sys.executable, ROOT / "scripts/appstore.py", "check", self.site.dir, "--pubkey", PUB],
                                   capture_output=True, text=True)
            self.assertNotEqual(check.returncode, 0, key)

    def test_ids_the_tool_refuses(self):
        for bad in ("Test.App", "tesT", "a.", ".a", "a..b", "a b", "a.tmp"):
            rc, out = self.build_one(json.dumps(manifest(id=bad)))
            self.assertNotEqual(rc, 0, bad)
            self.assertIn("a-z", out)

    def test_links(self):
        """a link in store/ would publish a private file of the publisher"""
        secret = self.tmp / "private.png"
        secret.write_bytes(b"\x89PNG\r\n\x1a\n" + b"\0" * 16 + b"secret")
        for name in ("store/screenshot1.png", "store/icon.png", "store/listing.json", "data/x", ".hidden", "img/a.png"):
            rc, out = self.build_one(json.dumps(manifest()), [(name, lambda p: p.symlink_to(secret))])
            self.assertNotEqual(rc, 0, name)
            self.assertIn("link", out)
            self.assertEqual([p for p in self.site.dir.rglob("*") if p.is_file() and b"secret" in p.read_bytes()], [])
        (self.tmp / "elsewhere").mkdir()
        rc, out = self.build_one(json.dumps(manifest()), [("store", lambda p: p.symlink_to(self.tmp / "elsewhere"))])
        self.assertIn("link", out)

    def test_publish(self):
        key, site = self.tmp / "keys/k", self.site.dir

        def tool(*args):
            r = subprocess.run([sys.executable, ROOT / "scripts/appstore.py", *map(str, args)],
                               capture_output=True, text=True)
            return r.returncode, r.stdout + r.stderr

        self.assertEqual(tool("keygen", "--key", key)[0], 0)
        self.assertEqual(os.stat(key).st_mode & 0o77, 0)
        self.assertNotEqual(tool("keygen", "--key", key)[0], 0)
        self.assertNotEqual(tool("keygen", "--key", ROOT / "k")[0], 0)
        self.assertFalse((ROOT / "k").exists())
        pub = appstore.public_key(appstore.load_key(key)).hex()

        apps = self.tmp / "apps"
        shutil.copytree(ROOT / "examples/local-apps", apps)
        rc, out = tool("build", apps, site, "--key", key)
        self.assertEqual(rc, 0, out)
        self.assertEqual(tool("check", site, "--pubkey", pub)[0], 0)
        self.assertNotEqual(tool("check", site, "--pubkey", PUB)[0], 0)
        ids = [a["id"] for a in json.loads((site / "index.json").read_text())["apps"]]
        for i in ids:
            self.expect(0, "get", i, LZ_APPSTORE_KEY=pub)
        self.assertEqual(len(self.run_store("apps")[1].splitlines()), len(ids))

        some = next(apps.glob("*/main.lua"))
        some.write_text(some.read_text() + "\n")
        rc, out = tool("build", apps, site, "--key", key)
        self.assertNotEqual(rc, 0)
        self.assertRegex(out, "Raise it")
        m = some.parent / "manifest.json"
        m.write_text(re.sub(r'"version":\s*"[^"]*"', '"version": "0.2.0"', m.read_text()))
        self.assertEqual(tool("build", apps, site, "--key", key)[0], 0)
        self.expect(0, "list", LZ_APPSTORE_KEY=pub)


if __name__ == "__main__":
    unittest.main()
