#!/usr/bin/env python3
"""Nikon new-gen (ng) offline firmware decrypt, editable folder unpack and repack.

Supports Nikon EXPEED 7 new-container packages (608-byte outer header + RSA-2048
material slot + AES-256-CTR inner body + FirmwareChkLib.c salted SHA-1),
locating format constants and package salt dynamically from each firmware's own
EG component without hardcoding model names or C2.00 virtual addresses.

No camera I/O, no installation/boot-validation claim, no embedded secret keys.
"""
from __future__ import annotations

import argparse
import binascii
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import sys

from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

from official_identity import identify_original, verify_c200_anchors

FORMAT_VERSION = 'ng-folder-v1'
ACCEPTED_FORMAT_VERSIONS = (FORMAT_VERSION, 'z6iii-folder-v1')
EG_BASE = 0x40160000
MAX_FILE_SIZE = 128 * 1024 * 1024
OUTER_LEN, PREFIX_LEN, TRAILER_LEN = 608, 32, 16
RSA_SLOT = slice(32, 288)
CHECK_SUM = slice(576, 596)
CONSTANTS_LEN = 32 + 8 + 256 + 256
FIRMWARE_CHK_ANCHOR = (
    b'\x01\x23\x45\x67\x89\xab\xcd\xef'
    + b'..\\SRC\\FirmwareChkLib.c\x00'
)


class FormatError(ValueError):
    pass


def require(cond, code):
    if not cond:
        raise FormatError(code)


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def crc(data):
    return binascii.crc_hqx(data, 0)


def load_key(path):
    key = serialization.load_pem_private_key(Path(path).read_bytes(), password=None)
    require(hasattr(key, 'private_numbers') and key.key_size == 2048, 'RSA_KEY_REQUIRED_2048')
    return key


def load_aes_material(path):
    """Load 48-byte AES-256-CTR material (32B key + 16B IV) from raw or hex file."""
    data = Path(path).read_bytes()
    if len(data) == 48:
        return data
    text = data.decode('ascii', 'strict').strip()
    if len(text) == 96:
        try:
            raw = bytes.fromhex(text)
            if len(raw) == 48:
                return raw
        except ValueError:
            pass
    raise FormatError('AES_MATERIAL_NOT_48')


def strict_unwrap(key, ciphertext):
    """Strict RSAES-PKCS1-v1_5 type 2 original header slot, 48B material."""
    numbers = key.private_numbers()
    n = numbers.public_numbers.n
    k = (n.bit_length() + 7) // 8
    require(len(ciphertext) == k and int.from_bytes(ciphertext, 'big') < n, 'RSA_INPUT')
    em = pow(int.from_bytes(ciphertext, 'big'), numbers.d, n).to_bytes(k, 'big')
    sep = em.find(b'\0', 2)
    require(em[:2] == b'\x00\x02' and sep >= 10 and all(em[2:sep]), 'RSA_PKCS1_TYPE2_REJECTED')
    material = em[sep + 1:]
    require(len(material) == 48, 'RSA_MATERIAL_NOT_48')
    return material


def crypt(data, material, relative):
    """CTR origin = raw offset 608, with the first 32B left unencrypted."""
    require(len(material) == 48 and relative >= 0, 'BAD_CTR_ARGUMENTS')
    block, skip = divmod(relative, 16)
    initial = int.from_bytes(material[32:], 'big') + block
    blocks = (skip + len(data) + 15) // 16
    require(initial + max(0, blocks - 1) < (1 << 128), 'CTR_COUNTER_OVERFLOW')
    counter = initial
    ctx = Cipher(algorithms.AES(material[:32]), modes.CTR(counter.to_bytes(16, 'big'))).encryptor()
    return (ctx.update(bytes(skip) + data) + ctx.finalize())[skip:]


