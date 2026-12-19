import binascii
import hashlib
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import rsa, padding

sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
import ng_tool as z

class Z6iiiFolderTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.key=rsa.generate_private_key(public_exponent=65537,key_size=2048)
        cls.mat=bytes(range(48))
        cls.constants=bytes(range(31))+b'\xb3' + b'12345678' + bytes(range(256)) + bytes(reversed(range(256)))
        assert len(cls.constants)==z.CONSTANTS_LEN
        cls.keyfile_pem=cls.key.private_bytes(serialization.Encoding.PEM,serialization.PrivateFormat.PKCS8,serialization.NoEncryption())

    def setUp(self):
        self.dir=tempfile.TemporaryDirectory()
        self.addCleanup(self.dir.cleanup)
        self.root=Path(self.dir.name)
        self.keyfile=self.root/'private.pem';self.keyfile.write_bytes(self.keyfile_pem)
        self.fw=self.root/'official.bin';self.fw.write_bytes(self.build_original())
        self.mock=patch.object(z,'constants_from_eg',return_value=self.constants)
        self.mock.start();self.addCleanup(self.mock.stop)

    @classmethod
    def build_original(cls):
        parts=[];off=48+32*2;entries=[]
        for name,body in [('eg_test.bi','设定菜单'.encode('utf-16-le')+b' A'),('li_test.bi',b'LINUX-FAKE')]:
            c=body+z.crc(body).to_bytes(2,'big')
            entries.append(name.encode().ljust(16,b'\0')+off.to_bytes(4,'big')+len(c).to_bytes(4,'big')+bytes(8))
            parts.append(c);off+=len(c)
        inner=b'This inner prefix is opaque data'[:32] + (0).to_bytes(2,'big')+ (2).to_bytes(2,'big')+(48+32*2).to_bytes(4,'big')+bytes(8)+b''.join(entries)+b''.join(parts)
        assert len(inner[:32])==32
        inner+=z.crc(inner).to_bytes(2,'big')+bytes(14)
        h=bytearray(608);h[:32]=cls.constants[:32]
        h[32:288]=cls.key.public_key().encrypt(cls.mat,padding.PKCS1v15())
        h[288:544]=bytes(range(256))
        h[544:576]=cls.constants[:32][::-1]
        h[576:596]=hashlib.sha1(inner+z.salt(cls.constants)).digest()
        h[596:608]=bytes(range(12))
        return bytes(h)+inner[:32]+z.crypt(inner[32:],cls.mat,32)

    def test_unpack_repack_byte_exact_without_original(self):
        raw=self.fw.read_bytes();p=z.decode_package(raw,self.key)
        folder=self.root/'unpacked';z.write_folder(p,folder)
        self.fw.unlink()  # Proves no original encrypted file is needed for repack.
        new,report=z.rebuild(folder,self.key)
        self.assertEqual(raw,new)
        self.assertTrue(report['byte_exact_original'])
        self.assertFalse(report['camera_install_or_boot_verified'])
        self.assertEqual((folder/'header.bin').stat().st_size,608)
        self.assertEqual((folder/'format-constants.bin').stat().st_size,552)
        self.assertEqual((folder/'trailer.bin').stat().st_size,16)
        m=json.loads((folder/'manifest.json').read_text())
        self.assertEqual(len(m['components']),2)


    def test_resize_binary_component(self):
        folder=self.root/'unpacked';z.write_folder(z.decode_package(self.fw.read_bytes(),self.key),folder)
        path=folder/'components'/'li_test.bi';body=path.read_bytes()[:-2]+bytes(501)
        path.write_bytes(body+bytes(2)) # replacement leaves 2-byte CRC placeholder
        out,report=z.rebuild(folder,self.key)
        parsed=z.decode_package(out,self.key)
        self.assertEqual(len(parsed['components'][1]['bytes']),len(body)+2)
        self.assertEqual(parsed['components'][1]['bytes'][:-2],body)

    def test_wrong_rsa_rejected(self):
        other=rsa.generate_private_key(public_exponent=65537,key_size=2048)
        with self.assertRaises(z.FormatError):z.decode_package(self.fw.read_bytes(),other)

    def test_header_mutation_rejected(self):
        raw=bytearray(self.fw.read_bytes());raw[0]^=1
        with self.assertRaisesRegex(z.FormatError,'MODEL_HEADER_MISMATCH'):z.decode_package(bytes(raw),self.key)

    def test_component_mutation_rejected(self):
        raw=bytearray(self.fw.read_bytes());raw[-25]^=1
        with self.assertRaises(z.FormatError):z.decode_package(bytes(raw),self.key)

    def test_wrong_sha_rejected(self):
        raw=bytearray(self.fw.read_bytes());raw[577]^=1
        with self.assertRaisesRegex(z.FormatError,'PACKAGE_SHA1_MISMATCH'):z.decode_package(bytes(raw),self.key)

    def test_folder_header_tamper_rejected(self):
        folder=self.root/'unpacked';z.write_folder(z.decode_package(self.fw.read_bytes(),self.key),folder)
        header=folder/'header.bin';b=bytearray(header.read_bytes());b[596]^=1;header.write_bytes(b)
        with self.assertRaisesRegex(z.FormatError,'IMMUTABLE_METADATA_MODIFIED'):z.rebuild(folder,self.key)

    def test_folder_path_traversal_rejected(self):
        folder=self.root/'unpacked';z.write_folder(z.decode_package(self.fw.read_bytes(),self.key),folder)
        mf=folder/'manifest.json';o=json.loads(mf.read_text());o['components'][0]['path']='../../steal';mf.write_text(json.dumps(o))
        with self.assertRaisesRegex(z.FormatError,'UNSAFE_COMPONENT_PATH'):z.rebuild(folder,self.key)



    def test_ctr_offset_nist(self):
        from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
        m=bytes.fromhex('603deb1015ca71be2b73aef0857d77811f352c073b6108d72d9810a30914dff4f0f1f2f3f4f5f6f7f8f9fafbfcfdfeff')
        self.assertEqual(z.crypt(bytes.fromhex('6bc1bee22e409f96e93d7e117393172a'),m,0).hex(),'601ec313775789a5b7a7f504bbf3d228')
        whole=z.crypt(bytes(70),m,0)
        self.assertEqual(z.crypt(bytes(31),m,19),whole[19:50])

    def test_crc_vector(self):self.assertEqual(z.crc(b'123456789'),0x31C3)

    def test_wrong_folder_count_refuse(self):
        folder=self.root/'unpacked';z.write_folder(z.decode_package(self.fw.read_bytes(),self.key),folder)
        mf=folder/'manifest.json';o=json.loads(mf.read_text());o['components']=[];mf.write_text(json.dumps(o))
        with self.assertRaisesRegex(z.FormatError,'COMPONENT_COUNT'):z.rebuild(folder,self.key)

    def test_crypto_cli_has_no_text_commands(self):
        proc=subprocess.run([sys.executable,str(Path(z.__file__)),'--help'],
                            capture_output=True,text=True,check=True)
        for cmd in ('unpack','repack','inspect-folder'):
            self.assertIn(cmd,proc.stdout)
        for cmd in ('scan-text','patch-text','probe-text-layout','patch-text-resize'):
            self.assertNotIn(cmd,proc.stdout)

    def test_cli_unpack_repack_with_synthetic_eg_hook_absent(self):
        # CLI intentionally cannot accept unqualified synthetic 'EG' as an official
        # firmware; no fail-open / --skip-check bypass is provided.
        proc=subprocess.run([sys.executable,str(Path(z.__file__)),'unpack','--firmware',str(self.fw),'--rsa-key',str(self.keyfile),'--output',str(self.root/'bad')],capture_output=True,text=True)
        self.assertNotEqual(proc.returncode,0)
        self.assertIn('EG_FORMAT_CONSTANTS_OUT_OF_RANGE',proc.stderr)

