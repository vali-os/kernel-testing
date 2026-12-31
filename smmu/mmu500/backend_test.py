#!/usr/bin/env python3
"""Exercise the SMMU500 backend with real DMA/arena code and a delayed MMIO model."""
import argparse
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "testing"))
import arm64_modules

SHARED = Path(arm64_modules.module_dir("smmu-stage2"))
IOMMU = Path("kernel/memory/dma/iommu")
IOMMU_BACKEND = IOMMU / "backend"
BACKEND = Path(arm64_modules.module_dir("smmu-mmu500"))
TESTS = Path("testing/smmu/mmu500")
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


def prepare(output):
    # Mutations run on a source copy. Relative private includes retain their
    # normal layout; no build ever patches the working tree to inject a fault.
    paths = list((ROOT / BACKEND).rglob("*.[ch]")) + list((ROOT / TESTS).glob("*.[ch]"))
    paths += [ROOT / arm64_modules.source("smmu-stage2", "stage2.h"),
              ROOT / arm64_modules.source("smmu-stage2", "stage2-format.c"),
              ROOT / arm64_modules.source("smmu-stage2", "stage2-format.h"),
              ROOT / arm64_modules.source("platform", "smmu.h"),
              ROOT / arm64_modules.source("cpu", "mmio.h")]
    paths += [ROOT / IOMMU_BACKEND / name for name in ("memory.c", "deadline.c",
                                                       "mapping.c", "page-table.c",
                                                       "unit-base.c")]
    paths += [ROOT / IOMMU / name for name in ("unit.c", "unit_internal.h")]
    paths += [ROOT / ("kernel/memory/dma/space/" + name) for name in
              ("private.h", "translated.h", "iova.h")]
    paths += [ROOT / "testing/smmu/model_support.h"]
    for source in paths:
        target = output / source.relative_to(ROOT)
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, target)
    (output / "mutex.h").write_text(MUTEX)


def host_run(output, mutation=None):
    prepare(output)
    if mutation:
        name, path, before, after = mutation
        target = output / path
        source = target.read_text()
        assert source.count(before) == 1, (name, source.count(before))
        target.write_text(source.replace(before, after))
    flags = [os.environ.get("CC", "clang"), "-std=c11", "-DVALI", "-fms-extensions",
             "-fasm-blocks", "-DKERNELAPI=", "-DKERNELABI=", "-DSERVICEAPI=static inline",
             "-DSERVICEABI=", "-DLIBC_KERNEL", "-D__LIBDS_KERNEL__", "-DTEST_ARM64",
             "-U__amd64__", "-D__aarch64__", '-DPRIuIN="zu"', '-DPRIiIN="zi"', '-DPRIxIN="zx"',
             "-DSMMU500_TEST", "-D_POSIX_C_SOURCE=200809L", "-include", str(output / "mutex.h"),
             "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-unused-parameter",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g", "-pthread"]
    for directory in ("testing/include", "kernel/include", "librt/libos/include"):
        flags += ["-I" + str(ROOT / directory)]
    flags += arm64_modules.include_flags(root=output) + arm64_modules.include_flags()
    for directory in ("librt/libds/include", "librt/libddk/system/include", "boot/include"):
        flags += ["-isystem", str(ROOT / directory)]
    sources = list((output / BACKEND).glob("*.c")) + list((output / TESTS).glob("*.c"))
    sources += [output / arm64_modules.source("smmu-stage2", "stage2-format.c")]
    sources += [output / IOMMU_BACKEND / name for name in ("memory.c", "deadline.c", "mapping.c",
                                                           "page-table.c", "unit-base.c")]
    sources += [output / IOMMU / "unit.c"]
    sources += [ROOT / path for path in ("kernel/components/memory.c", "kernel/utils/memory_stack.c",
        "kernel/memory/dma/space/address.c", "kernel/memory/dma/space/direct.c",
        "kernel/memory/dma/space/translated.c", "kernel/memory/dma/space/iova.c",
        "librt/libds/rbtree.c", "librt/libds/list.c")]
    binary = output / "backend-test"
    subprocess.run(flags + [str(path) for path in sources] +
                   ["-Wl,--wrap=SystemMemoryReleaseAllocation", "-o", str(binary)], check=True)
    result = subprocess.run([str(binary)], timeout=60, capture_output=mutation is not None,
                            env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})
    if mutation is None:
        result.check_returncode()
    elif (result.returncode != -signal.SIGABRT or b"Assertion" not in result.stderr
          or b"AddressSanitizer" in result.stderr or b"runtime error:" in result.stderr):
        raise AssertionError(f"Mutation did not fail cleanly at an assertion: {mutation[0]}\n"
                             + (result.stdout + result.stderr).decode(errors="replace"))


