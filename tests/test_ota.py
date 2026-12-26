#!/usr/bin/env python3
"""Software update end to end: scripts/ota.py, a local server, and the simulator's update.

    pio run -e native && python tests/test_ota.py

Everything stays in a temporary folder and on 127.0.0.1. No window is opened.
`--vectors` writes sim/ota_vectors.h: signed files for the tests in sim/ota_test.c.
"""
from __future__ import annotations

import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "scripts"), str(ROOT / "tests")]
import appstore  # noqa: E402
import ota  # noqa: E402
from test_appstore import OTHER, PROGRAM, PUB, SEED, SEED2, Site, drop_after  # noqa: E402

VECTORS = ROOT / "sim" / "ota_vectors.h"
IMAGE_BYTES = 18_016

# lz_fw_err_t, src/services/ota.h
CANCELLED, NO_KEY, NO_WIFI, BATTERY, BUSY, PENDING, MEMORY, UNREACHABLE, UNTRUSTED, SERVER, NONE, LOST, SIGNATURE, \
    MANIFEST, BOARD, STEP, SIZE, DAMAGED, IMAGE, FLASH = range(1, 21)


def image(size=IMAGE_BYTES, name="", pub="", chip=9) -> bytes:
    """starts like a real one, and ends with its own SHA-256"""
    head = bytearray(36)
    head[:4], head[12], head[23], head[32:] = b"\xe9\x05\x02\x4f", chip, 1, b"\x32\x54\xcd\xab"
    body = bytearray(head + bytes((i * 7 + (i >> 8)) & 255 for i in range(36, size - 32)))
    text = (f"{name}\0" if name else "").encode() + pub.encode()
    body[1000:1000 + len(text)] = text
    return bytes(body) + hashlib.sha256(body).digest()


def manifest(data: bytes, url: str, version="0.8", **change) -> dict:
    m = {"schema": ota.SCHEMA, "version": version, "channel": "beta", "board": "tdeck", "firmware_url": url,
         "sha256": hashlib.sha256(data).hexdigest(), "size": len(data), "notes": "Quicker maps.", **change}
    return {k: v for k, v in m.items() if v is not None}


def vectors() -> str:
    data, url = image(), "https://test/fw.bin"
    files = {
        "GOOD": manifest(data, url), "TEN": manifest(data, url, "0.10"), "SAME": manifest(data, url, "0.7"),
        "SAME0": manifest(data, url, "0.7.0"), "OLDER": manifest(data, url, "0.6.9"),
        "BOARD": manifest(data, url, board="tdeck-pro"), "SCHEMA": manifest(data, url, schema="limitlezz.ota_manifest.v2"),
        "WORDS": manifest(data, url, "0.8-rc1"), "HTTP": manifest(data, "http://test/fw.bin"),
        "STEP": manifest(data, url, min_version="0.7.5"), "LARGE": manifest(data, url, size=ota.SLOT + 1),
    }
    raw = {k: ota.make(SEED, m) for k, m in files.items()}
    raw["OTHER"] = ota.make(SEED2, files["GOOD"])
    body = b"LZCAT1\n" + json.dumps(files["GOOD"]).encode()
    raw["LIST"] = appstore.sign(SEED, body).hex().encode() + b"\n" + body
    out = ["/* Made by tests/test_ota.py --vectors, with test keys that are no secret. Do not edit. */",
           f"#define OTA_IMAGE_BYTES {IMAGE_BYTES}", f'#define OTA_PUB "{PUB}"', f'#define OTA_OTHER_PUB "{OTHER}"']
    out += [f"#define OTA_{k} {json.dumps(v.decode())}" for k, v in raw.items()]
    return "\n".join(out) + "\n"