if __name__=='__main__':unittest.main()

class DefaultOutputTests(unittest.TestCase):
    setUpClass = classmethod(Z6iiiFolderTests.setUpClass.__func__)
    setUp = Z6iiiFolderTests.setUp
    build_original = classmethod(Z6iiiFolderTests.build_original.__func__)
    # Exercise real synthetic crypto/filesystem I/O from an unrelated CWD.
    def test_default_paths_are_repo_relative(self):
        self.assertEqual(z.default_output('unpack', Path('/tmp/Z_6_3_0200.bin')), Path(z.__file__).resolve().parents[1] / 'Z_6_3_0200')
        self.assertEqual(z.default_output('repack', Path('/tmp/Z_6_3_0200')), Path(z.__file__).resolve().parents[1] / 'fw_repacked/Z_6_3_0200_patched.bin')

    def test_default_cli_roundtrip_and_no_overwrite(self):
        import os
        before = Path.cwd()
        try:
            os.chdir(self.root)
            with patch.object(z, 'REPO_ROOT', self.root / 'repo'), patch.object(z, 'printj'):
                z.main(['unpack', '--firmware', str(self.fw), '--rsa-key', str(self.keyfile)])
                folder = self.root / 'repo' / self.fw.stem
                z.main(['repack', '--input', str(folder), '--rsa-key', str(self.keyfile)])
                out = self.root / 'repo/fw_repacked' / f'{self.fw.stem}_patched.bin'
                self.assertEqual(out.read_bytes(), self.fw.read_bytes())
                with self.assertRaisesRegex(z.FormatError, "OUTPUT_ALREADY_EXISTS"):
                    z.main(['repack', '--input', str(folder), '--rsa-key', str(self.keyfile)])
        finally:
            os.chdir(before)

    def test_explicit_output_aliases(self):
        for flag in ('-o', '--out', '--output'):
            folder = self.root / flag.strip('-')
            with patch.object(z, 'printj'):
                z.main(['unpack', '--firmware', str(self.fw), '--rsa-key', str(self.keyfile), flag, str(folder)])
                out = folder / 'nested/result.bin'
                z.main(['repack', '--input', str(folder), '--rsa-key', str(self.keyfile), flag, str(out)])
                self.assertEqual(out.read_bytes(), self.fw.read_bytes())

    def test_aes_key_roundtrip_without_rsa(self):
        aes_raw = self.root / 'aes.bin'
        aes_raw.write_bytes(self.mat)
        aes_hex = self.root / 'aes.hex'
        aes_hex.write_text(self.mat.hex() + '\n')
        for idx, kf in enumerate((aes_raw, aes_hex)):
            folder = self.root / f'aes_unpack_{idx}'
            out = self.root / f'aes_repack_{idx}.bin'
            with patch.object(z, 'printj'):
                z.main(['unpack', '--firmware', str(self.fw), '--aes-key', str(kf), '-o', str(folder)])
                z.main(['repack', '--input', str(folder), '--aes-key', str(kf), '-o', str(out)])
            self.assertEqual(out.read_bytes(), self.fw.read_bytes())

