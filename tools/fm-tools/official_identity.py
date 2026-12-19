"""Cross-check known Z6III original firmware against fixed offline SHA evidence.

No decryption here: ng_tool.decode_package is the single implementation.
Identity is a frozen source-hash comparison, not a Nikon signature check.
"""
from __future__ import annotations
import hashlib
import json
from pathlib import Path

CATALOG = Path(__file__).with_name("data") / "KNOWN-FIRMWARE.json"
ANCHORS = Path(__file__).with_name("data") / "ALGORITHM-ANCHORS.json"


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def identify_original(raw, parsed, catalog=None):
    """Identify exact original packages only; modified/unlisted inputs are unknown.

    A matching full-file SHA additionally checks every independently frozen
    component range and digest. Never infer official status from a filename.
    """
    if catalog is None:
        catalog = json.loads(CATALOG.read_text(encoding="utf-8"))
    digest = sha256(raw)
    matched = [p for p in catalog["packages"] if p["sha256"] == digest]
    if not matched:
        return {"status": "UNRECOGNIZED_SHA256",
                "catalog_identity_matched": False,
                "manufacturer_signature_verified": False}
    if len(matched) != 1:
        raise ValueError("CATALOG_DUPLICATE_PACKAGE_SHA256")
    official = matched[0]
    if official["bytes"] != len(raw) or digest != parsed["sha256"]:
        raise ValueError("CATALOG_PACKAGE_LENGTH_OR_IDENTITY")
    actual = parsed["components"]
    expected = official["components"]
    if len(actual) != len(expected):
        raise ValueError("CATALOG_COMPONENT_COUNT")
    for found, recorded in zip(actual, expected):
        if (found["name"] != recorded["name"]
                or found["start"] != recorded["absolute_start"]
                or found["length"] != recorded["bytes"]
                or sha256(found["bytes"]) != recorded["sha256"]):
            raise ValueError("CATALOG_COMPONENT_IDENTITY_" + recorded["name"])
    return {"status": "FROZEN_CATALOG_SHA256_MATCH",
            "catalog_identity_matched": True,
            "manufacturer_signature_verified": False,
            "model": official["model"],
            "version": official["version"],
            "catalog_id": official["id"]}


def verify_c200_anchors(eg, profile=None):
    """Optional exact C2.00 research anchor cross-check, not a decoder."""
    if profile is None:
        profile = json.loads(ANCHORS.read_text(encoding="utf-8"))
    if sha256(eg) != profile["source_EG_SHA256"]:
        raise ValueError("ANCHOR_EG_SHA256_NOT_C200")
    offsets = {}
    for name, anchor in profile["anchors"].items():
        needle = bytes.fromhex(anchor["prefix_hex"])
        at = eg.find(needle)
        if at < 0 or eg.find(needle, at + 1) >= 0:
            raise ValueError("ANCHOR_NOT_UNIQUE_" + name)
        data = eg[at:at + anchor["bytes"]]
        if len(data) != anchor["bytes"] or sha256(data) != anchor["sha256"]:
            raise ValueError("ANCHOR_SHA256_MISMATCH_" + name)
        offsets[name] = at
    return offsets
