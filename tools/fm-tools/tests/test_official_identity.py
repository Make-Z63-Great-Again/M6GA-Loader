"""Portable synthetic tests for PR #206 catalog/anchor evidence.

Only the one ng_tool decoder is exercised; this does not load vendor bytes,
private PEM, historical RAM, or any duplicate firmware parser.
"""
import hashlib
import json
import sys
import unittest
from pathlib import Path
from unittest.mock import patch
from cryptography.hazmat.primitives.asymmetric import rsa

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import ng_tool as z
import official_identity as identities
from test_ng_tool import Z6iiiFolderTests


class IdentityIntegrationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        Z6iiiFolderTests.setUpClass()
        cls.key = Z6iiiFolderTests.key
        cls.constants = Z6iiiFolderTests.constants
        cls.raw = Z6iiiFolderTests.build_original()

    def parsed(self):
        with patch.object(z, "constants_from_eg", return_value=self.constants):
            return z.decode_package(self.raw, self.key)

    def synthetic_catalog(self):
        parsed = self.parsed()
        return {"packages": [{
            "id": "SYNTHETIC", "model": "TEST", "version": "0",
            "bytes": len(self.raw), "sha256": z.sha256(self.raw),
            "components": [
                {"name": part["name"], "absolute_start": part["start"],
                 "bytes": part["length"], "sha256": z.sha256(part["bytes"])}
                for part in parsed["components"]
            ],
        }]}

    def test_single_decoder_catalog_identity(self):
        info = identities.identify_original(self.raw, self.parsed(),
                                            self.synthetic_catalog())
        self.assertTrue(info["catalog_identity_matched"])
        self.assertFalse(info["manufacturer_signature_verified"])
        self.assertEqual(info["catalog_id"], "SYNTHETIC")

    def test_unrecognized_original_not_falsely_authenticated(self):
        info = identities.identify_original(self.raw, self.parsed(),
                                            {"packages": []})
        self.assertEqual(info["status"], "UNRECOGNIZED_SHA256")
        self.assertFalse(info["catalog_identity_matched"])

    def test_component_identity_mismatch_refuses(self):
        cat = self.synthetic_catalog()
        cat["packages"][0]["components"][0]["sha256"] = "0" * 64
        with self.assertRaisesRegex(ValueError, "CATALOG_COMPONENT_IDENTITY"):
            identities.identify_original(self.raw, self.parsed(), cat)

    def test_duplicate_original_sha_refuses(self):
        cat = self.synthetic_catalog()
        cat["packages"].append(dict(cat["packages"][0]))
        with self.assertRaisesRegex(ValueError, "CATALOG_DUPLICATE"):
            identities.identify_original(self.raw, self.parsed(), cat)

    def test_range_mismatch_refuses(self):
        cat = self.synthetic_catalog()
        cat["packages"][0]["components"][0]["absolute_start"] += 1
        with self.assertRaisesRegex(ValueError, "CATALOG_COMPONENT_IDENTITY"):
            identities.identify_original(self.raw, self.parsed(), cat)

    def test_catalog_matches_supported_loader(self):
        catalog = json.loads(identities.CATALOG.read_text(encoding="utf-8"))
        self.assertEqual({p["version"] for p in catalog["packages"]},
                         {"2.01"})
        self.assertEqual(len({p["sha256"] for p in catalog["packages"]}), 1)

    def test_anchor_wrong_eg_refuses(self):
        with self.assertRaisesRegex(ValueError, "ANCHOR_EG_SHA256"):
            identities.verify_c200_anchors(b"synthetic")

    def test_ctr_overflow_rejected(self):
        material = bytes(32) + b"\xff" * 16
        with self.assertRaisesRegex(z.FormatError, "CTR_COUNTER_OVERFLOW"):
            z.crypt(bytes(17), material, 0)

    def test_wrong_rsa_padding_rejected(self):
        n = self.key.public_key().public_numbers()
        em = b"\x00\x01" + b"\xff" * 205 + b"\x00" + bytes(48)
        cipher = pow(int.from_bytes(em, "big"), n.e, n.n).to_bytes(256, "big")
        with self.assertRaisesRegex(z.FormatError, "RSA_PKCS1_TYPE2_REJECTED"):
            z.strict_unwrap(self.key, cipher)


if __name__ == "__main__":
    unittest.main()