class DynamicConstantsTests(unittest.TestCase):
    def test_dynamic_constants_from_shifted_eg_anchor(self):
        prefix = bytes(range(1, 33))
        seed = b'SEED1234'
        table1 = bytes((i * 7) & 0xFF for i in range(256))
        table2 = bytes((i * 13 + 5) & 0xFF for i in range(256))
        encoded_prefix = bytes(x ^ 0x35 for x in prefix)
        # Place salt tables and XOR-0x35 prefix at arbitrary non-C2.00 offsets.
        eg = (
            b'\xaa' * 1024
            + table2
            + table1
            + b'\x00\x00'
            + seed
            + b'\x00' * 16
            + z.FIRMWARE_CHK_ANCHOR
            + b'\xbb' * 4096
            + encoded_prefix
            + b'\xcc' * 512
        )
        got = z.constants_from_eg(eg, expected_prefix=prefix)
        self.assertEqual(got, prefix + seed + table1 + table2)
        with self.assertRaisesRegex(z.FormatError, 'MODEL_HEADER_MISMATCH'):
            z.constants_from_eg(eg, expected_prefix=b'\xff' * 32)
        with self.assertRaisesRegex(z.FormatError, 'EG_FORMAT_CONSTANTS_AMBIGUOUS'):
            z.constants_from_eg(eg + eg, expected_prefix=prefix)

    def test_dynamic_salt_resolution_for_other_models(self):
        import hashlib
        constants = (
            bytes(range(31)) + b'\xb3'
            + b'SEED1234'
            + bytes((i * 11 + 3) & 0xFF for i in range(256))
            + bytes((i * 19 + 7) & 0xFF for i in range(256))
        )
        inner = b'synthetic-inner-body-for-other-model'
        # Simulate another camera model and selector (not Z6_3 / 0x454).
        other_salt = z.salt(constants, model=b'ZR__', selector=0x512)
        self.assertNotEqual(other_salt, z.salt(constants))
        expected_sha1 = hashlib.sha1(inner + other_salt).digest()
        resolved = z.resolve_package_salt(inner, constants, expected_sha1)
        self.assertEqual(resolved, other_salt)
        with self.assertRaisesRegex(z.FormatError, 'PACKAGE_SHA1_MISMATCH'):
            z.resolve_package_salt(inner, constants, b'\x00' * 20)

    def test_detect_eg_identity_and_canonical_default_output(self):
        eg = (
            b'\x00' * 128
            + b'Engine %s - %d\x00Ver.02.01.i0\x00'
            + b'\x00' * 128
            + b'EG2010_?????????\x00Z6_3_???.BIN\x00'
        )
        ident = z.detect_eg_identity('eg2010_0201i0.bi', eg)
        self.assertEqual(ident['product_id'], '2010')
        self.assertEqual(ident['model_code'], 'Z6_3')
        self.assertEqual(ident['version_string'], 'Ver.02.01.i0')
        self.assertEqual(ident['version_short'], '0201')
        self.assertEqual(ident['canonical_stem'], 'Z6_3_0201')
        # Even if the input .bin was renamed to anything, default_output uses EG identity.
        self.assertEqual(
            z.default_output('unpack', Path('/tmp/renamed_random.bin'), ident),
            z.REPO_ROOT / 'Z6_3_0201',
        )
        self.assertEqual(
            z.default_output('repack', Path('/tmp/any_folder'), ident),
            z.REPO_ROOT / 'fw_repacked' / 'Z6_3_0201_patched.bin',
        )

