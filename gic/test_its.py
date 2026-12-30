#!/usr/bin/env python3
"""Exercise the GICv3 ITS bring-up, device table, command queue and device records on the host.

The three tests (its_test.c, its_device_test.c and its_pci_test.c) compile
the production ITS code against the register model in its_model.inc and run
with ASan and UBSan. its_pci_test.c also links the production IORT reader, as
the code of its/pci.c follows the IORT. With --mutation-check, each mutation
below is applied to a private copy of a production source, and the test must
stop on an assertion for every one of them. Mutations of its-device.c run
against its_device_test.c, those of its/pci.c against its_pci_test.c, the
others against its_test.c. The registration of the PCI calls in the board code
(PCI_PLATFORM_MUTATIONS) is checked by its_pci_test.c, which has ACPI.
"""
import argparse
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'testing'))
import arm64_modules

TEST = ROOT / 'testing/gic/its_test.c'
DEVICE_TEST = ROOT / 'testing/gic/its_device_test.c'
PCI_TEST = ROOT / 'testing/gic/its_pci_test.c'
# The IORT reader that its_pci_test.c links. iort-catalogue.c is included by
# the test itself, so it can drop the catalogue between cases.
IORT_SOURCES = [Path(p) for p in [
    arm64_modules.source('firmware-iort', 'iort.c', absolute=True),
    arm64_modules.source('firmware-acpi', 'tables.c', absolute=True),
    arm64_modules.source('firmware-iort', 'iort-dma.c', absolute=True),
    arm64_modules.source('firmware-iort', 'iort-msi.c', absolute=True),
]]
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
         '-fno-sanitize-recover=all', '-g', '-DTEST_ARM64', '-U__amd64__', '-D__aarch64__']
for directory in ['testing/include', 'kernel/include', 'librt/libos/include',
                  'librt/libacpi/source/include', 'librt/libfdt/include']:
    flags += ['-I' + str(ROOT / directory)]
flags += arm64_modules.include_flags()
for directory in ['librt/libds/include', 'librt/libddk/system/include', 'boot/include']:
    flags += ['-isystem', str(ROOT / directory)]


def build(source, binary, extra=()):
    subprocess.run(flags + [str(source)] + [str(path) for path in extra] + ['-o', str(binary)], check=True)


