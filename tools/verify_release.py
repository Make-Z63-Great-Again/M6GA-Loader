"""End-to-end offline verification. All firmware artifacts stay in a new output directory."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tomllib

ROOT = Path(__file__).resolve().parents[1]


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    for key in ('profile', 'package', 'rsa-key', 'output'):
        cli.add_argument('--'+key, required=True, type=Path)
    cli.add_argument('--p1', action='store_true')
    args = cli.parse_args()
    cfg = tomllib.loads(args.profile.read_text(encoding='utf-8'))
    out = args.output
    out.mkdir(parents=True, exist_ok=False)

    def run(command, *inputs, dest):
        if args.p1 and '--eg' in inputs:
            inputs = ('--p1', *inputs)
        result = subprocess.run([sys.executable, '-B', ROOT/'loader.py', command, '--profile',
                                 args.profile, *inputs, '--output', dest], check=True,
                                stdout=subprocess.PIPE, text=True)
        return json.loads(result.stdout)

    package = ['--package', args.package, '--rsa-key', args.rsa_key]
    run('unpack', *package, dest=out/'unpacked')
    stock = out/'unpacked/components'/cfg['member']
    build = run('build', '--eg', stock, dest=out/'release')
    raw = out/'release/bootstrap.bin'
    patch = out/'z63-ultra-c201-loader.zplugin'
    run('zplugin', '--eg', stock, '--loader', raw, dest=patch)
    direct, replay = out/'from-raw.bi', out/'from-patch.bi'
    run('inject', '--eg', stock, '--loader', raw, dest=direct)
    run('inject', '--eg', stock, '--zplugin', patch, dest=replay)
    if direct.read_bytes() != replay.read_bytes():
        raise ValueError('EG outputs differ')
    final = out/cfg['package']
    result = run('repack', *package, '--eg', replay, dest=final)
    delta, restored = out/'z63-c201.z63diff', out/'restored.bin'
    run('diff', '--original', args.package, '--modified', final, dest=delta)
    run('apply', '--original', args.package, '--patch', delta, dest=restored)
    if final.read_bytes() != restored.read_bytes():
        raise ValueError('binary delta round trip differs')
    hashes = {p.name: hashlib.sha256(p.read_bytes()).hexdigest()
              for p in (raw, patch, direct, replay, final, delta, restored)}
    report = json.dumps(dict(build=build, package=result, sha256=hashes), indent=2)
    (out/'verify.json').write_text(report+'\n', encoding='utf-8')
    print(report)


if __name__ == '__main__':
    main()
