"""Host packer and real C transport tests using synthetic files."""
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT/'host'))
from card_payload import (ADDRESS, CAPACITY, FILE_MAX_BYTES, HEADER, HEADER_MAX, HEADER_PREFIX,
                          PIE_HEADER, crc32_file, pack, pack_pie, parse_header)


class CardPayloadTests(unittest.TestCase):
    def test_mmu_roots(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp)/'mmu'
            subprocess.run([shutil.which('clang') or 'cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-Wconversion',
                            '-Iinclude', '-Isrc', 'tests/mmu_fixture.c', '-o', exe], cwd=ROOT, check=True)
            subprocess.run([exe], check=True)

    def test_format_and_bounds(self):
        image = bytes.fromhex('1f2003d5c0035fd6')
        prefix = struct.pack('<4sIIII',b'FNB3',24,8,4,0)
        crc = zlib.crc32(image,zlib.crc32(prefix)) & 0xffffffff
        packed = pack(image,4)
        self.assertEqual(packed,prefix+struct.pack('<I',crc)+image)
        self.assertEqual(crc32_file(packed),crc)
        parsed = parse_header(packed)
        self.assertEqual((parsed['magic'],parsed['header_bytes'],parsed['image_bytes'],parsed['entry_offset'],parsed['flags'],parsed['image']),
                         ('FNB3',24,8,4,0,image))
        # Forward-compatible extended FNB3 header with advisory upper flag.
        extra = b'META1234'
        ext = pack(image,4,flags=0x00010000,extra_header=extra)
        parsed_ext = parse_header(ext)
        self.assertEqual((parsed_ext['header_bytes'],parsed_ext['flags'],parsed_ext['extra_header'],parsed_ext['image']),
                         (32,0x00010000,extra,image))
        # Corrupting extra header bytes or flags breaks CRC.
        bad_extra = bytearray(ext); bad_extra[26] ^= 1
        with self.assertRaises(ValueError):
            parse_header(bytes(bad_extra))
        # Mandatory lower flags fail closed (bit 1 is unknown; bit 0 requires FPI1 header).
        mand = pack(image,4,flags=2,allow_mandatory_flags=True)
        with self.assertRaises(ValueError):
            parse_header(mand)
        with self.assertRaises(ValueError):
            pack(image,4,flags=2)
        with self.assertRaises(ValueError):
            pack(image,4,flags=1)
        with self.assertRaises(ValueError):
            pack(image,4,extra_header=b'12')
        with self.assertRaises(ValueError):
            pack(image,4,extra_header=bytes(HEADER_MAX - HEADER.size + 4))
        # Legacy FNB1 and pre-release draft FNB2 magics are rejected.
        for bad_magic in (b'FNB1', b'FNB2'):
            with self.assertRaises(ValueError):
                parse_header(bad_magic + packed[4:])
        for entry in (-4,2,8):
            with self.assertRaises(ValueError):
                pack(image,entry)
        for size in (3,CAPACITY+1):
            with self.assertRaises(ValueError):
                pack(bytes(size),0)
        header = (ROOT/'include/fenestra_card_payload.h').read_text(encoding='ascii')
        self.assertIn(f'FX_CARD_PAYLOAD_ADDRESS {ADDRESS:#x}',header)
        self.assertIn(f'FX_CARD_PAYLOAD_CAPACITY {CAPACITY:#x}',header)
        self.assertIn(f'FX_CARD_PAYLOAD_HEADER_BYTES {HEADER.size}u',header)
        self.assertIn(f'FX_CARD_PAYLOAD_HEADER_MAX {HEADER_MAX}u',header)

    def test_pie_file_limit_includes_headers_and_relocations(self):
        size = FILE_MAX_BYTES - HEADER.size - PIE_HEADER.size
        image = bytes(size)
        raw = pack_pie(image,4096,size-4096,size-4096,[],0)
        self.assertEqual(len(raw), FILE_MAX_BYTES)
        self.assertEqual(parse_header(raw)['image_bytes'], size)
        with self.assertRaisesRegex(ValueError, '16 MiB'):
            pack_pie(image,4096,size-4096,size-4096,[0],0)
        with self.assertRaisesRegex(ValueError, '16 MiB'):
            parse_header(raw+b'x')

    def test_pie_relocations_must_be_strictly_increasing(self):
        for relocs in ([8,8],[16,8]):
            with self.assertRaisesRegex(ValueError, 'relocation'):
                pack_pie(bytes(4096),4096,0,0,relocs,0)
        raw = pack_pie(bytes(4096),4096,0,0,[0,8],0)
        self.assertEqual(parse_header(raw)['pie']['reloc_count'], 2)
        bad = bytearray(raw)
        bad[-4:] = bad[-8:-4]
        struct.pack_into('<I',bad,HEADER_PREFIX.size,crc32_file(bad))
        with self.assertRaisesRegex(ValueError, 'relocation'):
            parse_header(bad)

    def run_boot_fixture(self, name, *flags):
        with tempfile.TemporaryDirectory() as folder:
            binary = Path(folder)/(name+'.exe')
            subprocess.run([shutil.which('clang') or 'gcc', '-std=c11', '-Wall', '-Wextra',
                            '-Werror', '-Wconversion', '-Wshadow', '-Iinclude',
                            *flags,
                            f'tests/boot_{name}_fixture.c', '-o', str(binary)],
                           cwd=ROOT, check=True, timeout=60)
            subprocess.run([binary], check=True, timeout=10)

    def test_boot_lifecycle(self):
        self.run_boot_fixture('lifecycle')

    def test_boot_lifecycle_p1(self):
        self.run_boot_fixture('lifecycle', '-DFX_BOOT_P1=1')

    def test_boot_lifecycle_stable_a(self):
        self.run_boot_fixture('lifecycle', '-DFX_BOOT_P1=1', '-DFX_BOOT_STABLE_A=1', '-DFX_BOOT_TIMING=1')

    def test_boot_prefetch(self):
        self.run_boot_fixture('prefetch', '-pthread')

    def test_boot_prefetch_stable_a(self):
        self.run_boot_fixture('prefetch', '-pthread', '-DFX_BOOT_STABLE_A=1', '-DFX_BOOT_TIMING=1')

    def test_boot_window(self):
        self.run_boot_fixture('window')

    def test_native_reader_and_packer(self):
        compiler = shutil.which('clang') or shutil.which('gcc')
        if not compiler:
            self.fail('Clang or GCC is required for the card reader fixture')
        with tempfile.TemporaryDirectory(prefix='card-payload-') as tmp:
            folder = Path(tmp)
            binary = folder/'fixture.exe'
            compiled = subprocess.run([compiler,'-std=c11','-Wall','-Wextra','-Werror','-Wconversion',
                '-Wshadow','-I','include','src/card_payload.c','src/memory.c','tests/card_payload_fixture.c',
                '-o',str(binary)],cwd=ROOT,capture_output=True,text=True,errors='replace',timeout=120)
            self.assertEqual(compiled.returncode,0,compiled.stdout+compiled.stderr)
            fixture = subprocess.run([str(binary)],cwd=ROOT,capture_output=True,text=True,timeout=10)
            self.assertEqual(fixture.returncode,0,fixture.stdout+fixture.stderr)
            raw, card_file = folder/'entry.raw',folder/'BOOT.BIN'
            image = bytes.fromhex('c0035fd6')
            raw.write_bytes(image)
            from card_payload import write
            write(raw, 0, card_file)
            self.assertEqual(card_file.read_bytes(), pack(image, 0))
            with self.assertRaises(FileExistsError):
                write(raw, 0, card_file)
