#!/usr/bin/env python3
"""Build interrupt_gsiv_test.c with each production ArchInterruptResolveGsiv
(AArch64 and x86) and reject mutations of both hooks.

The hook turns an ACPI interrupt (a GSIV and the trigger, polarity and sharing
of its descriptor) into a kernel line (docs/acpi-device-bus-design.md, D18).
AArch64 keeps the GSIV as the GIC ID, refuses IDs that are no SPI or have no
table slot, and refuses active low and the mark of an ISA IRQ. x86 takes the line from the MADT interrupt
source overrides. With an I/O APIC it accepts every trigger and polarity. With the
PIC it refuses level, active high and edge, active low. The x86 build also runs
ArchInterruptTranslateLine, which must give an overridden IRQ the same line, apply the
trigger and polarity of the override, mark the line as described, and refuse a line
without a table index, and ArchInterruptGetSoftwareRange. The choice from a list of
lines is shared code, and interrupt_table_test.py has its cases and mutations.

A line from a legacy descriptor (IRQ or IRQNoFlags) without an override must become edge
triggered, active high, with one warning when that is a change. The PIC keeps the
descriptor, and so does an AMD Zen CPU for IRQ 1 and IRQ 12. x86_extended_state_test.py
checks which CPUs count as Zen.

The hook also returns the flags that the line will have. They must be the ones that a
reservation gives for the same GSIV and flags, and a second pass must give them again.
The hook logs no warning for a change. Only the reservation does.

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
import x86_modules

HOOKS = {
    'arm64': ('GSIV_TEST_ARM64', arm64_modules.source('interrupts', 'interrupt-gsiv.c')),
    'x86': ('GSIV_TEST_X86', 'kernel/arch/x86/interrupts/gsiv.c'),
}
# ArchInterruptTranslateLine of x86, which a reservation of the line calls. The x86
# build includes it.
X86_API = 'kernel/arch/x86/interrupts/api.c'
# The refusal of the triggers that the PIC does not have.
PIC_CHECK = ('    if (GetApicInterruptMode() == InterruptMode_PIC && triggerFlags != 0 && '
             'triggerFlags != __TRIGGER_FLAGS) {')
# The rule for a legacy descriptor without an override.
LEGACY_ONLY = '    if (!(acpiConform & INTERRUPT_ACPICONFORM_ISA_IRQ)) {'
LEGACY_PIC = '    if (GetApicInterruptMode() == InterruptMode_PIC) {\n        return acpiConform;'
LEGACY_ZEN = '    if ((line == __ISA_IRQ_KEYBOARD || line == __ISA_IRQ_MOUSE) && CpuIsAmdZen()) {'
LEGACY_RESULT = '    return acpiConform & ~__TRIGGER_FLAGS;'
LEGACY_CALL = '        *acpiConformOut = __GetFlagsWithoutOverride(sourceLine, acpiConform);\n'
LEGACY_LOG = ('        WARNING("X86InterruptApplyOverride: the ACPI descriptor of IRQ %d says %s, but %s is used",\n'
              '                sourceLine, __GetTriggerName(acpiConform), __GetTriggerName(*acpiConformInOut));\n')
LEGACY_LOG_WHEN = '    if (entry == NULL && *acpiConformInOut != acpiConform) {'
OVERRIDE_LOOKUP = '    entry = __FindOverride(sourceLine);\n    if (entry == NULL) {'
OVERRIDE_FLAGS = '*acpiConformOut = (acpiConform & ~__TRIGGER_FLAGS) | (entry->OverrideFlags & __TRIGGER_FLAGS);'
# The resolve and the reservation, which must agree.
RESOLVE_ROUTE = '    (void)__RouteLine((int)gsiv, acpiFlags, lineOut, acpiFlagsOut);\n'
RESERVE_ROUTE = '    entry = __RouteLine(sourceLine, acpiConform, lineInOut, acpiConformInOut);\n'
ISA_END = '    if ((acpiFlags & INTERRUPT_ACPICONFORM_ISA_IRQ) && gsiv >= __ISA_IRQ_COUNT) {'
ARM64_ISA = '    if (acpiFlags & INTERRUPT_ACPICONFORM_ISA_IRQ) {'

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
    ('arm64', '    *acpiFlagsOut = acpiFlags;\n', '', 'the flags are not returned on AArch64'),
    ('arm64', '    *acpiFlagsOut = acpiFlags;\n', '    *acpiFlagsOut = acpiFlags & ~INTERRUPT_ACPICONFORM_TRIGGERMODE;\n',
     'the flags change on AArch64'),
    ('arm64', '    if (acpiFlags & INTERRUPT_ACPICONFORM_POLARITY) {',
     '    *acpiFlagsOut = acpiFlags;\n    if (acpiFlags & INTERRUPT_ACPICONFORM_POLARITY) {',
     'a refused GSIV changes the flags on AArch64'),
    ('x86', RESOLVE_ROUTE, RESOLVE_ROUTE + '    *lineOut = (int)gsiv;\n',
     'the hook does not give the line that ArchInterruptTranslateLine gives'),
    ('x86', RESERVE_ROUTE, RESERVE_ROUTE + '    *lineInOut = sourceLine;\n',
     'ArchInterruptTranslateLine does not give the line that the hook gives'),
    ('x86', '    *lineOut = entry->DestinationLine;\n', '    *lineOut = sourceLine;\n', 'an override does not move the line'),
    ('x86', RESOLVE_ROUTE, '    unsigned int routed;\n\n    (void)__RouteLine((int)gsiv, acpiFlags, lineOut, &routed);\n',
     'the hook does not return the flags'),
    ('x86', RESOLVE_ROUTE, RESOLVE_ROUTE + '    *acpiFlagsOut = acpiFlags;\n', 'the hook returns the flags of the descriptor'),
    ('x86', RESOLVE_ROUTE, RESOLVE_ROUTE + '    if (acpiFlags & INTERRUPT_ACPICONFORM_ISA_IRQ) {\n'
     '        *acpiFlagsOut = acpiFlags;\n    }\n', 'the hook does not apply the rule for legacy descriptors'),
    ('x86', RESOLVE_ROUTE, RESOLVE_ROUTE + '    if (*lineOut != (int)gsiv) {\n        *acpiFlagsOut = acpiFlags;\n    }\n',
     'the hook does not return the flags of an override'),
    ('x86', RESOLVE_ROUTE, RESOLVE_ROUTE + '    *acpiFlagsOut &= ~INTERRUPT_ACPICONFORM_ISA_IRQ;\n',
     'the hook does not return the mark of a legacy descriptor'),
    ('x86', RESERVE_ROUTE, RESERVE_ROUTE + '    if (CpuIsAmdZen() && sourceLine == 12) {\n'
     '        *acpiConformInOut = acpiConform & ~__TRIGGER_FLAGS;\n    }\n',
     'the reservation uses other flags than the hook returned'),
    ('x86', '    return acpiConform & ~__TRIGGER_FLAGS;\n}\n\n// Decides',
     '    WARNING("%i", line);\n    return acpiConform & ~__TRIGGER_FLAGS;\n}\n\n// Decides',
     'a resolve logs the change of a legacy descriptor'),
    ('x86', '    if (gsiv > INT_MAX) {', '    *acpiFlagsOut = acpiFlags;\n    if (gsiv > INT_MAX) {',
     'a refused GSIV changes the flags on x86'),
    ('x86', OVERRIDE_FLAGS, '*acpiConformOut = (acpiConform & ~__TRIGGER_FLAGS);', 'the flags of an override are not used'),
    ('x86', '*acpiConformOut = (acpiConform & ~__TRIGGER_FLAGS)',
     '*acpiConformOut = (acpiConform & ~__TRIGGER_FLAGS & ~INTERRUPT_ACPICONFORM_SHAREABLE)',
     'sharing of the descriptor is lost'),
    ('x86', '    *acpiConformOut |= INTERRUPT_ACPICONFORM_PRESENT;\n', '', 'an override does not count as a description'),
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
    ('arm64', ARM64_ISA, '    if (0) {', 'an ISA IRQ is accepted on AArch64'),
    ('x86', LEGACY_CALL, '        *acpiConformOut = acpiConform;\n', 'a legacy descriptor is used as it is'),
    ('x86', LEGACY_ONLY, '    if (0) {', 'the rule for legacy descriptors is applied to every descriptor'),
    ('x86', LEGACY_LOG_WHEN, '    if (entry == NULL && (acpiConform & INTERRUPT_ACPICONFORM_ISA_IRQ)) {',
     'a warning without a change'),
    ('x86', LEGACY_LOG_WHEN, '    if (entry != NULL || *acpiConformInOut != acpiConform) {', 'a warning for an override'),
    ('x86', LEGACY_PIC, LEGACY_PIC.replace('GetApicInterruptMode() == InterruptMode_PIC', '0'),
     'the rule for legacy descriptors is applied in PIC mode'),
    ('x86', LEGACY_PIC, LEGACY_PIC.replace('== InterruptMode_PIC', '!= InterruptMode_APIC'),
     'the rule for legacy descriptors is not applied with an x2APIC'),
    ('x86', LEGACY_ZEN, '    if (0) {', 'a Zen CPU has no exception'),
    ('x86', LEGACY_ZEN, '    if (CpuIsAmdZen()) {', 'the exception of a Zen CPU is for every IRQ'),
    ('x86', LEGACY_ZEN, LEGACY_ZEN.replace(' && CpuIsAmdZen()', ''), 'every CPU has the exception for the PS/2 lines'),
    ('x86', LEGACY_ZEN, LEGACY_ZEN.replace('(line == __ISA_IRQ_KEYBOARD || line == __ISA_IRQ_MOUSE)', 'line == __ISA_IRQ_KEYBOARD'),
     'a Zen CPU has no exception for IRQ 12'),
    ('x86', LEGACY_ZEN, LEGACY_ZEN.replace('(line == __ISA_IRQ_KEYBOARD || line == __ISA_IRQ_MOUSE)', 'line == __ISA_IRQ_MOUSE'),
     'a Zen CPU has no exception for IRQ 1'),
    ('x86', OVERRIDE_LOOKUP, OVERRIDE_LOOKUP.replace(
        'entry == NULL', 'entry == NULL || ((acpiConform & INTERRUPT_ACPICONFORM_ISA_IRQ) && CpuIsAmdZen() && sourceLine == 1)'),
     'the exception of a Zen CPU wins over the override of IRQ 1'),
    ('x86', OVERRIDE_LOOKUP, OVERRIDE_LOOKUP.replace('entry == NULL', 'entry == NULL || (acpiConform & INTERRUPT_ACPICONFORM_ISA_IRQ)'),
     'the ISA default wins over an override'),
    ('x86', LEGACY_RESULT, '    return acpiConform & ~INTERRUPT_ACPICONFORM_TRIGGERMODE;', 'a legacy descriptor keeps its polarity'),
    ('x86', LEGACY_RESULT, '    return acpiConform & ~INTERRUPT_ACPICONFORM_POLARITY;', 'a legacy descriptor keeps its trigger'),
    ('x86', LEGACY_LOG, '', 'the change of a legacy descriptor is not logged'),
    ('x86', LEGACY_LOG, LEGACY_LOG.replace('__GetTriggerName(acpiConform)', '__GetTriggerName(0)'),
     'the warning does not say what the descriptor says'),
    ('x86', ISA_END, '    if (0) {', 'an ISA IRQ above 15 is accepted'),
    ('x86', ISA_END, ISA_END.replace('>=', '>'), 'ISA IRQ 16 is accepted'),
    ('x86', ISA_END, ISA_END.replace('__ISA_IRQ_COUNT', '__ISA_IRQ_COUNT - 1'), 'ISA IRQ 15 is refused'),
    ('x86-api', '    X86InterruptApplyOverride(&routedLine, &routedConform);\n', '',
     'ArchInterruptTranslateLine does not apply the override'),
    ('x86-api', 'X86InterruptLineToTableIndex(routedLine);', 'X86InterruptLineToTableIndex(*line);',
     'the table index of the line before the override'),
    ('x86-api', '    if (index == INTERRUPT_NONE) {\n', '    if (0) {\n', 'a line without a table index accepted'),
    ('x86-api', '    if (routedLine < 0) {\n', '    if (0) {\n', 'no line at all matches an unused override'),
    ('x86-api', '    X86InterruptApplyOverride(&routedLine, &routedConform);\n',
     '    X86InterruptApplyOverride(line, acpiConform);\n    routedLine = *line;\n    routedConform = *acpiConform;\n',
     'a refused line changes the line of the caller'),
    ('x86-api', '    *line = routedLine;\n', '', 'the caller does not get the line of the override'),
    ('x86-api', '    *acpiConform = routedConform;\n', '', 'the caller does not get the flags of the override'),
    ('x86-api', '    *firstIndexOut = INTERRUPT_SOFTWARE_BASE;', '    *firstIndexOut = INTERRUPT_PHYSICAL_BASE;',
     'software interrupts get the vectors of lines'),
    ('x86-api', '    *countOut = INTERRUPT_SOFTWARE_END - INTERRUPT_SOFTWARE_BASE;',
     '    *countOut = INTERRUPT_SOFTWARE_END - INTERRUPT_SOFTWARE_BASE + 1;', 'one vector too many for software interrupts'),
]

FIXED_LINE = 'kernel/arch/x86/interrupts/api.c'
LINE_HEADER = x86_modules.source('interrupt-lock', 'interrupt_lines.h')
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
                    'librt/libddk/system/include', 'librt/libds/include', 'librt/libacpi/source/include',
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
                         '-DFIXED_LINE_SOURCE="' + source.as_posix() + '"',
                         str(ROOT / 'testing/interrupt_fixed_line_test.c'), '-o', str(binary)]
    command += x86_modules.include_flags('cpu', 'interrupts', 'interrupt-lock', 'apic', 'pic')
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
        command += ['-D__amd64__', '-DAPI_SOURCE="' + api_source.as_posix() + '"']
        command += x86_modules.include_flags('cpu', 'interrupts', 'interrupt-lock', 'apic', 'pic')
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
            mutant = include / 'x86/interrupt_lines.h' if path == LINE_HEADER else output / 'mutant-api.c'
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