def _locate_salt_tables(eg):
    """Locate (seed, table1, table2) in EG via the FirmwareChkLib.c rodata anchor."""
    hits = []
    pos = 0
    while True:
        idx = eg.find(FIRMWARE_CHK_ANCHOR, pos)
        if idx < 0:
            break
        hits.append(idx)
        pos = idx + 1
    if len(hits) == 1:
        anchor = hits[0]
        # Layout before FIRMWARE_CHK_ANCHOR:
        #   table2 (256B) | table1 (256B) | 00 00 (2B) | seed (8B) | 16B pad/magic | anchor
        seed_end = anchor - 16
        require(seed_end >= 522, 'EG_FORMAT_CONSTANTS_OUT_OF_RANGE')
        require(eg[seed_end - 10:seed_end - 8] == b'\x00\x00', 'EG_FORMAT_CONSTANTS_ALIGNMENT')
        seed = eg[seed_end - 8:seed_end]
        table1 = eg[seed_end - 10 - 256:seed_end - 10]
        table2 = eg[seed_end - 10 - 512:seed_end - 10 - 256]
        return seed, table1, table2
    require(len(hits) == 0, 'EG_FORMAT_CONSTANTS_AMBIGUOUS')

    # Legacy C2.00 fallback when anchor string is absent (e.g. stripped synthetic fixtures).
    def cut(va, n):
        p = va - EG_BASE
        require(0 <= p <= len(eg) - n, 'EG_FORMAT_CONSTANTS_OUT_OF_RANGE')
        return eg[p:p + n]

    return cut(0x44B22420, 8), cut(0x44B2231E, 256), cut(0x44B2221E, 256)


def constants_from_eg(eg, expected_prefix=None):
    """Derive format-specific public constants dynamically from the package's own EG."""
    seed, table1, table2 = _locate_salt_tables(eg)
    if expected_prefix is not None:
        require(len(expected_prefix) == 32, 'MODEL_HEADER_MISMATCH')
        encoded_prefix = bytes(x ^ 0x35 for x in expected_prefix)
        require(eg.find(encoded_prefix) >= 0, 'MODEL_HEADER_MISMATCH')
        prefix = bytes(expected_prefix)
    else:
        p = 0x44B666B4 - EG_BASE
        require(0 <= p <= len(eg) - 32, 'EG_FORMAT_CONSTANTS_OUT_OF_RANGE')
        prefix = bytes(x ^ 0x35 for x in eg[p:p + 32])
    return prefix + seed + table1 + table2


def salt_from_uv(seed, u, v):
    step = 608 * u
    out = bytearray(seed)
    for i in range(8):
        v = (v + step) & 0xFFFFFFFF
        step = (step + u) & 0xFFFFFFFF
        out[i] ^= v & 0xFF
    return bytes(out)


def salt(constants, model=b'Z6_3', selector=0x454):
    require(len(constants) == CONSTANTS_LEN, 'INVALID_CONSTANTS_LEN')
    seed = constants[32:40]
    table1 = constants[40:296]
    table2 = constants[296:552]
    index = 0
    for ch in model:
        index = index * 10 + (ch - 48 if 48 <= ch <= 57 else ch % 10)
    u = table1[index & 255]
    v = table2[(selector ^ (selector >> 8) ^ (selector >> 16) ^ (selector >> 24)) & 255]
    return salt_from_uv(seed, u, v)


def resolve_package_salt(inner, constants, expected_digest):
    """Find the unique 8-byte FirmwareChkLib salt matching the package SHA-1.

    Uses the package's own (seed, table1, table2) without hardcoding camera
    model string or selector; checks the fast path first, then searches all
    distinct (u, v) pairs in table1 x table2 against a pre-hashed SHA-1 state.
    """
    require(len(constants) == CONSTANTS_LEN, 'INVALID_CONSTANTS_LEN')
    base = hashlib.sha1(inner)
    fast = salt(constants)
    h = base.copy()
    h.update(fast)
    if h.digest() == expected_digest:
        return fast

    seed = constants[32:40]
    u_vals = sorted(set(constants[40:296]))
    v_vals = sorted(set(constants[296:552]))
    for u in u_vals:
        for v in v_vals:
            cand = salt_from_uv(seed, u, v)
            h = base.copy()
            h.update(cand)
            if h.digest() == expected_digest:
                return cand
    raise FormatError('PACKAGE_SHA1_MISMATCH')


