#!/usr/bin/env python3
"""Test the x86 IOMMU unit list (kernel/arch/x86/iommu/units.c) on the host.

The unit list runs with the real DMAR decoder, the real VT-d backend on the
register model of backend_test.py, the real shared boot unit list, the real x86
memory classifier (components/memory-map.c) and the x86 hooks in
components/iommu.c and components/acpi-pci.c. The production sources and the
tests are copied into a temporary tree, so a mutation never touches the working
tree. The test is built with the address and undefined behaviour sanitizers and
-Werror, three times: with VALI_X86_IOMMU, with VALI_X86_IOMMU_RESERVED_MEMORY
as well, and with neither. Then units.c and both hook files are compiled for
amd64-uml-vali with the kernel's flags, and units.h is checked on its own. The
hook file iommu.c is also compiled for i386, where the options do not exist.

--mutation-check breaks the unit list and the hooks in copies, one change at a
time. A copy counts as rejected only when the test stops at an assertion, with
no sanitizer report.
"""
import argparse
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile

import backend_test

ROOT = backend_test.ROOT
UNITS = Path("kernel/arch/x86/iommu/units.c")
HOOKS = Path("kernel/arch/x86/iommu/iommu.c")
SEGMENT_HOOK = Path("kernel/arch/x86/firmware/acpi/acpi-pci.c")
BOOT_UNITS = Path("kernel/memory/dma/iommu/boot-units.c")
MEMORY_MAP = Path("kernel/arch/x86/memory/memory-map.c")
OPTION = "-DVALI_X86_IOMMU"
RESERVED_OPTION = "-DVALI_X86_IOMMU_RESERVED_MEMORY"
# What the test builds next to the files that backend_test.py copies.
EXTRA_FILES = (UNITS, Path("kernel/arch/x86/iommu/include/x86/iommu-units.h"), Path("kernel/arch/x86/iommu/dmar.c"),
               Path("kernel/arch/x86/iommu/dmar.h"), HOOKS, SEGMENT_HOOK, BOOT_UNITS, MEMORY_MAP,
               Path("kernel/memory/dma/iommu/start.h"),
               Path("testing/iommu/boot_units_fakes.inc"), Path("testing/vtd/units_test.c"))
# Calls that units_test.c sends to the register model or to a plain window.
WRAPPED = ("SystemMemoryReleaseAllocation", "LogAppendMessage", "X86MapDevice", "VTDTestRead32",
           "VTDTestRead64", "MutexConstruct", "MutexDestruct")

