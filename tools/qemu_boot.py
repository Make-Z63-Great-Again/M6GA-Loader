"""C2.01 virtual CFexpress boot + power-off regression. Never modify input images."""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import socket
import struct
import subprocess
import tempfile
import time


STAGES = ('NONE LOADER_READ CORE_ENTERED PORT_READ PORT_VALIDATE PORT_COPY PORT_INSTALL '
          'PORT_ATTACH COMPLETE ATTACH_DEFERRED').split()
RESULTS = 'OK ARGUMENT STATE CAPABILITY BUDGET BUSY STALE TIMEOUT IO BOUNDS INTEGRITY CLOSE EMPTY INTERRUPTED'.split()


def decode(data):
    w = struct.unpack_from('<17I', data)
    return dict(phase=w[0], gate=w[1], drive=chr(w[4] & 255) if w[4] >> 8 == 0x465844 else None,
                stage=w[5], stage_name=STAGES[w[5]] if w[5] < len(STAGES) else "UNKNOWN",
                result=w[6], name=RESULTS[w[6]] if w[6] < len(RESULTS) else 'UNKNOWN',
                abi=w[7], flags=w[8], progress=w[9], alias=hex(w[10] + (w[11] << 32)),
                mount=w[12], events=hex(w[13]), pending_mount=w[14], open_trace=w[15],
                seen_shutdown=w[16])


def rt_log(image):
    import FATtools.disk as disk
    disk.get_size = os.path.getsize
    from FATtools.Volume import vopen
    vol = vopen(str(image), 'rb')
    try:
        folder = vol.opendir('NikonRuntime')
        if not folder:
            raise ValueError('missing NikonRuntime')
        if 'BOOT.LOG' in (x.upper() for x in folder.listdir()):
            return bytes(folder.open('BOOT.LOG').read(1024)).decode('ascii')
    finally:
        vol.close()