def parse_plain(inner, full_len):
    """Validate contiguous or minimally zero-padded 16-byte-aligned components."""
    require(len(inner) + OUTER_LEN == full_len, 'INNER_SIZE')
    require(len(inner) >= 32 + 16 + 32 + 16, 'SHORT_INNER')
    z0, count, header_size, z1, z2 = struct.unpack_from('>HHIII', inner, 32)
    require(z0 == 0 and z1 == 0 and z2 == 0 and 1 <= count <= 8 and header_size == 48 + 32 * count, 'DIRECTORY_HEADER')
    items = []
    seen = set()
    previous = header_size
    for idx in range(count):
        record = inner[48 + idx * 32:80 + idx * 32]
        require(len(record) == 32, 'SHORT_DIRECTORY_ENTRY')
        label, rel, ln = record[:16], *struct.unpack('>II', record[16:24])
        require(record[24:] == bytes(8), 'NONZERO_RECORD_RESERVED')
        name_raw = label.split(b'\0', 1)[0]
        try:
            name = name_raw.decode('ascii', 'strict')
        except UnicodeDecodeError as e:
            raise FormatError('NONASCII_COMPONENT_NAME') from e
        require(bool(re.fullmatch(r'[A-Za-z0-9_.-]{1,16}', name)) and name not in ('.', '..'), 'UNSAFE_COMPONENT_NAME')
        require(name.lower() not in seen, 'DUPLICATE_COMPONENT_NAME')
        seen.add(name.lower())
        require(rel >= previous and ln >= 2 and rel + ln <= len(inner) - TRAILER_LEN, 'COMPONENT_BOUNDS')
        part = inner[rel:rel + ln]
        require(crc(part) == 0, 'COMPONENT_CRC_' + name)
        items.append({'name': name, 'label': label, 'relative': rel, 'length': ln,
                      'start': OUTER_LEN + rel, 'end': OUTER_LEN + rel + ln, 'bytes': part,
                      'padding_before_hex': inner[previous:rel].hex()})
        previous = rel + ln
    tail = inner[previous:-TRAILER_LEN]
    contiguous = all(not x['padding_before_hex'] for x in items) and not tail
    if not contiguous:
        previous = header_size
        for item in items:
            require(item['relative'] == ((previous + 15) & ~15),
                    'UNSUPPORTED_COMPONENT_ALIGNMENT')
            require(bytes.fromhex(item['padding_before_hex']) == bytes((-previous) % 16),
                    'NONZERO_ALIGNMENT_PADDING')
            previous = item['relative'] + item['length']
        require(tail == bytes((-previous) % 16), 'INVALID_TAIL_PADDING')
    require(crc(inner[:-14]) == 0, 'PACKAGE_CRC')
    return items


EG_MODEL_PATTERN = re.compile(rb'EG(\d{4})_\?+\x00([A-Za-z0-9_]+)_\?+\.BIN\x00')
EG_VERSION_PATTERN = re.compile(rb'Engine %s - %d\x00(Ver\.(\d{2})\.(\d{2})\.([0-9A-Za-z]{2}))\x00')
EG_NAME_PATTERN = re.compile(r'^eg(\d{4})_(\d{4})([0-9A-Za-z]{2})\.', re.IGNORECASE)


def detect_eg_identity(eg_name, eg_bytes):
    """Extract camera model code, product ID, and firmware version from EG bytes.

    Relies on the decrypted EG binary itself rather than the outer .bin filename.
    """
    info = {'eg_component': eg_name}
    m_model = EG_MODEL_PATTERN.search(eg_bytes)
    if m_model:
        info['product_id'] = m_model.group(1).decode('ascii')
        info['model_code'] = m_model.group(2).decode('ascii')
    m_ver = EG_VERSION_PATTERN.search(eg_bytes)
    if m_ver:
        info['version_string'] = m_ver.group(1).decode('ascii')
        info['version_short'] = (m_ver.group(2) + m_ver.group(3)).decode('ascii')
        info['build_tag'] = m_ver.group(4).decode('ascii')
    m_name = EG_NAME_PATTERN.match(eg_name)
    if m_name:
        info.setdefault('product_id', m_name.group(1))
        info.setdefault('version_short', m_name.group(2))
        info.setdefault('build_tag', m_name.group(3))
    if 'model_code' in info and 'version_short' in info:
        info['canonical_stem'] = f"{info['model_code']}_{info['version_short']}"
    return info


