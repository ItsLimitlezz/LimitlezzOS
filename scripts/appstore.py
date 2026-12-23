#!/usr/bin/env python3
"""Publish apps for the LimitlezzOS App Store.

  keygen                      make your signing key (once, kept outside the repo)
  configure --url URL         put your public key and address into the firmware
  pack APP_FOLDER             one app folder -> one .lzapp package
  build APPS_FOLDER SITE      every app in a folder -> a complete static site
  check SITE                  test a site the way the device does
  serve SITE                  local test server (never use it on the internet)

The site is plain files, so any web host works. See docs/tdeck-network-app-catalog.md.
Needs only Python 3.9 or newer.
"""
from __future__ import annotations

import argparse
import datetime
import hashlib
import http.server
import io
import json
import os
import re
import secrets
import shutil
import struct
import sys
import tarfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import validate_local_app_samples as sdk  # noqa: E402  (manifest rules live there)

REPO = Path(__file__).resolve().parents[1]
KEY_HEADER = REPO / "src" / "services" / "appstore_key.h"
DEFAULT_KEY = Path.home() / ".config" / "limitlezz" / "appstore.key"

SCHEMA = "limitlezz.app.catalog.v2"
MAGIC = b"LZCAT1\n"
CATALOG = "catalog.lzcat"

# the device refuses more than this (src/services/lzpkg.h, appstore.h)
MAX_PACKAGE = 2 * 1024 * 1024
MAX_FILES = 64
MAX_DEPTH = 3
MAX_PATH = 80
MAX_APPS = 64
MAX_CATALOG = 96 * 1024
MAX_DESCRIPTION = 240

VERSION = re.compile(r"^\d{1,3}(\.\d{1,3}){0,2}$")
PART = re.compile(r"^[A-Za-z0-9_-][A-Za-z0-9_ .-]*$")


class PublishError(RuntimeError):
    pass


# ---- Ed25519 (RFC 8032). Slow but short, and signing one catalog takes no time.
# Runs offline on the publisher's computer, so timing attacks are not a concern.

P = 2**255 - 19
L = 2**252 + 27742317777372353535851937790883648493
D = -121665 * pow(121666, P - 2, P) % P


def _add(a, b):
    x1, y1, z1, t1 = a
    x2, y2, z2, t2 = b
    e, f = (y1 - x1) * (y2 - x2) % P, (y1 + x1) * (y2 + x2) % P
    c, d = 2 * t1 * t2 * D % P, 2 * z1 * z2 % P
    x, g, h, y = f - e, d - c, d + c, f + e
    return x * g % P, h * y % P, g * h % P, x * y % P


def _mul(n, a):
    r = (0, 1, 1, 0)
    while n:
        if n & 1:
            r = _add(r, a)
        a = _add(a, a)
        n >>= 1
    return r


