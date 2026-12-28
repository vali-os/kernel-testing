#!/usr/bin/env python3
"""Check how x86 zeroes a page of RAM before a program can see it (ArchMmuZeroFrame).

The kernel of x86 has no mapping of all RAM. So each core has one kernel address, and the
function maps the page there, zeroes it and removes the mapping. Two users must never meet at
the address, and the core must forget the old page before the next one.

x86_zero_frame_test.c runs the production kernel/arch/x86/memory/memory.c for AMD64 and for
i386. --mutation-check breaks each rule in a copy of the file and requires that a check of the
rule fails. CC names another clang. A host without 32-bit libraries leaves the i386 build out,
and the output says so."""
import argparse
import os
from pathlib import Path
import re
import tempfile
import subprocess

import x86_no_execute_test as shared

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / shared.MEMORY
HARNESS = ('testing/x86_zero_frame_test.c', 'testing/x86_zero_frame_host.c')
TIMEOUT = 60

DISABLE = '    irqState = ArchIrqStateDisable();\n    address = CpuCorePlatformBlock(CpuCoreCurrent())->ZeroingPage;\n'
STORE = ('    atomic_store(&pageTable->Pages[PAGE_TABLE_INDEX(address)], (frame & PAGE_FRAME_MASK) | attributes);\n')
ZERO = '    memset((void*)address, 0, PAGE_SIZE);\n'
CLEAR = '    atomic_store(&pageTable->Pages[PAGE_TABLE_INDEX(address)], 0);\n'
DROP = '    memory_invalidate_addr(address);\n    ArchIrqStateRestore(irqState);\n'
NO_ADDRESS = '        ArchIrqStateRestore(irqState);\n        ERROR("ArchMmuZeroFrame: the core has no address'
NO_TABLE = '        ArchIrqStateRestore(irqState);\n        ERROR("ArchMmuZeroFrame: there is no page table'
KEEP = '    if (block->ZeroingPage != 0) {\n        return OS_EOK;\n    }\n'
RESTORE = 'ArchIrqStateRestore(irqState);'

# (reason, rule that must fail, text, replacement). Each text is in the file once.
MUTATIONS = [
    ('the page is not zeroed', 'zeros', ZERO, ''),
    ('only a part of the page is zeroed', 'zeros', ZERO, ZERO.replace('PAGE_SIZE', 'PAGE_SIZE - 8')),
    ('the translation is kept', 'translation', DROP, DROP.replace('    memory_invalidate_addr(address);\n', '')),
    ('the entry is taken away before the page is zeroed', 'frame', ZERO, CLEAR + ZERO),
    ('the translation is dropped after interrupts are on again', 'translation', DROP,
     '    ArchIrqStateRestore(irqState);\n    memory_invalidate_addr(address);\n'),
    ('the entry stays in the page table', 'entry', CLEAR, ''),
    ('interrupts stay on', 'interrupts', 'irqState = ArchIrqStateDisable();', 'irqState = 1;'),
    ('the core is chosen before interrupts are off', 'core', DISABLE,
     '    address = CpuCorePlatformBlock(CpuCoreCurrent())->ZeroingPage;\n    irqState = ArchIrqStateDisable();\n'),
    ('interrupts are always turned on afterwards', 'interrupts', DROP, DROP.replace(RESTORE, 'ArchIrqStateRestore(1);')),
    ('interrupts stay off without an address', 'interrupts', NO_ADDRESS, NO_ADDRESS.replace(RESTORE, '')),
    ('interrupts stay off without a page table', 'interrupts', NO_TABLE, NO_TABLE.replace(RESTORE, '')),
    ('all cores use the address of the boot core', 'core', 'CpuCorePlatformBlock(CpuCoreCurrent())->ZeroingPage',
     'CpuCorePlatformBlock((CpuCoreCurrent(), (SystemCpuCore_t*)0x100))->ZeroingPage'),
    ('another page is zeroed', 'frame', STORE, STORE.replace('(frame & PAGE_FRAME_MASK)', '((frame & PAGE_FRAME_MASK) ^ PAGE_SIZE)')),
    ('the page is read-only', 'access', 'attributes = PAGE_PRESENT | PAGE_WRITE;', 'attributes = PAGE_PRESENT;'),
    ('a program can use the address', 'access', 'attributes = PAGE_PRESENT | PAGE_WRITE;',
     'attributes = PAGE_PRESENT | PAGE_WRITE | PAGE_USER;'),
    ('the entry is global', 'access', 'attributes = PAGE_PRESENT | PAGE_WRITE;', 'attributes = PAGE_PRESENT | PAGE_WRITE | PAGE_GLOBAL;'),
    ('an uncached page is zeroed in the cache', 'memory-type', '        attributes |= PAGE_CACHE_DISABLE;\n', ''),
    ('page 0 is zeroed', 'frame', 'if (frame == 0 || (frame & ATTRIBUTE_MASK) != 0) {', 'if ((frame & ATTRIBUTE_MASK) != 0) {'),
    ('an address inside a page is taken', 'refused', 'if (frame == 0 || (frame & ATTRIBUTE_MASK) != 0) {', 'if (frame == 0) {'),
    ('a second start of a core takes another address', 'create', KEEP, ''),
    ('a core without an address starts', 'create', '    if (block->ZeroingPage == 0) {\n', '    if (0) {\n'),
]


