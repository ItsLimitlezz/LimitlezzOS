#!/usr/bin/env python3
"""Unit tests for scripts/tdeck_flash.py (stdlib unittest only, no hardware)."""
import os
import struct
import sys
import unittest
from types import SimpleNamespace as Port

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "scripts"))
import tdeck_flash as tf  # noqa: E402

PARTS = [("nvs", 1, 2, 0x9000, 0x5000), ("otadata", 1, 0, 0xE000, 0x2000), ("ota_0", 0, 0x10, 0x10000, 0x500000),
         ("ota_1", 0, 0x11, 0x510000, 0x500000), ("config", 1, 0x82, 0xA10000, 0x100000)]
TABLE = b"".join(struct.pack("<HBBII16sI", 0x50AA, k, s, o, z, n.encode(), 0) for n, k, s, o, z in PARTS) + b"\xff" * 64
GOOD = [(0x0, 15000), (0x8000, 3072), (0xE000, 8192), (0x10000, 3000000)]


class TestFlash(unittest.TestCase):
    def test_options(self):
        cmd = " ".join(tf.flash_command("py", "/dev/x", [(0, "b"), (0x8000, "p"), (0xE000, "o"), (0x10000, "f")]))
        self.assertTrue(cmd.endswith(
            "--chip esp32s3 --port /dev/x --baud 921600 --before default_reset --after hard_reset --no-stub "
            "write_flash --flash_mode keep --flash_freq keep --flash_size 16MB 0x0 b 0x8000 p 0xe000 o 0x10000 f"))
        self.assertNotIn("erase", cmd)

    def test_partitions(self):
        self.assertEqual(tf.partitions(TABLE), PARTS)

    def test_layout(self):
        tf.check_layout(GOOD, TABLE)
        for i, size in ((0, 0x8001), (1, 0x1001), (2, 0x2001), (3, 0x500001)):
            bad = list(GOOD)
            bad[i] = (bad[i][0], size)
            with self.assertRaises(tf.FlashError):
                tf.check_layout(bad, TABLE)
        with self.assertRaises(tf.FlashError):
            tf.check_layout(GOOD + [(0x9000, 16)], TABLE)      # nvs
        with self.assertRaises(tf.FlashError):
            tf.check_layout(GOOD, b"\xff" * 64)

    def test_port(self):
        other, deck = Port(vid=0x1A86, device="a"), Port(vid=0x303A, device="b")
        self.assertEqual(tf.find_port([other, deck]), "b")
        for ports in ([other], [deck, deck], []):
            with self.assertRaises(tf.FlashError):
                tf.find_port(ports)

    def test_boot(self):
        self.assertEqual(tf.boot_state("boot:0x0 (DOWNLOAD(USB/UART0))\nwaiting for download\n"), "download")
        self.assertEqual(tf.boot_state("waiting for download\nlz> debug: none\n"), "running")
        self.assertIsNone(tf.boot_state("ESP-ROM:esp32s3-20210327\n"))


if __name__ == "__main__":
    unittest.main()
