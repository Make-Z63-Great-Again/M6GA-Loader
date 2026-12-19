import hashlib
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]/'host'))
import firmware_delta as d


class DeltaTests(unittest.TestCase):
    def test_sparse_boundaries(self):
        src = bytes(4*d.BLOCK)
        dst = bytearray(src)
        for i in (0, d.BLOCK-1, d.BLOCK, len(dst)-1):
            dst[i] = 42
        patch = d.create(src, dst)
        self.assertEqual(d.apply(src, patch), dst)
        self.assertEqual(patch, d.create(src, dst))

    def test_resize(self):
        for a, b in [(b'abc', b'a'), (b'a', b'abc'), (b'abc', b'abc'+bytes(90000)),
                     (b'123', bytes(70000)), (b'a', b'\0')]:
            self.assertEqual(d.apply(a, d.create(a, b)), b)

    def test_no_change_and_empty(self):
        for a, b in [(b'1', b'1'), (b'', b'1'), (b'1', b'')]:
            with self.assertRaises(ValueError):
                d.create(a, b)

    def test_corruption_and_wrong_base(self):
        patch = d.create(b'abc', b'ABC')
        for bad in (patch[:-1], patch+b'x', b'', b'x'+patch[1:]):
            with self.assertRaises(ValueError):
                d.apply(b'abc', bad)
        with self.assertRaises(ValueError):
            d.apply(b'abd', patch)

    def test_invalid_records_and_digest(self):
        body = d.create(b'abc', b'ABC')[:-d.CHECKSUM]
        head = body[:d.HEADER.size]
        for forged in (head+b'x', head+d.RECORD.pack(1, 3)+b'abc',
                       body+body[d.HEADER.size:], body[:-1]+b'x', head+d.RECORD.pack(0, 0)):
            with self.assertRaises(ValueError):
                d.apply(b'abc', forged+hashlib.sha256(forged).digest())

    def test_failures_leave_files_intact(self):
        with tempfile.TemporaryDirectory() as path:
            base, patch, out = [Path(path)/name for name in ('base', 'patch', 'out')]
            base.write_bytes(b'abc')
            cfg = dict(package_sha256=d.sha(b'abc'))
            patch.write_bytes(b'bad')
            with self.assertRaises(ValueError):
                d.run(cfg, base, out, patch=patch)
            self.assertFalse(out.exists())
            patch.write_bytes(d.create(b'abc', b'def'))
            with self.assertRaises(FileExistsError):
                d.run(cfg, base, base, patch=patch)
            self.assertEqual(base.read_bytes(), b'abc')
            with self.assertRaises(ValueError):
                d.run(dict(package_sha256='wrong'), base, out, patch=patch)
            self.assertFalse(out.exists())