def compile_target(output):
    flags = [os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang"),
             "--target=aarch64-uml-vali", "-std=gnu11", "-fms-extensions", "-ffreestanding",
             "-nostdlibinc", "-O2", "-Wall", "-Werror", "-march=armv8-a", "-mno-outline-atomics",
             "-D__LIBDS_KERNEL__", "-DLIBC_KERNEL"]
    for directory in ("kernel/include", "boot/include", "librt/libc/include", "librt/libos/include",
                      "librt/libddk/system/include", "librt/libds/include"):
        flags += ["-I" + str(ROOT / directory)]
    flags += arm64_modules.include_flags(root=output) + arm64_modules.include_flags()
    shared = [ROOT / arm64_modules.source("smmu-stage2", "stage2-format.c")]
    shared += [ROOT / IOMMU_BACKEND / name for name in ("memory.c", "deadline.c", "mapping.c",
                                                        "page-table.c", "unit-base.c")]
    for source in list((ROOT / BACKEND).glob("*.c")) + shared:
        subprocess.run(flags + ["-c", str(source), "-o", str(output / (source.stem + ".obj"))], check=True)
    for name in ("private", "registers"):
        header = output / "header.c"
        header.write_text('#include "' + str(ROOT / BACKEND / (name + ".h")) + '"\n')
        subprocess.run(flags + ["-fsyntax-only", str(header)], check=True)
    for public_header in ("smmu500", "smmu500-fwstate"):
        header = output / "header.c"
        header.write_text('#include <arm64/' + public_header + '.h>\n')
        subprocess.run(flags + ["-fsyntax-only", str(header)], check=True)
    for header_path in (arm64_modules.source("cpu", "mmio.h", absolute=True),
                        arm64_modules.source("smmu-stage2", "stage2-format.h", absolute=True)):
        header = output / "header.c"
        header.write_text('#include "' + header_path + '"\n')
        subprocess.run(flags + ["-fsyntax-only", str(header)], check=True)
    for name in ("backend", "boot-units", "deadline", "mapping", "memory", "page-table", "unit", "unit-base"):
        header = output / "header.c"
        header.write_text('#include <dma/iommu/' + name + '.h>\n')
        subprocess.run(flags + ["-fsyntax-only", str(header)], check=True)
    print("SMMU500: AArch64 production sources and standalone headers passed", flush=True)


