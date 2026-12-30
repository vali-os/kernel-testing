#!/usr/bin/env python3
"""Test the VT-d backend (kernel/arch/x86/iommu/vtd) on the host.

The backend runs against a register model of a VT-d unit, with the real
generic DMA unit, table memory pool, unit lifecycle, page table builder,
mapping steps, SystemMemory and MemoryStack. The model translates device
accesses through the tables the backend wrote, with a context cache and an
IOTLB that keep old answers until they are invalidated. The production
sources and the tests are copied into a temporary tree, so a mutation never
touches the working tree. The test is built with the address and undefined
behaviour sanitizers and -Werror. Then every production source of the
backend is compiled for amd64-uml-vali with the kernel's flags, and every
header is checked on its own.

--mutation-check breaks the backend in copies, one change at a time. A copy
counts as rejected only when the test stops at an assertion, with no
sanitizer report.
"""
import argparse
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
VTD = Path("kernel/arch/x86/iommu/vtd")
X86_IOMMU = Path("kernel/arch/x86/iommu")
IOMMU = Path("kernel/memory/dma/iommu")
DMA = Path("kernel/memory/dma")
TESTS = Path("testing/vtd")
TEST_SOURCES = ("model.c", "register_model.c", "backend_test.c", "table_test.c", "context_test.c",
                "fault_test.c", "pass_through_test.c")
BACKEND_SOURCES = ("unit.c", "queue.c", "table.c", "context.c", "fault.c")
MUTEX = """#ifndef __VALI_MUTEX_H__
#define __VALI_MUTEX_H__
#include <pthread.h>
typedef struct { pthread_mutex_t Native; } Mutex_t;
#define MUTEX_FLAG_PLAIN 0
void MutexConstruct(Mutex_t*, unsigned int);
void MutexDestruct(Mutex_t*);
void MutexLock(Mutex_t*);
void MutexUnlock(Mutex_t*);
#endif
"""

