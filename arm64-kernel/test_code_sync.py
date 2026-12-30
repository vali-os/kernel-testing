#!/usr/bin/env python3
"""Check the cache instructions of the AArch64 code sync under qemu-aarch64.

code_sync_test.c includes the production cpu.c with the system registers and
the cache instructions replaced by a log. --mutation-check also checks that the
test rejects deliberate breakage of cpu.c. Each mutant is a private copy, the
source is never edited.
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

flags = [os.environ.get('VALI_CLANG', '/usr/local/valicc/bin/clang'), '--target=aarch64-linux-gnu',
         '-fuse-ld=lld', '-nostdlib', '-static', '-ffreestanding', '-fno-builtin',
         '-fno-stack-protector', '-Wl,-e,_start', '-O2', '-std=gnu11', '-fms-extensions',
         '-mno-outline-atomics', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
         '-DMOLLENOS', '-D_INTEGRAL_MAX_BITS=64', '-DLIBC_KERNEL', '-D__LIBDS_KERNEL__',
         '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-unused-parameter']
for include in ['librt/libfdt/include', 'kernel/include', 'boot/include', 'librt/libc/include',
                'librt/libos/include', 'librt/libddk/system/include', 'librt/libds/include',
                'librt/libacpi/source/include']:
    flags += ['-I' + str(root / include)]
flags += arm64_modules.include_flags()

mutations = [
    ('cache properties of a CPU not recorded', '    __RecordCacheType(coreId);\n', ''),
    ('boot CPU does not replace the initial value', '    if (coreId == 0) {', '    if (0) {'),
    ('every CPU replaces the system value', '    if (coreId == 0) {', '    if (1) {'),
    ('one CPU is enough to leave out a step', 'combined = first & second & (ARM64_CTR_IDC | ARM64_CTR_DIC | ARM64_CTR_INSTRUCTION_POLICY);',
     'combined = ((first | second) & (ARM64_CTR_IDC | ARM64_CTR_DIC)) | (first & second & ARM64_CTR_INSTRUCTION_POLICY);'),
    ('one PIPT CPU makes the system PIPT', 'combined = first & second & (ARM64_CTR_IDC | ARM64_CTR_DIC | ARM64_CTR_INSTRUCTION_POLICY);',
     'combined = (first & second & (ARM64_CTR_IDC | ARM64_CTR_DIC)) | ((first | second) & ARM64_CTR_INSTRUCTION_POLICY);'),
    ('largest data line used', 'combined |= firstData < secondData ?', 'combined |= firstData > secondData ?'),
    ('largest instruction line used', 'combined |= firstInstruction < secondInstruction ?',
     'combined |= firstInstruction > secondInstruction ?'),
    ('sync uses the running CPU only',
     '    uint64_t  cacheType = atomic_load_explicit(&g_systemCacheType, memory_order_acquire);\n    uintptr_t end = address + length;\n',
     '    uint64_t  cacheType;\n    uintptr_t end = address + length;\n    ARM64_READ_SYSTEM(ctr_el0, cacheType);\n'),
    ('DIC ignored for the whole cache', 'return !(cacheType & ARM64_CTR_DIC) &&\n', 'return'),
    ('only VIPT empties the whole cache', '!= ARM64_CTR_POLICY_PIPT;', '== (2ULL << 14);'),
    ('zero length not ignored', '    if (length == 0) {\n        return;\n    }\n\n    // DC CVAU', '    // DC CVAU'),
    ('IDC ignored', '    if (!(cacheType & ARM64_CTR_IDC)) {', '    if (1) {'),
    ('data cache never cleaned', '    if (!(cacheType & ARM64_CTR_IDC)) {', '    if (0) {'),
    ('data line of the instruction field', '((cacheType >> ARM64_CTR_DATA_SHIFT) & ARM64_FEATURE_FIELD_MASK);\n        for',
     '(cacheType & ARM64_FEATURE_FIELD_MASK);\n        for'),
    ('clean starts inside a line',
     'for (current = address & ~(line - 1); current < end; current += line) {\n            ARM64_CACHE_LINE("dc cvau"',
     'for (current = address; current < end; current += line) {\n            ARM64_CACHE_LINE("dc cvau"'),
    ('clean goes one line too far',
     'current < end; current += line) {\n            ARM64_CACHE_LINE("dc cvau"',
     'current <= end; current += line) {\n            ARM64_CACHE_LINE("dc cvau"'),
    ('invalidation starts inside a line',
     'for (current = address & ~(line - 1); current < end; current += line) {\n        ARM64_CACHE_LINE("ic ivau"',
     'for (current = address; current < end; current += line) {\n        ARM64_CACHE_LINE("ic ivau"'),
    ('invalidation stops one line early',
     'current < end; current += line) {\n        ARM64_CACHE_LINE("ic ivau"',
     'current + line < end; current += line) {\n        ARM64_CACHE_LINE("ic ivau"'),
    ('DIC ignored by address', '    if ((cacheType & ARM64_CTR_DIC) || __InvalidatesWholeCache(cacheType)) {',
     '    if (__InvalidatesWholeCache(cacheType)) {'),
    ('other policies invalidated by address', '    if ((cacheType & ARM64_CTR_DIC) || __InvalidatesWholeCache(cacheType)) {',
     '    if (cacheType & ARM64_CTR_DIC) {'),
    ('no wait between clean and invalidation by address',
     '    ARM64_CACHE_STEP("dsb ish");\n    line = ', '    line = '),
    ('whole cache never emptied', '    if (__InvalidatesWholeCache(cacheType)) {\n        ARM64', '    if (0) {\n        ARM64'),
    ('no wait before the whole cache is emptied',
     '        ARM64_CACHE_STEP("dsb ish");\n        ARM64_CACHE_STEP("ic ialluis");', '        ARM64_CACHE_STEP("ic ialluis");'),
    ('only this CPU emptied', 'ARM64_CACHE_STEP("ic ialluis");', 'ARM64_CACHE_STEP("ic iallu");'),
    ('no wait at the end', '    ARM64_CACHE_STEP("dsb ish");\n    ARM64_CACHE_STEP("isb");', '    ARM64_CACHE_STEP("isb");'),
    ('fetched instructions kept', '    ARM64_CACHE_STEP("dsb ish");\n    ARM64_CACHE_STEP("isb");', '    ARM64_CACHE_STEP("dsb ish");'),
]


def run(source, binary, extra=()):
    subprocess.run(flags + list(extra) + [f'-DCPU_SOURCE="{source}"',
                                          str(root / 'testing/arm64-kernel/code_sync_test.c'),
                                          '-o', str(binary)], check=True)
    return subprocess.run(['qemu-aarch64', str(binary)], capture_output=True, timeout=60)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix='vali-code-sync-') as temporary:
        temporary = Path(temporary)
        source = Path(arm64_modules.source('cpu', 'cpu.c', absolute=True))
        result = run(source, temporary / 'test')
        print(result.stdout.decode(), end='')
        if result.returncode:
            raise SystemExit(result.stderr.decode() or 1)

        if args.mutation_check:
            original = source.read_text()
            for name, old, new in mutations:
                assert original.count(old) == 1, name
                mutant = temporary / 'cpu.c'
                mutant.write_text(original.replace(old, new))
                # A mutant may leave a function or variable unused, which is not what is tested.
                result = run(mutant, temporary / 'mutant', ['-w'])
                assert result.returncode != 0 and b'failed at' in result.stdout, name
                print('Rejected code sync mutation:', name, flush=True)
            print(f'Rejected {len(mutations)} code sync mutations')


if __name__ == '__main__':
    main()