class AlignedContainerTests(unittest.TestCase):
    """Exercise real padding, encryption, folder metadata and resized payloads."""
    setUpClass = classmethod(Z6iiiFolderTests.setUpClass.__func__)
    setUp = Z6iiiFolderTests.setUp
    @classmethod
    def build_original(cls):
        raw = Z6iiiFolderTests.build_original.__func__(cls)
        inner = raw[608:640] + z.crypt(raw[640:], cls.mat, 32)
        count = 2
        cursor = 48 + 32 * count
        records, payload = [], []
        for i in range(count):
            record = inner[48 + 32*i:80 + 32*i]
            offset = int.from_bytes(record[16:20], 'big')
            length = int.from_bytes(record[20:24], 'big')
            pad = bytes((-cursor) % 16)
            payload.append(pad)
            cursor += len(pad)
            records.append(record[:16] + cursor.to_bytes(4, 'big') + record[20:])
            payload.append(inner[offset:offset+length])
            cursor += length
        inner = inner[:48] + b''.join(records) + b''.join(payload) + bytes((-cursor) % 16)
        inner += z.crc(inner).to_bytes(2, 'big') + bytes(14)
        header = bytearray(raw[:608])
        header[576:596] = hashlib.sha1(inner + z.salt(cls.constants)).digest()
        return bytes(header) + inner[:32] + z.crypt(inner[32:], cls.mat, 32)

    def test_alignment_manifest_and_padding(self):
        pkg = z.decode_package(self.fw.read_bytes(), self.key)
        self.assertEqual(pkg['component_alignment'], 16)
        self.assertTrue(pkg['components'][1]['padding_before_hex'])
        self.assertTrue(pkg['tail_padding_hex'])
        folder = self.root/'aligned'
        manifest = z.write_folder(pkg, folder)
        self.assertEqual(manifest['component_alignment'], 16)
        self.assertEqual(manifest['tail_padding_hex'], pkg['tail_padding_hex'])
        self.assertEqual(z.rebuild(folder, self.key)[0], self.fw.read_bytes())

    def test_resize_realigns_following_components_and_trailer(self):
        folder = self.root/'aligned'
        z.write_folder(z.decode_package(self.fw.read_bytes(), self.key), folder)
        path = folder/'components/eg_test.bi'
        path.write_bytes(path.read_bytes()[:-2] + b'new bytes' + bytes(2))
        raw, report = z.rebuild(folder, self.key)
        pkg = z.decode_package(raw, self.key)
        self.assertTrue(report['components'][0]['changed'])
        self.assertEqual(pkg['component_alignment'], 16)
        self.assertTrue(all(item['relative'] % 16 == 0 for item in pkg['components']))
        self.assertEqual((len(pkg['inner']) - z.TRAILER_LEN) % 16, 0)

    def test_nonzero_padding_rejected_even_with_valid_package_crc(self):
        raw = self.fw.read_bytes()
        inner = bytearray(raw[608:640] + z.crypt(raw[640:], self.mat, 32))
        first_end = int.from_bytes(inner[64:68], 'big') + int.from_bytes(inner[68:72], 'big')
        inner[first_end] = 1
        inner[-16:-14] = z.crc(inner[:-16]).to_bytes(2, 'big')
        with self.assertRaisesRegex(z.FormatError, 'NONZERO_ALIGNMENT_PADDING'):
            z.parse_plain(inner, len(raw))

    def test_alignment_metadata_tampering_rejected(self):
        folder = self.root/'aligned'
        z.write_folder(z.decode_package(self.fw.read_bytes(), self.key), folder)
        path = folder/'manifest.json'
        manifest = json.loads(path.read_text())
        manifest['components'][1]['padding_before_hex'] = '01'
        path.write_text(json.dumps(manifest))
        with self.assertRaisesRegex(z.FormatError, 'INVALID_MANIFEST_PADDING'):
            z.rebuild(folder, self.key)

