#!/usr/bin/env python3
"""Z63 Ultra offline card loader tools."""
import argparse
import json
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parent
sys.path[:0] = [str(ROOT/'host'), str(ROOT/'tools'/'fm-tools')]
import firmware_delta
import pipeline as api
from file_io import atomic_new, read_bounded, sha
from zplugin import inspect_zplugin


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    commands = cli.add_subparsers(dest='command', required=True)
    for name, description in (
        ('build', 'compile bootstrap.bin and its manifest'),
        ('unpack', 'extract original components'),
        ('zplugin', 'generate an AnyZCam v6 patch'),
        ('inject', 'write a new EG member with CRC16'),
        ('repack', 'replace only EG in the original package and verify'),
        ('diff', 'create a binary delta from original and modified packages'),
        ('apply', 'reconstruct a modified package from original and delta'),
        ('inspect', 'inspect a patch without applying it'),
    ):
        sub = commands.add_parser(name, help=description)
        if name == 'inspect':
            sub.add_argument('patch', type=Path)
            continue
        sub.add_argument('--profile', type=Path, required=True)
        sub.add_argument('--output', type=Path, required=True)
        if name in ('diff', 'apply'):
            sub.add_argument('--original', type=Path, required=True)
            sub.add_argument('--modified' if name == 'diff' else '--patch', type=Path, required=True)
        if name in ('unpack', 'repack'):
            sub.add_argument('--package', type=Path, required=True)
            sub.add_argument('--rsa-key', type=Path, required=True)
        if name in ('build', 'inject', 'zplugin', 'repack'):
            sub.add_argument('--eg', type=Path, required=True)
            sub.add_argument('--p1', action='store_true', help='select the 12 KiB C2.01 directory prefetch layout')
        if name == 'build':
            sub.add_argument('--boot-timing', action='store_true', help='record T13 P1 timing in RAM; requires --p1')
            sub.add_argument('--stable-a', action='store_true',
                             help='experimental stable A status path; requires --p1 --boot-timing')
            sub.add_argument('--qemu-prefix', action='store_true',
                             help='build a QEMU-only reader window, incompatible with release tools')
        if name == 'inject':
            group = sub.add_mutually_exclusive_group(required=True)
            group.add_argument('--loader', type=Path)
            group.add_argument('--zplugin', type=Path)
        if name == 'zplugin':
            sub.add_argument('--loader', type=Path, required=True)
    args = cli.parse_args()
    if args.command == 'inspect':
        return inspect_zplugin(read_bounded(args.patch))
    p = api.profile(args.profile, p1=getattr(args, 'p1', False))
    out = args.output
    if out.exists() or out.is_symlink():
        raise FileExistsError(out)
    if args.command in ('diff', 'apply'):
        return firmware_delta.run(p, args.original, out, modified=getattr(args, 'modified', None),
                                  patch=getattr(args, 'patch', None))
    if args.command == 'build':
        return api.build(p, out, args.eg, qemu_prefix=args.qemu_prefix, boot_timing=args.boot_timing,
                         stable_a=args.stable_a)
    if args.command in ('unpack', 'repack'):
        return api.package(p, args.package, args.rsa_key, out, getattr(args, 'eg', None))
    stock = api.stock_body(p, read_bounded(args.eg, p['body_bytes']+2))
    if args.loader:
        body = api.insert(p, stock, args.loader)
    else:
        body = api.replay(p, stock, read_bounded(args.zplugin, 1024*1024))
    if args.command == 'zplugin':
        data = api.plugin(p, stock, body)
    else:
        data = api.member(body)
    atomic_new(out, data)
    return dict(output=str(out), bytes=len(data), sha256=sha(data))


if __name__ == '__main__':
    try:
        print(json.dumps(main(), indent=2))
    except (OSError, ValueError, KeyError, RuntimeError, ImportError, subprocess.SubprocessError) as exc:
        sys.exit(f'error: {exc}')
