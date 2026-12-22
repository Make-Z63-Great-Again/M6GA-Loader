"""Compare the C2.01 public handoff contract and generated profile against Fenestra."""
import argparse
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[1]


def compact(text):
    return re.sub(r'\s+', '', re.sub(r'/\*.*?\*/|//[^\n]*', '', text, flags=re.S))


def contract(root, build):
    def read(path):
        return (root/path).read_text()

    payload = read('include/fenestra_card_payload.h')
    abi = {
        'payload': compact(re.sub(r'#ifdef FX_Z63_DIAG.*?#endif', '', payload, flags=re.S)),
        'mmu': compact(read('include/fenestra_mmu_context.h')),
        'results': compact(re.search(r'typedef enum\s*\{[^}]*\}\s*FxResult;', read('include/fenestra.h'))[0]),
    }
    native = read('src/card_boot_native.h')
    for key, val in re.findall(r'(FX_BOOT_GATE_\w+)\s*=\s*([^,}\n]+)', native):
        abi[key] = compact(val)
    generated = (build/'card_boot_profile.h').read_text()
    for text in [native, generated, read('include/fenestra_version.h')]:
        for k, v in re.findall(r'^#define (FX_\w+)[ \t]+(.+)$', text, re.M):
            if re.fullmatch(r'FX_(?:BOOT_(?:\w+_ADDRESS|CTX_\w+|MMU_CONTEXT|TARGET|DDR_MIN|DDR_MAX|'
                            r'PAYLOAD_ABI_VER|LOADER_ABI|DRIVE_MAGIC)|LOADER_ABI_VER)', k):
                abi[k] = compact(v)
    abi['application'] = compact(re.search(r'fx_boot_application_sha\[32\]\s*=\s*\{([^}]+)', generated)[1])
    return abi


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    for arg in ('upstream', 'reference', 'build'):
        p.add_argument('--'+arg, type=Path, required=True)
    opts = p.parse_args()
    ours = contract(ROOT, opts.build)
    ref = contract(opts.upstream, opts.reference)
    diff = sorted(k for k in ref if ref[k] != ours.get(k))
    print('Additional local fields:', sorted(ours.keys()-ref.keys()))
    if diff:
        raise SystemExit('Review changed upstream contract: '+', '.join(diff))
    print('Matched', len(ref), 'contract entries')
