#!/usr/bin/env python3
"""Check the page fault handler of x86 on the host.

x86_page_fault_test.c runs the production kernel/arch/x86/exceptions/exceptions.c with every
error code that a CPU can report, from a program and from the kernel, for pages of every kind.
A program that runs a page without execute rights must get SIGSEGV with the address, and the log
must say EXECUTE. Such a page must not be committed. A core with an old copy of a page table entry
must drop it and try again. The kernel stops for its own faults. When it runs a page of a program
or an address without a page, the log must say so, no page may be committed, and the program
that happens to run gets no signal. The kernel also stops for an entry with a reserved
bit, as the page tables are damaged then. No other fault of a program may stop it.

The test runs for AMD64 and for i386. A host without 32-bit libraries leaves i386 out, and
the output says so. --mutation-check breaks each rule in a copy of the file and requires that a
check of that rule fails. The first mutations are the lines from before the no-execute work.
CC names another clang."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
HARNESS = ROOT / 'testing/x86_page_fault_test.c'
SOURCE = ROOT / 'kernel/arch/x86/exceptions/exceptions.c'
INCLUDES = ('kernel/include', 'kernel/arch/x86/cpu/include', 'kernel/arch/x86/memory/include',
            'kernel/arch/x86/exceptions', 'boot/include', 'librt/libc/include', 'librt/libos/include',
            'librt/libddk/system/include', 'librt/libds/include', 'librt/libgracht/include', 'librt/libacpi/source/include')
TIMEOUT = 60

RESERVED = 'if ((context->ErrorCode & PAGE_FAULT_PRESENT) && (context->ErrorCode & PAGE_FAULT_RESERVED)) {'
FETCH = '        } else if (context->ErrorCode & PAGE_FAULT_FETCH) {\n'
REFUSED = '            if (!(attributes & MAPPING_EXECUTABLE) || (isKernelFetch && (attributes & MAPPING_USERSPACE))) {\n'
RETRY = '''            ArchMmuInvalidateTlb((void*)address, GetMemorySpacePageSize());
            return true;
'''
USER_READ = '        } else if (context->ErrorCode & PAGE_FAULT_USER) {\n'
MISSING_FETCH = '            if (context->ErrorCode & PAGE_FAULT_FETCH) {\n'
KERNEL_FETCH = '        if ((context->ErrorCode & PAGE_FAULT_FETCH) && !(context->ErrorCode & PAGE_FAULT_USER)) {\n'
COPY = '    if (!(context->ErrorCode & (PAGE_FAULT_USER | PAGE_FAULT_FETCH)) &&\n'
MISSING_REFUSED = 'if (oserr == OS_EOK && attributes != 0 && !(attributes & MAPPING_EXECUTABLE)) {'
SIGNAL = '(void*)address, (void*)OSPAGEFAULT_RESULT_FAULT);\n        return true;\n    }\n\n    // The instruction'
REFUSE_USER = '    if (context->ErrorCode & PAGE_FAULT_USER) {\n        ERROR("%s: EXECUTE'

# (reason, rule that must fail, text, replacement). Each text is in the file once.
MUTATIONS = [
    ('a program that calls a closed vector stops the kernel', 'closed-vector',
     '    ERROR("%s: FAULT: 0x%" PRIxIN', '    return false;\n    ERROR("%s: FAULT: 0x%" PRIxIN'),
    ('a closed vector is not in the log', 'closed-vector', '    ERROR("%s: FAULT: 0x%" PRIxIN', '    TRACE("%s: FAULT: 0x%" PRIxIN'),
    # The lines from before the no-execute work.
    ('a refused fetch looks like a read', 'fetch-log', FETCH, '        } else if (0) {\n'),
    ('a fetch from a reserved page commits it', 'fetch-commit', MISSING_FETCH, '            if (0) {\n'),
    ('a reserved bit has no meaning', 'reserved-bit', RESERVED, 'if (0) {'),
    ('a read fault of a program stops the kernel', 'read', USER_READ, '        } else if (0) {\n'),
    # The fetch.
    ('a program can run every page', 'endless', REFUSED, '            if (0) {\n'),
    ('no fetch is tried again', 'fetch-retry', REFUSED, '            if (1) {\n'),
    ('the kernel tries again to run a page of a program', 'kernel-fetch', REFUSED,
     '            if (!(attributes & MAPPING_EXECUTABLE)) {\n'),
    ('a program is refused like the kernel', 'fetch', REFUSED,
     '            if (!(attributes & MAPPING_EXECUTABLE) || (attributes & MAPPING_USERSPACE)) {\n'),
    ('the old copy of the entry stays after a fetch', 'fetch-retry',
     '                return __RefuseFetch(context, thread, address, attributes);\n            }\n' + RETRY,
     '                return __RefuseFetch(context, thread, address, attributes);\n            }\n            return true;\n'),
    ('the program gets the code for a mapped page', 'fetch-signal', SIGNAL, SIGNAL.replace('RESULT_FAULT', 'RESULT_MAPPED')),
    ('the program does not get the address', 'fetch-signal', SIGNAL, SIGNAL.replace('(void*)address', 'NULL')),
    ('a refused fetch of the kernel gives a signal', 'kernel-fetch',
     REFUSE_USER, REFUSE_USER.replace('context->ErrorCode & PAGE_FAULT_USER', '1')),
    ('a refused fetch of a program stops the kernel', 'fetch',
     REFUSE_USER, REFUSE_USER.replace('context->ErrorCode & PAGE_FAULT_USER', '0')),
    ('the log does not say EXECUTE', 'fetch-log', 'EXECUTE_ACCESS_VIOLATION: 0x', 'READ_ACCESS_VIOLATION: 0x'),
    # A copy between the kernel and a program.
    ('a fault in a copy stops the kernel (the code from before)', 'copy-asked', COPY, COPY.replace('if (!(', 'if (0 && !(')),
    ('a fault of a program counts as one of a copy', 'copy-asked', COPY, COPY.replace('PAGE_FAULT_USER | ', '')),
    ('a fetch counts as one of a copy', 'copy-asked', COPY, COPY.replace(' | PAGE_FAULT_FETCH', '')),
    # A fetch of the kernel.
    ('a page is committed for a fetch of the kernel (the code from before)', 'kernel-fetch-commit', KERNEL_FETCH, '        if (0) {\n'),
    ('a null pointer that the kernel calls gives the program a signal (the code from before)', 'null', KERNEL_FETCH,
     KERNEL_FETCH.replace('))', ') && address >= 0x1000)')),
    ('a program is stopped like the kernel when its page is missing', 'missing', KERNEL_FETCH,
     '        if (context->ErrorCode & PAGE_FAULT_FETCH) {\n'),
    ('a read of the kernel from a missing page is refused', 'missing', KERNEL_FETCH,
     '        if (!(context->ErrorCode & PAGE_FAULT_USER)) {\n'),
    ('the log does not say that the kernel ran program memory', 'kernel-fetch-log', '"program memory"', '"a page"'),
    ('the log does not tell program memory apart', 'kernel-fetch-log', '(attributes & MAPPING_USERSPACE) ? "', '(attributes == 0) ? "'),
    ('the bit of a fetch is another one', 'fetch-log', '#define PAGE_FAULT_FETCH    0x10', '#define PAGE_FAULT_FETCH    0x20'),
    # A page that is only reserved.
    ('the kernel looks at the page after the commit', 'fetch-commit', '            // A reservation keeps the rights of the page.',
     '            result = DebugPageFault(context, address);\n            // A reservation keeps the rights of the page.'),
    ('a reserved page of code is refused', 'missing', MISSING_REFUSED, 'if (oserr == OS_EOK && attributes != 0) {'),
    ('an empty entry is refused like a page without rights', 'missing', MISSING_REFUSED,
     'if (oserr == OS_EOK && !(attributes & MAPPING_EXECUTABLE)) {'),
    ('a missing page table is refused like a page without rights', 'missing', MISSING_REFUSED,
     'if (!(attributes & MAPPING_EXECUTABLE) && (oserr != OS_EOK || attributes != 0)) {'),
    ('a read of a reserved page is refused like a fetch', 'missing', MISSING_FETCH, '            if (1) {\n'),
    # A reserved bit.
    ('a reserved bit without a present entry stops the kernel', 'missing', RESERVED, 'if (context->ErrorCode & PAGE_FAULT_RESERVED) {'),
    ('a reserved bit gives the program a signal', 'reserved-bit', '              ThreadName(thread), address, context->ErrorCode, '
     'CONTEXT_IP(context));\n        return false;\n    }\n\n    // A copy between',
     '              ThreadName(thread), address, context->ErrorCode, CONTEXT_IP(context));\n'
     '        SignalExecuteLocalThreadTrap(context, SIGSEGV, SIGNAL_FLAG_PAGEFAULT, (void*)address, NULL);\n'
     '        return true;\n    }\n\n    // A copy between'),
    ('the log does not name the reserved bit', 'reserved-bit', 'RESERVED_BIT_VIOLATION', 'ACCESS_VIOLATION'),
    # Other accesses to a present page.
    ('the old copy of the entry stays after a read', 'read', USER_READ + '            // A program may read',
     USER_READ + '            return true;\n            // A program may read'),
    ('a read fault of the kernel is tried again', 'kernel-read', USER_READ, '        } else if (1) {\n'),
    ('a program may use a page of the kernel', 'kernel-page',
     'invalidProtectionLevel = (context->ErrorCode & PAGE_FAULT_USER) && (attributes & MAPPING_USERSPACE) == 0;',
     'invalidProtectionLevel = 0;'),
    ('a write to a read-only page is tried again', 'write', '            if (attributes & MAPPING_READONLY) {\n', '            if (0) {\n'),
    ('a double fault does not name the address', 'double-fault', '    else if (context->Irq == 8) {\n', '    else if (0) {\n'),
    ('a null pointer is given to the commit', 'null', '        } else if (address < 0x1000) {\n', '        } else if (0) {\n'),
]


def run(command, what):
    """Runs a build step. An error stops the runner, as it says nothing about the kernel."""
    result = subprocess.run([str(part) for part in command], capture_output=True, text=True, timeout=120)
    if result.returncode != 0:
        raise SystemExit(f'x86_page_fault_test: cannot build {what}:\n{result.stdout}{result.stderr}')


def can_run_32_bit(directory):
    source = directory / 'probe.c'
    source.write_text('#include <stdio.h>\nint main(void) { return sizeof(void*) == 4 ? 0 : 1; }\n')
    binary = directory / 'probe'
    try:
        subprocess.run([os.environ.get('CC', 'clang'), '-m32', str(source), '-o', str(binary)], check=True,
                       capture_output=True, timeout=60)
        return subprocess.run([str(binary)], timeout=10).returncode == 0
    except (OSError, subprocess.CalledProcessError):
        return False


def test(directory, bits, text, reason='the test'):
    """Builds and runs the test with this text of the handler. Returns the output and the broken rules."""
    directory.mkdir()
    source = directory / 'exceptions.c'
    source.write_text(text)
    # The handler includes this header by a path beside itself.
    (directory / 'tss.h').write_text((SOURCE.parent / 'tss.h').read_text())
    flags = [os.environ.get('CC', 'clang'), f'-m{bits}', '-std=gnu11', '-fms-extensions', '-O1', '-g', '-fno-pie',
             '-ffunction-sections', '-fdata-sections', '-Werror=implicit-function-declaration', '-DMOLLENOS', '-DVALI',
             '-D__LIBDS_KERNEL__', '-DKERNELAPI=', '-DKERNELABI=', '-DSERVICEAPI=', '-DSERVICEABI=',
             '-D__time64_t=int64_t', '-DNDEBUG', '-Wno-macro-redefined', '-Wno-format', '-fsanitize=undefined',
             '-fno-sanitize-recover=all']
    for include in INCLUDES:
        flags += ['-I', ROOT / include]
    binary = directory / 'x86-page-fault'
    run([*flags, HARNESS, source, '-no-pie', '-Wl,--gc-sections', '-Wl,--no-export-dynamic', '-o', binary],
        f'the {bits}-bit test ({reason})')
    try:
        result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=TIMEOUT)
    except subprocess.TimeoutExpired:
        raise SystemExit(f'x86_page_fault_test: the {bits}-bit test hangs: {reason}')
    failed = re.findall(r'^FAIL ([\w-]+):', result.stdout, re.M)
    if result.returncode != (1 if failed else 0):
        raise SystemExit(f'x86_page_fault_test: the {bits}-bit test ended with {result.returncode}: {reason}\n'
                         f'{result.stdout[-2000:]}{result.stderr[-2000:]}')
    return result.stdout, failed


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    text = SOURCE.read_text()
    with tempfile.TemporaryDirectory(prefix='vali-x86-page-fault-') as name:
        directory = Path(name)
        sizes = [64]
        if can_run_32_bit(directory):
            sizes.append(32)
        else:
            print('i386: left out, as this host runs no 32-bit programs')
        for bits in sizes:
            output, failed = test(directory / f'production-{bits}', bits, text)
            print(output, end='')
            if failed:
                raise SystemExit(f'x86_page_fault_test: the {bits}-bit test failed')
        if args.mutation_check:
            for number, (reason, rule, before, after) in enumerate(MUTATIONS):
                if text.count(before) != 1:
                    raise SystemExit(f'x86_page_fault_test: "{reason}" does not fit the source, {text.count(before)} times')
                _, failed = test(directory / f'mutant-{number}', 64, text.replace(before, after), reason)
                if rule not in failed:
                    raise SystemExit(f'x86_page_fault_test: mutation not caught: {reason}\n'
                                     f'expected {rule}, got {sorted(set(failed))}')
                print(f'Rejected mutation: {reason} ({", ".join(sorted(set(failed)))})', flush=True)
            print(f'{len(MUTATIONS)} mutations rejected')
    print('x86_page_fault_test: PASS')


if __name__ == '__main__':
    main()
