#!/usr/bin/env python3
"""Build x86_send_interrupt_test.c and verify ArchProcessorSendInterrupt placement and rules.

The test runs the production x86 ArchProcessorSendInterrupt
(kernel/arch/x86/interrupts/api.c) against mocked APIC calls. It checks that
core ID 0 is accepted, high handle bits are ignored, out-of-range vectors and
broadcast IDs are rejected, uninitialized APICs return OS_ENOTSUPPORTED, and
delivery errors return without panicking.

It also checks source placement rules across the shared headers and both
architecture implementations. Set CC to the compiler (clang by default).
--mutation-check breaks each rule in a copy of the source and requires the
check to fail.
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

import x86_modules

ROOT = Path(__file__).resolve().parents[1]
CPU_HEADER = 'kernel/include/arch/cpu.h'
INTERRUPTS_HEADER = 'kernel/include/arch/interrupts.h'
X86_CPU = x86_modules.source('cpu', 'cpu.c')
X86_API = x86_modules.source('interrupts', 'api.c')
ARM64_INTERRUPTS = 'kernel/arch/aarch64/interrupts/interrupts.c'

# Each mutation breaks one rule and must fail the runtime test or source check.
MUTATIONS = [
    (X86_API,
     '    return ApicSendInterrupt(InterruptTarget_SPECIFIC, coreId, vector);\n',
     '    status = ApicSendInterrupt(InterruptTarget_SPECIFIC, coreId, vector);\n'
     '    if (status != OS_EOK) {\n'
     '        FATAL(FATAL_SCOPE_KERNEL, "Failed to deliver IPI signal");\n'
     '    }\n'
     '    return status;\n',
     'x86 calls FATAL on ApicSendInterrupt failure'),
    (X86_API,
     '    uint32_t vector = LOWORD(interruptId);',
     '    uint32_t vector = interruptId & 0xFF;',
     'x86 truncates interruptId to 8 bits instead of checking LOWORD'),
    (X86_API,
     'if (vector < __X86_FIRST_IRQ_VECTOR || vector >= MAX_SUPPORTED_INTERRUPTS)',
     'if (vector < (__X86_FIRST_IRQ_VECTOR - 1U) || vector >= MAX_SUPPORTED_INTERRUPTS)',
     'x86 accepts CPU exception vector 31'),
    (X86_API,
     'if (vector < __X86_FIRST_IRQ_VECTOR || vector >= MAX_SUPPORTED_INTERRUPTS)',
     'if (vector <= __X86_FIRST_IRQ_VECTOR || vector >= MAX_SUPPORTED_INTERRUPTS)',
     'x86 rejects valid IRQ vector 32'),
    (X86_API,
     'if (vector < __X86_FIRST_IRQ_VECTOR || vector >= MAX_SUPPORTED_INTERRUPTS)',
     'if (vector < __X86_FIRST_IRQ_VECTOR)',
     'x86 omits MAX_SUPPORTED_INTERRUPTS upper bound'),
    (X86_API,
     '    if (status != OS_EOK) {\n'
     '        return status;\n'
     '    }\n\n',
     '    if (0) {\n'
     '        return status;\n'
     '    }\n\n',
     'x86 omits ApicIsInitialized check'),
    (X86_API,
     '        if (coreId == __X86_X2APIC_BROADCAST_ID) {\n'
     '            return OS_EINVALPARAMS;\n'
     '        }\n',
     '',
     'x86 omits x2APIC broadcast ID rejection'),
    (X86_API,
     '    } else if (coreId >= __X86_XAPIC_BROADCAST_ID) {\n'
     '        return OS_EINVALPARAMS;\n'
     '    }\n',
     '    }\n',
     'x86 omits xAPIC broadcast ID rejection'),
    (X86_API,
     '    if (ApicIsX2Apic()) {',
     '    if (0) {',
     'x86 rejects valid x2APIC IDs above 0xFE'),
    (INTERRUPTS_HEADER,
     'KERNELAPI oserr_t KERNELABI\nArchInterruptInitialize(void);',
     'KERNELAPI oserr_t KERNELABI\nArchProcessorSendInterrupt(\n    _In_ uuid_t coreId,\n    _In_ uuid_t interruptId);\n\nKERNELAPI oserr_t KERNELABI\nArchInterruptInitialize(void);',
     'declaration left in arch/interrupts.h'),
    (X86_CPU,
     'oserr_t\nCpuInitializeFeatures(void)',
     'oserr_t\nArchProcessorSendInterrupt(\n    _In_ uuid_t coreId,\n    _In_ uuid_t interruptId)\n{\n    return OS_EOK;\n}\n\noserr_t\nCpuInitializeFeatures(void)',
     'definition left in x86/components/cpu.c'),
]


def flags():
    result = [
        os.environ.get('CC', 'clang'), '-std=c11', '-fms-extensions',
        '-DKERNELAPI=', '-DKERNELABI=', '-D__time64_t=int64_t', '-D__amd64__',
        '-Wall', '-Werror', '-Wno-macro-redefined', '-Wno-unused-function',
        '-fuse-ld=lld', '-ffunction-sections', '-fdata-sections',
        '-Wl,--gc-sections', '-fsanitize=address,undefined',
        '-fno-sanitize-recover=all', '-g',
    ]
    result += x86_modules.include_flags('cpu', 'interrupts', 'interrupt-lock', 'apic', 'pic')
    for include in (
        'kernel/include',
        'boot/include',
        'librt/libc/include',
        'librt/libos/include',
        'librt/libddk/system/include',
        'librt/libds/include',
        'librt/libacpi/source/include',
        'librt/libfdt/include',
    ):
        result += ['-I', str(ROOT / include)]
    return result


def function_body(text, name):
    match = re.search(r'\b' + name + r'\s*\([^)]*\)\s*\{(.*?)^\}', text, re.M | re.S)
    return match[1] if match else None


def check_sources(read):
    if 'ArchProcessorSendInterrupt' not in read(CPU_HEADER):
        return f'{CPU_HEADER}: missing ArchProcessorSendInterrupt declaration'
    if 'ArchProcessorSendInterrupt' in read(INTERRUPTS_HEADER):
        return f'{INTERRUPTS_HEADER}: unexpected ArchProcessorSendInterrupt declaration'
    if 'ArchProcessorSendInterrupt' in read(X86_CPU):
        return f'{X86_CPU}: unexpected ArchProcessorSendInterrupt definition'
    for path in (X86_API, ARM64_INTERRUPTS):
        body = function_body(read(path), 'ArchProcessorSendInterrupt')
        if body is None:
            return f'{path}: missing ArchProcessorSendInterrupt definition'
        code = re.sub(r'//[^\n]*', '', body)
        if 'FATAL(' in code:
            return f'{path}: ArchProcessorSendInterrupt calls FATAL()'
    return None


def run_binary(output, api_source):
    binary = output / 'x86-send-interrupt'
    command = flags() + [
        f'-DAPI_SOURCE="{api_source.as_posix()}"',
        str(ROOT / 'testing/x86_send_interrupt_test.c'),
        '-o', str(binary),
    ]
    subprocess.run(command, check=True)
    result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
    if result.returncode != 0:
        return (result.stdout + result.stderr).strip() or f'exit {result.returncode}'
    return None


def check(output, path=None, text=None):
    def read(name):
        return text if name == path else (ROOT / name).read_text()

    source_failure = check_sources(read)
    if source_failure is not None:
        return source_failure
    if path == X86_API:
        mutant = output / 'mutant-api.c'
        mutant.write_text(text)
        return run_binary(output, mutant)
    return run_binary(output, ROOT / X86_API)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vali-x86-send-interrupt-') as directory:
        output = Path(directory)
        failure = check(output)
        if failure is not None:
            raise SystemExit('x86 send interrupt test failed: ' + failure)
        print('x86 send interrupt: placement, xAPIC/x2APIC bounds, and error propagation passed', flush=True)
        if not args.mutation_check:
            return
        for path, before, after, reason in MUTATIONS:
            original = (ROOT / path).read_text()
            assert original.count(before) == 1, f'{reason}: target occurred {original.count(before)} times'
            mutated = original.replace(before, after, 1)
            failure = check(output, path, mutated)
            if failure is None:
                raise SystemExit('mutation not caught: ' + reason)
            print(f'Rejected mutation: {reason} ({failure.splitlines()[0]})', flush=True)
        print(f'{len(MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
