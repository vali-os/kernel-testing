#!/usr/bin/env python3
"""Run the actual early ARM64 memory policy with ASan/UBSan, and count the boot
tables the identity map uses for a laptop-shaped memory map under qemu-aarch64.
The program under qemu-aarch64 also checks which pages get a code sync, and that
a range of pages is reserved or mapped under bounded holds of the page table lock.

--mutation-check also checks that the host test rejects deliberate breakage of
boot-memory.c, and the qemu-aarch64 program breakage of the code sync and of the
page ranges in memory.c. Each mutant is a private copy, the source is never
edited.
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
                'librt/libos/include', 'librt/libddk/system/include', 'librt/libds/include',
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


# Breakage of the code sync in memory.c. boot_tables_test.c must reject it.
table_mutations = [
    ('no code sync for new pages', 'if ((attributes & TABLE_VALID) && __IsUserCode(attributes) && count > 0) {', 'if (0) {'),
    ('code sync for reservations', 'if ((attributes & TABLE_VALID) && __IsUserCode(attributes) && count > 0) {',
     'if (__IsUserCode(attributes) && count > 0) {'),
    ('code sync for an empty call', '__IsUserCode(attributes) && count > 0) {', '__IsUserCode(attributes)) {'),
    ('code sync for pages that are not executable', 'return (value & PAGE_USER) && !(value & PAGE_UXN);',
     'return (value & PAGE_USER) != 0;'),
    ('only the first new page synced', '        for (int i = 0; i < count; i++) {\n            __SyncCodeInFrame(physical[i]',
     '        for (int i = 0; i < 1; i++) {\n            __SyncCodeInFrame(physical[i]'),
    ('code sync completed for each page', '            __SyncCodeInFrame(physical[i], ARM64_PAGE_SIZE);\n        }\n        Arm64CodeSyncFinish();',
     '            __SyncCodeInFrame(physical[i], ARM64_PAGE_SIZE);\n            Arm64CodeSyncFinish();\n        }'),
    ('code sync of new pages not completed',
     '            __SyncCodeInFrame(physical[i], ARM64_PAGE_SIZE);\n        }\n        Arm64CodeSyncFinish();',
     '            __SyncCodeInFrame(physical[i], ARM64_PAGE_SIZE);\n        }'),
    ('frame touched without a kernel mapping', 'if (content != Arm64RangeCachedRam && content != Arm64RangeUncachedRam) {\n        WARNING', 'if (0) {\n        WARNING'),
    ('uncached RAM left out', 'if (content != Arm64RangeCachedRam && content != Arm64RangeUncachedRam) {\n        WARNING',
     'if (content != Arm64RangeCachedRam) {\n        WARNING'),
    ('no code sync on commit', '    __SyncReservedCode(space, address, physical, count);\n\n', ''),
    ('code sync on commit under the table lock',
     '    __SyncReservedCode(space, address, physical, count);\n\n    SpinlockAcquireIrq(&g_tableLock);',
     '    SpinlockAcquireIrq(&g_tableLock);\n    __SyncReservedCode(space, address, physical, count);\n'),
    ('code sync of committed data pages', 'if ((attributes & (userCode | MAPPING_COMMIT)) == userCode) {', 'if (attributes) {'),
    ('committed page synced again', 'if ((attributes & (userCode | MAPPING_COMMIT)) == userCode) {',
     'if ((attributes & userCode) == userCode) {'),
    ('code sync on commit not completed', '    if (synced != 0) {', '    if (0) {'),
    ('code sync on commit always completed', '    if (synced != 0) {', '    if (1) {'),
    ('commit looks at the first page only', '            synced++;\n        }\n        address += ARM64_PAGE_SIZE;',
     '            synced++;\n        }'),
    ('no code sync on update', 'if ((replacement & TABLE_VALID) && __IsUserCode(replacement) && count > 0) {', 'if (0) {'),
    ('code sync on every update', 'if ((replacement & TABLE_VALID) && __IsUserCode(replacement) && count > 0) {', 'if (1) {'),
    ('only the first updated page synced', 'ArchMmuSyncCode(space, address, (size_t)count * ARM64_PAGE_SIZE);',
     'ArchMmuSyncCode(space, address, ARM64_PAGE_SIZE);'),
    ('range syncs whole pages', '            __SyncCodeInFrame(physical, step);',
     '            __SyncCodeInFrame(physical & ~(ARM64_PAGE_SIZE - 1ULL), ARM64_PAGE_SIZE);'),
    ('range steps from an unaligned address', 'step = ARM64_PAGE_SIZE - (address & (ARM64_PAGE_SIZE - 1));', 'step = ARM64_PAGE_SIZE;'),
    ('range goes past its end', '        if (step > length) {\n            step = length;\n        }\n',
     '        if (step > length) {\n            length = step;\n        }\n'),
    ('virtual address used for the sync', '            __SyncCodeInFrame(physical, step);',
     '            Arm64CodeSyncRange(address, step);'),
    ('a committed page reported as a missing one', 'if (!entry || level != ARM64_TABLE_PAGE_LEVEL || !*entry) {\n            status = OS_ENOENT;\n'
     '            break;\n        }\n\n        // Another thread',
     'if (!entry || level != ARM64_TABLE_PAGE_LEVEL || !(*entry & PAGE_RESERVED)) {\n            status = OS_ENOENT;\n'
     '            break;\n        }\n\n        // Another thread'),
    ('a missing page reported as a committed one', '            status = *committedOut == 0 ? OS_EEXISTS : OS_EINCOMPLETE;\n            break;\n        }\n\n'
     '        // Replace the placeholder', '            status = OS_EEXISTS;\n            break;\n        }\n\n        // Replace the placeholder'),
    ('a committed page gets the new frame', '        if (!(*entry & PAGE_RESERVED)) {\n            status = *committedOut', '        if (0) {\n            status = *committedOut'),
    ('page not zeroed', '    memset((void*)Arm64RamKernelAddress(frame), 0, ARM64_PAGE_SIZE);\n', ''),
    ('wrong page zeroed', 'memset((void*)Arm64RamKernelAddress(frame), 0', 'memset((void*)Arm64RamKernelAddress(frame + ARM64_PAGE_SIZE), 0'),
    ('zeros of an uncached page left in the cache', 'if ((flags & MAPPING_NOCACHE) && content == Arm64RangeCachedRam) {', 'if (0) {'),
    ('cache cleaned for every page', 'if ((flags & MAPPING_NOCACHE) && content == Arm64RangeCachedRam) {', 'if (1) {'),
    ('cache cleaned for uncached RAM', 'if ((flags & MAPPING_NOCACHE) && content == Arm64RangeCachedRam) {', 'if (flags & MAPPING_NOCACHE) {'),
    ('uncached RAM not zeroed', 'if (content != Arm64RangeCachedRam && content != Arm64RangeUncachedRam) {\n        ERROR',
     'if (content != Arm64RangeCachedRam) {\n        ERROR'),
    ('empty range synced', '    if (length == 0) {\n        return;\n    }\n\n    while (length != 0) {', '    while (length != 0) {'),
]

# Breakage of the lock holds and table synchronizations that a range of new
# entries gets, and of the batches of a reservation. The same test must reject it.
NEXT_ENTRY = '        (*installedOut)++;\n        address += ARM64_PAGE_SIZE;\n'
INSTALL_END = ('    // installedOut tells the caller which pages remain installed after an error.\n'
               '    __SynchronizeTables();\n    SpinlockReleaseIrq(&g_tableLock);\n')
RESERVED_COUNT = '        *reservedOut += reserved;\n'
RESERVE_STOP = '        if (status != OS_EOK) {\n            break;\n        }\n'
BATCH_LIMIT = '        int batch = MIN(count - *reservedOut, (int)ARM64_TABLE_ENTRIES);'
range_mutations = [
    ('tables synchronized for each page', NEXT_ENTRY, NEXT_ENTRY + '        __SynchronizeTables();\n'),
    ('lock taken for each page', NEXT_ENTRY,
     NEXT_ENTRY + '        SpinlockReleaseIrq(&g_tableLock);\n        SpinlockAcquireIrq(&g_tableLock);\n'),
    ('tables not synchronized', INSTALL_END, INSTALL_END.replace('    __SynchronizeTables();\n', '')),
    ('tables synchronized without the lock', INSTALL_END,
     INSTALL_END.replace('    __SynchronizeTables();\n', '') + '    __SynchronizeTables();\n'),
    ('installed pages not counted', NEXT_ENTRY, '        address += ARM64_PAGE_SIZE;\n'),
    ('reserved pages not counted', RESERVED_COUNT, '        reserved = MIN(reserved, 0);\n' + RESERVED_COUNT),
    ('pages of a failed batch not counted', RESERVED_COUNT + RESERVE_STOP, RESERVE_STOP + RESERVED_COUNT),
    ('reservation continued after an error', RESERVED_COUNT + RESERVE_STOP,
     RESERVED_COUNT + RESERVE_STOP.replace('status != OS_EOK', 'status != OS_EOK && reserved == 0')),
    ('reservation without a batch limit', BATCH_LIMIT, '        int batch = count - *reservedOut;'),
    ('batch of one page too many', BATCH_LIMIT, BATCH_LIMIT.replace('ARM64_TABLE_ENTRIES', 'ARM64_TABLE_ENTRIES + 1')),
    ('batch address not advanced', '        address += (vaddr_t)batch * ARM64_PAGE_SIZE;\n', ''),
    ('reservation committed', '__EncodeAttributes(flags & ~MAPPING_COMMIT);', '__EncodeAttributes(flags);'),
    ('occupied slot overwritten',
     '        if (level != ARM64_TABLE_PAGE_LEVEL || *entry) {\n            status = OS_EEXISTS;',
     '        if (level != ARM64_TABLE_PAGE_LEVEL) {\n            status = OS_EEXISTS;'),
    ('occupied slot skipped',
     '        if (level != ARM64_TABLE_PAGE_LEVEL || *entry) {\n            status = OS_EEXISTS;\n            break;\n        }',
     '        if (level != ARM64_TABLE_PAGE_LEVEL || *entry) {\n            status = OS_EEXISTS;\n'
     '            address += ARM64_PAGE_SIZE;\n            continue;\n        }'),
    ('failed table allocation reported as an occupied slot',
     '        if (!entry) {\n            status = OS_EOOM;', '        if (!entry) {\n            status = OS_EEXISTS;'),
    ('persistent pages reported as freed', '(*entry & TABLE_VALID) && !(*entry & PAGE_PERSISTENT)) {\n            freed[',
     '(*entry & TABLE_VALID)) {\n            freed['),
    ('first frame used for the whole range', '(physical ? physical[i] : 0)', '(physical ? physical[0] : 0)'),
]

# The end of the function that commits or updates pages, up to the comment of the
# function after it.
COMMIT_END = ('    SpinlockReleaseIrq(&g_tableLock);\n    return status;\n}\n', '\n/**\n * @brief Zeroes a page of RAM')
UPDATE_END = (COMMIT_END[0], '\n/**\n * @brief Removes page entries')

# The end of ArchMmuSetVirtualPages.
SET_INSTALL = '    return __InstallEntries(space, address, physical, count, attributes, updatedOut);\n'


def sync_after(end, sync):
    """Return the replacement that does a sync after the entries are written."""
    return ''.join(end), end[0].replace('    return status;', sync + '    return status;') + end[1]


# Breakage of a reservation that needs two changes.
batch_mutations = [
    ('reserved pages of the last batch only',
     [('    *reservedOut = 0;\n', '    int total = 0;\n    *reservedOut = 0;\n'),
      (RESERVED_COUNT + RESERVE_STOP, '        total += reserved;\n        *reservedOut = reserved;\n' +
       RESERVE_STOP.replace('status != OS_EOK', 'status != OS_EOK || total >= count'))]),
]

# Breakage that ends the program with a fault: (name, old, new, the last text before it).
CLEARED = 'if (freed != NULL && (*entry & TABLE_VALID) && !(*entry & PAGE_PERSISTENT)) {'
crash_mutations = [
    ('frames written to a missing list (the code from before 2026-12-28)', CLEARED, CLEARED.replace('freed != NULL && ', ''),
     b'ARM64 pages cleared without a list: '),
]

# Breakage that needs two changes: the sync moves behind the entries.
order_mutations = [
    ('new pages mapped before their sync',
     [('if ((attributes & TABLE_VALID) && __IsUserCode(attributes) && count > 0) {', 'if (0) {'),
      (SET_INSTALL, SET_INSTALL.replace('return', 'oserr_t status =') +
       '    if (__IsUserCode(attributes)) {\n        __SyncCodeInFrame(physical[0], ARM64_PAGE_SIZE);\n'
       '        Arm64CodeSyncFinish();\n    }\n    return status;\n')]),
    ('reserved pages committed before their sync',
     [('    __SyncReservedCode(space, address, physical, count);\n\n', ''),
      sync_after(COMMIT_END, '    __SyncCodeInFrame(physical[0], ARM64_PAGE_SIZE);\n    Arm64CodeSyncFinish();\n')]),
    ('pages made executable before their sync',
     [('if ((replacement & TABLE_VALID) && __IsUserCode(replacement) && count > 0) {', 'if (0) {'),
      sync_after(UPDATE_END, '    if (__IsUserCode(replacement)) {\n'
                             '        ArchMmuSyncCode(space, address - count * ARM64_PAGE_SIZE, count * ARM64_PAGE_SIZE);\n    }\n')]),
]


def run_tables(memory, source, binary, extra=()):
    subprocess.run(qemu_flags + list(extra) + [f'-DMEMORY_SOURCE="{memory}"',
                                               str(root / 'testing/arm64-kernel/boot_tables_test.c'), str(source),
                                               arm64_modules.source('memory', 'device.c', absolute=True),
                                               '-o', str(binary)], check=True)
    return subprocess.run(['qemu-aarch64', str(binary)], capture_output=True, timeout=60)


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

    memory = Path(arm64_modules.source('memory', 'memory.c', absolute=True))
    result = run_tables(memory, source, temporary / 'tables')
    print(result.stdout.decode(), end='')
    if result.returncode:
        raise SystemExit(result.stderr.decode() or 1)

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

        original = memory.read_text()
        single_mutations = [(name, [(old, new)]) for name, old, new in table_mutations + range_mutations]
        for name, replacements in single_mutations + batch_mutations + order_mutations:
            mutated = original
            for old, new in replacements:
                assert mutated.count(old) == 1, name
                mutated = mutated.replace(old, new)
            mutant = temporary / 'memory.c'
            mutant.write_text(mutated)
            result = run_tables(mutant, source, temporary / 'mutant', ['-w'])
            assert result.returncode != 0 and b'failed at' in result.stdout, name
            print('Rejected page table mutation:', name, flush=True)
        for name, old, new, last in crash_mutations:
            assert original.count(old) == 1, name
            mutant = temporary / 'memory.c'
            mutant.write_text(original.replace(old, new))
            result = run_tables(mutant, source, temporary / 'mutant', ['-w'])
            assert result.returncode < 0 and result.stdout.endswith(last), name
            print('Rejected page table mutation:', name, flush=True)
        print(f'Rejected {len(mutations)} boot memory, {len(table_mutations) + len(order_mutations)} code sync '
              f'and {len(range_mutations) + len(batch_mutations) + len(crash_mutations)} page range mutations')
