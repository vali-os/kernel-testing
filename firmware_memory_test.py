#!/usr/bin/env python3
"""Check the firmware memory system calls and the memory classifier on a POSIX
host with ASan and UBSan.

firmware_memory_test.c runs FirmwareMemoryMap and FirmwareMemoryUnmap
(kernel/api/firmware.c) with the real AArch64 classifier
(kernel/arch/aarch64/acpi/memory.c, common/device.c, common/boot-memory.c)
and with the real x86 one and its saved memory map
(kernel/arch/x86/memory/memory-map.c), against fake page tables, fake
memory maps and a fake memory space. The x86 build also runs as a 32-bit
program for i386. The same builds check FirmwareMemoryQuery, which lists the
memory map. deviceio_mapping_test.c runs the RAM check of
RegisterSystemDeviceIo (kernel/deviceio.c) with a fake classifier, and once
more with the real x86 classifier and q35 memory maps. deviceio_registry_test.c
runs the registry of kernel/deviceio.c with the real list of libds: a
destroyed registration leaves the registry at once (DestroySystemDeviceIo),
and the overlap check refuses equal, contained, containing and partly
overlapping ranges of memory and ports. firmware_query_test.c
checks the RSDP address and FADT values of FirmwareQuery, and the table
instance of FirmwareLocate (kernel/firmware/firmware.c). firmware_sleep_values_test.c
runs FirmwareSleepValuesSet (kernel/api/firmware.c) with the kernel's store of
the S5 values (kernel/firmware/acpi/sleep.c).

Set CC to the compiler. --mutation-check builds changed copies of the sources
and fails if a test does not catch each change.
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'testing'))
import arm64_modules
import x86_modules

FIRMWARE = 'kernel/api/firmware.c'
ARM64_CLASSIFIER = arm64_modules.source('memory', 'firmware-memory.c')
ARM64_DEVICE = arm64_modules.source('memory', 'device.c')
ARM64_BOOT_MEMORY = arm64_modules.source('memory', 'boot-memory.c')
X86_CLASSIFIER = 'kernel/arch/x86/memory/memory-map.c'
DEVICEIO = 'kernel/deviceio.c'
QUERY = 'kernel/firmware/firmware.c'
ACPI_PATH = 'kernel/firmware/paths.c'
SLEEP = 'kernel/firmware/acpi/sleep.c'

FLAGS = [os.environ.get('CC', 'clang'), '-std=c11', '-DVALI', '-fms-extensions', '-fasm-blocks',
         '-DKERNELAPI=', '-DKERNELABI=', '-DSERVICEAPI=static inline', '-DSERVICEABI=',
         '-DLIBC_KERNEL', '-D__LIBDS_KERNEL__', '-DPRIuIN="zu"', '-DPRIiIN="zi"', '-DPRIxIN="zx"',
         '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-unused-variable',
         '-Wno-unused-parameter', '-Wno-unused-but-set-variable', '-Wno-unused-but-set-global',
         '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-ffunction-sections',
         '-fdata-sections', '-Wl,--gc-sections', '-g']
for directory in ['testing/include', 'kernel/include', 'librt/libos/include', 'librt/libacpi/source/include',
                  'librt/libfdt/include']:
    FLAGS += ['-I' + str(ROOT / directory)]
FLAGS += arm64_modules.include_flags() + x86_modules.include_flags('memory')
for directory in ['librt/libds/include', 'librt/libddk/system/include', 'boot/include']:
    FLAGS += ['-isystem', str(ROOT / directory)]

# The flags and sources of each build. The first source is the test.
ARM64 = ['-DTEST_ARM64', '-U__amd64__', '-D__aarch64__']
CASES = {
    'firmware-arm64': (ARM64, ['testing/firmware_memory_test.c', FIRMWARE, ARM64_CLASSIFIER,
                               ARM64_DEVICE, ARM64_BOOT_MEMORY, ACPI_PATH]),
    'firmware-x86': ([], ['testing/firmware_memory_test.c', FIRMWARE, X86_CLASSIFIER, ACPI_PATH]),
    # i386: 32-bit addresses, with memory map entries above 4 GiB.
    'firmware-i386': (['-m32'], ['testing/firmware_memory_test.c', FIRMWARE, X86_CLASSIFIER, ACPI_PATH]),
    'firmware-query': (['-D__OSCONFIG_ACPI_SUPPORT'], ['testing/firmware_query_test.c', QUERY]),
    'firmware-sleep': (['-D__OSCONFIG_ACPI_SUPPORT'], ['testing/firmware_sleep_values_test.c', FIRMWARE, SLEEP]),
}

# The device I/O test includes kernel/deviceio.c itself, with its own flags
# (testing/interrupt_registration_test.sh). The deviceio-x86 build also
# includes the x86 classifier, and registers the q35 ranges through it.
DEVICEIO_FLAGS = [os.environ.get('CC', 'clang'), '-std=c11', '-fms-extensions', '-DKERNELAPI=', '-DKERNELABI=',
                  '-DSERVICEAPI=', '-DSERVICEABI=', '-D__time64_t=int64_t', '-DNDEBUG',
                  '-Wno-macro-redefined', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
                  '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g']
for directory in ['kernel/include', 'boot/include', 'librt/libc/include', 'librt/libos/include',
                  'librt/libddk/system/include', 'librt/libds/include', 'librt/libgracht/include',
                  'librt/libacpi/source/include']:
    DEVICEIO_FLAGS += ['-I' + str(ROOT / directory)]

# Each mutation puts a plausible mistake into one source and must make the
# test of the named build fail: (build, source, text, replacement, reason).
MUTATIONS = [
    # FirmwareMemoryQuery.
    ('firmware-arm64', FIRMWARE, '    if (userRange == NULL || userEntry == NULL) {', '    if (userRange == NULL) {',
     'a missing entry pointer is not refused'),
    ('firmware-arm64', FIRMWARE, 'CapabilityVerify(CAPABILITY_FIRMWARE_ACCESS);\n    if (status != OS_EOK) {\n        return status;\n    }\n\n    // The range is copied',
     'OS_EOK;\n    if (status != OS_EOK) {\n        return status;\n    }\n\n    // The range is copied',
     'a caller without the capability gets the memory map'),
    ('firmware-x86', FIRMWARE, '    if (range.Length == 0 || range.Length - 1 > UINT64_MAX - range.Base) {',
     '    if (range.Length - 1 > UINT64_MAX - range.Base) {', 'an empty range is searched'),
    ('firmware-x86', FIRMWARE, '    if (range.Length == 0 || range.Length - 1 > UINT64_MAX - range.Base) {',
     '    if (range.Length == 0) {', 'a wrapping range is searched'),
    ('firmware-x86', FIRMWARE, '    if (range.Length == 0 || range.Length - 1 > UINT64_MAX - range.Base) {',
     '    if (range.Length == 0 || range.Length > UINT64_MAX - range.Base) {', 'a range up to the last address is refused'),
    ('firmware-x86', FIRMWARE, 'ArchFirmwareFindMemoryEntry(range.Base, range.Base + range.Length - 1, &entry);',
     'ArchFirmwareFindMemoryEntry(userRange->Base, userRange->Base + userRange->Length - 1, &entry);',
     'the range of the caller is read again after the check'),
    ('firmware-x86', FIRMWARE, 'range.Length == 0 || range.Length - 1 > UINT64_MAX - range.Base',
     'userRange->Length == 0 || userRange->Length - 1 > UINT64_MAX - userRange->Base',
     'the range of the caller is checked in place of the copy'),
    ('firmware-x86', FIRMWARE, '    result.Base = entry.Base;', '    userEntry->Base = result.Base = entry.Base;',
     'the entry is written to the caller without the checked copy'),
    ('firmware-x86', FIRMWARE, 'range.Base + range.Length - 1, &entry);', 'range.Base + range.Length, &entry);',
     'one byte too many is searched'),
    ('firmware-x86', FIRMWARE, '    result.Length = entry.Last - entry.Base + 1;', '    result.Length = entry.Last - entry.Base;',
     'the entry is one byte short'),
    ('firmware-x86', FIRMWARE, '            return OSFIRMWAREMEMORYENTRY_RESERVED;', '            return OSFIRMWAREMEMORYENTRY_RAM;',
     'Reserved is reported as RAM'),
    ('firmware-x86', FIRMWARE, '            return OSFIRMWAREMEMORYENTRY_FIRMWARE;', '            return OSFIRMWAREMEMORYENTRY_RESERVED;',
     'ACPI is reported as Reserved'),
    ('firmware-x86', FIRMWARE, '            return OSFIRMWAREMEMORYENTRY_RAM;', '            return OSFIRMWAREMEMORYENTRY_RESERVED;',
     'an unknown type is reported as Reserved'),
    ('firmware-x86', FIRMWARE, '    return MemorySpaceCopyToUser(userEntry, &result, sizeof(OSFirmwareMemoryEntry_t));',
     '    (void)MemorySpaceCopyToUser(userEntry, &result, sizeof(OSFirmwareMemoryEntry_t));\n    return OS_EOK;',
     'a failed copy of the entry is not reported'),
    ('firmware-x86', X86_CLASSIFIER, '    if (g_savedMapState == __MemoryMapNotSaved) {\n        return OS_ENOTSUPPORTED;\n    }\n',
     '', 'x86: a missing map reads as incomplete'),
    ('firmware-x86', X86_CLASSIFIER, '    if (g_savedMapState != __MemoryMapSaved) {\n        return OS_EINCOMPLETE;\n    }\n',
     '', 'x86: an incomplete map is answered from'),
    ('firmware-x86', X86_CLASSIFIER, '    if (g_savedMapState != __MemoryMapSaved) {\n        return OS_EINCOMPLETE;',
     '    if (g_savedMapState == __MemoryMapPartial) {\n        return OS_EINCOMPLETE;', 'x86: dropped Reserved entries are not reported'),
    ('firmware-x86', X86_CLASSIFIER, '    if (g_savedMapState != __MemoryMapSaved) {\n        return OS_EINCOMPLETE;',
     '    if (g_savedMapState == __MemoryMapReservedMissing) {\n        return OS_EINCOMPLETE;', 'x86: dropped RAM entries are not reported'),
    ('firmware-x86', X86_CLASSIFIER, '        if (found == NULL || entryBase < foundBase) {', '        if (found == NULL) {',
     'x86: the first entry of the table is taken for the lowest'),
    ('firmware-x86', X86_CLASSIFIER, '        if (entryLast < base || entryBase > last) {', '        if (entryLast <= base || entryBase > last) {',
     'x86: an entry that ends at the start of the range is missed'),
    ('firmware-x86', X86_CLASSIFIER, '        if (entryLast < base || entryBase > last) {', '        if (entryLast < base || entryBase >= last) {',
     'x86: an entry that starts at the end of the range is missed'),
    ('firmware-x86', X86_CLASSIFIER, '        entryBase = entryBase < base ? base : entryBase;\n', '', 'x86: the start is not cut'),
    ('firmware-x86', X86_CLASSIFIER, '        entryLast = entryLast > last ? last : entryLast;\n', '', 'x86: the end is not cut'),
    ('firmware-arm64', ARM64_CLASSIFIER, '        if (status == OS_ENOENT) {\n            return OS_ENOTSUPPORTED;\n        }\n', '',
     'arm64: a missing map reads as a range without entries'),
    ('firmware-arm64', ARM64_CLASSIFIER, 'last == UINT64_MAX ? last : last + 1;', 'last + 1;', 'arm64: the end wraps to 0'),
    ('firmware-arm64', ARM64_CLASSIFIER, 'last == UINT64_MAX ? last : last + 1;', 'last;', 'arm64: the last byte is not searched'),
    ('firmware-arm64', ARM64_CLASSIFIER, '            entryOut->Last = range.End - 1;', '            entryOut->Last = range.End;',
     'arm64: the entry is one byte too long'),
    ('firmware-arm64', ARM64_CLASSIFIER, '        if (range.Listing == Arm64BootMemoryVisibilityMemoryMap) {', '        if (1) {',
     'arm64: a gap is reported as an entry'),
    # FirmwareSleepValuesSet.
    ('firmware-sleep', FIRMWARE, 'CapabilityVerify(CAPABILITY_FIRMWARE_ACCESS);\n    if (status != OS_EOK) {\n        return status;\n    }\n\n#ifdef __OSCONFIG_ACPI_SUPPORT\n    // Only S5',
     'CapabilityVerify(CAPABILITY_FIRMWARE_ACCESS);\n    if (0) {\n        return status;\n    }\n\n#ifdef __OSCONFIG_ACPI_SUPPORT\n    // Only S5',
     'sleep values are taken without the capability'),
    ('firmware-sleep', FIRMWARE, '    status = AcpiSleepValuesSet(sleepState, sleepTypeA, sleepTypeB);',
     '    status = OS_EOK;', 'sleep values are not stored'),
    ('firmware-sleep', FIRMWARE, '        WARNING("FirmwareSleepValuesSet: the S5 values are set already, SLP_TYPa 0x%x, SLP_TYPb 0x%x are ignored",\n                sleepTypeA, sleepTypeB);\n        return status;',
     '        WARNING("FirmwareSleepValuesSet: the S5 values are set already, SLP_TYPa 0x%x, SLP_TYPb 0x%x are ignored",\n                sleepTypeA, sleepTypeB);\n        return OS_EOK;',
     'a second call is answered as stored'),
    ('firmware-sleep', FIRMWARE, '              sleepState, sleepTypeA, sleepTypeB, status);\n        return status;',
     '              sleepState, sleepTypeA, sleepTypeB, status);\n        return OS_EOK;',
     'refused sleep values are answered as stored'),
    ('firmware-sleep', SLEEP, '    if (sleepState != ACPI_STATE_S5 || sleepTypeA > ACPI_SLEEP_TYPE_MAX || sleepTypeB > ACPI_SLEEP_TYPE_MAX) {',
     '    if (sleepTypeA > ACPI_SLEEP_TYPE_MAX || sleepTypeB > ACPI_SLEEP_TYPE_MAX) {', 'other sleep states are taken'),
    # FirmwareDmaQuery.
    ('firmware-arm64', FIRMWARE, '    if (userQuery == NULL || userRoute == NULL) {', '    if (userQuery == NULL) {',
     'a missing route pointer is not refused'),
    ('firmware-arm64', FIRMWARE, 'CapabilityVerify(CAPABILITY_FIRMWARE_ACCESS);\n    if (status != OS_EOK) {\n        return status;\n    }\n\n    // The request is copied once',
     'OS_EOK;\n    if (status != OS_EOK) {\n        return status;\n    }\n\n    // The request is copied once',
     'a caller without the capability gets DMA facts'),
    ('firmware-arm64', FIRMWARE, '        if (query->Segment > UINT16_MAX) {', '        if (0) {',
     'a segment above 16 bits is accepted'),
    ('firmware-arm64', FIRMWARE, '    if (query->Kind != OSFIRMWAREDMA_ACPI_PATH || query->Segment != 0) {',
     '    if (query->Kind != OSFIRMWAREDMA_ACPI_PATH) {', 'a path query with a segment is accepted'),
    ('firmware-arm64', FIRMWARE, '    status = AcpiPathNormalize(query->Path, sizeof(query->Path), pathOut, ACPI_PATH_NORMALIZED_MAX);',
     '    status = OS_EOK; __builtin_memcpy(pathOut, query->Path, sizeof(query->Path));', 'the path is not padded or checked'),
    ('firmware-arm64', FIRMWARE, '    if (query.Kind == OSFIRMWAREDMA_ACPI_PATH) {\n        status = ArchIommuResolveAcpiDevice(&path[0], &route);',
     '    if (query.Kind == OSFIRMWAREDMA_ACPI_PATH) {\n        status = ArchIommuResolveAcpiDevice(query.Path, &route);',
     'the hook gets the caller\'s spelling'),
    ('firmware-arm64', FIRMWARE, '    return MemorySpaceCopyToUser(userRoute, &route, sizeof(OSFirmwareDmaRoute_t));',
     '    (void)MemorySpaceCopyToUser(userRoute, &route, sizeof(OSFirmwareDmaRoute_t));\n    return OS_EOK;',
     'a failed copy of the route is not reported'),
    ('firmware-arm64', FIRMWARE, '        ERROR("FirmwareDmaQuery: answering a query of kind %u failed: %u", query.Kind, status);\n        return status;',
     '        ERROR("FirmwareDmaQuery: answering a query of kind %u failed: %u", query.Kind, status);',
     'a failing hook is not reported'),
    # The call.
    ('firmware-arm64', FIRMWARE, '    if (userRequest == NULL || userMapping == NULL) {',
     '    if (userRequest == NULL) {', 'a missing output pointer is not refused'),
    ('firmware-arm64', FIRMWARE, 'CapabilityVerify(CAPABILITY_FIRMWARE_ACCESS);\n    if (status != OS_EOK) {\n        return status;\n    }\n\n    // Copy',
     'OS_EOK;\n    if (status != OS_EOK) {\n        return status;\n    }\n\n    // Copy',
     'a caller without the capability gets a mapping'),
    ('firmware-arm64', FIRMWARE, '    if (classification.Class == FirmwareMemoryClassKernelRam) {',
     '    if (0) {', 'RAM of the kernel is mapped'),
    ('firmware-arm64', FIRMWARE, '    if (classification.Class == FirmwareMemoryClassKernelRam) {',
     '    if (classification.Class != FirmwareMemoryClassDevice) {', 'firmware RAM is refused'),
    ('firmware-arm64', FIRMWARE, '        __WarnRefused(physical, length, status, &classification);\n        return OS_EPERMISSIONS;',
     '        return OS_EPERMISSIONS;', 'a refused kernel RAM range is not logged'),
    ('firmware-arm64', FIRMWARE, '        __WarnRefused(physical, length, status, &classification);\n        return status;',
     '        return status;', 'a range the classifier refuses is not logged'),
    ('firmware-arm64', FIRMWARE, '    if (status != OS_EOK) {\n        __WarnRefused', '    if (0) {\n        __WarnRefused',
     'a range the classifier refuses is mapped'),
    ('firmware-arm64', FIRMWARE, '| MAPPING_PERSISTENT | classification.MappingFlags,',
     '| MAPPING_PERSISTENT,', 'the memory type of the classifier is dropped'),
    ('firmware-arm64', FIRMWARE, '            .Flags = MAPPING_COMMIT | MAPPING_USERSPACE | MAPPING_PERSISTENT',
     '            .Flags = MAPPING_COMMIT | MAPPING_USERSPACE', 'unmapping would free firmware pages'),
    ('firmware-arm64', FIRMWARE, '    if (mappingFlags & MAPPING_DEVICE) {', '    if (0) {',
     'Device memory is reported as Normal memory'),
    ('firmware-x86', FIRMWARE, '    if (mappingFlags & MAPPING_NOCACHE) {', '    if (0) {',
     'uncached memory is reported as cached'),
    ('firmware-arm64', FIRMWARE, '    mappingOut->Address = (void*)(address + offset);',
     '    mappingOut->Address = (void*)address;', 'the page offset is lost'),
    ('firmware-arm64', FIRMWARE, '    if (length == 0 || physical > (paddr_t)-1', '    if (physical > (paddr_t)-1',
     'an empty range is accepted'),
    ('firmware-arm64', FIRMWARE, ' || length - 1 > (paddr_t)-1 - physical) {', ') {',
     'a wrapping range is accepted'),
    ('firmware-arm64', FIRMWARE, '    if (length > SIZE_MAX - offset - (pageSize - 1)) {\n        return OS_EINVALPARAMS;',
     '    if (0) {\n        return OS_EINVALPARAMS;', 'the page rounding may overflow'),
    ('firmware-arm64', FIRMWARE, '    if (mappedLength / pageSize > INT_MAX) {', '    if (0) {',
     'more pages than the page walkers count'),
    ('firmware-arm64', FIRMWARE, '        offset = (uintptr_t)mapping.Address % pageSize;\n        unmapStatus = MemorySpaceUnmap(',
     '        offset = (uintptr_t)mapping.Address % pageSize;\n        unmapStatus = OS_EOK;\n        (void)MemorySpaceUnmap(',
     'a failed unmap after a failed copy is not logged'),
    ('firmware-arm64', FIRMWARE, '        if (unmapStatus != OS_EOK) {', '        if (0) {',
     'a failed unmap after a failed copy is not logged'),
    ('firmware-arm64', FIRMWARE, '    status = MemorySpaceCopyToUser(userMapping, &mapping, sizeof(OSFirmwareMemoryMapping_t));\n    if (status != OS_EOK) {',
     '    status = MemorySpaceCopyToUser(userMapping, &mapping, sizeof(OSFirmwareMemoryMapping_t));\n    if (0) {',
     'a mapping the caller never learns about stays'),
    ('firmware-arm64', FIRMWARE, '        ERROR("FirmwareMemoryMap: mapping 0x%llx (0x%llx bytes) failed: %u",\n',
     '        TRACE("FirmwareMemoryMap: mapping 0x%llx (0x%llx bytes) failed: %u",\n', 'a failed mapping is not logged'),
    ('firmware-arm64', FIRMWARE, '    DEBUG("FirmwareMemoryMap: 0x%llx (0x%llx bytes) is %s, mapped at 0x%llx",\n',
     '    TRACE("FirmwareMemoryMap: 0x%llx (0x%llx bytes) is %s, mapped at 0x%llx",\n',
     'a mapping of device registers is not logged'),
    ('firmware-arm64', FIRMWARE, '        TRACE("FirmwareMemoryMap: 0x%llx (0x%llx bytes) is %s, mapped at 0x%llx",\n',
     '        DEBUG("FirmwareMemoryMap: 0x%llx (0x%llx bytes) is %s, mapped at 0x%llx",\n',
     'every mapping of firmware RAM fills the debug log'),
    ('firmware-x86', FIRMWARE, '        TRACE("FirmwareMemoryMap: 0x%llx (0x%llx bytes) is %s, mapped at 0x%llx",\n',
     '        DEBUG("FirmwareMemoryMap: 0x%llx (0x%llx bytes) is %s, mapped at 0x%llx",\n',
     'every mapping of firmware RAM fills the debug log'),
    # Unmap.
    ('firmware-arm64', FIRMWARE, '    if (!MemorySpaceIsUserRange(userAddress - offset, mappedLength)) {', '    if (0) {',
     'kernel addresses can be unmapped'),
    ('firmware-arm64', FIRMWARE, '        if ((attributes & (MAPPING_COMMIT | MAPPING_USERSPACE | MAPPING_PERSISTENT)) !=',
     '        if ((attributes & (MAPPING_COMMIT | MAPPING_USERSPACE)) !=', 'heap pages can be unmapped and freed'),
    ('firmware-arm64', FIRMWARE, '    if (address == NULL || length == 0 || length > SIZE_MAX', '    if (address == NULL || length > SIZE_MAX',
     'an empty unmap is accepted'),
    ('firmware-arm64', FIRMWARE, '    status = MemorySpaceUnmap(GetCurrentMemorySpace(), userAddress - offset, mappedLength);',
     '    status = MemorySpaceUnmap(GetCurrentMemorySpace(), userAddress, length);', 'the page start is not unmapped'),
    ('firmware-arm64', FIRMWARE, 'CapabilityVerify(CAPABILITY_FIRMWARE_ACCESS);\n    if (status != OS_EOK) {\n        return status;\n    }\n\n    // Only',
     'OS_EOK;\n    if (status != OS_EOK) {\n        return status;\n    }\n\n    // Only', 'a caller without the capability can unmap'),
    # The AArch64 classifier: firmware RAM and kernel RAM.
    ('firmware-arm64', ARM64_CLASSIFIER, '(range.Type != VBootMemoryType_ACPI && range.Type != VBootMemoryType_NVS)',
     '(range.Type != VBootMemoryType_ACPI)', 'NVS is kernel RAM'),
    ('firmware-arm64', ARM64_CLASSIFIER, '(range.Type != VBootMemoryType_ACPI && range.Type != VBootMemoryType_NVS)',
     '(range.Type == VBootMemoryType_Available)', 'loader RAM with the kernel in it is firmware RAM'),
    # The Listing test in __ClassifyRam has no mutation here: the lookup
    # reports an unlisted piece as Reserved, which the type test already
    # counts as kernel RAM. The Listing test keeps that from depending on a
    # field that means nothing for an unlisted piece.
    ('firmware-arm64', ARM64_CLASSIFIER, '            classificationOut->Class   = FirmwareMemoryClassKernelRam;\n            classificationOut->Listing = FirmwareMemoryVisibilityNone;',
     '            classificationOut->Class   = FirmwareMemoryClassFirmwareRam;\n            classificationOut->Listing = FirmwareMemoryVisibilityNone;',
     'RAM is firmware RAM before the map is saved'),
    ('firmware-arm64', ARM64_CLASSIFIER, '            classificationOut->Class = FirmwareMemoryClassKernelRam;\n            __DescribeRange(&range, classificationOut);\n            return;',
     '            classificationOut->Class = FirmwareMemoryClassKernelRam;\n            return;',
     'the kernel RAM piece is not reported'),
    ('firmware-arm64', ARM64_CLASSIFIER, '        case __RangeCachedNormal:\n            classificationOut->Class = FirmwareMemoryClassFirmwareRam;',
     '        case __RangeCachedNormal:\n            classificationOut->Class = FirmwareMemoryClassDevice;',
     'Reserved write-back RAM counts as registers'),
    ('firmware-arm64', ARM64_CLASSIFIER, '        case __RangeUncachedNormal:\n            classificationOut->Class = FirmwareMemoryClassFirmwareRam;',
     '        case __RangeUncachedNormal:\n            classificationOut->Class = FirmwareMemoryClassDevice;',
     'Reserved write-combining RAM counts as registers'),
    ('firmware-arm64', ARM64_CLASSIFIER, '            classificationOut->Class = FirmwareMemoryClassDevice;\n            classificationOut->MappingFlags = MAPPING_DEVICE',
     '            classificationOut->Class = FirmwareMemoryClassFirmwareRam;\n            classificationOut->MappingFlags = MAPPING_DEVICE',
     'registers count as firmware RAM'),
    ('firmware-arm64', ARM64_CLASSIFIER, '            __WarnRefused(physical, length, &range, "has another memory type");\n            __DescribeRange(&range, classificationOut);',
     '            __WarnRefused(physical, length, &range, "has another memory type");',
     'the piece of another memory type is not reported'),
    ('firmware-arm64', ARM64_CLASSIFIER, '            __WarnRefused(physical, length, &range, "can\'t be mapped");\n            __DescribeRange(&range, classificationOut);',
     '            __WarnRefused(physical, length, &range, "can\'t be mapped");',
     'the refused piece is not reported'),
    ('firmware-arm64', ARM64_CLASSIFIER, '    classificationOut->Listing         = FirmwareMemoryVisibilityMemoryMap;',
     '    classificationOut->Listing         = FirmwareMemoryVisibilityNone;', 'a listed entry is not reported'),
    ('firmware-arm64', ARM64_CLASSIFIER, '    classificationOut->EntryType       = (unsigned int)range->Type;',
     '    classificationOut->EntryType       = 0;', 'the entry type is lost'),
    ('firmware-arm64', ARM64_CLASSIFIER, '    classificationOut->EntryAddress    = range->Start;',
     '    classificationOut->EntryAddress    = 0;', 'the entry address is lost'),
    # The x86 copy of the memory map: checks of the descriptor.
    ('firmware-x86', X86_CLASSIFIER, '(boot->Memory.EntrySize != 0 && boot->Memory.EntrySize != sizeof(struct VBootMemoryEntry))',
     '(boot->Memory.EntrySize != sizeof(struct VBootMemoryEntry))', 'the BIOS map, with entry size 0, is refused'),
    ('firmware-x86', X86_CLASSIFIER, '(boot->Memory.EntrySize != 0 && boot->Memory.EntrySize != sizeof(struct VBootMemoryEntry))',
     '(0)', 'a map with another entry size is read'),
    ('firmware-x86', X86_CLASSIFIER, ' || boot->Memory.NumberOfEntries == 0 ||', ' ||', 'an empty map is saved'),
    ('firmware-x86', X86_CLASSIFIER, ' || boot->Memory.Entries == 0 ||', ' ||', 'a map without entries is read'),
    ('firmware-x86', X86_CLASSIFIER, '        ERROR("X86MemoryMapSave: the memory map from the loader can\'t be read");',
     '        TRACE("X86MemoryMapSave: the memory map from the loader can\'t be read");', 'a refused map is not logged'),
    # The copy: count and bounds.
    ('firmware-x86', X86_CLASSIFIER, '    g_savedEntryCount = 0;\n', '', 'a second save adds to the first'),
    ('firmware-x86', X86_CLASSIFIER, '    if (g_savedEntryCount == X86_MEMORY_MAP_CAPACITY) {',
     '    if (g_savedEntryCount > X86_MEMORY_MAP_CAPACITY) {', 'the copy writes past the table'),
    ('firmware-x86', X86_CLASSIFIER, '    if (g_savedEntryCount == X86_MEMORY_MAP_CAPACITY) {',
     '    if (g_savedEntryCount + 1 >= X86_MEMORY_MAP_CAPACITY) {', 'the last slot of the table is not used'),
    ('firmware-x86', X86_CLASSIFIER, '    g_savedEntries[g_savedEntryCount++] = *entry;',
     '    g_savedEntries[g_savedEntryCount] = *entry;', 'every entry overwrites the previous one'),
    ('firmware-x86', X86_CLASSIFIER, 'if (entries[i].Length == 0 || entries[i].Type == VBootMemoryType_Reserved) {',
     'if (entries[i].Type == VBootMemoryType_Reserved) {', 'empty entries take room'),
    ('firmware-x86', X86_CLASSIFIER, 'if (entries[i].Length == 0 || entries[i].Type != VBootMemoryType_Reserved) {',
     'if (entries[i].Type != VBootMemoryType_Reserved) {', 'empty Reserved entries take room'),
    ('firmware-x86', X86_CLASSIFIER, 'if (entries[i].Length == 0 || entries[i].Type == VBootMemoryType_Reserved) {',
     'if (entries[i].Length == 0) {', 'Reserved entries take the room of RAM entries'),
    ('firmware-x86', X86_CLASSIFIER, 'if (entries[i].Length == 0 || entries[i].Type != VBootMemoryType_Reserved) {',
     'if (1) {', 'Reserved entries are not kept'),
    # The overflow behaviour.
    ('firmware-x86', X86_CLASSIFIER, '            droppedRam++;\n', '', 'a RAM entry that does not fit is ignored'),
    ('firmware-x86', X86_CLASSIFIER, '            droppedReserved++;\n', '', 'a Reserved entry that does not fit is not logged'),
    ('firmware-x86', X86_CLASSIFIER, '        g_savedMapState = __MemoryMapPartial;',
     '        g_savedMapState = __MemoryMapSaved;', 'a partial map is trusted'),
    ('firmware-x86', X86_CLASSIFIER, '        ERROR("X86MemoryMapSave: %u entries that are not Reserved did not fit',
     '        TRACE("X86MemoryMapSave: %u entries that are not Reserved did not fit', 'a partial map is not logged'),
    ('firmware-x86', X86_CLASSIFIER, '        WARNING("X86MemoryMapSave: %u Reserved entries did not fit',
     '        TRACE("X86MemoryMapSave: %u Reserved entries did not fit', 'left out Reserved entries are not logged'),
    ('firmware-x86', X86_CLASSIFIER, '    DEBUG("X86MemoryMapSave: kept %u of %u memory map entries"',
     '    TRACE("X86MemoryMapSave: kept %u of %u memory map entries"', 'the saved map is not logged'),
    ('firmware-x86', X86_CLASSIFIER, '        if (g_savedMapState == __MemoryMapPartial) {', '        if (0) {',
     'a gap in a partial map counts as registers'),
    # Page 0 is firmware RAM, and only page 0.
    ('firmware-x86', X86_CLASSIFIER, '    if (range->Start < X86_FIRMWARE_PAGE_END) {\n        return FirmwareMemoryClassFirmwareRam;',
     '    if (0) {\n        return FirmwareMemoryClassFirmwareRam;', 'page 0 is kernel RAM'),
    ('firmware-x86', X86_CLASSIFIER, '    if (range->Start < X86_FIRMWARE_PAGE_END) {\n        return FirmwareMemoryClassFirmwareRam;',
     '    if (range->Start <= X86_FIRMWARE_PAGE_END) {\n        return FirmwareMemoryClassFirmwareRam;',
     'page 1 is firmware RAM'),
    ('firmware-x86', X86_CLASSIFIER, '        X86_FIRMWARE_PAGE_END, __VGA_WINDOW_START,', '        __VGA_WINDOW_START,',
     'a range over page 0 and page 1 is judged by page 0'),
    # The x86 classifier: flags, the state before the save, mixed ranges.
    ('firmware-x86', X86_CLASSIFIER, '    classificationOut->MappingFlags = MAPPING_NOCACHE;',
     '    classificationOut->MappingFlags = 0;', 'x86 maps firmware memory cached'),
    ('firmware-x86', X86_CLASSIFIER, '    if (g_savedMapState == __MemoryMapNotSaved || end <= physical) {',
     '    if (end <= physical) {', 'ranges are judged before the map is saved'),
    ('firmware-x86', X86_CLASSIFIER, '    if (g_savedMapState == __MemoryMapNotSaved || end <= physical) {',
     '    if (g_savedMapState == __MemoryMapNotSaved) {', 'a range that ends at the top is judged'),
    ('firmware-x86', X86_CLASSIFIER, '        classificationOut->Class = FirmwareMemoryClassKernelRam;\n        __DescribeRange(NULL',
     '        classificationOut->Class = FirmwareMemoryClassDevice;\n        __DescribeRange(NULL',
     'ranges are registers before the map is saved'),
    ('firmware-x86', X86_CLASSIFIER, '        __DescribeRange(NULL, classificationOut);\n        return OS_EOK;',
     '        return OS_EOK;', 'no entry fields before the map is saved'),
    ('firmware-x86', X86_CLASSIFIER, '        if (current == physical || __ClassRank(rangeClass) > __ClassRank(classificationOut->Class)) {',
     '        if (current == physical) {', 'a later piece of kernel RAM is ignored'),
    ('firmware-x86', X86_CLASSIFIER, '        if (current == physical || __ClassRank(rangeClass) > __ClassRank(classificationOut->Class)) {',
     '        if (current == physical || __ClassRank(rangeClass) >= __ClassRank(classificationOut->Class)) {',
     'a later piece of the same class is reported'),
    ('firmware-x86', X86_CLASSIFIER, '            classificationOut->Class = rangeClass;\n            __DescribeRange(&range, classificationOut);',
     '            classificationOut->Class = rangeClass;', 'the deciding piece is not reported'),
    ('firmware-x86', X86_CLASSIFIER, '        case FirmwareMemoryClassFirmwareRam:\n            return 1;',
     '        case FirmwareMemoryClassFirmwareRam:\n            return 0;', 'firmware RAM next to registers counts as registers'),
    ('firmware-x86', X86_CLASSIFIER, '        case FirmwareMemoryClassKernelRam:\n            return 2;',
     '        case FirmwareMemoryClassKernelRam:\n            return 1;', 'kernel RAM next to firmware RAM counts as firmware RAM'),
    # The x86 classifier: the class of each type.
    ('firmware-x86', X86_CLASSIFIER, '        case VBootMemoryType_ACPI:\n        case VBootMemoryType_NVS:\n            return FirmwareMemoryClassFirmwareRam;\n',
     '        case VBootMemoryType_ACPI:\n            return FirmwareMemoryClassFirmwareRam;\n        case VBootMemoryType_NVS:\n',
     'NVS is kernel RAM'),
    ('firmware-x86', X86_CLASSIFIER, '        case VBootMemoryType_ACPI:\n        case VBootMemoryType_NVS:\n            return FirmwareMemoryClassFirmwareRam;\n',
     '        case VBootMemoryType_NVS:\n            return FirmwareMemoryClassFirmwareRam;\n        case VBootMemoryType_ACPI:\n',
     'ACPI tables are kernel RAM'),
    ('firmware-x86', X86_CLASSIFIER, '        case VBootMemoryType_DevicePool:\n            return FirmwareMemoryClassKernelRam;',
     '        case VBootMemoryType_DevicePool:\n            return FirmwareMemoryClassFirmwareRam;', 'RAM of the kernel is firmware RAM'),
    ('firmware-x86', X86_CLASSIFIER, '    // A type value the kernel does not know.\n    return FirmwareMemoryClassKernelRam;',
     '    // A type value the kernel does not know.\n    return FirmwareMemoryClassDevice;', 'an unknown type counts as registers'),
    ('firmware-x86', X86_CLASSIFIER, '        case VBootMemoryType_Reserved:\n            return __ClassOfReserved(range);',
     '        case VBootMemoryType_Reserved:\n            return FirmwareMemoryClassFirmwareRam;', 'Reserved entries are firmware RAM'),
    ('firmware-x86', X86_CLASSIFIER, '        return __ClassOfReserved(range);\n    }\n\n    switch',
     '        return FirmwareMemoryClassKernelRam;\n    }\n\n    switch', 'gaps in the map are kernel RAM'),
    # The x86 classifier: memory below 1 MiB.
    ('firmware-x86', X86_CLASSIFIER, '    if (range->Start >= __LOW_MEMORY_END) {\n        return FirmwareMemoryClassDevice;',
     '    if (0) {\n        return FirmwareMemoryClassDevice;', 'registers above 1 MiB are firmware RAM'),
    ('firmware-x86', X86_CLASSIFIER, '    if (range->Start >= __VGA_WINDOW_START && range->Start < __VGA_WINDOW_END) {',
     '    if (0) {', 'the VGA window is firmware RAM'),
    ('firmware-x86', X86_CLASSIFIER, '    return FirmwareMemoryClassFirmwareRam;\n}\n',
     '    return FirmwareMemoryClassDevice;\n}\n', 'the BIOS area below 1 MiB counts as registers'),
    ('firmware-x86', X86_CLASSIFIER, '#define __VGA_WINDOW_END   0xC0000ULL', '#define __VGA_WINDOW_END   0xD0000ULL',
     'the VGA window covers the option ROM area'),
    ('firmware-x86', X86_CLASSIFIER, '#define __LOW_MEMORY_END   0x100000ULL', '#define __LOW_MEMORY_END   0xF0000ULL',
     'the BIOS ROM area counts as registers'),
    ('firmware-x86', X86_CLASSIFIER, '        if (base < boundaries[i] && boundaries[i] < end) {', '        if (0) {',
     'a piece crosses the boundaries below 1 MiB'),
    # The x86 classifier: the lookup.
    ('firmware-x86', X86_CLASSIFIER, '            rangeEnd = base + remaining;', '            rangeEnd = end;',
     'a piece runs past the end of its entry'),
    ('firmware-x86', X86_CLASSIFIER, '            if (g_savedEntries[i].PhysicalBase > base && g_savedEntries[i].PhysicalBase < rangeEnd) {',
     '            if (0) {', 'a gap runs over the next entry'),
    ('firmware-i386', X86_CLASSIFIER, '        if (base < entry->PhysicalBase || base - entry->PhysicalBase >= entry->Length) {',
     '        if ((uintptr_t)base < (uintptr_t)entry->PhysicalBase || '
     '(uintptr_t)base - (uintptr_t)entry->PhysicalBase >= entry->Length) {',
     'i386 cuts addresses to 32 bits'),
    ('firmware-x86', X86_CLASSIFIER, '    classificationOut->Listing         = FirmwareMemoryVisibilityMemoryMap;',
     '    classificationOut->Listing         = FirmwareMemoryVisibilityNone;', 'a listed entry is not reported'),
    ('firmware-x86', X86_CLASSIFIER, '    classificationOut->EntryAddress    = range->Start;',
     '    classificationOut->EntryAddress    = 0;', 'the entry address is lost'),
    ('firmware-x86', X86_CLASSIFIER, '    classificationOut->EntryType       = (unsigned int)range->Entry->Type;',
     '    classificationOut->EntryType       = 0;', 'the entry type is lost'),
    ('firmware-x86', X86_CLASSIFIER, '    classificationOut->EntryAttributes = range->Entry->Attributes;',
     '    classificationOut->EntryAttributes = 0;', 'the entry attributes are lost'),
    # The RSDP address and the FADT values in FirmwareQuery, and the instance
    # of a table lookup, all from the kernel's table reader.
    ('firmware-query', QUERY, '    status = AcpiTableGetRootPointer(&infoOut->Acpi.RsdpAddress);\n', '',
     'the RSDP address is missing'),
    ('firmware-query', QUERY, '        infoOut->Acpi.ArmBootFlags = fadt->ArmBootFlags;\n', '',
     'the Arm boot flags of the FADT copy are lost'),
    ('firmware-query', QUERY, '    } else if (status != OS_ENOENT) {\n        ERROR("__AcpiQuery reading the FADT copy',
     '    } else if (status != OS_EOK) {\n        ERROR("__AcpiQuery reading the FADT copy',
     'a missing FADT fails the query'),
    ('firmware-query', QUERY, '    status = AcpiTableFind(&key->Signature[0], key->Instance, &header);',
     '    status = AcpiTableFind(&key->Signature[0], key->Instance + 1, &header);',
     'table instances are counted from 1'),
    # The RAM check of RegisterSystemDeviceIo.
    ('deviceio', DEVICEIO, '    if (request.Type == DeviceIoMemoryBased) {\n        status = __CheckDeviceMemory(&request);',
     '    if (0) {\n        status = __CheckDeviceMemory(&request);', 'memory ranges are not checked'),
    ('deviceio', DEVICEIO, '    if (status == OS_EOK && classification.Class == FirmwareMemoryClassDevice) {',
     '    if (classification.Class == FirmwareMemoryClassDevice) {', 'a range the classifier refuses is registered'),
    ('deviceio', DEVICEIO, '    if (status == OS_EOK && classification.Class == FirmwareMemoryClassDevice) {',
     '    if (status == OS_EOK && classification.Class != FirmwareMemoryClassKernelRam) {', 'firmware RAM is registered'),
    ('deviceio', DEVICEIO, '    __WarnRefusedMemory(physical, length, status, &classification);\n    return OS_EPERMISSIONS;',
     '    return OS_EPERMISSIONS;', 'a refusal is not logged'),
    ('deviceio', DEVICEIO, '    status = ArchFirmwareClassifyMemory(physical - offset, mappedLength, &classification);',
     '    status = ArchFirmwareClassifyMemory(physical, length, &classification);', 'only part of the pages is classified'),
    ('deviceio', DEVICEIO, '    if (length == 0 || length - 1 > UINTPTR_MAX - physical ||', '    if (length - 1 > UINTPTR_MAX - physical ||',
     'an empty range is classified'),
    ('deviceio', DEVICEIO, '        length > SIZE_MAX - offset - (pageSize - 1)) {', '        0) {',
     'the page rounding may overflow'),
    ('deviceio', DEVICEIO, '    memcpy(&ioEntry->Io, &request, sizeof(DeviceIo_t));', '    memset(&ioEntry->Io, 0, sizeof(DeviceIo_t));',
     'the registry entry does not hold the registered range'),
    # The registry: a destroyed registration leaves it at once, and the
    # overlap check.
    ('deviceio-registry', DEVICEIO, '        list_remove(&g_ioSpaces, &ioEntry->Header);\n        ioEntry->State = DeviceIoEntryRemoved;',
     '        ioEntry->State = DeviceIoEntryRemoved;', 'a destroyed range stays registered until the janitor runs'),
    ('deviceio-registry', DEVICEIO, '    if (ioEntry != NULL && ioEntry == resource && ioEntry->Owner == UUID_INVALID) {',
     '    if (ioEntry != NULL && ioEntry == resource) {', 'an acquired range leaves the registry'),
    ('deviceio-registry', DEVICEIO, '    if (ioEntry->State == DeviceIoEntryRemoved) {\n        kfree(ioEntry);\n        return;\n    }',
     '    if (0) {\n        kfree(ioEntry);\n        return;\n    }', 'the janitor removes a removed entry again'),
    ('deviceio-registry', DEVICEIO, '    resource = LookupHandle(id, HandleTypeGeneric);\n    if (resource == NULL) {',
     '    resource = list_find_value(&g_ioSpaces, VOID_KEY(id));\n    if (resource == NULL) {',
     'a registration is destroyed without the handle of the caller'),
    ('deviceio-registry', DEVICEIO, '    if (status != OS_EOK && status != OS_EINCOMPLETE) {\n        ERROR("DestroySystemDeviceIo',
     '    if (0) {\n        ERROR("DestroySystemDeviceIo', 'a failing handle destroy is hidden'),
    ('deviceio-registry', DEVICEIO, '    return firstStart <= secondLimit && secondStart <= firstLimit;',
     '    return (firstStart >= secondStart && firstStart <= secondLimit) ||\n'
     '        (firstLimit >= secondStart && firstLimit <= secondLimit);', 'a range that holds a registered one is accepted'),
    ('deviceio-registry', DEVICEIO, '    return firstStart <= secondLimit && secondStart <= firstLimit;',
     '    return firstStart < secondLimit && secondStart < firstLimit;', 'ranges that share their edge unit are accepted'),
    ('deviceio-registry', DEVICEIO, '    return firstStart <= secondLimit && secondStart <= firstLimit;',
     '    return firstStart <= secondLimit + 1 && secondStart <= firstLimit + 1;', 'adjacent ranges are refused'),
    # The RAM check of RegisterSystemDeviceIo with the x86 classifier.
    ('deviceio-x86', X86_CLASSIFIER, '        case VBootMemoryType_Reserved:\n            return __ClassOfReserved(range);',
     '        case VBootMemoryType_Reserved:\n            return FirmwareMemoryClassFirmwareRam;',
     'the PCI configuration window loses its registers'),
    ('deviceio-x86', X86_CLASSIFIER, '        return __ClassOfReserved(range);\n    }\n\n    switch',
     '        return FirmwareMemoryClassKernelRam;\n    }\n\n    switch', 'PCI BARs lose their registers'),
    ('deviceio-x86', X86_CLASSIFIER, '    if (range->Start >= __VGA_WINDOW_START && range->Start < __VGA_WINDOW_END) {',
     '    if (0) {', 'the VGA window loses its registers'),
    ('deviceio-x86', X86_CLASSIFIER, '        case VBootMemoryType_DevicePool:\n            return FirmwareMemoryClassKernelRam;',
     '        case VBootMemoryType_DevicePool:\n            return FirmwareMemoryClassDevice;', 'kernel RAM is registered'),
    ('deviceio-x86', X86_CLASSIFIER, '        if (current == physical || __ClassRank(rangeClass) > __ClassRank(classificationOut->Class)) {',
     '        if (current == physical) {', 'a range with RAM after registers is registered'),
    ('deviceio-x86', DEVICEIO, '    if (classification->Listing == FirmwareMemoryVisibilityMemoryMap) {\n        WARNING("RegisterSystemDeviceIo:',
     '    if (0) {\n        WARNING("RegisterSystemDeviceIo:', 'the entry of a refused range is not logged'),
]


def build_case(name, temporary, replace=None):
    """Builds one case. replace maps a source path to a mutant path."""
    binary = Path(temporary) / name
    replace = replace or {}
    if name in ('deviceio', 'deviceio-x86'):
        test = (ROOT / 'testing/deviceio_mapping_test.c').read_text()
        source = replace.get(DEVICEIO, str(ROOT / DEVICEIO))
        test = test.replace('#include "../kernel/deviceio.c"', '#include "' + source + '"')
        # deviceio-x86 also includes the real x86 classifier.
        classifier = replace.get(X86_CLASSIFIER, str(ROOT / X86_CLASSIFIER))
        test = test.replace('#include "../' + X86_CLASSIFIER + '"', '#include "' + classifier + '"')
        wrapper = Path(temporary) / ('wrapper-' + name + '.c')
        wrapper.write_text(test)
        flags = ['-DTEST_X86_CLASSIFIER'] if name == 'deviceio-x86' else []
        command = DEVICEIO_FLAGS + flags + [str(wrapper), '-o', str(binary)]
    elif name == 'deviceio-registry':
        source = replace.get(DEVICEIO, str(ROOT / DEVICEIO))
        command = DEVICEIO_FLAGS + [f'-DDEVICEIO_SOURCE="{source}"', str(ROOT / 'testing/deviceio_registry_test.c'),
                                    '-o', str(binary)]
    else:
        flags, sources = CASES[name]
        command = FLAGS + flags + [replace.get(source, str(ROOT / source)) for source in sources] + ['-o', str(binary)]
    subprocess.run(command, check=True)
    return binary


def run(binary, **options):
    return subprocess.run([str(binary)], env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'}, **options)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix='vali-firmware-memory-') as temporary:
        for name in list(CASES) + ['deviceio', 'deviceio-x86', 'deviceio-registry']:
            run(build_case(name, temporary), check=True)
        if not args.mutation_check:
            return

        for name, path, old, new, reason in MUTATIONS:
            original = (ROOT / path).read_text()
            assert original.count(old) == 1, reason
            # The mutant lives in the temporary directory, so its quoted
            # includes are made absolute.
            changed = re.sub(r'#include "([^"]+)"',
                             lambda match: '#include "' + str((ROOT / path).parent / match[1]) + '"',
                             original.replace(old, new))
            mutant = Path(temporary) / ('mutant-' + Path(path).name)
            mutant.write_text(changed)
            binary = build_case(name, temporary, {path: str(mutant)})
            result = run(binary, capture_output=True, timeout=60)
            assert result.returncode != 0, 'mutation not caught: ' + reason
            print('Rejected mutation:', reason, flush=True)
        print(f'{len(MUTATIONS)} mutations rejected')


if __name__ == '__main__':
    main()
