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
# The kernel's ACPICA layer is tested as it is built when the kernel runs
# the AML interpreter (cmake/AcpiInterpreter.cmake).
flags = [os.environ.get('CC', 'clang'), '-std=c11', '-DVALI', '-fms-extensions',
         '-fasm-blocks', '-DKERNELAPI=', '-DKERNELABI=', '-DSERVICEAPI=static inline',
         '-DSERVICEABI=', '-DLIBC_KERNEL', '-D__LIBDS_KERNEL__', '-D__OSCONFIG_ACPI_INTERPRETER_KERNEL',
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
    ('acpi-output', ['-DMOLLENOS', '-U__linux__', '-DACPI_LIBRARY'], ['testing/acpi/acpi_output_test.c']),
    ('mapping-arm64', ['-DTEST_ARM64', '-U__amd64__', '-D__aarch64__'], ['testing/acpi/mapping_test.c',
       'librt/libacpi/source/os_specific/service_layers/osvalikmem.c',
       'kernel/arch/aarch64/acpi/memory.c', 'kernel/arch/aarch64/common/device.c',
       'kernel/arch/aarch64/common/boot-memory.c']),
    ('mapping-x86', [], ['testing/acpi/mapping_test.c',
       'librt/libacpi/source/os_specific/service_layers/osvalikmem.c',
       'kernel/arch/x86/components/memory-map.c']),
    # The SystemMemory region handler. The AArch64 case stubs the mapping hook,
    # the x86 case links the real one.
    ('memory-region-arm64', ['-DTEST_ARM64', '-U__amd64__', '-D__aarch64__'], ['testing/acpi/memory_region_test.c',
       'librt/libacpi/source/os_specific/service_layers/osvalikmem.c']),
    ('memory-region-x86', [], ['testing/acpi/memory_region_test.c',
       'librt/libacpi/source/os_specific/service_layers/osvalikmem.c',
       'kernel/arch/x86/components/memory-map.c']),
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
            ('extended range end', 'interruptId - INTERRUPT_EXTENDED_SPI_BASE < g_layout.ExtendedCount',
             'interruptId - INTERRUPT_EXTENDED_SPI_BASE <= g_layout.ExtendedCount'),
            ('extended range start', 'if (interruptId >= INTERRUPT_EXTENDED_SPI_BASE &&',
             'if (interruptId > INTERRUPT_EXTENDED_SPI_BASE &&'),
            ('extended range accepts everything above', 'interruptId - INTERRUPT_EXTENDED_SPI_BASE < g_layout.ExtendedCount',
             '1'),
            ('LPI count limit', 'counts->LpiCount > INTERRUPT_LPI_SLOT_COUNT', 'false'),
            ('LPI range end', 'interruptId - INTERRUPT_LPI_BASE < g_layout.LpiCount',
             'interruptId - INTERRUPT_LPI_BASE <= g_layout.LpiCount'),
            ('LPI range start', 'return interruptId >= INTERRUPT_LPI_BASE &&', 'return interruptId > INTERRUPT_LPI_BASE &&'),
            ('LPIs refused', 'return interruptId >= INTERRUPT_LPI_BASE &&\n        interruptId - INTERRUPT_LPI_BASE < g_layout.LpiCount;',
             'return false;'),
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
        check_mutations('gicv3', 'kernel/arch/aarch64/common/gicv3.c', 'GICv3 LPI setup', [
            ('LPIs without an ITS', 'if (!g_arm64Platform.Gic.ItsCount) {', 'if (0) {'),
            ('LPIs without distributor support', 'if (!(distributorType & GICD_LPIS)) {', 'if (0) {'),
            ('ID bits not checked', 'if (idBits < ARM64_GIC_LPI_ID_BITS) {', 'if (0) {'),
            ('14 ID bits refused', 'if (idBits < ARM64_GIC_LPI_ID_BITS) {', 'if (idBits <= ARM64_GIC_LPI_ID_BITS) {'),
            ('ID bits field read one short', '& GICD_IDBITS_MASK) + 1;', '& GICD_IDBITS_MASK);'),
            ('LPIs without redistributor support', 'if (!(redistributorType & GICR_PLPIS)) {', 'if (0) {'),
            ('LPI setup never started', 'lpiCount = __StartLpis(CpuCorePlatformBlock(CpuCoreCurrent()), type);',
             'lpiCount = 0;'),
            ('LPI count not reported', 'counts->LpiCount = lpiCount;', 'counts->LpiCount = 0;'),
            ('firmware LPIs left on', 'control & ~GICR_ENABLE_LPIS);', 'control);'),
            ('property table size field', '(ARM64_GIC_LPI_ID_BITS - 1)', 'ARM64_GIC_LPI_ID_BITS'),
            ('PTZ not set', 'tables->PendingTable | attributes | GICR_PENDBASER_PTZ', 'tables->PendingTable | attributes'),
            ('cached pool given as uncached', 'if (tables->Cached) {', 'if (0) {'),
            ('cached pool not shared', 'attributes = GICR_BASER_WRITE_BACK | GICR_BASER_INNER_SHAREABLE;',
             'attributes = GICR_BASER_WRITE_BACK;'),
            ('non-shareable answer ignored',
             'if ((value & GICR_BASER_SHAREABILITY_MASK) && !(readBack & GICR_BASER_SHAREABILITY_MASK)) {', 'if (0) {'),
            ('non-shareable table left without a cache type', 'value |= GICR_BASER_NON_CACHEABLE;', ';'),
            ('read-back not checked', 'if ((readBack & keptFields) != (value & keptFields)) {', 'if (0) {'),
            ('property address not compared', 'GICR_PROPBASER_ADDRESS_MASK | GICR_PROPBASER_IDBITS_MASK',
             'GICR_PROPBASER_IDBITS_MASK'),
            ('property ID bits not compared', 'GICR_PROPBASER_ADDRESS_MASK | GICR_PROPBASER_IDBITS_MASK',
             'GICR_PROPBASER_ADDRESS_MASK'),
            ('cache fields compared', 'GICR_PROPBASER_ADDRESS_MASK | GICR_PROPBASER_IDBITS_MASK',
             'GICR_PROPBASER_ADDRESS_MASK | GICR_PROPBASER_IDBITS_MASK | GICR_BASER_INNER_CACHE_MASK'),
            ('pending address not compared', '        GICR_PENDBASER_ADDRESS_MASK\n    );', '        0\n    );'),
            ('pending written after a failed property read-back',
             '    if (status != OS_EOK) {\n        return status;\n    }\n\n    // The pending table was zeroed',
             '\n    // The pending table was zeroed'),
            ('LPIs on after a failed read-back', 'status = __ProgramLpiTables(rd, &tables);\n    if (status != OS_EOK) {',
             'status = __ProgramLpiTables(rd, &tables);\n    if (0) {'),
            ('tables kept after a failure', 'status = Arm64GicLpiDestroyTables();', 'status = OS_EOK;'),
            ('EnableLPIs not set', '__GicWrite32(rd, ARM64_GICD_CTLR, control | GICR_ENABLE_LPIS);', ';'),
            ('EnableLPIs not read back', 'if (!(control & GICR_ENABLE_LPIS)) {', 'if (0) {'),
            ('tables never in use', '    status = Arm64GicLpiMarkTablesInUse();\n', ''),
        ])
        check_mutations('gicv3', 'kernel/arch/aarch64/common/gicv3-lpi.c', 'GICv3 LPI tables', [
            ('property table not filled', 'memset(g_propertyTable, LPI_DEFAULT_PROPERTY, LPI_PROPERTY_TABLE_SIZE);', ';'),
            ('last property byte not filled', 'memset(g_propertyTable, LPI_DEFAULT_PROPERTY, LPI_PROPERTY_TABLE_SIZE);',
             'memset(g_propertyTable, LPI_DEFAULT_PROPERTY, LPI_PROPERTY_TABLE_SIZE - 1);'),
            ('reserved property bit clear', '#define LPI_DEFAULT_PROPERTY (LPI_DEFAULT_PRIORITY | LPI_PROPERTY_RESERVED)',
             '#define LPI_DEFAULT_PROPERTY (LPI_DEFAULT_PRIORITY)'),
            ('pending table not zeroed', 'memset(pendingTable, 0, g_pendingMemory.Length);', ';'),
            ('pending table page only partly zeroed', 'memset(pendingTable, 0, g_pendingMemory.Length);',
             'memset(pendingTable, 0, LPI_PENDING_TABLE_SIZE);'),
            ('pending table 4 KiB aligned', 'LPI_PENDING_TABLE_ALIGNMENT,\n        0,', 'LPI_PROPERTY_TABLE_ALIGNMENT,\n        0,'),
            ('cached property table not written back',
             '    if (g_propertyMemory.Cached) {\n        CpuDataCacheClean(g_propertyMemory.PhysicalBase, LPI_PROPERTY_TABLE_SIZE);',
             '    if (0) {\n        CpuDataCacheClean(g_propertyMemory.PhysicalBase, LPI_PROPERTY_TABLE_SIZE);'),
            ('cached pending table kept in the cache',
             'CpuDataCacheCleanInvalidate(g_pendingMemory.PhysicalBase, g_pendingMemory.Length);', ';'),
            ('cached enable bit not written back',
             '    if (g_propertyMemory.Cached) {\n        CpuDataCacheClean(g_propertyMemory.PhysicalBase + bit, 1);',
             '    if (0) {\n        CpuDataCacheClean(g_propertyMemory.PhysicalBase + bit, 1);'),
            ('property table kept after a failed pending allocation', '        (void)__ReleaseTables();', '        ;'),
            ('tables created twice', 'if (g_lpiState != LpiTablesMissing) {', 'if (0) {'),
            ('tables freed while in use',
             'if (g_lpiState != LpiTablesReady) {\n        ERROR("Arm64GicLpiDestroyTables',
             'if (0) {\n        ERROR("Arm64GicLpiDestroyTables'),
            ('tables marked in use from any state',
             'if (g_lpiState != LpiTablesReady) {\n        ERROR("Arm64GicLpiMarkTablesInUse',
             'if (0) {\n        ERROR("Arm64GicLpiMarkTablesInUse'),
            ('pending table half its size', '#define LPI_PENDING_TABLE_SIZE      (LPI_ID_LIMIT / 8)',
             '#define LPI_PENDING_TABLE_SIZE      (LPI_ID_LIMIT / 16)'),
            ('property table 16 byte aligned', '#define LPI_PROPERTY_TABLE_ALIGNMENT 0x1000U',
             '#define LPI_PROPERTY_TABLE_ALIGNMENT 0x10U'),
            ('tables not freed', '    g_lpiState = LpiTablesMissing;\n    return __ReleaseTables();',
             '    g_lpiState = LpiTablesMissing;\n    return OS_EOK;'),
            ('LPIs handed out while off',
             '    if (g_lpiState != LpiTablesInUse) {\n        return OS_ENOTSUPPORTED;\n    }\n\n    // The lowest word',
             '\n    // The lowest word'),
            ('highest free LPI first', 'bit = (unsigned int)__builtin_ctzll(~g_lpiTaken[word]);',
             'bit = 63U - (unsigned int)__builtin_clzll(~g_lpiTaken[word]);'),
            ('free set word ignored', '*lpiOut = INTERRUPT_LPI_BASE + word * LPI_SET_WORD_BITS + bit;',
             '*lpiOut = INTERRUPT_LPI_BASE + bit;'),
            ('free set one word short', '#define LPI_SET_WORDS     (INTERRUPT_LPI_SLOT_COUNT / LPI_SET_WORD_BITS)',
             '#define LPI_SET_WORDS     (INTERRUPT_LPI_SLOT_COUNT / LPI_SET_WORD_BITS - 1)'),
            ('free set one word long', '#define LPI_SET_WORDS     (INTERRUPT_LPI_SLOT_COUNT / LPI_SET_WORD_BITS)',
             '#define LPI_SET_WORDS     (INTERRUPT_LPI_SLOT_COUNT / LPI_SET_WORD_BITS + 1)'),
            ('untaken LPI freed', '    if (!__IsTaken(bit)) {\n        SpinlockReleaseIrq(&g_lpiLock);\n        ERROR("Arm64GicLpiFree',
             '    if (0) {\n        SpinlockReleaseIrq(&g_lpiLock);\n        ERROR("Arm64GicLpiFree'),
            ('freed LPI not put back', 'g_lpiTaken[bit / LPI_SET_WORD_BITS] &= ~(1ULL << (bit % LPI_SET_WORD_BITS));', ';'),
            ('untaken LPI enabled',
             '    if (!__IsTaken(bit)) {\n        SpinlockReleaseIrq(&g_lpiLock);\n        ERROR("Arm64GicLpiSetEnabled',
             '    if (0) {\n        SpinlockReleaseIrq(&g_lpiLock);\n        ERROR("Arm64GicLpiSetEnabled'),
            ('enable bit not set', 'g_propertyTable[bit] |= LPI_PROPERTY_ENABLE;', ';'),
            ('enable bit not cleared', 'g_propertyTable[bit] &= ~LPI_PROPERTY_ENABLE;', ';'),
        ])
        check_mutations('acpi-output', 'librt/libacpi/source/os_specific/service_layers/osvalikxf.c',
                        'ACPICA output', [
            ('empty lines logged', '    if (AcpiGbl_OutputIndex == 0) {\n        return;\n    }\n', ''),
            ('long line part size', 'if (AcpiGbl_OutputIndex == sizeof(AcpiGbl_OutputBuffer) - 1) {',
             'if (AcpiGbl_OutputIndex == sizeof(AcpiGbl_OutputBuffer) - 2) {'),
            ('errors not raised', '            WARNING("%s", &AcpiGbl_OutputBuffer[0]);',
             '            DEBUG("%s", &AcpiGbl_OutputBuffer[0]);'),
            ('cut text left open', '    if (cut) {\n        __FlushOutputLine();', '    if (false) {\n        __FlushOutputLine();'),
            ('cut not marked', '        memcpy(&buffer[length - 3], "...", 3);', '        ;'),
        ])
        check_mutations('dispatch', 'kernel/arch/aarch64/common/interrupts.c', 'dispatch', [
            ('dispatcher given a remapped index', 'return InterruptHandle(context, (int)line);',
             'return InterruptHandle(context, (int)(line & 1023U));'),
            ('dispatch without the slot check', 'if (!Arm64GicHasTableSlot(line)) {', 'if (0) {'),
            ('device line without the slot check', '!Arm64GicHasTableSlot((unsigned int)line)', '0'),
            ('no EOI for an ID without a table slot', 'g_gic->Complete(token);', ';'),
            ('LPI accepted as a device line', 'if (line >= INTERRUPT_LPI_BASE) {', 'if (0) {'),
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
            ('LPI count limit', 'counts->LpiCount > INTERRUPT_LPI_SLOT_COUNT', 'false'),
        ])
        # The range lookup in device.c, through ArchFirmwareClassifyMemory, which
        # shows every kind of answer.
        range_lookup = [
            ('unmapped page counted as RAM', '    if (!(attributes & MAPPING_COMMIT)) {', '    if (0) {'),
            ('Device mapped page counted as RAM', '    } else if (attributes & MAPPING_DEVICE) {',
             '    } else if (0) {'),
            ('cache setting ignored', '    } else if (attributes & MAPPING_NOCACHE) {', '    } else if (0) {'),
            ('mixed pages accepted', 'if (pageContent != content || pageContent == Arm64RangeOther) {',
             'if (pageContent == Arm64RangeOther) {'),
            ('first page does not decide', '        if (current == physical) {\n            content = pageContent;',
             '        if (0) {\n            content = pageContent;'),
            ('lookup error not returned', '        return status != OS_EOK ? status : OS_EUNKNOWN;',
             '        *contentOut = Arm64RangeCachedRam;\n        return OS_EOK;'),
            ('lookup error not logged',
             '        ERROR("Arm64GetRangeContent: reading the mapping of 0x%llx failed: %u (%i pages)",\n'
             '              physical, status, retrieved);\n', ''),
            ('missing page not treated as an error', '    if (status != OS_EOK || retrieved != 1) {',
             '    if (status != OS_EOK) {'),
            ('pages from the identity limit up looked up', '    if (physical >= ARM64_BOOT_IDENTITY_LIMIT) {',
             '    if (0) {'),
            ('last page below the limit not looked up', '    if (physical >= ARM64_BOOT_IDENTITY_LIMIT) {',
             '    if (physical >= ARM64_BOOT_IDENTITY_LIMIT - 0x1000) {'),
        ]
        check_mutations('mapping-arm64', 'kernel/arch/aarch64/common/device.c', 'range lookup', range_lookup)
        check_mutations('device', 'kernel/arch/aarch64/common/device.c', 'range lookup (Device mappings)', [
            mutation for mutation in range_lookup if mutation[0] in (
                'unmapped page counted as RAM', 'lookup error not logged',
                'missing page not treated as an error', 'pages from the identity limit up looked up',
                'last page below the limit not looked up')
        ] + [
            # Through Arm64MapDevice a failed lookup must not read as no RAM.
            ('lookup error not returned', '        return status != OS_EOK ? status : OS_EUNKNOWN;',
             '        *contentOut = Arm64RangeNoRam;\n        return OS_EOK;'),
            ('empty range accepted', 'if (!length || ((physical | length) & (ARM64_PAGE_SIZE - 1))',
             'if (((physical | length) & (ARM64_PAGE_SIZE - 1))'),
            ('unaligned range accepted', '((physical | length) & (ARM64_PAGE_SIZE - 1)) || length > UINT64_MAX - physical)',
             'length > UINT64_MAX - physical)'),
            ('overflowing range accepted', '((physical | length) & (ARM64_PAGE_SIZE - 1)) || length > UINT64_MAX - physical)',
             '((physical | length) & (ARM64_PAGE_SIZE - 1)))'),
        ])
        check_mutations('device', 'kernel/arch/aarch64/common/device.c', 'Device mapping', [
            ('mapped over RAM', '    if (content != Arm64RangeNoRam) {', '    if (content == Arm64RangeOther) {'),
            ('mapped over cached RAM', '    if (content != Arm64RangeNoRam) {',
             '    if (content != Arm64RangeNoRam && content != Arm64RangeCachedRam) {'),
            ('mapped over uncached RAM', '    if (content != Arm64RangeNoRam) {',
             '    if (content != Arm64RangeNoRam && content != Arm64RangeUncachedRam) {'),
            ('mapping failure ignored', '    if (status != OS_EOK) {\n        return 0;\n    }\n\n    return virtual + offset;',
             '    return virtual + offset;'),
        ])
        check_mutations('mapping-arm64', 'kernel/arch/aarch64/acpi/memory.c', 'ACPICA mapping flags', [
            ('cached RAM mapped uncached',
             '            __ClassifyRam(physical, length, classificationOut);\n            classificationOut->MappingFlags = 0;',
             '            __ClassifyRam(physical, length, classificationOut);\n            classificationOut->MappingFlags = MAPPING_NOCACHE;'),
            ('uncached RAM mapped cached',
             '            __ClassifyRam(physical, length, classificationOut);\n            classificationOut->MappingFlags = MAPPING_NOCACHE;',
             '            __ClassifyRam(physical, length, classificationOut);\n            classificationOut->MappingFlags = 0;'),
            ('no RAM accepted', '            return __ClassifyFromMemoryMap(physical, length, classificationOut);',
             '            classificationOut->MappingFlags = 0;\n            return OS_EOK;'),
            ('mixed range accepted', '        case Arm64RangeOther:\n            return OS_ENOTSUPPORTED;',
             '        case Arm64RangeOther:\n            classificationOut->MappingFlags = 0;\n            return OS_EOK;'),
            ('lookup error ignored', '        return status;\n    }\n\n    // The new mapping',
             '        classificationOut->MappingFlags = 0;\n        return OS_EOK;\n    }\n\n    // The new mapping'),
            # Ranges that the page tables do not hold as RAM, from the memory map.
            ('write-back mapped non-cached', '    if (range->Attributes & VBOOT_MEMORY_WB) {\n        return __RangeCachedNormal;',
             '    if (range->Attributes & VBOOT_MEMORY_WB) {\n        return __RangeUncachedNormal;'),
            ('write-combining mapped cached',
             '    if (range->Attributes & (VBOOT_MEMORY_WC | VBOOT_MEMORY_WT)) {\n        return __RangeUncachedNormal;',
             '    if (range->Attributes & (VBOOT_MEMORY_WC | VBOOT_MEMORY_WT)) {\n        return __RangeCachedNormal;'),
            ('write-through refused', '(VBOOT_MEMORY_WC | VBOOT_MEMORY_WT)', 'VBOOT_MEMORY_WC'),
            ('read-protected accepted', '(VBOOT_MEMORY_RP | VBOOT_MEMORY_NO_MAP)', 'VBOOT_MEMORY_NO_MAP'),
            ('NO_MAP accepted', '(VBOOT_MEMORY_RP | VBOOT_MEMORY_NO_MAP)', 'VBOOT_MEMORY_RP'),
            ('other type accepted', '    if (range->Type != VBootMemoryType_Reserved) {', '    if (0) {'),
            # Device registers: a gap in the map, or Reserved with only UC or no cache bits.
            ('gap mapped as Normal memory', '    if (range->Listing == Arm64BootMemoryVisibilityNone) {\n        return __RangeDevice;',
             '    if (range->Listing == Arm64BootMemoryVisibilityNone) {\n        return __RangeUncachedNormal;'),
            ('gap refused', '    if (range->Listing == Arm64BootMemoryVisibilityNone) {\n        return __RangeDevice;',
             '    if (range->Listing == Arm64BootMemoryVisibilityNone) {\n        return __RangeRefused;'),
            ('UC mapped as Normal memory', '    // Only UC, or no cache bits at all. These are device registers.\n    return __RangeDevice;',
             '    // Only UC, or no cache bits at all. These are device registers.\n    return __RangeUncachedNormal;'),
            ('UC refused', '    // Only UC, or no cache bits at all. These are device registers.\n    return __RangeDevice;',
             '    // Only UC, or no cache bits at all. These are device registers.\n    return __RangeRefused;'),
            ('Device flag dropped', '            classificationOut->MappingFlags = MAPPING_DEVICE | MAPPING_NOCACHE;',
             '            classificationOut->MappingFlags = MAPPING_NOCACHE;'),
            ('NOCACHE dropped from Device memory', '            classificationOut->MappingFlags = MAPPING_DEVICE | MAPPING_NOCACHE;',
             '            classificationOut->MappingFlags = MAPPING_DEVICE;'),
            ('mixed kinds accepted', '        if (rangeKind != kind) {', '        if (0) {'),
            ('Device memory mixed with Normal memory accepted', '        if (rangeKind != kind) {',
             '        if (rangeKind != kind && rangeKind != __RangeDevice && kind != __RangeDevice) {'),
            ('first piece does not decide', '        if (current == physical) {\n            kind = rangeKind;',
             '        if (0) {\n            kind = rangeKind;'),
            ('warning dropped', '    WARNING("ArchFirmwareClassifyMemory: refused 0x%llx (0x%llx bytes), 0x%llx %s (type %u, attributes 0x%llx)",\n'
             '            physical, (uint64_t)length, range->Start, reason, range->Type, range->Attributes);\n', ''),
            ('gap warning dropped', '        WARNING("ArchFirmwareClassifyMemory: refused 0x%llx (0x%llx bytes), 0x%llx %s (not in the memory map)",\n'
             '                physical, (uint64_t)length, range->Start, reason);\n', ''),
            ('map lookup failure not logged',
             '            WARNING("ArchFirmwareClassifyMemory: refused 0x%llx (0x%llx bytes), memory map lookup failed: %u",\n'
             '                    physical, (uint64_t)length, status);\n', ''),
            ('map lookup failure accepted',
             '            classificationOut->Listing = FirmwareMemoryVisibilityNone;\n            return OS_ENOTSUPPORTED;',
             '            classificationOut->Listing = FirmwareMemoryVisibilityNone;\n            classificationOut->MappingFlags = 0;\n            return OS_EOK;'),
        ])
        # The hook reads the descriptor saved during boot. A saved descriptor
        # that reads like the cleared boot information must refuse the laptop access.
        check_mutations('mapping-arm64', 'kernel/arch/aarch64/common/boot-memory.c', 'saved memory map', [
            ('cleared map used', '    g_savedMap = boot->Memory;', '    g_savedMap = (struct VBootMemory){ 0 };'),
        ])
        # AcpiOsReadMemory and AcpiOsWriteMemory map each register through
        # AcpiOsMapMemory. Both architectures run the same checks.
        register_mutations = [
            ('width check', '    if (width != 8 && width != 16 && width != 32 && width != 64) {', '    if (0) {'),
            ('alignment check', '    if (address & (bytes - 1)) {', '    if (0) {'),
            ('alignment warning', '        WARNING("ACPI register: 0x%llx is not aligned to its width of %u bits",\n'
             '                (unsigned long long)address, width);\n', ''),
            ('mapping failure not logged', '        ERROR("ACPI register: mapping 0x%llx (%u bits) failed",\n'
             '              (unsigned long long)address, width);\n', ''),
            ('read value kept on failure', '    *Value = 0;\n    status = __MapRegister', '    status = __MapRegister'),
            ('read unmap dropped', '    // Logs its own failure. The value was read, so the read still succeeded.\n'
             '    AcpiOsUnmapMemory(mapping, Width / 8);\n', ''),
            ('write unmap dropped', '    // before the mapping is gone.\n    AcpiOsUnmapMemory(mapping, Width / 8);\n', ''),
            ('read width', '        *Value = *(volatile UINT16*)mapping;', '        *Value = *(volatile UINT32*)mapping;'),
            ('write width', '        *(volatile UINT16*)mapping = (UINT16)Value;', '        *(volatile UINT32*)mapping = (UINT32)Value;'),
            ('64-bit read width', '        *Value = *(volatile UINT64*)mapping;', '        *Value = *(volatile UINT32*)mapping;'),
            ('8-bit write width', '        *(volatile UINT8*)mapping = (UINT8)Value;', '        *(volatile UINT16*)mapping = (UINT16)Value;'),
        ]
        for case in ('mapping-arm64', 'mapping-x86'):
            check_mutations(case, 'librt/libacpi/source/os_specific/service_layers/osvalikmem.c',
                            'ACPI register (' + case + ')', register_mutations)
        # The SystemMemory region handler refuses only unaligned accesses to
        # Device memory, and is installed with the default region setup.
        check_mutations('memory-region-arm64', 'librt/libacpi/source/os_specific/service_layers/osvalikmem.c',
                        'SystemMemory handler', [
            ('alignment test', '    if (!(Address & (bytes - 1)) ||', '    if (0 ||'),
            ('Device test', '    if (status == OS_EOK && (classification.MappingFlags & MAPPING_DEVICE)) {', '    if (status == OS_EOK) {'),
            ('hook failure refused', '    if (status == OS_EOK && (classification.MappingFlags & MAPPING_DEVICE)) {',
             '    if (classification.MappingFlags & MAPPING_DEVICE) {'),
            ('warning dropped', '        WARNING("ACPI SystemMemory: refused unaligned %u-bit access at 0x%llx (Device memory)",\n'
             '                BitWidth, (unsigned long long)Address);\n', ''),
            ('second page not asked', '(size_t)(last - first) + pageSize', 'pageSize'),
            ('default setup missing', '        AcpiEvSystemMemoryRegionSetup,\n', '        NULL,\n'),
            ('install failure not logged', '        ERROR("ACPI SystemMemory: installing the region handler failed: %u", status);\n', ''),
        ])