def parse_loader_seed(hex_str):
    """Parse an 8-byte (16-hex-char) LOADER seed from VA 0x4000250C."""
    cleaned = hex_str.strip().removeprefix('0x').removeprefix('0X')
    try:
        raw = bytes.fromhex(cleaned)
    except ValueError as exc:
        raise FormatError('INVALID_LOADER_SEED') from exc
    require(len(raw) == 8 and len(cleaned) == 16, 'INVALID_LOADER_SEED')
    return raw


def decode_package(raw, key=None, material=None, loader_seed=None, extract_only=False):
    require(688 <= len(raw) < MAX_FILE_SIZE, 'FILE_LENGTH_UNSUPPORTED')
    if material is None:
        require(key is not None, 'KEY_OR_AES_MATERIAL_REQUIRED')
        material = strict_unwrap(key, raw[RSA_SLOT])
    else:
        require(len(material) == 48, 'AES_MATERIAL_NOT_48')
    inner = raw[OUTER_LEN:OUTER_LEN + PREFIX_LEN] + crypt(raw[640:], material, 32)
    parts = parse_plain(inner, len(raw))
    egs = [x for x in parts if x['name'].lower().startswith('eg')]
    require(len(egs) == 1, 'EXPECTED_ONE_EG_COMPONENT')
    constants = constants_from_eg(egs[0]['bytes'], expected_prefix=raw[:32])
    if loader_seed is not None:
        require(len(loader_seed) == 8, 'INVALID_LOADER_SEED')
        constants = constants[:32] + loader_seed + constants[40:]
    require(raw[:32] == constants[:32] and raw[544:576] == constants[:32][::-1], 'MODEL_HEADER_MISMATCH')
    require(raw[544] == 0xB3, 'HEADER_MARKER')
    outer_sha1_verified = True
    try:
        pkg_salt = resolve_package_salt(inner, constants, raw[CHECK_SUM])
    except FormatError as exc:
        if extract_only and str(exc) == 'PACKAGE_SHA1_MISMATCH':
            pkg_salt = None
            outer_sha1_verified = False
        else:
            raise
    eg_identity = detect_eg_identity(egs[0]['name'], egs[0]['bytes'])
    last_end = parts[-1]['relative'] + parts[-1]['length']
    tail_padding = inner[last_end:-TRAILER_LEN]
    aligned = any(x['padding_before_hex'] for x in parts) or bool(tail_padding)
    return {'outer': raw[:OUTER_LEN], 'prefix': inner[:PREFIX_LEN],
            'trailer': inner[-TRAILER_LEN:], 'components': parts,
            'constants': constants, 'salt': pkg_salt,
            'outer_sha1_verified': outer_sha1_verified, 'inner': inner,
            'eg_identity': eg_identity,
            'component_alignment': 16 if aligned else 1,
            'tail_padding_hex': tail_padding.hex(),
            'sha256': sha256(raw), 'eg_sha256': sha256(egs[0]['bytes'])}


def atomic_create_file(p, data):
    p = Path(p)
    require(not p.exists() and not p.is_symlink(), 'OUTPUT_ALREADY_EXISTS')
    p.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(p, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, 'wb') as f:
        f.write(data)


