#!/usr/bin/env python3
"""
Copies the T-Deck's SD card to this computer over USB. The card is only read, and
it goes through the running mirror (scripts/tdeck_mirror.py), so its page stays open
and the T-Deck can be used meanwhile: the copy waits until nobody does.

    python3 scripts/tdeck_backup.py                      # a new folder in ~/T-Deck-Backups
    python3 scripts/tdeck_backup.py --continue <backup>  # goes on with an -INCOMPLETE one
    ... --continue <backup> --patient                    # waits when the T-Deck is unplugged
    python3 scripts/tdeck_backup.py --compare <backup>   # is all of it still on the card?
    ... --compare <backup> --without maps                # leaves a large folder out

A backup holds private messages and keys: only you can open its folder. It ends with
-INCOMPLETE until every file is there; manifest.json then says what is missing.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import struct
import sys
import time
import zlib
from datetime import datetime, timezone
from pathlib import Path

import tdeck_mirror as tm

BLOCKS = 16                   # 64 KB with each request, about half a second
# seconds without any progress until this one file is given up, or everything
FILE_S = {"bad path": 0, "it is gone": 0, "cannot be read": 5, "damaged on the way": 20}
CARD_S = {"no card": 20, "": 120}
PATIENT_S = 86400             # --patient: for the T-Deck to come back
QUIET_S = 10                  # its screen has shown nothing new for so long: nobody is using it
SEVEN = ["{:07b}".format(i & 127) for i in range(256)]
LEFT_OVER = re.compile(r"(.*/)?([^/]*\.tmp|[^/]*\.bad\d*|\.previous-[^/]*|\.install-[^/]*)(/.*)?")
SENDING = 1                   # status of a message, src/services/mesh.h
DATED = 978307200             # 2001: files saved before the clock was set are older, and all look alike


class Trouble(Exception):
    """The card cannot be reached any more."""


class Unreadable(Trouble):
    """This file or folder cannot be read, others may."""


def unpack(packed: bytes, n: int) -> bytes:
    """n bytes from the 7 bits that each byte of a line carries."""
    return int("".join([SEVEN[b] for b in packed])[:8 * n] or "0", 2).to_bytes(n, "big")


class Card:
    """The SD card, read through the running mirror. Whatever fails is tried again."""

    def __init__(self, src: str, http_port: int):
        self.src, self.http, self.said = src, http_port, ""
        self.worked = self.told = time.monotonic()
        self.got, self.total = 0, 0
        self.limits, self.shows, self.used = dict(CARD_S), None, 0.0

    def _give_way(self):
        """Reading the card makes lists move badly, so it waits while somebody uses the T-Deck."""
        while True:
            try:
                state = tm.ask("/status", self.http)[1]["screens"][self.src]["state"] or {}
            except (OSError, TypeError, KeyError):
                return                         # the request that follows says what is wrong
            now = time.monotonic()
            if state != self.shows:
                self.shows, self.used = state, now
            if state.get("asleep", True) or now - self.used >= QUIET_S:
                return
            self.worked = now                  # nothing is wrong
            self._say("the T-Deck is being used")
            time.sleep(0.5)

    def _say(self, why: str):
        if why != self.said:
            print("  waiting: %s" % why, flush=True)
            self.said = why

    def _ask(self, what: str) -> list:
        """The answer as [(letter, rest)]. The last one is ("e", why) if it did not work."""
        self._give_way()
        try:
            res = tm.ask("/sd", self.http, {"src": self.src, "what": what}, timeout=60)
        except OSError as e:
            return [("e", str(e).encode())]
        if not res or res[0] != 200:
            return [("e", b"the mirror is not running" if not res else b"bad path" if res[0] == 400 else res[1])]
        lines = [(chr(ln[0]), ln[2:]) for ln in res[1].split(b"\n") if ln]
        return lines if lines and lines[-1][0] in "ze" else lines + [("e", b"the T-Deck does not answer")]

    def _again(self, why: str):
        """Nothing new came: wait for the next try, or give up."""
        waited = time.monotonic() - self.worked
        if waited >= FILE_S.get(why, self.limits.get(why, self.limits[""])):
            raise (Unreadable if why in FILE_S else Trouble)(why)
        if waited > 1:
            self._say(why)
        time.sleep(0.3)

    def _folder(self, path: str) -> list:
        self.worked = time.monotonic()
        while True:
            got = self._ask("ls " + path)
            if got[0] == ("s", b"0 0 " + path.encode()) and got[-1] == ("z", b"%d 0" % (len(got) - 2)):
                return [(kind, *rest.split(b" ", 2)) for kind, rest in got[1:-1]]
            self._again(got[-1][1].decode() if got[-1][0] == "e" else "damaged on the way")

    def listing(self, without=()) -> dict:
        """{path: (size, date)} of every file, hidden ones too. A folder that cannot be read
        is in it as "path/": nothing copies that, so the backup is not taken for complete."""
        files, folders = {}, [""]
        while folders:
            base = folders.pop()
            try:
                inside = self._folder(base)
            except Unreadable:
                if not base:
                    raise
                files[base + "/"] = (-1, 0)
                continue
            for kind, size, date, name in inside:
                path = (base + "/" if base else "") + name.decode("utf-8", "replace")
                if kind == "d":
                    if path not in without:
                        folders.append(path)
                else:
                    files[path] = (int(size), int(date))
        return files

    def file(self, path: str) -> tuple:
        """The content and (size, date). Starts again when the file changes meanwhile."""
        data, was, starts, self.worked = bytearray(), None, 0, time.monotonic()
        while True:
            had, why = len(data), "damaged on the way"
            try:
                for kind, rest in self._ask("get %d %d %s" % (had, BLOCKS, path)):
                    if kind == "s":
                        size, date, name = rest.split(b" ", 2)
                        if name != path.encode():
                            break
                        if (int(size), int(date)) != was:
                            data, was, starts = bytearray(), (int(size), int(date)), starts + 1
                    elif kind == "b":
                        at, n, crc, packed = rest.split(b" ", 3)
                        piece = unpack(packed, int(n))
                        if int(at) != len(data) or zlib.crc32(piece) != int(crc, 16):
                            break
                        data += piece
                    elif kind == "z" and tuple(int(v) for v in rest.split()) != was:
                        data, was = bytearray(), None
                    elif kind == "z" and len(data) == was[0]:
                        self.got += len(data)
                        return bytes(data), was
                    elif kind == "e":
                        why = rest.decode()
            except ValueError:
                pass                           # a torn line
            if starts > 20 or (was and was[0] < 0):
                raise Unreadable("it keeps changing" if starts > 20 else "larger than 2 GB")
            if len(data) <= had:
                self._again(why)
                continue
            self.worked = time.monotonic()
            if self.worked - self.told > 10:
                self.told = self.worked
                print("  %.1f of %.1f MB" % ((self.got + len(data)) / 1e6, self.total / 1e6), flush=True)


def local(folder: Path, path: str) -> Path:
    """Where the backup keeps a file, never outside of it."""
    parts = path.split("/")
    if any(p in ("", ".", "..") for p in parts):
        raise Unreadable("bad path")
    return folder.joinpath("sd", *parts)


def there(folder: Path, now: dict) -> list:
    """What an unfinished backup already has. Only a file that was copied to its end has the
    size and the date of the one on the card."""
    have = []
    for path, was in now.items():
        try:
            st = local(folder, path).stat()
        except (Unreadable, OSError):
            continue
        if was[1] > DATED and (st.st_size, int(st.st_mtime)) == was:
            have.append(path)
    return have


def backup(card: Card, to: Path, begun: Path = None) -> int:
    if begun:
        begun = begun.expanduser().resolve()
        if not begun.name.endswith("-INCOMPLETE") or not (begun / "sd").is_dir():
            raise Trouble("%s is not an unfinished backup" % begun)
    to = begun.parent if begun else to.expanduser().resolve()
    if any((d / ".git").exists() for d in (to, *to.parents)):
        raise Trouble("%s is inside a repository: private messages and keys do not belong there" % to)
    now = card.listing()
    card.total = sum(max(0, size) for size, _date in now.values())
    print("%d files, %.1f MB on the card" % (len(now), card.total / 1e6), flush=True)
    start, saved, seen, failed, stopped = time.monotonic(), {}, {}, {}, ""

    def keep(path: str, data: bytes, was: tuple):
        seen[path] = was
        saved[path] = {"path": path, "size": len(data), "sha256": hashlib.sha256(data).hexdigest(),
                       "date": datetime.fromtimestamp(was[1], timezone.utc).isoformat()}
    if begun:
        folder, name = begun, begun.name[:-len("-INCOMPLETE")]
        for path in there(folder, now):
            keep(path, local(folder, path).read_bytes(), now[path])
            card.total -= now[path][0]
        print("%d of them are there already, %.1f MB to go" % (len(seen), card.total / 1e6), flush=True)
    else:
        to.mkdir(mode=0o700, parents=True, exist_ok=True)
        name = datetime.now().strftime("%Y-%m-%d_%H%M%S")
        folder = to / (name + "-INCOMPLETE")
        folder.mkdir(mode=0o700)               # fails if it exists
    try:
        for turn in range(5):
            if turn:
                now = card.listing()
            todo = [p for p in sorted(now) if seen.get(p) != now[p]]
            if turn and todo:
                print("%d files are new or changed meanwhile, or failed" % len(todo), flush=True)
            for path in todo:
                try:
                    target = local(folder, path)
                    data, was = card.file(path)
                except Unreadable as e:
                    failed[path] = ("only an older copy, " if path in saved else "") + str(e)
                    continue
                failed.pop(path, None)
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(data)
                os.utime(target, (max(0, was[1]),) * 2)
                keep(path, data, was)
            if not todo:
                break
    except (Trouble, OSError, KeyboardInterrupt) as e:
        stopped = str(e) or "stopped by you"
    missing = {p: failed.get(p, "not reached") for p in sorted(now) if p not in saved or p in failed}
    complete = not stopped and not missing and not (to / name).exists()
    (folder / "manifest.json").write_text(json.dumps(
        {"complete": complete, "stopped": stopped, "missing": missing, "files": [saved[p] for p in sorted(saved)]},
        indent=1, ensure_ascii=False), "utf-8")
    if complete:
        folder = folder.rename(to / name)
    for path, why in missing.items():
        print("NOT COPIED: %s (%s)" % (path, why))
    print("%s: %d files, %.1f MB, %d KB/s\n%s" % (
        "complete" if complete else "INCOMPLETE" + (", " + stopped if stopped else ""),
        len(saved), card.got / 1e6, card.got / 1e3 / (time.monotonic() - start), folder))
    return 0 if complete else 1


# ---------------------------------------------------------------- is it still there?

def log_change(old: bytes, new: bytes):
    """Where a chat's log is not the old one with more at its end, None if it is. Only the
    result of a message that was still being sent may be another one (up to 7 bytes)."""
    at = 0
    while at < len(old):
        own, _time, n = struct.unpack("<BIH", old[at:at + 7].ljust(7, b"\0"))
        extra = 7 if n >> 14 == 3 else 5 if n >> 15 else 0
        free = at + 7 + (extra if own and old[at + 7:at + 8] == bytes([SENDING]) else 0)
        end = min(at + 7 + extra + (n & 0x3FFF), len(old))
        if old[at:at + 7] != new[at:min(at + 7, end)] or old[free:end] != new[free:end] or len(new) < end:
            return at
        at = end
    return None


def chats(data: bytes) -> set:
    return {tuple(ln.split(b"|")[:2]) for ln in data.splitlines() if ln.count(b"|") > 7}


def contacts(data: bytes) -> set:
    nodes = [ln.split(b"|")[ln.startswith(b"v2|"):] for ln in data.splitlines()]
    return {tuple(n[:3]) for n in nodes if len(n) > 6 and n[6] not in (b"", b"0")}


def verdict(path: str, old: bytes, new: bytes) -> str:
    """"" is fine. Words in capitals mean that data of the user may be lost."""
    base, _, name = path.partition("/")
    if old == new or path == "limitlezz/.probe":
        return ""
    if base == "limitlezz" and re.fullmatch(r"m_[^/]*\.log", name):
        at = log_change(old, new)
        return "longer, the old part is there" if at is None else "DIFFERENT from byte %d" % at
    if base == "limitlezz" and name in ("threads.idx", "nodes.db"):
        kind, read = ("CHATS", chats) if name == "threads.idx" else ("CONTACTS", contacts)
        lost = len(read(old) - read(new))
        return "%d %s MISSING" % (lost, kind) if lost else "changed, all %s are there" % kind.lower()
    return "DIFFERENT"


def compare(card: Card, folder: Path, without=()) -> int:
    manifest = json.loads((folder / "manifest.json").read_text("utf-8"))
    old = {f["path"]: f for f in manifest["files"] if not f["path"].startswith(tuple(w + "/" for w in without))}
    now = card.listing(without)
    card.total = sum(f["size"] for p, f in old.items() if p in now)
    print("comparing %d files, %.1f MB, with %s" % (len(old), card.total / 1e6, folder), flush=True)
    same = lost = 0
    for path in sorted(old.keys() | now.keys()):
        size, what = now.get(path, ("-", 0))[0], ""
        if path not in old:
            what = "CANNOT BE READ" if path.endswith("/") else "new"
        else:
            was = local(folder, path).read_bytes()
            if hashlib.sha256(was).hexdigest() != old[path]["sha256"]:
                what = "DAMAGED IN THE BACKUP"
            elif path not in now:
                what = "MISSING"
            else:
                try:
                    data, (size, _date) = card.file(path)
                    what = verdict(path, was, data)
                except Unreadable as e:
                    what = "CANNOT BE READ (%s)" % e
        same += not what
        if LEFT_OVER.fullmatch(path):
            what = "left over from an interrupted save: " + (what.lower() or "the same")
        if what:
            print("  %-32s %9s -> %-9s %s" % (what, old[path]["size"] if path in old else "-", size, path))
        lost += what != what.lower()
    if not manifest["complete"]:
        print("the backup itself is INCOMPLETE")
    if without:
        print("not looked at: %s" % ", ".join(without))
    print("the same: %d files\n%s" % (same, "LOOK AT the %d lines with CAPITALS" % lost if lost else
                                     "everything from the backup is on the card"))
    return 1 if lost or not manifest["complete"] else 0


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--compare", type=Path, metavar="BACKUP", help="read the card again, compare it with this folder")
    ap.add_argument("--continue", type=Path, metavar="BACKUP", dest="begun", help="go on with this unfinished folder")
    ap.add_argument("--patient", action="store_true",
                    help="wait up to a day for a T-Deck that is unplugged or switched off, not 2 minutes")
    ap.add_argument("--without", action="append", default=[], metavar="FOLDER", help="with --compare: do not look at this folder")
    ap.add_argument("--to", type=Path, default=Path("~/T-Deck-Backups"),
                    help="where the new folder goes (default: %(default)s)")
    ap.add_argument("--http", type=int, default=tm.HTTP_PORT, help="web port of the mirror (default: %(default)s)")
    ap.add_argument("--sim", action="store_true", help="the simulator's card instead, to try this out")
    a = ap.parse_args(argv)
    if a.compare and a.begun:
        ap.error("--continue and --compare are two different things")
    if a.without and not a.compare:
        ap.error("a backup is of everything, --without is for --compare")
    os.umask(0o077)
    try:
        st = tm.ask("/status", a.http)
        if not st:
            raise Trouble("no mirror is running, start it: python3 scripts/tdeck_mirror.py")
        if "card" not in st[1]:
            raise Trouble("the running mirror is an older one. Stop it and start it again, its page stays")
        card = Card("sim" if a.sim else "tdeck", a.http)
        if card.src not in st[1]["screens"]:
            raise Trouble("the running mirror does not show this device")
        if a.patient:
            card.limits[""] = PATIENT_S
        return compare(card, a.compare, [w.strip("/") for w in a.without]) if a.compare else backup(card, a.to, a.begun)
    except (Trouble, OSError, KeyboardInterrupt) as e:
        print("stopped: %s" % (e or "by you"))
        return 1


if __name__ == "__main__":
    sys.exit(main())