# (name, path, before, after). "before" must occur exactly once.
MUTATIONS = (
    # Probe.
    ("queue not required", VTD / "unit.c",
     "if ((unit->ExtendedCapability & VTD_ECAP_QUEUED) == 0) {", "if (false) {"),
    ("table depth not required", VTD / "unit.c",
     "if ((capability & (VTD_CAP_TABLE_39BIT | VTD_CAP_TABLE_48BIT)) == 0) {", "if (false) {"),
    ("write buffer flushes accepted", VTD / "unit.c",
     "if ((capability & VTD_CAP_WRITE_BUFFER) != 0) {", "if (false) {"),
    ("reserved domain count accepted", VTD / "unit.c",
     "if ((capability & VTD_CAP_DOMAINS_MASK) > VTD_CAP_DOMAINS_MAX) {", "if (false) {"),
    ("fault records outside the window accepted", VTD / "unit.c",
     "if (faultEnd > unit->Description.RegisterLength) {",
     "if (unit->FaultRecordOffset > unit->Description.RegisterLength) {"),
    ("last fault record at the window end refused", VTD / "unit.c",
     "if (faultEnd > unit->Description.RegisterLength) {",
     "if (faultEnd >= unit->Description.RegisterLength) {"),
    ("all ones accepted", VTD / "unit.c",
     "if (capability == UINT64_MAX && unit->ExtendedCapability == UINT64_MAX) {", "if (false) {"),
    ("clflush not checked", VTD / "unit.c",
     "CpuHasFeatures(0, CPUID_FEAT_EDX_CLF | CPUID_FEAT_EDX_SSE2) != OS_EOK) {", "false) {"),
    ("clflush checked for coherent walks", VTD / "unit.c",
     "if ((unit->ExtendedCapability & VTD_ECAP_COHERENT) == 0 &&\n", "if (\n"),
    ("39-bit tables preferred", VTD / "unit.c",
     "if ((unit->Capability & VTD_CAP_TABLE_48BIT) != 0) {", "if ((unit->Capability & VTD_CAP_TABLE_39BIT) == 0) {"),
    ("address limit ignores the unit width", VTD / "unit.c",
     "widestAddress < unit->TableBits ? widestAddress : unit->TableBits", "unit->TableBits"),
    ("no interrupt range reserved", VTD / "unit.c",
     ",\n        .ReservedRangeCount = 1,\n        .ReservedRanges = {\n"
     "            { .First = VTD_INTERRUPT_RANGE_FIRST, .Last = VTD_INTERRUPT_RANGE_LAST }\n        }\n", "\n"),
    ("interrupt range starts too high", VTD / "registers.h",
     "#define VTD_INTERRUPT_RANGE_FIRST  0xFEE00000ULL", "#define VTD_INTERRUPT_RANGE_FIRST  0xFEE01000ULL"),
    ("interrupt range ends too low", VTD / "registers.h",
     "#define VTD_INTERRUPT_RANGE_LAST   0xFEEFFFFFULL", "#define VTD_INTERRUPT_RANGE_LAST   0xFEE00FFFULL"),
    # What firmware left running.
    ("firmware translation not seen", VTD / "unit.c",
     "        report.State = VTDFirmwareTranslating;", "        report.State = VTDFirmwareInUse;"),
    ("firmware translation not reported", VTD / "unit.c",
     "    *reportOut = report;\n", "    report.TranslationOn = false;\n    *reportOut = report;\n"),
    ("firmware queue not seen", VTD / "unit.c",
     "    } else if (report.QueueOn || report.RemappingOn || ", "    } else if (report.RemappingOn || "),
    ("firmware queue not reported", VTD / "unit.c",
     "    report.QueueOn = (globalStatus & VTD_GLOBAL_QUEUE) != 0;\n", ""),
    ("firmware interrupt remapping not seen", VTD / "unit.c",
     "    } else if (report.QueueOn || report.RemappingOn || ", "    } else if (report.QueueOn || "),
    ("firmware interrupt remapping reported as the queue", VTD / "unit.c",
     "    report.RemappingOn = (globalStatus & VTD_GLOBAL_REMAPPING) != 0;",
     "    report.RemappingOn = (globalStatus & VTD_GLOBAL_QUEUE) != 0;"),
    ("firmware protected memory not seen", VTD / "unit.c",
     "report.RemappingOn || report.ProtectedMemoryOn) {", "report.RemappingOn) {"),
    ("protected memory request not seen", VTD / "unit.c",
     "(VTD_PROTECTED_MEMORY_ENABLE | VTD_PROTECTED_MEMORY_STATUS)) != 0;", "VTD_PROTECTED_MEMORY_STATUS) != 0;"),
    ("protected memory status not seen", VTD / "unit.c",
     "(VTD_PROTECTED_MEMORY_ENABLE | VTD_PROTECTED_MEMORY_STATUS)) != 0;", "VTD_PROTECTED_MEMORY_ENABLE) != 0;"),
    ("reserved protected memory bits counted", VTD / "unit.c",
     "(protectedMemory & (VTD_PROTECTED_MEMORY_ENABLE | VTD_PROTECTED_MEMORY_STATUS)) != 0;",
     "protectedMemory != 0;"),
    # What the report says about the abilities of a unit.
    ("status register not reported", VTD / "unit.c", "    report.GlobalStatus = globalStatus;\n", ""),
    ("capability registers swapped in the report", VTD / "unit.c",
     "    report.Capability = __VTDRead64(registers, VTD_CAPABILITY);\n"
     "    report.ExtendedCapability = __VTDRead64(registers, VTD_EXTENDED_CAPABILITY);\n",
     "    report.Capability = __VTDRead64(registers, VTD_EXTENDED_CAPABILITY);\n"
     "    report.ExtendedCapability = __VTDRead64(registers, VTD_CAPABILITY);\n"),
    ("capabilities of all ones described", VTD / "unit.c",
     "    if (capability == UINT64_MAX && extendedCapability == UINT64_MAX) {", "    if (false) {"),
    ("one capability register of all ones not described", VTD / "unit.c",
     "    if (capability == UINT64_MAX && extendedCapability == UINT64_MAX) {",
     "    if (capability == UINT64_MAX || extendedCapability == UINT64_MAX) {"),
    ("queue not reported", VTD / "unit.c",
     "    report->HasQueue = (extendedCapability & VTD_ECAP_QUEUED) != 0;\n", ""),
    ("3 level tables not reported", VTD / "unit.c",
     "    report->Walks3Levels = (capability & VTD_CAP_TABLE_39BIT) != 0;\n", ""),
    ("4 level tables reported as 3 levels", VTD / "unit.c",
     "    report->Walks4Levels = (capability & VTD_CAP_TABLE_48BIT) != 0;",
     "    report->Walks4Levels = (capability & VTD_CAP_TABLE_39BIT) != 0;"),
    ("write buffer flushes not reported", VTD / "unit.c",
     "    report->NeedsBufferFlush = (capability & VTD_CAP_WRITE_BUFFER) != 0;\n", ""),
    ("pass through bit misplaced", VTD / "registers.h",
     "#define VTD_ECAP_PASS_THROUGH      (1ULL << 6)", "#define VTD_ECAP_PASS_THROUGH      (1ULL << 7)"),
    ("drain abilities swapped in the report", VTD / "unit.c",
     "    report->DrainsReads = (capability & VTD_CAP_DRAIN_READ) != 0;\n"
     "    report->DrainsWrites = (capability & VTD_CAP_DRAIN_WRITE) != 0;\n",
     "    report->DrainsReads = (capability & VTD_CAP_DRAIN_WRITE) != 0;\n"
     "    report->DrainsWrites = (capability & VTD_CAP_DRAIN_READ) != 0;\n"),
    ("report writes a register", VTD / "unit.c",
     "    *reportOut = report;\n",
     "    *reportOut = report;\n    __VTDWrite32(registers, VTD_FAULT_STATUS, VTD_FAULT_STATUS_CLEAR);\n"),
    ("failed read changes the report", VTD / "unit.c",
     "    registers = X86MapDevice(description->RegisterBase, description->RegisterLength);\n",
     "    *reportOut = report;\n"
     "    registers = X86MapDevice(description->RegisterBase, description->RegisterLength);\n"),
    ("protected memory register misplaced", VTD / "registers.h",
     "#define VTD_PROTECTED_MEMORY       0x064U", "#define VTD_PROTECTED_MEMORY       0x068U"),
    ("idle unit reported in use", VTD / "unit.c",
     "        report.State = VTDFirmwareIdle;", "        report.State = VTDFirmwareInUse;"),
    ("status of all ones used", VTD / "unit.c",
     "if (globalStatus == UINT32_MAX) {", "if (false) {"),
    ("unmapped registers read as idle", VTD / "unit.c",
     "        ERROR(\"VTDReadFirmwareState: mapping registers at %llx failed\", description->RegisterBase);\n"
     "        return OS_EOOM;", "        *reportOut = report;\n        return OS_EOK;"),
    ("firmware state description not checked", VTD / "unit.c",
     "    status = __CheckDescription(description);\n    if (status != OS_EOK) {\n        return status;\n    }\n\n"
     "    registers =", "    registers ="),
    ("physical limit ignores the host width", VTD / "unit.c",
     "unit->PhysicalLimit = __AddressLimit(unit->Description.HostAddressWidth);",
     "unit->PhysicalLimit = __AddressLimit(48);"),
    ("domain count off by one level", VTD / "unit.c",
     "1U << (4U + 2U * (uint32_t)", "1U << (2U + 2U * (uint32_t)"),
    ("caching mode not kept", VTD / "unit.c",
     "unit->CachingMode = (unit->Capability & VTD_CAP_CACHING_MODE) != 0;", "unit->CachingMode = false;"),
    ("narrow host width accepted", VTD / "unit.c",
     "if (description->HostAddressWidth < __MIN_HOST_ADDRESS_WIDTH ||", "if (false ||"),
    ("register window wrap accepted", VTD / "unit.c",
     "description->RegisterLength - 1U > UINT64_MAX - description->RegisterBase) {", "false) {"),
    # Start.
    ("firmware translation accepted", VTD / "unit.c",
     "if ((globalStatus & VTD_GLOBAL_TRANSLATION) != 0) {\n        ERROR(", "if (false) {\n        ERROR("),
    ("firmware interrupt remapping accepted", VTD / "unit.c",
     "if ((globalStatus & VTD_GLOBAL_REMAPPING) != 0) {", "if (false) {"),
    ("firmware queue accepted", VTD / "unit.c",
     "if ((globalStatus & VTD_GLOBAL_QUEUE) != 0) {", "if (false) {"),
    ("one-shot bits written back", VTD / "unit.c",
     "VTD_GLOBAL_STATUS) & ~VTD_GLOBAL_ONE_SHOT;", "VTD_GLOBAL_STATUS);"),
    ("fault records not freed", VTD / "unit.c",
     "for (uint32_t i = 0; i < unit->FaultRecordCount; i++) {", "for (uint32_t i = 0; i < 0; i++) {"),
    ("fault status not cleared", VTD / "unit.c",
     "    __VTDWrite32(unit->Base.Registers, VTD_FAULT_STATUS, VTD_FAULT_STATUS_CLEAR);\n", ""),
    ("fault interrupt not masked", VTD / "unit.c",
     "VTD_FAULT_CONTROL, VTD_FAULT_CONTROL_MASK);", "VTD_FAULT_CONTROL, 0);"),
    ("root table not flushed", VTD / "unit.c",
     "    if (!unit->CoherentWalks) {\n        X86CacheFlushRange", "    if (false) {\n        X86CacheFlushRange"),
    ("root table flushed for coherent walks", VTD / "unit.c",
     "    if (!unit->CoherentWalks) {\n        X86CacheFlushRange", "    if (true) {\n        X86CacheFlushRange"),
    ("no global invalidations at start", VTD / "unit.c",
     "    status = VTDQueueBatchRun(unit, &unit->StartupBatch, deadline);\n    if (status != OS_EOK) {\n"
     "        return status;\n    }\n", ""),
    ("translation never turned on", VTD / "unit.c",
     "    status = __RunCommand(unit, VTD_GLOBAL_TRANSLATION, __VTDSwitchOn, deadline);\n"
     "    if (status != OS_EOK) {\n        return status;\n    }\n", ""),
    ("status wait ignores the value", VTD / "unit.c",
     "unit->PendingStatusMask) ==\n            unit->PendingStatusValue) {", "unit->PendingStatusMask) ==\n            unit->PendingStatusMask) {"),
    ("idle check after the pool", VTD / "unit.c",
     "    status = __CheckIdle(unit);\n    if (status != OS_EOK) {\n        return status;\n    }\n\n"
     "    status = __AllocateControlMemory(unit);\n    if (status != OS_EOK) {\n"
     "        if (unit->Base.Memory.State == DMAIOMMUMemoryFailed) {\n"
     "            DMAIOMMUUnitBaseFail(&unit->Base, status);\n        }\n        return status;\n    }\n",
     "    status = __AllocateControlMemory(unit);\n    if (status != OS_EOK) {\n"
     "        if (unit->Base.Memory.State == DMAIOMMUMemoryFailed) {\n"
     "            DMAIOMMUUnitBaseFail(&unit->Base, status);\n        }\n        return status;\n    }\n\n"
     "    status = __CheckIdle(unit);\n    if (status != OS_EOK) {\n        return status;\n    }\n"),
    ("budget begins before the pool", VTD / "unit.c",
     "    status = __AllocateControlMemory(unit);\n    if (status != OS_EOK) {\n"
     "        if (unit->Base.Memory.State == DMAIOMMUMemoryFailed) {\n"
     "            DMAIOMMUUnitBaseFail(&unit->Base, status);\n        }\n        return status;\n    }\n\n"
     "    // Logs why it fails. VTDUnitDestroy frees the tables then.\n"
     "    status = VTDPassThroughWriteEntries(unit);\n"
     "    if (status != OS_EOK) {\n        return status;\n    }\n\n"
     "    // Nothing has been written to the unit yet. If the budget cannot begin,\n"
     "    // the start fails and VTDUnitDestroy frees the memory without a register\n"
     "    // write.\n"
     "    status = DMAIOMMUDeadlineBegin(DMA_IOMMU_WAIT_MAX_NS, &deadline);\n"
     "    if (status != OS_EOK) {\n        return status;\n    }\n",
     "    status = DMAIOMMUDeadlineBegin(DMA_IOMMU_WAIT_MAX_NS, &deadline);\n"
     "    if (status != OS_EOK) {\n        return status;\n    }\n\n"
     "    status = __AllocateControlMemory(unit);\n    if (status != OS_EOK) {\n"
     "        if (unit->Base.Memory.State == DMAIOMMUMemoryFailed) {\n"
     "            DMAIOMMUUnitBaseFail(&unit->Base, status);\n        }\n        return status;\n    }\n"
     "    status = VTDPassThroughWriteEntries(unit);\n"
     "    if (status != OS_EOK) {\n        return status;\n    }\n"),
    # Teardown.
    ("translation left on at teardown", VTD / "unit.c",
     "        unit->CloseProgress = VTDCloseTranslationIssued;\n        __IssueCommand(unit, VTD_GLOBAL_TRANSLATION, __VTDSwitchOff);\n",
     "        unit->CloseProgress = VTDCloseTranslationIssued;\n"),
    ("no last queue wait", VTD / "unit.c",
     "        status = VTDQueueBatchRun(unit, &unit->ShutdownBatch, deadline);\n"
     "        if (status != OS_EOK) {\n            return status;\n        }\n", ""),
    ("pending start command not awaited", VTD / "unit.c",
     "        if (unit->PendingStatusMask != 0) {\n            status = __WaitStatus(unit, deadline);",
     "        if (false) {\n            status = __WaitStatus(unit, deadline);"),
    ("software-only teardown needs the clock", VTD / "unit.c",
     "if (unit->StartProgress != VTDNoWrites && unit->CloseProgress != VTDCloseHardwareStopped) {",
     "if (unit->CloseProgress != VTDCloseHardwareStopped) {"),
    # The stop before a power-off or reset.
    ("stop leaves the translation bit set", VTD / "unit.c",
     "        globalStatus & ~(VTD_GLOBAL_ONE_SHOT | VTD_GLOBAL_TRANSLATION)\n",
     "        globalStatus & ~VTD_GLOBAL_ONE_SHOT\n"),
    ("stop writes the one-shot bits back", VTD / "unit.c",
     "        globalStatus & ~(VTD_GLOBAL_ONE_SHOT | VTD_GLOBAL_TRANSLATION)\n",
     "        globalStatus & ~VTD_GLOBAL_TRANSLATION\n"),
    ("stop turns everything off", VTD / "unit.c",
     "        globalStatus & ~(VTD_GLOBAL_ONE_SHOT | VTD_GLOBAL_TRANSLATION)\n",
     "        0\n"),
    ("stop writes to a unit that does not translate", VTD / "unit.c",
     "    globalStatus = __VTDRead32(unit->Base.Registers, VTD_GLOBAL_STATUS);\n    if ((globalStatus & VTD_GLOBAL_TRANSLATION) == 0) {\n",
     "    globalStatus = __VTDRead32(unit->Base.Registers, VTD_GLOBAL_STATUS);\n    if (false) {\n"),
    ("stop does not wait", VTD / "unit.c",
     "    while ((__VTDRead32(unit->Base.Registers, VTD_GLOBAL_STATUS) & VTD_GLOBAL_TRANSLATION) != 0) {\n", "    while (false) {\n"),
    ("stop reports a timeout as success", VTD / "unit.c",
     "        if (DMAIOMMUDeadlineExpired(&deadline)) {\n            return OS_ETIMEOUT;",
     "        if (DMAIOMMUDeadlineExpired(&deadline)) {\n            return OS_EOK;"),
    ("stop waits for a shorter time", VTD / "unit.c",
     "    );\n\n    status = DMAIOMMUDeadlineBegin(DMA_IOMMU_WAIT_MAX_NS, &deadline);",
     "    );\n\n    status = DMAIOMMUDeadlineBegin(DMA_IOMMU_WAIT_MAX_NS / 2U, &deadline);"),
    ("stop needs the clock before it writes", VTD / "unit.c",
     "    // The write comes before the clock is needed, so",
     "    if (DMAIOMMUDeadlineBegin(DMA_IOMMU_WAIT_MAX_NS, &deadline) != OS_EOK) {\n        return OS_ENOTSUPPORTED;\n    }\n"
     "    // The write comes before the clock is needed, so"),
    ("stop takes the unit mutex", VTD / "unit.c",
     "    globalStatus = __VTDRead32(unit->Base.Registers, VTD_GLOBAL_STATUS);\n    if ((globalStatus & VTD_GLOBAL_TRANSLATION) == 0) {\n",
     "    DMAIOMMUUnitLock(unit->Base.Backend);\n"
     "    globalStatus = __VTDRead32(unit->Base.Registers, VTD_GLOBAL_STATUS);\n    if ((globalStatus & VTD_GLOBAL_TRANSLATION) == 0) {\n"),
    ("stop checks the queue", VTD / "unit.c",
     "    while ((__VTDRead32(unit->Base.Registers, VTD_GLOBAL_STATUS) & VTD_GLOBAL_TRANSLATION) != 0) {\n",
     "    while ((__VTDRead32(unit->Base.Registers, VTD_GLOBAL_STATUS) & VTD_GLOBAL_TRANSLATION) != 0) {\n"
     "        if (VTDQueueCheck(unit) != OS_EOK) {\n            return OS_ECANCELLED;\n        }\n"),
    ("stop trusts the start progress", VTD / "unit.c",
     "    globalStatus = __VTDRead32(unit->Base.Registers, VTD_GLOBAL_STATUS);\n    if ((globalStatus & VTD_GLOBAL_TRANSLATION) == 0) {\n",
     "    globalStatus = __VTDRead32(unit->Base.Registers, VTD_GLOBAL_STATUS);\n"
     "    if (unit->StartProgress != VTDStartupComplete || (globalStatus & VTD_GLOBAL_TRANSLATION) == 0) {\n"),
    ("stop trusts the teardown progress", VTD / "unit.c",
     "    globalStatus = __VTDRead32(unit->Base.Registers, VTD_GLOBAL_STATUS);\n    if ((globalStatus & VTD_GLOBAL_TRANSLATION) == 0) {\n",
     "    globalStatus = __VTDRead32(unit->Base.Registers, VTD_GLOBAL_STATUS);\n"
     "    if (unit->CloseProgress != VTDCloseInitial || (globalStatus & VTD_GLOBAL_TRANSLATION) == 0) {\n"),
    ("stop waits for the pending command of the record", VTD / "unit.c",
     "    while ((__VTDRead32(unit->Base.Registers, VTD_GLOBAL_STATUS) & VTD_GLOBAL_TRANSLATION) != 0) {\n",
     "    while ((__VTDRead32(unit->Base.Registers, VTD_GLOBAL_STATUS) & unit->PendingStatusMask) != unit->PendingStatusValue) {\n"),
    ("stop records its command", VTD / "unit.c",
     "    // The write comes before the clock is needed, so",
     "    unit->PendingStatusMask = VTD_GLOBAL_TRANSLATION;\n    // The write comes before the clock is needed, so"),
    ("stop records its progress", VTD / "unit.c",
     "    // The write comes before the clock is needed, so",
     "    unit->CloseProgress = VTDCloseTranslationIssued;\n    // The write comes before the clock is needed, so"),
    ("stop logs nothing", VTD / "unit.c",
     "    DEBUG(\"VTDUnitStop: unit at %llx no longer translates\", unit->Description.RegisterBase);\n", ""),
    ("stop logs a unit that did not translate", VTD / "unit.c",
     "    globalStatus = __VTDRead32(unit->Base.Registers, VTD_GLOBAL_STATUS);\n    if ((globalStatus & VTD_GLOBAL_TRANSLATION) == 0) {\n",
     "    globalStatus = __VTDRead32(unit->Base.Registers, VTD_GLOBAL_STATUS);\n    if ((globalStatus & VTD_GLOBAL_TRANSLATION) == 0) {\n"
     "        DEBUG(\"VTDUnitStop: unit at %llx no longer translates\", unit->Description.RegisterBase);\n"),
    ("stop accepts a missing unit silently", VTD / "unit.c",
     "        ERROR(\"VTDUnitStop: missing unit\");\n        return OS_EINVALPARAMS;",
     "        return OS_EOK;"),
    # Queue.
    ("batch done before its wait", VTD / "queue.c",
     "unit->QueueCompleted >= batch->EndPosition", "unit->QueueCompleted + 2U >= batch->EndPosition"),
    ("submitted batch submitted again", VTD / "queue.c",
     "batch->State = VTDBatchSubmitted;", "batch->State = VTDBatchPrepared;"),
    ("full queue looks empty", VTD / "private.h",
     "#define VTD_QUEUE_CAPACITY (VTD_QUEUE_LENGTH - 1U)", "#define VTD_QUEUE_CAPACITY VTD_QUEUE_LENGTH"),
    ("status word not reset", VTD / "queue.c",
     "    words[waitIndex] = VTD_QUEUE_STATUS_WAITING;\n", ""),
    ("one status word for every wait", VTD / "queue.c",
     "unit->QueueStatus.PhysicalAddress + (uint64_t)waitIndex * sizeof(uint32_t);",
     "unit->QueueStatus.PhysicalAddress;"),
    ("no status write asked for", VTD / "queue.c",
     "VTD_DESC_WAIT | VTD_DESC_WAIT_STATUS_WRITE |", "VTD_DESC_WAIT |"),
    ("completion and time-out errors ignored", VTD / "queue.c",
     "if ((faultStatus & VTD_FAULT_STATUS_QUEUE_ERRORS) != 0) {",
     "if ((faultStatus & VTD_FAULT_STATUS_QUEUE_ERROR) != 0) {"),
    ("queue error keeps the unit", VTD / "queue.c",
     "        DMAIOMMUUnitBaseFail(&unit->Base, OS_EDEVFAULT);\n        return OS_ECANCELLED;\n    }\n    return OS_EOK;\n}",
     "        return OS_ECANCELLED;\n    }\n    return OS_EOK;\n}"),
    ("unknown status word taken as done", VTD / "queue.c",
     "if (value != VTD_QUEUE_STATUS_DONE) {", "if (false) {"),
    ("tail written without its shift", VTD / "queue.c",
     "tail << VTD_QUEUE_INDEX_SHIFT);", "tail);"),
    ("no barrier before the tail", VTD / "queue.c",
     "    __VTDBarrier();\n    unit->QueueSubmitted +=", "    unit->QueueSubmitted +="),
    ("read drain dropped", VTD / "queue.c",
     "        bits |= VTD_DESC_IOTLB_DRAIN_READ;\n", ""),
    ("drain without support", VTD / "queue.c",
     "if (unit->DrainReads) {", "if (true) {"),
    ("device invalidation is global", VTD / "queue.c",
     "VTD_DESC_CONTEXT | VTD_DESC_CONTEXT_DEVICE |", "VTD_DESC_CONTEXT | VTD_DESC_CONTEXT_GLOBAL |"),
    ("requester in the domain field", VTD / "queue.c",
     "((uint64_t)requesterID << VTD_DESC_SOURCE_SHIFT);", "((uint64_t)requesterID << 16);"),
    # Register constants.
    ("root pointer is not one-shot", VTD / "registers.h",
     "((1U << 30) | (1U << 29) | (1U << 27) | (1U << 24))", "((1U << 29) | (1U << 27) | (1U << 24))"),
    ("drain bits swapped", VTD / "registers.h",
     "#define VTD_DESC_IOTLB_DRAIN_WRITE (1ULL << 6)", "#define VTD_DESC_IOTLB_DRAIN_WRITE (1ULL << 7)"),
    ("queue bit of interrupt remapping", VTD / "registers.h",
     "#define VTD_GLOBAL_QUEUE           (1U << 26)", "#define VTD_GLOBAL_QUEUE           (1U << 25)"),
    ("fault record offset unit", VTD / "registers.h",
     "#define VTD_FAULT_RECORD_FLAGS     12U", "#define VTD_FAULT_RECORD_FLAGS     8U"),
    # Table format.
    ("table entry without write", VTD / "table.c",
     "return tableAddress | VTD_PAGE_READ | VTD_PAGE_WRITE;", "return tableAddress | VTD_PAGE_READ;"),
    ("write-only leaf allows reads", VTD / "table.c",
     "if (direction != DMAFromDevice) {", "if (true) {"),
    ("read-only leaf allows writes", VTD / "table.c",
     "if (direction != DMAToDevice) {", "if (true) {"),
    ("page kind sets the snoop bit", VTD / "table.c",
     "    return pageAddress | permissions;",
     "    return pageAddress | permissions | (kind == DMAIOMMUPageDeviceRegister ? 0x800ULL : 0);"),
    ("large page taken as a table", VTD / "table.c",
     " &&\n           (entry & VTD_PAGE_LARGE) == 0;", ";"),
    ("table address keeps the high bits", VTD / "table.c",
     "return entry & VTD_PAGE_ADDRESS_MASK;", "return entry & ~0xFFFULL;"),
    ("3 level format for every unit", VTD / "table.c",
     "unit->TableLevels == 4U ? &g_format4Levels : &g_format3Levels;", "&g_format3Levels;"),
    ("4 level format for every unit", VTD / "table.c",
     "unit->TableLevels == 4U ? &g_format4Levels : &g_format3Levels;", "&g_format4Levels;"),
    ("table flush for coherent walks", VTD / "table.c",
     "unit->CoherentWalks ? NULL : __FlushTables;", "__FlushTables;"),
    ("no table flush", VTD / "table.c",
     "unit->CoherentWalks ? NULL : __FlushTables;", "NULL;"),
    ("page address bits too narrow", VTD / "registers.h",
     "#define VTD_PAGE_ADDRESS_MASK      0x000FFFFFFFFFF000ULL",
     "#define VTD_PAGE_ADDRESS_MASK      0x00000000FFFFF000ULL"),
    # Domain IDs.
    ("domain ID 0 not marked used", VTD / "unit.c", "    unit->DomainIDs[0] = 1ULL;\n", ""),
    ("last domain ID never used", VTD / "table.c",
     "id < unit->DomainCount; id++", "id + 1U < unit->DomainCount; id++"),
    ("domain ID kept after destroy", VTD / "table.c",
     "    unit->DomainIDs[space->DomainID / 64U] &= ~(1ULL << (space->DomainID % 64U));\n", ""),
    # Mappings.
    ("mapping invalidates domain 1", VTD / "table.c",
     "VTDQueueBatchPrepareDomain(space->Unit, batch, space->DomainID);",
     "VTDQueueBatchPrepareDomain(space->Unit, batch, 1);"),
    ("mapping invalidation not run", VTD / "table.c",
     "    return VTDQueueBatchRun(space->Unit, batch, deadline);", "    return OS_EOK;"),
    ("submitted batch not waiting", VTD / "table.c",
     "return batch->State == VTDBatchSubmitted;", "return false;"),
    ("queue not checked before leaves", VTD / "table.c",
     "return VTDQueueCheck(space->Unit);", "return OS_EOK;"),
    ("space with a connection freed", VTD / "table.c",
     "if (space->Connection != NULL || space->Table.MappingCount != 0) {",
     "if (space->Table.MappingCount != 0) {"),
    ("space with a mapping freed", VTD / "table.c",
     "if (space->Connection != NULL || space->Table.MappingCount != 0) {",
     "if (space->Connection != NULL) {"),
    # Requester reservations.
    ("requester above 16 bits accepted", VTD / "context.c",
     "if (requesterID > VTD_MAX_REQUESTER_ID) {", "if (false) {"),
    ("reserved requester accepted", VTD / "context.c",
     "if (__IsReserved(unit, (uint16_t)requesterID)) {", "if (false) {"),
    ("listed twice accepted", VTD / "context.c",
     "if (hardwareIDs[previous] == requesterID) {", "if (false) {"),
    ("too many requesters accepted", VTD / "context.c",
     "hardwareIDCount > VTD_MAX_HARDWARE_IDS) {", "hardwareIDCount > VTD_MAX_HARDWARE_IDS + 1U) {"),
    ("failed prepare keeps its pages", VTD / "context.c",
     "cleanupStatus = __FreeNewContextTables(unit, newBuses, newBusCount);", "cleanupStatus = OS_EOK;"),
    ("requesters kept after destroy", VTD / "context.c",
     "        __Release(unit, connection->RequesterIDs[index]);\n", ""),
    ("connection kept in the space after destroy", VTD / "context.c",
     "    space->Connection = NULL;\n", ""),
    ("second connection of a space accepted", VTD / "context.c",
     "    if (space->Connection != NULL) {\n        WARNING(\"VTDHardwareIDsPrepare", "    if (false) {\n        WARNING(\"VTDHardwareIDsPrepare"),
    ("connected connection destroyed", VTD / "context.c",
     "if ((connection->Phase != VTDConnectionPrepared && connection->Phase != VTDConnectionDisconnected) ||",
     "if (false ||"),
    ("connection destroyed through another space", VTD / "context.c",
     " ||\n        space->Connection != connection) {", ") {"),
    ("missing context table linked", VTD / "context.c",
     "    if (table->State != VTDContextTableAllocated) {", "    if (false) {"),
    # Root and context entries.
    ("context table not flushed before linking", VTD / "context.c",
     "    VTDTableFlush(unit, table->Block.VirtualAddress, table->Block.Length);\n", ""),
    ("root entry without present bit", VTD / "context.c",
     "root[0] = table->Block.PhysicalAddress | VTD_ROOT_ENTRY_PRESENT;", "root[0] = table->Block.PhysicalAddress;"),
    ("root entry not flushed", VTD / "context.c",
     "    VTDTableFlush(unit, (const void*)root, VTD_ROOT_ENTRY_WORDS * sizeof(uint64_t));\n", ""),
    ("present bit written before word 1", VTD / "context.c",
     "    entry[1] = VTD_CONTEXT_WIDTH(tableLevels) | ((uint64_t)domainID << VTD_CONTEXT_DOMAIN_SHIFT);\n"
     "    __VTDBarrier();\n"
     "    entry[0] = target | VTD_CONTEXT_PRESENT;\n",
     "    entry[0] = target | VTD_CONTEXT_PRESENT;\n"
     "    __VTDBarrier();\n"
     "    entry[1] = VTD_CONTEXT_WIDTH(tableLevels) | ((uint64_t)domainID << VTD_CONTEXT_DOMAIN_SHIFT);\n"),
    ("context entry not flushed", VTD / "context.c",
     "    entry[0] = target | VTD_CONTEXT_PRESENT;\n"
     "    VTDTableFlush(unit, (const void*)entry, VTD_CONTEXT_WORDS * sizeof(uint64_t));\n",
     "    entry[0] = target | VTD_CONTEXT_PRESENT;\n"),
    ("4 level width for every unit", VTD / "context.c",
     "            space->Unit->TableLevels,\n", "            4U,\n"),
    ("width field off by one", VTD / "registers.h",
     "#define VTD_CONTEXT_WIDTH(levels)  ((uint64_t)(levels) - 2U)",
     "#define VTD_CONTEXT_WIDTH(levels)  ((uint64_t)(levels) - 1U)"),
    ("domain ID in the wrong bits", VTD / "registers.h",
     "#define VTD_CONTEXT_DOMAIN_SHIFT   8U", "#define VTD_CONTEXT_DOMAIN_SHIFT   16U"),
    # Invalidations of connect and disconnect.
    ("connect names the space's domain", VTD / "context.c",
     "status = __InvalidateRequesters(space, connection, 0, &deadline);",
     "status = __InvalidateRequesters(space, connection, space->DomainID, &deadline);"),
    ("disconnect names domain 0", VTD / "context.c",
     "status = __InvalidateRequesters(space, connection, space->DomainID, &deadline);",
     "status = __InvalidateRequesters(space, connection, 0, &deadline);"),
    ("device batch without IOTLB invalidation", VTD / "queue.c",
     "    batch->Count = 2;\n\n    // The function mask", "    batch->Count = 1;\n\n    // The function mask"),
    ("device batch IOTLB of the context domain", VTD / "queue.c",
     "__DrainBits(unit) |\n        ((uint64_t)domainID << VTD_DESC_DOMAIN_SHIFT);\n}\n\noserr_t",
     "__DrainBits(unit) |\n        ((uint64_t)contextDomainID << VTD_DESC_DOMAIN_SHIFT);\n}\n\noserr_t"),
    ("present bits not cleared", VTD / "context.c",
     "entry[0] = entry[0] & ~VTD_CONTEXT_PRESENT;", "entry[0] = entry[0];"),
    ("word 1 cleared before the present bit", VTD / "context.c",
     "entry[0] = entry[0] & ~VTD_CONTEXT_PRESENT;", "entry[1] = 0;"),
    ("cleared present bits not flushed", VTD / "context.c",
     "    entry[0] = entry[0] & ~VTD_CONTEXT_PRESENT;\n    __VTDBarrier();\n"
     "    VTDTableFlush(unit, (const void*)entry, VTD_CONTEXT_WORDS * sizeof(uint64_t));\n",
     "    entry[0] = entry[0] & ~VTD_CONTEXT_PRESENT;\n    __VTDBarrier();\n"),
    ("entries kept after disconnect", VTD / "context.c",
     "    for (uint32_t index = 0; index < connection->Count; index++) {\n"
     "        __ClearContextEntry(unit, connection->RequesterIDs[index]);\n    }\n", ""),
    ("cleared entries not flushed", VTD / "context.c",
     "    entry[1] = 0;\n    VTDTableFlush(unit, (const void*)entry, VTD_CONTEXT_WORDS * sizeof(uint64_t));\n",
     "    entry[1] = 0;\n"),
    ("disconnect waits for connect's batch", VTD / "context.c",
     "        memset(&connection->Batch, 0, sizeof(connection->Batch));\n", ""),
    # Fault records (fault.c and its register constants).
    ("overflow not reported", VTD / "fault.c",
     "if ((faultStatus & VTD_FAULT_STATUS_OVERFLOW) != 0) {", "if (false) {"),
    ("overflow not cleared", VTD / "fault.c",
     "        __VTDWrite32(unit->Base.Registers, VTD_FAULT_STATUS, VTD_FAULT_STATUS_OVERFLOW);\n", ""),
    ("overflow cleared with the queue error bits", VTD / "fault.c",
     "__VTDWrite32(unit->Base.Registers, VTD_FAULT_STATUS, VTD_FAULT_STATUS_OVERFLOW);",
     "__VTDWrite32(unit->Base.Registers, VTD_FAULT_STATUS, VTD_FAULT_STATUS_CLEAR);"),
    ("records read without a pending fault", VTD / "fault.c",
     "if ((faultStatus & VTD_FAULT_STATUS_PENDING) != 0) {", "if (true) {"),
    ("walk starts at record 0", VTD / "fault.c",
     "uint32_t           first = (faultStatus >> VTD_FAULT_STATUS_INDEX_SHIFT) & VTD_FAULT_STATUS_INDEX_MASK;",
     "uint32_t           first = 0;"),
    ("walk stops at the first free record", VTD / "fault.c",
     "        if ((record.Flags & VTD_FAULT_RECORD_FAULT) == 0) {\n            continue;",
     "        if ((record.Flags & VTD_FAULT_RECORD_FAULT) == 0) {\n            break;"),
    ("capacity ignored", VTD / "fault.c",
     "step < unit->FaultRecordCount && written < capacity; step++", "step < unit->FaultRecordCount; step++"),
    ("record freed before it is read", VTD / "fault.c",
     "        record.Source = __VTDRead32(unit->Base.Registers, offset + VTD_FAULT_RECORD_SOURCE);\n"
     "        record.Address = __VTDRead64(unit->Base.Registers, offset + VTD_FAULT_RECORD_ADDRESS);\n"
     "        __VTDWrite32(unit->Base.Registers, offset + VTD_FAULT_RECORD_FLAGS, VTD_FAULT_RECORD_FAULT);\n",
     "        __VTDWrite32(unit->Base.Registers, offset + VTD_FAULT_RECORD_FLAGS, VTD_FAULT_RECORD_FAULT);\n"
     "        record.Source = __VTDRead32(unit->Base.Registers, offset + VTD_FAULT_RECORD_SOURCE);\n"
     "        record.Address = __VTDRead64(unit->Base.Registers, offset + VTD_FAULT_RECORD_ADDRESS);\n"),
    ("record not freed", VTD / "fault.c",
     "        __VTDWrite32(unit->Base.Registers, offset + VTD_FAULT_RECORD_FLAGS, VTD_FAULT_RECORD_FAULT);\n", ""),
    ("direction swapped", VTD / "fault.c",
     "? DMA_IOMMU_FAULT_READ : DMA_IOMMU_FAULT_WRITE;", "? DMA_IOMMU_FAULT_WRITE : DMA_IOMMU_FAULT_READ;"),
    ("root entry reason not NoRoute", VTD / "fault.c",
     "        case VTD_FAULT_ROOT_NOT_PRESENT:\n", ""),
    ("context entry reason not NoRoute", VTD / "fault.c",
     "        case VTD_FAULT_CONTEXT_NOT_PRESENT:\n", ""),
    ("address range reason not AddressRange", VTD / "fault.c",
     "            fault->Kind = DMAIOMMUFaultAddressRange;", "            fault->Kind = DMAIOMMUFaultOther;"),
    ("refused write not looked up", VTD / "fault.c",
     "        case VTD_FAULT_WRITE_REFUSED:\n", ""),
    ("refused read not looked up", VTD / "fault.c",
     "        case VTD_FAULT_READ_REFUSED:\n            fault->Kind", "            fault->Kind"),
    ("unknown reason not Other", VTD / "fault.c",
     "            fault->Kind = DMAIOMMUFaultOther;\n            break;\n    }",
     "            fault->Kind = DMAIOMMUFaultNoMapping;\n            break;\n    }"),
    ("lookup answer inverted", VTD / "fault.c",
     "? DMAIOMMUFaultNoMapping : DMAIOMMUFaultPermission;", "? DMAIOMMUFaultPermission : DMAIOMMUFaultNoMapping;"),
    ("lookup takes the first connected space", VTD / "fault.c",
     "if (connection->RequesterIDs[index] == requesterID) {", "if (true) {"),
    ("requester without a space is Permission", VTD / "fault.c",
     "    if (space == NULL) {\n        return DMAIOMMUFaultNoMapping;", "    if (space == NULL) {\n        return DMAIOMMUFaultPermission;"),
    ("failed lookup is NoMapping", VTD / "fault.c",
     "        return DMAIOMMUFaultOther;\n    }\n    return entry", "        return DMAIOMMUFaultNoMapping;\n    }\n    return entry"),
    ("poll ignores queue errors", VTD / "fault.c",
     "    status = VTDQueueCheck(unit);\n", "    status = OS_EOK;\n"),
    ("records of firmware read", VTD / "fault.c",
     "if (unit->StartProgress < VTDFaultsCleared) {", "if (false) {"),
    ("record index in the wrong bits", VTD / "registers.h",
     "#define VTD_FAULT_STATUS_INDEX_SHIFT   8U", "#define VTD_FAULT_STATUS_INDEX_SHIFT   16U"),
    ("type bit misplaced", VTD / "registers.h",
     "#define VTD_FAULT_RECORD_READ      (1U << 30)", "#define VTD_FAULT_RECORD_READ      (1U << 29)"),
    ("requester read from the address", VTD / "registers.h",
     "#define VTD_FAULT_RECORD_SOURCE    8U", "#define VTD_FAULT_RECORD_SOURCE    4U"),
    # The list of functions that are passed through.
    ("list of twice the same function accepted", VTD / "unit.c",
     "            if (requesterIDs[previous] == requesterIDs[index]) {", "            if (false) {"),
    ("empty list accepted", VTD / "unit.c",
     "requesterIDs == NULL || count == 0 || count > VTD_MAX_PASS_THROUGH) {",
     "requesterIDs == NULL || count > VTD_MAX_PASS_THROUGH) {"),
    ("list accepted after the start", VTD / "unit.c",
     "    if (atomic_load(&unit->Base.State) != DMAIOMMUUnitBaseProbed || list->Count != 0) {",
     "    if (list->Count != 0) {"),
    ("second list accepted", VTD / "unit.c",
     "    if (atomic_load(&unit->Base.State) != DMAIOMMUUnitBaseProbed || list->Count != 0) {",
     "    if (atomic_load(&unit->Base.State) != DMAIOMMUUnitBaseProbed) {"),
    ("pass through ability not checked", VTD / "unit.c",
     "    if ((unit->ExtendedCapability & VTD_ECAP_PASS_THROUGH) == 0) {", "    if (false) {"),
    ("no warning for a unit without the ability", VTD / "unit.c",
     "        __WarnFunctions(unit, \"can't pass through and refuses these functions\", requesterIDs, count);\n", ""),
    ("unit without the ability loses a domain ID", VTD / "unit.c",
     "    if ((unit->ExtendedCapability & VTD_ECAP_PASS_THROUGH) == 0) {",
     "    unit->DomainIDs[0] |= 1ULL << VTD_PASS_THROUGH_DOMAIN_ID;\n"
     "    if ((unit->ExtendedCapability & VTD_ECAP_PASS_THROUGH) == 0) {"),
    ("domain ID of the pass through entries given to a space", VTD / "unit.c",
     "    unit->DomainIDs[0] |= 1ULL << VTD_PASS_THROUGH_DOMAIN_ID;\n", ""),
    ("every unit keeps a domain ID back", VTD / "unit.c",
     "    unit->DomainIDs[0] = 1ULL;\n", "    unit->DomainIDs[0] = 3ULL;\n"),
    # The pass through entries of the start.
    ("no pass through entries at start", VTD / "unit.c",
     "    status = VTDPassThroughWriteEntries(unit);\n", "    status = OS_EOK;\n"),
    ("pass through entries written after the start", VTD / "unit.c",
     "    status = VTDPassThroughWriteEntries(unit);\n    if (status != OS_EOK) {\n        return status;\n    }\n\n"
     "    // Nothing has been written to the unit yet. If the budget cannot begin,\n"
     "    // the start fails and VTDUnitDestroy frees the memory without a register\n"
     "    // write.\n"
     "    status = DMAIOMMUDeadlineBegin(DMA_IOMMU_WAIT_MAX_NS, &deadline);\n"
     "    if (status != OS_EOK) {\n        return status;\n    }\n\n"
     "    status = __StartHardware(unit, &deadline);\n",
     "    status = DMAIOMMUDeadlineBegin(DMA_IOMMU_WAIT_MAX_NS, &deadline);\n"
     "    if (status != OS_EOK) {\n        return status;\n    }\n\n"
     "    status = __StartHardware(unit, &deadline);\n"
     "    if (status == OS_EOK) {\n        status = VTDPassThroughWriteEntries(unit);\n    }\n"),
    ("budget begins before the pass through entries", VTD / "unit.c",
     "    status = VTDPassThroughWriteEntries(unit);\n    if (status != OS_EOK) {\n        return status;\n    }\n\n"
     "    // Nothing has been written to the unit yet. If the budget cannot begin,\n"
     "    // the start fails and VTDUnitDestroy frees the memory without a register\n"
     "    // write.\n"
     "    status = DMAIOMMUDeadlineBegin(DMA_IOMMU_WAIT_MAX_NS, &deadline);\n",
     "    status = DMAIOMMUDeadlineBegin(DMA_IOMMU_WAIT_MAX_NS, &deadline);\n"
     "    if (status != OS_EOK) {\n        return status;\n    }\n"
     "    status = VTDPassThroughWriteEntries(unit);\n"),
    ("no warning about functions that are passed through", VTD / "unit.c",
     "    if (unit->PassThrough.Count != 0) {\n", "    if (false) {\n"),
    ("warning of the start without a list", VTD / "unit.c",
     "    if (unit->PassThrough.Count != 0) {\n", "    if (true) {\n"),
    ("warning names only the first function", VTD / "unit.c",
     "            unit->PassThrough.Count\n", "            1\n"),
    ("only the first function passed through", VTD / "context.c",
     "    for (uint32_t index = 0; index < list->Count; index++) {",
     "    for (uint32_t index = 0; index < list->Count && index < 1; index++) {"),
    ("pass through type misplaced", VTD / "registers.h",
     "#define VTD_CONTEXT_PASS_THROUGH   (2ULL << 2)", "#define VTD_CONTEXT_PASS_THROUGH   (1ULL << 2)"),
    ("pass through entry with the depth of the domains", VTD / "context.c",
     "            __MostTableLevels(unit),\n", "            unit->TableLevels,\n"),
    ("5 level tables not seen", VTD / "registers.h",
     "#define VTD_CAP_TABLE_57BIT        (0x8ULL << 8)", "#define VTD_CAP_TABLE_57BIT        (0x10ULL << 8)"),
    ("4 level width for every pass through entry", VTD / "context.c",
     "(unit->Capability & VTD_CAP_TABLE_48BIT) != 0 ? 4 : 3;", "4;"),
    ("pass through entries with another domain ID", VTD / "private.h",
     "#define VTD_PASS_THROUGH_DOMAIN_ID 1U", "#define VTD_PASS_THROUGH_DOMAIN_ID 2U"),
    # The connect of a function that is passed through.
    ("new entry written over the pass through entry", VTD / "context.c",
     "    __BlockPassThrough(space->Unit, connection);\n", ""),
    ("present bit of the pass through entry not cleared", VTD / "context.c",
     "        __ClearPresentBit(unit, connection->RequesterIDs[index]);\n        *state", "        *state"),
    ("pass through entry cleared at once", VTD / "context.c",
     "        __ClearPresentBit(unit, connection->RequesterIDs[index]);\n        *state",
     "        __ClearContextEntry(unit, connection->RequesterIDs[index]);\n        *state"),
    ("old entry dropped with domain ID 0", VTD / "context.c",
     "            VTD_PASS_THROUGH_DOMAIN_ID,\n            VTD_PASS_THROUGH_DOMAIN_ID,\n            deadline",
     "            0,\n            VTD_PASS_THROUGH_DOMAIN_ID,\n            deadline"),
    ("translations of the old entry not dropped", VTD / "context.c",
     "            VTD_PASS_THROUGH_DOMAIN_ID,\n            VTD_PASS_THROUGH_DOMAIN_ID,\n            deadline",
     "            VTD_PASS_THROUGH_DOMAIN_ID,\n            connection->Space->DomainID,\n            deadline"),
    ("connect goes on without the unit's answer", VTD / "context.c",
     "        status = __RemovePassThrough(space->Unit, connection, &deadline);\n        if (status != OS_EOK) {\n",
     "        status = __RemovePassThrough(space->Unit, connection, &deadline);\n        if (false) {\n"),
    ("rest of the pass through entry kept", VTD / "context.c",
     "        __ClearContextEntry(unit, requesterID);\n", ""),
    ("function passed through again after its connect", VTD / "context.c",
     "        *state = VTDPassThroughEnded;\n", "        *state = VTDPassThroughPresent;\n"),
    ("functions behind one that is not passed through skipped", VTD / "context.c",
     "        if (state == NULL || *state != VTDPassThroughClearing) {\n            continue;",
     "        if (state == NULL || *state != VTDPassThroughClearing) {\n            break;"),
    ("only the first function of a connection blocked", VTD / "context.c",
     "        if (state == NULL || *state != VTDPassThroughPresent) {\n            continue;",
     "        if (state == NULL || *state != VTDPassThroughPresent) {\n            break;"),
    ("disconnect submits the batch of connect again", VTD / "context.c",
     "    if (connection->Batch.State != VTDBatchSubmitted) {", "    if (true) {"),
    ("disconnect does not finish the removal", VTD / "context.c",
     "        status = __RemovePassThrough(unit, connection, &deadline);\n", "        status = OS_EOK;\n"),
    ("phase of the removal kept after it", VTD / "context.c",
     "        connection->Phase = VTDConnectionPrepared;\n", ""),
    ("no line about the end of the pass through", VTD / "context.c",
     "        DEBUG(\"__RemovePassThrough: VT-d unit at %llx no longer passes %02x:%02x.%x through\",\n"
     "              unit->Description.RegisterBase, __RequesterBus(requesterID),\n"
     "              __RequesterFunction(requesterID) >> 3, __RequesterFunction(requesterID) & 0x7U);\n", ""),
    # Unit teardown.
    ("context tables not freed with the unit", VTD / "unit.c",
     "        status = __FreePage(unit, &unit->ContextTables[bus].Block);\n"
     "        if (status != OS_EOK) {\n            return status;\n        }\n", ""),
)


