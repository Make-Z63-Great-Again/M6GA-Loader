"""Build the C2.01 release loader with LLVM."""
from pathlib import Path
import shutil
import struct
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def branch(site, destination, link=False):
    delta = destination-site
    if delta % 4 or not -(1 << 27) <= delta < (1 << 27):
        raise ValueError('out-of-range AArch64 branch')
    return struct.pack('<I', (0x94000000 if link else 0x14000000) | ((delta//4) & 0x3ffffff))


def run(*command, timeout=120):
    return subprocess.run(command, cwd=ROOT, check=True, timeout=timeout, text=True,
                          stdout=subprocess.PIPE).stdout


def link_loader(out, trampoline, continuation, *, loader, control, timeout=120):
    cc, ld, objcopy, nm = (shutil.which(name) for name in ('clang','ld.lld','llvm-objcopy','llvm-nm'))
    if not all((cc,ld,objcopy,nm)):
        raise RuntimeError('clang, ld.lld, llvm-objcopy and llvm-nm are required')
    sources = [ROOT/'src'/name for name in ('card_boot_entry.c','card_boot_native.c','card_payload.c','memory.c')]
    sources.append(ROOT/'src/platform/z63_c201/z63_boot_read.c')
    objects = []
    for source in (*sources,trampoline):
        obj = out/(source.stem+'.o')
        flags = ['-std=c11','-Oz','-flto','-fomit-frame-pointer','-moutline','-Wall','-Wextra','-Werror','-Wconversion','-Wshadow',
                 '-DFX_FREESTANDING=1','-DFX_RAM_TINY=1','-ffreestanding','-fno-builtin','-mgeneral-regs-only',
                 '-mstrict-align','-mcmodel=tiny','-fno-stack-protector','-fno-asynchronous-unwind-tables',
                 '-ffunction-sections','-fdata-sections',
                 ] if source.suffix == '.c' else []
        run(cc,'--target=aarch64-none-elf',*flags,'-I',ROOT/'include','-I',out,'-c',source,'-o',obj,timeout=timeout)
        objects.append(obj)
    script = out/'bootstrap.ld'
    script.write_text(f'''ENTRY(fx_card_boot_entry)
SECTIONS {{
  . = {loader:#x};
  .text : {{ KEEP(*(.text.card_boot_entry)) *(.text*) }}
  .rodata : {{ *(.rodata*) }}
  .data : {{ *(.data*) }}
  .bss : {{ *(.bss*) *(COMMON) }}
  ASSERT(. <= {control:#x}, "loader exceeds its reservation")
  ASSERT(SIZEOF(.data) + SIZEOF(.bss) == 0, "loader needs initialized storage")
  /DISCARD/ : {{ *(.comment) *(.eh_frame*) *(.note*) }}
}}
''', encoding='ascii')
    elf, binary = out/'bootstrap.elf', out/'bootstrap.bin'
    run(ld,'-m','aarch64elf','-T',script,'--no-undefined','--gc-sections','--icf=safe',
        f'--defsym=fx_card_boot_continue={continuation:#x}',*objects,'-o',elf,timeout=timeout)
    run(objcopy,'-O','binary',elf,binary,timeout=timeout)
    [entry] = [int(line.split()[0],16) for line in run(nm,'--defined-only',elf,timeout=timeout).splitlines()
               if line.endswith(' fx_card_boot_entry')]
    image = binary.read_bytes()
    if entry != loader or not 0 < len(image) <= control-loader:
        raise ValueError('invalid loader address or image size')
    return image
