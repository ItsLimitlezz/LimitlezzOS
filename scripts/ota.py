#!/usr/bin/env python3
"""Publish LimitlezzOS updates that a T-Deck installs over Wi-Fi.

  keygen                      make the firmware key (once, kept outside the repo)
  configure                   put its public half into the firmware
  sign FIRMWARE --tag v0.8    make the signed manifest for a built firmware.bin
  verify [FILE or address]    check a manifest the way the device does

Step by step: docs/tdeck-ota-manifest.md. Needs only Python 3.9 or newer.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import secrets
import sys
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import appstore  # noqa: E402  (Ed25519 and the rules for key files live there)
from appstore import PublishError  # noqa: E402

REPO = appstore.REPO
KEY_HEADER = REPO / "src" / "services" / "ota_key.h"
DEFAULT_KEY = Path.home() / ".config" / "limitlezz" / "firmware.key"
MANIFEST = REPO / "ota" / "tdeck.lzfw"
RELEASES = "https://github.com/ItsLimitlezz/LimitlezzOS/releases/download"

SCHEMA = "limitlezz.ota_manifest.v1"
MAGIC = b"LZFW1\n"
BOARD = "tdeck"

# the device refuses more than this (src/services/ota.h, mesh.h, partitions.csv)
SLOT = 0x500000
MAX_JSON = 2048
MAX_URL = 127
MAX_NOTES = 320
MAX_CHANNEL = 15

VERSION = re.compile(r"\d{1,4}(\.\d{1,4}){0,2}")
NAME = re.compile(rb"LimitlezzOS ([A-Za-z]+) (\d{1,4}(?:\.\d{1,4}){0,2})\0")
BUILD = re.compile(rb"LZBUILD:([a-z:-]+)\0")
RELEASED = b"tdeck:meshcore"
KEYS = re.compile(r'(#define LZ_OTA_KEYS +)"([^"]*)"')
NO_KEY = "0" * 64


def cmd_keygen(args) -> None:
    path: Path = args.key.expanduser()
    if appstore.in_git_repo(path):
        raise PublishError(f"{path} is inside a git repository. Keep the private key out of it")
    if path.exists():
        raise PublishError(f"{path} exists already. Without it, no device that knows it gets another update")
    path.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    seed = secrets.token_bytes(32)
    with os.fdopen(fd, "w") as f:
        f.write(seed.hex() + "\n")
    print(f"private key: {path}")
    print("  Make two copies now, on things that are not this computer, and never share it.")
    print("  Lost: nobody can be updated over Wi-Fi any more, only over USB.")
    print("  Stolen: somebody else can put their own firmware on every device.")
    print(f"public key:  {appstore.public_key(seed).hex()}")


def cmd_configure(args) -> None:
    pub = appstore.public_key(appstore.load_key(args.key.expanduser())).hex()
    text = KEY_HEADER.read_text()
    found = KEYS.search(text)
    if not found:
        raise PublishError(f"cannot find LZ_OTA_KEYS in {KEY_HEADER}")
    old = [k for k in found.group(2).split() if k not in (pub, NO_KEY)]
    KEY_HEADER.write_text(KEYS.sub(lambda m: f'{m.group(1)}"{" ".join([pub, *old])}"', text, count=1))
    print(f"updated {KEY_HEADER}. It counts for firmware that is built from now on.")
    if old:
        print("The old key still counts too. Take it out when no device needs it any more.")


# ---- the manifest

def look_at_image(data: bytes) -> tuple[str, str]:
    """channel and version of a firmware.bin, after the checks that the device and its bootloader make"""
    if len(data) > SLOT:
        raise PublishError(f"the firmware has {len(data)} bytes, a slot only {SLOT}")
    if len(data) < 288 or data[0] != 0xE9 or not 1 <= data[1] <= 16 or data[32:36] != b"\x32\x54\xcd\xab":
        raise PublishError("this is not an application image. Take firmware.bin, not a merged or a bootloader file")
    if data[12:14] != b"\x09\x00":
        raise PublishError("this image is not for the ESP32-S3")
    if data[23] != 1 or hashlib.sha256(data[:-32]).digest() != data[-32:]:
        raise PublishError("the image is damaged: its own SHA-256 is wrong")
    names = set(NAME.findall(data))
    if len(names) != 1:
        raise PublishError("cannot tell which version this is: LZ_OS_VERSION should be like \"LimitlezzOS Beta 0.8\"")
    channel, version = names.pop()
    return channel.decode().lower(), version.decode()


def make(seed: bytes, manifest: dict) -> bytes:
    """signature, newline, magic, JSON. The signature covers the magic too, so that a file
    signed for something else can never pass as an update."""
    body = MAGIC + json.dumps(manifest, ensure_ascii=False, indent=1).encode()
    return appstore.sign(seed, body).hex().encode() + b"\n" + body


def open_manifest(pub: bytes, raw: bytes) -> dict:
    head, _, body = raw.partition(b"\n")
    if not re.fullmatch(rb"[0-9a-f]{128}", head) or not appstore.verify(pub, body, bytes.fromhex(head.decode())):
        raise PublishError("the signature is not by this key")
    if not body.startswith(MAGIC):
        raise PublishError("signed, but not an update")
    if len(body) - len(MAGIC) > MAX_JSON:
        raise PublishError(f"the manifest is larger than {MAX_JSON} bytes")
    m = json.loads(body[len(MAGIC):])
    if m.get("schema") != SCHEMA or m.get("board") != BOARD:
        raise PublishError("wrong schema or board")
    return m


def one_line(text: str) -> str:
    text = " ".join(text.split())
    if not text.isascii() or '"' in text or "\\" in text:
        raise PublishError("notes: only plain English letters and signs, without \" and \\")
    if len(text) > MAX_NOTES:
        raise PublishError(f"notes: {len(text)} characters, at most {MAX_NOTES} fit")
    return text


def cmd_sign(args) -> None:
    seed = appstore.load_key(args.key.expanduser())
    pub = appstore.public_key(seed)
    data = args.firmware.read_bytes()
    channel, version = look_at_image(data)
    if pub.hex().encode() not in data:
        raise PublishError("this firmware does not know your key, so whoever installs it gets no further update. "
                           "Run configure, then build again")
    build = set(BUILD.findall(data))
    if build != {RELEASED} and not args.any_build:
        raise PublishError(f"this is the build {b' '.join(sorted(build)).decode() or '(unknown)'}, but releases are {RELEASED.decode()}: "
                           "take the firmware of `pio run -e tdeck-meshcore`, or everybody loses MeshCore")
    if len(channel) > MAX_CHANNEL:
        raise PublishError(f"channel {channel!r} is too long")
    url = args.url or f"{RELEASES}/{args.tag}/{args.firmware.name}"
    if not url.startswith("https://") and not args.allow_http:
        raise PublishError("the address must start with https://")
    if len(url) > MAX_URL or re.search(r'[^!-~]|["\\]', url):
        raise PublishError(f"the address must be plain and at most {MAX_URL} characters long")
    m = {"schema": SCHEMA, "version": version, "channel": channel, "board": BOARD, "firmware_url": url,
         "sha256": hashlib.sha256(data).hexdigest(), "size": len(data)}
    if args.min_version:
        if not VERSION.fullmatch(args.min_version):
            raise PublishError("--min-version must be numbers like 0.8")
        m["min_version"] = args.min_version
    if args.notes:
        m["notes"] = one_line(args.notes)
    raw = make(seed, m)
    open_manifest(pub, raw)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(raw)
    print(f"{args.output}: {channel} {version}, {len(data)} bytes")
    print(f"First put {args.firmware.name} at {url}")
    print("and only then publish this file: from that moment on, devices find the update.")


def fetch(url: str, most: int) -> bytes:
    with urllib.request.urlopen(urllib.request.Request(url, headers={"User-Agent": "LimitlezzOS"}), timeout=60) as r:
        data = r.read(most + 1)
    if len(data) > most:
        raise PublishError(f"{url} is too large")
    return data


def cmd_verify(args) -> None:
    pub = bytes.fromhex(args.pubkey) if args.pubkey else appstore.public_key(appstore.load_key(args.key.expanduser()))
    raw = fetch(args.manifest, 4096) if re.match(r"https?://", args.manifest) else Path(args.manifest).read_bytes()
    m = open_manifest(pub, raw)
    print(json.dumps(m, indent=1))
    if args.firmware:
        data = args.firmware.read_bytes()
    elif args.online:
        data = fetch(m["firmware_url"], SLOT)
    else:
        print("ok: genuine. The firmware itself was not looked at (--firmware FILE or --online)")
        return
    if len(data) != m["size"] or hashlib.sha256(data).hexdigest() != m["sha256"]:
        raise PublishError("the firmware is not the one that was signed")
    if look_at_image(data) != (m["channel"], m["version"]):
        raise PublishError("the firmware has another version than the manifest says")
    print("ok: genuine, and the firmware is the one that was signed")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    def add(name, fn):
        p = sub.add_parser(name)
        p.set_defaults(fn=fn)
        p.add_argument("--key", type=Path, default=DEFAULT_KEY, help=f"firmware key (default {DEFAULT_KEY})")
        return p

    add("keygen", cmd_keygen)
    add("configure", cmd_configure)
    p = add("sign", cmd_sign)
    p.add_argument("firmware", type=Path)
    where = p.add_mutually_exclusive_group(required=True)
    where.add_argument("--tag", help="the GitHub release that the firmware is attached to")
    where.add_argument("--url", help="any other address of it")
    p.add_argument("--notes", help=f"what is new, at most {MAX_NOTES} characters")
    p.add_argument("--min-version", help="the oldest version that can take this update")
    p.add_argument("--any-build", action="store_true", help="also another build than tdeck-meshcore, which releases are")
    p.add_argument("--allow-http", action="store_true", help="for a test with a server at home")
    p.add_argument("-o", "--output", type=Path, default=MANIFEST)
    p = add("verify", cmd_verify)
    p.add_argument("manifest", nargs="?", default=str(MANIFEST))
    p.add_argument("--pubkey", help="public key in hex, instead of the key file")
    p.add_argument("--firmware", type=Path)
    p.add_argument("--online", action="store_true", help="download the firmware from its address")
    args = ap.parse_args()
    try:
        args.fn(args)
    except (PublishError, OSError, ValueError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
