"""Offline C2.01 build, bounded EG edits and stock-based package round trips."""
from binascii import crc_hqx
import json
from pathlib import Path
import re
from tempfile import TemporaryDirectory
import tomllib

from compiler import branch, link_loader
from file_io import atomic_new, read_bounded, sha
from zplugin import HEADER_V6, RECORD_V6, inspect_zplugin, serialize_v6


def encoded(obj):
    return (json.dumps(obj, sort_keys=True, indent=2) + '\n').encode()


# New profiles must also pass the layout and ABI checks below.
REVIEWED_PROFILES = {
    ('Z6III', 0x20001): 'b685ccde4605cc5255ab824a52600477e523cd5c983601fc80b4b16c7cfd4ab7',
}


def profile(path):
    p = tomllib.loads(read_bounded(path, 65536).decode())
    pin = REVIEWED_PROFILES.get((p['model'], p['firmware']))
    if not pin:
        raise ValueError('unsupported target')
    if (p['arena'], p['loader'] - p['arena'], p['control']) != (0x401a0000, 0x5d000, 0x401ff000):
        raise ValueError('profile disagrees with the C loader ABI')
    if not (0 < p['base'] <= p['arena'] and
            p['control'] + 4096 <= p['dispatch'] <= p['base'] + p['body_bytes'] - 16 and
            p['dispatch'] % 4 == 0 and p['original_word'] == 0xa9bc67fe):
        raise ValueError('invalid dispatch or EG layout')
    if any(Path(p[k]).name != p[k] or not p[k] for k in ('member', 'package')):
        raise ValueError('expected simple firmware filenames')
    if (p.get('loader_abi'), p.get('payload_abi'), p.get('boot_drives')) != (3, 1, ['A', 'B']):
        raise ValueError('unsupported ABI or drive order')
    if sha(encoded(p)) != pin:
        raise ValueError('unreviewed profile changes, check the audited profile')
    return p


VERSION_FILE = Path(__file__).resolve().parents[1] / 'VERSION'


def packed_loader_version(text):
    """Parse MAJOR.MINOR.PATCH[-alpha|beta|rc.N] into the M6GL/runtime format."""
    match = re.fullmatch(r'(\d+)\.(\d+)\.(\d+)(?:-(alpha|beta|rc)\.(\d+))?',
                         text.strip())
    if not match:
        raise ValueError('invalid loader VERSION; expected '
                         'MAJOR.MINOR.PATCH or MAJOR.MINOR.PATCH-alpha.N|beta.N|rc.N')
    major, minor, patch = (int(match.group(i)) for i in (1, 2, 3))
    if max(major, minor, patch) > 255:
        raise ValueError('loader VERSION component out of range')
    pre = 0
    if match.group(4):
        number = int(match.group(5))
        if not 1 <= number <= 63:
            raise ValueError('loader VERSION prerelease number out of range')
        pre = {'alpha': 0, 'beta': 64, 'rc': 128}[match.group(4)] + number
    packed = (major << 24) | (minor << 16) | (patch << 8) | pre
    if not packed:
        raise ValueError('loader VERSION must not be zero')
    return packed


LOADER_VERSION = packed_loader_version(
    read_bounded(VERSION_FILE, 64).decode('ascii'))


