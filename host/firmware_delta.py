"""Z63D v1: sparse XOR differences between complete, opaque package files."""
from hashlib import sha256
from struct import Struct

from file_io import MAX_FIRMWARE, atomic_new, read_bounded, sha

MAGIC = b'Z63D\x01\0\0\0'
HEADER = Struct('<8sII32s32s')
RECORD = Struct('<II')
CHECKSUM = 32
BLOCK = 65536
# A changed block has at most one record. Identical blocks have none.
MAX_PATCH = HEADER.size + MAX_FIRMWARE + RECORD.size * (
    (MAX_FIRMWARE + BLOCK - 1) // BLOCK) + CHECKSUM


def xor_bytes(a, b):
    return (int.from_bytes(a, 'little') ^ int.from_bytes(b, 'little')).to_bytes(len(b), 'little')


def create(original, modified):
    if not (0 < len(original) <= MAX_FIRMWARE and 0 < len(modified) <= MAX_FIRMWARE):
        raise ValueError('empty or oversized firmware')
    if original == modified:
        raise ValueError('identical firmware files')
    patch = bytearray(HEADER.pack(MAGIC, len(original), len(modified),
                                  sha256(original).digest(), sha256(modified).digest()))
    for start in range(0, len(modified), BLOCK):
        target = modified[start:start+BLOCK]
        source = original[start:start+len(target)]
        if source == target:
            continue
        delta = xor_bytes(source, target)
        left = len(delta) - len(delta.lstrip(b'\0'))
        right = len(delta.rstrip(b'\0'))
        if right:
            patch.extend(RECORD.pack(start+left, right-left))
            patch.extend(delta[left:right])
    patch.extend(sha256(patch).digest())
    return patch


def apply(original, patch):
    if not HEADER.size + CHECKSUM <= len(patch) <= MAX_PATCH:
        raise ValueError('invalid patch length')
    data = memoryview(patch)[:-CHECKSUM]
    if sha256(data).digest() != patch[-CHECKSUM:]:
        raise ValueError('patch checksum mismatch')
    magic, before, after, src, dst = HEADER.unpack_from(data)
    if magic != MAGIC or not 0 < after <= MAX_FIRMWARE or not 0 < before <= MAX_FIRMWARE:
        raise ValueError('unsupported patch header')
    if before != len(original) or sha256(original).digest() != src:
        raise ValueError('wrong original firmware')
    result = bytearray(original[:after])
    if after > before:
        result.extend(bytes(after-before))
    pos, last_block = HEADER.size, -1
    while pos < len(data):
        if len(data)-pos < RECORD.size:
            raise ValueError('truncated record')
        start, size = RECORD.unpack_from(data, pos)
        pos += RECORD.size
        end = start + size
        block = start // BLOCK
        if (not size or end > after or pos+size > len(data) or block <= last_block or
                (end-1)//BLOCK != block or not data[pos] or not data[pos+size-1]):
            raise ValueError('invalid patch range')
        result[start:end] = xor_bytes(result[start:end], data[pos:pos+size])
        pos += size
        last_block = block
    if sha256(result).digest() != dst or src == dst:
        raise ValueError('reconstructed firmware digest mismatch')
    return result


def run(profile, original_path, output, *, modified=None, patch=None):
    original = read_bounded(original_path)
    if sha(original) != profile['package_sha256']:
        raise ValueError('original package does not match the selected profile')
    if modified is not None:
        target = read_bounded(modified)
        delta = create(original, target)
        if apply(original, delta) != target:
            raise ValueError('binary diff round trip failed')
        atomic_new(output, delta)
    else:
        delta = read_bounded(patch, MAX_PATCH)
        target = apply(original, delta)
        atomic_new(output, target)
    return dict(output=str(output), original_sha256=profile['package_sha256'],
                patch_bytes=len(delta), patch_sha256=sha(delta),
                modified_bytes=len(target), modified_sha256=sha(target))