def prepare(output, mutation):
    paths = list((ROOT / VTD).glob("*.[ch]")) + [ROOT / "kernel/arch/x86/cpu/include/x86/mmio.h",
                                                  ROOT / VTD / "include/x86/vtd.h"]
    paths += [ROOT / TESTS / name for name in TEST_SOURCES + ("model.h",)]
    paths += [ROOT / IOMMU / "backend" / name for name in ("memory.c", "deadline.c",
                                                           "mapping.c", "page-table.c",
                                                           "unit-base.c")]
    paths += [ROOT / IOMMU / name for name in ("unit.c", "unit_internal.h")]
    paths += [ROOT / DMA / "space" / name for name in ("private.h", "iova.h")]
    for source in paths:
        target = output / source.relative_to(ROOT)
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, target)
    (output / "mutex.h").write_text(MUTEX)
    if mutation:
        name, path, before, after = mutation
        source = (output / path).read_text()
        assert source.count(before) == 1, (name, source.count(before))
        (output / path).write_text(source.replace(before, after))


def build(output):
    flags = [os.environ.get("CC", "clang"), "-std=c11", "-DVALI", "-fms-extensions",
             "-fasm-blocks", "-DKERNELAPI=", "-DKERNELABI=", "-DSERVICEAPI=static inline",
             "-DSERVICEABI=", "-DLIBC_KERNEL", "-D__LIBDS_KERNEL__", "-D__amd64__",
             '-DPRIuIN="zu"', '-DPRIiIN="zi"', '-DPRIxIN="zx"', "-DVTD_TEST",
             "-D_POSIX_C_SOURCE=200809L", "-include", str(output / "mutex.h"),
             "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
             # A mutation can leave a local variable or a helper unused.
             "-Wno-unused-variable", "-Wno-unused-but-set-variable", "-Wno-unused-function",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g", "-pthread"]
    flags += ["-I" + str(output / "kernel/arch/x86/cpu/include"),
              "-I" + str(output / "kernel/arch/x86/memory/include"),
              "-I" + str(output / VTD / "include"),
              "-I" + str(ROOT / "kernel/arch/x86/cpu/include"),
              "-I" + str(ROOT / "kernel/arch/x86/memory/include"),
              "-I" + str(ROOT / VTD / "include")]
    for directory in ("testing/include", "kernel/include", "librt/libos/include"):
        flags += ["-I" + str(ROOT / directory)]
    for directory in ("librt/libds/include", "librt/libddk/system/include", "boot/include"):
        flags += ["-isystem", str(ROOT / directory)]
    sources = [output / VTD / name for name in BACKEND_SOURCES]
    sources += [output / TESTS / name for name in TEST_SOURCES]
    sources += [output / IOMMU / "backend" / name for name in ("memory.c", "deadline.c", "mapping.c",
                                                               "page-table.c", "unit-base.c")]
    sources += [output / IOMMU / "unit.c"]
    sources += [ROOT / path for path in ("kernel/components/memory.c", "kernel/utils/memory_stack.c",
                                         "librt/libds/list.c")]
    binary = output / "vtd-backend-test"
    subprocess.run(flags + [str(path) for path in sources] +
                   ["-Wl,--wrap=SystemMemoryReleaseAllocation", "-o", str(binary)], check=True)
    return binary


def host_run(output, mutation=None):
    prepare(output, mutation)
    binary = build(output)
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
    flags = [os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang"),
             "--target=amd64-uml-vali", "-std=gnu11", "-fms-extensions", "-ffreestanding",
             "-nostdlibinc", "-O2", "-Wall", "-Werror", "-mno-sse", "-Wno-address-of-packed-member",
             "-D__LIBDS_KERNEL__", "-DLIBC_KERNEL"]
    for directory in ("kernel/include", "kernel/arch/x86/cpu/include",
                      "kernel/arch/x86/memory/include", "kernel/arch/x86/iommu/vtd/include",
                      "boot/include",
                      "librt/libc/include", "librt/libos/include",
                      "librt/libddk/system/include", "librt/libds/include"):
        flags += ["-I" + str(ROOT / directory)]
    for name in BACKEND_SOURCES:
        subprocess.run(flags + ["-c", str(ROOT / VTD / name), "-o", str(output / (name + ".obj"))],
                       check=True)
    headers = [ROOT / VTD / "include/x86/vtd.h", ROOT / VTD / "private.h", ROOT / VTD / "registers.h",
               ROOT / "kernel/arch/x86/cpu/include/x86/mmio.h"]
    for header in headers:
        source = output / "header.c"
        source.write_text('#include "' + str(header) + '"\n')
        subprocess.run(flags + ["-fsyntax-only", str(source)], check=True)
    print("VT-d: AMD64 production sources and standalone headers passed", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-vtd-") as temporary:
        host_run(Path(temporary) / "original")
        compile_target(Path(temporary))
        if args.mutation_check:
            for index, mutation in enumerate(MUTATIONS):
                host_run(Path(temporary) / f"mutation-{index}", mutation)
                print(f"Rejected mutation: {mutation[0]}", flush=True)
            print(f"VT-d: {len(MUTATIONS)} mutations rejected", flush=True)


if __name__ == "__main__":
    main()
