#!/usr/bin/env python3
"""Build interrupt_gsiv_test.c with each production ArchInterruptResolveGsiv
(AArch64 and x86) and reject mutations of both hooks.

The hook turns an ACPI interrupt (a GSIV and the trigger, polarity and sharing
of its descriptor) into a kernel line (docs/acpi-device-bus-design.md, D18).
AArch64 keeps the GSIV as the GIC ID, refuses IDs that are no SPI or have no
table slot, and refuses active low. x86 takes the line from the MADT interrupt
source overrides. With an I/O APIC it accepts every trigger and polarity. With the
PIC it refuses level, active high and edge, active low. The x86 build also runs
ArchInterruptResolve, which must give an overridden IRQ the same line, apply the
trigger and polarity of the override, and mark the line as described.

It also builds interrupt_fixed_line_test.c with the x86
InterruptValidateFixedLine (kernel/arch/x86/interrupts/api.c): every line
with a physical vector may be a fixed device line. The mutations of the bounds are
made in the header with X86InterruptLineToTableIndex, which the hook asks.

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
# ArchInterruptResolve of x86, which reserves the line. The x86 build includes it.
X86_API = 'kernel/arch/x86/interrupts/api.c'
# The refusal of the triggers that the PIC does not have.
PIC_CHECK = ('    if (GetApicInterruptMode() == InterruptMode_PIC && triggerFlags != 0 && '
             'triggerFlags != __TRIGGER_FLAGS) {')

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
    ('x86', '        if (g_interruptOverrides[i].SourceLine == sourceLine) {', '        if (0) {',
     'overrides are not applied'),
    ('x86', '        *lineOut = entry->DestinationLine;', '        *lineOut = (int)gsiv;',
     'the hook does not give the line that ArchInterruptResolve reserves'),
    ('x86', '    *lineInOut = entry->DestinationLine;\n', '',
     'ArchInterruptResolve does not reserve the line that the hook gives'),
    ('x86', '*acpiConformInOut = (*acpiConformInOut & ~__TRIGGER_FLAGS) | (entry->OverrideFlags & __TRIGGER_FLAGS);',
     '*acpiConformInOut = (*acpiConformInOut & ~__TRIGGER_FLAGS);', 'the flags of an override are not used'),
    ('x86', '*acpiConformInOut = (*acpiConformInOut & ~__TRIGGER_FLAGS)',
     '*acpiConformInOut = (*acpiConformInOut & ~__TRIGGER_FLAGS & ~INTERRUPT_ACPICONFORM_SHAREABLE)',
     'sharing of the descriptor is lost'),
    ('x86', '    *acpiConformInOut |= INTERRUPT_ACPICONFORM_PRESENT;\n', '', 'an override does not count as a description'),
    ('x86', '    if (gsiv > INT_MAX) {', '    if (0) {', 'a GSIV above INT_MAX becomes a negative line'),
    ('x86', '    for (int i = 0; i < g_interruptOverrideCount; i++) {\n        if (g_interruptOverrides[i].SourceLine == sourceLine) {',
     '    for (int i = 0; i < g_interruptOverrideCount - 2; i++) {\n        if (g_interruptOverrides[i].SourceLine == sourceLine) {',
     'the last overrides are not read'),
    ('x86', PIC_CHECK, '    if (triggerFlags & INTERRUPT_ACPICONFORM_POLARITY) {', 'active low is refused'),
    ('x86', PIC_CHECK, '    if (triggerFlags != 0 && triggerFlags != __TRIGGER_FLAGS) {', 'the I/O APIC has the limits of the PIC'),
    ('x86', PIC_CHECK, '    if (0 && triggerFlags != 0) {', 'the PIC takes every trigger and polarity'),
    ('x86', PIC_CHECK, PIC_CHECK.replace('triggerFlags != 0 && ', ''), 'edge, active high refused by the PIC'),
    ('x86', PIC_CHECK, PIC_CHECK.replace(' && triggerFlags != __TRIGGER_FLAGS', ''), 'level, active low refused by the PIC'),
    ('x86', PIC_CHECK, PIC_CHECK.replace('triggerFlags != 0', 'triggerFlags != INTERRUPT_ACPICONFORM_POLARITY && triggerFlags != 0'),
     'edge, active low accepted by the PIC'),
    ('x86', '        WARNING("ArchInterruptResolveGsiv: GSIV %u with flags 0x%x is %s, which the PIC can\'t do",\n'
     '                gsiv, acpiFlags,\n'
     '                (acpiFlags & INTERRUPT_ACPICONFORM_TRIGGERMODE) ? "level, active high" : "edge, active low");\n', '',
     'the refusal of the PIC is not logged'),
    ('x86-api', '        X86InterruptApplyOverride(&deviceInterrupt->Line, &deviceInterrupt->AcpiConform);\n', '',
     'ArchInterruptResolve does not apply the override'),
    ('x86-api', '            int vectors[INTERRUPT_MAXVECTORS];\n', '            int vectors[INTERRUPT_MAXVECTORS - 1];\n',
     'no room for a full list of candidates'),
    ('x86-api', 'InterruptGetLeastLoaded(vectors, count);\n\n            // Adjust',
     'InterruptGetLeastLoaded(vectors, INTERRUPT_MAXVECTORS);\n\n            // Adjust', 'entries without a candidate offered'),
    ('x86-api', '            for (i = 0; i < INTERRUPT_MAXVECTORS; i++) {', '            for (i = 0; i < INTERRUPT_MAXVECTORS - 1; i++) {',
     'the last candidate not offered'),
    ('x86-api', '                if (deviceInterrupt->Vectors[i] == INTERRUPT_NONE) {\n                    break;\n                }\n', '',
     'entries after the end of the list offered'),
    ('x86-api', '                if (index != INTERRUPT_NONE) {\n', '                if (1) {\n',
     'a candidate without a table index ends the list'),
    ('x86-api', '        if (index == INTERRUPT_NONE) {\n            return OS_EINVALPARAMS;\n', '        if (0) {\n            return OS_EINVALPARAMS;\n',
     'a line without a table index reserved'),
]

FIXED_LINE = 'kernel/arch/x86/interrupts/api.c'
LINE_HEADER = 'kernel/include/arch/x86/interrupts.h'
LINE_BOUNDS = '    if (line < 0 || line >= INTERRUPT_PHYSICAL_END - INTERRUPT_PHYSICAL_BASE) {'
# (file, text, replacement, reason).
FIXED_LINE_MUTATIONS = [
    (LINE_HEADER, LINE_BOUNDS, '    if (line >= INTERRUPT_PHYSICAL_END - INTERRUPT_PHYSICAL_BASE) {', 'negative lines accepted'),
    (LINE_HEADER, LINE_BOUNDS, '    if (line < 0 || line > INTERRUPT_PHYSICAL_END - INTERRUPT_PHYSICAL_BASE) {',
     'a line without a physical vector accepted'),
    (LINE_HEADER, LINE_BOUNDS, '    if (line < 0 || line >= INTERRUPT_PHYSICAL_END - INTERRUPT_PHYSICAL_BASE - 1) {',
     'the last line with a physical vector refused'),
    (LINE_HEADER, LINE_BOUNDS, '    if (line <= 0 || line >= INTERRUPT_PHYSICAL_END - INTERRUPT_PHYSICAL_BASE) {', 'line 0 refused'),
    (LINE_HEADER, LINE_BOUNDS, '    if (line < 0 || line >= 16) {', 'only ISA IRQs accepted'),
    (LINE_HEADER, '    return INTERRUPT_PHYSICAL_BASE + line;', '    return line;', 'the table index is the bare line'),
    (FIXED_LINE, '    if (X86InterruptLineToTableIndex(line) == INTERRUPT_NONE) {', '    if (0) {', 'every line accepted'),
    (FIXED_LINE, '    return OS_EOK;\n}\n\nvoid\nArchInterruptAcknowledge(', '    return OS_ENOTSUPPORTED;\n}\n\nvoid\nArchInterruptAcknowledge(',
     'every fixed line refused'),
]


def flags():
    result = [os.environ.get('CC', 'clang'), '-std=c11', '-fms-extensions', '-DKERNELAPI=', '-DKERNELABI=',
              '-D__time64_t=int64_t', '-Wall', '-Werror', '-Wno-macro-redefined', '-Wno-unused-function',
              '-fuse-ld=lld', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g']
    for include in ('kernel/include', 'boot/include', 'librt/libc/include', 'librt/libos/include',
                    'librt/libddk/include', 'librt/libds/include', 'librt/libacpi/source/include',
                    'librt/libfdt/include'):
        result += ['-I', str(ROOT / include)]
    result += arm64_modules.include_flags()
    return result


def build_fixed_line(output, source, include=None):
    """Builds interrupt_fixed_line_test.c with an x86 api.c. The linker drops
    the functions of api.c the test does not call. Headers in include are found
    before those of the kernel."""
    binary = output / 'fixed-line-x86'
    command = flags()
    if include is not None:
        command[1:1] = ['-I', str(include)]
    command += ['-D__amd64__', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
                         '-I', str(ROOT / 'kernel/arch/x86/interrupts/apic/include'),
                         '-I', str(ROOT / 'kernel/arch/x86/interrupts/pic/include'),
                         '-I', str((ROOT / FIXED_LINE).parent), '-DFIXED_LINE_SOURCE="' + source.as_posix() + '"',
                         str(ROOT / 'testing/interrupt_fixed_line_test.c'), '-o', str(binary)]
    subprocess.run(command, check=True)
    return subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)


def build_and_run(output, hook, source, api_source=ROOT / X86_API):
    define, _ = HOOKS[hook]
    binary = output / ('gsiv-' + hook)
    command = flags() + ['-D' + define, '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
                         '-I', str((ROOT / HOOKS[hook][1]).parent),
                         '-DGSIV_SOURCE="' + source.as_posix() + '"', str(ROOT / 'testing/interrupt_gsiv_test.c'),
                         '-o', str(binary)]
    if hook == 'x86':
        command += ['-D__amd64__', '-I', str(ROOT / 'kernel/arch/x86/interrupts/apic/include'),
                    '-I', str(ROOT / 'kernel/arch/x86/interrupts/pic/include'),
                    '-DAPI_SOURCE="' + api_source.as_posix() + '"']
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
        for path, before, after, reason in FIXED_LINE_MUTATIONS:
            original = (ROOT / path).read_text()
            assert original.count(before) == 1, reason
            include = output / 'mutant-include'
            mutant = include / 'arch/x86/interrupts.h' if path == LINE_HEADER else output / 'mutant-api.c'
            mutant.parent.mkdir(parents=True, exist_ok=True)
            mutant.write_text(original.replace(before, after, 1))
            try:
                if path == LINE_HEADER:
                    result = build_fixed_line(output, ROOT / FIXED_LINE, include)
                else:
                    result = build_fixed_line(output, mutant)
            except subprocess.CalledProcessError:
                raise SystemExit('mutation does not build: ' + reason)
            if result.returncode == 0:
                raise SystemExit('mutation not caught: ' + reason)
            print('Rejected mutation:', reason, flush=True)
        for hook, before, after, reason in MUTATIONS:
            path = X86_API if hook == 'x86-api' else HOOKS[hook][1]
            original = (ROOT / path).read_text()
            assert original.count(before) == 1, reason
            # The hook's own folder is on the include path, so the includes
            # of the copy still resolve.
            mutant = output / ('mutant-' + Path(path).name)
            mutant.write_text(original.replace(before, after, 1))
            try:
                if hook == 'x86-api':
                    result = build_and_run(output, 'x86', ROOT / HOOKS['x86'][1], mutant)
                else:
                    result = build_and_run(output, hook, mutant)
            except subprocess.CalledProcessError:
                raise SystemExit('mutation does not build: ' + reason)
            if result.returncode == 0:
                raise SystemExit('mutation not caught: ' + reason)
            print('Rejected mutation:', reason, flush=True)
        print(f'{len(MUTATIONS) + len(FIXED_LINE_MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