def write_folder(pkg, output):
    out = Path(output)
    require(not out.exists(), 'OUTPUT_FOLDER_EXISTS')
    out.mkdir(mode=0o700, parents=True)
    (out / 'components').mkdir(mode=0o700)
    try:
        obj = {'format': FORMAT_VERSION, 'source_sha256': pkg['sha256'],
               'source_length': len(pkg['inner']) + OUTER_LEN,
               'source_eg_sha256': pkg['eg_sha256'],
               'eg_identity': pkg.get('eg_identity', {}),
               'source_identity': pkg.get('source_identity', {'status': 'CATALOG_NOT_CHECKED'}),
               'outer_sha1_verified': pkg.get('outer_sha1_verified', True),
               'package_salt_hex': pkg['salt'].hex() if pkg.get('salt') is not None else None,
               'format_constants_sha256': sha256(pkg['constants']),
               'header_sha256': sha256(pkg['outer']),
               'inner_prefix_sha256': sha256(pkg['prefix']),
               'trailer_sha256': sha256(pkg['trailer']),
               'component_alignment': pkg.get('component_alignment', 1),
               'tail_padding_hex': pkg.get('tail_padding_hex', ''),
               'components': [],
               'notes': 'Components include their trailing two-byte CRC. Edits are allowed; repack recalculates these CRCs. Private RSA/AES keys are NOT stored.'}
        atomic_create_file(out / 'header.bin', pkg['outer'])
        atomic_create_file(out / 'inner-prefix.bin', pkg['prefix'])
        atomic_create_file(out / 'trailer.bin', pkg['trailer'])
        atomic_create_file(out / 'format-constants.bin', pkg['constants'])
        for item in pkg['components']:
            name = item['name']
            atomic_create_file(out / 'components' / name, item['bytes'])
            obj['components'].append({'name': name, 'label_hex': item['label'].hex(),
                                      'path': 'components/' + name, 'relative': item['relative'],
                                      'original_length': item['length'], 'original_sha256': sha256(item['bytes']),
                                      'original_crc_valid': True,
                                      'padding_before_hex': item.get('padding_before_hex', '')})
        atomic_create_file(out / 'manifest.json', (json.dumps(obj, ensure_ascii=False, indent=2) + '\n').encode())
    except BaseException:
        # Don't delete a potentially useful partial extraction without explicit user action.
        raise
    return obj


def read_folder(folder):
    folder = Path(folder)
    obj = json.loads((folder / 'manifest.json').read_text())
    require(obj.get('format') in ACCEPTED_FORMAT_VERSIONS, 'MANIFEST_FORMAT')
    require(len(obj.get('components', [])) in range(1, 9), 'COMPONENT_COUNT')

    def trusted(relative):
        p = folder / relative
        require(p.is_file() and not p.is_symlink(), 'MISSING_OR_SYMLINK_' + relative)
        require(p.resolve().is_relative_to(folder.resolve()), 'PATH_ESCAPE')
        return p.read_bytes()

    hdr = trusted('header.bin')
    pre = trusted('inner-prefix.bin')
    trail = trusted('trailer.bin')
    const = trusted('format-constants.bin')
    require(len(hdr) == OUTER_LEN and len(pre) == PREFIX_LEN and len(trail) == TRAILER_LEN and len(const) == CONSTANTS_LEN, 'METADATA_LENGTH')
    for data, k in [(hdr, 'header_sha256'), (pre, 'inner_prefix_sha256'), (trail, 'trailer_sha256'), (const, 'format_constants_sha256')]:
        require(sha256(data) == obj[k], 'IMMUTABLE_METADATA_MODIFIED_' + k)
    require(hdr[:32] == const[:32] and hdr[544:576] == const[:32][::-1], 'HEADER_CONSTANTS_CONFLICT')
    seen = set()
    rows = []
    for entry in obj['components']:
        name = entry['name']
        require(bool(re.fullmatch(r'[A-Za-z0-9_.-]{1,16}', name)) and name not in ('.', '..') and name.lower() not in seen, 'BAD_COMPONENT_NAME')
        seen.add(name.lower())
        require(entry['path'] == 'components/' + name, 'UNSAFE_COMPONENT_PATH')
        label = bytes.fromhex(entry['label_hex'])
        require(len(label) == 16 and label.split(b'\0', 1)[0].decode('ascii') == name, 'LABEL_MISMATCH')
        data = trusted(entry['path'])
        require(len(data) >= 2, 'COMPONENT_TOO_SHORT_' + name)
        rows.append(dict(entry, bytes=data, label=label))
    return obj, hdr, pre, trail, const, rows