# (name, path, before, after). "before" must occur exactly once.
MUTATIONS = (
    # Decoding the table.
    ("table decoded twice", UNITS,
     "if (g_catalogue.State != X86DmarCatalogueEmpty) {", "if (false) {"),
    ("refused table reported as decoded", UNITS,
     "    if (status != OS_EOK) {\n        return status;\n    }\n\n    for (uint32_t i = 0;",
     "    if (status != OS_EOK) {\n        return OS_EOK;\n    }\n\n    for (uint32_t i = 0;"),
    ("missing table reported as decoded", UNITS,
     "has no DMAR table\");\n        return status;", "has no DMAR table\");\n        return OS_EOK;"),
    ("host address width not passed", UNITS,
     ".HostAddressWidth = g_catalogue.HostAddressWidth", ".HostAddressWidth = 48"),
    ("segment not passed", UNITS,
     ".Segment = entry->Segment,", ".Segment = 7,"),
    # Start rules.
    ("unreadable unit not refused", UNITS,
     "    if (record->ReadStatus != OS_EOK) {\n        return __UnitUnreadable;\n    }\n", ""),
    ("unreadable unit takes the DMA of its segment", UNITS,
     "        return __UnitUnreadable;", "        record->Firmware.State = VTDFirmwareTranslating;\n"
     "        return __UnitUnreadable;"),
    ("translating unit named as in use", UNITS,
     "    if (record->Firmware.State == VTDFirmwareTranslating) {\n        return __UnitTranslating;\n    }\n", ""),
    ("unit in use started", UNITS,
     "    if (record->Firmware.State != VTDFirmwareIdle) {\n        return __UnitInUse;\n    }\n", ""),
    ("reserved memory ignored", UNITS,
     "if (reservedMemory != 0 && !__MAP_RESERVED_MEMORY) {", "if (false) {"),
    ("reserved memory listed without the option", UNITS,
     "if (!__MAP_RESERVED_MEMORY || requester->Kind", "if (requester->Kind"),
    ("namespace device ignored", UNITS,
     "    if (record->NamespaceDevices != 0) {", "    if (false) {"),
    ("refused create ignored", UNITS,
     "    if (status != OS_EOK) {\n        return __UnitCreateFailed;\n    }\n", ""),
    ("rules checked for the first unit only", UNITS,
     "g_units[i].Result = __CheckUnit(i);", "g_units[i].Result = __CheckUnit(0);"),
    # The segment rule.
    ("bad unit does not keep its segment back", UNITS,
     "        if (g_units[i].Result != __UnitCreated && blocking == __NO_UNIT) {\n            blocking = i;\n        }\n",
     ""),
    ("translating unit does not decide first", UNITS,
     "        if (g_units[i].Result == __UnitTranslating) {\n            return i;\n        }\n", ""),
    ("bad unit of another segment keeps a segment back", UNITS,
     "    uint32_t blocking = __NO_UNIT;\n\n    for (uint32_t i = 0; i < g_catalogue.UnitCount; i++) {\n"
     "        if (g_catalogue.Units[i].Segment != segment) {",
     "    uint32_t blocking = __NO_UNIT;\n\n    for (uint32_t i = 0; i < g_catalogue.UnitCount; i++) {\n"
     "        if (false) {"),
    ("created unit of a kept back segment not freed", UNITS,
     "        __DestroyUnit(i);\n        g_units[i].Result = __UnitSegmentKeptBack;",
     "        g_units[i].Result = __UnitSegmentKeptBack;"),
    ("units of other segments freed", UNITS,
     "if (g_catalogue.Units[i].Segment != segment || g_units[i].Result != __UnitCreated) {",
     "if (g_units[i].Result != __UnitCreated) {"),
    ("rule of a bad unit overwritten", UNITS,
     "if (g_catalogue.Units[i].Segment != segment || g_units[i].Result != __UnitCreated) {",
     "if (g_catalogue.Units[i].Segment != segment) {"),
    ("no line for a segment that is kept back", UNITS,
     "    WARNING(\"__KeepSegmentBack: PCI segment %u gets %s, because of the unit at %llx: %s\",\n"
     "            segment, reason == __UnitTranslating ? \"no DMA route\" : \"direct DMA\",\n"
     "            (unsigned long long)g_catalogue.Units[blockingIndex].RegisterBase, __ResultText(reason));\n", ""),
    ("line of a kept back segment names the wrong answer", UNITS,
     "reason == __UnitTranslating ? \"no DMA route\" : \"direct DMA\"",
     "reason != __UnitTranslating ? \"no DMA route\" : \"direct DMA\""),
    ("unit added to another segment", UNITS,
     "        if (g_catalogue.Units[i].Segment != segment) {\n            continue;\n        }\n\n        __Pass",
     "        if (g_units[i].Result != __UnitCreated) {\n            continue;\n        }\n\n        __Pass"),
    ("refused add ignored", UNITS,
     "            __DestroyUnit(i);\n            g_units[i].Result = __UnitAddFailed;\n            continue;\n", ""),
    ("refused unit not freed", UNITS,
     "            __DestroyUnit(i);\n            g_units[i].Result = __UnitAddFailed;",
     "            g_units[i].Result = __UnitAddFailed;"),
    ("segment decided for each of its units", UNITS,
     "if (!__IsSegmentDecided(i)) {", "if (true) {"),
    ("only the first segment decided", UNITS,
     "if (!__IsSegmentDecided(i)) {", "if (i == 0) {"),
    # Log lines of the units.
    ("table index logged as the list index", UNITS,
     "entry->Segment, record->BootIndex);", "entry->Segment, unitIndex);"),
    ("rule of a unit not logged", UNITS,
     "entry->Segment, __ResultText(record->Result));", "entry->Segment, \"\");"),
    # The answer for a segment.
    ("other segments count", UNITS,
     "        if (g_catalogue.Units[i].Segment != segment) {\n            continue;\n        }\n\n        units++;",
     "        units++;"),
    ("segment number cut to 16 bits", UNITS,
     "        if (g_catalogue.Units[i].Segment != segment) {\n            continue;\n        }\n\n        units++;",
     "        if (g_catalogue.Units[i].Segment != (uint16_t)segment) {\n            continue;\n        }\n\n"
     "        units++;"),
    ("translating unit gives direct DMA", UNITS,
     "            translating = true;\n", ""),
    ("unit that was not added counts", UNITS,
     "        if (g_units[i].Result != __UnitAdded) {\n            continue;\n        }\n\n        status = DMAIOMMUUnitGet",
     "        if (g_units[i].Unit == NULL) {\n            addedUnits++;\n            continue;\n        }\n\n"
     "        status = DMAIOMMUUnitGet"),
    ("first limit wins", UNITS,
     "if (unitLimit < lowestLimit) {", "if (lowestLimit == UINT64_MAX) {"),
    ("last limit wins", UNITS,
     "if (unitLimit < lowestLimit) {", "if (true) {"),
    ("partly added segment stays direct or translated", UNITS,
     "if (translating || (addedUnits != 0 && addedUnits != units)) {", "if (translating) {"),
    ("segment without an added unit gets no route", UNITS,
     "if (translating || (addedUnits != 0 && addedUnits != units)) {",
     "if (translating || addedUnits != units) {"),
    ("translated segment called direct", UNITS,
     "addedUnits != 0 ? ACPI_PCI_DMA_TRANSLATED : ACPI_PCI_DMA_DIRECT", "ACPI_PCI_DMA_DIRECT"),
    ("direct segment called translated", UNITS,
     "addedUnits != 0 ? ACPI_PCI_DMA_TRANSLATED : ACPI_PCI_DMA_DIRECT", "ACPI_PCI_DMA_TRANSLATED"),
    ("segment not coherent", UNITS,
     "    route.TableCoherent = 1;\n", ""),
    ("translated segment without a limit", UNITS,
     "route.AddressLimit = lowestLimit;", "route.AddressLimit = UINT64_MAX;"),
    ("missing segment output accepted", UNITS,
     "    if (routeOut == NULL) {\n        ERROR(\"X86IommuUnitsGetPciSegmentRoute: missing route output for segment %u\", segment);\n",
     "    if (routeOut == NULL) {\n"),
    # The lookup of a function.
    ("missing lookup arguments accepted", UNITS,
     "        ERROR(\"X86IommuUnitsResolvePci: missing requester or route output\");\n", ""),
    ("unknown path looked up", UNITS,
     "if (requester->PathLength == 0) {", "if (false) {"),
    ("long path called unsupported", UNITS,
     "requester->Segment, requester->Id, requester->PathLength, DMA_PCI_PATH_MAX);\n        return OS_EINVALPARAMS;",
     "requester->Segment, requester->Id, requester->PathLength, DMA_PCI_PATH_MAX);\n        return OS_ENOTSUPPORTED;"),
    ("function without a table refused", UNITS,
     "if (g_catalogue.State != X86DmarCatalogueDecoded || requester->Segment > UINT16_MAX) {",
     "if (requester->Segment > UINT16_MAX) {"),
    ("segment of a function cut to 16 bits", UNITS,
     "if (g_catalogue.State != X86DmarCatalogueDecoded || requester->Segment > UINT16_MAX) {",
     "if (g_catalogue.State != X86DmarCatalogueDecoded) {"),
    ("device number of a step in the wrong bits", UNITS,
     "#define __PATH_DEVICE_SHIFT  3U", "#define __PATH_DEVICE_SHIFT  4U"),
    ("function number of a step dropped", UNITS,
     "requester->Path[i] & __PATH_FUNCTION_MASK", "0"),
    ("first step used for every step", UNITS,
     "path[i].Device = requester->Path[i] >> __PATH_DEVICE_SHIFT;",
     "path[i].Device = requester->Path[requester->PathLength - 1] >> __PATH_DEVICE_SHIFT;"),
    ("lookup in segment 0 only", UNITS,
     "X86DmarFindUnit(\n        &g_catalogue,\n        (uint16_t)requester->Segment,\n",
     "X86DmarFindUnit(\n        &g_catalogue,\n        0,\n"),
    ("lookup on root bus 0 only", UNITS,
     "        requester->RootBus,\n        &path[0],\n        requester->PathLength,\n        &unitIndex",
     "        0,\n        &path[0],\n        requester->PathLength,\n        &unitIndex"),
    ("lookup with one step only", UNITS,
     "        requester->PathLength,\n        &unitIndex", "        1,\n        &unitIndex"),
    ("function no unit names called unsupported", UNITS,
     "TRACE(\"X86IommuUnitsResolvePci: no unit serves %u:%04x\", requester->Segment, requester->Id);\n        return status;",
     "return OS_ENOTSUPPORTED;"),
    ("unit that was not added looked up in the list", UNITS,
     "    if (g_units[unitIndex].Result != __UnitAdded) {", "    if (false) {"),
    ("unit that has not started called missing", UNITS,
     "is behind a unit that has not started\",\n              requester->Segment, requester->Id);\n"
     "        return OS_ENOTSUPPORTED;",
     "is behind a unit that has not started\",\n              requester->Segment, requester->Id);\n"
     "        return OS_ENOENT;"),
    ("table index used as the list index", UNITS,
     "DMAIOMMUBootUnitsGetStartedUnit(g_units[unitIndex].BootIndex, &backend);",
     "DMAIOMMUBootUnitsGetStartedUnit(unitIndex, &backend);"),
    ("route without the unit", UNITS,
     "    routeOut->Unit = backend;\n", ""),
    ("hardware ID of more than 16 bits", UNITS,
     "routeOut->HardwareID = (uint16_t)requester->Id;", "routeOut->HardwareID = requester->Id;"),
    ("hardware ID without the bus", UNITS,
     "routeOut->HardwareID = (uint16_t)requester->Id;", "routeOut->HardwareID = (uint8_t)requester->Id;"),
    ("route without a limit", UNITS,
     "routeOut->AddressLimit = unitLimit;", "routeOut->AddressLimit = UINT64_MAX;"),
    ("route without a cache policy", UNITS,
     "    routeOut->CachePolicy = SHMDeviceCacheCoherent;\n", ""),
    # ACPI namespace devices.
    ("namespace device of a translating unit ignored", UNITS,
     "== __NO_UNIT ? OS_EOK : OS_ENOTSUPPORTED;", "== __NO_UNIT ? OS_EOK : OS_EOK;"),
    ("namespace devices refused behind a unit that does not translate", UNITS,
     "if (g_units[i].Firmware.State == VTDFirmwareTranslating && g_units[i].NamespaceDevices != 0) {",
     "if (g_units[i].NamespaceDevices != 0) {"),
    ("namespace devices refused for every translating unit", UNITS,
     "if (g_units[i].Firmware.State == VTDFirmwareTranslating && g_units[i].NamespaceDevices != 0) {",
     "if (g_units[i].Firmware.State == VTDFirmwareTranslating) {"),
    ("no line for the namespace devices", UNITS,
     "    if (namespaceIndex != __NO_UNIT) {", "    if (false) {"),
    # The calls the boot unit list makes.
    ("start without the backend", UNITS,
     "return VTDUnitStart(unit);", "(void)unit;\n    return OS_EOK;"),
    ("poll without the backend", UNITS,
     "return VTDUnitPoll(unit, faults, capacity, countOut);",
     "(void)unit;\n    (void)faults;\n    (void)capacity;\n    *countOut = 0;\n    return OS_EOK;"),
    ("no generic unit handed out", UNITS,
     "return VTDUnitGetBackend(unit);", "(void)unit;\n    return NULL;"),
    ("stop without the backend", UNITS,
     "return VTDUnitStop(unit);", "(void)unit;\n    return OS_EOK;"),
    ("no stop call for the list", UNITS,
     ",\n    .Stop       = __StopVTD\n", "\n"),
    # The hooks.
    ("hook does not discover", HOOKS,
     "status = X86IommuUnitsDiscover();", "status = OS_EOK;"),
    ("missing table logged by the hook", HOOKS,
     "if (status != OS_EOK && status != OS_ENOENT) {", "if (status != OS_EOK) {"),
    ("refused table not logged by the hook", HOOKS,
     "if (status != OS_EOK && status != OS_ENOENT) {", "if (false) {"),
    ("hook does not resolve functions", HOOKS,
     "return X86IommuUnitsResolvePci(requester, routeOut);", "return OS_ENOTSUPPORTED;"),
    ("hook ignores the namespace answer", HOOKS,
     "if (X86IommuUnitsCheckNamespaceDevices() != OS_EOK) {", "if (false) {"),
    ("refused namespace device keeps its flags", HOOKS,
     "    memset(routeOut, 0, sizeof(OSFirmwareDmaRoute_t));\n", ""),
    ("segment hook stays direct", SEGMENT_HOOK,
     "return X86IommuUnitsGetPciSegmentRoute(segment, routeOut);",
     "(void)segment;\n    *routeOut = (OSFirmwareDmaRoute_t) { .Status = OS_EOK, .Flags = ACPI_PCI_DMA_DIRECT,\n"
     "        .TableCoherent = 1, .AddressLimit = UINT64_MAX };\n    return OS_EOK;"),
)
# Mutations of the report. Both builds with VALI_X86_IOMMU must reject them.
MUTATIONS_REPORT = (
    # When the report comes and what it covers.
    ("report always logged", UNITS, "    if (__IsReportNeeded()) {", "    if (true) {"),
    ("report never logged", UNITS, "    if (__IsReportNeeded()) {", "    if (false) {"),
    ("no report for a reserved memory entry", UNITS,
     "    if (g_catalogue.ReservedMemoryCount != 0) {\n        return true;\n    }\n", ""),
    ("no report for a unit that was not added", UNITS,
     "        if (g_units[i].Result != __UnitAdded) {\n            return true;\n        }\n", ""),
    ("report for the first unit only", UNITS,
     "            __ReportUnit(i);\n            __ReportReservedMemory(i);\n",
     "            __ReportUnit(0);\n            __ReportReservedMemory(0);\n"),
    ("report without the units", UNITS, "            __ReportUnit(i);\n", ""),
    ("report without the reserved memory", UNITS, "            __ReportReservedMemory(i);\n", ""),
    ("report changes a decision", UNITS,
     "            __ReportUnit(i);\n", "            __ReportUnit(i);\n            g_units[i].Result = __UnitInUse;\n"),
    ("report writes a register", UNITS,
     "            __ReportUnit(i);\n",
     "            extern uintptr_t X86MapDevice(uint64_t physical, uint64_t length);\n"
     "            __ReportUnit(i);\n"
     "            VTDTestWrite32(X86MapDevice(g_catalogue.Units[0].RegisterBase, 0x1000), 0x34U, 1U);\n"),
    ("report logged before the decisions", UNITS,
     "    for (uint32_t i = 0; i < g_catalogue.UnitCount; i++) {\n        if (!__IsSegmentDecided(i)) {",
     "    for (uint32_t i = 0; i < g_catalogue.UnitCount; i++) {\n        __ReportUnit(i);\n"
     "        if (!__IsSegmentDecided(i)) {"),
    # The lines of a unit.
    ("unreadable unit described", UNITS,
     "    if (record->ReadStatus != OS_EOK) {\n        WARNING(", "    if (false) {\n        WARNING("),
    ("unmapped registers called all ones", UNITS,
     "return \"its registers can't be mapped\";", "return \"its status register reads as all ones\";"),
    ("status of all ones called unmapped", UNITS,
     "return \"its status register reads as all ones\";", "return \"its registers can't be mapped\";"),
    ("capability registers swapped in the line", UNITS,
     "            (unsigned long long)report->Capability, (unsigned long long)report->ExtendedCapability,",
     "            (unsigned long long)report->ExtendedCapability, (unsigned long long)report->Capability,"),
    ("line without the status register", UNITS, "entry->Segment, report->GlobalStatus,", "entry->Segment, 0U,"),
    ("line of a running unit says nothing", UNITS,
     "            idle ? \" nothing\" : \"\",", "            \" nothing\","),
    ("translation not in the line", UNITS, "report->TranslationOn ? \" translation\" : \"\"", "\"\""),
    ("queue not in the line", UNITS, "report->QueueOn ? \" queue\" : \"\"", "\"\""),
    ("interrupt remapping not in the line", UNITS,
     "report->RemappingOn ? \" interrupt-remapping\" : \"\"", "\"\""),
    ("protected memory not in the line", UNITS,
     "report->ProtectedMemoryOn ? \" protected-memory\" : \"\"", "\"\""),
    ("capabilities of all ones described", UNITS, "    if (!report->CapabilitiesValid) {", "    if (false) {"),
    ("missing queue not in the line", UNITS, "report->HasQueue ? \"a\" : \"no\"", "\"a\""),
    ("4 level tables not looked at", UNITS,
     "    if (report->Walks3Levels && report->Walks4Levels) {", "    if (report->Walks3Levels) {"),
    ("3 level tables not in the line", UNITS,
     "    if (report->Walks3Levels) {\n        return \"only 3\";\n    }\n", ""),
    ("4 level tables not in the line", UNITS,
     "report->Walks4Levels ? \"only 4\" : \"neither 3 nor 4\"", "\"neither 3 nor 4\""),
    ("write buffer flushes not in the line", UNITS,
     "report->NeedsBufferFlush ? \"needs\" : \"needs no\"", "\"needs no\""),
    ("missing pass through not in the line", UNITS, "report->PassesThrough ? \"can\" : \"can't\"", "\"can\""),
    ("write drain not looked at", UNITS,
     "    if (report->DrainsReads && report->DrainsWrites) {", "    if (report->DrainsReads) {"),
    ("read drain not in the line", UNITS,
     "    if (report->DrainsReads) {\n        return \"drains only reads\";\n    }\n", ""),
    ("write drain not in the line", UNITS,
     "report->DrainsWrites ? \"drains only writes\" : \"drains nothing\"", "\"drains nothing\""),
    # The lines of the reserved memory.
    ("reserved memory of other units reported", UNITS,
     "        if (status == OS_ENOENT) {\n            continue;\n        }\n        if (status != OS_EOK) {\n"
     "            ERROR(\"__ReportReservedMemory:", "        if (status != OS_EOK && status != OS_ENOENT) {\n"
     "            ERROR(\"__ReportReservedMemory:"),
    ("first range reported for every entry", UNITS,
     "__ReportReservedRange(unitIndex, &g_catalogue.ReservedMemory[i]);",
     "__ReportReservedRange(unitIndex, &g_catalogue.ReservedMemory[0]);"),
    ("range at the end of the address space classified", UNITS,
     "    if (memory->End == UINT64_MAX) {", "    if (false) {"),
    ("only the first page of a reported range classified", UNITS,
     "    status = ArchFirmwareClassifyMemory(memory->Base, (size_t)(memory->End - memory->Base + 1), &classification);\n"
     "    if (status != OS_EOK) {\n        ERROR(\"__ReportReservedRange:",
     "    status = ArchFirmwareClassifyMemory(memory->Base, 0x1000, &classification);\n"
     "    if (status != OS_EOK) {\n        ERROR(\"__ReportReservedRange:"),
    ("unlisted memory called listed", UNITS,
     "    if (classification.Listing == FirmwareMemoryVisibilityNone) {", "    if (false) {"),
    ("firmware RAM called kernel RAM", UNITS, "return \"firmware RAM\";", "return \"kernel RAM\";"),
    ("kernel RAM called firmware RAM", UNITS, "return \"kernel RAM\";", "return \"firmware RAM\";"),
    ("reserved memory called firmware RAM", UNITS,
     "return \"reserved or device memory\";", "return \"firmware RAM\";"),
    ("base of the range named as the entry", UNITS,
     "__MemoryClassText(classification.Class), classification.EntryType,\n"
     "            (unsigned long long)classification.EntryAddress);",
     "__MemoryClassText(classification.Class), classification.EntryType,\n"
     "            (unsigned long long)memory->Base);"),
    ("no memory map type in the line", UNITS,
     "__MemoryClassText(classification.Class), classification.EntryType,",
     "__MemoryClassText(classification.Class), 0U,"),
)
# Mutations that only the build without the option can reject.
MUTATIONS_OFF = (
    ("option off calls the unit list", HOOKS,
     "#else\n    TRACE(\"ArchIommuDiscover: no IOMMU unit is started in this build\");",
     "#else\n    extern oserr_t X86IommuUnitsDiscover(void);\n    (void)X86IommuUnitsDiscover();"),
    ("option off reports a function without a unit", HOOKS,
     "requester->Segment, requester->Id);\n    return OS_ENOTSUPPORTED;",
     "requester->Segment, requester->Id);\n    return OS_ENOENT;"),
    ("option off without direct DMA for a segment", SEGMENT_HOOK,
     "routeOut->Flags = ACPI_PCI_DMA_DIRECT;", "routeOut->Flags = ACPI_PCI_DMA_TRANSLATED;"),
    ("hook reports no number of firmware ranges", HOOKS,
     "    *countOut = 0;\n", ""),
    ("hook accepts a missing list for firmware ranges", HOOKS,
     "if (requester == NULL || ranges == NULL || countOut == NULL) {",
     "if (requester == NULL || countOut == NULL) {"),
)
# Mutations that only the build with VALI_X86_IOMMU_RESERVED_MEMORY can reject.
MUTATIONS_RESERVED = (
    ("option for reserved memory has no effect", UNITS,
     "#define __MAP_RESERVED_MEMORY 1", "#define __MAP_RESERVED_MEMORY 0"),
    ("reserved memory not checked", UNITS,
     "    result = __CheckReservedMemory(unitIndex);", "    result = __UnitCreated;"),
    ("unit with refused reserved memory not freed", UNITS,
     "    if (result != __UnitCreated) {\n        __DestroyUnit(unitIndex);\n    }\n", ""),
    ("reserved memory of other units checked", UNITS,
     "        if (status == OS_ENOENT) {\n            continue;\n        }\n        if (status != OS_EOK) {\n"
     "            ERROR(\"__CheckReservedMemory:", "        if (status != OS_EOK && status != OS_ENOENT) {\n"
     "            ERROR(\"__CheckReservedMemory:"),
    ("only the first reserved memory entry checked", UNITS,
     "        result = __CheckReservedRam(unitIndex, memory);\n        if (result != __UnitCreated) {\n"
     "            return result;\n        }\n",
     "        return __CheckReservedRam(unitIndex, memory);\n"),
    ("limits of a unit not checked", UNITS,
     "        result = __CheckReservedLimits(unitIndex, memory);", "        result = __UnitCreated;"),
    ("address limit not checked", UNITS,
     "if (memory->End > addressLimit || memory->End > physicalLimit) {", "if (memory->End > physicalLimit) {"),
    ("physical limit not checked", UNITS,
     "if (memory->End > addressLimit || memory->End > physicalLimit) {", "if (memory->End > addressLimit) {"),
    ("only the base checked against the limits", UNITS,
     "if (memory->End > addressLimit || memory->End > physicalLimit) {",
     "if (memory->Base > addressLimit || memory->Base > physicalLimit) {"),
    ("range that ends at the limit refused", UNITS,
     "if (memory->End > addressLimit || memory->End > physicalLimit) {",
     "if (memory->End >= addressLimit || memory->End >= physicalLimit) {"),
    ("interrupt addresses not checked", UNITS,
     "        result = __CheckReservedAddresses(unitIndex, memory);", "        result = __UnitCreated;"),
    ("range that ends in the interrupt addresses accepted", UNITS,
     "if (memory->Base <= ranges[i].Last && ranges[i].First <= memory->End) {",
     "if (memory->Base <= ranges[i].Last && ranges[i].First <= memory->Base) {"),
    ("range that starts in the interrupt addresses accepted", UNITS,
     "if (memory->Base <= ranges[i].Last && ranges[i].First <= memory->End) {",
     "if (memory->End <= ranges[i].Last && ranges[i].First <= memory->End) {"),
    ("range below the interrupt addresses refused", UNITS,
     "if (memory->Base <= ranges[i].Last && ranges[i].First <= memory->End) {",
     "if (memory->Base <= ranges[i].Last && ranges[i].First <= memory->End + 1) {"),
    ("range above the interrupt addresses refused", UNITS,
     "if (memory->Base <= ranges[i].Last && ranges[i].First <= memory->End) {",
     "if (memory->Base <= ranges[i].Last + 1 && ranges[i].First <= memory->End) {"),
    ("kernel RAM accepted", UNITS,
     "if (classification.Class == FirmwareMemoryClassKernelRam) {", "if (false) {"),
    ("firmware RAM refused", UNITS,
     "if (classification.Class == FirmwareMemoryClassKernelRam) {",
     "if (classification.Class != FirmwareMemoryClassDevice) {"),
    ("unlisted memory refused", UNITS,
     "if (classification.Class == FirmwareMemoryClassKernelRam) {",
     "if (classification.Class == FirmwareMemoryClassKernelRam ||\n"
     "        classification.Listing == FirmwareMemoryVisibilityNone) {"),
    ("only the first page classified", UNITS,
     "(size_t)(memory->End - memory->Base + 1), &classification);\n    if (status != OS_EOK) {\n"
     "        ERROR(\"__CheckReservedRam:", "(size_t)0x1000, &classification);\n    if (status != OS_EOK) {\n"
     "        ERROR(\"__CheckReservedRam:"),
    ("last page not classified", UNITS,
     "(size_t)(memory->End - memory->Base + 1), &classification);\n    if (status != OS_EOK) {\n"
     "        ERROR(\"__CheckReservedRam:", "(size_t)(memory->End - memory->Base > 0xFFF ?\n"
     "        memory->End - memory->Base + 1 - 0x1000 : 0x1000), &classification);\n    if (status != OS_EOK) {\n"
     "        ERROR(\"__CheckReservedRam:"),
    ("rule for the limits reported as kernel RAM", UNITS,
     "        return __UnitReservedLimit;", "        return __UnitReservedRam;"),
    ("rule for the interrupt addresses reported as the limits", UNITS,
     "            return __UnitReservedAddress;", "            return __UnitReservedLimit;"),
    ("rule for kernel RAM reported as the limits", UNITS,
     "        return __UnitReservedRam;", "        return __UnitReservedLimit;"),
    ("accepted reserved memory not logged", UNITS,
     "        __LogReservedMemory(unitIndex);\n", ""),
    ("reserved memory of other units logged", UNITS,
     "        if (status == OS_ENOENT) {\n            continue;\n        }\n        if (status != OS_EOK) {\n"
     "            ERROR(\"__LogReservedMemory:", "        if (status != OS_EOK && status != OS_ENOENT) {\n"
     "            ERROR(\"__LogReservedMemory:"),
    ("reserved memory looked up for a device that is not a PCI function", UNITS,
     "requester->Kind != DMA_REQUESTER_PCI || ", ""),
    ("reserved memory looked up without a path", UNITS,
     " || requester->PathLength == 0 ||\n", " ||\n"),
    ("reserved memory of a segment cut to 16 bits", UNITS,
     "        g_catalogue.State != X86DmarCatalogueDecoded || requester->Segment > UINT16_MAX) {",
     "        g_catalogue.State != X86DmarCatalogueDecoded) {"),
    ("reserved memory looked up without a table", UNITS,
     "        g_catalogue.State != X86DmarCatalogueDecoded || requester->Segment > UINT16_MAX) {",
     "        requester->Segment > UINT16_MAX) {"),
    ("reserved memory of segment 0 only", UNITS,
     "X86DmarFindReservedMemory(\n        &g_catalogue,\n        (uint16_t)requester->Segment,\n",
     "X86DmarFindReservedMemory(\n        &g_catalogue,\n        0,\n"),
    ("reserved memory on root bus 0 only", UNITS,
     "        requester->RootBus,\n        &path[0],\n        requester->PathLength,\n        ranges,",
     "        0,\n        &path[0],\n        requester->PathLength,\n        ranges,"),
    ("reserved memory of the first step only", UNITS,
     "        requester->PathLength,\n        ranges,", "        1,\n        ranges,"),
    ("long path read for reserved memory", UNITS,
     "requester->PathLength, DMA_PCI_PATH_MAX);\n        return OS_EINVALPARAMS;",
     "requester->PathLength, DMA_PCI_PATH_MAX);\n        return OS_ENOTSUPPORTED;"),
    ("too many reserved ranges called success", UNITS,
     "              capacity, requester->Segment, requester->Id, status);\n        return status;",
     "              capacity, requester->Segment, requester->Id, status);\n        return OS_EOK;"),
    # The functions that are passed through.
    ("no function handed to a unit", UNITS, "        __PassFirmwareFunctions(i);\n", ""),
    ("bridge passed through", UNITS,
     "        if (device->Type != X86DmarDeviceEndpoint || device->PathLength != 1) {",
     "        if (device->PathLength != 1) {"),
    ("function behind a bridge taken for one on the root bus", UNITS,
     "        if (device->Type != X86DmarDeviceEndpoint || device->PathLength != 1) {",
     "        if (device->Type != X86DmarDeviceEndpoint) {"),
    ("I/O APIC taken for a function", UNITS,
     "        if (device->Type != X86DmarDeviceEndpoint && device->Type != X86DmarDeviceBridge) {\n",
     "        if (false) {\n"),
    ("functions of other units passed through", UNITS,
     "        if (foundIndex != unitIndex) {\n            continue;\n        }\n\n        if (device",
     "        if (device"),
    ("functions of segment 0 for every unit", UNITS,
     "            &g_catalogue,\n            memory->Segment,\n            device->StartBus,",
     "            &g_catalogue,\n            0,\n            device->StartBus,"),
    ("function without its bus", UNITS,
     "(uint16_t)((device->StartBus << __REQUESTER_BUS_SHIFT) |", "(uint16_t)("),
    ("function listed twice", UNITS,
     "        if (functions->RequesterIDs[i] == requesterID) {\n            return;\n        }\n", ""),
    ("only the first entry gives functions", UNITS,
     "        status = __ListFirmwareFunctions(unitIndex, &g_catalogue.ReservedMemory[i], &functions);",
     "        status = __ListFirmwareFunctions(unitIndex, &g_catalogue.ReservedMemory[0], &functions);"),
    ("no warning about devices behind a bridge", UNITS, "    if (unlisted != 0) {", "    if (false) {"),
    ("warning about devices of other units behind a bridge", UNITS,
     "        if (foundIndex != unitIndex) {\n            continue;\n        }\n\n        if (device",
     "        if (foundIndex != unitIndex && device->PathLength == 1) {\n            continue;\n        }\n\n"
     "        if (device"),
    ("no warning about too many functions", UNITS, "    if (functions.LeftOut != 0) {", "    if (false) {"),
    ("one function less than the limit", UNITS,
     "    if (functions->Count == VTD_MAX_PASS_THROUGH) {", "    if (functions->Count == VTD_MAX_PASS_THROUGH - 1U) {"),
    ("empty list handed to a unit", UNITS,
     "    if (functions.Count == 0) {\n        return;\n    }\n\n    // The backend names",
     "    // The backend names"),
    ("missing ability logged as an error", UNITS,
     "    if (status != OS_EOK && status != OS_ENOTSUPPORTED) {", "    if (status != OS_EOK) {"),
    ("hook lists no reserved memory", HOOKS,
     "    return X86IommuUnitsGetReservedMemory(requester, ranges, capacity, countOut);",
     "    (void)capacity;\n    *countOut = 0;\n    return OS_EOK;"),
)