class ScriptTest(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="ota_"))
        self.key = self.tmp / "keys" / "firmware.key"

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def ota(self, *args, ok=True):
        r = subprocess.run([sys.executable, ROOT / "scripts/ota.py", *map(str, args)], capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode == 0, ok, r.stdout + r.stderr)
        return r.stdout + r.stderr

    def firmware(self, name="LimitlezzOS Beta 0.8", pub=None, build="tdeck:meshcore", **more) -> Path:
        f = self.tmp / "firmware.bin"
        pub = appstore.public_key(appstore.load_key(self.key)).hex() if pub is None else pub
        f.write_bytes(image(name=name, pub=f"{pub}\0LZBUILD:{build}\0", **more))
        return f

    def test_vectors_are_current(self):
        self.assertEqual(VECTORS.read_text(), vectors(), "run: python tests/test_ota.py --vectors")

    def test_no_real_key_in_the_repo(self):
        self.assertIn(f'LZ_OTA_KEYS "{ota.NO_KEY}"', ota.KEY_HEADER.read_text(),
                      "a real key belongs here only when the owner puts it in; then change this test")

    def test_keygen(self):
        out = self.ota("keygen", "--key", self.key)
        self.assertNotIn(self.key.read_text().strip(), out)
        if os.name != "nt":
            self.assertEqual(self.key.stat().st_mode & 0o777, 0o600)
        self.assertIn("exists already", self.ota("keygen", "--key", self.key, ok=False))
        inside = ROOT / "firmware.key"
        self.assertIn("inside a git repository", self.ota("keygen", "--key", inside, ok=False))
        self.assertFalse(inside.exists())
        self.assertNotEqual(ota.DEFAULT_KEY, appstore.DEFAULT_KEY)

    def test_configure(self):
        header, real = self.tmp / "ota_key.h", ota.KEY_HEADER
        shutil.copy(real, header)
        self.ota("keygen", "--key", self.key)
        pub = appstore.public_key(appstore.load_key(self.key)).hex()
        args = type("A", (), {"key": self.key})
        ota.KEY_HEADER = header
        try:
            ota.cmd_configure(args)
            self.assertIn(f'LZ_OTA_KEYS "{pub}"', header.read_text())
            second = self.tmp / "keys" / "second.key"
            self.ota("keygen", "--key", second)
            args.key = second
            ota.cmd_configure(args)
            ota.cmd_configure(args)
            new = appstore.public_key(appstore.load_key(second)).hex()
            self.assertIn(f'LZ_OTA_KEYS "{new} {pub}"', header.read_text())
        finally:
            ota.KEY_HEADER = real

    def test_sign_and_verify(self):
        self.ota("keygen", "--key", self.key)
        f, out = self.firmware(), self.tmp / "tdeck.lzfw"
        self.ota("sign", f, "--key", self.key, "--tag", "v0.8", "--notes", "Two\n lines", "--min-version", "0.7", "-o", out)
        m = ota.open_manifest(appstore.public_key(appstore.load_key(self.key)), out.read_bytes())
        self.assertEqual((m["version"], m["channel"], m["notes"], m["min_version"]), ("0.8", "beta", "Two lines", "0.7"))
        self.assertEqual(m["firmware_url"], "https://github.com/ItsLimitlezz/LimitlezzOS/releases/download/v0.8/firmware.bin")
        self.assertIn("ok", self.ota("verify", out, "--key", self.key, "--firmware", f))
        self.assertIn("not by this key", self.ota("verify", out, "--pubkey", OTHER, ok=False))
        f.write_bytes(image(name="LimitlezzOS Beta 0.8", pub="x"))
        self.assertIn("not the one", self.ota("verify", out, "--key", self.key, "--firmware", f, ok=False))

    def test_sign_refuses(self):
        self.ota("keygen", "--key", self.key)
        out = self.tmp / "tdeck.lzfw"

        def refused(why, f, *args):
            self.assertIn(why, self.ota("sign", f, "--key", self.key, "-o", out, *(args or ("--tag", "v1")), ok=False))
            self.assertFalse(out.exists())
        refused("does not know your key", self.firmware(pub=""))
        refused("loses MeshCore", self.firmware(build="tdeck:meshtastic"))
        refused("which version", self.firmware(name=""))
        refused("which version", self.firmware(name="LimitlezzOS Beta 0.8b"))
        refused("ESP32-S3", self.firmware(chip=0))
        f = self.firmware()
        refused("https", f, "--url", "http://test/x")
        refused("at most", f, "--url", "https://test/" + "x" * 120)
        refused("notes", f, "--tag", "v1", "--notes", "x" * 321)
        refused("min-version", f, "--tag", "v1", "--min-version", "new")
        data = bytearray(f.read_bytes())
        data[5000] ^= 1
        f.write_bytes(data)
        refused("damaged", f)
        f.write_bytes(b"\0" * 5000)
        refused("not an application", f)
        f.write_bytes(image(ota.SLOT + 16))
        refused("a slot only", f)


