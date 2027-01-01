"""No Nikon inputs are needed for the mutation and rejection tests."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT/'host'))
import pipeline as api
from zplugin import serialize_v6


class Pipeline(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.raw = Path(folder.name)/'bootstrap.bin'
        self.cfg = ROOT/'profiles/z63-c201.toml'
        self.p = dict(model='Z6III', firmware=0x20001, base=0x1000, loader=0x1010,
                      control=0x1030, dispatch=0x1040, loader_abi=3, payload_abi=1,
                      boot_drives=['A', 'B'], member_sha256='00'*32)
        self.original = bytes(96)
        self.raw.write_bytes(b'test')
        self.raw.with_suffix('.json').write_bytes(api.encoded(api.manifest(self.p, b'test', api.sha(self.original))))
        self.body = api.insert(self.p, self.original, self.raw)

    def test_profile(self):
        cfg = api.profile(self.cfg)
        self.assertEqual(api.windows(cfg), (0x9d000, 0x9f000, 0xc06ef0))
        self.assertEqual(api.branch(cfg['dispatch'], cfg['loader']).hex(), '4458d217')
        with self.assertRaises(ValueError):
            api.stock_body(cfg, self.original)

    def test_profile_identity(self):
        cfg = api.profile(self.cfg)
        body = self.original
        member = api.member(body)
        cfg.update(member_sha256=api.sha(member), body_bytes=len(body))
        eg = self.raw.with_suffix('.bi')
        eg.write_bytes(member)
        out = eg.parent/'build'
        with patch.object(api, 'stock_body', return_value=body) as verify, \
             patch.object(api, 'link_loader', return_value=b'test'):
            report = api.build(cfg, out, eg)
        verify.assert_called_once_with(cfg, member)
        digest = api.sha(body)
        self.assertNotEqual(digest, cfg['member_sha256'])
        self.assertEqual(report['target'], 'P_'+digest[:6].upper())
        self.assertEqual(report['application_sha256'], digest)
        header = (out/'card_boot_profile.h').read_text()
        self.assertIn('"' + report['target'] + '"', header)
        self.assertIn(','.join(map(str, bytes.fromhex(digest))), header)
        self.assertFalse(report['includes_crc16'])
        self.assertEqual(report['boot_drives'], ['A', 'B'])

    def test_reject_full_member_manifest(self):
        full = api.sha(api.member(self.original))
        self.raw.with_suffix('.json').write_bytes(api.encoded(api.manifest(self.p, b'test', full)))
        with self.assertRaisesRegex(ValueError, 'manifest'):
            api.insert(self.p, self.original, self.raw)

    def test_qemu_window_is_not_a_release_loader(self):
        cfg = api.profile(self.cfg)
        digest = api.sha(self.original)
        raw = b'R' + bytes(4095) + b'BOOT'
        report = api.reader_manifest(cfg, raw, digest)
        self.assertEqual(report['flat_capacity'], 368*1024)
        self.assertEqual(report['entry_va'], hex(cfg['loader']))
        self.assertEqual(report['window_sha256'], api.sha(raw.ljust(12288, b'\0')))
        changed = api.reader_manifest(cfg, b'X'+raw[1:], digest)
        self.assertNotEqual(report['window_sha256'], changed['window_sha256'])
        self.raw.write_bytes(raw)
        self.raw.with_suffix('.json').write_bytes(api.encoded(report))
        with self.assertRaisesRegex(ValueError, 'manifest'):
            api.insert(cfg, self.original, self.raw)
        for bad in (bytes(4096)+b'BOOT', raw[:4097], raw[:4096]+bytes(4), raw+bytes(8192)):
            with self.assertRaisesRegex(ValueError, 'reader window'):
                api.reader_manifest(cfg, bad, digest)

    def test_qemu_reader_links_below_the_original_entry(self):
        if not all(shutil.which(t) for t in ('clang','ld.lld','llvm-objcopy','llvm-nm')):
            self.skipTest('LLVM tools unavailable')
        cfg = api.profile(self.cfg)
        eg = self.raw.with_suffix('.bi')
        eg.write_bytes(api.member(self.original))
        out = eg.parent/'qemu'
        with patch.object(api, 'stock_body', return_value=self.original):
            result = api.build(cfg, out, eg, qemu_prefix=True)
        self.assertTrue(result['qemu_only'])
        self.assertEqual((out/'qemu-window.json').read_bytes(), api.encoded(result))
        self.assertFalse((out/'bootstrap.bin').exists())
        self.assertFalse((out/'bootstrap.json').exists())
        raw = (out/'qemu-window.bin').read_bytes()
        self.assertEqual(result['image_sha256'], api.sha(raw))
        self.assertTrue(any(raw[:4096]))
        self.assertLessEqual(len(raw), 12288)

    def test_p1_is_opt_in_and_round_trips_only_with_its_own_layout(self):
        cfg = api.profile(self.cfg, p1=True)
        normal = api.profile(self.cfg)
        start, end, hook = api.windows(cfg)
        self.assertEqual((start, end, hook), (0x9c000, 0x9f000, 0xc06ef0))
        eg = self.raw.with_suffix('.bi')
        out = eg.parent/'p1'
        with self.assertRaisesRegex(ValueError, 'one reader layout'):
            api.build(cfg, out, eg, qemu_prefix=True)
        if not all(shutil.which(t) for t in ('clang','ld.lld','llvm-objcopy','llvm-nm')):
            self.skipTest('LLVM tools unavailable')
        original = bytes(hook+16)
        eg.write_bytes(api.member(original))
        with patch.object(api, 'stock_body', return_value=original):
            report = api.build(cfg, out, eg)
        self.assertTrue(report['p1'])
        self.assertEqual(report['flat_capacity'], 368*1024)
        self.assertEqual(report['loader_va'], hex(normal['loader']))
        raw = out/'bootstrap.bin'
        edited = api.insert(cfg, original, raw)
        self.assertEqual(report['window_sha256'], api.sha(edited[start:end]))
        delta = api.plugin(cfg, original, edited)
        self.assertEqual(api.replay(cfg, original, delta), edited)
        with self.assertRaises(ValueError):
            api.replay(normal, original, delta)
        with self.assertRaises(ValueError):
            api.insert(normal, original, raw)
        for pos in (start-1, start+4092, start+4096, end):
            bad = bytearray(edited)
            bad[pos] ^= 1
            with self.assertRaises(ValueError):
                api.validate_changes(cfg, original, bad)

    def test_changed_profile(self):
        edited = self.raw.with_suffix('.toml')
        edited.write_text(self.cfg.read_text().replace('0x401fd000', '0x401fc000'))
        with self.assertRaises(ValueError):
            api.profile(edited)

    def test_stable_a_requires_p1_and_timing(self):
        for p1, timing in ((False, False), (False, True), (True, False)):
            with self.subTest(p1=p1, timing=timing), self.assertRaisesRegex(ValueError, 'stable A'):
                api.build(api.profile(self.cfg, p1=p1), self.raw.parent/'unused',
                          self.raw, boot_timing=timing, stable_a=True)

    def test_stable_a_version_layout_and_replay(self):
        if not all(shutil.which(t) for t in ('clang','ld.lld','llvm-objcopy','llvm-nm')):
            self.skipTest('LLVM tools unavailable')
        cfg = api.profile(self.cfg, p1=True)
        start, end, hook = api.windows(cfg)
        original = bytes(hook+16)
        eg = self.raw.with_suffix('.bi')
        eg.write_bytes(api.member(original))
        for enabled, version in ((False, '0x00010800u'), (True, '0x00010940u')):
            out = eg.parent/version
            with self.subTest(enabled=enabled), patch.object(api, 'stock_body', return_value=original):
                report = api.build(cfg, out, eg, boot_timing=True, stable_a=enabled)
                header = (out/'card_boot_profile.h').read_text()
                self.assertEqual('#define FX_BOOT_STABLE_A 1' in header, enabled)
                self.assertIn('#define FX_BOOT_LOADER_VERSION '+version, header)
                if enabled and shutil.which('llvm-objdump'):
                    # A shared prologue can overwrite live LR before P1 checks
                    # the FILESRV caller. Check the actual AArch64 frame load.
                    code = subprocess.check_output(
                        ['llvm-objdump', '-d', '--disassemble-symbols=p1_read', out/'bootstrap.elf'],
                        text=True)
                    self.assertRegex(code, r'\bstp\s+x29, x30, \[sp')
                    self.assertRegex(code, r'\bldr\s+x\d+, \[x29, #(?:0x)?8\]')
                self.assertEqual(report['capacity'], 12288)
                self.assertLessEqual(report['loader_bytes'], report['capacity'])
                edited = api.insert(cfg, original, out/'bootstrap.bin')
                self.assertEqual(report['window_sha256'], api.sha(edited[start:end]))
                self.assertEqual(api.replay(cfg, original, api.plugin(cfg, original, edited)), edited)

    def test_bad_raw(self):
        for bad in (b'', b'diff', bytes(33)):
            self.raw.write_bytes(bad)
            with self.assertRaises(ValueError):
                api.insert(self.p, self.original, self.raw)

    def test_roundtrip(self):
        patch = api.plugin(self.p, self.original, self.body)
        body = api.replay(self.p, self.original, patch)
        self.assertEqual(body, self.body)
        self.assertEqual(body[16:20], b'test')
        self.assertEqual(api.crc_hqx(api.member(body), 0), 0)

    def test_upstream_member_patch(self):
        original = api.member(self.original)
        def patch(data):
            return serialize_v6(vendor='Nikon', model='Z6III', firmware=0x20001,
                                region='nor-eg', original=original, patched=data)
        edited = self.body + original[-2:]
        self.assertEqual(api.replay(self.p, self.original, patch(edited)), self.body)
        with self.assertRaises(ValueError):
            api.replay(self.p, self.original, patch(edited[:-1] + b'X'))
        with self.assertRaises(ValueError):
            api.replay(self.p, bytes([1]) + self.original[1:], patch(edited))

    def test_wrong_target(self):
        bad = serialize_v6(vendor='Nikon', model='Z6III', firmware=0x20000,
                           region='nor-eg', original=self.original, patched=self.body)
        with self.assertRaises(ValueError):
            api.replay(self.p, self.original, bad)

    def test_corrupt_or_wrong_base(self):
        patch = api.plugin(self.p, self.original, self.body)
        with self.assertRaises(ValueError):
            api.replay(self.p, self.original, patch[:-1])
        with self.assertRaises(ValueError):
            api.replay(self.p, self.body, patch)

    def test_forbidden_byte_even_with_valid_patch_digest(self):
        for off in (0, 15, 48, 63, 68, 95):
            body = bytearray(self.body)
            body[off] = 1
            patch = serialize_v6(vendor='Nikon', model='Z6III', firmware=0x20001,
                                 region='nor-eg', original=self.original, patched=body)
            with self.assertRaises(ValueError):
                api.replay(self.p, self.original, patch)

    def test_missing_hook_or_loader(self):
        for a, b in ((16, 48), (64, 68)):
            body = bytearray(self.body)
            body[a:b] = self.original[a:b]
            with self.assertRaises(ValueError):
                api.validate_changes(self.p, self.original, body)