def test(directory, bits, text, reason='the test'):
    """Builds and runs the test with this text of memory.c. Returns the output and the broken rules."""
    directory.mkdir()
    source = directory / 'memory.c'
    source.write_text(text)
    flags = [os.environ.get('CC', 'clang'), f'-m{bits}', '-std=gnu11', '-fms-extensions', '-O1', '-g', '-fno-pie',
             '-ffunction-sections', '-fdata-sections', '-Werror=implicit-function-declaration']
    kernel = ['-DMOLLENOS', '-DVALI', '-D__LIBDS_KERNEL__', '-DKERNELAPI=', '-DKERNELABI=', '-DSERVICEAPI=',
              '-DSERVICEABI=', '-D__time64_t=int64_t', '-DNDEBUG', '-Wno-macro-redefined', '-Wno-atomic-alignment',
              '-I', ROOT / 'testing/include']
    for include in shared.INCLUDES:
        kernel += ['-I', ROOT / include]
    objects = []
    for path, extra in ((source, kernel), (ROOT / HARNESS[0], kernel), (ROOT / HARNESS[1], []), (ROOT / shared.ATOMIC, ['-w'])):
        objects.append(directory / f'{path.stem}.o')
        shared.run([*flags, *extra, '-c', path, '-o', objects[-1]], f'{path.name} for {bits} bits ({reason})')
    binary = directory / 'x86-zero-frame'
    # The rest of memory.c is not used, so what it calls is missing on purpose.
    shared.run([*flags, *objects, '-no-pie', '-Wl,--gc-sections', '-Wl,--unresolved-symbols=ignore-all', '-o', binary],
               f'{bits} bits ({reason})')
    try:
        result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=TIMEOUT)
    except subprocess.TimeoutExpired:
        raise SystemExit(f'x86_zero_frame_test: the test hangs: {reason}')
    failed = re.findall(r'^FAIL ([\w-]+):', result.stdout, re.M)
    if result.returncode != (1 if failed else 0):
        raise SystemExit(f'x86_zero_frame_test: the test ended with {result.returncode}: {reason}\n'
                         f'{result.stdout[-2000:]}{result.stderr[-2000:]}')
    return result.stdout, failed


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    text = SOURCE.read_text()
    with tempfile.TemporaryDirectory(prefix='vali-x86-zero-frame-') as name:
        directory = Path(name)
        sizes = [64]
        if shared.can_run_32_bit(directory):
            sizes.append(32)
        else:
            print('i386: left out, as this host runs no 32-bit programs')
        for bits in sizes:
            output, failed = test(directory / f'production-{bits}', bits, text)
            print(output, end='')
            if failed:
                raise SystemExit('x86_zero_frame_test: the test failed')
        if args.mutation_check:
            for number, (reason, rule, before, after) in enumerate(MUTATIONS):
                if text.count(before) != 1:
                    raise SystemExit(f'x86_zero_frame_test: "{reason}" does not fit the source')
                for bits in sizes:
                    _, failed = test(directory / f'mutant-{number}-{bits}', bits, text.replace(before, after), reason)
                    if rule not in failed:
                        raise SystemExit(f'x86_zero_frame_test: mutation not caught with {bits} bits: {reason}\n'
                                         f'expected {rule}, got {sorted(set(failed))}')
                print(f'Rejected mutation: {reason} ({", ".join(sorted(set(failed)))})', flush=True)
            print(f'{len(MUTATIONS)} mutations rejected')
    print('x86_zero_frame_test: PASS')


if __name__ == '__main__':
    main()