@unittest.skipUnless(PROGRAM, "build the simulator first: pio run -e native")
class UpdateTest(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="ota_"))
        self.site = Site(self.tmp / "site")
        self.base = self.site.url.rsplit("/", 1)[0]

    def tearDown(self):
        self.site.close()
        shutil.rmtree(self.tmp, ignore_errors=True)

    def publish(self, data: bytes, version="0.8", seed=SEED, **change):
        (self.site.dir / "fw.bin").write_bytes(data)
        (self.site.dir / "tdeck.lzfw").write_bytes(ota.make(seed, manifest(data, f"{self.base}/fw.bin", version, **change)))

    def program(self, what="install", **env):
        e = {**os.environ, "SDL_VIDEODRIVER": "dummy", "LZ_OTA_URL": f"{self.base}/tdeck.lzfw", "LZ_OTA_KEY": PUB,
             "LZ_STORE_FAST": "1", **{k: str(v) for k, v in env.items()}}
        r = subprocess.run([PROGRAM, "--ota", what], env=e, cwd=self.tmp, capture_output=True, text=True, timeout=60)
        self.assertIn(r.returncode, (0, 1), r.stderr[-500:])
        return r.stdout.strip().splitlines()[-1]

    def refused(self, code, **env):
        out = self.program(**env)
        self.assertTrue(out.startswith(f"error {code} "), out)
        self.assertNotIn("from 1", out)

    def test_good_update(self):
        data = image(300_000)
        self.publish(data)
        self.assertEqual(self.program("check"), "found Beta 0.8, 300000 bytes: Quicker maps.")
        self.assertEqual(self.program(), f"installed, starts from 1: {hashlib.sha256(data).hexdigest()}")

    def test_what_is_sent(self):
        """nothing about the device: no name, no node ID, no key"""
        seen = []

        def look(h, data, start):
            seen.append(sorted(h.headers.items()))
            h.reply(data, start)
        self.publish(image())
        self.site.faults.update({".lzfw": look, ".bin": look})
        self.program()
        host = self.base.split("/")[2]
        want = sorted([("Host", host), ("User-Agent", "LimitlezzOS"), ("Accept-Encoding", "identity"), ("Connection", "close")])
        self.assertEqual(seen, [want, want])

    def test_nothing_newer(self):
        for v in ("0.7", "0.7.0", "0.6", "0.06.99"):
            self.publish(image(), v)
            self.assertEqual(self.program(), "newest", v)
        self.publish(image(), "0.10")
        self.assertTrue(self.program().startswith("installed"))

    def test_refused_manifests(self):
        for code, change in ((SIGNATURE, {"seed": SEED2}), (BOARD, {"board": "tbeam"}), (MANIFEST, {"schema": "x"}),
                             (MANIFEST, {"sha256": "12"}), (MANIFEST, {"notes": "x" * 321}), (STEP, {"min_version": "0.7.1"}),
                             (MANIFEST, {"min_version": "soon"}), (SIZE, {"size": ota.SLOT + 1}), (SIZE, {"size": 0}),
                             (MANIFEST, {"firmware_url": "https://test/" + "x" * 130}), (MANIFEST, {"more": "x" * 3000})):
            with self.subTest(code=code, change=change):
                self.publish(image(), **change)
                self.refused(code)

    def test_changed_after_signing(self):
        self.publish(image())
        f = self.site.dir / "tdeck.lzfw"
        f.write_bytes(f.read_bytes().replace(b"0.8", b"0.9"))
        self.refused(SIGNATURE)

    def test_no_key(self):
        self.publish(image())
        for key in ("", ota.NO_KEY, "12"):
            self.refused(NO_KEY, LZ_OTA_KEY=key)
        self.assertEqual(self.site.requests, [])

    def test_nothing_published(self):
        self.refused(NONE)
        self.publish(image())
        (self.site.dir / "fw.bin").unlink()
        self.refused(SERVER)

    def test_wrong_firmware(self):
        good = image()
        for code, data in ((DAMAGED, good[:9000] + b"!" + good[9001:]), (DAMAGED, good + b"\0" * 16), (DAMAGED, good[:-16]),
                           (DAMAGED, b""), (IMAGE, b"\0" * len(good)), (IMAGE, image(chip=0))):
            with self.subTest(code=code, n=len(data)):
                self.publish(good)
                (self.site.dir / "fw.bin").write_bytes(data)
                self.refused(code)

    def test_signed_but_no_program(self):
        self.publish(b"hello" * 5000)
        self.refused(IMAGE)

    def test_connection_breaks(self):
        data = image(120_000)
        self.publish(data)
        self.site.faults[".bin"] = drop_after(30_000)
        self.assertIn(hashlib.sha256(data).hexdigest(), self.program())
        asked = [r for path, r in self.site.requests if path.endswith(".bin")]
        self.assertGreater(len(asked), 3)
        self.assertEqual(asked[1], "bytes=28672-")          # whole sectors only
        self.site.faults[".bin"] = drop_after(100)
        self.refused(LOST)

    def test_cancel(self):
        self.publish(image(400_000))
        self.assertEqual(self.program(LZ_OTA_CANCEL=30), "cancelled, starts from 0")

    def redirect(self, to):
        def fault(h, data, start):
            h.send_response(302)
            h.send_header("Location", to)
            h.send_header("Content-Length", "0")
            h.end_headers()
        self.site.faults[".bin"] = fault

    def test_redirects(self):
        """GitHub sends one on to an address of about 1000 characters"""
        data = image()
        self.publish(data)
        shutil.copy(self.site.dir / "fw.bin", self.site.dir / "real")
        self.redirect("/real?sig=" + "x" * 1200)
        self.assertIn(hashlib.sha256(data).hexdigest(), self.program())
        self.redirect("/real?sig=" + "x" * 1700)            # too long: not cut off and tried
        self.refused(SERVER)
        self.assertNotIn("x" * 1500, self.site.requests[-1][0])
        self.redirect("/fw.bin")
        self.refused(SERVER)


if __name__ == "__main__":
    if sys.argv[1:] == ["--vectors"]:
        VECTORS.write_text(vectors())
    else:
        unittest.main()