def build(p, out, eg):
    original = read_bounded(eg, p['body_bytes']+2)
    # Authenticate the whole stock member, hand off only its original body identity.
    digest = sha(stock_body(p, original))
    identity = ','.join(str(b) for b in bytes.fromhex(digest))
    tag = digest[:6].upper()
    out.mkdir(parents=True, exist_ok=False)
    out = out.resolve()
    fields = ''.join(f'#define FX_BOOT_{k} {v:#x}\n' for k, v in p['native'].items())
    fields += f'#define FX_BOOT_LOADER_VERSION {LOADER_VERSION:#x}u\n'
    (out/'card_boot_profile.h').write_text(
        '#include <stdint.h>\n' + fields +
        f'#define FX_BOOT_DDR_MIN UINT64_C({p["ddr_min"]:#x})\n'
        f'#define FX_BOOT_DDR_MAX UINT64_C({p["ddr_max"]:#x})\n'
        f'#define FX_BOOT_TARGET "P_{tag}"\n'
        f'static const uint8_t fx_boot_application_sha[32] = {{{identity}}};\n' + r"""
#define FX_BOOT_Z63 1
#define FX_BOOT_NON_BLOCKING_BOOT 1
#define FX_BOOT_DRIVE 'A'
#define FX_BOOT_PAYLOAD_PATH "A:\\FENESTRA\\BOOT.BIN"
#define FX_Z63_ASYNC_BOOT 1
""", encoding='ascii')
    asm = out/'boot_trampoline.S'
    asm.write_text(f""".section .text.card_boot_entry,"ax",%progbits
.global fx_card_boot_entry
fx_card_boot_entry:
b fx_card_boot_dispatch
.ascii "M6GL"
.word {LOADER_VERSION:#x}
.word 0
.text
.global fx_card_boot_original
fx_card_boot_original:
.inst {p['original_word']:#x}
b fx_card_boot_continue
""", encoding='ascii')
    raw = link_loader(out, asm, p['dispatch']+4, loader=p['loader'], control=p['control'])
    result = manifest(p, raw, digest)
    atomic_new(out/'bootstrap.json', encoded(result))
    return result


def manifest(p, raw, digest):
    return dict(profile_sha256=sha(encoded(p)), loader_sha256=sha(raw), loader_bytes=len(raw),
                loader_va=hex(p['loader']), hook_va=hex(p['dispatch']),
                branch_le=branch(p['dispatch'], p['loader']).hex(),
                capacity=p['control']-p['loader'], loader_abi=p['loader_abi'],
                payload_abi=p['payload_abi'], boot_drives=p['boot_drives'],
                target='P_'+digest[:6].upper(),
                application_sha256=digest, includes_crc16=False)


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
    new_header = edited[start+4:start+8] == b'M6GL'
    if new_header:
        if edited[start:start+4] != branch(p['loader'], p['loader']+24):
            raise ValueError('misplaced loader version entry')
        if int.from_bytes(edited[start+8:start+12], 'little') != LOADER_VERSION:
            raise ValueError('invalid loader version header')
        if int.from_bytes(edited[start+12:start+16], 'little') != 0:
            raise ValueError('invalid loader version flags')
    if (len(edited) != len(original) or edited[:start] != original[:start] or
            edited[end:hook] != original[end:hook] or edited[hook+4:] != original[hook+4:] or
            edited[start:end] == original[start:end] or
            edited[hook:hook+4] != branch(p['dispatch'], p['loader'])):
        raise ValueError('expected only loader and dispatch changes')


def insert(p, original, path):
    start, end, hook = windows(p)
    raw = read_bounded(path, end-start)
    if not raw or json.loads(read_bounded(path.with_suffix('.json'), 4096)) != manifest(p, raw, sha(original)):
        raise ValueError('binary and build manifest disagree')
    body = bytearray(original)
    body[start:start+len(raw)] = raw
    body[hook:hook+4] = branch(p['dispatch'], p['loader'])
    validate_changes(p, original, body)
    return bytes(body)


def replay(p, original, patch):
    # Upstream v6 covers the full stock EG, including its original CRC16.
    # Validate against the declared input before deriving the new EG trailer.
    header = inspect_zplugin(patch)
    if header['version'] != 6:
        raise ValueError('expected a single SAPLUGIN v6 patch')
    full = header['region_bytes'] == len(original) + 2
    source = member(original) if full else original
    info = inspect_zplugin(patch, original=source)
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
    if sha(body + source[-2:] if full else body) != info['result_sha256']:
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