def prepare(output, mutation):
    backend_test.prepare(output, None)
    for path in EXTRA_FILES:
        target = output / path
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(ROOT / path, target)
    if mutation:
        name, path, before, after = mutation
        source = (output / path).read_text()
        assert source.count(before) == 1, (name, source.count(before))
        (output / path).write_text(source.replace(before, after))


def build(output, options):
    flags = [os.environ.get("CC", "clang"), "-std=c11", "-DVALI", "-fms-extensions",
             "-fasm-blocks", "-DKERNELAPI=", "-DKERNELABI=", "-DSERVICEAPI=static inline",
             "-DSERVICEABI=", "-DLIBC_KERNEL", "-D__LIBDS_KERNEL__", "-D__amd64__",
             '-DPRIuIN="zu"', '-DPRIiIN="zi"', '-DPRIxIN="zx"', "-DVTD_TEST",
             "-D__OSCONFIG_ACPI_SUPPORT", "-D_POSIX_C_SOURCE=200809L",
             "-include", str(output / "mutex.h"),
             "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
             # A mutation can leave a local variable or a helper unused.
             "-Wno-unused-variable", "-Wno-unused-but-set-variable", "-Wno-unused-function",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g", "-pthread"]
    flags += ["-I" + str(output / "kernel/arch/x86/iommu/include"),
              "-I" + str(output / "kernel/arch/x86/iommu/vtd/include"),
              "-I" + str(output / "kernel/arch/x86/cpu/include"),
              "-I" + str(ROOT / "kernel/arch/x86/cpu/include"),
              "-I" + str(ROOT / "kernel/arch/x86/memory/include"),
              "-I" + str(ROOT / "kernel/arch/x86/iommu/include"),
              "-I" + str(ROOT / "kernel/arch/x86/iommu/vtd/include")]
    for directory in ("testing/include", "kernel/include", "librt/libos/include",
                      "librt/libacpi/source/include"):
        flags += ["-I" + str(ROOT / directory)]
    for directory in ("librt/libds/include", "librt/libddk/system/include", "boot/include"):
        flags += ["-isystem", str(ROOT / directory)]
    sources = [output / backend_test.VTD / name for name in backend_test.BACKEND_SOURCES]
    sources += [output / backend_test.TESTS / name for name in ("model.c", "register_model.c", "units_test.c")]
    sources += [output / "kernel/arch/x86/iommu/dmar.c", output / MEMORY_MAP]
    sources += [output / backend_test.IOMMU / "backend" / name for name in ("memory.c", "deadline.c",
                                                                          "mapping.c", "page-table.c",
                                                                          "unit-base.c")]
    sources += [output / backend_test.IOMMU / "unit.c"]
    sources += [ROOT / path for path in ("kernel/components/memory.c", "kernel/utils/memory_stack.c",
                                         "librt/libds/list.c")]
    binary = output / "x86-units-test"
    subprocess.run(flags + options + [str(path) for path in sources] +
                   ["-Wl,--wrap=" + name for name in WRAPPED] + ["-o", str(binary)], check=True)
    return binary


def host_run(output, options, mutation=None):
    prepare(output, mutation)
    binary = build(output, options)
    result = subprocess.run([str(binary)], timeout=120, capture_output=mutation is not None,
                            env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})
    if mutation is None:
        result.check_returncode()
        return
    text = result.stdout + result.stderr
    if (result.returncode != -signal.SIGABRT or b"Assertion" not in result.stderr
            or b"AddressSanitizer" in text or b"runtime error:" in text):
        raise AssertionError(f"Mutation did not fail cleanly at an assertion: {mutation[0]}\n"
                             + text.decode(errors="replace"))