def _recover_x(y, sign):
    if y >= P:
        return None
    x2 = (y * y - 1) * pow(D * y * y + 1, P - 2, P) % P
    x = pow(x2, (P + 3) // 8, P)
    if (x * x - x2) % P:
        x = x * pow(2, (P - 1) // 4, P) % P
    if (x * x - x2) % P or (x == 0 and sign):
        return None
    return P - x if x & 1 != sign else x


_BY = 4 * pow(5, P - 2, P) % P
_BX = _recover_x(_BY, 0)
BASE = (_BX, _BY, 1, _BX * _BY % P)


def _pack(a):
    zi = pow(a[2], P - 2, P)
    x, y = a[0] * zi % P, a[1] * zi % P
    return (y | (x & 1) << 255).to_bytes(32, "little")


def _unpack(b):
    y = int.from_bytes(b, "little")
    sign, y = y >> 255, y & (1 << 255) - 1
    x = _recover_x(y, sign)
    return None if x is None else (x, y, 1, x * y % P)


def _h(*parts):
    return int.from_bytes(hashlib.sha512(b"".join(parts)).digest(), "little")


def _expand(seed):
    h = hashlib.sha512(seed).digest()
    return int.from_bytes(h[:32], "little") & ~7 & (1 << 254) - 1 | 1 << 254, h[32:]


def public_key(seed: bytes) -> bytes:
    return _pack(_mul(_expand(seed)[0], BASE))


def sign(seed: bytes, msg: bytes) -> bytes:
    a, prefix = _expand(seed)
    pub = _pack(_mul(a, BASE))
    r = _h(prefix, msg) % L
    big_r = _pack(_mul(r, BASE))
    return big_r + ((r + _h(big_r, pub, msg) * a) % L).to_bytes(32, "little")


def verify(pub: bytes, msg: bytes, sig: bytes) -> bool:
    a, big_r, s = _unpack(pub), _unpack(sig[:32]), int.from_bytes(sig[32:], "little")
    if len(sig) != 64 or a is None or big_r is None or s >= L:
        return False
    k = _h(sig[:32], pub, msg) % L
    return _pack(_mul(s, BASE)) == _pack(_add(big_r, _mul(k, a)))


# ---- keys

def in_git_repo(path: Path) -> bool:
    return any((p / ".git").exists() for p in path.resolve().parents)


def load_key(path: Path) -> bytes:
    if not path.is_file():
        raise PublishError(f"no signing key at {path}. Make one with: python scripts/appstore.py keygen")
    text = path.read_text().strip()
    if not re.fullmatch(r"[0-9a-f]{64}", text):
        raise PublishError(f"{path} is not a signing key")
    return bytes.fromhex(text)


def cmd_keygen(args) -> None:
    path: Path = args.key.expanduser()
    if in_git_repo(path):
        raise PublishError(f"{path} is inside a git repository. Keep the private key out of it")
    if path.exists():
        raise PublishError(f"{path} exists already. Replacing it would lock out every device that knows the old one")
    path.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    seed = secrets.token_bytes(32)
    with os.fdopen(fd, "w") as f:
        f.write(seed.hex() + "\n")
    print(f"private key: {path}")
    print("  Back it up somewhere safe and never share it. Without it you cannot publish")
    print("  updates; whoever has it can publish apps to every device.")
    print(f"public key:  {public_key(seed).hex()}")


def cmd_configure(args) -> None:
    if args.url and not args.url.startswith("https://"):
        raise PublishError("the address must start with https://")
    pub = public_key(load_key(args.key.expanduser())).hex()
    text = KEY_HEADER.read_text()
    text, n = re.subn(r'(#define LZ_APPSTORE_KEYS +)"[^"]*"', rf'\g<1>"{pub}"', text)
    if n != 1:
        raise PublishError(f"cannot find LZ_APPSTORE_KEYS in {KEY_HEADER}")
    if args.url:
        url = args.url.rstrip("/")
        if not url.endswith("/" + CATALOG):
            url += "/" + CATALOG
        text, n = re.subn(r'(#define LZ_APPSTORE_URL +)"[^"]*"', rf'\g<1>"{url}"', text)
        if n != 1:
            raise PublishError(f"cannot find LZ_APPSTORE_URL in {KEY_HEADER}")
    KEY_HEADER.write_text(text)
    print(f"updated {KEY_HEADER.relative_to(REPO)}. Build and flash the firmware to use it.")


# ---- packages

def read_manifest(folder: Path) -> dict:
    path = folder / "manifest.json"
    if not path.is_file():
        raise PublishError("missing manifest.json")
    if path.stat().st_size > sdk.MANIFEST_MAX_BYTES:
        raise PublishError(f"manifest.json is larger than {sdk.MANIFEST_MAX_BYTES} bytes")
    try:
        m = json.loads(path.read_text(encoding="utf-8"))
        if not isinstance(m, dict):
            raise PublishError("manifest.json must be an object")
        app_id = sdk.check_string(m, "id", required=True)
        for key in ("name", "version", "author", "entry"):
            sdk.check_string(m, key, required=True)
        sdk.check_entry_name(m["entry"])
        for key in ("icon", "summary", "api_version"):
            sdk.check_string(m, key)
        for key in ("name", "version", "author", "entry", "summary", "description", "icon", "glyph", "color"):
            if any(ord(c) < 32 for c in str(m.get(key, ""))):
                raise PublishError(f"manifest.json: {key} contains control characters")
    except (sdk.ValidationError, json.JSONDecodeError) as exc:
        raise PublishError(f"manifest.json: {exc}") from exc
    if not sdk.SAFE_ID.fullmatch(app_id):
        raise PublishError(f"unsafe id {app_id!r}: use only a-z, 0-9, dot, - and _, with no dot at either end and no .tmp at the end")
    if not VERSION.fullmatch(m["version"]):
        raise PublishError(f"version {m['version']!r} must be numbers like 1.2.0, so devices can compare it")
    if m.get("api_version", "0.1") not in sdk.SUPPORTED_SDKS:
        raise PublishError(f"unsupported api_version {m['api_version']!r}")
    perms = m.get("permissions")
    if not isinstance(perms, list) or not perms:
        raise PublishError("permissions must be a non-empty list")
    for p in perms:
        if p not in sdk.SUPPORTED_PERMISSIONS:
            raise PublishError(f"unknown permission {p!r}")
    if not (folder / m["entry"]).is_file():
        raise PublishError(f"missing entry file {m['entry']}")
    return m


def shown(m: dict) -> dict:
    """What the store shows and what the device runs: one place for the list and the package."""
    e = {
        "id": m["id"], "name": m["name"], "version": m["version"], "author": m["author"], "entry": m["entry"],
        "api_version": m.get("api_version", "0.1"),
        "summary": m.get("summary") or m.get("description") or m["name"],
        "icon": m.get("glyph") or m.get("icon") or "description", "permissions": m["permissions"],
    }
    for key in ("summary", "icon"):
        if not isinstance(e[key], str) or sdk.byte_len(e[key]) > sdk.FIELD_LIMITS[key]:
            raise PublishError(f"manifest.json: {key} must be text of at most {sdk.FIELD_LIMITS[key]} bytes")
    if "hue" in m:
        if type(m["hue"]) is not int or not -1 <= m["hue"] <= 359:
            raise PublishError("manifest.json: hue must be -1..359")
        e["hue"] = m["hue"]
    if "color" in m:
        if not isinstance(m["color"], str) or len(m["color"]) > 11:
            raise PublishError("manifest.json: color must be a name")
        e["color"] = m["color"]
    return e


def packed_manifest(m: dict) -> bytes:
    """The manifest that goes into the package: written new, flat, only the known
    fields. The device's small reader and Python can't disagree about this one."""
    raw = json.dumps(shown(m), ensure_ascii=False).encode()
    if len(raw) > sdk.MANIFEST_MAX_BYTES:
        raise PublishError(f"manifest.json needs {len(raw)} bytes, the limit is {sdk.MANIFEST_MAX_BYTES}")
    return raw


def refuse_links(folder: Path) -> None:
    """Anywhere, also in folders that are not packed: a link in store/ would publish
    whatever file on this computer it points to."""
    for path in (folder, *folder.rglob("*")):
        if path.is_symlink():
            raise PublishError(f"{path.name} is a link; an app folder holds plain files only")


def package_files(folder: Path) -> list[Path]:
    files = []
    for path in sorted(folder.rglob("*")):
        rel = path.relative_to(folder)
        # store/ describes the app to the shop, data/ belongs to the user
        if rel.parts[0] in ("store", "data") or any(p.startswith(".") for p in rel.parts):
            continue
        if path.is_dir():
            continue
        name = rel.as_posix()
        if len(rel.parts) > MAX_DEPTH + 1 or len(name) > MAX_PATH:
            raise PublishError(f"{name}: path too long or too deep")
        if not all(PART.fullmatch(p) and p[-1] not in ". " for p in rel.parts):
            raise PublishError(f"{name}: use only letters, digits, space, dot, - and _")
        files.append(path)
    if len(files) > MAX_FILES:
        raise PublishError(f"{len(files)} files, the limit is {MAX_FILES}")
    lower = [f.relative_to(folder).as_posix().lower() for f in files]
    if len(set(lower)) != len(lower):
        raise PublishError("two file names differ only in upper and lower case; SD cards cannot hold both")
    return files


def make_package(folder: Path) -> tuple[bytes, dict, int, int]:
    """(package bytes, manifest, unpacked size, file count). Same input, same bytes."""
    refuse_links(folder)
    manifest = read_manifest(folder)
    packed = packed_manifest(manifest)
    files = package_files(folder)
    names = [p.relative_to(folder).as_posix() for p in files]
    if "manifest.json" not in names:
        raise PublishError("the file must be called manifest.json, in lower case")
    if manifest["entry"] not in names:
        raise PublishError(f"entry {manifest['entry']} is not one of the packed files")
    out = io.BytesIO()
    unpacked = 0
    with tarfile.open(fileobj=out, mode="w", format=tarfile.USTAR_FORMAT) as tar:
        # manifest first: `tar xO` or a quick look finds it at once
        for path in sorted(files, key=lambda p: (p.name != "manifest.json" or p.parent != folder, p)):
            name = path.relative_to(folder).as_posix()
            data = packed if name == "manifest.json" else path.read_bytes()
            info = tarfile.TarInfo(name)
            info.size, info.mode = len(data), 0o644
            tar.addfile(info, io.BytesIO(data))
            unpacked += len(data)
            used = tar.offset
    # tarfile pads to 10 KB; two empty blocks are all a tar needs
    raw = out.getvalue()[:used] + b"\0" * 1024
    if len(raw) > MAX_PACKAGE:
        raise PublishError(f"package is {len(raw)} bytes, the limit is {MAX_PACKAGE}")
    return raw, manifest, unpacked, len(files)


def cmd_pack(args) -> None:
    raw, m, unpacked, files = make_package(args.app)
    out = args.output or Path(f"{m['id']}-{m['version']}.lzapp")
    out.write_bytes(raw)
    print(f"{out}: {m['name']} {m['version']}, {files} files, {len(raw)} bytes, sha256 {hashlib.sha256(raw).hexdigest()}")


# ---- the site

def png_size(path: Path) -> tuple[int, int]:
    head = path.read_bytes()[:24]
    if head[:8] != b"\x89PNG\r\n\x1a\n":
        raise PublishError(f"{path.name} is not a PNG picture")
    return struct.unpack(">II", head[16:24])


def catalog_entry(folder: Path, site: Path) -> dict:
    raw, m, unpacked, files = make_package(folder)
    digest = hashlib.sha256(raw).hexdigest()
    store = folder / "store"
    listing = {}
    if (store / "listing.json").is_file():
        listing = json.loads((store / "listing.json").read_text(encoding="utf-8"))
    e = shown(m)
    description = listing.get("description") or e["summary"]
    if len(description.encode()) > MAX_DESCRIPTION:
        raise PublishError(f"description is longer than {MAX_DESCRIPTION} bytes")

    # the hash is in the name: a file never changes, so hosts may cache it for good
    name = f"packages/{m['id']}-{m['version']}-{digest[:8]}.lzapp"
    (site / "packages").mkdir(parents=True, exist_ok=True)
    (site / name).write_bytes(raw)
    e.update({"description": description, "url": name, "sha256": digest,
              "bytes": len(raw), "unpacked": unpacked, "files": files})
    # pictures are for a web page or a later version; the device draws icon + colour
    if (store / "icon.png").is_file():
        png_size(store / "icon.png")
        (site / "icons").mkdir(exist_ok=True)
        shutil.copyfile(store / "icon.png", site / "icons" / f"{m['id']}.png")
        e["icon_url"] = f"icons/{m['id']}.png"
    shots = []
    for i, shot in enumerate(sorted(store.glob("screenshot*.png")), 1):
        w, h = png_size(shot)
        (site / "screenshots").mkdir(exist_ok=True)
        rel = f"screenshots/{m['id']}-{i}.png"
        shutil.copyfile(shot, site / rel)
        shots.append({"url": rel, "width": w, "height": h})
    if shots:
        e["screenshots"] = shots
    return e


def sign_catalog(seed: bytes, catalog: dict) -> bytes:
    body = json.dumps(catalog, ensure_ascii=False, separators=(",", ":")).encode()
    out = MAGIC + sign(seed, body).hex().encode() + b"\n" + body
    if len(out) > MAX_CATALOG:
        raise PublishError(f"the catalog is {len(out)} bytes, the limit is {MAX_CATALOG}")
    return out


def open_catalog(pub: bytes, raw: bytes) -> dict:
    head = len(MAGIC)
    if raw[:head] != MAGIC or raw[head + 128 : head + 129] != b"\n":
        raise PublishError("not a signed catalog")
    try:
        sig = bytes.fromhex(raw[head : head + 128].decode("ascii"))
    except ValueError as exc:
        raise PublishError("bad signature") from exc
    body = raw[head + 129 :]
    if not verify(pub, body, sig):
        raise PublishError("bad signature")
    return json.loads(body)


def cmd_build(args) -> None:
    seed = load_key(args.key.expanduser())
    site: Path = args.site
    site.mkdir(parents=True, exist_ok=True)
    folders = [p for p in sorted(args.apps.iterdir()) if p.is_dir() and not p.name.startswith(".")]
    if not folders:
        raise PublishError(f"no app folders in {args.apps}")
    if len(folders) > MAX_APPS:
        raise PublishError(f"{len(folders)} apps, the limit is {MAX_APPS}")

    old = {}
    serial = int(time.time())
    if (site / "index.json").is_file():
        index = json.loads((site / "index.json").read_text(encoding="utf-8"))
        old = {a["id"]: a for a in index.get("apps", [])}
        serial = max(serial, index.get("serial", 0) + 1)
    apps, seen = [], set()
    for folder in folders:
        try:
            e = catalog_entry(folder, site)
            if e["id"] in seen:
                raise PublishError(f"id {e['id']} is used twice")
            prev = old.get(e["id"])
            if prev and prev["version"] == e["version"] and prev["sha256"] != e["sha256"]:
                raise PublishError(f"changed, but still version {e['version']}. Raise it in manifest.json, "
                                   "or devices will not offer the update")
        except PublishError as exc:
            raise PublishError(f"{folder.name}: {exc}") from exc
        seen.add(e["id"])
        apps.append(e)
        print(f"  {e['name']} {e['version']}  {e['bytes']} bytes")
    catalog = {
        "schema": SCHEMA,
        # devices refuse a lower number than they have seen: nobody can serve an old list again
        "serial": serial,
        "generated_at": datetime.datetime.fromtimestamp(serial, datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "apps": sorted(apps, key=lambda a: a["name"].lower()),
    }
    (site / CATALOG).write_bytes(sign_catalog(seed, catalog))
    (site / "index.json").write_text(json.dumps(catalog, indent=1, ensure_ascii=False) + "\n", encoding="utf-8")
    print(f"{len(apps)} apps in {site}. Upload everything in it; upload {CATALOG} last.")


def cmd_check(args) -> None:
    pub = bytes.fromhex(args.pubkey) if args.pubkey else public_key(load_key(args.key.expanduser()))
    catalog = open_catalog(pub, (args.site / CATALOG).read_bytes())
    for a in catalog["apps"]:
        raw = (args.site / a["url"]).read_bytes()
        if len(raw) != a["bytes"] or hashlib.sha256(raw).hexdigest() != a["sha256"]:
            raise PublishError(f"{a['url']} does not match the catalog")
        with tarfile.open(fileobj=io.BytesIO(raw)) as tar:
            packed = tar.extractfile("manifest.json").read()
        m = json.loads(packed)
        if packed != packed_manifest(m):
            raise PublishError(f"{a['url']} holds a manifest this tool did not write")
        said = shown(m)
        for key in (*said, "hue", "color", "glyph"):
            if a.get(key) != said.get(key):
                raise PublishError(f"{a['url']} holds {key} {said.get(key)!r}, the catalog says {a.get(key)!r}")
    print(f"ok: {len(catalog['apps'])} apps, serial {catalog['serial']}")


# ---- test server

def make_handler(site: Path, faults: dict | None = None):
    """Static files with Range support. `faults` maps a path suffix to a function
    (handler, data, start) that answers in a broken way (tests/test_appstore.py)."""

    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"
        quiet = False

        def do_GET(self):
            root = site.resolve()
            path = (root / self.path.split("?")[0].lstrip("/")).resolve()
            if root not in path.parents or not path.is_file():
                self.send_error(404)
                return
            data = path.read_bytes()
            m = re.fullmatch(r"bytes=(\d+)-", self.headers.get("Range", ""))
            start = int(m.group(1)) if m else 0
            for suffix, fault in (faults or {}).items():
                if self.path.endswith(suffix):
                    fault(self, data, start)
                    return
            if start >= len(data) and start:
                self.send_response(416)
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            self.reply(data, start)

        def reply(self, data, start=0, length=None):
            self.send_response(206 if start else 200)
            if start:
                self.send_header("Content-Range", f"bytes {start}-{len(data) - 1}/{len(data)}")
            self.send_header("Content-Length", str(len(data) - start if length is None else length))
            self.end_headers()
            self.wfile.write(data[start:])

        def log_message(self, fmt, *a):
            if not self.quiet:
                super().log_message(fmt, *a)

    return Handler


def cmd_serve(args) -> None:
    host = "0.0.0.0" if args.lan else "127.0.0.1"
    server = http.server.ThreadingHTTPServer((host, args.port), make_handler(args.site))
    print(f"serving {args.site} at http://{host}:{args.port}/{CATALOG}  (Ctrl+C stops)")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    def add(name, fn, key=False):
        p = sub.add_parser(name)
        p.set_defaults(fn=fn)
        if key:
            p.add_argument("--key", type=Path, default=DEFAULT_KEY, help=f"signing key (default {DEFAULT_KEY})")
        return p

    add("keygen", cmd_keygen, key=True)
    add("configure", cmd_configure, key=True).add_argument("--url", help="https address of the site")
    p = add("pack", cmd_pack)
    p.add_argument("app", type=Path)
    p.add_argument("-o", "--output", type=Path)
    p = add("build", cmd_build, key=True)
    p.add_argument("apps", type=Path)
    p.add_argument("site", type=Path)
    p = add("check", cmd_check, key=True)
    p.add_argument("site", type=Path)
    p.add_argument("--pubkey", help="public key in hex, instead of the key file")
    p = add("serve", cmd_serve)
    p.add_argument("site", type=Path)
    p.add_argument("--port", type=int, default=8080)
    p.add_argument("--lan", action="store_true", help="let a T-Deck on your Wi-Fi reach it")
    args = ap.parse_args()
    try:
        args.fn(args)
    except (PublishError, OSError, KeyError, ValueError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
