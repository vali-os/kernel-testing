#!/usr/bin/env python3
"""Check which exceptions of AMD64 run on a stack of their own.

The page fault handler can wait for a lock, and another thread runs on the core meanwhile.
A stack that belongs to the core would then be used twice, and the saved registers of the
first thread would be lost. So the handler must run on the kernel stack of its thread. The
double fault, the NMI, the machine check and the debug exception keep their own stacks, as
the stack of the thread may not be usable when they happen.

x86_fault_stack_test.c builds the table with the production kernel/arch/x86/descriptors/idt-x64.c and
reads it as the CPU does. --mutation-check breaks each rule in a copy of the file and
requires that a check of the rule fails. The first mutation is the line from before the
repair. CC names another clang."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'kernel/arch/x86/descriptors/idt-x64.c'
INCLUDES = ('kernel/include', 'kernel/arch/x86/cpu/include', 'kernel/arch/x86/descriptors/include',
            'boot/include', 'librt/libc/include', 'librt/libos/include', 'librt/libddk/system/include',
            'librt/libds/include', 'librt/libacpi/source/include')
DOUBLE_FAULT = '        case 8:  { return IDT_IST_INDEX_DBF; };\n'

# (reason, rule that must fail, text, replacement). Each text is in the file once.
MUTATIONS = [
    ('the page fault has a stack of the core (the code from before)', 'page-fault', DOUBLE_FAULT,
     DOUBLE_FAULT + '        case 14: { return 2;  };\n'),
    ('the double fault has no stack of its own', 'own-stack', DOUBLE_FAULT, ''),
    ('the NMI has no stack of its own', 'own-stack', '\t    case 2:  { return IDT_IST_INDEX_NMI; }\n', ''),
    ('the debug exception has no stack of its own', 'own-stack', '\t    case 1:  { return IDT_IST_INDEX_DB;  }\n', ''),
    ('the machine check has no stack of its own', 'own-stack', '        case 18: { return IDT_IST_INDEX_MCE; };\n', ''),
    ('two exceptions share a stack', 'shared-stack', 'return IDT_IST_INDEX_NMI;', 'return IDT_IST_INDEX_DBF;'),
    ('every vector has a stack of the core', 'thread-stack', '\treturn IDT_IST_INDEX_LEGACY;', '\treturn 6;'),
    ('the number of the stack is not stored', 'own-stack', 'IstIndex   = istIndex;', 'IstIndex   = 0;'),
    ('the number of the stack does not fit', 'own-stack', 'IstIndex   = istIndex;', 'IstIndex   = istIndex << 3;'),
]


def run(command, what):
    result = subprocess.run([str(part) for part in command], capture_output=True, text=True, timeout=120)
    if result.returncode != 0:
        raise SystemExit(f'x86_fault_stack_test: cannot build {what}:\n{result.stdout}{result.stderr}')


def test(directory, text, reason='the test'):
    """Builds and runs the test with this text of the file. Returns the output and the broken rules."""
    directory.mkdir()
    source = directory / 'idt.c'
    source.write_text(text)
    flags = [os.environ.get('CC', 'clang'), '-m64', '-std=gnu11', '-fms-extensions', '-O1', '-fno-pie', '-no-pie',
             '-DMOLLENOS', '-DVALI', '-D__LIBDS_KERNEL__', '-DKERNELAPI=', '-DKERNELABI=', '-DSERVICEAPI=',
             '-DSERVICEABI=', '-D__time64_t=int64_t', '-Wno-macro-redefined', '-fsanitize=undefined',
             '-fno-sanitize=alignment', '-fno-sanitize-recover=all']
    for include in INCLUDES:
        flags += ['-I', ROOT / include]
    binary = directory / 'x86-fault-stack'
    run([*flags, ROOT / 'testing/x86_fault_stack_test.c', source, '-o', binary], reason)
    try:
        result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
    except subprocess.TimeoutExpired:
        raise SystemExit(f'x86_fault_stack_test: the test hangs: {reason}')
    failed = re.findall(r'^FAIL ([\w-]+):', result.stdout, re.M)
    if result.returncode != (1 if failed else 0):
        raise SystemExit(f'x86_fault_stack_test: the test ended with {result.returncode}: {reason}\n'
                         f'{result.stdout}{result.stderr}')
    return result.stdout, failed


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    text = SOURCE.read_text()
    with tempfile.TemporaryDirectory(prefix='vali-x86-fault-stack-') as name:
        directory = Path(name)
        output, failed = test(directory / 'production', text)
        print(output, end='')
        if failed:
            raise SystemExit('x86_fault_stack_test: the test failed')
        if args.mutation_check:
            for number, (reason, rule, before, after) in enumerate(MUTATIONS):
                if text.count(before) != 1:
                    raise SystemExit(f'x86_fault_stack_test: "{reason}" does not fit the source')
                _, failed = test(directory / f'mutant-{number}', text.replace(before, after), reason)
                if rule not in failed:
                    raise SystemExit(f'x86_fault_stack_test: mutation not caught: {reason}\n'
                                     f'expected {rule}, got {sorted(set(failed))}')
                print(f'Rejected mutation: {reason} ({", ".join(sorted(set(failed)))})', flush=True)
            print(f'{len(MUTATIONS)} mutations rejected')
    print('x86_fault_stack_test: PASS')


if __name__ == '__main__':
    main()
