#!/usr/bin/env python3
"""
Build the firmware and flash it to a LilyGO T-Deck, without disturbing the mirror page.

    python3 scripts/tdeck_flash.py                 # env tdeck-meshcore
    python3 scripts/tdeck_flash.py --env tdeck
    python3 scripts/tdeck_flash.py --no-build      # flash what was built last
    python3 scripts/tdeck_flash.py --dry-run       # show the commands, touch nothing

A running tdeck_mirror.py lets go of the serial port for the flash and takes it back;
if none runs, one is started (without opening a browser tab). Settings, messages and
apps on the T-Deck are kept: only the bootloader, the partition table, the boot choice
and the first app slot are written.

Needs Python 3.8+, PlatformIO and pyserial.
"""
from __future__ import annotations

import argparse
import os
import re
import shutil
import struct
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from tdeck_mirror import (HTTP_PORT, ROOT, UPDATING, Borrow, OldMirror, PortTaken, SerialLink,  # noqa: E402
                          ask)

ESPRESSIF = 0x303A
LEASE_S = 300              # longer than a flash: esptool goes on if only this script is killed
BOOT_S = 25
APP0 = 0x10000
DOWNLOAD_HELP = """
The firmware is on the T-Deck, but it is WAITING FOR DOWNLOAD instead of starting.
  1. Switch the T-Deck off.
  2. Unplug the USB cable.
  3. Switch it on again WITHOUT touching the trackball (pressed at power-on, it
     selects this mode), then plug the cable back in."""


class FlashError(Exception):
    pass


def core_dir() -> Path:
    return Path(os.environ.get("PLATFORMIO_CORE_DIR") or Path.home() / ".platformio")


def pio_python(pio: str) -> str:
    """The Python that PlatformIO runs in: it has everything esptool needs."""
    try:
        with open(pio, "rb") as f:
            first = f.readline(300).decode("utf-8", "replace")
    except OSError:
        first = ""
    if first.startswith("#!") and " " not in first.strip() and Path(first[2:].strip()).exists():
        return first[2:].strip()
    for p in ("penv/bin/python", "penv/Scripts/python.exe"):
        if (core_dir() / p).exists():
            return str(core_dir() / p)
    return sys.executable


def find_port(ports) -> str:
    found = [p.device for p in ports if p.vid == ESPRESSIF]
    if not found:
        raise FlashError("no T-Deck found on USB (Espressif, 303A). Plug it in and switch it on, or use --port")
    if len(found) > 1:
        raise FlashError("more than one Espressif device: %s. Choose with --port" % ", ".join(found))
    return found[0]


def images(env: str) -> list:
    build = ROOT / ".pio" / "build" / env
    return [(0x0, build / "bootloader.bin"),
            (0x8000, build / "partitions.bin"),
            (0xE000, core_dir() / "packages/framework-arduinoespressif32/tools/partitions/boot_app0.bin"),
            (APP0, build / "firmware.bin")]


def esptool(python: str, port: str, *rest) -> list:
    return [python, str(core_dir() / "packages/tool-esptoolpy/esptool.py"),
            "--chip", "esp32s3", "--port", port, *rest]


def flash_command(python: str, port: str, files) -> list:
    cmd = esptool(python, port, "--baud", "921600", "--before", "default_reset", "--after", "hard_reset",
                  "--no-stub", "write_flash", "--flash_mode", "keep", "--flash_freq", "keep",
                  "--flash_size", "16MB")
    for offset, path in files:
        cmd += ["0x%x" % offset, str(path)]
    return cmd


def partitions(table: bytes) -> list:
    """(name, type, subtype, offset, size) of each partition."""
    out = []
    for i in range(0, len(table) - 31, 32):
        magic, kind, sub, offset, size, name = struct.unpack("<HBBII16s", table[i:i + 28])
        if magic != 0x50AA:
            break
        out.append((name.split(b"\0")[0].decode("ascii", "replace"), kind, sub, offset, size))
    return out


def check_layout(sizes, table: bytes):
    """Refuse to write a byte outside the bootloader, the table, otadata and the app slot.
    sizes: (offset, length) of each image."""
    parts = partitions(table)
    if not any(kind == 0 and offset == APP0 for _n, kind, _s, offset, _z in parts):
        raise FlashError("the partition table has no app at 0x%x" % APP0)
    for start, length in sizes:
        end = start + (length + 0xFFF & ~0xFFF)          # flash is erased in 4 KB pieces
        if start == 0x0:
            fits = end <= 0x8000
        elif start == 0x8000:
            fits = end <= min(p[3] for p in parts)
        else:
            fits = any(offset == start and end <= offset + size and (kind == 0 or (kind, sub) == (1, 0))
                       for _n, kind, sub, offset, size in parts)
        if not fits:
            raise FlashError("the image for 0x%x (%d bytes) does not fit its place; "
                             "it would overwrite other data" % (start, length))


def boot_state(text: str):
    """'running', 'download' or None (cannot tell yet) from what the T-Deck printed."""
    if re.search(r"^(lz> )*debug: ", text, re.M):
        return "running"
    if "waiting for download" in text:
        return "download"                  # or left over from the flash: confirm it
    return None


