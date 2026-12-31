"""No Nikon inputs are needed for the mutation and rejection tests."""
from pathlib import Path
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

    def test_loader_version_source(self):
        self.assertEqual(api.LOADER_VERSION, 0x00010500)
        self.assertEqual(api.packed_loader_version('0.1.5-rc.2'), 0x00010582)
        for bad in ('', 'v0.1.5', '0.1', '0.1.256',
                    '0.1.5-alpha.0', '0.1.5-beta.64', '0.0.0'):
            with self.assertRaises(ValueError):
                api.packed_loader_version(bad)

    def test_build_always_writes_version_header(self):
        cfg = api.profile(self.cfg)
        eg = self.raw.with_suffix('.bi')
        eg.write_bytes(api.member(self.original))
        out = eg.parent/'build'
        with patch.object(api, 'stock_body', return_value=self.original), \
             patch.object(api, 'link_loader', return_value=b'test'):
            api.build(cfg, out, eg)
        asm = (out/'boot_trampoline.S').read_text()
        self.assertIn('.ascii "M6GL"', asm)
        self.assertIn(f'.word {api.LOADER_VERSION:#x}', asm)
        header = (out/'card_boot_profile.h').read_text()
        self.assertIn(f'#define FX_BOOT_LOADER_VERSION {api.LOADER_VERSION:#x}u', header)

    def test_version_header_validation(self):
        start, end, hook = api.windows(self.p)
        raw = bytearray(end-start)
        raw[:4] = api.branch(self.p['loader'], self.p['loader']+24)
        raw[4:8] = b'M6GL'
        raw[8:12] = api.LOADER_VERSION.to_bytes(4, 'little')
        raw[12:16] = bytes(4)
        path = self.raw.with_name('versioned.bin')
        path.write_bytes(raw)
        path.with_suffix('.json').write_bytes(api.encoded(api.manifest(self.p, bytes(raw), api.sha(self.original))))
        body = api.insert(self.p, self.original, path)
        for pos in (start, start+8, start+12):
            bad = bytearray(body)
            bad[pos] ^= 1
            with self.assertRaises(ValueError):
                api.validate_changes(self.p, self.original, bad)
        raw[:4] = api.branch(self.p['loader'], self.p['loader']+12)
        raw[4:16] = bytes(12)
        path.write_bytes(raw)
        path.with_suffix('.json').write_bytes(api.encoded(api.manifest(self.p, bytes(raw), api.sha(self.original))))
        api.insert(self.p, self.original, path)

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

    def test_changed_profile(self):
        edited = self.raw.with_suffix('.toml')
        edited.write_text(self.cfg.read_text().replace('0x401fd000', '0x401fc000'))
        with self.assertRaises(ValueError):
            api.profile(edited)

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