def compile_target(output):
    """Build the production files with the Vali compiler, as each kernel build does."""
    amd64 = "--target=amd64-uml-vali"
    i386 = "--target=i386-uml-vali"
    flags = [os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang"),
             "-std=gnu11", "-fms-extensions", "-ffreestanding",
             "-nostdlibinc", "-O2", "-Wall", "-Werror", "-mno-sse", "-Wno-address-of-packed-member",
             "-D__LIBDS_KERNEL__", "-DLIBC_KERNEL", "-D__OSCONFIG_ACPI_SUPPORT"]
    for directory in ("kernel/include", "kernel/arch/x86/cpu/include",
                      "kernel/arch/x86/memory/include", "kernel/arch/x86/iommu/include",
                      "kernel/arch/x86/iommu/vtd/include", "boot/include",
                      "librt/libc/include", "librt/libos/include",
                      "librt/libddk/system/include", "librt/libds/include", "librt/libacpi/source/include"):
        flags += ["-I" + str(ROOT / directory)]
    builds = ((amd64, UNITS, []), (amd64, HOOKS, []), (amd64, SEGMENT_HOOK, []),
              (amd64, UNITS, [OPTION]), (amd64, HOOKS, [OPTION]), (amd64, SEGMENT_HOOK, [OPTION]),
              (amd64, UNITS, [OPTION, RESERVED_OPTION]),
              (i386, HOOKS, []), (i386, SEGMENT_HOOK, []))
    for target, source, options in builds:
        subprocess.run(flags + [target] + options + ["-c", str(ROOT / source), "-o", str(output / "units.obj")],
                       check=True)
    header = output / "header.c"
    header.write_text('#include "' + str(ROOT / "kernel/arch/x86/iommu/include/x86/iommu-units.h") + '"\n')
    subprocess.run(flags + [amd64, "-fsyntax-only", str(header)], check=True)
    print("x86 IOMMU units: AMD64 and i386 production compilation and standalone header passed", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-x86-units-") as temporary:
        host_run(Path(temporary) / "option-on", [OPTION])
        host_run(Path(temporary) / "option-reserved", [OPTION, RESERVED_OPTION])
        host_run(Path(temporary) / "option-off", [])
        compile_target(Path(temporary))
        if args.mutation_check:
            mutations = [([OPTION], mutation) for mutation in MUTATIONS]
            mutations += [([OPTION], mutation) for mutation in MUTATIONS_REPORT]
            mutations += [([OPTION, RESERVED_OPTION], mutation) for mutation in MUTATIONS_REPORT]
            mutations += [([], mutation) for mutation in MUTATIONS_OFF]
            mutations += [([OPTION, RESERVED_OPTION], mutation) for mutation in MUTATIONS_RESERVED]
            for index, (options, mutation) in enumerate(mutations):
                output = Path(temporary) / f"mutation-{index}"
                host_run(output, options, mutation)
                shutil.rmtree(output)
                print(f"Rejected mutation: {mutation[0]}", flush=True)
            print(f"x86 IOMMU units: {len(mutations)} mutations rejected", flush=True)


if __name__ == "__main__":
    main()