def run(args, kind, source, tmp):
    root = args.qemu.resolve()
    inputs = root/'.local/inputs'
    image = tmp/'card.raw'
    if not source.is_file():
        raise ValueError('expected regular raw image')
    shutil.copyfile(source, image)
    if kind == 'rt' and rt_log(image) is not None:
        raise ValueError('provide a clean Z63RT image without BOOT.LOG')
    sock = str(tmp/'q')
    machine = ('nikon-z63,body-resume=off,sio-sink=9:8:7,mcu-keys=mode=M,cfexpress=on,'
               f'snor-user={inputs}/snor.bin,mcu-image={inputs}/ex2010_0200a0.bi,'
               f'z9-capture=on,z9-capture-raw={inputs}/bars.raw,gfx-skip-unmodelled=on,'
               f'li-image={inputs}/li2010_0201i0.bi')
    cmd = [root/'build/qemu-system-aarch64', '-L', root/'.local/pc-bios', '-machine', machine,
           '-cpu', 'cortex-a53', '-smp', '4,maxcpus=5', '-bios', args.eg.resolve(),
           '-serial', 'null', '-display', 'none', '-monitor', 'none', '-qmp',
           f'unix:{sock},server=on,wait=off', '-action', 'shutdown=pause',
           '-drive', f'if=none,id=cf,file={image},format=raw',
           '-device', 'nvme,drive=cf,serial=Z63CF0001,bus=dw-pcie,addr=0']
    proc = subprocess.Popen(cmd, cwd=tmp, stdout=subprocess.DEVNULL)
    try:
        with socket.socket(socket.AF_UNIX) as s:
            for _ in range(200):
                if proc.poll() is not None:
                    raise RuntimeError('QEMU exited during startup')
                if os.path.exists(sock):
                    break
                time.sleep(.05)
            s.settimeout(10)
            s.connect(sock)
            f = s.makefile('rb')
            f.readline()

            def query(command, **params):
                s.sendall((json.dumps(dict(execute=command, arguments=params))+chr(10)).encode())
                while True:
                    reply = json.loads(f.readline())
                    if 'error' in reply:
                        raise RuntimeError(reply)
                    if 'return' in reply:
                        return reply['return']

            query('qmp_capabilities')
            def ui_sample(cpu):
                # Read guest virtual addresses through each CPU's translation.
                def read(addr, fmt):
                    line = query('human-monitor-command', **{
                        'cpu-index': cpu, 'command-line': f'x /1{fmt}x {addr:#x}'})
                    return int(line.split(':')[-1].strip(), 16)
                if kind == 'wl':
                    desc = read(0xa02912e60, 'g')  # Setup + 0x50
                    rows = read(desc + 0x10, 'g')
                    events = read(desc + 0x18, 'g')
                    return (desc, read(desc + 0x20, 'h'), read(rows, 'w'),
                            read(rows + 0x18, 'w'), read(events, 'g'))
                desc = read(0xa0291a840, 'g')
                rows = read(desc + 0x20, 'h')
                grid = read(0x405452e8, 'w')
                return desc, rows, grid

            state = None
            for tick in range(max(24, args.dwell + 1)):
                time.sleep(1)
                line = query('human-monitor-command', **{'command-line': 'x /17wx 0x401ff000'})
                words = [int(x, 16) for x in re.findall('0x([a-fA-F0-9]{8})', line)]
                if len(words) == 17:
                    cur = decode(struct.pack('<17I', *words))
                    if cur['abi'] == 3:
                        state = cur
                        if state["phase"] == 4 and tick + 1 >= args.dwell:
                            break
            print(kind, json.dumps(state), flush=True)
            if (kind == 'rt' and args.check_rt_ui) or (kind == 'wl' and args.check_setup_ui):
                # C2.01 Z63RT v0.1.4 with grid_unlock enabled. The original
                # BL at the d17 call site branches to 0x40545300.
                # CPUs 0..2 run EG. CPU3 belongs to LI (Linux).
                for delay in (0, 5):
                    time.sleep(delay)
                    views = [ui_sample(i) for i in range(3)]
                    print('UI', delay, [tuple(map(hex, v)) for v in views], flush=True)
                    if kind == 'wl':
                        # M6GA C2.01 adds its entry before all 50 stock rows.
                        desc, count, text, widget, event = views[0]
                        if (len(set(views)) != 1 or desc == 0xa028d5590 or count < 51 or
                                text != 3285 or widget != 0x7ff0 or not event):
                            raise RuntimeError('Fenestra Setup entry missing or inconsistent across cores')
                        continue
                    desc, rows, grid = views[0]
                    if (len(set(views)) != 1 or desc == 0xa028cd750 or rows != 25 or
                            grid == 0x94000006 or (grid & 0xfc000000) != 0x94000000):
                        raise RuntimeError('My Menu or d17 patch missing or inconsistent across cores')
            query('qom-set', path='/machine', property='mcu-keys', value='mode=M:power=off')
            for _ in range(180):
                time.sleep(.5)
                if query('query-status')['status'] == 'shutdown':
                    break
            else:
                raise RuntimeError('shutdown timeout')
            query('quit')
            proc.wait(timeout=5)
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
    if not state or state['drive'] != 'A' or state['phase'] != 4 or state['result'] or state['gate'] & 0x1c4:
        raise RuntimeError('invalid handoff')
    if kind == 'wl':
        if state['stage'] != 8 or state['gate'] & 34 != 34:
            raise RuntimeError('Core did not attach')
    else:
        log = rt_log(image)
        if not log:
            raise RuntimeError('missing fresh BOOT.LOG')
        fields = [int(x, 16) for x in log.splitlines()[-1].split()]
        if len(fields) != 9 or fields[:3] != [0, 65, 0] or fields[-2:] != [5, 0]:
            raise RuntimeError(log)
    print(kind, 'PASS including shutdown', flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--check-setup-ui', action='store_true',
                        help='verify the M6GA C2.01 first Setup row on all three EG CPUs twice')
    parser.add_argument('--check-rt-ui', action='store_true',
                        help='check Z63RT v0.1.4 My Menu and d17 on all three EG CPUs twice')
    parser.add_argument('--dwell', type=int, default=12, help='minimum seconds before OFF')
    parser.add_argument('--control', type=Path, help='decode a 68-byte control page prefix offline')
    for name in ('qemu', 'eg', 'wl', 'rt'):
        parser.add_argument('--'+name, type=Path)
    opts = parser.parse_args()
    if opts.check_setup_ui and not opts.wl:
        parser.error('--check-setup-ui requires --wl')
    if opts.check_rt_ui and not opts.rt:
        parser.error('--check-rt-ui requires --rt')
    if opts.control:
        with opts.control.open('rb') as stream:
            print(json.dumps(decode(stream.read(68))))
    elif opts.eg and opts.qemu and (opts.wl or opts.rt):
        for flavor in ('wl', 'rt'):
            card = getattr(opts, flavor)
            if card:
                with tempfile.TemporaryDirectory(dir='/tmp') as folder:
                    run(opts, flavor, card, Path(folder))
    else:
        parser.error('supply --control or --eg --qemu and at least one of --wl / --rt')
