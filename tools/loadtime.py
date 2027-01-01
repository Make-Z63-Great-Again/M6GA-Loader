#!/usr/bin/env python3
"""Read a cold LOADTIME.TXT or a ZIP containing one such report. No extraction."""
import argparse
import json
from pathlib import Path, PurePosixPath
import re
import sys
import zipfile


LIMIT = 512 * 1024
POLICIES = {3: "mount_early", 4: "mount_confirmed", 5: "mount_after_attempt",
            8: "status_confirmed", 9: "status_after_attempt", 11: "status_early"}


def read_report(path):
    if path.suffix.lower() == ".zip":
        with zipfile.ZipFile(path) as archive:
            members = [i for i in archive.infolist() if not i.is_dir()
                       and PurePosixPath(i.filename.replace("\\", "/")).name.upper() == "LOADTIME.TXT"]
            if len(members) != 1:
                raise ValueError("expected exactly one LOADTIME.TXT in the archive")
            with archive.open(members[0]) as src:
                data = src.read(LIMIT + 1)
    else:
        with path.open("rb") as src:
            data = src.read(LIMIT + 1)
    if len(data) > LIMIT:
        raise ValueError("oversized LOADTIME report")
    return parse_report(data.decode("utf-8-sig"))


def parse_report(text):
    lines = text.strip().splitlines()
    if not lines or not re.search(r"\bcold\s+cycle=0\b", lines[0]):
        raise ValueError("expected a cold cycle=0 report, not a warm start")
    pairs = re.findall(r"(?:^|\s)(\w+)=(\S+)", text)
    values = dict(pairs)
    if len(values) != len(pairs):
        raise ValueError("duplicate report fields or multiple cycles")

    def number(name):
        value = values.get(name, "")
        if not re.fullmatch(r"[0-9]{1,12}", value):
            raise ValueError(f"missing or invalid {name}")
        return int(value)

    if values.get("boot_drive") not in ("A", "B") or not values.get("loader"):
        raise ValueError("missing drive or Loader version")
    policy = number("p1_open_policy_bits")
    if not 1 <= policy <= 15:
        raise ValueError("invalid T13 policy bits")
    seen = number("card_mount_event_seen")
    if seen not in (0, 1):
        raise ValueError("invalid card_mount_event_seen")
    worker, opened_at, opened, core, start = (number(name + "_uptime_ms") for name in
        ("eg_loader_worker", "boot_open", "boot_opened", "core_entry", "loader_start"))
    if not worker <= opened_at <= opened <= core <= start:
        raise ValueError("invalid start or open timestamp order")
    return {
        "loader": values["loader"], "loader_crc32": number("loader_crc32"),
        "boot_drive": values["boot_drive"], "timing": values.get("loader_boot_timing"),
        "mount_seen": seen, "policy_bits": policy,
        "policy": POLICIES.get(policy, "other"), "cache_hits": number("p1_cache_hits"),
        "accepted": number("accepted"), "worker_ms": worker,
        "worker_to_open_ms": opened_at - worker, "open_start_ms": opened_at,
        "open_duration_ms": opened - opened_at, "core_ms": core,
        "loader_ms": start, "plugins_ms": start + number("load_finish_after_loader_ms"),
        "font_ms": start + number("font_ready_after_loader_ms"),
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reports", type=Path, nargs="+")
    failed = False
    for path in parser.parse_args().reports:
        try:
            print(json.dumps({"file": path.name, **read_report(path)}, ensure_ascii=False))
        except (OSError, ValueError, zipfile.BadZipFile, RuntimeError) as exc:
            print(f"{path.name}: {exc}", file=sys.stderr)
            failed = True
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
