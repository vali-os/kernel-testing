#!/usr/bin/env python3
"""Build interrupt_gsiv_test.c with each production ArchInterruptResolveGsiv
(AArch64 and x86) and reject mutations of both hooks.

The hook turns an ACPI interrupt (a GSIV and the trigger, polarity and sharing
of its descriptor) into a kernel line (docs/acpi-device-bus-design.md, D18).
AArch64 keeps the GSIV as the GIC ID, refuses IDs that are no SPI or have no
table slot, and refuses active low. x86 applies the MADT interrupt source
overrides and accepts active low.

It also builds interrupt_fixed_line_test.c with the x86
InterruptValidateFixedLine (kernel/arch/x86/interrupts/api.c): every line
with a physical vector may be a fixed device line.

Set CC to the compiler (clang by default)."""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'testing'))
import arm64_modules

HOOKS = {
    'arm64': ('GSIV_TEST_ARM64', arm64_modules.source('interrupts', 'interrupt-gsiv.c')),
    'x86': ('GSIV_TEST_X86', 'kernel/arch/x86/interrupts/gsiv.c'),
}

# Each mutation breaks one rule of a hook and must make its test fail:
# (hook, text, replacement, reason).
MUTATIONS = [
    ('arm64', '    if (!Arm64GicIsSpiId(gsiv) || !Arm64GicHasTableSlot(gsiv)) {',
     '    if (!Arm64GicHasTableSlot(gsiv)) {', 'PPIs and SGIs accepted'),
    ('arm64', '    if (!Arm64GicIsSpiId(gsiv) || !Arm64GicHasTableSlot(gsiv)) {',
     '    if (!Arm64GicIsSpiId(gsiv)) {', 'SPIs without a table slot accepted'),
    ('arm64', '    if (acpiFlags & INTERRUPT_ACPICONFORM_POLARITY) {', '    if (0) {', 'active low accepted'),
    ('arm64', '    if (acpiFlags & INTERRUPT_ACPICONFORM_POLARITY) {',
     '    if ((acpiFlags & INTERRUPT_ACPICONFORM_POLARITY) && (acpiFlags & INTERRUPT_ACPICONFORM_TRIGGERMODE)) {',
     'falling edge accepted'),
    ('arm64', '        return OS_ENOTSUPPORTED;', '        return OS_EINVALPARAMS;',
     'active low answered as a bad line'),
    ('arm64', '    *lineOut = (int)gsiv;', '    *lineOut = (int)gsiv - 32;', 'the line is counted from the first SPI'),
    ('arm64', '    *acpiFlagsOut = acpiFlags;', '    *acpiFlagsOut = acpiFlags & ~INTERRUPT_ACPICONFORM_SHAREABLE;',
     'sharing is lost'),
    ('x86', '        if (entry->SourceLine == (int)gsiv) {', '        if (0) {', 'overrides are not applied'),
    ('x86', '            *lineOut = entry->DestinationLine;', '            *lineOut = (int)gsiv;',
     'the pin of an override is not used'),
    ('x86', '(entry->OverrideFlags & __OVERRIDE_FLAGS)', '0', 'the flags of an override are not used'),
    ('x86', '(acpiFlags & ~__OVERRIDE_FLAGS)', '(acpiFlags & ~__OVERRIDE_FLAGS & ~INTERRUPT_ACPICONFORM_SHAREABLE)',
     'sharing of the descriptor is lost'),
    ('x86', '    if (gsiv > INT_MAX) {', '    if (0) {', 'a GSIV above INT_MAX becomes a negative line'),
    ('x86', '    for (int i = 0; i < GetMachine()->NumberOfOverrides; i++) {',
     '    for (int i = 0; i < GetMachine()->NumberOfOverrides - 2; i++) {', 'the last overrides are not read'),
    ('x86', '    *acpiFlagsOut = acpiFlags;\n    return OS_EOK;', '    *acpiFlagsOut = acpiFlags & ~INTERRUPT_ACPICONFORM_POLARITY;\n'
     '    return OS_EOK;', 'active low is dropped'),
]

