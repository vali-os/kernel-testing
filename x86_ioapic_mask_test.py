#!/usr/bin/env python3
"""Build x86_ioapic_mask_test.c and reject mutations of the x86 line operations
(InterruptLineOperations), also for a one-shot line
(docs/interrupt-oneshot-design.md, K9, K10 and K13).

The test builds the x86 lines.c, ioapic.c, apicio.c, pic.c, apichelpers.c and gsiv.c
against a model of the I/O APIC's select and window registers and of the PIC's
IMR and ELCR ports. It checks that Mask changes only the mask bit of a
redirection entry and reads it back, that every access of an I/O APIC entry
and every IMR or ELCR change runs under the controller lock, that the IMR
change keeps the other lines, that the EOI of an old I/O APIC keeps a mask,
and that the check accepts level lines only. It also checks that SetEnabled
turns an I/O APIC pin off with its mask bit alone, so that the pin follows a
level line while it is off, that a new reservation of the pin gets its own
trigger and vector, that an installed pin with another vector is a fatal error,
and that a level ISA line sets its ELCR bit in both modes. The trigger and polarity
of a line that firmware describes must be the ones firmware gives, also when a MADT
override describes it. A line without a description keeps its defaults: the ELCR
for an ISA line, and level, active low for every other line.

Set CC to the compiler (clang by default)."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCES = {
    'LOCK_SOURCE': 'kernel/arch/x86/interrupts/lock/lock.c',
    'LINES_SOURCE': 'kernel/arch/x86/interrupts/lines.c',
    'IOAPIC_SOURCE': 'kernel/arch/x86/interrupts/apic/ioapic.c',
    'APICIO_SOURCE': 'kernel/arch/x86/interrupts/apic/apicio.c',
    'PIC_SOURCE': 'kernel/arch/x86/interrupts/pic/pic.c',
    'APICHELPERS_SOURCE': 'kernel/arch/x86/interrupts/apic/apichelpers.c',
    'GSIV_SOURCE': 'kernel/arch/x86/interrupts/gsiv.c',
}

# The edge checks of the one-shot line: the one of the I/O APIC and the one of the PIC.
EDGE_PIN_CHECK = '    if (!(__GetTriggerFlags(resource) & APIC_LEVEL_TRIGGER)) {'
EDGE_PIC_CHECK = '    if (!(triggerFlags & APIC_LEVEL_TRIGGER)) {'

# Each mutation breaks one rule and must make the test fail:
# (source macro, text, replacement, reason).
MUTATIONS = [
    ('APICIO_SOURCE', 'low | APIC_MASKED);', 'APIC_MASKED);', 'the mask drops the vector and the trigger'),
    ('APICIO_SOURCE', 'low & ~APIC_MASKED);', 'low & ~(APIC_MASKED | APIC_LEVEL_TRIGGER));',
     'the unmask changes the trigger'),
    ('APICIO_SOURCE', '\tData = __IoApicReadWindow(ioApicBase);\n', '',
     'the mask is not read back'),
    ('APICIO_SOURCE', '    X86InterruptLock();\n    low = ApicIoRead(ioApicBase, __IOAPIC_ENTRY_REGISTER(pin));\n'
     '    ApicIoWrite(ioApicBase, __IOAPIC_ENTRY_REGISTER(pin), low | APIC_MASKED);',
     '    low = ApicIoRead(ioApicBase, __IOAPIC_ENTRY_REGISTER(pin));\n'
     '    ApicIoWrite(ioApicBase, __IOAPIC_ENTRY_REGISTER(pin), low | APIC_MASKED);\n    X86InterruptLock();',
     'the mask runs outside the lock'),
    ('APICIO_SOURCE', '    X86InterruptLock();\n    existing = __ReadIoEntry(ioApicBase, pin);\n',
     '    existing = __ReadIoEntry(ioApicBase, pin);\n    X86InterruptLock();\n',
     'the install reads outside the lock'),
    ('APICIO_SOURCE', '    if (existing & APIC_MASKED) {\n        __WriteIoEntry(ioApicBase, pin, entry);',
     '    if (1) {\n        __WriteIoEntry(ioApicBase, pin, entry);', 'the install overwrites an installed pin'),
    ('APICIO_SOURCE', '    __WriteIoEntry(ioApicBase, pin, original);\n', '    __WriteIoEntry(ioApicBase, pin, original & ~APIC_MASKED);\n',
     'the EOI of an old I/O APIC drops the mask'),
    ('APICIO_SOURCE', '    modified = original | APIC_MASKED;\n', '    modified = original;\n',
     'the EOI of an old I/O APIC switches an unmasked entry'),
    ('LINES_SOURCE', '        ApicMaskIoEntry(ioApic->Registers, pin);\n        return OS_EOK;',
     '        ApicWriteIoEntry(ioApic->Registers, pin, APIC_MASKED);\n        return OS_EOK;',
     'the disable drops the vector and the trigger'),
    ('LINES_SOURCE', '        ApicMaskIoEntry(ioApic->Registers, pin);\n        return OS_EOK;',
     '        ApicWriteIoEntry(ioApic->Registers, pin, (ApicReadIoEntry(ioApic->Registers, pin) | APIC_MASKED) & ~APIC_LEVEL_TRIGGER);\n'
     '        return OS_EOK;',
     'the disable drops the trigger'),
    ('LINES_SOURCE', '        ApicMaskIoEntry(ioApic->Registers, pin);\n        return OS_EOK;', '        return OS_EOK;',
     'the disable leaves the pin on'),
    ('APICIO_SOURCE', '    if (existing & APIC_MASKED) {\n        __WriteIoEntry(ioApicBase, pin, entry);',
     '    if (existing & APIC_MASKED) {\n        __WriteIoEntry(ioApicBase, pin, existing == APIC_MASKED ? entry : existing & ~(uint64_t)APIC_MASKED);',
     'an enable reuses the entry of an earlier reservation'),
    ('PIC_SOURCE', '    X86InterruptLock();\n\n    if (g_elcrInitialized == 1 && LevelTriggered != -1) {',
     '\n    if (g_elcrInitialized == 1 && LevelTriggered != -1) {',
     'the IMR changes outside the lock'),
    ('PIC_SOURCE', 'Mask | (1 << Irq));', '(1 << Irq));', 'the IMR mask clears the other lines'),
    ('PIC_SOURCE', 'Mask & ~(1 << (Irq - 8)));', '~(1 << (Irq - 8)));', 'the IMR unmask sets the other lines'),
    ('LINES_SOURCE', EDGE_PIN_CHECK, '    if (0) {', 'an edge pin accepted'),
    ('LINES_SOURCE', EDGE_PIN_CHECK, '    if (__GetTriggerFlags(resource) != (APIC_LEVEL_TRIGGER | APIC_ACTIVE_LOW)) {',
     'a level, active high pin refused for a one-shot line'),
    ('LINES_SOURCE', '    status = __FindIoApicPin(context, resource, &pin);\n    if (status != OS_EOK) {\n        return status;\n    }\n',
     '', 'a line without an I/O APIC pin accepted'),
    ('LINES_SOURCE', ' && PicIsElcrPresent())) {', ')) {', 'a PIC line without the ELCR accepted'),
    ('LINES_SOURCE', EDGE_PIC_CHECK, '    if (0) {', 'an edge PIC line accepted'),
    ('LINES_SOURCE', '        return;\n    }\n    ApicMaskIoEntry(ioApic->Registers, pin);',
     '        return;\n    }\n    ApicUnmaskIoEntry(ioApic->Registers, pin);', 'the mask operation unmasks'),
    ('LINES_SOURCE', '    (void)context;\n    PicConfigureLine(resource->Source, 0, -1);',
     '    (void)context;\n    PicConfigureLine(resource->Source, 1, -1);', 'the PIC mask unmasks'),
    ('LINES_SOURCE', '            PicConfigureLine(resource->Source, 0, -1);', '            PicConfigureLine(resource->Source, 1, -1);',
     'the PIC disable unmasks'),
    ('LINES_SOURCE', '        if (LOBYTE(LOWORD(LODWORD(existing))) != tableIndex) {', '        if (0) {',
     'an installed pin with another vector accepted'),
    ('LINES_SOURCE', '    __ConfigureIsaTrigger(resource, apicFlags);\n\n', '\n', 'the I/O APIC enable leaves the ELCR of a level line'),
    ('LINES_SOURCE', 'PicConfigureLine(resource->Source, 1, (triggerFlags & APIC_LEVEL_TRIGGER) ? 1 : 0);',
     'PicConfigureLine(resource->Source, 1, -1);', 'the PIC enable leaves the ELCR of a level line'),
    ('LINES_SOURCE', ' && (apicFlags & APIC_LEVEL_TRIGGER)) {', ') {', 'an edge line gets its ELCR bit'),
    ('LINES_SOURCE', '        if (resource->AcpiConform & INTERRUPT_ACPICONFORM_POLARITY) {',
     '        if (triggerFlags & APIC_LEVEL_TRIGGER) {', 'the polarity of a described line is ignored'),
    ('LINES_SOURCE', '        if (resource->AcpiConform & INTERRUPT_ACPICONFORM_TRIGGERMODE) {',
     '        if (resource->Line >= NUM_ISA_INTERRUPTS || (resource->AcpiConform & INTERRUPT_ACPICONFORM_TRIGGERMODE)) {',
     'a described line from 16 up is always level'),
    ('LINES_SOURCE', '    if (resource->AcpiConform & INTERRUPT_ACPICONFORM_PRESENT) {',
     '    if ((resource->AcpiConform & INTERRUPT_ACPICONFORM_PRESENT) && resource->Pin == INTERRUPT_NONE) {',
     'the description of a line with a PCI pin is ignored'),
    ('LINES_SOURCE', '        return triggerFlags;\n',
     '        if (__IsIsaLine(resource)) {\n'
     '            PicGetConfiguration(resource->Line, &enabled, &levelTriggered);\n'
     '            triggerFlags = (triggerFlags & ~APIC_LEVEL_TRIGGER) | (levelTriggered ? APIC_LEVEL_TRIGGER : 0);\n'
     '        }\n        return triggerFlags;\n',
     'a described ISA line takes its trigger from the ELCR'),
    ('LINES_SOURCE', '        return triggerFlags;\n',
     '        if (__IsIsaLine(resource)) {\n'
     '            PicGetConfiguration(resource->Line, &enabled, &levelTriggered);\n'
     '            triggerFlags |= levelTriggered ? APIC_LEVEL_TRIGGER : 0;\n'
     '        }\n        return triggerFlags;\n',
     'an ELCR bit makes a described edge line level'),
    ('LINES_SOURCE', '    return APIC_LEVEL_TRIGGER | APIC_ACTIVE_LOW;\n',
     '    return resource->Line >= NUM_ISA_INTERRUPTS ? 0 : APIC_LEVEL_TRIGGER | APIC_ACTIVE_LOW;\n',
     'a line from 16 up without a description is not level, active low'),
    ('LINES_SOURCE', '        if (!levelTriggered) {', '        if (1) {', 'an ISA line without a description ignores the ELCR'),
    ('LINES_SOURCE', '        if (!levelTriggered) {', '        if (0) {', 'an ISA line without a description is always level'),
    ('LINES_SOURCE', ' && resource->Pin == INTERRUPT_NONE;', ';', 'a line below 16 with a PCI pin follows the ELCR'),
    ('LINES_SOURCE', '    if (__IsIsaLine(resource)) {\n        // The destination', '    if (0) {\n        // The destination',
     'an ISA line goes to all CPUs'),
    ('GSIV_SOURCE', '    *acpiConformInOut |= INTERRUPT_ACPICONFORM_PRESENT;\n', '',
     'an override does not count as a description'),
    ('GSIV_SOURCE', ' | (entry->OverrideFlags & __TRIGGER_FLAGS);', ' | (*acpiConformInOut & __TRIGGER_FLAGS);',
     'an override keeps the trigger and polarity of the descriptor'),
    ('APICHELPERS_SOURCE', '        ApicClearIoEntryRemoteIrr(ioApic->Registers, Gsi - ioApic->GsiBase);\n', '',
     'the EOI of an old I/O APIC leaves the remote IRR'),
]


def flags():
    result = [os.environ.get('CC', 'clang'), '-std=c11', '-fms-extensions', '-DKERNELAPI=', '-DKERNELABI=',
              '-D__time64_t=int64_t', '-D__amd64__', '-Wall', '-Werror', '-Wno-macro-redefined',
              '-Wno-unused-function', '-Wno-unused-but-set-variable', '-Wno-unused-variable',
              '-fuse-ld=lld', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
              '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g']
    for include in ('kernel/include',
                    'kernel/arch/x86/interrupts/lock/include',
                    'kernel/arch/x86/interrupts/apic/include',
                    'kernel/arch/x86/interrupts/pic/include',
                    'boot/include', 'librt/libc/include', 'librt/libos/include',
                    'librt/libddk/include', 'librt/libds/include', 'librt/libacpi/source/include'):
        result += ['-I', str(ROOT / include)]
    # The copies of a mutated source include headers next to the original.
    for source in SOURCES.values():
        result += ['-I', str((ROOT / source).parent)]
    return result


def build_and_run(output, sources):
    binary = output / 'x86-ioapic-mask'
    command = flags()
    for macro, path in sources.items():
        command.append('-D' + macro + '="' + Path(path).as_posix() + '"')
    command += [str(ROOT / 'testing/x86_ioapic_mask_test.c'), '-o', str(binary)]
    subprocess.run(command, check=True)
    return subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    originals = {macro: ROOT / path for macro, path in SOURCES.items()}
    with tempfile.TemporaryDirectory(prefix='vali-x86-ioapic-') as directory:
        output = Path(directory)
        result = build_and_run(output, originals)
        if result.returncode != 0:
            raise SystemExit('x86 I/O APIC mask test failed:\n' + result.stdout + result.stderr)
        print(result.stdout.strip(), flush=True)
        if not args.mutation_check:
            return
        for macro, before, after, reason in MUTATIONS:
            original = originals[macro].read_text()
            assert original.count(before) == 1, reason
            mutant = output / ('mutant-' + originals[macro].name)
            mutant.write_text(original.replace(before, after, 1))
            try:
                result = build_and_run(output, {**originals, macro: mutant})
            except subprocess.CalledProcessError:
                raise SystemExit('mutation does not build: ' + reason)
            if result.returncode == 0:
                raise SystemExit('mutation not caught: ' + reason)
            failure = (result.stdout + result.stderr).strip().splitlines()
            print('Rejected mutation:', reason, '(' + next((line for line in failure if line.startswith('line ')), failure[-1]) + ')',
                  flush=True)
        print(f'{len(MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
