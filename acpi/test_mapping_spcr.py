#!/usr/bin/env python3
"""Exercise ACPICA mapping policies, SPCR validation and the AArch64 GIC code.

Most cases run on the host with ASan/UBSan. The dispatch case runs under qemu-aarch64.
"""
import argparse
import os
from pathlib import Path
import re
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()
flags = [os.environ.get('CC', 'clang'), '-std=c11', '-DVALI', '-fms-extensions',
         '-fasm-blocks', '-DKERNELAPI=', '-DKERNELABI=', '-DSERVICEAPI=static inline',
         '-DSERVICEABI=', '-DLIBC_KERNEL', '-D__LIBDS_KERNEL__',
         '-DPRIuIN="zu"', '-DPRIiIN="zi"', '-DPRIxIN="zx"',
         '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-unused-variable',
         '-Wno-unused-parameter', '-Wno-unused-but-set-variable',
         '-Wno-unused-but-set-global', '-fsanitize=address,undefined',
         '-fno-sanitize-recover=all', '-ffunction-sections', '-fdata-sections',
         '-Wl,--gc-sections', '-g']
for directory in ['testing/include', 'kernel/include', 'librt/libos/include',
                  'librt/libacpi/source/include', 'librt/libfdt/include']:
    flags += ['-I' + str(ROOT / directory)]
for directory in ['librt/libds/include', 'librt/libddk/include', 'boot/include']:
    flags += ['-isystem', str(ROOT / directory)]
arm = ['-DTEST_ARM64', '-U__amd64__', '-D__aarch64__']
cases = [
    ('gicv3', arm, ['testing/gic/gicv3_test.c']),
    ('gic-table', arm, ['testing/gic/gic_table_test.c', 'kernel/arch/aarch64/common/gic-table.c']),
    ('gic-table-rpi', arm + ['-D__OSCONFIG_RPI'],
     ['testing/gic/gic_table_test.c', 'kernel/arch/aarch64/common/gic-table.c']),
    ('platform', arm, ['testing/acpi/platform_test.c', 'kernel/arch/aarch64/acpi/platform.c',
       'kernel/arch/aarch64/acpi/tables.c', 'kernel/arch/aarch64/acpi/madt.c',
       'kernel/arch/aarch64/acpi/gtdt.c', 'kernel/arch/aarch64/acpi/fadt.c']),
    ('device', arm, ['testing/acpi/device_test.c', 'kernel/arch/aarch64/common/device.c']),
    ('output', arm, ['testing/acpi/output_test.c', 'kernel/output/console.c']),
    ('output-x86', [], ['testing/acpi/output_x86_test.c', 'kernel/output/console.c']),
    ('geni-uart', arm + ['-DVALI_ARM64_GENI_CONSOLE'], ['testing/acpi/geni_uart_test.c']),
    ('root-arm64', arm, ['testing/acpi/root_test.c', 'librt/libacpi/source/os_specific/service_layers/osvaliktbl.c']),
    ('root-x86', [], ['testing/acpi/root_test.c', 'librt/libacpi/source/os_specific/service_layers/osvaliktbl.c']),
    ('spcr', ['-U__amd64__', '-D__aarch64__'], ['testing/acpi/spcr_test.c', 'kernel/arch/aarch64/acpi/spcr.c', 'kernel/arch/aarch64/acpi/tables.c']),
    ('spcr-geni', ['-U__amd64__', '-D__aarch64__', '-DVALI_ARM64_GENI_CONSOLE'],
     ['testing/acpi/spcr_test.c', 'kernel/arch/aarch64/acpi/spcr.c', 'kernel/arch/aarch64/acpi/tables.c']),
    ('mapping-arm64', ['-DTEST_ARM64', '-U__amd64__', '-D__aarch64__'], ['testing/acpi/mapping_test.c',
       'librt/libacpi/source/os_specific/service_layers/osvalikmem.c',
       'kernel/arch/aarch64/acpi/memory.c']),
    ('mapping-x86', [], ['testing/acpi/mapping_test.c',
       'librt/libacpi/source/os_specific/service_layers/osvalikmem.c',
       'kernel/arch/x86/components/acpi.c']),
    ('dispatch', [], ['testing/gic/dispatch_test.c', 'kernel/arch/aarch64/common/interrupts.c',
       'kernel/arch/aarch64/common/gic-table.c']),
]