class PaddingCompatibilityTests(unittest.TestCase):
    setUpClass = classmethod(Z6iiiFolderTests.setUpClass.__func__)
    setUp = Z6iiiFolderTests.setUp
    build_original = classmethod(Z6iiiFolderTests.build_original.__func__)
    def test_legacy_manifest_without_padding_fields(self):
        folder = self.root/'legacy'
        z.write_folder(z.decode_package(self.fw.read_bytes(), self.key), folder)
        path = folder/'manifest.json'
        manifest = json.loads(path.read_text())
        del manifest['component_alignment']
        del manifest['tail_padding_hex']
        for item in manifest['components']:
            del item['padding_before_hex']
        path.write_text(json.dumps(manifest))
        self.assertEqual(z.rebuild(folder, self.key)[0], self.fw.read_bytes())

    def test_extra_tail_padding_rejected(self):
        raw = self.fw.read_bytes()
        inner = raw[608:640] + z.crypt(raw[640:], self.mat, 32)
        body = inner[:-16] + bytes(32)
        inner = body + z.crc(body).to_bytes(2, 'big') + bytes(14)
        with self.assertRaisesRegex(z.FormatError, 'UNSUPPORTED_COMPONENT_ALIGNMENT|INVALID_TAIL_PADDING'):
            z.parse_plain(inner, len(inner) + z.OUTER_LEN)

    def test_extract_only_and_loader_seed_override(self):
        import hashlib
        # Build a package whose outer SHA-1 uses a different 8-byte LOADER seed.
        custom_seed = bytes.fromhex('0102030405060708')
        custom_const = self.constants[:32] + custom_seed + self.constants[40:]
        raw = bytearray(self.fw.read_bytes())
        inner = bytes(raw[608:640]) + z.crypt(bytes(raw[640:]), self.mat, 32)
        raw[576:596] = hashlib.sha1(inner + z.salt(custom_const)).digest()
        alt_fw = self.root / 'alt_seed.bin'
        alt_fw.write_bytes(bytes(raw))

        # Default unpack fails closed; --extract-only succeeds and refuses repack.
        with self.assertRaisesRegex(z.FormatError, 'PACKAGE_SHA1_MISMATCH'):
            z.decode_package(bytes(raw), self.key)
        ex_dir = self.root / 'ex_only'
        with patch.object(z, 'printj'):
            z.main(['unpack', '--firmware', str(alt_fw), '--rsa-key', str(self.keyfile), '--extract-only', '-o', str(ex_dir)])
        with self.assertRaisesRegex(z.FormatError, 'OUTER_SHA1_UNVERIFIED_REPACK_REFUSED'):
            z.rebuild(ex_dir, self.key)

        # Providing --loader-seed validates outer SHA-1 and allows byte-exact repack.
        ok_dir = self.root / 'with_seed'
        repacked = self.root / 'with_seed_repacked.bin'
        with patch.object(z, 'printj'):
            z.main(['unpack', '--firmware', str(alt_fw), '--rsa-key', str(self.keyfile), '--loader-seed', custom_seed.hex(), '-o', str(ok_dir)])
            z.main(['repack', '--input', str(ok_dir), '--rsa-key', str(self.keyfile), '-o', str(repacked)])
        self.assertEqual(repacked.read_bytes(), bytes(raw))
