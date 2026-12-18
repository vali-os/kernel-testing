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
import sys
import tempfile

root = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(root / 'testing'))
import arm64_modules

parser = argparse.ArgumentParser()
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()

host_flags = ['clang', '-std=c11', '-Wall', '-Wextra', '-Werror', '-fms-extensions',
              '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-no-pie',
              '-DKERNELAPI=', '-DKERNELABI=']
for include in ['boot/include', 'librt/libos/include', 'librt/libc/include']:
    host_flags += ['-I', str(root / include)]
host_flags += arm64_modules.include_flags(private=('memory',))
# Arm64BootMemoryFirstMatch logs through <debug.h>. The test counts the messages.
host_flags += ['-I', str(root / 'kernel/include')]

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
qemu_flags += arm64_modules.include_flags(private=('memory',))

mutations = [
    ('RAM above the limit accepted', '            if (end > identityLimit) {', '            if (0) {'),
    ('RAM across the limit accepted', '            if (end > identityLimit) {',
     '            if (entry->PhysicalBase >= identityLimit) {'),
    ('RAM ending at the limit rejected', '            if (end > identityLimit) {',
     '            if (end >= identityLimit) {'),
    ('memory map above the limit accepted', 'if (!boot->Memory.Entries || boot->Memory.Entries >= identityLimit ||',
     'if (!boot->Memory.Entries ||'),
    ('memory map end not checked', '        mapLength > identityLimit - boot->Memory.Entries) {', '        0) {'),
    ('old loader version accepted', 'boot->Magic != VBOOT_MAGIC || boot->Version != VBOOT_VERSION', 'boot->Magic != VBOOT_MAGIC'),
    ('entry size not checked', 'if (boot->Memory.EntrySize != sizeof(*entries) || !boot->Memory.NumberOfEntries) {',
     'if (!boot->Memory.NumberOfEntries) {'),
    ('unknown type accepted', '        if ((unsigned int)entry->Type > VBootMemoryType_DevicePool ||\n            !entry->Length ||',
     '        if (0 ||\n            !entry->Length ||'),
    ('zero length entry accepted', '!entry->Length || entry->Length > UINT64_MAX - entry->PhysicalBase) {\n            return OS_ENOTSUPPORTED;',
     'entry->Length > UINT64_MAX - entry->PhysicalBase) {\n            return OS_ENOTSUPPORTED;'),
    ('overlapping entries accepted',
     'if (entry->PhysicalBase < previousEnd && previousBase < entry->PhysicalBase + entry->Length) {', 'if (0) {'),
    ('RAM rounded into other memory', '            if (ram != previousRam ||', '            if (0 ||'),
    ('NO_MAP free RAM accepted', 'if (!ram || ((entry->PhysicalBase | entry->Length) & BOOT_PAGE_MASK)) {',
     'if (((entry->PhysicalBase | entry->Length) & BOOT_PAGE_MASK)) {'),
    ('unaligned free RAM accepted', 'if (!ram || ((entry->PhysicalBase | entry->Length) & BOOT_PAGE_MASK)) {',
     'if (!ram) {'),
    # Arm64BootMemoryFirstMatch
    ('piece entry end off by one', 'base - entry->PhysicalBase >= entry->Length) {',
     'base - entry->PhysicalBase > entry->Length) {'),
    ('piece entry start excluded', 'if (base < entry->PhysicalBase ||', 'if (base <= entry->PhysicalBase ||'),
    ('piece runs past the range end', 'piece->End = remaining < end - base ? base + remaining : end;',
     'piece->End = base + remaining;'),
    ('gap ends at a later entry than the nearest', 'entries[i].PhysicalBase < gapEnd) {',
     'entries[i].PhysicalBase < end) {'),
    ('gap ends at an entry below base', 'if (entries[i].PhysicalBase > base &&', 'if (1 &&'),
    ('piece attributes not returned', 'piece->Attributes = entry->Attributes;', 'piece->Attributes = 0;'),
    ('piece type not returned', 'piece->Type = entry->Type;', 'piece->Type = VBootMemoryType_Reserved;'),
    ('listed piece reported as not listed', 'piece->Listing = Arm64BootMemoryVisibilityMemoryMap;',
     'piece->Listing = Arm64BootMemoryVisibilityNone;'),
    ('empty piece range accepted', '    if (end <= base) {', '    if (end < base) {'),
    ('reversed piece range accepted', '    if (end <= base) {', '    if (end == base) {'),
    ('invalid piece range not logged', 'ERROR("Arm64BootMemoryFirstMatch: invalid range 0x%llx-0x%llx",',
     '(void)("Arm64BootMemoryFirstMatch: invalid range 0x%llx-0x%llx",'),
    # Arm64BootMemorySaveMap and the lookups that use the saved map
    ('map descriptor not saved', '    g_savedMap = boot->Memory;\n', ''),
    ('cleared map saved over the saved map', 'boot->Memory.NumberOfEntries == 0 || boot->Memory.Entries == 0 ||',
     'boot->Memory.Entries == 0 ||'),
    ('map without an address saved', 'boot->Memory.NumberOfEntries == 0 || boot->Memory.Entries == 0 ||',
     'boot->Memory.NumberOfEntries == 0 ||'),
    ('wrong map entry size saved', '        boot->Memory.EntrySize != sizeof(struct VBootMemoryEntry)) {', '        0) {'),
    ('lookup before saving reads an empty map', '    if (g_savedMap.NumberOfEntries == 0) {\n        return OS_ENOENT;\n    }\n',
     ''),
]


def run_host(source, binary, extra=()):
    subprocess.run(host_flags + list(extra) + [str(root / 'testing/arm64-kernel/boot_memory_test.c'),
                                               str(source), '-o', str(binary)], check=True)
    return subprocess.run([str(binary)], env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'},
                          capture_output=True)


with tempfile.TemporaryDirectory(prefix='vali-boot-memory-') as temporary:
    temporary = Path(temporary)
    source = Path(arm64_modules.source('memory', 'boot-memory.c', absolute=True))
    result = run_host(source, temporary / 'test')
    print(result.stdout.decode(), end='')
    if result.returncode:
        raise SystemExit(result.stderr.decode())

    tables = temporary / 'tables'
    subprocess.run(qemu_flags + [str(root / 'testing/arm64-kernel/boot_tables_test.c'), str(source),
                                 arm64_modules.source('memory', 'device.c', absolute=True),
                                 '-o', str(tables)], check=True)
    subprocess.run(['qemu-aarch64', str(tables)], check=True, timeout=60)

    if args.mutation_check:
        original = source.read_text()
        for name, old, new in mutations:
            assert original.count(old) == 1, name
            mutant = temporary / 'boot-memory.c'
            mutant.write_text(original.replace(old, new))
            # A mutant may leave a parameter unused, which is not what is tested.
            result = run_host(mutant, temporary / 'mutant', ['-Wno-error'])
            assert result.returncode != 0 and b'failed at' in result.stdout, name
            print('Rejected boot memory mutation:', name, flush=True)