# interrupts.c contains AArch64 instructions (dsb, daif), so these cases are
# built as freestanding AArch64 programs and run under qemu-aarch64 user mode.
qemu_cases = {'dispatch'}
qemu_flags = [os.environ.get('VALI_CLANG', '/usr/local/valicc/bin/clang'), '--target=aarch64-linux-gnu',
              '-fuse-ld=lld', '-nostdlib', '-static', '-ffreestanding', '-fno-builtin',
              '-fno-stack-protector', '-Wl,-e,_start', '-O2', '-std=gnu11', '-fms-extensions',
              '-DMOLLENOS', '-D_INTEGRAL_MAX_BITS=64', '-DLIBC_KERNEL', '-D__LIBDS_KERNEL__',
              '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-unused-parameter']
for directory in ['librt/libfdt/include', 'kernel/include', 'boot/include', 'librt/libc/include',
                  'librt/libos/include', 'librt/libddk/include', 'librt/libds/include',
                  'librt/libacpi/source/include']:
    qemu_flags += ['-I' + str(ROOT / directory)]


def build(case, extra, inputs, binary):
    compiler = qemu_flags if case in qemu_cases else flags
    subprocess.run(compiler + extra + inputs + ['-o', str(binary)], check=True)


def run(case, binary, **options):
    command = ['qemu-aarch64', str(binary)] if case in qemu_cases else [str(binary)]
    return subprocess.run(command, env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'}, **options)


def redirect_includes(path, source, mutant, directory, redirected):
    # Write a private copy of a test file with its quoted includes made absolute.
    # The include of the mutated source points at the mutant instead, and shared
    # .inc files are copied the same way, so a source included through them is
    # found too.
    def replace(match):
        target = (path.parent / match[1]).resolve()
        if target == source:
            redirected.append(path)
            return '#include "' + str(mutant) + '"'
        if target.suffix == '.inc':
            return '#include "' + str(redirect_includes(target, source, mutant, directory, redirected)) + '"'
        return '#include "' + str(target) + '"'
    copy = directory / ('mutant-' + path.name)
    copy.write_text(re.sub(r'#include "([^"]+)"', replace, path.read_text()))
    return copy


with tempfile.TemporaryDirectory(prefix='vali-acpi-') as temporary:
    for name, extra, sources in cases:
        binary = Path(temporary) / name
        build(name, extra, [str(ROOT / p) for p in sources], binary)
        run(name, binary, check=True)
    def check_mutations(case, path, label, mutations):
        # Each mutant is a private copy of the source. The shared file is never edited.
        source = ROOT / path
        original = source.read_text()
        extra, sources = next((extra, sources) for name, extra, sources in cases if name == case)
        for name, old, new in mutations:
            assert original.count(old) == 1, name
            changed = original.replace(old, new)
            changed = re.sub(r'#include "([^"]+)"',
                             lambda match: '#include "' + str(source.parent / match[1]) + '"', changed)
            mutant = Path(temporary) / 'mutant.c'
            mutant.write_text(changed)
            binary = Path(temporary) / (case + '-mutant')
            inputs = [str(mutant) if ROOT / p == source else str(ROOT / p) for p in sources]
            if str(mutant) not in inputs:
                # The test includes the source file. Point a copy of the test at the mutant.
                redirected = []
                wrapper = redirect_includes(ROOT / sources[0], source, mutant, Path(temporary), redirected)
                assert len(redirected) == 1, name
                inputs[0] = str(wrapper)
            build(case, extra, inputs, binary)
            result = run(case, binary, capture_output=True, timeout=30)
            assert result.returncode == -signal.SIGABRT and b'Assertion' in result.stderr, name
            print('Rejected', label, 'mutation:', name, flush=True)

    if args.mutation_check:
        check_mutations('platform', 'kernel/arch/aarch64/acpi/madt.c', 'MADT', [
            ('ITS duplicate identity', 'entry->TranslationId == other->Identifier', 'false'),
            ('ITS frame overlap', '__Overlap(entry->BaseAddress, GICV3_ITS_SIZE, other->Base, other->Length)', 'false'),
            ('ITS redistributor overlap', '__Overlap(its->Base, its->Length, base, length)', 'false'),
            ('ITS copied identifier', '= entry->TranslationId;', '= 0;'),
            ('GICv4 MADT version refused', '        case ACPI_MADT_GIC_VERSION_V4:\n', ''),
            ('ITS address width', '!__ValidRange(entry->BaseAddress, GICV3_ITS_SIZE, GICV3_FRAME_SIZE)', 'false'),
        ])
        check_mutations('gic-table', 'kernel/arch/aarch64/common/gic-table.c', 'GIC table', [
            ('classic count limit', 'counts->InterruptCount > ARM64_GIC_SPECIAL_ID_BASE', 'false'),
            ('extended count limit', 'counts->ExtendedCount > INTERRUPT_EXTENDED_SPI_MAX_COUNT', 'false'),
            ('classic range end', 'interruptId < g_layout.InterruptCount', 'interruptId <= g_layout.InterruptCount'),
            ('extended range end', 'interruptId - INTERRUPT_EXTENDED_SPI_BASE >= g_layout.ExtendedCount',
             'interruptId - INTERRUPT_EXTENDED_SPI_BASE > g_layout.ExtendedCount'),
            ('reverse classic end', 'tableIndex < g_layout.InterruptCount', 'tableIndex <= g_layout.InterruptCount'),
            ('group tag slot', 'if (__IsGroupTagIndex(index)) {', 'if (0) {'),
            ('extended slot offset', 'INTERRUPT_EXTENDED_TABLE_BASE + (interruptId', 'INTERRUPT_EXTENDED_TABLE_BASE + 1 + (interruptId'),
            ('reverse extended end', 'tableIndex - INTERRUPT_EXTENDED_TABLE_BASE >= g_layout.ExtendedCount',
             'tableIndex - INTERRUPT_EXTENDED_TABLE_BASE > g_layout.ExtendedCount'),
            ('reverse group tag slot', '        __IsGroupTagIndex(tableIndex)) {', '        0) {'),
        ])
        check_mutations('gic-table', 'kernel/arch/aarch64/common/private.h', 'GIC SPI ID', [
            ('classic SPI start', 'id >= ARM64_GIC_SPI_BASE && id < ARM64_GIC_SPECIAL_ID_BASE',
             'id > ARM64_GIC_SPI_BASE && id < ARM64_GIC_SPECIAL_ID_BASE'),
            ('classic SPI end', 'id >= ARM64_GIC_SPI_BASE && id < ARM64_GIC_SPECIAL_ID_BASE',
             'id >= ARM64_GIC_SPI_BASE && id <= ARM64_GIC_SPECIAL_ID_BASE'),
            ('extended SPI start', 'id - INTERRUPT_EXTENDED_SPI_BASE < ARM64_GIC_EXTENDED_SPI_COUNT',
             'id - (INTERRUPT_EXTENDED_SPI_BASE - 1) < ARM64_GIC_EXTENDED_SPI_COUNT'),
            ('extended SPI end', 'id - INTERRUPT_EXTENDED_SPI_BASE < ARM64_GIC_EXTENDED_SPI_COUNT',
             'id - INTERRUPT_EXTENDED_SPI_BASE <= ARM64_GIC_EXTENDED_SPI_COUNT'),
        ])
        check_mutations('gicv3', 'kernel/arch/aarch64/common/gicv3.c', 'GICv3', [
            ('extended range ignored', 'if (type & GICD_ESPI) {', 'if (0) {'),
            ('extended range one block short', '& GICD_ESPI_RANGE_MASK) + 1) * 32', '& GICD_ESPI_RANGE_MASK)) * 32'),
            ('extended lines not disabled',
             '__GicWrite32(frame, __ArrayRegister(registers, registers->ClearEnable, line, 32), 0xffffffff);', ';'),
            ('extended PPIs not disabled', '    __DisableLineRange(sgi, &extendedPpis);', '    ;'),
            ('extended PPIs not reset', '    __ResetLineState(sgi, &extendedPpis);', '    ;'),
            ('extended PPI count one block short', 'GIC_EXTENDED_PPI_BASE + ppiNumber * 32;', 'GIC_EXTENDED_PPI_BASE + 32;'),
            ('extended PPIs in the classic enable word', '.ClearEnable   = ARM64_GICD_ICENABLER + 4,',
             '.ClearEnable   = ARM64_GICD_ICENABLER,'),
            ('extended PPI priorities over the classic ones', '.Priority      = ARM64_GICD_IPRIORITYR + 32,',
             '.Priority      = ARM64_GICD_IPRIORITYR,'),
            ('reserved PPInum accepted', 'GICR_PPINUM_MASK) > GICR_PPINUM_MAX) {', 'GICR_PPINUM_MASK) > 31) {'),
            ('extended PPIs refused', 'GICR_PPINUM_MASK) > GICR_PPINUM_MAX) {', 'GICR_PPINUM_MASK) > 0) {'),
            ('GICv4 revision refused',
             'architecture != GIC_PIDR2_ARCH_GICV3 && architecture != GIC_PIDR2_ARCH_GICV4',
             'architecture != GIC_PIDR2_ARCH_GICV3'),
            ('mixed revisions accepted', 'if (__ReadArchitecture(mapped) != g_architecture) {',
             'if (!__ReadArchitecture(mapped)) {'),
            ('VLPI frames outside the region', '            if (step > remaining) {', '            if (0) {'),
            ('classic registers for extended lines', 'location->Registers    = range->Registers;',
             'location->Registers    = &g_classicRegisters;'),
        ])
        check_mutations('dispatch', 'kernel/arch/aarch64/common/interrupts.c', 'dispatch', [
            ('dispatcher given the GIC ID', 'return InterruptHandle(context, (int)tableIndex);',
             'return InterruptHandle(context, (int)line);'),
            ('no EOI for an ID without a table slot', 'g_gic->Complete(token);', ';'),
            ('fixed line not checked as an SPI', 'line < 0 || !Arm64GicIsSpiId((uint32_t)line)', 'line < 0'),
            ('special IDs not skipped',
             'if (line >= ARM64_GIC_SPECIAL_ID_BASE && line <= ARM64_GIC_SPECIAL_ID_LAST) {', 'if (0) {'),
        ])
        check_mutations('output', 'kernel/output/console.c', 'boot video', [
            ('missing framebuffer described', '\tif (!video->FrameBuffer) {', '\tif (0) {'),
            ('blue position taken from red', '= (int)video->BluePosition;', '= (int)video->RedPosition;'),
        ])
        check_mutations('output-x86', 'kernel/arch/x86/components/output.c', 'x86 boot terminal', [
            ('text mode dropped', '    __SetTerminalMode(&GetMachine()->BootInformation.Video);', '    ;'),
            ('shared framebuffer ignored', '== OS_EOK) {\n        return;', '!= OS_EOK) {\n        return;'),
        ])
        check_mutations('spcr-geni', 'kernel/arch/aarch64/acpi/spcr.c', 'SPCR', [
            ('GENI type refused', '        case ACPI_DBG2_SDM845_7_372MHZ:\n', ''),
            ('GENI region too small',
             'kind == Arm64UartGeni ? ARM64_GENI_REGION_MINIMUM : ARM64_UART_REGION_MINIMUM',
             'ARM64_UART_REGION_MINIMUM'),
        ])
        check_mutations('spcr', 'kernel/arch/aarch64/acpi/spcr.c', 'SPCR', [
            ('revision 2 length refused', 'offsetof(ACPI_TABLE_SPCR, UartClkFreq) + sizeof(UINT32)',
             'sizeof(ACPI_TABLE_SPCR)'),
            ('short table accepted', 'offsetof(ACPI_TABLE_SPCR, UartClkFreq) + sizeof(UINT32)',
             'offsetof(ACPI_TABLE_SPCR, UartClkFreq)'),
            ('GENI accepted without the option', '#if defined(VALI_ARM64_GENI_CONSOLE)', '#if 1'),
            ('access size mistake accepted with any bit width',
             'table->SerialPort.AccessWidth == SPCR_ACCESS_SIZE_BIT_WIDTH_32 && table->SerialPort.BitWidth == 32',
             'table->SerialPort.AccessWidth == SPCR_ACCESS_SIZE_BIT_WIDTH_32'),
        ])
        check_mutations('platform', 'kernel/arch/aarch64/acpi/platform.c', 'platform', [
            ('console kind dropped', '    platform->UartKind = g_arm64Platform.UartKind;\n', ''),
        ])
        check_mutations('output', 'kernel/arch/aarch64/common/output.c', 'console', [
            ('GENI backend without the option', '#if defined(VALI_ARM64_GENI_CONSOLE)', '#if 1'),
        ])
        check_mutations('geni-uart', 'kernel/arch/aarch64/common/uart-geni.c', 'GENI UART', [
            ('protocol not checked', 'if (protocol != GENI_PROTOCOL_UART) {', 'if (0) {'),
            ('DMA mode accepted', 'if (__Read(registers, GENI_DMA_MODE) & GENI_DMA_MODE_ENABLED) {', 'if (0) {'),
            ('full FIFO not waited for',
             'status = __WaitFor(registers, GENI_TX_FIFO_STATUS, GENI_TX_FIFO_WORDS_MASK, 0);', 'status = OS_EOK;'),
            ('character not repeated', 'character * GENI_REPEAT_BYTE', 'character'),
            ('done not waited for',
             '\n    status = __WaitFor(registers, GENI_MAIN_IRQ_STATUS, GENI_IRQ_COMMAND_DONE, GENI_IRQ_COMMAND_DONE);',
             '\n    status = OS_EOK;'),
        ])
        check_mutations('geni-uart', 'kernel/arch/aarch64/common/output.c', 'console', [
            ('stall ignored', 'g_consoleState = ConsoleStalled;', ';'),
        ])
        check_mutations('gic-table-rpi', 'kernel/arch/aarch64/common/gic-table.c', 'GIC table (RPi)', [
            ('extended count limit', 'counts->ExtendedCount > INTERRUPT_EXTENDED_SPI_MAX_COUNT', 'false'),
        ])