def run_mutations(output):
    mutations = (
        ('require stage2', BACKEND / 'unit.c',
         '    TRACE("__Probe:', '    idr0 |= SMMU500_IDR0_STAGE2;\n    TRACE("__Probe:'),
        ('require coherent firmware', BACKEND / 'unit.c',
         'description->TableCoherent &&', 'true &&'),
        ('reserve no device addresses', BACKEND / 'unit.c',
         '.CompletionTimeoutNs = DMA_IOMMU_WAIT_MAX_NS\n',
         '.CompletionTimeoutNs = DMA_IOMMU_WAIT_MAX_NS,\n        .ReservedRangeCount = 1,\n'
         '        .ReservedRanges = { { 0xFEE00000ULL, 0xFEEFFFFFULL } }\n'),
        ('reject extended VMIDs', BACKEND / 'unit.c',
         '(idr0 & SMMU500_IDR0_EXVMIDS) != 0', 'false'),
        ('geometry from IDR1', BACKEND / 'unit.c',
         'unit->ContextBase = 1U << (unit->PageShift + pageIndex + 1U);',
         'unit->ContextBase = unit->Description.RegisterLength / 2;'),
        ('zero dedicated banks supported', BACKEND / 'unit.c',
         'unit->Stage2Count > unit->ContextCount', 'unit->Stage2Count == 0 || unit->Stage2Count > unit->ContextCount'),
        ('separate output limit', BACKEND / 'unit.c',
         'unit->Stage2.PhysicalLimit = (1ULL << addressBits[output]) - 1ULL;',
         'unit->Stage2.PhysicalLimit = unit->Stage2.AddressLimit;'),
        ('probe-only software destruction', BACKEND / 'unit.c',
         'unit->StartProgress != SMMU500NoWrites && unit->CloseProgress != SMMU500CloseMemory',
         'unit->CloseProgress != SMMU500CloseMemory'),
        ('budget begins after the pool', BACKEND / 'unit.c',
         '    status = DMAIOMMUMemoryInitialize(\n        &unit->Base.Memory,\n        ARM_SMMU_MEMORY_POOL_SIZE,\n'
         '        unit->Stage2.PhysicalLimit\n    );\n    if (status != OS_EOK) {\n'
         '        ERROR("__StartLocked: allocating control arena at %llx failed: %u",\n'
         '              unit->Description.RegisterBase, status);\n'
         '        if (unit->Base.Memory.State == DMAIOMMUMemoryFailed) {\n'
         '            DMAIOMMUUnitBaseFail(&unit->Base, status);\n        }\n        return status;\n    }\n\n'
         '    // Nothing has been written to the hardware yet. If the budget cannot\n'
         '    // begin, the start fails and SMMU500UnitDestroy frees the pool without\n'
         '    // stopping the hardware.\n'
         '    status = DMAIOMMUDeadlineBegin(DMA_IOMMU_WAIT_MAX_NS, &deadline);\n'
         '    if (status != OS_EOK) {\n        return status;\n    }\n',
         '    status = DMAIOMMUDeadlineBegin(DMA_IOMMU_WAIT_MAX_NS, &deadline);\n'
         '    if (status != OS_EOK) {\n        return status;\n    }\n\n'
         '    status = DMAIOMMUMemoryInitialize(\n        &unit->Base.Memory,\n        ARM_SMMU_MEMORY_POOL_SIZE,\n'
         '        unit->Stage2.PhysicalLimit\n    );\n    if (status != OS_EOK) {\n'
         '        ERROR("__StartLocked: allocating control arena at %llx failed: %u",\n'
         '              unit->Description.RegisterBase, status);\n'
         '        if (unit->Base.Memory.State == DMAIOMMUMemoryFailed) {\n'
         '            DMAIOMMUUnitBaseFail(&unit->Base, status);\n        }\n        return status;\n    }\n'),
        ('failed start Poll cannot report ready', IOMMU_BACKEND / 'unit-base.c',
         'if (status == OS_EOK && state == DMAIOMMUUnitBaseStartFailed) {', 'if (false) {'),
        ('deadline remains bounded', IOMMU_BACKEND / 'deadline.c',
         '>= deadline->Budget', '>= deadline->Budget * 2'),
        ('wait for hardware idle', BACKEND / 'context.c',
         'if ((active & SMMU500_SYNC_ACTIVE) == 0) {', 'if ((active & 0U) == 0) {'),
        ('save ticket once', BACKEND / 'context.c',
         'sync->Ticket = ++unit->SyncsSubmitted;', 'unit->SyncsSubmitted++;'),
        ('old ticket independent of new work', BACKEND / 'context.c',
         'if (sync->Ticket != 0 && sync->Ticket <= unit->SyncsCompleted) {', 'if (false) {'),
        ('counter overflow pins unit', BACKEND / 'context.c',
         'if (unit->SyncsSubmitted == UINT64_MAX) {', 'if (false) {'),
        ('completion fault resampled', BACKEND / 'context.c',
         'if (unit->StartProgress == SMMU500NoWrites) {', 'if (true) {'),
        ('table walks follow CPU caching', BACKEND / 'context.c',
         'if (unit->Base.Memory.Allocation.Cached) {', 'if (true) {'),
        ('TCR reserved high bit clear', BACKEND / 'context.c',
         'tcr = (unit->OutputEncoding << 16) |', 'tcr = (1U << 31) | (unit->OutputEncoding << 16) |'),
        ('nonzero VMID derived from bank', BACKEND / 'context.c',
         '        __SMMU500SpaceVMID(space),\n        SMMU500_CBAR_FIELDS',
         '        space->Bank,\n        SMMU500_CBAR_FIELDS'),
        ('disable the context bank', BACKEND / 'context.c',
         '            bankOffset + SMMU500_CB_SCTLR,\n            0,\n            SMMU500_SCTLR_FIELDS',
         '            bankOffset + SMMU500_CB_SCTLR,\n            1,\n            SMMU500_SCTLR_FIELDS'),
        # FC.3 fault sorting. Each one changes how a status is sorted, recorded
        # or cleared, and must be caught by fault_test.c or context_test.c.
        ('global check fails the unit', BACKEND / 'fault.c',
         '        captured.Write = snapshot.Write;\n        __FailForCapturedGlobal(unit, &captured, reason);\n        SpinlockReleaseIrq(&unit->FaultLock);\n        return OS_ECANCELLED;',
         '        captured.Write = snapshot.Write;\n        SpinlockReleaseIrq(&unit->FaultLock);\n        return OS_ECANCELLED;'),
        ('context check fails the unit', BACKEND / 'fault.c',
         '        __CheckContextFault(unit, bank);', '        (void)bank;'),
        ('unit failure clears only the bits read', BACKEND / 'fault.c',
         '__ClearStatus(unit, SMMU500_GFSR, status & SMMU500_GFSR_W1C);',
         '__ClearStatus(unit, SMMU500_GFSR, SMMU500_GFSR_W1C);'),
        ('unit failure clears the bank status', BACKEND / 'fault.c',
         '        __ClearStatus(unit, statusOffset, status & SMMU500_FSR_W1C);\n', ''),
        ('global device fault keeps the unit healthy', BACKEND / 'fault.c',
         '    if (entry == NULL) {\n        return "global faults lost', '    if (true) {\n        return "global faults lost'),
        ('context device fault keeps the unit healthy', BACKEND / 'fault.c',
         '    if (entry == NULL) {\n        return "context faults lost', '    if (true) {\n        return "context faults lost'),
        ('access flag fault fails the unit', BACKEND / 'fault.c',
         '~(SMMU500_FSR_ORDINARY | SMMU500_FSR_MULTI)', '~(SMMU500_FSR_ORDINARY | SMMU500_FSR_MULTI | SMMU500_FSR_AFF)'),
        # FC.4: an invalid context fault is a device fault. The mutant makes it
        # fail the unit again, as it did before FC.4.
        ('invalid context keeps the unit healthy', BACKEND / 'fault.c',
         '~(SMMU500_GFSR_ORDINARY | SMMU500_GFSR_MULTI)',
         '~((SMMU500_GFSR_ORDINARY & ~SMMU500_GFSR_ICF) | SMMU500_GFSR_MULTI)'),
        ('invalid context record carries the address', BACKEND / 'fault.c',
         '{ SMMU500_GFSR_ICF, DMAIOMMUFaultNoRoute, __FAULT_ADDRESS | __FAULT_DIRECTION },',
         '{ SMMU500_GFSR_ICF, DMAIOMMUFaultNoRoute, 0 },'),
        ('global record with the most detail first', BACKEND / 'fault.c',
         '    { SMMU500_GFSR_ICF, DMAIOMMUFaultNoRoute, __FAULT_ADDRESS | __FAULT_DIRECTION },\n'
         '    { SMMU500_GFSR_UUT, DMAIOMMUFaultNoRoute, 0 }',
         '    { SMMU500_GFSR_UUT, DMAIOMMUFaultNoRoute, 0 },\n'
         '    { SMMU500_GFSR_ICF, DMAIOMMUFaultNoRoute, __FAULT_ADDRESS | __FAULT_DIRECTION }'),
        # Only the check that runs after every checked write treats ICF as a
        # unit failure. Poll still sorts it as a device fault.
        ('checked writes leave an invalid context latched', BACKEND / 'fault.c',
         '    entry = __FindDeviceFault(g_globalFaults, SIZEOF_ARRAY(g_globalFaults), status);\n'
         '    reason = __GlobalFailureReason(entry, status);\n    if (reason != NULL) {\n'
         '        __ReadGlobalFault(unit, status, &snapshot);',
         '    entry = __FindDeviceFault(g_globalFaults, SIZEOF_ARRAY(g_globalFaults), status);\n'
         '    reason = (status & SMMU500_GFSR_ICF) != 0 ? "mutant" : __GlobalFailureReason(entry, status);\n'
         '    if (reason != NULL) {\n        __ReadGlobalFault(unit, status, &snapshot);'),
        ('stalled transaction fails the unit', BACKEND / 'fault.c',
         'if ((snapshot->Status & SMMU500_FSR_SS) != 0) {', 'if (false) {'),
        ('address size from a table fails the unit', BACKEND / 'fault.c',
         'return snapshot->Address <= unit->Stage2.AddressLimit;', 'return false;'),
        ('address size from the device keeps the unit healthy', BACKEND / 'fault.c',
         'return snapshot->Address <= unit->Stage2.AddressLimit;', 'return true;'),
        ('translation fault kind', BACKEND / 'fault.c',
         '{ SMMU500_FSR_TF,  DMAIOMMUFaultNoMapping,', '{ SMMU500_FSR_TF,  DMAIOMMUFaultOther,'),
        ('unsupported transaction kind', BACKEND / 'fault.c',
         '{ SMMU500_FSR_UUT, DMAIOMMUFaultOther,', '{ SMMU500_FSR_UUT, DMAIOMMUFaultPermission,'),
        ('direction from WNR', BACKEND / 'fault.c',
         'snapshot->Write ? DMA_IOMMU_FAULT_WRITE : DMA_IOMMU_FAULT_READ',
         'snapshot->Write ? DMA_IOMMU_FAULT_READ : DMA_IOMMU_FAULT_WRITE'),
        ('context direction from CB_FSYNR0', BACKEND / 'fault.c',
         '(snapshot->Syndrome & SMMU500_FSYNR0_WRITE) != 0', '(snapshot->Syndrome & SMMU500_GFSYNR0_WRITE) != 0'),
        ('context Stream ID from CBFRSYNRA', BACKEND / 'fault.c',
         'snapshot->StreamID = syndrome & SMMU500_CBFRSYNRA_SID;', 'snapshot->StreamID = (syndrome & 0U) | bank;'),
        ('global Stream ID from GFSYNR1', BACKEND / 'fault.c',
         '__SMMU500Read32(unit->Base.Registers, SMMU500_GFSYNR1) & SMMU500_GFSYNR1_SID',
         '__SMMU500Read32(unit->Base.Registers, SMMU500_GFSYNR0) & SMMU500_GFSYNR1_SID'),
        ('address only where defined', BACKEND / 'fault.c',
         'if ((entry->Fields & __FAULT_ADDRESS) != 0) {', 'if (true) {'),
        ('device faults are not logged', BACKEND / 'fault.c',
         '    __FillDeviceFault(entry, &snapshot, fault);\n    __ClearStatus(unit, statusOffset,',
         '    ERROR("device fault");\n    __FillDeviceFault(entry, &snapshot, fault);\n    __ClearStatus(unit, statusOffset,'),
        ('clear MULTI with a context device fault', BACKEND / 'fault.c',
         '(status & SMMU500_FSR_W1C) | SMMU500_FSR_MULTI);', 'status & SMMU500_FSR_W1C);'),
        ('clear MULTI with a global device fault', BACKEND / 'fault.c',
         '(status & SMMU500_GFSR_W1C) | SMMU500_GFSR_MULTI);', 'status & SMMU500_GFSR_W1C);'),
        ('checks never clear a device fault', BACKEND / 'fault.c',
         '        __FailForContextFault(unit, bank, &snapshot, reason);\n        SMMU500FaultDisableGlobalInterrupts(unit);\n    }\n    SpinlockReleaseIrq(&unit->FaultLock);\n}',
         '        __FailForContextFault(unit, bank, &snapshot, reason);\n        SMMU500FaultDisableGlobalInterrupts(unit);\n    }\n'
         '    __ClearStatus(unit, bankOffset + SMMU500_CB_FSR, status & SMMU500_FSR_W1C);\n    SpinlockReleaseIrq(&unit->FaultLock);\n}'),
        ('global check never clears a device fault', BACKEND / 'fault.c',
         '    if ((status & SMMU500_GFSR_W1C) == 0) {\n        SpinlockReleaseIrq(&unit->FaultLock);\n        return OS_EOK;\n    }',
         '    if ((status & SMMU500_GFSR_W1C) == 0) {\n        SpinlockReleaseIrq(&unit->FaultLock);\n        return OS_EOK;\n    }\n'
         '    __ClearStatus(unit, SMMU500_GFSR, status & SMMU500_GFSR_ORDINARY);'),
        ('capacity bounds bank reads', BACKEND / 'fault.c',
         'bank < unit->ContextCount && count < capacity;', 'bank < unit->ContextCount && count <= capacity;'),
        ('records survive a unit failure', BACKEND / 'fault.c',
         '    *countOut = count;\n    return DMAIOMMUUnitCheck',
         '    *countOut = DMAIOMMUUnitCheck(unit->Base.Backend) == OS_EOK ? count : 0;\n    return DMAIOMMUUnitCheck'),
        ('clear countOut on NULL unit', BACKEND / 'unit.c',
         '        if (countOut != NULL) {\n            *countOut = 0;\n        }\n', ''),
        ('clear countOut on invalid arguments', IOMMU_BACKEND / 'unit-base.c',
         '    if (countOut != NULL) {\n        *countOut = 0;\n    }\n', ''),
        ('reject zero capacity', IOMMU_BACKEND / 'unit-base.c',
         'countOut == NULL || capacity == 0) {', 'countOut == NULL) {'),
        ('read-only permission', SHARED / 'stage2-format.c',
         'if (direction != DMAToDevice) {', 'if (true) {'),
        ('write-only permission', SHARED / 'stage2-format.c',
         'if (direction != DMAFromDevice) {', 'if (true) {'),
        ('execute never', SHARED / 'stage2-format.c',
         'ARM_SMMU_S2_ACCESS_FLAG | ARM_SMMU_S2_EXECUTE_NEVER |', 'ARM_SMMU_S2_ACCESS_FLAG |'),
        ('record installed prefix', IOMMU_BACKEND / 'page-table.c',
         'mapping->InstalledBytes += DMA_IOMMU_PAGE_SIZE;', 'mapping->InstalledBytes += 2 * DMA_IOMMU_PAGE_SIZE;'),
        ('clear removed leaf', IOMMU_BACKEND / 'page-table.c',
         'status = __WriteEntry(table, leafTable, entrySize, leafIndex, DMA_IOMMU_PAGE_TABLE_EMPTY);', 'status = OS_EOK;'),
        ('complete removal invalidation', IOMMU_BACKEND / 'mapping.c',
         'mapping->Phase = DMAIOMMUTableMappingInvalidate;',
         'mapping->Phase = DMAIOMMUTableMappingRemoved; return OS_EOK;'),
        ('preserve clear phase on timeout', IOMMU_BACKEND / 'mapping.c',
         'status = __ClearLeaves(table, mapping, ops, space, &deadline);\n        if (status != OS_EOK) {',
         'status = __ClearLeaves(table, mapping, ops, space, &deadline);\n        if (false) {'),
        # The seams between the shared mapping steps and this backend.
        ('install sets up a new invalidation', IOMMU_BACKEND / 'mapping.c',
         'status = ops->Invalidate(space, invalidation, DMAIOMMUTableMappingInvalidationNew, &deadline);\n'
         '    if (status != OS_EOK) {\n        return __StepStopped("DMAIOMMUTableMappingInstall"',
         'status = ops->Invalidate(space, invalidation, DMAIOMMUTableMappingInvalidationContinue, &deadline);\n'
         '    if (status != OS_EOK) {\n        return __StepStopped("DMAIOMMUTableMappingInstall"'),
        ('remove sets up a new invalidation after the clear', IOMMU_BACKEND / 'mapping.c',
         '        start = DMAIOMMUTableMappingInvalidationNew;\n', ''),
        ('remove goes on with an invalidation an earlier call set up', IOMMU_BACKEND / 'mapping.c',
         '    start = DMAIOMMUTableMappingInvalidationContinue;\n    if',
         '    start = DMAIOMMUTableMappingInvalidationNew;\n    if'),
        ('remove waits only when IsWaiting says so', IOMMU_BACKEND / 'mapping.c',
         'if (ops->IsWaiting(invalidation)) {', 'if (true) {'),
        ('remove goes on with the install invalidation', IOMMU_BACKEND / 'mapping.c',
         'ops->Invalidate(space, invalidation, DMAIOMMUTableMappingInvalidationContinue, &deadline);\n            if',
         'ops->Invalidate(space, invalidation, DMAIOMMUTableMappingInvalidationNew, &deadline);\n            if'),
        ('Invalidate entry fills a new sync', BACKEND / 'table.c',
         'if (start == DMAIOMMUTableMappingInvalidationNew) {', 'if (false) {'),
        ('Invalidate entry fills only a new sync', BACKEND / 'table.c',
         'if (start == DMAIOMMUTableMappingInvalidationNew) {', 'if (true) {'),
        ('Invalidate entry runs the sync', BACKEND / 'table.c',
         '    return SMMU500SyncRun(space->Unit, sync, deadline);\n}',
         '    (void)deadline;\n    return OS_EOK;\n}'),
        ('IsWaiting entry only with a ticket', BACKEND / 'table.c',
         'return sync->Ticket != 0;', 'return sync != NULL;'),
        ('WaitReady entry set', BACKEND / 'table.c',
         '    .WaitReady = __MappingWaitReady,', '    .WaitReady = NULL,'),
        ('WaitReady entry waits for the global sync', BACKEND / 'table.c',
         '    return SMMU500SyncWait(space->Unit, deadline);', '    (void)space;\n    return OS_EOK;'),
        ('install calls WaitReady', IOMMU_BACKEND / 'mapping.c',
         '        status = ops->WaitReady(space, &deadline);\n        if (status != OS_EOK) {\n'
         '            return __StepStopped("DMAIOMMUTableMappingInstall"',
         '        status = OS_EOK;\n        if (status != OS_EOK) {\n'
         '            return __StepStopped("DMAIOMMUTableMappingInstall"'),
        ('remove calls WaitReady', IOMMU_BACKEND / 'mapping.c',
         '        status = ops->WaitReady(space, &deadline);\n        if (status != OS_EOK) {\n'
         '            return __StepStopped("DMAIOMMUTableMappingRemove"',
         '        status = OS_EOK;\n        if (status != OS_EOK) {\n'
         '            return __StepStopped("DMAIOMMUTableMappingRemove"'),
        ('Check entry reads the global faults', BACKEND / 'table.c',
         '    return SMMU500FaultCheck(space->Unit);', '    (void)space;\n    return OS_EOK;'),
        ('Check dropped from the write poll', IOMMU_BACKEND / 'mapping.c',
         '    return poll->Ops->Check(poll->Space);', '    return OS_EOK;'),
        ('destroy keeps the mapping of a failed unit', BACKEND / 'table.c',
         '    if (DMAIOMMUUnitBaseIsUnreliable(&space->Unit->Base)) {\n        ERROR("SMMU500MappingDestroy',
         '    if (false) {\n        ERROR("SMMU500MappingDestroy'),
        ('validate physical output range', IOMMU_BACKEND / 'page-table.c',
         'address > unit->PhysicalLimit', 'address > unit->AddressLimit'),
        ('reserve complete SID set', BACKEND / 'stream.c',
         'if ((record->State == SMMU500SlotAllocated || record->State == SMMU500SlotFirmwareManaged) &&\n'
         '                record->SID == sid) {', 'if (false) {'),
        ('reject duplicate SIDs', BACKEND / 'stream.c',
         'if (hardwareIDs[previous] == sid) {', 'if (false) {'),
        ('make exact stream match', BACKEND / 'stream.c',
         'SMMU500_SMR_VALID | sid', 'sid'),
        ('fault routes on disconnect', BACKEND / 'stream.c',
         '        SMMU500_S2CR_FAULT,\n        s2crMask', '        0,\n        s2crMask'),
        ('resume route index after timeout', BACKEND / 'stream.c',
         'if (connection->Phase < SMMU500ConnectionFaultRoutes) {',
         'if (connection->Phase <= SMMU500ConnectionFaultRoutes) {'),
        ('check fault route write acceptance', BACKEND / 'fault.c',
         'if ((observed & mask) != (value & mask)) {', 'if (false) {'),
        # D20: the read-only check of a unit that is not started. Each change
        # would let a stream use direct DMA that the unit may translate or
        # refuse, and must be caught by firmware_state_test.c.
        ('firmware bank with translation on passes', BACKEND / 'fwstate.c',
         '    if ((state->Banks[bank].Control & __SCTLR_TRANSLATES) != 0) {', '    if (false) {'),
        ('firmware stage 2 fault bank passes', BACKEND / 'fwstate.c',
         '    if (__CBAR_TYPE(state->Banks[bank].Attributes) == __CBAR_TYPE_STAGE1_STAGE2_FAULT) {',
         '    if (false) {'),
        ('firmware conflict passes', BACKEND / 'fwstate.c',
         '    if (matches > 1) {', '    if (false) {'),
        ('firmware unmatched stream ignores USFCFG', BACKEND / 'fwstate.c',
         'return (state->Control & __CR0_UNMATCHED_FAULT) != 0 ? SMMU500StreamFaults : SMMU500StreamBypass;',
         'return SMMU500StreamBypass;'),
        ('firmware reserved type passes', BACKEND / 'fwstate.c',
         '        default:\n            return SMMU500StreamReservedType;',
         '        default:\n            return SMMU500StreamBypass;'),
        ('firmware fault type passes', BACKEND / 'fwstate.c',
         '        case __S2CR_TYPE_FAULT:\n            return SMMU500StreamFaults;',
         '        case __S2CR_TYPE_FAULT:\n            return SMMU500StreamBypass;'),
        ('firmware bank past the last passes', BACKEND / 'fwstate.c',
         '    if (bank >= state->BankCount) {\n        return SMMU500StreamBankOutOfRange;',
         '    if (false) {\n        return SMMU500StreamBankOutOfRange;'),
        ('firmware extended stream IDs read', BACKEND / 'fwstate.c',
         '        if ((stateOut->Id0 & __IDR0_EXIDS) == 0) {', '        if (false) {'),
        ('firmware slot limit changed', BACKEND / 'fwstate.c',
         'stateOut->SlotCount : SMMU500_FIRMWARE_MAX_SLOTS;', 'stateOut->SlotCount : SMMU500_FIRMWARE_MAX_SLOTS - 1U;'),
        ('firmware unread slots ignored', BACKEND / 'fwstate.c',
         '        if (state->SlotsRead < state->SlotCount) {', '        if (false) {'),
        ('firmware slot mask ignored', BACKEND / 'fwstate.c',
         '((streamId ^ slotId) & ~slotMask & state->StreamIdMask) == 0',
         '((streamId ^ slotId) & ~(slotMask & 0U) & state->StreamIdMask) == 0'),
        ('firmware invalid slot matches', BACKEND / 'fwstate.c',
         '        if (!__SlotIsValid(state, slot)) {\n            continue;', '        if (false) {\n            continue;'),
        ('firmware wide stream ID passes', BACKEND / 'fwstate.c',
         '    if ((streamId & ~state->StreamIdMask) != 0) {', '    if (false) {'),
        ('firmware CLIENTPD ignored', BACKEND / 'fwstate.c',
         '    if ((state->Control & SMMU500_CR0_CLIENTPD) != 0) {', '    if (false) {'),
        ('firmware bank outside the window read', BACKEND / 'fwstate.c',
         'attributes + 4U > windowLength || control + 4U > windowLength', 'false'),
        ('firmware bank page size ignored', BACKEND / 'fwstate.c',
         '(state->Id1 & __IDR1_PAGE_64K) != 0 ? 16U : 12U', '12U'),
        ('firmware all-ones unit read', BACKEND / 'fwstate.c',
         ' || stateOut->Id1 == UINT32_MAX) {', ') {'),
        ('firmware short window read', BACKEND / 'fwstate.c',
         'registers == 0 || windowLength < 0x1000U', 'registers == 0'),
        ('firmware unreadable unit judged', BACKEND / 'fwstate.c',
         '    if (state->Kind != SMMU500FirmwareUnitRead) {\n        return SMMU500StreamUnitUnreadable;',
         '    if (false) {\n        return SMMU500StreamUnitUnreadable;'),
        # The stage 2 walk the architecture allows for the context bank.
        ('level 0 start with 40 or 42 output bits', SHARED / 'stage2-format.c',
         'if (__Level0StartAllowed(outputBits)) {\n        return &g_format4Levels;',
         'if (true) {\n        return &g_format4Levels;'),
        ('format from the output size', BACKEND / 'unit.c',
         'unit->Stage2.Format = ArmSMMUStage2FormatGet(unit->InputBits, addressBits[output]);',
         'unit->Stage2.Format = ArmSMMUStage2FormatGet(unit->InputBits, 48U);'),
        ('input bits kept above the output size', BACKEND / 'unit.c',
         '    if (unit->InputBits > limit) {', '    if (false) {'),
        ('T0SZ from the input bits', BACKEND / 'context.c',
         '| (64U - unit->InputBits);', '| (64U - 39U);'),
        ('SL0 from the start level', BACKEND / 'context.c',
         '((2U - ArmSMMUStage2RootLevel(unit->Stage2.Format)) << 6)', '(2U << 6)'),
        ('root index uses the joined pages', IOMMU_BACKEND / 'page-table.c',
         'return (entries << format->RootPageShift) - 1U;',
         'return entries - 1U;'),
    )
    for mutation in mutations:
        host_run(output, mutation)
        print("Mutation rejected:", mutation[0], flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-smmu500-") as directory:
        output = Path(directory)
        host_run(output)
        compile_target(output)
        if args.mutation_check:
            run_mutations(output)


if __name__ == "__main__":
    main()