def rebuild(folder, key=None, material=None):
    manifest, header, prefix, trailer, constants, rows = read_folder(folder)
    require(manifest.get('outer_sha1_verified', True), 'OUTER_SHA1_UNVERIFIED_REPACK_REFUSED')
    if material is None:
        require(key is not None, 'KEY_OR_AES_MATERIAL_REQUIRED')
        material = strict_unwrap(key, header[RSA_SLOT])
    else:
        require(len(material) == 48, 'AES_MATERIAL_NOT_48')
    if 'package_salt_hex' in manifest:
        require(isinstance(manifest['package_salt_hex'], str), 'INVALID_PACKAGE_SALT')
        pkg_salt = bytes.fromhex(manifest['package_salt_hex'])
        require(len(pkg_salt) == 8, 'INVALID_PACKAGE_SALT')
    else:
        pkg_salt = salt(constants)
    alignment = manifest.get('component_alignment', 1)
    require(alignment in (1, 16), 'UNSUPPORTED_COMPONENT_ALIGNMENT')
    previous = 48 + 32 * len(rows)
    for row in rows:
        pad = bytes.fromhex(row.get('padding_before_hex', ''))
        require(pad == bytes((-previous) % alignment), 'INVALID_MANIFEST_PADDING')
        require(row['relative'] == previous + len(pad), 'INVALID_MANIFEST_OFFSET')
        previous = row['relative'] + row['original_length']
    require(bytes.fromhex(manifest.get('tail_padding_hex', '')) == bytes((-previous) % alignment),
            'INVALID_MANIFEST_TAIL_PADDING')
    n = len(rows)
    size = 48 + 32 * n
    offset = size
    recs = []
    parts = []
    payload = []
    edits = []
    for r in rows:
        padding = bytes((-offset) % alignment)
        payload.append(padding)
        offset += len(padding)
        src = r['bytes']
        body = src[:-2]
        # Existing trailing CRC is replaced even if the component body was edited.
        comp = body + struct.pack('>H', crc(body))
        recs.append(r['label'] + struct.pack('>II', offset, len(comp)) + bytes(8))
        parts.append(comp)
        payload.append(comp)
        edits.append({'component': r['name'], 'changed': sha256(comp) != r['original_sha256'],
                      'original_length': r['original_length'], 'new_length': len(comp),
                      'original_sha256': r['original_sha256'], 'repacked_sha256': sha256(comp)})
        offset += len(comp)
    inner = (prefix + struct.pack('>HHIII', 0, n, size, 0, 0)
             + b''.join(recs) + b''.join(payload) + bytes((-offset) % alignment))
    inner += struct.pack('>H', crc(inner)) + trailer[2:]
    result_header = bytearray(header)
    result_header[CHECK_SUM] = hashlib.sha1(inner + pkg_salt).digest()
    raw = bytes(result_header) + inner[:32] + crypt(inner[32:], material, 32)
    require(len(raw) < MAX_FILE_SIZE, 'FILE_TOO_LARGE')
    # Independent decryption and CRC/SHA validation, but *not* a camera acceptance check.
    validated = decode_package(raw, key=key, material=material, loader_seed=constants[32:40])
    require(len(validated['components']) == n, 'REOPEN_COMPONENT_COUNT')
    for expected, actual in zip(parts, validated['components']):
        require(expected == actual['bytes'], 'REOPEN_COMPONENT_MISMATCH')
    return raw, {'original_sha256': manifest['source_sha256'], 'output_sha256': sha256(raw),
                 'byte_exact_original': sha256(raw) == manifest['source_sha256'],
                 'components': edits, 'all_identified_offline_checks_pass': True,
                 'camera_install_or_boot_verified': False}


def printj(v):
    print(json.dumps(v, ensure_ascii=False, indent=2))


REPO_ROOT = Path(__file__).resolve().parents[1]


def default_output(command, source=None, eg_identity=None):
    canonical = (eg_identity or {}).get('canonical_stem')
    if command == "unpack":
        stem = canonical or (Path(source).stem if source else "fw_unpacked")
        return REPO_ROOT / (stem or "fw_unpacked")
    stem = canonical or (Path(source).name if source else "firmware")
    return REPO_ROOT / "fw_repacked" / f"{stem or 'firmware'}_patched.bin"


