#!/usr/bin/env python3
"""Check the I/O map refresh of the x86 general protection fault handler.

x86_io_fault_test.c includes the production tss.c and the gdt.c of the
build's width. The test runs as an AMD64 program (x64/gdt.c) and as an i386
program (-m32, x32/gdt.c).

Set CC to the compiler. --mutation-check changes the production code in ways
the test must catch.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
IO_FAULT = 'kernel/arch/x86/exceptions/tss.c'
GDT = {
    'amd64': 'kernel/arch/x86/descriptors/gdt-x64.c',
    'i386': 'kernel/arch/x86/descriptors/gdt-x32.c',
}

# Clang links 32-bit sanitizer programs with --export-dynamic, which keeps
# every function of gdt.c and the kernel calls they make. --no-export-dynamic
# lets --gc-sections drop them again (see x86_device_pool_test.py).
ARCHITECTURES = {
    'amd64': ['-D__amd64__'],
    'i386': ['-m32', '-Wl,--no-export-dynamic'],
}

# Each mutation: the macro that names the changed source, the source (None
# for the gdt.c of each width), the text to change, its replacement and what
# the change breaks.
MUTATIONS = (
    ('IO_FAULT_SOURCE', IO_FAULT,
     '    if ((context->Cs & __CS_PRIVILEGE_MASK) == 0) {\n        return false;\n    }\n',
     '',
     'the refresh also runs for kernel mode faults'),
    ('IO_FAULT_SOURCE', IO_FAULT,
     '    if (!TssIoNeedsUpdate(coreBlock, ioMap)) {\n        return false;\n    }\n',
     '',
     'every user mode fault is retried without comparing the maps'),
    ('IO_FAULT_SOURCE', IO_FAULT,
     '    TssUpdateIo(coreBlock, ioMap);\n',
     '',
     'the retry runs without copying the map'),
    ('IO_FAULT_SOURCE', IO_FAULT,
     '    if (ioMap == NULL) {\n        return false;\n    }\n',
     '',
     'a memory space without a map is compared'),
    ('GDT_SOURCE', None,
     '    return memcmp(&tssDescriptor->IoMap[0], ioMap, GDT_IOMAP_SIZE) != 0;',
     '    return memcmp(&tssDescriptor->IoMap[0], ioMap, GDT_IOMAP_SIZE - 1) != 0;',
     'the comparison misses the last byte of the map'),
    ('GDT_SOURCE', None,
     '    return memcmp(&tssDescriptor->IoMap[0], ioMap, GDT_IOMAP_SIZE) != 0;',
     '    return memcmp(&tssDescriptor->IoMap[0], ioMap, GDT_IOMAP_SIZE) == 0;',
     'the comparison answers the opposite'),
)


def compile_flags():
    flags = [os.environ.get('CC', 'clang'), '-std=gnu11', '-fms-extensions',
             '-DMOLLENOS', '-DVALI', '-DTESTING', '-DKERNELAPI=', '-DKERNELABI=',
             '-DSERVICEAPI=static inline', '-DSERVICEABI=', '-Wno-macro-redefined',
             '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
             '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g', '-no-pie']
    for include in ('testing/include', 'kernel/include', 'kernel/arch/x86/cpu/include',
                    'kernel/arch/x86/memory/include', 'kernel/arch/x86/descriptors/include',
                    'kernel/arch/x86/exceptions',
                    'boot/include', 'librt/libos/include', 'librt/libddk/system/include',
                    'librt/libds/include'):
        flags += ['-I', str(ROOT / include)]
    return flags


def build(flags, architecture, binary, defines=()):
    subprocess.run(flags + ARCHITECTURES[architecture] + list(defines) +
                   [str(ROOT / 'testing' / 'x86_io_fault_test.c'), '-o', str(binary)], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    flags = compile_flags()
    environment = {**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'}
    with tempfile.TemporaryDirectory(prefix='vali-x86-io-fault-') as directory:
        output = Path(directory)
        for architecture in ARCHITECTURES:
            binary = output / ('io-fault-' + architecture)
            build(flags, architecture, binary)
            subprocess.run([str(binary)], env=environment, check=True, timeout=10)
            print(f'x86 I/O map refresh ({architecture}): passed', flush=True)
        if not args.mutation_check:
            return
        rejected = 0
        for macro, source, before, after, reason in MUTATIONS:
            for architecture in ARCHITECTURES:
                path = source if source is not None else GDT[architecture]
                text = (ROOT / path).read_text()
                assert text.count(before) == 1, before
                mutant = output / (architecture + '-' + Path(path).name)
                mutant.write_text(text.replace(before, after))
                binary = output / ('io-fault-mutant-' + architecture)
                build(flags, architecture, binary, [f'-D{macro}="{mutant.as_posix()}"'])
                result = subprocess.run([str(binary)], env=environment, capture_output=True, timeout=10)
                if result.returncode == 0:
                    raise RuntimeError(f'Undetected regression ({architecture}): {reason}')
                rejected += 1
                print(f'Rejected mutation ({architecture}): {reason}', flush=True)
        print(f'{rejected} mutations rejected')


if __name__ == '__main__':
    main()
