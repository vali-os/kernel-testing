#!/usr/bin/env python3
"""Build x86_pic_mode_test.c and reject mutations of the PIC mode of x86.

A machine with a local APIC whose firmware lists no I/O APIC runs in PIC mode: the
two 8259 chips deliver lines 0 to 15. The test builds the x86 api.c, gsiv.c, lines.c,
pic.c, ioapic.c and apichelpers.c and the shared routing.c against a model of the
PIC's ports and of the local APIC. The rules it checks:
- The vector of a PIC line is its interrupt table index.
- The cascade line stays open and is no device line.
- A PIC line gets the EOI of the PIC and none of the local APIC. Every other vector
  gets the EOI of the local APIC only. The vector alone decides.
- The PIC refuses a trigger it does not have, and the ELCR bit of a line follows its
  trigger both ways.
- MADT interrupt source overrides are applied in APIC mode only.
- A legacy ACPI descriptor (IRQ or IRQNoFlags) loses its trigger and polarity in APIC
  mode only.

A mutation counts as rejected only when it fails in the test of its own rule. Set CC
to the compiler (clang by default)."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

import x86_modules

ROOT = Path(__file__).resolve().parents[1]
SOURCES = {
    'API_SOURCE': 'kernel/arch/x86/interrupts/api.c',
    'LINES_SOURCE': 'kernel/arch/x86/interrupts/lines.c',
    'GSIV_SOURCE': 'kernel/arch/x86/interrupts/gsiv.c',
    'PIC_SOURCE': 'kernel/arch/x86/interrupts/pic/pic.c',
}
# The header with the table index helpers. A mutated copy is found before the original.
LINE_HEADER = x86_modules.source('interrupt-lock', 'interrupt_lines.h')

PIC_EOI = '        if (line != INTERRUPT_NONE && line < PIC_LINE_COUNT) {\n            PicSendEoi(line);\n'
SECOND_EOI = '    if (Irq >= 8) {\n        ArchIoWrite(DeviceIoPortBased, PIC_PORT_SECONDARY, 1, 0x20);\n    }\n'
FIRST_EOI = '    ArchIoWrite(DeviceIoPortBased, PIC_PORT_PRIMARY, 1, 0x20);\n}'
LEVEL_CHECK = '        (triggerFlags == (APIC_LEVEL_TRIGGER | APIC_ACTIVE_LOW) && PicIsElcrPresent())) {'
ELCR_WRITE = '    PicConfigureLine(resource->Line, 1, (triggerFlags & APIC_LEVEL_TRIGGER) ? 1 : 0);'
OVERRIDE_MODE = '    if (GetApicInterruptMode() == InterruptMode_PIC) {\n        return NULL;'
LEGACY_MODE = '    if (GetApicInterruptMode() == InterruptMode_PIC) {\n        return acpiConform;'

# Each mutation breaks one rule and must fail in the named test:
# (source macro or header, text, replacement, test, reason).
MUTATIONS = [
    ('PIC_SOURCE', '#define __PIC_PRIMARY_VECTOR_BASE   INTERRUPT_PHYSICAL_BASE\n', '#define __PIC_PRIMARY_VECTOR_BASE   0x20\n',
     'initialize', 'the first PIC uses vectors from 0x20'),
    ('PIC_SOURCE', '#define __PIC_SECONDARY_VECTOR_BASE (INTERRUPT_PHYSICAL_BASE + PIC_LINE_SECONDARY)\n',
     '#define __PIC_SECONDARY_VECTOR_BASE 0x28\n', 'initialize', 'the second PIC uses vectors from 0x28'),
    ('PIC_SOURCE', '0xFF & ~(1 << PIC_LINE_CASCADE));', '0xFF);', 'initialize', 'the cascade line is masked at the start'),
    ('PIC_SOURCE', 'PIC_PORT_SECONDARY + PIC_REGISTER_IMR, 1, 0xFF);', 'PIC_PORT_SECONDARY + PIC_REGISTER_IMR, 1, 0xFE);',
     'initialize', 'a line of the second PIC is open at the start'),
    (LINE_HEADER, '    return (int)(tableIndex - INTERRUPT_PHYSICAL_BASE);', '    return (int)tableIndex;',
     'table index', 'the line is the bare table index'),
    (LINE_HEADER, 'tableIndex >= INTERRUPT_PHYSICAL_END', 'tableIndex > INTERRUPT_PHYSICAL_END',
     'table index', 'the first index after the lines is a line'),
    (LINE_HEADER, 'tableIndex < INTERRUPT_PHYSICAL_BASE || ', '', 'table index', 'an index before the lines is a line'),
    ('API_SOURCE', PIC_EOI, PIC_EOI.replace('PicSendEoi(line)', 'PicSendEoi((int)tableIndex)'),
     'PIC line EOI', 'the PIC gets the table index in place of the line'),
    ('API_SOURCE', PIC_EOI, PIC_EOI + '            ApicSendEoi(APIC_NO_GSI);\n',
     'PIC line EOI', 'a PIC line also gets the EOI of the local APIC'),
    ('API_SOURCE', PIC_EOI, PIC_EOI.replace(' && line < PIC_LINE_COUNT', ''),
     'PIC mode software EOI', 'a line after the last one of the PIC gets a PIC EOI'),
    ('API_SOURCE', '            ApicSendEoi(APIC_NO_GSI);\n', '',
     'PIC mode software EOI', 'a software interrupt gets no EOI in PIC mode'),
    ('API_SOURCE', '    ApicSendEoi(line != INTERRUPT_NONE ? line : APIC_NO_GSI);',
     '    ApicSendEoi(APIC_NO_GSI);', 'APIC mode line EOI', 'a line has no GSI in APIC mode'),
    ('API_SOURCE', '    ApicSendEoi(line != INTERRUPT_NONE ? line : APIC_NO_GSI);',
     '    ApicSendEoi(line != INTERRUPT_NONE ? line : (int)tableIndex);', 'APIC mode software EOI',
     'the vector of a software interrupt is passed on as a GSI'),
    ('PIC_SOURCE', FIRST_EOI, '    if (Irq < 8) {\n' + FIRST_EOI[:-1] + '    }\n}', 'PIC line EOI',
     'a line of the second PIC gets no EOI at the first'),
    ('PIC_SOURCE', SECOND_EOI, '', 'PIC line EOI', 'a line of the second PIC gets no EOI there'),
    ('PIC_SOURCE', SECOND_EOI + FIRST_EOI, FIRST_EOI[:-1] + SECOND_EOI + '}', 'PIC line EOI',
     'the first PIC gets its EOI before the second'),
    ('LINES_SOURCE', ELCR_WRITE, '    PicConfigureLine(resource->Line, 1, (triggerFlags & APIC_LEVEL_TRIGGER) ? 1 : -1);',
     'edge line', 'the ELCR bit is not cleared for an edge line'),
    ('LINES_SOURCE', ELCR_WRITE, '    PicConfigureLine(resource->Line, 1, (triggerFlags & APIC_LEVEL_TRIGGER) ? -1 : 0);',
     'level line', 'the ELCR bit is not set for a level line'),
    ('LINES_SOURCE', ELCR_WRITE,
     '    PicConfigureLine(resource->Line, 1, (resource->AcpiConform & INTERRUPT_ACPICONFORM_TRIGGERMODE) ? 1 : 0);',
     'line without a description', 'a line without a description loses its ELCR bit'),
    ('LINES_SOURCE', LEVEL_CHECK, '        ((triggerFlags & APIC_LEVEL_TRIGGER) && PicIsElcrPresent())) {',
     'refused trigger', 'level, active high is accepted'),
    ('LINES_SOURCE', '    if (triggerFlags == 0 ||\n', '    if (!(triggerFlags & APIC_LEVEL_TRIGGER) ||\n',
     'refused trigger', 'edge, active low is accepted'),
    ('LINES_SOURCE', LEVEL_CHECK, '        triggerFlags == (APIC_LEVEL_TRIGGER | APIC_ACTIVE_LOW)) {',
     'level line without an ELCR', 'a level line is accepted without an ELCR'),
    ('LINES_SOURCE', '    if (resource->Line == PIC_LINE_CASCADE) {', '    if (0) {', 'cascade line', 'line 2 is accepted'),
    ('LINES_SOURCE', '        if (resource->Line != PIC_LINE_CASCADE) {', '        if (1) {', 'cascade line',
     'a disable masks the cascade line'),
    ('LINES_SOURCE', '    if (!(triggerFlags & APIC_LEVEL_TRIGGER)) {\n        return OS_ENOTSUPPORTED;', '    if (0) {\n        return OS_ENOTSUPPORTED;',
     'edge line', 'an edge line is accepted as a one-shot line'),
    ('GSIV_SOURCE', OVERRIDE_MODE, '    if (0) {\n        return NULL;', 'overrides', 'an override is applied in PIC mode'),
    ('GSIV_SOURCE', OVERRIDE_MODE, '    if (1) {\n        return NULL;', 'overrides in APIC mode',
     'no override is applied in APIC mode'),
    ('GSIV_SOURCE', LEGACY_MODE, '    if (0) {\n        return acpiConform;', 'legacy descriptor',
     'a legacy descriptor loses its trigger in PIC mode'),
    ('GSIV_SOURCE', LEGACY_MODE, '    if (1) {\n        return acpiConform;', 'legacy descriptor in APIC mode',
     'a legacy descriptor keeps its trigger in APIC mode'),
]


def flags(include):
    result = [os.environ.get('CC', 'clang'), '-std=c11', '-fms-extensions', '-DKERNELAPI=', '-DKERNELABI=',
              '-D__time64_t=int64_t', '-D__amd64__', '-Wall', '-Werror', '-Wno-macro-redefined',
              '-Wno-unused-function', '-Wno-unused-but-set-variable', '-Wno-unused-variable',
              '-fuse-ld=lld', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
              '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g']
    if include is not None:
        result += ['-I', str(include)]
    result += x86_modules.include_flags('cpu', 'interrupts', 'interrupt-lock', 'apic', 'pic')
    for path in ('kernel/include',
                 'kernel/interrupts/controller/include',
                 'boot/include', 'librt/libc/include', 'librt/libos/include',
                 'librt/libddk/system/include', 'librt/libds/include', 'librt/libacpi/source/include'):
        result += ['-I', str(ROOT / path)]
    return result


def build_and_run(output, sources, include=None):
    binary = output / 'x86-pic-mode'
    command = flags(include)
    for macro, path in sources.items():
        command.append('-D' + macro + '="' + Path(path).as_posix() + '"')
    command += [str(ROOT / 'testing/x86_pic_mode_test.c'), '-o', str(binary)]
    subprocess.run(command, check=True)
    return subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)


def run_mutant(output, originals, name, text):
    """Runs the test with a mutated copy of one source or of the header."""
    if name == LINE_HEADER:
        include = output / 'mutant-include'
        mutant = include / 'x86/interrupt_lines.h'
        mutant.parent.mkdir(parents=True, exist_ok=True)
        mutant.write_text(text)
        return build_and_run(output, originals, include)
    mutant = output / ('mutant-' + originals[name].name)
    mutant.write_text(text)
    return build_and_run(output, {**originals, name: mutant})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    originals = {macro: ROOT / path for macro, path in SOURCES.items()}
    with tempfile.TemporaryDirectory(prefix='vali-x86-pic-mode-') as directory:
        output = Path(directory)
        result = build_and_run(output, originals)
        if result.returncode != 0:
            raise SystemExit('x86 PIC mode test failed:\n' + result.stdout + result.stderr)
        print(result.stdout.strip(), flush=True)
        if not args.mutation_check:
            return
        for name, before, after, test, reason in MUTATIONS:
            original = (ROOT / LINE_HEADER if name == LINE_HEADER else originals[name]).read_text()
            assert original.count(before) == 1, reason
            try:
                result = run_mutant(output, originals, name, original.replace(before, after, 1))
            except subprocess.CalledProcessError:
                raise SystemExit('mutation does not build: ' + reason)
            if result.returncode == 0:
                raise SystemExit('mutation not caught: ' + reason)
            failure = (result.stdout + result.stderr).strip().splitlines()[-1]
            if not failure.startswith(test + ': line '):
                raise SystemExit(f'mutation failed outside the test "{test}": {reason} ({failure})')
            print(f'Rejected mutation: {reason} ({failure})', flush=True)
        print(f'{len(MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
