#!/usr/bin/env python3
"""Build x86_ioapic_mask_test.c and reject mutations of the x86 line hooks of a
one-shot line (docs/interrupt-oneshot-design.md, K9, K10 and K13).

The test builds the x86 api.c, apicio.c, pic.c and apichelpers.c against a
model of the I/O APIC's select and window registers and of the PIC's IMR and
ELCR ports. It checks that the mask hook changes only the mask bit of a
redirection entry and reads it back, that every access of an I/O APIC entry
and every IMR or ELCR change runs under the controller lock, that the IMR
change keeps the other lines, that the EOI of an old I/O APIC keeps a mask,
and that the check accepts level lines only. It also checks that
InterruptConfigure turns an I/O APIC pin off with its mask bit alone, so that
the pin follows a level line while it is off, and that a new reservation of the
pin gets its own trigger and vector.

Set CC to the compiler (clang by default)."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCES = {
    'API_SOURCE': 'kernel/arch/x86/interrupts/api.c',
    'APICIO_SOURCE': 'kernel/arch/x86/interrupts/apic/apicio.c',
    'PIC_SOURCE': 'kernel/arch/x86/interrupts/pic/pic.c',
    'APICHELPERS_SOURCE': 'kernel/arch/x86/interrupts/apic/apichelpers.c',
}

# Each mutation breaks one rule and must make the test fail:
# (source macro, text, replacement, reason).
MUTATIONS = [
    ('APICIO_SOURCE', 'low | APIC_MASKED);', 'APIC_MASKED);', 'the mask drops the vector and the trigger'),
    ('APICIO_SOURCE', 'low & ~APIC_MASKED);', 'low & ~(APIC_MASKED | APIC_LEVEL_TRIGGER));',
     'the unmask changes the trigger'),
    ('APICIO_SOURCE', '\tData = __IoApicReadWindow(IoApic->Line.MemoryAddress);\n', '',
     'the mask is not read back'),
    ('APICIO_SOURCE', '    ApicControllerLockAcquire();\n    low = ApicIoRead(ioApic, __IOAPIC_ENTRY_REGISTER(pin));\n'
     '    ApicIoWrite(ioApic, __IOAPIC_ENTRY_REGISTER(pin), low | APIC_MASKED);',
     '    low = ApicIoRead(ioApic, __IOAPIC_ENTRY_REGISTER(pin));\n'
     '    ApicIoWrite(ioApic, __IOAPIC_ENTRY_REGISTER(pin), low | APIC_MASKED);\n    ApicControllerLockAcquire();',
     'the mask runs outside the lock'),
    ('APICIO_SOURCE', '    ApicControllerLockAcquire();\n    existing = __ReadIoEntry(ioApic, pin);\n',
     '    existing = __ReadIoEntry(ioApic, pin);\n    ApicControllerLockAcquire();\n',
     'the install reads outside the lock'),
    ('APICIO_SOURCE', '    if (existing & APIC_MASKED) {\n        __WriteIoEntry(ioApic, pin, entry);',
     '    if (1) {\n        __WriteIoEntry(ioApic, pin, entry);', 'the install overwrites an installed pin'),
    ('APICIO_SOURCE', '    __WriteIoEntry(ioApic, pin, original);\n', '    __WriteIoEntry(ioApic, pin, original & ~APIC_MASKED);\n',
     'the EOI of an old I/O APIC drops the mask'),
    ('APICIO_SOURCE', '    modified = original | APIC_MASKED;\n', '    modified = original;\n',
     'the EOI of an old I/O APIC switches an unmasked entry'),
    ('API_SOURCE', '                ApicMaskIoEntry(ic, pin);\n', '                ApicWriteIoEntry(ic, pin, APIC_MASKED);\n',
     'the disable drops the vector and the trigger'),
    ('API_SOURCE', '                ApicMaskIoEntry(ic, pin);\n',
     '                ApicWriteIoEntry(ic, pin, (ApicReadIoEntry(ic, pin) | APIC_MASKED) & ~APIC_LEVEL_TRIGGER);\n',
     'the disable drops the trigger'),
    ('API_SOURCE', '                ApicMaskIoEntry(ic, pin);\n', '', 'the disable leaves the pin on'),
    ('APICIO_SOURCE', '    if (existing & APIC_MASKED) {\n        __WriteIoEntry(ioApic, pin, entry);',
     '    if (existing & APIC_MASKED) {\n        __WriteIoEntry(ioApic, pin, existing == APIC_MASKED ? entry : existing & ~(uint64_t)APIC_MASKED);',
     'an enable reuses the entry of an earlier reservation'),
    ('PIC_SOURCE', '    ApicControllerLockAcquire();\n\n    // Configure for either level/edge', '\n    // Configure for either level/edge',
     'the IMR changes outside the lock'),
    ('PIC_SOURCE', 'Mask | (1 << Irq));', '(1 << Irq));', 'the IMR mask clears the other lines'),
    ('PIC_SOURCE', 'Mask & ~(1 << (Irq - 8)));', '~(1 << (Irq - 8)));', 'the IMR unmask sets the other lines'),
    ('API_SOURCE', '    if (!(__GetApicConfiguration(resource) & APIC_LEVEL_TRIGGER)) {\n        return OS_ENOTSUPPORTED;\n'
     '    }\n    return OS_EOK;', '    return OS_EOK;', 'an edge pin accepted'),
    ('API_SOURCE', '    if (__FindIoApicPin(resource, &pin) != OS_EOK) {\n        return OS_ENOTSUPPORTED;\n    }\n',
     '', 'a line without an I/O APIC pin accepted'),
    ('API_SOURCE', 'resource->Source >= NUM_ISA_INTERRUPTS || !PicIsElcrPresent()) {',
     'resource->Source >= NUM_ISA_INTERRUPTS) {', 'a PIC line without the ELCR accepted'),
    ('API_SOURCE', '    if (resource->Flags & (INTERRUPT_SOFT | INTERRUPT_MSI)) {\n        return OS_ENOTSUPPORTED;\n    }\n\n    // In PIC mode',
     '\n    // In PIC mode', 'software and message vectors accepted'),
    ('API_SOURCE', '    if (ic == NULL || ic->Line.MemoryAddress == 0) {', '    if (ic == NULL) {',
     'a controller without registers accepted'),
    ('API_SOURCE', '    ApicMaskIoEntry(resource->Controller, pin);', '    ApicUnmaskIoEntry(resource->Controller, pin);',
     'the mask hook unmasks'),
    ('API_SOURCE', '        PicConfigureLine(resource->Source, 0, -1);\n        return;\n    }\n\n    if (__FindIoApicPin(resource, &pin) != OS_EOK) {\n'
     '        ERROR("InterruptLineMask',
     '        PicConfigureLine(resource->Source, 1, -1);\n        return;\n    }\n\n    if (__FindIoApicPin(resource, &pin) != OS_EOK) {\n'
     '        ERROR("InterruptLineMask', 'the PIC mask unmasks'),
    ('APICHELPERS_SOURCE', '        ApicClearIoEntryRemoteIrr(Ic, Pin);\n', '',
     'the EOI of an old I/O APIC leaves the remote IRR'),
]


def flags():
    result = [os.environ.get('CC', 'clang'), '-std=c11', '-fms-extensions', '-DKERNELAPI=', '-DKERNELABI=',
              '-D__time64_t=int64_t', '-D__amd64__', '-Wall', '-Werror', '-Wno-macro-redefined',
              '-Wno-unused-function', '-Wno-unused-but-set-variable', '-Wno-unused-variable',
              '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
              '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g']
    for include in ('kernel/include', 'boot/include', 'librt/libc/include', 'librt/libos/include',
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
            print('Rejected mutation:', reason, flush=True)
        print(f'{len(MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