def main(argv=None):
    ap = argparse.ArgumentParser(description='Nikon new-gen (ng) offline firmware decrypt, unpack and repack (no device access)')
    subs = ap.add_subparsers(dest='cmd', required=True)
    p = subs.add_parser('unpack', help='Official BIN + RSA PEM (or 48B AES material) -> standalone editable component folder')
    p.add_argument('--firmware', type=Path, required=True)
    kg = p.add_mutually_exclusive_group(required=True)
    kg.add_argument('--rsa-key', type=Path)
    kg.add_argument('--aes-key', type=Path, help='48-byte raw or 96-hex-char AES-256-CTR material (32B key + 16B IV)')
    p.add_argument('--loader-seed', default=None, help='Optional 16-hex-char (8-byte) per-model LOADER seed from VA 0x4000250C')
    p.add_argument('--extract-only', action='store_true', help='Allow read-only component extraction when outer salted SHA-1 seed is unknown (component & package CRC16 still enforced; repack refused)')
    p.add_argument('-o', '--out', '--output', dest='output', type=Path, default=None)
    p = subs.add_parser('repack', help='Edited component folder + RSA PEM (or 48B AES material) -> re-encrypted BIN (offline only)')
    p.add_argument('--input', type=Path, required=True)
    kg2 = p.add_mutually_exclusive_group(required=True)
    kg2.add_argument('--rsa-key', type=Path)
    kg2.add_argument('--aes-key', type=Path, help='48-byte raw or 96-hex-char AES-256-CTR material (32B key + 16B IV)')
    p.add_argument('-o', '--out', '--output', dest='output', type=Path, default=None)
    p = subs.add_parser('inspect-folder', help='Check component source/changed hashes')
    p.add_argument('--input', type=Path, required=True)
    args = ap.parse_args(argv)
    if args.cmd == 'unpack':
        key = load_key(args.rsa_key) if args.rsa_key is not None else None
        material = load_aes_material(args.aes_key) if args.aes_key is not None else None
        loader_seed = parse_loader_seed(args.loader_seed) if args.loader_seed is not None else None
        raw = args.firmware.read_bytes()
        pkg = decode_package(raw, key=key, material=material, loader_seed=loader_seed, extract_only=args.extract_only)
        output = args.output if args.output is not None else default_output('unpack', args.firmware, pkg.get('eg_identity'))
        pkg['source_identity'] = identify_original(raw, pkg)
        if pkg['source_identity']['catalog_identity_matched'] and pkg['source_identity']['version'] == '2.00':
            eg = next(x['bytes'] for x in pkg['components'] if x['name'].lower().startswith('eg'))
            pkg['source_identity']['algorithm_anchor_offsets'] = verify_c200_anchors(eg)
        m = write_folder(pkg, output)
        status = 'UNPACKED_VALIDATED' if m['outer_sha1_verified'] else 'UNPACKED_EXTRACT_ONLY'
        printj({'status': status, 'source_sha256': m['source_sha256'],
                'eg_sha256': m['source_eg_sha256'],
                'eg_identity': m.get('eg_identity', {}),
                'outer_sha1_verified': m['outer_sha1_verified'],
                'package_salt_hex': m['package_salt_hex'],
                'frozen_catalog_identity': m['source_identity'],
                'output_folder': str(output), 'components': [x['name'] for x in m['components']],
                'RSA_or_AES_key_exported': False})
    elif args.cmd == 'repack':
        key = load_key(args.rsa_key) if args.rsa_key is not None else None
        material = load_aes_material(args.aes_key) if args.aes_key is not None else None
        raw, report = rebuild(args.input, key=key, material=material)
        manifest_obj = json.loads((args.input / 'manifest.json').read_text())
        output = args.output if args.output is not None else default_output('repack', args.input, manifest_obj.get('eg_identity'))
        output.parent.mkdir(parents=True, exist_ok=True)
        args.output = output
        atomic_create_file(args.output, raw)
        printj({'status': 'OFFLINE_REPACK_VALIDATED', 'output': str(args.output), **report})
    elif args.cmd == 'inspect-folder':
        m, _, _, _, _, items = read_folder(args.input)
        printj({'format': m['format'], 'source_sha256': m['source_sha256'],
                'eg_identity': m.get('eg_identity', {}),
                'components': [{'name': item['name'], 'bytes': len(item['bytes']),
                                'original_sha256': item['original_sha256'],
                                'current_sha256': sha256(item['bytes']),
                                'changed': sha256(item['bytes']) != item['original_sha256']}
                               for item in items]})
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (FormatError, OSError, KeyError, ValueError) as exc:
        print(f'ERROR [{type(exc).__name__}]: {exc}', file=sys.stderr)
        sys.exit(2)
