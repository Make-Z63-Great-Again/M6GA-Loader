"""Offline C2.01 build, bounded EG edits and stock-based package round trips."""
from binascii import crc_hqx
import json
from pathlib import Path
from tempfile import TemporaryDirectory
import tomllib

from compiler import branch, link_loader
from file_io import atomic_new, read_bounded, sha
from zplugin import HEADER_V6, RECORD_V6, inspect_zplugin, serialize_v6


def encoded(obj):
    return (json.dumps(obj, sort_keys=True, indent=2) + '\n').encode()


def profile(path):
    p = tomllib.loads(read_bounded(path, 65536).decode())
    # The ABI and native code are currently audited for this layout only.
    if (p['model'], p['firmware']) != ('Z6III', 0x20001):
        raise ValueError('unsupported target')
    if (p['arena'], p['loader'] - p['arena'], p['control']) != (0x401a0000, 0x5d000, 0x401ff000):
        raise ValueError('profile disagrees with the C loader ABI')
    if not (0 < p['base'] <= p['arena'] and
            p['control'] + 4096 <= p['dispatch'] <= p['base'] + p['body_bytes'] - 16 and
            p['dispatch'] % 4 == 0 and p['original_word'] == 0xa9bc67fe):
        raise ValueError('invalid dispatch or EG layout')
    if any(Path(p[k]).name != p[k] or not p[k] for k in ('member', 'package')):
        raise ValueError('expected simple firmware filenames')
    if sha(encoded(p)) != 'f36870c7054325706e5cd359a6cb405edfb1ea9536621b016b6d5824ee8dfb3c':
        raise ValueError('unreviewed profile changes, check the C2.01 reference')
    return p


def build(p, out, eg):
    digest = sha(stock_body(p, read_bounded(eg, p['body_bytes']+2)))
    identity = ','.join(str(b) for b in bytes.fromhex(digest))
    tag = digest[:6].upper()
    out.mkdir(parents=True, exist_ok=False)
    out = out.resolve()
    fields = ''.join(f'#define FX_BOOT_{k} {v:#x}\n' for k, v in p['native'].items())
    (out/'card_boot_profile.h').write_text(
        '#include <stdint.h>\n' + fields +
        f'#define FX_BOOT_TARGET "P_{tag}"\n'
        f'static const uint8_t fx_boot_application_sha[32] = {{{identity}}};\n' + r"""
#define FX_BOOT_Z63 1
#define FX_BOOT_NON_BLOCKING_BOOT 1
#define FX_BOOT_DRIVE 'A'
#define FX_BOOT_PAYLOAD_PATH "A:\\FENESTRA\\BOOT.BIN"
#define FX_Z63_MOUNT_ONLY 1
""", encoding='ascii')
    asm = out/'boot_trampoline.S'
    asm.write_text(f""".section .text.card_boot_entry,"ax",%progbits
.global fx_card_boot_entry
fx_card_boot_entry:
b fx_card_boot_dispatch
.text
.global fx_card_boot_original
fx_card_boot_original:
.inst {p['original_word']:#x}
b fx_card_boot_continue
""", encoding='ascii')
    raw = link_loader(out, asm, p['dispatch']+4, loader=p['loader'], control=p['control'])
    result = manifest(p, raw)
    atomic_new(out/'bootstrap.json', encoded(result))
    return result


def manifest(p, raw):
    return dict(profile_sha256=sha(encoded(p)), loader_sha256=sha(raw), loader_bytes=len(raw),
                loader_va=hex(p['loader']), hook_va=hex(p['dispatch']),
                branch_le=branch(p['dispatch'], p['loader']).hex(),
                capacity=p['control']-p['loader'], loader_abi=3, boot_drives=['A', 'B'])


def stock_body(p, data):
    if len(data) != p['body_bytes']+2 or crc_hqx(data, 0) or sha(data) != p['member_sha256']:
        raise ValueError('expected original C2.01 EG member including CRC16')
    site = p['dispatch']-p['base']
    if (sha(data[site:site+16]) != p['dispatch_sha256'] or
            data[site:site+4] != p['original_word'].to_bytes(4, 'little') or
            any(data[p['arena']-p['base']:p['control']+4096-p['base']])):
        raise ValueError('dispatcher or reserved area differs')
    return data[:-2]


