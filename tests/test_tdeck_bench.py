#!/usr/bin/env python3
"""Unit tests for scripts/tdeck_bench.py (stdlib unittest only)."""
import os
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "scripts"))
import tdeck_bench as tb  # noqa: E402

PERF = [
    "display: partial + DMA, SPI 80 MHz",
    "refreshes 12 in 300 ms (60.9/s while drawing)",
    "avg 16.4 ms per refresh (max 31), avg 5120 px (full frame = 76800)",
]


def perf(frames, avg=10.0, top=20):
    return {"frames": frames, "window_ms": 100, "avg_ms": avg, "max_ms": top, "avg_px": 1}


class TestLines(unittest.TestCase):
    def test_split(self):
        self.assertEqual(tb.split_line("lz> \x1ebye off\r\n"), ("", "bye off"))
        self.assertEqual(tb.split_line("lz> lz> hud: off\r"), ("hud: off", None))

    def test_show(self):
        self.assertEqual(tb.parse_event("lz> 900 UI   show Messages focus 2/7 (48 ms)"),
                         {"kind": "show", "ms": 900, "view": "Messages", "focus": 2, "count": 7, "took": 48})

    def test_focus(self):
        self.assertEqual(tb.parse_event("900 UI   focus 3 -> 4"),
                         {"kind": "focus", "ms": 900, "from": 3, "to": 4})

    def test_slow(self):
        self.assertEqual(tb.parse_event("900 PERF slow loop 412ms (svc 380, lvgl 20)"),
                         {"kind": "slow_loop", "ms": 900, "took": 412, "svc": 380, "lvgl": 20})
        self.assertEqual(tb.parse_event("900 PERF slow rebuild Home 82 ms"),
                         {"kind": "slow_rebuild", "ms": 900, "view": "Home", "took": 82})

    def test_input(self):
        self.assertEqual(tb.parse_event("5 KEY  down (mirror) on Home #4"),
                         {"kind": "key", "ms": 5, "key": "down"})
        self.assertFalse(tb.parse_event("5 TCH  release 2,70 (mirror)")["down"])

    def test_other(self):
        self.assertIsNone(tb.parse_event("900 UI   go Home -> Files"))
        self.assertIsNone(tb.parse_event("refreshes 12 in 300 ms (60.9/s while drawing)"))

    def test_mask(self):
        self.assertEqual(tb.MASK_RE.match("debug: ui err  (ring 3/200)")[1], "ui err")
        self.assertEqual(tb.MASK_RE.match("debug: none")[1], "none")


class TestPerf(unittest.TestCase):
    def test_reply(self):
        self.assertEqual(tb.parse_perf(PERF), {"frames": 12, "window_ms": 300, "avg_ms": 16.4,
                                               "max_ms": 31, "avg_px": 5120})

    def test_incomplete(self):
        self.assertIsNone(tb.parse_perf(PERF[:2]))

    def test_scroll(self):
        # the third window is where the glide ended, the fourth is quiet
        r = tb.scroll_result([(0.1, perf(5, 10, 20)), (0.1, perf(3, 18, 40)), (0.1, perf(1, 90, 90)),
                              (0.1, perf(0))])
        self.assertAlmostEqual(r["fps"], 40)
        self.assertAlmostEqual(r["ms"], 13)
        self.assertEqual(r["max_ms"], 40)

    def test_scroll_too_short(self):
        self.assertIsNone(tb.scroll_result([(0.1, perf(4)), (0.1, perf(0))]))
        self.assertIsNone(tb.scroll_result([]))


class TestHandling(unittest.TestCase):
    KEY = {"kind": "key", "ms": 100, "key": "down"}
    BYE = {"kind": "bye"}

    def test_rebuild(self):
        self.assertEqual(tb.handling_ms([self.KEY, {"kind": "show", "ms": 148}, self.BYE], 60), 48)

    def test_later_rebuild_is_not_ours(self):
        self.assertEqual(tb.handling_ms([self.KEY, self.BYE, {"kind": "show", "ms": 400}], 2), 2)

    def test_key_lost(self):
        self.assertIsNone(tb.handling_ms([self.BYE], 2))


class TestNavigation(unittest.TestCase):
    TEXTS = [(100, 32, 60, 12, "Files"), (95, 145, 50, 12, "App Store"), (178, 145, 24, 12, "Files"),
             (20, 214, 40, 12, "Settings")]

    def test_home_cell(self):
        self.assertEqual(tb.home_cell(self.TEXTS, "App Store", 8), 5)
        self.assertEqual(tb.home_cell(self.TEXTS, "Files", 8), 6)       # not the one in a widget
        self.assertIsNone(tb.home_cell(self.TEXTS, "Settings", 8))      # in the dock
        self.assertIsNone(tb.home_cell(self.TEXTS, "MeshCore", 8))

    def test_enter_only_where_it_opens_a_screen(self):
        self.assertTrue(tb.key_allowed("enter", {"view": "Home"}))
        self.assertTrue(tb.key_allowed("enter", {"view": "Messages", "tab": 1}))
        self.assertFalse(tb.key_allowed("enter", {"view": "Messages", "tab": 0}))
        for view in ("Convo", "MeshCore", "Meshtastic", "Settings", "AppStore", "Contacts", "Files"):
            self.assertFalse(tb.key_allowed("enter", {"view": view}), view)
        self.assertFalse(tb.key_allowed("enter", {}))
        self.assertFalse(tb.key_allowed("right", {"view": "Settings"}))
        self.assertTrue(tb.key_allowed("back", {"view": "Settings"}))


class TestReport(unittest.TestCase):
    def test_summary(self):
        row = tb.summarize({"open_ms": [10, 30, None], "stall_ms": [0, 0, 412]})
        self.assertEqual((row["open_ms"], row["stall_ms"], row["scroll_fps"]), (20, 412, None))

    def test_compare(self):
        def result(step, fps):
            return {"screens": {"Home": tb.summarize({"step_ms": [step], "scroll_fps": [fps], "stall_ms": [0]})}}
        text = tb.format_table(result(20, 20), result(100, 40))
        self.assertIn("100 > 20+", text)
        self.assertIn("40.0 > 20.0!", text)
        self.assertIn("1 better, 1 worse", text)
        self.assertIn("<200", tb.format_table(result(20, 20)))


if __name__ == "__main__":
    unittest.main()
