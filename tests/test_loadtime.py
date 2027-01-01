from pathlib import Path
import tempfile
import unittest
import zipfile

from tools.loadtime import LIMIT, parse_report, read_report


REPORT = """v0.5.0-beta.1 cold cycle=0 loader_start_uptime_ms=1000
boot_drive=A loader=v0.1.9-rc.3 loader_crc32=12345
loader_boot_timing=T13 card_mount_event_seen=0 eg_loader_worker_uptime_ms=60
boot_open_uptime_ms=800 boot_opened_uptime_ms=900 core_entry_uptime_ms=970
p1_open_policy_bits=11 p1_cache_hits=3 accepted=4
load_finish_after_loader_ms=50 font_ready_after_loader_ms=61
"""


class LoadTimeTests(unittest.TestCase):
    def test_durations_and_absolute_times(self):
        r = parse_report(REPORT)
        self.assertEqual((r["worker_to_open_ms"], r["open_duration_ms"]), (740, 100))
        self.assertEqual((r["plugins_ms"], r["font_ms"]), (1050, 1061))
        self.assertEqual(r["policy"], "status_early")
        for mode in (3, 8, 9, 13):
            different = REPORT.replace("bits=11", f"bits={mode}")
            self.assertNotEqual(parse_report(different)["policy"], "status_early")

    def test_reject_ambiguous_or_invalid_reports(self):
        for invalid in (REPORT.replace("cold", "warm"), REPORT + REPORT,
                        REPORT.replace("bits=11", "bits=19"), REPORT.replace("seen=0", "seen=4"),
                        REPORT.replace("=970", "=799"), REPORT.replace("=800", "=na"), ""):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                parse_report(invalid)

    def test_read_text_and_windows_archive_without_extracting(self):
        with tempfile.TemporaryDirectory() as folder:
            p = Path(folder) / "LOADTIME.TXT"
            p.write_bytes(REPORT.replace("\n", "\r\n").encode("utf-8-sig"))
            z = Path(folder) / "sample.zip"
            with zipfile.ZipFile(z, "w") as archive:
                archive.writestr(r"log\FENESTRA\loadtime.txt", p.read_bytes())
            self.assertEqual(read_report(z), read_report(p))
            with zipfile.ZipFile(z, "a") as archive:
                archive.writestr("other/LOADTIME.TXT", REPORT)
            with self.assertRaisesRegex(ValueError, "exactly one"):
                read_report(z)
            with zipfile.ZipFile(z, "w") as archive:
                archive.writestr("LOADTIME.TXT", b"x" * (LIMIT + 1))
            with self.assertRaisesRegex(ValueError, "oversized"):
                read_report(z)
            self.assertEqual(len(list(Path(folder).iterdir())), 2)