def run(binary, **options):
    return subprocess.run([str(binary)], env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'}, **options)


def redirect_includes(path, source, mutant, directory, redirected):
    # Write a private copy of a test file with its quoted includes made
    # absolute. The include of the mutated source points at the mutant
    # instead, and .inc files are copied the same way, so a source included
    # through them is found too.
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


ITS = arm64_modules.source('its', 'its.c')
COMMANDS = arm64_modules.source('its', 'its-commands.c')
WAIT = arm64_modules.source('cpu', 'poll.c')
PLATFORM = arm64_modules.source('board-generic', 'interrupts.c')
DEVICE = arm64_modules.source('its', 'its-device.c')
PCI = arm64_modules.source('its', 'pci.c')

MUTATIONS = {
    ITS: [
        # Step 1: map and check.
        ('one frame mapped', 'Arm64MapDevice(unit->Description->Base, GITS_REGISTERS_SIZE)',
         'Arm64MapDevice(unit->Description->Base, GITS_FRAME_SIZE)'),
        ('mapping failure ignored', 'if (!unit->Registers) {', 'if (0) {'),
        ('GICv4 refused', 'architecture != GITS_PIDR2_ARCH_V3 && architecture != GITS_PIDR2_ARCH_V4',
         'architecture != GITS_PIDR2_ARCH_V3'),
        ('revision not checked',
         'if (architecture != GITS_PIDR2_ARCH_V3 && architecture != GITS_PIDR2_ARCH_V4) {', 'if (0) {'),
        ('physical LPIs not checked', 'if (!(type & GITS_TYPER_PHYSICAL)) {', 'if (0) {'),
        # Step 2: turn off what firmware left on.
        ('firmware Enabled left on',
         '__ItsWrite32(unit->Registers, GITS_CTLR, control & ~GITS_CTLR_ENABLED);', ';'),
        ('Quiescent not waited for', 'while (!(__ItsRead32(unit->Registers, GITS_CTLR) & GITS_CTLR_QUIESCENT)) {',
         'while (0) {'),
        ('busy unit not waited for', 'if (!(control & GITS_CTLR_ENABLED) && (control & GITS_CTLR_QUIESCENT)) {',
         'if (!(control & GITS_CTLR_ENABLED)) {'),
        ('quiescent wait without a time limit',
         '        if (Arm64PollExpired(&wait)) {\n            ERROR("__DisableUnit',
         '        if (0) {\n            ERROR("__DisableUnit'),
        ('quiescent wait start failure ignored',
         '    status = Arm64PollStart(&wait);\n    if (status != OS_EOK) {\n        ERROR("__DisableUnit',
         '    status = Arm64PollStart(&wait);\n    if (0) {\n        ERROR("__DisableUnit'),
        # Step 3: GITS_TYPER and the target.
        ('ITT entry size one short', '& GITS_TYPER_ITT_ENTRY_SIZE_MASK) + 1;', '& GITS_TYPER_ITT_ENTRY_SIZE_MASK);'),
        ('EventID bits one short', '& GITS_TYPER_EVENT_ID_BITS_MASK) + 1;', '& GITS_TYPER_EVENT_ID_BITS_MASK);'),
        ('DeviceID bits one short', '& GITS_TYPER_DEVICE_ID_BITS_MASK) + 1;', '& GITS_TYPER_DEVICE_ID_BITS_MASK);'),
        ('HCC not read', '((type >> GITS_TYPER_HCC_SHIFT) & GITS_TYPER_HCC_MASK)', '0'),
        ('PTA ignored', 'if (type & GITS_TYPER_PTA) {', 'if (0) {'),
        ('PTA always', 'if (type & GITS_TYPER_PTA) {', 'if (1) {'),
        ('physical target not shifted', 'unit->Target = target->Physical >> ITS_COMMAND_TARGET_SHIFT;',
         'unit->Target = target->Physical;'),
        ('processor number not shifted',
         '(type >> GITS_TARGET_PROCESSOR_NUMBER_SHIFT) & GITS_TARGET_PROCESSOR_NUMBER_MASK',
         'type & GITS_TARGET_PROCESSOR_NUMBER_MASK'),
        ('processor number cut to 8 bits',
         '(type >> GITS_TARGET_PROCESSOR_NUMBER_SHIFT) & GITS_TARGET_PROCESSOR_NUMBER_MASK',
         '(type >> GITS_TARGET_PROCESSOR_NUMBER_SHIFT) & 0xff'),
        # Cache attributes and the read-back.
        ('cached pool given as uncached', '    if (memory->Cached) {\n        return GITS_BASE_WRITE_BACK',
         '    if (0) {\n        return GITS_BASE_WRITE_BACK'),
        ('cached pool not shared', 'return GITS_BASE_WRITE_BACK | GITS_BASE_INNER_SHAREABLE;',
         'return GITS_BASE_WRITE_BACK;'),
        ('non-shareable answer ignored',
         'if ((value & GITS_BASE_SHAREABILITY_MASK) && !(readBack & GITS_BASE_SHAREABILITY_MASK)) {', 'if (0) {'),
        ('non-shareable table left without a cache type', 'value |= GITS_BASE_NON_CACHEABLE;', ';'),
        ('read-back not checked', 'if ((readBack & keptFields) != (value & keptFields)) {', 'if (0) {'),
        ('table Valid not compared', '#define ITS_BASER_KEPT_FIELDS (GITS_BASE_VALID | ',
         '#define ITS_BASER_KEPT_FIELDS ('),
        ('Indirect not compared', 'GITS_BASER_INDIRECT | GITS_BASER_PAGE_SIZE_MASK | \\',
         'GITS_BASER_PAGE_SIZE_MASK | \\'),
        ('page size not compared', 'GITS_BASER_INDIRECT | GITS_BASER_PAGE_SIZE_MASK | \\',
         'GITS_BASER_INDIRECT | \\'),
        ('table address not compared', '    GITS_BASER_ADDRESS_MASK | GITS_BASER_SIZE_MASK)',
         '    GITS_BASER_SIZE_MASK)'),
        ('table size not compared', '    GITS_BASER_ADDRESS_MASK | GITS_BASER_SIZE_MASK)',
         '    GITS_BASER_ADDRESS_MASK)'),
        ('queue Valid not compared', 'GITS_BASE_VALID | GITS_CBASER_ADDRESS_MASK | GITS_CBASER_SIZE_MASK',
         'GITS_CBASER_ADDRESS_MASK | GITS_CBASER_SIZE_MASK'),
        ('queue address not compared', 'GITS_BASE_VALID | GITS_CBASER_ADDRESS_MASK | GITS_CBASER_SIZE_MASK',
         'GITS_BASE_VALID | GITS_CBASER_SIZE_MASK'),
        ('queue size not compared', 'GITS_BASE_VALID | GITS_CBASER_ADDRESS_MASK | GITS_CBASER_SIZE_MASK',
         'GITS_BASE_VALID | GITS_CBASER_ADDRESS_MASK'),
        # Table memory.
        ('table not zeroed', 'memset((void*)Arm64RamKernelAddress(memory->PhysicalBase), 0, memory->Length);', ';'),
        ('cached table kept in the cache', 'ArchDataCacheCleanInvalidate(memory->PhysicalBase, memory->Length);', ';'),
        ('device table allocation failure ignored',
         '    status = Arm64ItsAllocateTable(unit, "device table", table->TableSize, pageSize, &table->Memory);\n'
         '    if (status != OS_EOK) {',
         '    status = Arm64ItsAllocateTable(unit, "device table", table->TableSize, pageSize, &table->Memory);\n'
         '    if (0) {'),
        ('collection table allocation failure ignored',
         '    status = Arm64ItsAllocateTable(unit, "collection table", pageSize, pageSize, &unit->CollectionTable);\n'
         '    if (status != OS_EOK) {',
         '    status = Arm64ItsAllocateTable(unit, "collection table", pageSize, pageSize, &unit->CollectionTable);\n'
         '    if (0) {'),
        ('queue allocation failure ignored', '        queue\n    );\n    if (status != OS_EOK) {',
         '        queue\n    );\n    if (0) {'),
        ('device table 4 KiB aligned', '"device table", table->TableSize, pageSize,',
         '"device table", table->TableSize, 0x1000,'),
        ('collection table 4 KiB', '"collection table", pageSize, pageSize,', '"collection table", 0x1000, pageSize,'),
        ('collection table 4 KiB aligned', '"collection table", pageSize, pageSize,',
         '"collection table", pageSize, 0x1000,'),
        ('queue 4 KiB aligned', '        ARM64_ITS_COMMAND_QUEUE_ALIGNMENT,\n', '        0x1000,\n'),
        # Step 4: the table registers.
        ('16 KiB pages wanted', '#define ITS_WANTED_PAGE_SIZE GITS_BASER_PAGE_SIZE_64K',
         '#define ITS_WANTED_PAGE_SIZE GITS_BASER_PAGE_SIZE_16K'),
        ('Indirect not probed', '__ProbeTableRegister(unit, index, GITS_BASER_INDIRECT)',
         '__ProbeTableRegister(unit, index, 0)'),
        ('Indirect probed for collections', '__ProbeTableRegister(unit, index, 0)',
         '__ProbeTableRegister(unit, index, GITS_BASER_INDIRECT)'),
        ('flat table at the limit made two-level', 'if (flatSize <= ITS_TABLE_SIZE_LIMIT) {',
         'if (flatSize < ITS_TABLE_SIZE_LIMIT) {'),
        ('flat table not rounded to pages', 'table->TableSize     = __RoundToPages(flatSize, pageSize);',
         'table->TableSize     = flatSize;'),
        ('Indirect refusal ignored', '    if (!indirect) {', '    if (0) {'),
        ('cut-off table covers every DeviceID', 'table->DeviceIdCount = ITS_TABLE_SIZE_LIMIT / entrySize;',
         'table->DeviceIdCount = deviceIds;'),
        ('first level not rounded up',
         '(deviceIds + table->DeviceIdsPerPage - 1) / table->DeviceIdsPerPage',
         'deviceIds / table->DeviceIdsPerPage'),
        ('first level not cut off', 'if (level1Entries > ITS_TABLE_SIZE_LIMIT / GITS_LEVEL1_ENTRY_SIZE) {',
         'if (0) {'),
        ('two-level count past the DeviceID bits', '    if (table->DeviceIdCount > deviceIds) {', '    if (0) {'),
        ('pages minus one not written', '(tableSize / pageSize - 1)', '(tableSize / pageSize)'),
        ('page size not written', '(probed & GITS_BASER_PAGE_SIZE_MASK)', '0'),
        ('two-level table without Indirect', '        value |= GITS_BASER_INDIRECT;', '        ;'),
        ('unused table type left valid', '            __ItsWrite64(unit->Registers, GITS_BASER(index), 0);',
         '            ;'),
        ('unimplemented register written', 'if (type == GITS_BASER_TYPE_NONE) {\n            continue;',
         'if (0) {\n            continue;'),
        ('second device table accepted', 'if (deviceTables > 1) {', 'if (0) {'),
        ('second collection table accepted', 'if (collectionTables > 1) {', 'if (0) {'),
        ('missing device table accepted', 'if (!deviceTables) {', 'if (0) {'),
        ('missing collection table accepted', 'if (!collectionTables && !unit->CollectionCount) {',
         'if (0) {'),
        ('HCC ignored', 'if (!collectionTables && !unit->CollectionCount) {', 'if (!collectionTables) {'),
        ('table setup failure ignored', '        if (status != OS_EOK) {\n            return status;\n        }\n    }',
         '        if (0) {\n            return status;\n        }\n    }'),
        # Step 5: the queue.
        ('queue Valid not set', 'value = GITS_BASE_VALID | __TableAttributes(queue)',
         'value = __TableAttributes(queue)'),
        ('queue size one page too many', '(ARM64_ITS_COMMAND_QUEUE_SIZE / 0x1000U - 1)',
         '(ARM64_ITS_COMMAND_QUEUE_SIZE / 0x1000U)'),
        ('GITS_CWRITER not reset', '    __ItsWrite64(unit->Registers, GITS_CWRITER, 0);', '    ;'),
        ('queue offset not reset', '    unit->CommandOffset = 0;', '    unit->CommandOffset = 32;'),
        # Step 6: enable.
        ('no barrier before Enabled', '    ITS_BARRIER();\n    control = __ItsRead32', '    control = __ItsRead32'),
        ('Enabled not written', '__ItsWrite32(unit->Registers, GITS_CTLR, control | GITS_CTLR_ENABLED);', ';'),
        ('Quiescent written back on enable',
         'control = __ItsRead32(unit->Registers, GITS_CTLR) & ~GITS_CTLR_QUIESCENT;',
         'control = __ItsRead32(unit->Registers, GITS_CTLR);'),
        ('Enabled not read back', 'if (!(control & GITS_CTLR_ENABLED)) {', 'if (0) {'),
        # Step 7: collection 0.
        ('MAPC not sent', 'return Arm64ItsSendCommands(unit, commands, 2);',
         'return Arm64ItsSendCommands(unit, commands + 1, 1);'),
        ('SYNC not sent', 'return Arm64ItsSendCommands(unit, commands, 2);',
         'return Arm64ItsSendCommands(unit, commands, 1);'),
        ('wrong collection bound', 'Arm64ItsCommandMapc(&commands[0], ARM64_ITS_BOOT_COLLECTION, unit->Target);',
         'Arm64ItsCommandMapc(&commands[0], 1, unit->Target);'),
        # The steps and their failures.
        ('step 1 failure ignored', 'status = __MapRegisters(unit);\n    if (status != OS_EOK) {',
         'status = __MapRegisters(unit);\n    if (0) {'),
        ('step 2 failure ignored', 'status = __DisableUnit(unit);\n    if (status != OS_EOK) {',
         'status = __DisableUnit(unit);\n    if (0) {'),
        ('step 3 skipped', '    __ReadFeatures(unit, target);\n', ''),
        ('step 4 failure ignored', 'status = __SetupTables(unit);\n    if (status != OS_EOK) {',
         'status = __SetupTables(unit);\n    if (0) {'),
        ('step 5 failure ignored', 'status = __SetupCommandQueue(unit);\n    if (status != OS_EOK) {',
         'status = __SetupCommandQueue(unit);\n    if (0) {'),
        ('step 6 failure ignored', 'status = __EnableUnit(unit);\n    if (status != OS_EOK) {',
         'status = __EnableUnit(unit);\n    if (0) {'),
        ('step 7 failure ignored', 'status = __MapBootCollection(unit);\n    if (status != OS_EOK) {',
         'status = __MapBootCollection(unit);\n    if (0) {'),
        ('failed step not named', '__StopBringUp(unit, ItsStepSetupCommandQueue, status);',
         '__StopBringUp(unit, ItsStepSetupTables, status);'),
        ('enabled unit frees its tables', 'if (step < ItsStepEnable) {', 'if (step <= ItsStepEnable) {'),
        ('failed queue setup keeps its tables', 'if (step < ItsStepEnable) {',
         'if (step < ItsStepSetupCommandQueue) {'),
        ('queue not freed', '        __ReleaseTable(unit, "command queue", &unit->CommandQueue);\n', ''),
        ('collection table not freed', '        __ReleaseTable(unit, "collection table", &unit->CollectionTable);\n', ''),
        ('device table not freed', '        __ReleaseTable(unit, "device table", &unit->DeviceTable.Memory);\n', ''),
        ('failed unit not marked', '    unit->State = Arm64ItsUnitFailed;\n}', '    ;\n}'),
        ('ready unit not marked', '    unit->State = Arm64ItsUnitReady;\n', ''),
        ('ready line wrong layout', 'table->Layout == Arm64ItsDeviceTableTwoLevel ? "two-level" : "flat"', '"flat"'),
        ('ready line names the RDbase value',
         'byAddress ? unit->Target << ITS_COMMAND_TARGET_SHIFT : unit->Target', 'unit->Target'),
        ('ready line not logged', '    __LogReadyUnit(unit);\n', ''),
        # Initialize and lookups.
        ('units brought up without LPIs', 'if (!Arm64GicLpiTablesInUse()) {', 'if (0) {'),
        ('only the first unit brought up', 'for (i = 0; i < g_itsUnitCount; i++) {\n        __BringUpUnit',
         'for (i = 0; i < 1; i++) {\n        __BringUpUnit'),
        ('records not counted', 'g_itsUnitCount = gic->ItsCount;', 'g_itsUnitCount = 0;'),
        ('records without descriptions', 'g_itsUnits[i].Description = &gic->ItsControllers[i];',
         'g_itsUnits[i].Description = &gic->ItsControllers[0];'),
        ('failed unit found as not in use', '            case Arm64ItsUnitFailed:\n                return OS_EDEVFAULT;\n', ''),
        ('found unit not returned', '                *unitOut = &g_itsUnits[i];\n', ''),
        ('failed unit checked as unused',
         '    if (unit->State == Arm64ItsUnitFailed) {\n        ERROR("Arm64ItsCheckDeviceId',
         '    if (0) {\n        ERROR("Arm64ItsCheckDeviceId'),
        ('unused unit checked against its table',
         '    if (unit->State != Arm64ItsUnitReady) {\n        ERROR("Arm64ItsCheckDeviceId',
         '    if (0) {\n        ERROR("Arm64ItsCheckDeviceId'),
        ('DeviceID at the limit accepted', 'if (deviceId >= unit->DeviceTable.DeviceIdCount) {',
         'if (deviceId > unit->DeviceTable.DeviceIdCount) {'),
        # Second level pages.
        ('refused DeviceID prepared', '    status = Arm64ItsCheckDeviceId(unit, deviceId);\n    if (status != OS_EOK) {',
         '    status = Arm64ItsCheckDeviceId(unit, deviceId);\n    if (0) {'),
        ('two-level table treated as flat', 'if (unit->DeviceTable.Layout == Arm64ItsDeviceTableFlat) {',
         'if (unit->DeviceTable.Layout == Arm64ItsDeviceTableTwoLevel) {'),
        ('linked page allocated again', 'if (level1[index] & GITS_LEVEL1_VALID) {\n        return OS_EOK;',
         'if (0) {\n        return OS_EOK;'),
        ('page linked without Valid', 'level1[index] = page.PhysicalBase | GITS_LEVEL1_VALID;',
         'level1[index] = page.PhysicalBase;'),
        ('page linked in the first entry', '__LinkLevel2Page(unit, deviceId / unit->DeviceTable.DeviceIdsPerPage)',
         '__LinkLevel2Page(unit, 0)'),
        ('page allocation failure ignored',
         '"device table page", table->PageSize, table->PageSize, &page);\n    if (status != OS_EOK) {',
         '"device table page", table->PageSize, table->PageSize, &page);\n    if (0) {'),
        ('page 4 KiB', '"device table page", table->PageSize, table->PageSize,',
         '"device table page", 0x1000, table->PageSize,'),
        ('first level entry kept in the cache',
         'ArchDataCacheClean(table->Memory.PhysicalBase + index * GITS_LEVEL1_ENTRY_SIZE, GITS_LEVEL1_ENTRY_SIZE);', ';'),
    ],
    COMMANDS: [
        ('command not cleared', 'memset(command, 0, sizeof(*command));', ';'),
        ('command number dropped', 'command->Words[0] = number & ITS_COMMAND_NUMBER_MASK;', 'command->Words[0] = 0;'),
        ('DeviceID not shifted',
         '    command->Words[0] |= (uint64_t)deviceId << ITS_COMMAND_DEVICE_ID_SHIFT;\n    command->Words[1] |= eventId',
         '    command->Words[0] |= (uint64_t)deviceId;\n    command->Words[1] |= eventId'),
        ('EventID dropped', 'command->Words[1] |= eventId & ITS_COMMAND_EVENT_ID_MASK;', ';'),
        ('MAPC number', '__StartCommand(command, ITS_COMMAND_MAPC);', '__StartCommand(command, ITS_COMMAND_MAPD);'),
        ('MAPC without Valid', '    command->Words[2] = ITS_COMMAND_VALID |\n        ((target',
         '    command->Words[2] = 0 |\n        ((target'),
        ('MAPC target not shifted', '        ((target << ITS_COMMAND_TARGET_SHIFT) & ITS_COMMAND_TARGET_MASK) |',
         '        (target & ITS_COMMAND_TARGET_MASK) |'),
        ('MAPC target not masked', '        ((target << ITS_COMMAND_TARGET_SHIFT) & ITS_COMMAND_TARGET_MASK) |',
         '        (target << ITS_COMMAND_TARGET_SHIFT) |'),
        ('MAPC collection dropped', '        (collection & ITS_COMMAND_COLLECTION_MASK);', '        0;'),
        ('MAPD number', '__StartCommand(command, ITS_COMMAND_MAPD);', '__StartCommand(command, ITS_COMMAND_MAPTI);'),
        ('MAPD DeviceID dropped',
         '    command->Words[0] |= (uint64_t)deviceId << ITS_COMMAND_DEVICE_ID_SHIFT;\n    command->Words[1] = (eventIdBits',
         '    command->Words[1] = (eventIdBits'),
        ('MAPD size not minus one', '(eventIdBits - 1) & ITS_COMMAND_ITT_SIZE_MASK',
         'eventIdBits & ITS_COMMAND_ITT_SIZE_MASK'),
        ('MAPD ITT not masked', 'ITS_COMMAND_VALID | (ittPhysical & ITS_COMMAND_ITT_ADDRESS_MASK)',
         'ITS_COMMAND_VALID | ittPhysical'),
        ('MAPD without Valid', 'ITS_COMMAND_VALID | (ittPhysical & ITS_COMMAND_ITT_ADDRESS_MASK)',
         '(ittPhysical & ITS_COMMAND_ITT_ADDRESS_MASK)'),
        ('MAPTI number', '__StartCommand(command, ITS_COMMAND_MAPTI);', '__StartCommand(command, ITS_COMMAND_INV);'),
        ('MAPTI LPI not shifted', 'command->Words[1] |= (uint64_t)lpi << ITS_COMMAND_LPI_SHIFT;',
         'command->Words[1] |= lpi;'),
        ('MAPTI collection dropped', 'command->Words[2] = collection & ITS_COMMAND_COLLECTION_MASK;',
         'command->Words[2] = 0;'),
        ('INV number', '__StartCommand(command, ITS_COMMAND_INV);', '__StartCommand(command, ITS_COMMAND_DISCARD);'),
        ('DISCARD number', '__StartCommand(command, ITS_COMMAND_DISCARD);', '__StartCommand(command, ITS_COMMAND_INV);'),
        ('SYNC number', '__StartCommand(command, ITS_COMMAND_SYNC);', '__StartCommand(command, ITS_COMMAND_INT);'),
        ('SYNC target not shifted',
         '    command->Words[2] = (target << ITS_COMMAND_TARGET_SHIFT) & ITS_COMMAND_TARGET_MASK;',
         '    command->Words[2] = target & ITS_COMMAND_TARGET_MASK;'),
        ('INT number', '__StartCommand(command, ITS_COMMAND_INT);', '__StartCommand(command, ITS_COMMAND_SYNC);'),
        # The queue.
        ('command not copied', 'memcpy(slots + offset, &commands[i], ITS_COMMAND_SIZE);', ';'),
        ('cached command not written back', 'ArchDataCacheClean(queue->PhysicalBase + offset, ITS_COMMAND_SIZE);', ';'),
        ('queue does not wrap', 'offset = (offset + ITS_COMMAND_SIZE) % ARM64_ITS_COMMAND_QUEUE_SIZE;',
         'offset = offset + ITS_COMMAND_SIZE;'),
        ('no barrier before GITS_CWRITER', '    ITS_BARRIER();\n    __ItsWrite64(unit->Registers, GITS_CWRITER, writeOffset);',
         '    __ItsWrite64(unit->Registers, GITS_CWRITER, writeOffset);'),
        ('GITS_CWRITER not moved', '    __ItsWrite64(unit->Registers, GITS_CWRITER, writeOffset);', '    ;'),
        ('counter failure ignored', '    if (status != OS_EOK) {\n        return QueueNoCounter;', '    if (0) {\n        return QueueNoCounter;'),
        ('Stalled ignored', 'if (*readOut & GITS_CREADR_STALLED) {', 'if (0) {'),
        ('queue wait without a time limit', '        if (Arm64PollExpired(&wait)) {\n            return QueueTimedOut;',
         '        if (0) {\n            return QueueTimedOut;'),
        ('queue not waited for', 'if ((*readOut & GITS_OFFSET_MASK) == writeOffset) {', 'if (1) {'),
        ('empty group accepted', 'if (count == 0 || count > ARM64_ITS_COMMAND_GROUP_LIMIT) {',
         'if (count > ARM64_ITS_COMMAND_GROUP_LIMIT) {'),
        ('large group accepted', 'if (count == 0 || count > ARM64_ITS_COMMAND_GROUP_LIMIT) {', 'if (count == 0) {'),
        ('full group refused', 'if (count == 0 || count > ARM64_ITS_COMMAND_GROUP_LIMIT) {',
         'if (count == 0 || count >= ARM64_ITS_COMMAND_GROUP_LIMIT) {'),
        ('failed unit runs commands', 'if (state != Arm64ItsUnitStarting && state != Arm64ItsUnitReady) {',
         'if (state == Arm64ItsUnitUnused) {'),
        ('bring-up cannot send', 'if (state != Arm64ItsUnitStarting && state != Arm64ItsUnitReady) {',
         'if (state != Arm64ItsUnitReady) {'),
        ('unused unit answers like a failed one', 'return state == Arm64ItsUnitFailed ? OS_EDEVFAULT : OS_ENOTSUPPORTED;',
         'return OS_EDEVFAULT;'),
        ('failed unit answers like an unused one', 'return state == Arm64ItsUnitFailed ? OS_EDEVFAULT : OS_ENOTSUPPORTED;',
         'return OS_ENOTSUPPORTED;'),
        ('queue offset not kept', '        unit->CommandOffset = writeOffset;\n', ''),
        ('unit not failed after a timeout', '    unit->State = Arm64ItsUnitFailed;\n    SpinlockReleaseIrq', '    SpinlockReleaseIrq'),
    ],
    WAIT: [
        ('time limit never reached', 'if (now - poll->Start >= poll->Frequency) {', 'if (0) {'),
        ('missing frequency accepted', '    if (!poll->Frequency) {', '    if (0) {'),
    ],
    DEVICE: [
        # Creating a device controller.
        ('uncovered DeviceID accepted', '    status = Arm64ItsCheckDeviceId(unit, deviceId);\n    if (status != OS_EOK) {\n        return status;\n    }\n\n    MutexLock',
         '    status = Arm64ItsCheckDeviceId(unit, deviceId);\n    if (0) {\n        return status;\n    }\n\n    MutexLock'),
        ('second record for a DeviceID accepted', '    if (existing != NULL) {', '    if (0) {'),
        ('DeviceID not compared', 'if (device->DeviceId == deviceId) {', 'if (1) {'),
        ('record leaked on failed registration', '        kfree(device);\n', ''),
        ('registration failure ignored', '    status = InterruptMessageControllerCreate(identity, &backend, idOut);\n    if (status != OS_EOK) {',
         '    status = InterruptMessageControllerCreate(identity, &backend, idOut);\n    if (0) {'),
        ('failed record kept in the list',
         '        kfree(device);\n        return status;',
         '        device->Link = unit->Devices;\n        unit->Devices = device;\n        return status;'),
        ('record not added to the list', '    unit->Devices = device;\n', ''),
        ('controller without its record', '    backend.Context = device;\n', ''),
        ('EventID bits not limited by the unit',
         'device->EventBits  = unit->EventIdBits < ARM64_ITS_DEVICE_EVENT_BITS ?\n        unit->EventIdBits : ARM64_ITS_DEVICE_EVENT_BITS;',
         'device->EventBits  = ARM64_ITS_DEVICE_EVENT_BITS;'),
        ('EventID bits not limited by the ITT',
         'device->EventBits  = unit->EventIdBits < ARM64_ITS_DEVICE_EVENT_BITS ?\n        unit->EventIdBits : ARM64_ITS_DEVICE_EVENT_BITS;',
         'device->EventBits  = unit->EventIdBits;'),
        ('capacity one short', 'device->EventCount = 1U << device->EventBits;', 'device->EventCount = (1U << device->EventBits) - 1;'),
        # AllocateOrdinal.
        ('ordinal past the ITT accepted', '    if (ordinal >= device->EventCount) {', '    if (ordinal > device->EventCount) {'),
        ('busy event taken again', '    if (event->State == ItsEventFree) {', '    if (event->State != ItsEventMapping) {'),
        ('busy event not refused', '    status = __TakeEvent(device, ordinal);\n    if (status != OS_EOK) {',
         '    status = __TakeEvent(device, ordinal);\n    if (0) {'),
        ('MAPD sent on every allocation', '    if (device->State == ItsDeviceMapped) {\n        return OS_EOK;', '    if (0) {\n        return OS_EOK;'),
        ('ITT allocated again after a failed MAPD', '    if (device->State == ItsDeviceNoTable) {', '    if (device->State != ItsDeviceMapped) {'),
        ('ITT allocation failure ignored', '&device->Itt);\n        if (status != OS_EOK) {', '&device->Itt);\n        if (0) {'),
        ('ITT 256 bytes', 'Arm64ItsAllocateTable(unit, "ITT", ARM64_ITS_ITT_SIZE, ARM64_ITS_ITT_SIZE, &device->Itt)',
         'Arm64ItsAllocateTable(unit, "ITT", 0x100, ARM64_ITS_ITT_SIZE, &device->Itt)'),
        ('ITT 256 byte aligned', 'Arm64ItsAllocateTable(unit, "ITT", ARM64_ITS_ITT_SIZE, ARM64_ITS_ITT_SIZE, &device->Itt)',
         'Arm64ItsAllocateTable(unit, "ITT", ARM64_ITS_ITT_SIZE, 0x100, &device->Itt)'),
        ('ITT state not kept', '        device->State = ItsDeviceTableAllocated;\n', ''),
        ('device table entry not prepared', '    status = Arm64ItsPrepareDeviceEntry(unit, device->DeviceId);\n',
         '    status = OS_EOK;\n'),
        ('device table failure ignored', '    status = Arm64ItsPrepareDeviceEntry(unit, device->DeviceId);\n    if (status != OS_EOK) {',
         '    status = Arm64ItsPrepareDeviceEntry(unit, device->DeviceId);\n    if (0) {'),
        ('MAPD with the unit EventID bits', 'Arm64ItsCommandMapd(&commands[0], device->DeviceId, device->EventBits,',
         'Arm64ItsCommandMapd(&commands[0], device->DeviceId, device->Unit->EventIdBits,'),
        ('MAPD without SYNC', '    status = Arm64ItsSendCommands(unit, commands, 2);\n    if (status != OS_EOK) {\n        ERROR("__MapDevice',
         '    status = Arm64ItsSendCommands(unit, commands, 1);\n    if (status != OS_EOK) {\n        ERROR("__MapDevice'),
        ('MAPD failure ignored', '    status = Arm64ItsSendCommands(unit, commands, 2);\n    if (status != OS_EOK) {\n        ERROR("__MapDevice',
         '    status = Arm64ItsSendCommands(unit, commands, 2);\n    if (0) {\n        ERROR("__MapDevice'),
        ('mapped state not kept', '    device->State = ItsDeviceMapped;\n', ''),
        ('mapped device not logged', '    DEBUG("GICv3 ITS device mapped:', '    TRACE("GICv3 ITS device mapped:'),
        ('event kept after a MAPD failure', '    status = __MapDevice(device);\n    if (status != OS_EOK) {\n        __SetEventState(device, ordinal, ItsEventFree, 0);',
         '    status = __MapDevice(device);\n    if (status != OS_EOK) {\n        __SetEventState(device, ordinal, ItsEventMapping, 0);'),
        ('event kept without an LPI', '    status = __TakeLpi(device, ordinal, &lpi);\n    if (status != OS_EOK) {\n        __SetEventState(device, ordinal, ItsEventFree, 0);',
         '    status = __TakeLpi(device, ordinal, &lpi);\n    if (status != OS_EOK) {\n        __SetEventState(device, ordinal, ItsEventMapping, 0);'),
        ('LPI failure ignored', '    status = Arm64GicLpiAllocate(&lpi);\n    if (status != OS_EOK) {',
         '    status = Arm64GicLpiAllocate(&lpi);\n    if (0) {'),
        ('LPI not written disabled', '    status = Arm64GicLpiSetEnabled(lpi, false);\n    if (status != OS_EOK) {\n        ERROR("__TakeLpi',
         '    status = Arm64GicLpiSetEnabled(lpi, true);\n    if (status != OS_EOK) {\n        ERROR("__TakeLpi'),
        ('MAPTI to another collection', 'lpi, ARM64_ITS_BOOT_COLLECTION);', 'lpi, 1);'),
        ('INV not sent after MAPTI', '    status = Arm64ItsSendCommands(unit, commands, 3);', '    commands[1] = commands[2];\n    status = Arm64ItsSendCommands(unit, commands, 2);'),
        ('MAPTI failure ignored', '    status = __MapEvent(device, ordinal, lpi);\n    if (status != OS_EOK) {',
         '    status = __MapEvent(device, ordinal, lpi);\n    if (0) {'),
        ('LPI freed after a MAPTI failure', '        __SetEventState(device, ordinal, ItsEventUnusable, lpi);',
         '        __SetEventState(device, ordinal, ItsEventFree, 0);\n        __FreeLpi(device, ordinal, lpi);'),
        ('MAPTI failure answers OS_EOK', '        __SetEventState(device, ordinal, ItsEventUnusable, lpi);\n        goto unlock;',
         '        __SetEventState(device, ordinal, ItsEventUnusable, lpi);\n        status = OS_EOK;\n        goto unlock;'),
        ('mapped state not set', '    __SetEventState(device, ordinal, ItsEventMapped, lpi);\n', ''),
        ('mapped event not logged', '    DEBUG("GICv3 ITS event mapped:', '    TRACE("GICv3 ITS event mapped:'),
        ('mapped event logs its EventID as the LPI', 'unit->Description->Identifier, device->DeviceId, ordinal, lpi);',
         'unit->Description->Identifier, device->DeviceId, ordinal, ordinal);'),
        ('resource LPI', '    resource->TableIndex      = lpi;', '    resource->TableIndex      = lpi + 1;'),
        ('resource token', '    resource->Token           = ordinal;', '    resource->Token           = lpi;'),
        ('resource line', '    resource->Line            = INTERRUPT_NONE;', '    resource->Line            = (int)lpi;'),
        ('doorbell is the control frame', '    uint64_t        translater = unit->Description->Base + GITS_TRANSLATER;',
         '    uint64_t        translater = unit->Description->Base;'),
        ('message data is the LPI', '    resource->Message.Data    = ordinal;', '    resource->Message.Data    = lpi;'),
        ('mutex kept', '    MutexUnlock(&g_itsDeviceMutex);\n    return status;\n}', '    return status;\n}'),
        # SetEnabled.
        ('token not checked', '    if (resource->Token >= device->EventCount) {', '    if (0) {'),
        ('unmapped event used', '    if (state != ItsEventMapped || lpi != resource->TableIndex) {',
         '    if (lpi != resource->TableIndex) {'),
        ('another LPI accepted', '    if (state != ItsEventMapped || lpi != resource->TableIndex) {',
         '    if (state != ItsEventMapped) {'),
        ('event state not changed by the check', '        event->State = next;\n', ''),
        ('wrong LPI accepted',
         '    if (state == ItsEventMapped && lpi == resource->TableIndex) {\n        event->State = next;\n    }\n'
         '    SpinlockReleaseIrq(&device->EventLock);\n\n    if (state != ItsEventMapped || lpi != resource->TableIndex) {',
         '    if (state == ItsEventMapped) {\n        event->State = next;\n    }\n'
         '    SpinlockReleaseIrq(&device->EventLock);\n\n    if (state != ItsEventMapped) {'),
        ('another LPI moves the event', '    if (state == ItsEventMapped && lpi == resource->TableIndex) {',
         '    if (state == ItsEventMapped) {'),
        ('enable taken as disable', '    if (enable) {\n        return __EnableEvent', '    if (0) {\n        return __EnableEvent'),
        ('disable taken as enable', '    if (enable) {\n        return __EnableEvent', '    if (1) {\n        return __EnableEvent'),
        ('failed unit enabled', '    if (unit->State != Arm64ItsUnitReady) {\n        ERROR("__EnableEvent', '    if (0) {\n        ERROR("__EnableEvent'),
        ('enable bit not written', '    status = Arm64GicLpiSetEnabled(lpi, true);', '    status = OS_EOK;'),
        ('enable writes the bit clear', '    status = Arm64GicLpiSetEnabled(lpi, true);', '    status = Arm64GicLpiSetEnabled(lpi, false);'),
        ('enable INV not sent', '    status = __InvalidateEvent(device, eventId);\n    if (status == OS_EOK) {',
         '    status = OS_EOK;\n    if (status == OS_EOK) {'),
        ('INV without SYNC', '    return Arm64ItsSendCommands(device->Unit, commands, 2);', '    return Arm64ItsSendCommands(device->Unit, commands, 1);'),
        ('enable INV failure answers OS_EOK', '    status = __InvalidateEvent(device, eventId);\n    if (status == OS_EOK) {',
         '    status = __InvalidateEvent(device, eventId);\n    if (1) {'),
        ('bit left set after a failed INV', '    undoStatus = Arm64GicLpiSetEnabled(lpi, false);', '    undoStatus = OS_EOK;'),
        ('disable bit not written',
         '    status = Arm64GicLpiSetEnabled(lpi, false);\n    if (status != OS_EOK) {\n        ERROR("__DisableEvent',
         '    status = OS_EOK;\n    if (status != OS_EOK) {\n        ERROR("__DisableEvent'),
        ('disable writes the bit set',
         '    status = Arm64GicLpiSetEnabled(lpi, false);\n    if (status != OS_EOK) {\n        ERROR("__DisableEvent',
         '    status = Arm64GicLpiSetEnabled(lpi, true);\n    if (status != OS_EOK) {\n        ERROR("__DisableEvent'),
        ('disable INV not sent', '    status = __InvalidateEvent(device, eventId);\n    if (status != OS_EOK) {',
         '    status = OS_EOK;\n    if (status != OS_EOK) {'),
        ('disable INV failure answers an error', '            unit->Description->Identifier, device->DeviceId, eventId, lpi, status);\n    }\n    return OS_EOK;',
         '            unit->Description->Identifier, device->DeviceId, eventId, lpi, status);\n    }\n    return status;'),
        ('disable refused on a failed unit',
         '    status = Arm64GicLpiSetEnabled(lpi, false);\n    if (status != OS_EOK) {\n        ERROR("__DisableEvent',
         '    if (unit->State != Arm64ItsUnitReady) {\n        return OS_EDEVFAULT;\n    }\n'
         '    status = Arm64GicLpiSetEnabled(lpi, false);\n    if (status != OS_EOK) {\n        ERROR("__DisableEvent'),
        # Release.
        ('release of an unmapped event', '__UseMappedEvent(device, resource, ItsEventReleasing, "__ItsRelease", &eventId);\n    if (status != OS_EOK) {',
         '__UseMappedEvent(device, resource, ItsEventReleasing, "__ItsRelease", &eventId);\n    if (0) {'),
        ('DISCARD not sent', 'Arm64ItsCommandDiscard(&commands[0], device->DeviceId, eventId);', 'Arm64ItsCommandInv(&commands[0], device->DeviceId, eventId);'),
        ('DISCARD without SYNC', '    status = Arm64ItsSendCommands(unit, commands, 2);\n    if (status != OS_EOK) {\n        __SetEventState',
         '    status = Arm64ItsSendCommands(unit, commands, 1);\n    if (status != OS_EOK) {\n        __SetEventState'),
        ('DISCARD failure frees the event', '        __SetEventState(device, eventId, ItsEventUnusable, lpi);',
         '        __SetEventState(device, eventId, ItsEventFree, 0);'),
        ('DISCARD failure frees the LPI', '        __SetEventState(device, eventId, ItsEventUnusable, lpi);',
         '        __SetEventState(device, eventId, ItsEventUnusable, lpi);\n        __FreeLpi(device, eventId, lpi);'),
        ('DISCARD failure answers an error', '            unit->Description->Identifier, device->DeviceId, eventId, lpi, status);\n        return OS_EOK;',
         '            unit->Description->Identifier, device->DeviceId, eventId, lpi, status);\n        return status;'),
        ('released event not freed', '    __SetEventState(device, eventId, ItsEventFree, 0);\n    if (!retire) {', '    if (!retire) {'),
        ('released LPI not freed', '    if (!retire) {\n        __FreeLpi(device, eventId, lpi);', '    if (0) {\n        __FreeLpi(device, eventId, lpi);'),
        ('retired LPI freed', '    if (!retire) {\n        __FreeLpi(device, eventId, lpi);', '    if (1) {\n        __FreeLpi(device, eventId, lpi);'),
        # The controller.
        ('backend says late writes arrive', '        .LateWrites = InterruptMessageLateWritesDropped',
         '        .LateWrites = InterruptMessageLateWritesArrive'),
        # The doorbell address of a device behind a started SMMU (stage I5).
        ('translated device writes the physical doorbell', '    if (device->DoorbellAddress == Arm64ItsDoorbellPhysical) {',
         '    if (1) {'),
        ('physical device asks the DMA code', '    if (device->DoorbellAddress == Arm64ItsDoorbellPhysical) {',
         '    if (0) {'),
        ('message without the register offset', '    *addressOut = deviceAddress + (translater - page);',
         '    *addressOut = deviceAddress;'),
        ('failed doorbell lookup ignored', '    if (status != OS_EOK) {\n        ERROR("__FindMessageAddress',
         '    if (0) {\n        ERROR("__FindMessageAddress'),
        ('doorbell looked up after the event is taken',
         '    status = __FindMessageAddress(device, ordinal, &address);\n    if (status != OS_EOK) {\n        goto unlock;\n    }\n\n'
         '    status = __TakeEvent(device, ordinal);\n    if (status != OS_EOK) {\n        goto unlock;\n    }\n',
         '    status = __TakeEvent(device, ordinal);\n    if (status != OS_EOK) {\n        goto unlock;\n    }\n\n'
         '    status = __FindMessageAddress(device, ordinal, &address);\n    if (status != OS_EOK) {\n        goto unlock;\n    }\n'),
        ('doorbell looked up for another function', '        device->Identity.RequesterId,\n        page,',
         '        device->Identity.RequesterId + 1,\n        page,'),
        ('doorbell page of the control frame', '    return translater & ~(uint64_t)(ARM64_ITS_DOORBELL_PAGE_SIZE - 1U);',
         '    return unit->Description->Base;'),
        ('translated doorbell for any identity',
         '    return doorbellAddress == Arm64ItsDoorbellTranslated &&\n        identity->Kind == InterruptMessageControllerKindPciFunction;',
         '    return doorbellAddress == Arm64ItsDoorbellTranslated;'),
        ('unknown doorbell address accepted',
         '    return doorbellAddress == Arm64ItsDoorbellTranslated &&\n        identity->Kind',
         '    return identity->Kind'),
        ('doorbell address check skipped', '    if (!__DoorbellAddressValid(identity, doorbellAddress)) {', '    if (0) {'),
        ('doorbell address not kept', '    device->DoorbellAddress = doorbellAddress;',
         '    device->DoorbellAddress = Arm64ItsDoorbellPhysical;'),
    ],
    PCI: [
        # Step 1: the IORT route.
        ('route of another segment', 'ArmIortResolvePciMsi(catalogue, segment, requesterId, routeOut);',
         'ArmIortResolvePciMsi(catalogue, 0, requesterId, routeOut);'),
        ('route of another function', 'ArmIortResolvePciMsi(catalogue, segment, requesterId, routeOut);',
         'ArmIortResolvePciMsi(catalogue, segment, requesterId + 1, routeOut);'),
        ('missing IORT answers its error', '              segment, requesterId, status);\n        return OS_ENOTSUPPORTED;\n    }\n\n    status = ArmIortResolvePciMsi',
         '              segment, requesterId, status);\n        return status;\n    }\n\n    status = ArmIortResolvePciMsi'),
        ('unusable route answers its error', '                segment, requesterId, status);\n        return OS_ENOTSUPPORTED;\n    }\n    return OS_EOK;\n}',
         '                segment, requesterId, status);\n        return status;\n    }\n    return OS_EOK;\n}'),
        ('no mapping answers OS_ENOENT', '        TRACE("__ResolveRoute: %u:%04x has no ITS route in the IORT", segment, requesterId);\n        return OS_ENOTSUPPORTED;',
         '        TRACE("__ResolveRoute: %u:%04x has no ITS route in the IORT", segment, requesterId);\n        return OS_ENOENT;'),
        # Step 2: the first ready unit.
        ('failed unit not skipped', '        if (status == OS_EOK) {\n            return OS_EOK;\n        }\n        TRACE("__FindReadyUnit',
         '        if (status == OS_EOK || status == OS_EDEVFAULT) {\n            return status;\n        }\n        TRACE("__FindReadyUnit'),
        ('only the first unit tried', 'for (uint32_t i = 0; i < group->ItsCount; i++) {', 'for (uint32_t i = 0; i < 1; i++) {'),
        ('last unit taken', 'status = Arm64ItsFindUnit(group->ItsIdentifiers[i], unitOut);',
         'status = Arm64ItsFindUnit(group->ItsIdentifiers[group->ItsCount - 1], unitOut);'),
        ('no ready unit answers OS_EOK', '          segment, requesterId, group->ItsCount);\n    return OS_ENOTSUPPORTED;',
         '          segment, requesterId, group->ItsCount);\n    *unitOut = &g_itsUnits[0];\n    return OS_EOK;'),
        ('unit step skipped',
         '    return __FindReadyUnit(\n        segment,\n        requesterId,\n        routeOut->ItsGroup,\n        unitOut\n    );',
         '    *unitOut = &g_itsUnits[0];\n    return OS_EOK;'),
        # Step 3: the doorbell address, physical or through the DMA domain.
        ('doorbell step skipped',
         '    status = __FindDoorbellAddress(segment, requesterId, unit, &address);\n    if (status != OS_EOK) {\n        return status;\n    }\n',
         '    address = Arm64ItsDoorbellPhysical;\n'),
        ('SMMU start not waited for', '    status = DMAIOMMUStartWait();\n    if (status != OS_EOK) {',
         '    status = OS_EOK;\n    if (status != OS_EOK) {'),
        ('SMMU wait failure ignored', '    status = DMAIOMMUStartWait();\n    if (status != OS_EOK) {',
         '    status = DMAIOMMUStartWait();\n    if (0) {'),
        ('started SMMU written physically', '    if (status == OS_ENOENT || status == OS_ENOTSUPPORTED) {',
         '    if (status == OS_ENOENT || status == OS_ENOTSUPPORTED || status == OS_EOK) {'),
        ('SMMU that is not started translated', '    if (status == OS_ENOENT || status == OS_ENOTSUPPORTED) {',
         '    if (status == OS_ENOENT) {'),
        ('SMMU lookup fault ignored', '    } else if (status != OS_EOK) {\n        ERROR("__FindDoorbellAddress',
         '    } else if (0) {\n        ERROR("__FindDoorbellAddress'),
        ('unmapped doorbell accepted', '    if (status != OS_EOK) {\n        WARNING("__FindDoorbellAddress',
         '    if (0) {\n        WARNING("__FindDoorbellAddress'),
        ('unmapped doorbell answers its error',
         '                segment, requesterId, page, unit->Description->Identifier, status);\n        return OS_ENOTSUPPORTED;',
         '                segment, requesterId, page, unit->Description->Identifier, status);\n        return status;'),
        ('doorbell mapping of another page asked',
         '        segment,\n        requesterId,\n        page,\n        &deviceAddress\n',
         '        segment,\n        requesterId,\n        page + 0x1000,\n        &deviceAddress\n'),
        ('doorbell mapping of another function asked',
         '        segment,\n        requesterId,\n        page,\n        &deviceAddress\n',
         '        segment,\n        requesterId + 1,\n        page,\n        &deviceAddress\n'),
        ('mapped doorbell written physically', '    *addressOut = Arm64ItsDoorbellTranslated;',
         '    *addressOut = Arm64ItsDoorbellPhysical;'),
        ('controller without its doorbell address',
         'Arm64ItsCreateDeviceController(unit, route.DeviceId, &identity, address, idOut);',
         'Arm64ItsCreateDeviceController(unit, route.DeviceId, &identity, Arm64ItsDoorbellPhysical, idOut);'),
        ('doorbell kind not logged', '          address == Arm64ItsDoorbellTranslated ? "translated" : "physical");',
         '          "physical");'),
        # The doorbell page.
        ('doorbell page of another unit', '    *doorbellPageOut = Arm64ItsDoorbellPage(unit);',
         '    *doorbellPageOut = Arm64ItsDoorbellPage(&g_itsUnits[0]);'),
        ('doorbell page of the control frame', '    *doorbellPageOut = Arm64ItsDoorbellPage(unit);',
         '    *doorbellPageOut = unit->Description->Base;'),
        ('doorbell page written on failure',
         '    status = __FindPciUnit(segment, requesterId, &route, &unit);\n    if (status != OS_EOK) {\n        return status;\n    }\n\n    *doorbellPageOut',
         '    status = __FindPciUnit(segment, requesterId, &route, &unit);\n    if (status != OS_EOK) {\n        *doorbellPageOut = 0;\n        return status;\n    }\n\n    *doorbellPageOut'),
        ('SMMU checked for another function', '        .Id         = requesterId,', '        .Id         = requesterId + 1,'),
        ('SMMU checked for another segment', '        .Segment    = segment,', '        .Segment    = 0,'),
        ('SMMU checked with a path', '        .PathLength = 0\n', '        .PathLength = 1\n'),
        # Step 4: the controller.
        ('DeviceID not translated', 'Arm64ItsCreateDeviceController(unit, route.DeviceId, &identity, address, idOut);',
         'Arm64ItsCreateDeviceController(unit, requesterId, &identity, address, idOut);'),
        ('identity without the segment', '        .FirmwareNode = segment,\n', '        .FirmwareNode = 0,\n'),
        ('identity of another kind', '        .Kind         = InterruptMessageControllerKindPciFunction,',
         '        .Kind         = InterruptMessageControllerKindDeviceTree,'),
        ('creation failure answers OS_EOK', '              segment, requesterId, unit->Description->Identifier, route.DeviceId, status);\n        return status;',
         '              segment, requesterId, unit->Description->Identifier, route.DeviceId, status);\n        return OS_EOK;'),
        ('created controller not logged', '    DEBUG("GICv3 ITS PCI function:', '    TRACE("GICv3 ITS PCI function:'),
        # The registration.
        ('calls not registered', '    return InterruptPciMessageRegisterOperations(&operations);', '    return OS_EOK;'),
        ('refused registration hidden', '    return InterruptPciMessageRegisterOperations(&operations);',
         '    (void)InterruptPciMessageRegisterOperations(&operations);\n    return OS_EOK;'),
    ],
    PLATFORM: [
        ('ITS never brought up', 'status = Arm64ItsInitialize();', 'status = OS_EOK;'),
        ('missing records not logged',
         '        WARNING("Arm64BoardInterruptInitialize: no GICv3 ITS can be used: %u", status);\n', ''),
    ],
}

# Mutations of the board code that need the PCI calls, for its_pci_test.c.
PCI_PLATFORM_MUTATIONS = [
    ('PCI calls never registered', '    status = Arm64ItsPciInitialize();', '    status = OS_EOK;'),
    ('PCI calls registered before the units are up',
     '    status = Arm64ItsInitialize();', '    (void)Arm64ItsPciInitialize();\n    status = Arm64ItsInitialize();'),
    ('refused registration stops the boot',
     '        WARNING("Arm64BoardInterruptInitialize: PCI functions get no ITS controllers: %u", status);\n',
     '        WARNING("Arm64BoardInterruptInitialize: PCI functions get no ITS controllers: %u", status);\n'
     '        return status;\n'),
    ('refused registration not logged',
     '        WARNING("Arm64BoardInterruptInitialize: PCI functions get no ITS controllers: %u", status);\n', ''),
]


with tempfile.TemporaryDirectory(prefix='vali-its-') as temporary:
    directory = Path(temporary)
    binary = directory / 'its_test'
    build(TEST, binary)
    run(binary, check=True, stdout=subprocess.DEVNULL)
    print('GICv3 ITS host test: PASS', flush=True)
    build(DEVICE_TEST, binary)
    run(binary, check=True, stdout=subprocess.DEVNULL)
    print('GICv3 ITS device host test: PASS', flush=True)
    build(PCI_TEST, binary, IORT_SOURCES)
    run(binary, check=True, stdout=subprocess.DEVNULL)
    print('GICv3 ITS PCI function host test: PASS', flush=True)
    if args.mutation_check:
        checks = [(path, mutations, {DEVICE: DEVICE_TEST, PCI: PCI_TEST}.get(path, TEST))
                  for path, mutations in MUTATIONS.items()]
        checks.append((PLATFORM, PCI_PLATFORM_MUTATIONS, PCI_TEST))
        for path, mutations, test in checks:
            # Each mutant is a private copy of the source. The shared file is
            # never edited. A mutant is rejected when the test stops on an
            # assertion, the same rule as testing/acpi/test_mapping_spcr.py.
            source = ROOT / path
            original = source.read_text()
            for name, old, new in mutations:
                assert original.count(old) == 1, name
                changed = original.replace(old, new)
                changed = re.sub(r'#include "([^"]+)"',
                                 lambda match: '#include "' + str(source.parent / match[1]) + '"', changed)
                mutant = directory / ('mutant-' + source.name)
                mutant.write_text(changed)
                redirected = []
                wrapper = redirect_includes(test, source, mutant, directory, redirected)
                assert len(redirected) == 1, name
                build(wrapper, binary, IORT_SOURCES if test == PCI_TEST else ())
                result = run(binary, capture_output=True, timeout=60)
                assert result.returncode == -signal.SIGABRT and b'Assertion' in result.stderr, \
                    (name, result.returncode, result.stderr[-2000:].decode(errors='replace'))
                print('Rejected', source.name, 'mutation:', name, flush=True)
