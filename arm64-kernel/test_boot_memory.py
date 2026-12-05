#!/usr/bin/env python3
"""Run the actual early ARM64 memory policy with ASan/UBSan, and count the boot
tables the identity map uses for a laptop-shaped memory map under qemu-aarch64.

--mutation-check also checks that the host test rejects deliberate breakage of
boot-memory.c. Each mutant is a private copy, the source is never edited.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser()
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()

host_flags = ['clang', '-std=c11', '-Wall', '-Wextra', '-Werror', '-fms-extensions',
              '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-no-pie',
              '-DKERNELAPI=', '-DKERNELABI=']
for include in ['boot/include', 'librt/libos/include', 'librt/libc/include',
                'kernel/arch/aarch64/common']:
    host_flags += ['-I', str(root / include)]

# The table test includes memory.c, which holds AArch64 system instructions.
qemu_flags = [os.environ.get('VALI_CLANG', '/usr/local/valicc/bin/clang'), '--target=aarch64-linux-gnu',
              '-fuse-ld=lld', '-nostdlib', '-static', '-ffreestanding', '-fno-builtin',
              '-fno-stack-protector', '-Wl,-e,_start', '-O2', '-std=gnu11', '-fms-extensions',
              '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
              '-DMOLLENOS', '-D_INTEGRAL_MAX_BITS=64', '-DLIBC_KERNEL', '-D__LIBDS_KERNEL__',
              '-U__amd64__', '-D__aarch64__',
              '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-unused-parameter']
for include in ['librt/libfdt/include', 'kernel/include', 'boot/include', 'librt/libc/include',
                'librt/libos/include', 'librt/libddk/include', 'librt/libds/include',
                'librt/libacpi/source/include']:
    qemu_flags += ['-I' + str(root / include)]

mutations = [
    ('high RAM left available', '            entry->Type = VBootMemoryType_Reserved;', '            ;'),
    ('crossing entry not cut', '            entry->Length = identityLimit - entry->PhysicalBase;', '            ;'),
    ('firmware RAM counted as free', 'if (entry->Type == VBootMemoryType_Available) {\n        unused->AvailableBytes',
     'if (1) {\n        unused->AvailableBytes'),
    ('unused base not the lowest', 'if (!unused->End || base < unused->Base) {', 'if (!unused->End) {'),
    ('NO_MAP RAM moved', 'if (!Arm64BootMemoryIsRam(entry) || end <= identityLimit) {', 'if (end <= identityLimit) {'),
    ('unaligned limit accepted', 'if (identityLimit & BOOT_PAGE_MASK) {', 'if (0) {'),
    ('boot ranges above the limit accepted', 'return base < limit && length <= limit - base;', 'return true;'),
    ('ramdisk not checked', '        !__BelowLimit(boot->Ramdisk.Data, boot->Ramdisk.Length, identityLimit)) {',
     '        0) {'),
    ('RAM above the limit validated', '            if (end > identityLimit) {', '            if (0) {'),
]


def run_host(source, binary, extra=()):
    subprocess.run(host_flags + list(extra) + [str(root / 'testing/arm64-kernel/boot_memory_test.c'),
                                               str(source), '-o', str(binary)], check=True)
    return subprocess.run([str(binary)], env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'},
                          capture_output=True)


with tempfile.TemporaryDirectory(prefix='vali-boot-memory-') as temporary:
    temporary = Path(temporary)
    source = root / 'kernel/arch/aarch64/common/boot-memory.c'
    result = run_host(source, temporary / 'test')
    print(result.stdout.decode(), end='')
    if result.returncode:
        raise SystemExit(result.stderr.decode())

    tables = temporary / 'tables'
    subprocess.run(qemu_flags + [str(root / 'testing/arm64-kernel/boot_tables_test.c'), str(source),
                                 '-o', str(tables)], check=True)
    subprocess.run(['qemu-aarch64', str(tables)], check=True, timeout=60)

    if args.mutation_check:
        original = source.read_text()
        for name, old, new in mutations:
            assert original.count(old) == 1, name
            mutant = temporary / 'boot-memory.c'
            mutant.write_text(original.replace(old, new).replace(
                '#include "boot-memory.h"', '#include "' + str(source.parent / 'boot-memory.h') + '"'))
            # A mutant may leave a parameter unused, which is not what is tested.
            result = run_host(mutant, temporary / 'mutant', ['-Wno-error'])
            assert result.returncode != 0 and b'failed at' in result.stdout, name
            print('Rejected boot memory mutation:', name, flush=True)
