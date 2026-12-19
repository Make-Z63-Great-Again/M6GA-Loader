from binascii import crc_hqx
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'host'))

from zplugin import (  # noqa: E402
    ENVELOPE_V7,
    ENTRY_V7,
    HEADER_V6,
    MAGIC,
    RECORD_V6,
    VERSION_V6,
    VERSION_V7,
    ZFLASHKIT_NAME_RE,
    build_zplugin,
    build_zplugin_bundle,
    crc32_u32,
    format_firmware_version,
    inspect_zplugin,
    parse_firmware_version,
    serialize_v6,
)


def _rehash_v6_body(buf: bytearray) -> bytes:
    digest = hashlib.sha256(buf[HEADER_V6.size:]).digest()
    buf[224:256] = digest
    return bytes(buf)


class AnyZCamSapluginTests(unittest.TestCase):
    def test_firmware_version_encoding(self):
        self.assertEqual(parse_firmware_version('C 1.10'), 0x0001000A)
        self.assertEqual(parse_firmware_version('c5.32'), 0x00050020)
        self.assertEqual(parse_firmware_version('0x0001000a'), 0x0001000A)
        self.assertEqual(parse_firmware_version(0x00050020), 0x00050020)
        self.assertEqual(format_firmware_version(0x0001000A), 'C 1.10')
        self.assertEqual(format_firmware_version(0x00050020), 'C 5.32')
        for bad in ('', 'C 0.10', 'C 1.100', 'abc', 0, -1, 1 << 32, True):
            with self.assertRaises(ValueError):
                parse_firmware_version(bad)

    def test_v6_roundtrip_and_cross_chunk_run_coalescing(self):
        orig = bytearray(b'\xaa' * 140000)
        patched = bytearray(orig)
        # Span crossing the 65536 chunk boundary must coalesce into a single record.
        patched[65530:65545] = b'\x55' * 15
        # Second disjoint edit in the next 128 KiB NOR unit.
        patched[131072:131076] = b'\x11\x22\x33\x44'

        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / 'zr-fenestra-c110-loader.zplugin'
            info = build_zplugin(
                out,
                vendor='Nikon',
                model='ZR',
                firmware='C 1.10',
                region='nor-eg',
                original=orig,
                patched=patched,
                spans=[(65520, 65550), (131072, 131080)],
                base_offset=0x160000,
                unit_bytes=0x20000,
            )
            self.assertEqual(info['schema'], 'anyzcam.saplugin/v6')
            self.assertEqual(info['version'], VERSION_V6)
            self.assertEqual(info['records'], 2)
            self.assertEqual(info['literal_bytes'], 19)
            self.assertEqual(info['file_bytes'], 256 + 2 * 32 + 19)
            self.assertTrue(info['replayed'])
            # 0x160000 + 65530 = 0x16fffa -> unit 11; 0x160000 + 131072 = 0x180000 -> unit 12.
            self.assertEqual(info['touched_units'], [11, 12])

            # Destination overwrite protection.
            with self.assertRaises(FileExistsError):
                build_zplugin(out, model='ZR', firmware='C 1.10', original=orig, patched=patched)

    def test_v6_zero_record_and_window_enforcement(self):
        orig = b'\x00' * 1024
        raw = serialize_v6(
            vendor='Nikon', model='Z9', firmware='C 5.32', region='nor-eg',
            original=orig, patched=orig, spans=[(16, 32)],
        )
        self.assertEqual(len(raw), HEADER_V6.size)
        info = inspect_zplugin(raw, original=orig, expected_patched=orig)
        self.assertEqual(info['records'], 0)
        self.assertEqual(info['touched_units'], [])

        outside = bytearray(orig)
        outside[64] = 0xFF
        with self.assertRaisesRegex(ValueError, 'outside declared windows'):
            serialize_v6(
                vendor='Nikon', model='Z9', firmware='C 5.32', region='nor-eg',
                original=orig, patched=outside, spans=[(16, 32)],
            )

    def test_v6_refusal_gates(self):
        orig = b'A' * 256
        patched = bytearray(orig)
        patched[10:14] = b'BCDE'
        patched[20:22] = b'FG'
        valid = serialize_v6(
            vendor='Nikon', model='ZR', firmware='C 1.10', region='nor-eg',
            original=orig, patched=patched,
        )

        # Truncated / empty / legacy SAPATCH magic.
        for bad in (b'', b'ZPLUGIN\x00', b'SAPATCH\x00' + valid[8:]):
            with self.assertRaises(ValueError):
                inspect_zplugin(bad)

        # Bad version (v5) / non-zero reserved / non-zero flags.
        bad_ver = bytearray(valid)
        struct.pack_into('<H', bad_ver, 8, 5)
        with self.assertRaises(ValueError):
            inspect_zplugin(bad_ver)

        bad_res = bytearray(valid)
        struct.pack_into('<H', bad_res, 14, 1)
        with self.assertRaises(ValueError):
            inspect_zplugin(bad_res)

        bad_flags = bytearray(valid)
        struct.pack_into('<I', bad_flags, 28, 1)
        with self.assertRaises(ValueError):
            inspect_zplugin(bad_flags)

        # Quoted or trailing-garbage model string.
        for bad_model in (b'Z"R' + bytes(29), b'ZR\x00X' + bytes(28), bytes(32)):
            buf = bytearray(valid)
            buf[64:96] = bad_model
            with self.assertRaises(ValueError):
                inspect_zplugin(buf)

        # Corrupted body[32] SHA-256.
        bad_body = bytearray(valid)
        bad_body[-1] ^= 0x01
        with self.assertRaisesRegex(ValueError, 'body SHA-256'):
            inspect_zplugin(bad_body)

        # Replacement CRC-32 mismatch (even if body SHA-256 is recomputed).
        bad_rcrc = bytearray(valid)
        bad_rcrc[HEADER_V6.size + 2 * RECORD_V6.size] ^= 0xFF
        with self.assertRaisesRegex(ValueError, 'replacement CRC-32'):
            inspect_zplugin(_rehash_v6_body(bad_rcrc))

        # Preimage CRC-32 mismatch against wrong original bytes.
        wrong_orig = bytearray(orig)
        wrong_orig[0] = ord('Z')
        with self.assertRaisesRegex(ValueError, 'original region SHA-256'):
            inspect_zplugin(valid, original=wrong_orig)

        # Forged record table with split adjacent records (start == prev_end).
        split_hdr = bytearray(valid[:HEADER_V6.size])
        lit1, lit2 = b'BC', b'DE'
        data_off = HEADER_V6.size + 2 * RECORD_V6.size
        rec1 = RECORD_V6.pack(1, 2, 10, data_off, crc32_u32(b'AA'), crc32_u32(lit1))
        rec2 = RECORD_V6.pack(1, 2, 12, data_off + 2, crc32_u32(b'AA'), crc32_u32(lit2))
        struct.pack_into('<Q', split_hdr, 120, data_off + 4)
        split_blob = _rehash_v6_body(bytearray(split_hdr + rec1 + rec2 + lit1 + lit2))
        with self.assertRaisesRegex(ValueError, 'adjacent records split'):
            inspect_zplugin(split_blob)

        # Forged record containing an unchanged byte (old == new).
        unch_patched = bytearray(orig)
        unch_patched[10:14] = b'BADE'  # index 11 is still 'A'
        unch_hdr = bytearray(HEADER_V6.pack(
            MAGIC, VERSION_V6, HEADER_V6.size, RECORD_V6.size, 0,
            1, 1, 0x0001000A, 0,
            b'Nikon' + bytes(27), b'ZR' + bytes(30),
            len(orig), HEADER_V6.size, HEADER_V6.size + RECORD_V6.size,
            HEADER_V6.size + RECORD_V6.size + 4,
            bytes(32),
            hashlib.sha256(orig).digest(),
            hashlib.sha256(unch_patched).digest(),
            bytes(32),
        ))
        unch_rec = RECORD_V6.pack(1, 4, 10, HEADER_V6.size + RECORD_V6.size,
                                  crc32_u32(b'AAAA'), crc32_u32(b'BADE'))
        unch_blob = _rehash_v6_body(unch_hdr + unch_rec + b'BADE')
        with self.assertRaisesRegex(ValueError, 'unchanged byte'):
            inspect_zplugin(unch_blob, original=orig)

    def test_v7_bundle_sorting_inspection_and_refusals(self):
        eg_orig = b'\x10' * 512
        eg_new = bytearray(eg_orig)
        eg_new[0:4] = b'\xde\xad\xbe\xef'
        nisi_orig = b'\x20' * 4096
        nisi_new = bytearray(nisi_orig)
        nisi_new[2048:2052] = b'\xca\xfe\xba\xbe'

        with tempfile.TemporaryDirectory() as tmp:
            tdir = Path(tmp)
            eg_path = tdir / 'eg.zplugin'
            nisi_path = tdir / 'nisi.zplugin'
            other_path = tdir / 'other.zplugin'
            bundle_path = tdir / 'zr-bundle-c110.zplugin'

            build_zplugin(eg_path, model='ZR', firmware='C 1.10', region='nor-eg',
                          original=eg_orig, patched=eg_new)
            build_zplugin(nisi_path, model='ZR', firmware='C 1.10', region='nand-nisi',
                          original=nisi_orig, patched=nisi_new)
            build_zplugin(other_path, model='Z9', firmware='C 5.32', region='nor-eg',
                          original=eg_orig, patched=eg_new)

            # Pass region 2 before region 1; bundler must sort directory to [1, 2].
            info = build_zplugin_bundle([nisi_path, eg_path], bundle_path)
            self.assertEqual(info['schema'], 'anyzcam.saplugin/v7')
            self.assertEqual(info['version'], VERSION_V7)
            self.assertEqual(info['member_count'], 2)
            self.assertEqual([m['region_id'] for m in info['members']], [1, 2])
            self.assertEqual(bundle_path.stat().st_size,
                             ENVELOPE_V7.size + 2 * ENTRY_V7.size + eg_path.stat().st_size + nisi_path.stat().st_size)

            # Reject mismatched model/firmware or duplicate region IDs.
            with self.assertRaisesRegex(ValueError, 'different vendor, model, or firmware'):
                build_zplugin_bundle([eg_path, other_path], tdir / 'bad-id.zplugin')
            with self.assertRaisesRegex(ValueError, 'duplicate region ID'):
                build_zplugin_bundle([eg_path, eg_path], tdir / 'bad-dup.zplugin')

            # Verify CLI zplugin-inspect on v7 bundle.
            out = subprocess.check_output(
                [sys.executable, '-B', str(ROOT / 'loader.py'), 'inspect', str(bundle_path)],
                text=True,
            )
            parsed = json.loads(out)
            self.assertEqual(parsed['version'], VERSION_V7)
            self.assertEqual(parsed['member_count'], 2)

            # Verify v7 dict original/expected_patched replay across both regions.
            replayed = inspect_zplugin(
                bundle_path.read_bytes(),
                original={'nor-eg': eg_orig, 'nand-nisi': nisi_orig},
                expected_patched={'nor-eg': bytes(eg_new), 'nand-nisi': bytes(nisi_new)},
            )
            self.assertEqual(len(replayed['members']), 2)
            self.assertTrue(all(m['replayed'] for m in replayed['members']))

    def test_v6_empty_refusal_and_nand_nisi_unit(self):
        orig = b'\x33' * 0x40000
        patched = bytearray(orig)
        patched[0x20010:0x20014] = b'\x44\x55\x66\x77'
        with tempfile.TemporaryDirectory() as tmp:
            tdir = Path(tmp)
            # build_zplugin must refuse 0-record output by default.
            with self.assertRaisesRegex(ValueError, '0-record'):
                build_zplugin(tdir / 'empty.zplugin', model='ZR', firmware='C 1.10',
                              region='nor-eg', original=orig, patched=orig)
            # Explicit allow_empty=True still succeeds.
            empty_info = build_zplugin(tdir / 'empty_ok.zplugin', model='ZR', firmware='C 1.10',
                                       region='nor-eg', original=orig, patched=orig, allow_empty=True)
            self.assertEqual(empty_info['records'], 0)
            # nand-nisi must use 0x20000 (128 KiB) eraseblock unit for touched_units.
            nisi_info = build_zplugin(tdir / 'nisi.zplugin', model='ZR', firmware='C 1.10',
                                      region='nand-nisi', original=orig, patched=bytes(patched))
            self.assertEqual(nisi_info['touched_units'], [1])
