import importlib.util
from pathlib import Path
import struct
import unittest

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("boot_timing", ROOT / "tools" / "boot_timing.py")
boot_timing = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(boot_timing)


def snapshot(size=472, app=0, mount=0):
    data = bytearray(size)
    ticks = (100, app, mount, 200, 300, 400, 500)
    for offset, value in zip(boot_timing.TIMESTAMPS.values(), ticks):
        struct.pack_into("<Q", data, offset, value)
    struct.pack_into("<III", data, 456, 0x35, 7, 3)
    struct.pack_into("<I", data, 468, boot_timing.T13_MAGIC)
    if size >= 496:
        struct.pack_into("<5I", data, 472, 11, 12, 13, 14, 15)
        struct.pack_into("<I", data, 492, boot_timing.SAW1_MAGIC)
    return data


class BootTimingTests(unittest.TestCase):
    def test_legacy_without_wait_breakdown_and_event_order_variants(self):
        for app, mount in ((0, 0), (250, 150), (150, 250)):
            result = boot_timing.parse_snapshot(snapshot(app=app, mount=mount), hz=100)
            self.assertEqual(result["format"], "T13")
            self.assertIsNone(result["wait_ms"])
            self.assertEqual(result["raw_ticks"]["app_ready"], app)
            self.assertEqual(result["adjacent_ms"]["worker_to_open_attempt"], 1000)
            self.assertFalse(result["early_status_success"])
            self.assertEqual(result["mode_unknown_bits"], 0x30)

    def test_t13_early_status_success_requires_exact_policy(self):
        for mode in (11, 9, 3, 8, 0x1b):
            with self.subTest(mode=mode):
                data = snapshot(496)
                struct.pack_into("<I", data, 456, mode)
                result = boot_timing.parse_snapshot(data)
                self.assertEqual(result["mode_word"], mode)
                self.assertEqual(result["early_status_success"], mode == 11)
                self.assertEqual(result["mode_unknown_bits"], mode & ~15)

    def test_saw1_waits_and_trailing_snapshot_bytes(self):
        result = boot_timing.parse_snapshot(snapshot(4096))
        self.assertEqual(result["format"], "T13+SAW1")
        self.assertEqual(result["wait_ms"], dict(zip(boot_timing.WAIT_NAMES, (11, 12, 13, 14, 15))))
        legacy = boot_timing.parse_snapshot(snapshot(4096)[:472] + bytes(4096 - 472))
        self.assertEqual(legacy["format"], "T13")
        self.assertIsNone(legacy["wait_ms"])

    def test_rejects_bad_sizes_tags_and_program_order(self):
        for size in (0, 471, 473, 495, 4097):
            with self.subTest(size=size), self.assertRaises(ValueError):
                boot_timing.parse_snapshot(bytes(size))
        bad = snapshot()
        struct.pack_into("<I", bad, 468, 0)
        with self.assertRaisesRegex(ValueError, "T13 magic"):
            boot_timing.parse_snapshot(bad)
        bad = snapshot()
        struct.pack_into("<Q", bad, 432, 199)
        with self.assertRaisesRegex(ValueError, "out of order"):
            boot_timing.parse_snapshot(bad)
        bad = snapshot()
        struct.pack_into("<Q", bad, 400, 0)
        with self.assertRaisesRegex(ValueError, "missing critical"):
            boot_timing.parse_snapshot(bad)

    def test_rejects_invalid_frequency(self):
        for hz in (0, -1, float("inf")):
            with self.subTest(hz=hz), self.assertRaisesRegex(ValueError, "finite positive"):
                boot_timing.parse_snapshot(snapshot(), hz=hz)


if __name__ == "__main__":
    unittest.main()