def listen(port: str, seconds=BOOT_S):
    """After the flash: ask the console until it answers. None = no answer."""
    end, text = time.monotonic() + seconds, ""
    link, asked = SerialLink(None, port), 0.0
    try:
        while time.monotonic() < end:
            try:
                if link.ser is None:
                    link.open()
                if time.monotonic() - asked > 1:
                    asked = time.monotonic()
                    link.write(b"\ndbg\n")
                text = (text + link.read().decode("utf-8", "replace"))[-20000:]
            except Exception:              # pylint: disable=broad-except  # the port vanishes in a restart
                if link.ser is not None:
                    link.close()
                text = ""
                time.sleep(0.5)
                continue
            state = boot_state(text.replace("\r", ""))
            if state:
                return state
    finally:
        if link.ser is not None:
            link.close()
    return None


def in_download_mode(python: str, port: str) -> bool:
    """The chip's own loader answers esptool, LimitlezzOS does not. Resets and writes nothing."""
    try:
        return subprocess.run(esptool(python, port, "--before", "no_reset", "--after", "no_reset", "--no-stub",
                                      "--connect-attempts", "1", "read_mac"),
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=30, check=False
                              ).returncode == 0
    except subprocess.TimeoutExpired:
        return False


def build(pio: str, env: str):
    log = ROOT / ".pio" / ("build-%s.log" % env)
    log.parent.mkdir(exist_ok=True)
    print("building %s ..." % env, flush=True)
    with open(log, "wb") as f:
        code = subprocess.run([pio, "run", "-e", env], cwd=ROOT, stdout=f, stderr=subprocess.STDOUT,
                              check=False).returncode
    lines = log.read_text("utf-8", "replace").splitlines()
    print("\n".join(lines[-6:] if code == 0 else lines[-30:]))
    if code:
        raise FlashError("BUILD FAILED, nothing was flashed. Full output: %s" % log)


def flash(cmd: list):
    print("flashing ...", flush=True)
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False)
    lines = re.split(r"[\r\n]+", p.stdout.decode("utf-8", "replace").strip())
    print("\n".join([x for x in lines if not x.startswith("Writing at")][-8 if p.returncode == 0 else -20:]))
    if p.returncode:
        raise FlashError("FLASH FAILED (esptool exit %d)" % p.returncode)


def start_mirror(http_port: int, port):
    """Leaves a mirror running in the background."""
    log = ROOT / "logs" / "mirror-server.log"
    log.parent.mkdir(exist_ok=True)
    cmd = [sys.executable, "-u", str(ROOT / "scripts" / "tdeck_mirror.py"), "--no-open", "--http", str(http_port)]
    with open(log, "ab") as f:
        subprocess.Popen(cmd + (["--port", port] if port else []), cwd=ROOT, stdin=subprocess.DEVNULL,
                         stdout=f, stderr=f, start_new_session=True)
    for _ in range(40):
        time.sleep(0.25)
        got = ask("/status", http_port)
        if got:
            print("started the mirror: %s" % got[1]["url"])
            return
    print("the mirror did not start, see %s" % log)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--env", default="tdeck-meshcore", help="PlatformIO environment (default: %(default)s)")
    ap.add_argument("--port", help="serial port (default: find the T-Deck)")
    ap.add_argument("--http", type=int, default=HTTP_PORT, help="web port of the mirror (default: %(default)s)")
    ap.add_argument("--no-build", action="store_true", help="flash the last build")
    ap.add_argument("--dry-run", action="store_true", help="only show the commands")
    a = ap.parse_args()
    try:
        from serial.tools import list_ports
    except ImportError:
        print("pip install pyserial")
        return 2
    pio = shutil.which("pio") or shutil.which("platformio") or str(core_dir() / "penv/bin/pio")
    python = pio_python(pio)
    files = images(a.env)
    try:
        if a.dry_run:
            print("%s run -e %s" % (pio, a.env))
            print(" ".join(flash_command(python, a.port or "<port>", files)))
            return 0
        if not a.no_build:
            build(pio, a.env)
        missing = [str(p) for _o, p in files if not p.exists()]
        if missing:
            raise FlashError("missing: %s" % ", ".join(missing))
        check_layout([(o, p.stat().st_size) for o, p in files], files[1][1].read_bytes())
        port = a.port or find_port(list_ports.comports())
        with Borrow("flash", UPDATING, a.http, LEASE_S):
            flash(flash_command(python, port, files))
            print("waiting for the T-Deck to start ...", flush=True)
            state = listen(port)
            if state != "running":
                state = "download" if in_download_mode(python, port) else state and listen(port)
        if not ask("/status", a.http):
            start_mirror(a.http, a.port)
    except (FlashError, OldMirror, PortTaken, OSError) as e:
        print("stopped: %s" % e)
        return 1
    except KeyboardInterrupt:
        print("\nstopped")
        return 1
    if state == "download":
        print(DOWNLOAD_HELP)
        return 3
    print("done, the T-Deck is running" if state == "running" else
          "flashed, but the T-Deck does not answer on the console yet (companion mode, or it is stuck: look at its screen)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
