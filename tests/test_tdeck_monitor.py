#!/usr/bin/env python3
"""Unit tests for scripts/tdeck_monitor.py (stdlib unittest only)."""
import io
import os
import sys
import unittest
from unittest import mock

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "scripts"))
import tdeck_monitor as tm  # noqa: E402


class TestParseLine(unittest.TestCase):
    def test_normal(self):
        self.assertEqual(tm.parse_line("123456 KEY  enter (trackball)"),
                         (123456, "KEY", "enter (trackball)"))
        self.assertEqual(tm.parse_line("42 ERR  heap low (12345 free)"),
                         (42, "ERR", "heap low (12345 free)"))
        self.assertEqual(tm.parse_line("123460 UI   go Messages -> Convo (rebuild 18 ms)"),
                         (123460, "UI", "go Messages -> Convo (rebuild 18 ms)"))

    def test_prompt_prefix(self):
        self.assertEqual(tm.parse_line("lz> 123456 KEY  enter (trackball)"),
                         (123456, "KEY", "enter (trackball)"))

    def test_repeated_prompt_prefix(self):
        self.assertEqual(tm.parse_line("lz> lz> lz> 42 ERR  heap low"),
                         (42, "ERR", "heap low"))

    def test_prompt_only_line(self):
        self.assertEqual(tm.parse_line("lz> "), (None, None, ""))
        self.assertEqual(tm.parse_line("lz> lz> "), (None, None, ""))

    def test_no_timestamp(self):
        self.assertEqual(tm.parse_line("no timestamp here"),
                         (None, None, "no timestamp here"))

    def test_empty(self):
        self.assertEqual(tm.parse_line(""), (None, None, ""))
        self.assertEqual(tm.parse_line("\r\n"), (None, None, ""))

    def test_crlf_stripped(self):
        self.assertEqual(tm.parse_line("123456 KEY  enter\r\n"),
                         (123456, "KEY", "enter"))


class TestLineBuffer(unittest.TestCase):
    def test_partial_then_rest(self):
        buf = tm.LineBuffer()
        self.assertEqual(buf.feed(b"123456 KE"), [])
        self.assertEqual(buf.feed(b"Y  enter"), [])
        self.assertEqual(buf.feed(b" (trackball)\n"),
                         ["123456 KEY  enter (trackball)"])

    def test_two_lines_in_one_read(self):
        buf = tm.LineBuffer()
        self.assertEqual(buf.feed(b"1 ERR  a\n2 SYS  b\n"),
                         ["1 ERR  a", "2 SYS  b"])

    def test_no_newline_keeps_buffering(self):
        buf = tm.LineBuffer()
        self.assertEqual(buf.feed(b"abc"), [])
        self.assertEqual(buf.feed(b"def"), [])

    def test_empty_feed(self):
        buf = tm.LineBuffer()
        self.assertEqual(buf.feed(b""), [])


SAMPLE_LOG = [
    "2026-12-22T10:00:00.000 1000 UI   show Messages (rebuild 5 ms)",
    "2026-12-22T10:00:01.000 2000 UI   show Convo (rebuild 120 ms)",
    "2026-12-22T10:00:02.000 3000 ERR  heap low (12345 free)",
    "2026-12-22T10:00:03.000 4000 UI   show Messages (rebuild 80 ms)",
    "2026-12-22T10:00:04.000 5000 UI   show Messages (rebuild 90 ms)",
    "2026-12-22T10:00:05.000 6000 UI   show Settings (rebuild 30 ms)",
    "2026-12-22T10:00:06.000 7000 SYS  boot done",
]


class TestSummarize(unittest.TestCase):
    def test_duration(self):
        d = tm.summarize(SAMPLE_LOG)
        self.assertAlmostEqual(d["duration"], 6.0, places=3)

    def test_tags(self):
        d = tm.summarize(SAMPLE_LOG)
        self.assertEqual(d["tags"], {"UI": 5, "ERR": 1, "SYS": 1})

    def test_screens_merged_in_order(self):
        d = tm.summarize(SAMPLE_LOG)
        self.assertEqual(d["screens"], ["Messages", "Convo", "Messages", "Settings"])

    def test_errors(self):
        d = tm.summarize(SAMPLE_LOG)
        self.assertEqual(len(d["errors"]), 1)
        iso, rest = d["errors"][0]
        self.assertEqual(iso, "2026-12-22T10:00:02.000")
        self.assertIn("heap low", rest)

    def test_slowest_sorted_and_capped(self):
        d = tm.summarize(SAMPLE_LOG)
        slow = d["slowest"]
        self.assertEqual([ms for ms, _iso, _msg in slow], [120, 90, 80, 30, 5])
        # cap at 10 even with more slow lines
        many = ["2026-12-22T10:00:%02d.000 %d UI   show V%d (rebuild %d ms)"
                % (i, i, i, i) for i in range(12)]
        d2 = tm.summarize(many)
        self.assertEqual(len(d2["slowest"]), 10)
        self.assertEqual(d2["slowest"][0][0], 11)  # slowest first

    def test_prompt_and_empty_lines_ignored(self):
        lines = ["", "not an iso line"] + SAMPLE_LOG
        d = tm.summarize(lines)
        self.assertEqual(d["tags"], {"UI": 5, "ERR": 1, "SYS": 1})
        self.assertEqual(d["screens"], ["Messages", "Convo", "Messages", "Settings"])

    def test_mirror_recording(self):
        rec = ["1797899139.000 tdeck 1000 UI   show Home focus 0/8 (12 ms)\x1ek enter 0 x\n",
               "1797899140.000 tdeck \x1ef 1 abcd AAAA\n",
               "1797899141.500 sim 9 ERR  not the T-Deck\n",
               "1797899142.500 tdeck lz> 4500 ERR  low heap: 9K free\n"]
        d = tm.summarize(tm.from_mirror(line) for line in rec)
        self.assertEqual(d["screens"], ["Home"])
        self.assertEqual(d["tags"], {"UI": 1, "ERR": 1})
        self.assertAlmostEqual(d["duration"], 3.5, places=3)

    def test_empty_log(self):
        d = tm.summarize([])
        self.assertIsNone(d["duration"])
        self.assertEqual(d["tags"], {})
        self.assertEqual(d["screens"], [])
        self.assertEqual(d["slowest"], [])
        self.assertEqual(d["errors"], [])


class TestStdinWriter(unittest.TestCase):
    def test_keeps_sending_after_a_failed_write(self):
        class Port:
            def __init__(self, broken):
                self.broken, self.got = broken, []

            def write(self, data):
                if self.broken:
                    raise OSError("unplugged")
                self.got.append(data)

        good = Port(False)
        ports = iter([Port(True), None, good])
        with mock.patch("sys.stdin", io.StringIO("one\ntwo\nthree\n")), \
                mock.patch("sys.stderr", io.StringIO()) as err:
            tm.stdin_writer(lambda: next(ports))
        self.assertEqual(good.got, [b"three\n"])
        self.assertEqual(err.getvalue().count("not sent"), 2)


if __name__ == "__main__":
    unittest.main()