def windows(p):
    base = p['base']
    return p['loader']-base, p['control']-base, p['dispatch']-base


def member(body):
    return bytes(body) + crc_hqx(body, 0).to_bytes(2, 'big')


def validate_changes(p, original, edited):
    start, end, hook = windows(p)
    if (len(edited) != len(original) or edited[:start] != original[:start] or
            edited[end:hook] != original[end:hook] or edited[hook+4:] != original[hook+4:] or
            edited[start:end] == original[start:end] or
            edited[hook:hook+4] != branch(p['dispatch'], p['loader'])):
        raise ValueError('expected only loader and dispatch changes')


def insert(p, original, path):
    start, end, hook = windows(p)
    raw = read_bounded(path, end-start)
    if not raw or json.loads(read_bounded(path.with_suffix('.json'), 4096)) != manifest(p, raw):
        raise ValueError('binary and build manifest disagree')
    body = bytearray(original)
    body[start:start+len(raw)] = raw
    body[hook:hook+4] = branch(p['dispatch'], p['loader'])
    validate_changes(p, original, body)
    return bytes(body)


def replay(p, original, patch):
    info = inspect_zplugin(patch, original=original)
    if (info['version'] != 6 or info['vendor'] != 'Nikon' or info['model'] != p['model'] or
            int(info['firmware_u32'], 16) != p['firmware'] or info['region'] != 'nor-eg' or
            not info['replayed']):
        raise ValueError('expected Z6III C2.01 nor-eg SAPLUGIN v6')
    body = bytearray(original)
    start, end, hook = windows(p)
    for i in range(info['records']):
        _, size, pos, data, _, _ = RECORD_V6.unpack_from(patch, HEADER_V6.size+i*RECORD_V6.size)
        if not (start <= pos < pos+size <= end or hook <= pos < pos+size <= hook+4):
            raise ValueError('record outside loader or dispatch')
        body[pos:pos+size] = patch[data:data+size]
    validate_changes(p, original, body)
    if sha(body) != info['result_sha256']:
        raise ValueError('replay digest mismatch')
    return bytes(body)


def plugin(p, original, edited):
    start, end, hook = windows(p)
    patch = serialize_v6(vendor='Nikon', model=p['model'], firmware=p['firmware'],
                         region='nor-eg', original=original, patched=edited,
                         spans=[(start, end), (hook, hook+4)])
    if replay(p, original, patch) != edited:
        raise ValueError('zplugin round trip differs')
    return patch


def package(p, source, key_path, output, edited_path=None):
    import ng_tool as ng
    raw = read_bounded(source, ng.MAX_FILE_SIZE)
    if sha(raw) != p['package_sha256']:
        raise ValueError('expected exact original C2.01 package')
    key = ng.load_key(key_path)
    src = ng.decode_package(raw, key)
    parts = [(c['name'], c['bytes']) for c in src['components']]
    original = stock_body(p, dict(parts)[p['member']])
    if edited_path is None:
        ng.write_folder(src, output)
        return dict(unpacked=[n for n, _ in parts], eg_sha256=p['member_sha256'])
    edited = read_bounded(edited_path, len(original)+2)
    if len(edited) != len(original)+2 or crc_hqx(edited, 0):
        raise ValueError('invalid EG length or CRC16')
    validate_changes(p, original, edited[:-2])
    with TemporaryDirectory() as folder:
        root = Path(folder)/'stock'
        ng.write_folder(src, root)
        if ng.rebuild(root, key)[0] != raw:
            raise ValueError('stock package round trip differs')
        (root/'components'/p['member']).write_bytes(edited)
        image, report = ng.rebuild(root, key)
    final = ng.decode_package(image, key)
    expected = [(n, edited if n == p['member'] else b) for n, b in parts]
    if not report['all_identified_offline_checks_pass'] or [
            (c['name'], c['bytes']) for c in final['components']] != expected:
        raise ValueError('package validation failed')
    atomic_new(output, image)
    return dict(stock_roundtrip=True, sha256=sha(image), offline_checks=True,
                unchanged=[n for n, _ in parts if n != p['member']], camera_verified=False)