FIXED_LINE = 'kernel/arch/x86/interrupts/api.c'
FIXED_LINE_MUTATIONS = [
    ('    if (line < 0 || line >= INTERRUPT_PHYSICAL_END - INTERRUPT_PHYSICAL_BASE) {',
     '    if (line >= INTERRUPT_PHYSICAL_END - INTERRUPT_PHYSICAL_BASE) {', 'negative lines accepted'),
    ('    if (line < 0 || line >= INTERRUPT_PHYSICAL_END - INTERRUPT_PHYSICAL_BASE) {',
     '    if (line < 0 || line > INTERRUPT_PHYSICAL_END - INTERRUPT_PHYSICAL_BASE) {',
     'a line without a physical vector accepted'),
    ('    if (line < 0 || line >= INTERRUPT_PHYSICAL_END - INTERRUPT_PHYSICAL_BASE) {',
     '    if (line < 0 || line >= NUM_ISA_INTERRUPTS) {', 'only ISA IRQs accepted'),
    ('    return OS_EOK;\n}\n\noserr_t\nInterruptConfigure(', '    return OS_ENOTSUPPORTED;\n}\n\noserr_t\nInterruptConfigure(',
     'every fixed line refused'),
]


def flags():
    result = [os.environ.get('CC', 'clang'), '-std=c11', '-fms-extensions', '-DKERNELAPI=', '-DKERNELABI=',
              '-D__time64_t=int64_t', '-Wall', '-Werror', '-Wno-macro-redefined', '-Wno-unused-function',
              '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g']
    for include in ('kernel/include', 'boot/include', 'librt/libc/include', 'librt/libos/include',
                    'librt/libddk/include', 'librt/libds/include', 'librt/libacpi/source/include',
                    'librt/libfdt/include'):
        result += ['-I', str(ROOT / include)]
    result += arm64_modules.include_flags()
    return result


def build_fixed_line(output, source):
    """Builds interrupt_fixed_line_test.c with an x86 api.c. The linker drops
    the functions of api.c the test does not call."""
    binary = output / 'fixed-line-x86'
    command = flags() + ['-D__amd64__', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
                         '-I', str((ROOT / FIXED_LINE).parent), '-DFIXED_LINE_SOURCE="' + source.as_posix() + '"',
                         str(ROOT / 'testing/interrupt_fixed_line_test.c'), '-o', str(binary)]
    subprocess.run(command, check=True)
    return subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)


def build_and_run(output, hook, source):
    define, _ = HOOKS[hook]
    binary = output / ('gsiv-' + hook)
    command = flags() + ['-D' + define, '-I', str((ROOT / HOOKS[hook][1]).parent),
                         '-DGSIV_SOURCE="' + source.as_posix() + '"', str(ROOT / 'testing/interrupt_gsiv_test.c'),
                         '-o', str(binary)]
    subprocess.run(command, check=True)
    return subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='vali-gsiv-') as directory:
        output = Path(directory)
        for hook, (_, path) in HOOKS.items():
            result = build_and_run(output, hook, ROOT / path)
            if result.returncode != 0:
                raise SystemExit('GSIV test failed for ' + hook + ':\n' + result.stdout + result.stderr)
            print(result.stdout.strip(), flush=True)
        result = build_fixed_line(output, ROOT / FIXED_LINE)
        if result.returncode != 0:
            raise SystemExit('fixed line test failed:\n' + result.stdout + result.stderr)
        print(result.stdout.strip(), flush=True)
        if not args.mutation_check:
            return
        for before, after, reason in FIXED_LINE_MUTATIONS:
            original = (ROOT / FIXED_LINE).read_text()
            assert original.count(before) == 1, reason
            mutant = output / 'mutant-api.c'
            mutant.write_text(original.replace(before, after, 1))
            try:
                result = build_fixed_line(output, mutant)
            except subprocess.CalledProcessError:
                raise SystemExit('mutation does not build: ' + reason)
            if result.returncode == 0:
                raise SystemExit('mutation not caught: ' + reason)
            print('Rejected mutation:', reason, flush=True)
        for hook, before, after, reason in MUTATIONS:
            original = (ROOT / HOOKS[hook][1]).read_text()
            assert original.count(before) == 1, reason
            # The hook's own folder is on the include path, so the includes
            # of the copy still resolve.
            mutant = output / ('mutant-' + Path(HOOKS[hook][1]).name)
            mutant.write_text(original.replace(before, after, 1))
            try:
                result = build_and_run(output, hook, mutant)
            except subprocess.CalledProcessError:
                raise SystemExit('mutation does not build: ' + reason)
            if result.returncode == 0:
                raise SystemExit('mutation not caught: ' + reason)
            print('Rejected mutation:', reason, flush=True)
        print(f'{len(MUTATIONS) + len(FIXED_LINE_MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
