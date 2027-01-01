#!/usr/bin/env python3
"""Decode a T13 boot timing control-page snapshot.

Usage: python tools/boot_timing.py snapshot.bin [--hz CNTFRQ]
"""

import argparse
import json
import math
from pathlib import Path
import struct
import sys

T13_BYTES = 472
SAW1_BYTES = 496
MAX_BYTES = 4096
T13_MAGIC = 0x31543150
SAW1_MAGIC = 0x31574153
TIMESTAMPS = {
    "worker": 400,
    "app_ready": 408,
    "mount": 416,
    "open_attempt": 424,
    "opened": 432,
    "closed": 440,
    "handoff": 448,
}
MODE_BITS = {
    "early_tried": 1,
    "early_ok": 2,
    "mount_confirm": 4,
    "status_confirm": 8,
}
WAIT_NAMES = ("event", "power", "ui", "drive", "confirm")
CRITICAL = ("worker", "open_attempt", "opened", "closed", "handoff")


def parse_snapshot(data, hz=None):
    size = len(data)
    if size < T13_BYTES or size > MAX_BYTES or (T13_BYTES < size < SAW1_BYTES):
        raise ValueError("snapshot must be 472 bytes or 496..4096 bytes")
    if struct.unpack_from("<I", data, 468)[0] != T13_MAGIC:
        raise ValueError("invalid T13 magic")
    if hz is not None and (not math.isfinite(hz) or hz <= 0):
        raise ValueError("--hz must be a finite positive number")

    ticks = {name: struct.unpack_from("<Q", data, offset)[0]
             for name, offset in TIMESTAMPS.items()}
    ordered = [ticks[name] for name in CRITICAL]
    if any(value == 0 for value in ordered):
        raise ValueError("missing critical program timestamp")
    if any(after < before for before, after in zip(ordered, ordered[1:])):
        raise ValueError("critical program timestamps are out of order")

    mode_word, batches, hits = struct.unpack_from("<III", data, 456)
    has_saw1 = size >= SAW1_BYTES and struct.unpack_from("<I", data, 492)[0] == SAW1_MAGIC
    result = {
        "format": "T13+SAW1" if has_saw1 else "T13",
        "snapshot_bytes": size,
        "raw_ticks": ticks,
        "mode_word": mode_word,
        "early_status_success": mode_word == 11,
        "mode": {name: bool(mode_word & bit) for name, bit in MODE_BITS.items()},
        "mode_unknown_bits": mode_word & ~sum(MODE_BITS.values()),
        "reads": {"batches": batches, "cache_hits": hits},
        "wait_ms": None,
    }
    if has_saw1:
        result["wait_ms"] = dict(zip(WAIT_NAMES, struct.unpack_from("<5I", data, 472)))
    if hz is not None:
        result["adjacent_ms"] = {
            f"{left}_to_{right}": round((ticks[right] - ticks[left]) * 1000 / hz, 6)
            for left, right in zip(CRITICAL, CRITICAL[1:])
        }
    return result


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("snapshot", type=Path, help="binary control-page snapshot")
    parser.add_argument("--hz", type=float, help="CNTPCT frequency for adjacent phase durations")
    args = parser.parse_args(argv)
    try:
        with args.snapshot.open("rb") as source:
            data = source.read(MAX_BYTES + 1)
        print(json.dumps(parse_snapshot(data, args.hz), indent=2, sort_keys=True))
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
    return 0


if __name__ == "__main__":
    sys.exit(main())
