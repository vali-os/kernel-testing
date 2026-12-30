#!/usr/bin/env python3
"""Exercise the SMMUv3 backend with real DMA/arena code and a delayed MMIO model."""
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
V3 = Path(arm64_modules.module_dir("smmu-v3"))
TESTS = Path("testing/smmu/v3")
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


def check_register_models(output, flags):
    # Link both register models without either standalone kernel runtime. This
    # catches duplicate symbols, conflicting headers and dependencies on either
    # fixture's allocation or synchronization mocks.
    source = output / "register-models-check.c"
    source.write_text(r'''
#include "testing/smmu/v3/model.h"
#include "testing/smmu/mmu500/model.h"
#include <string.h>

static uintptr_t    g_expectedRegisters;
static unsigned int g_lockChecks;

void* SMMUTestPhysical(uint64_t physicalAddress, size_t length)
{
    (void)physicalAddress;
    (void)length;
    assert(!"register reset/probe must not access fixture memory");
    return NULL;
}

void SMMUTestAssertUnitLocked(uintptr_t registers)
{
    assert(registers == g_expectedRegisters);
    g_lockChecks++;
}

int main(int argc, char** argv)
{
    uintptr_t v3 = (uintptr_t)&g_smmuv3Model;
    uintptr_t mmu500 = (uintptr_t)&g_smmu500Model;

    if (argc == 2) {
        SMMUv3ModelReset();
        SMMU500ModelReset();
        g_smmu500Model.RegisterLength = SMMU500ModelDescription().RegisterLength;
        // Let the shared boundary accept the other unit's lock. Each model
        // must reject the wrong base independently of that lock check.
        g_expectedRegisters = mmu500;
        if (strcmp(argv[1], "v3-write32") == 0) SMMUv3TestWrite32(mmu500, 0x28, 0);
        else if (strcmp(argv[1], "v3-write64") == 0) SMMUv3TestWrite64(mmu500, 0x80, 0);
        else {
            g_expectedRegisters = v3;
            if (strcmp(argv[1], "mmu500-write32") == 0) SMMU500TestWrite32(v3, 0, 0);
            else if (strcmp(argv[1], "mmu500-write64") == 0) {
                SMMU500TestWrite64(v3, SMMU500ModelBank(0) + 0x20, 0);
            }
            else return 2;
        }
        return 0;
    }

    // Reset must clear pending work and caches without touching the other unit.
    memset(&g_smmuv3Model, 0xa5, sizeof(g_smmuv3Model));
    memset(&g_smmu500Model, 0xa5, sizeof(g_smmu500Model));
    SMMUv3ModelReset();
    assert(!g_smmuv3Model.PendingAck && !g_smmuv3Model.Routes[0].Present);
    g_smmuv3Model.Writes = 17;
    SMMU500ModelReset();
    assert(g_smmuv3Model.Writes == 17);
    assert(!g_smmu500Model.PendingSync && !g_smmu500Model.Routes[0].Present);
    assert(g_smmu500Model.PostedCount == 0 && g_smmu500Model.RegisterLength == 0);
    g_smmu500Model.Writes = 23;
    SMMUv3ModelReset();
    assert(g_smmu500Model.Writes == 23 && g_smmuv3Model.Writes == 0);
    assert(SMMUv3ModelDescription().Kind == ArmSMMUv3);
    assert(SMMU500ModelDescription().Kind == ArmSMMU500);
    g_smmu500Model.RegisterLength = SMMU500ModelDescription().RegisterLength;

    // Capability reads remain legal before a unit mutex exists. Mutable reads
    // and barriers must identify the correct unit to the shared lock boundary.
    assert(SMMUv3TestRead32(v3, 0) & 1U);
    assert(SMMU500TestRead32(mmu500, 0x20) & (1U << 29));
    assert(g_lockChecks == 0);
    g_expectedRegisters = v3;
    assert(SMMUv3TestRead32(v3, 0x20) == 0);
    SMMUv3TestBarrier();
    assert(g_lockChecks == 2);
    g_expectedRegisters = mmu500;
    assert(SMMU500TestRead32(mmu500, 0) == 1);
    SMMU500TestBarrier();
    assert(g_lockChecks == 4);
    return 0;
}
''')
    binary = output / "register-models-check"
    sources = [source, ROOT / "testing/smmu/v3/register_model.c",
               ROOT / "testing/smmu/mmu500/register_model.c"]
    subprocess.run(flags + ["-DSMMU500_TEST", "-I" + str(ROOT)] +
                   [str(path) for path in sources] + ["-o", str(binary)], check=True)
    environment = {**os.environ, "ASAN_OPTIONS": "detect_leaks=0"}
    subprocess.run([str(binary)], check=True, timeout=30, env=environment)
    for case in ("v3-write32", "v3-write64", "mmu500-write32", "mmu500-write64"):
        result = subprocess.run([str(binary), case], capture_output=True, timeout=30,
                                env=environment)
        if (result.returncode != -signal.SIGABRT or b"Assertion" not in result.stderr
                or b"AddressSanitizer" in result.stderr or b"runtime error:" in result.stderr):
            raise AssertionError(f"Wrong-model register access was not rejected: {case}\n"
                                 + (result.stdout + result.stderr).decode(errors="replace"))
    print("SMMU register models: shared headers and standalone linking passed", flush=True)


def prepare(output):
    # Mutations run on a source copy. Relative private includes retain their
    # normal layout; no build ever patches the working tree to inject a fault.
    paths = list((ROOT / V3).rglob("*.[ch]")) + list((ROOT / TESTS).glob("*.[ch]"))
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
             "-DSMMUV3_TEST", "-D_POSIX_C_SOURCE=200809L", "-include", str(output / "mutex.h"),
             "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-unused-parameter",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g", "-pthread"]
    for directory in ("testing/include", "kernel/include", "librt/libos/include"):
        flags += ["-I" + str(ROOT / directory)]
    flags += arm64_modules.include_flags(root=output) + arm64_modules.include_flags()
    for directory in ("librt/libds/include", "librt/libddk/system/include", "boot/include"):
        flags += ["-isystem", str(ROOT / directory)]
    sources = list((output / V3).glob("*.c")) + list((output / TESTS).glob("*.c"))
    sources += [output / arm64_modules.source("smmu-stage2", "stage2-format.c")]
    sources += [output / IOMMU_BACKEND / name for name in ("memory.c", "deadline.c", "mapping.c",
                                                           "page-table.c", "unit-base.c")]
    sources += [output / IOMMU / "unit.c"]
    sources += [ROOT / path for path in ("kernel/components/memory.c", "kernel/utils/memory_stack.c",
        "kernel/memory/dma/space/address.c", "kernel/memory/dma/space/direct.c",
        "kernel/memory/dma/space/translated.c", "kernel/memory/dma/space/iova.c",
        "librt/libds/rbtree.c", "librt/libds/list.c", "librt/libds/sparse_array.c")]
    binary = output / "backend-test"
    subprocess.run(flags + [str(path) for path in sources] +
                   ["-Wl,--wrap=SystemMemoryReleaseAllocation", "-o", str(binary)], check=True)
    result = subprocess.run([str(binary)], timeout=60, capture_output=mutation is not None,
                            env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})
    if mutation is None:
        result.check_returncode()
        check_register_models(output, flags)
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
    for source in list((ROOT / V3).glob("*.c")) + shared:
        subprocess.run(flags + ["-c", str(source), "-o", str(output / (source.stem + ".obj"))], check=True)
    for name in ("private", "registers"):
        header = output / "header.c"
        header.write_text('#include "' + str(ROOT / V3 / (name + ".h")) + '"\n')
        subprocess.run(flags + ["-fsyntax-only", str(header)], check=True)
    header = output / "header.c"
    header.write_text('#include <arm64/smmuv3.h>\n')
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
    print("SMMUv3: AArch64 production sources and standalone headers passed", flush=True)


def run_mutations(output):
    mutations = (
        ('require stage2', V3 / 'unit.c',
         '    TRACE("__ProbeHardware: unit', '    id0 |= SMMUV3_IDR0_STAGE2;\n    TRACE("__ProbeHardware: unit'),
        ('require coherence', V3 / 'unit.c',
         '    TRACE("__ProbeHardware: unit', '    id0 |= SMMUV3_IDR0_COHERENT;\n    TRACE("__ProbeHardware: unit'),
        ('reserve no device addresses', V3 / 'unit.c',
         '.CompletionTimeoutNs = DMA_IOMMU_WAIT_MAX_NS\n',
         '.CompletionTimeoutNs = DMA_IOMMU_WAIT_MAX_NS,\n        .ReservedRangeCount = 1,\n'
         '        .ReservedRanges = { { 0xFEE00000ULL, 0xFEEFFFFFULL } }\n'),
        ('reject reserved command geometry', V3 / 'unit.c',
         'unit->CommandBits > 19U', 'false'),
        ('reject reserved event geometry', V3 / 'unit.c',
         'unit->EventBits > 19U', 'false'),
        ('respect absent ATS', V3 / 'unit.c',
         'if (unit->ATSSupported) {', 'if (true) {'),
        ('set global abort', V3 / 'unit.c',
         'gbpa | SMMUV3_GBPA_ABORT | SMMUV3_GBPA_UPDATE', 'gbpa | SMMUV3_GBPA_UPDATE'),
        ('check register completion', V3 / 'unit.c',
         'if ((__SMMUv3Read32(unit->Base.Registers, offset) & mask) == expected) {', 'if (true) {'),
        ('budget begins after the control memory', V3 / 'unit.c',
         '    status = __AllocateControlMemory(unit);\n    if (status != OS_EOK) {\n'
         '        if (unit->Base.Memory.State == DMAIOMMUMemoryFailed) {\n'
         '            DMAIOMMUUnitBaseFail(&unit->Base, status);\n        }\n        return status;\n    }\n\n'
         '    // Nothing has been written to the hardware yet. If the budget cannot\n'
         '    // begin, the start fails and SMMUv3UnitDestroy frees the control memory\n'
         '    // without stopping the hardware.\n'
         '    status = DMAIOMMUDeadlineBegin(DMA_IOMMU_WAIT_MAX_NS, &deadline);\n'
         '    if (status != OS_EOK) {\n        return status;\n    }\n',
         '    status = DMAIOMMUDeadlineBegin(DMA_IOMMU_WAIT_MAX_NS, &deadline);\n'
         '    if (status != OS_EOK) {\n        return status;\n    }\n\n'
         '    status = __AllocateControlMemory(unit);\n    if (status != OS_EOK) {\n'
         '        if (unit->Base.Memory.State == DMAIOMMUMemoryFailed) {\n'
         '            DMAIOMMUUnitBaseFail(&unit->Base, status);\n        }\n        return status;\n    }\n'),
        ('preserve arena on cleanup failure', IOMMU_BACKEND / 'unit-base.c',
         'if (DMAIOMMUUnitBaseIsUnreliable(base) || base->Memory.State == DMAIOMMUMemoryFailed) {', 'if (false) {'),
        ('software-only probe destruction', V3 / 'unit.c',
         'unit->StartProgress != SMMUv3NoWrites && unit->CloseProgress != SMMUv3CloseHardwareStopped', 'unit->CloseProgress != SMMUv3CloseHardwareStopped'),
        ('failed startup poll is busy', IOMMU_BACKEND / 'unit-base.c',
         'if (status == OS_EOK && state == DMAIOMMUUnitBaseStartFailed) {', 'if (false) {'),
        ('one caller starts the unit', IOMMU_BACKEND / 'unit-base.c',
         'if (!atomic_compare_exchange_strong(&base->State, &expected, DMAIOMMUUnitBaseStarting)) {', 'if (false) {'),
        ('live spaces block destruction', IOMMU_BACKEND / 'unit-base.c',
         'if (base->Spaces.count != 0 ||', 'if (false ||'),
        ('failure latches unreliable completion', IOMMU_BACKEND / 'unit-base.c',
         '    base->Completion = DMAIOMMUCompletionUnreliable;\n    DMAIOMMUUnitFail(base->Backend, status);', '    DMAIOMMUUnitFail(base->Backend, status);'),
        ('wait for final sync', V3 / 'queue.c',
         'unit->CommandsCompleted >= batch->EndPosition', 'unit->CommandsCompleted + 1 >= batch->EndPosition'),
        ('save submitted batch', V3 / 'queue.c',
         'batch->State = SMMUv3BatchSubmitted;', 'batch->State = SMMUv3BatchPrepared;'),
        ('preserve command error reliability', V3 / 'queue.c',
         'advance > unit->CommandsSubmitted - unit->CommandsCompleted', 'false'),
        ('ignore stale error bits', V3 / 'queue.c',
         'if (unit->CommandsCompleted > unit->CommandsSubmitted ||', 'if ((consumer & SMMUV3_QUEUE_ERROR_MASK) != 0 || unit->CommandsCompleted > unit->CommandsSubmitted ||'),
        ('bound deadline', IOMMU_BACKEND / 'deadline.c',
         '>= deadline->Budget', '>= deadline->Budget * 2'),
        ('fail on global error', V3 / 'fault.c',
         'if (errors != 0) {', 'if (false) {'),
        ('device fault keeps the unit healthy', V3 / 'fault.c',
         '    if (reason != NULL) {\n        __FailForEvent', '    if (true) {\n        __FailForEvent'),
        ('device faults are not logged', V3 / 'fault.c',
         '    __FillDeviceFault(entry, words, fault);\n    return true;',
         '    ERROR("device fault");\n    __FillDeviceFault(entry, words, fault);\n    return true;'),
        ('STE fetch fails the unit', V3 / 'fault.c',
         '    { SMMUV3_EVENT_C_BAD_STREAMID,     DMAIOMMUFaultNoRoute,      0 },',
         '    { SMMUV3_EVENT_C_BAD_STREAMID,     DMAIOMMUFaultNoRoute,      0 },\n'
         '    { SMMUV3_EVENT_F_STE_FETCH,        DMAIOMMUFaultOther,        0 },'),
        ('access flag fault fails the unit', V3 / 'fault.c',
         '    { SMMUV3_EVENT_C_BAD_STREAMID,     DMAIOMMUFaultNoRoute,      0 },',
         '    { SMMUV3_EVENT_C_BAD_STREAMID,     DMAIOMMUFaultNoRoute,      0 },\n'
         '    { SMMUV3_EVENT_F_ACCESS,           DMAIOMMUFaultOther,        0 },'),
        ('page request hint fails the unit', V3 / 'fault.c',
         '    { SMMUV3_EVENT_C_BAD_STREAMID,     DMAIOMMUFaultNoRoute,      0 },',
         '    { SMMUV3_EVENT_C_BAD_STREAMID,     DMAIOMMUFaultNoRoute,      0 },\n'
         '    { SMMUV3_EVENT_E_PAGE_REQUEST,     DMAIOMMUFaultOther,        0 },'),
        ('translation fault kind', V3 / 'fault.c',
         '{ SMMUV3_EVENT_F_TRANSLATION,      DMAIOMMUFaultNoMapping,',
         '{ SMMUV3_EVENT_F_TRANSLATION,      DMAIOMMUFaultOther,'),
        ('stalled transaction fails the unit', V3 / 'fault.c',
         'if ((entry->Fields & __EVENT_STALL) != 0 && (words[1] & SMMUV3_EVENT_STALL) != 0) {', 'if (false) {'),
        ('stall bit only in events that define it', V3 / 'fault.c',
         'if ((entry->Fields & __EVENT_STALL) != 0 && (words[1] & SMMUV3_EVENT_STALL) != 0) {',
         'if ((words[1] & SMMUV3_EVENT_STALL) != 0) {'),
        ('stage 2 address size fails the unit', V3 / 'fault.c',
         'if ((entry->Fields & __EVENT_STAGE1_ONLY) != 0 && (words[1] & SMMUV3_EVENT_STAGE2) != 0) {', 'if (false) {'),
        ('stage 1 only rule limited to address size', V3 / 'fault.c',
         'if ((entry->Fields & __EVENT_STAGE1_ONLY) != 0 && (words[1] & SMMUV3_EVENT_STAGE2) != 0) {',
         'if ((words[1] & SMMUV3_EVENT_STAGE2) != 0) {'),
        ('direction from RnW', V3 / 'fault.c',
         '(words[1] & SMMUV3_EVENT_READ) != 0 ?', '(words[1] & SMMUV3_EVENT_READ) == 0 ?'),
        ('address only where defined', V3 / 'fault.c',
         'if ((entry->Fields & __EVENT_ADDRESS) != 0) {', 'if (true) {'),
        ('direction only where defined', V3 / 'fault.c',
         'if ((entry->Fields & __EVENT_DIRECTION) != 0) {', 'if (true) {'),
        ('hardware ID from word 0', V3 / 'fault.c',
         'fault->HardwareID = (uint32_t)(words[0] >> SMMUV3_EVENT_SID_SHIFT);',
         'fault->HardwareID = (uint32_t)(words[0] >> 33);'),
        ('report queue overflow', V3 / 'fault.c',
         '        __AcknowledgeEventOverflow(unit, producer, &faults[0]);\n        count = 1;',
         '        __AcknowledgeEventOverflow(unit, producer, &faults[0]);\n        count = 0;'),
        ('acknowledge queue overflow', V3 / 'fault.c',
         '    unit->EventConsumer = (unit->EventConsumer & ~SMMUV3_EVENT_OVERFLOW) | (producer & SMMUV3_EVENT_OVERFLOW);\n',
         ''),
        ('overflow keeps the unit healthy', V3 / 'fault.c',
         '    fault->Kind = DMAIOMMUFaultReportsLost;',
         '    DMAIOMMUUnitBaseFail(&unit->Base, OS_EDEVFAULT);\n    fault->Kind = DMAIOMMUFaultReportsLost;'),
        ('overflow record takes a slot', V3 / 'fault.c',
         'if (events > capacity - count) {', 'if (events > capacity) {'),
        ('capacity bounds reads', V3 / 'fault.c',
         'if (events > capacity - count) {', 'if (false) {'),
        ('records survive a unit failure', V3 / 'fault.c',
         '    *countOut = count;\n    return DMAIOMMUUnitCheck',
         '    *countOut = DMAIOMMUUnitCheck(unit->Base.Backend) == OS_EOK ? count : 0;\n    return DMAIOMMUUnitCheck'),
        ('broken queue pointers fail the unit', V3 / 'fault.c',
         'if (available > queueSize) {', 'if (false) {'),
        ('clear countOut on NULL unit', V3 / 'unit.c',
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
         '    status = ops->Invalidate(space, invalidation, start, &deadline);\n'
         '    if (status != OS_EOK) {\n'
         '        return __StepStopped("DMAIOMMUTableMappingRemove", "invalidating", table, mapping, status);\n'
         '    }\n\n'
         '    mapping->Phase = DMAIOMMUTableMappingRemoved;',
         '    (void)start;\n    mapping->Phase = DMAIOMMUTableMappingRemoved;'),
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
        ('Invalidate entry fills a new batch', V3 / 'table.c',
         'if (start == DMAIOMMUTableMappingInvalidationNew) {', 'if (false) {'),
        ('Invalidate entry fills only a new batch', V3 / 'table.c',
         'if (start == DMAIOMMUTableMappingInvalidationNew) {', 'if (true) {'),
        ('Invalidate entry runs the batch', V3 / 'table.c',
         '    return SMMUv3CommandBatchRun(space->Unit, batch, deadline);\n}',
         '    (void)deadline;\n    return OS_EOK;\n}'),
        ('IsWaiting entry only for a submitted batch', V3 / 'table.c',
         'return batch->State == SMMUv3BatchSubmitted;', 'return batch != NULL;'),
        ('IsWaiting entry reports a submitted batch', V3 / 'table.c',
         'return batch->State == SMMUv3BatchSubmitted;', 'return batch == NULL;'),
        ('IsWaiting forced false', IOMMU_BACKEND / 'mapping.c',
         'if (ops->IsWaiting(invalidation)) {', 'if (false) {'),
        ('Check entry reads the global errors', V3 / 'table.c',
         '    return SMMUv3FaultCheck(space->Unit);', '    (void)space;\n    return OS_EOK;'),
        ('Check dropped from the write poll', IOMMU_BACKEND / 'mapping.c',
         '    return poll->Ops->Check(poll->Space);', '    return OS_EOK;'),
        ('VMID zero remains unavailable', V3 / 'table.c',
         'space->VMID = vmid;', 'space->VMID = 0;'),
        ('reserve complete SID set', V3 / 'stream.c',
         'if (__IsHardwareIDReserved(unit, sid)) {', 'if (false) {'),
        ('report stream table allocation failure', V3 / 'stream.c',
         'ERROR("__AllocateStreamTable: allocating', 'if (false) ERROR("__AllocateStreamTable: allocating'),
        ('validate duplicate SIDs', V3 / 'stream.c',
         'if (hardwareIDs[previous] == sid) {', 'if (false) {'),
        ('shared L1 invalidation', V3 / 'stream.c',
         '__InvalidateEntry(unit, &connection->Batch, sid, false, deadline);', '__InvalidateEntry(unit, &connection->Batch, sid, true, deadline);'),
        ('complete STE publication', V3 / 'stream.c',
         'entry[0] = SMMUV3_STE_STAGE2;', 'entry[0] = SMMUV3_STE_ABORT;'),
        ('abort on disconnect', V3 / 'stream.c',
         'entry[0] = SMMUV3_STE_ABORT;', 'entry[0] = SMMUV3_STE_STAGE2;'),
        ('preserve disconnect retry batch', V3 / 'stream.c',
         'if (connection->Batch.Count == 0) {', 'if (true) {'),
        ('lower wide hardware to the maximum width', V3 / 'unit.c',
         'if (unit->SIDBits > SMMUV3_MAX_SID_BITS) {', 'if (false) {'),
        ('keep a narrower hardware width', V3 / 'unit.c',
         'if (unit->SIDBits > SMMUV3_MAX_SID_BITS) {', 'if (true) {'),
        ('maximum width covers 20 bits', V3 / 'private.h',
         '#define SMMUV3_MAX_SID_BITS 20U', '#define SMMUV3_MAX_SID_BITS 19U'),
        ('LOG2SIZE carries the selected width', V3 / 'unit.c',
         '(SMMUV3_STREAM_SPLIT << SMMUV3_STRTAB_SPLIT_SHIFT) | unit->SIDBits);',
         '(SMMUV3_STREAM_SPLIT << SMMUV3_STRTAB_SPLIT_SHIFT) | 16U);'),
        ('root sized by the slot count', V3 / 'unit.c',
         'size_t  rootLength = (size_t)unit->StreamTableCount * sizeof(uint64_t);',
         'size_t  rootLength = 8192;'),
        ('SID check uses the selected width', V3 / 'stream.c',
         'if ((sid >> SMMUV3_STREAM_SPLIT) >= unit->StreamTableCount) {', 'if (sid >= (1U << 16)) {'),
        ('teardown visits every record leaf', V3 / 'unit.c',
         '    return 0;\n}\n\n// Return all stream tables', '    return 1;\n}\n\n// Return all stream tables'),
        ('teardown stops at the first failure', V3 / 'unit.c',
         '        return 1;\n    }\n    return 0;\n}', '        return 0;\n    }\n    return 0;\n}'),
        ('teardown returns the first failure', V3 / 'unit.c',
         '    if (walk.Status != OS_EOK) {\n        return walk.Status;\n    }', '    if (false) {\n        return walk.Status;\n    }'),
        ('record array covers every slot', V3 / 'unit.c',
         '            unit->StreamTableCount) != 0) {', '            unit->StreamTableCount / 2U) != 0) {'),
        ('leaf holds 128 records', V3 / 'private.h',
         '#define SMMUV3_STREAM_RECORDS_PER_LEAF 128U', '#define SMMUV3_STREAM_RECORDS_PER_LEAF 64U'),
        ('prepare reserves the records', V3 / 'stream.c',
         'if (sparse_array_reserve(&unit->StreamTables, slot, &record) != 0) {',
         'if (sparse_array_lookup(&unit->StreamTables, slot) == (void*)&record) {'),
        ('failed leaf allocation returns OS_EOOM', V3 / 'stream.c',
         '                  slot, unit->Description.RegisterBase);\n            return OS_EOOM;',
         '                  slot, unit->Description.RegisterBase);\n            return OS_EOK;'),
        ('missing record reads as unreserved', V3 / 'stream.c',
         '    if (table == NULL) {\n        return false;\n    }', '    if (table == NULL) {\n        return true;\n    }'),
        ('missing reserved record fails the unit', V3 / 'stream.c',
         'return DMAIOMMUUnitBaseFail(&unit->Base, OS_EUNKNOWN);', 'return OS_EUNKNOWN;'),
        ('connect stops at a missing record', V3 / 'stream.c',
         '        return status;\n    }\n    entry = __GetStreamEntry(table, sid);',
         '        return OS_EOK;\n    }\n    entry = __GetStreamEntry(table, sid);'),
        ('disconnect stops at a missing record', V3 / 'stream.c',
         '                return status;\n            }\n\n            entry = __GetStreamEntry(table, sid);',
         '                return OS_EOK;\n            }\n\n            entry = __GetStreamEntry(table, sid);'),
        ('destroy frees the connection after a missing record', V3 / 'stream.c',
         '    if (status != OS_EOK) {\n        ERROR("SMMUv3HardwareIDsDestroy: releasing',
         '    if (status != OS_EOK) {\n        return;\n        ERROR("SMMUv3HardwareIDsDestroy: releasing'),
        ('rollback frees every new page', V3 / 'stream.c',
         'for (uint32_t index = 0; index < newSlotCount; index++) {',
         'for (uint32_t index = 0; index + 1 < newSlotCount; index++) {'),
        ('rollback records the new slot', V3 / 'stream.c',
         'newSlots[*newSlotCount] = slot;', 'newSlots[*newSlotCount] = hardwareIDs[0] >> SMMUV3_STREAM_SPLIT;'),
        ('relative flag alone is not a preset', V3 / 'registers.h',
         '#define SMMUV3_IDR1_PRESET         ((1U << 30) | (1U << 29))',
         '#define SMMUV3_IDR1_PRESET         ((1U << 30) | (1U << 29) | (1U << 28))'),
        ('level-one root geometry', V3 / 'unit.c',
         'unit->Stage2.Format = ArmSMMUStage2FormatGet(unit->AddressBits, unit->AddressBits);',
         'unit->Stage2.Format = ArmSMMUStage2FormatGet(48U, 48U);'),
        # The fault seen on hardware: a level 0 start with 40-bit output
        # addresses. The model unit refuses the entry with C_BAD_STE.
        ('level 0 start with 40 output bits', SHARED / 'stage2-format.c',
         'if (__Level0StartAllowed(outputBits)) {\n        return &g_format4Levels;',
         'if (true) {\n        return &g_format4Levels;'),
        ('joined root of 2 pages for 40 bits', SHARED / 'stage2-format.c',
         'return &g_format3Levels[inputBits - ARM_SMMU_S2_LEVEL1_INPUT_BITS];',
         'return &g_format3Levels[3];'),
        ('S2T0SZ from the address bits', V3 / 'stream.c',
         'control = (64U - unit->AddressBits) |', 'control = (64U - 39U) |'),
        ('S2SL0 from the start level', V3 / 'stream.c',
         '((2U - ArmSMMUStage2RootLevel(unit->Stage2.Format)) << SMMUV3_VTCR_SL0_SHIFT)',
         '(2U << SMMUV3_VTCR_SL0_SHIFT)'),
        ('S2PS from the output size', V3 / 'stream.c',
         '(unit->AddressEncoding << SMMUV3_VTCR_PS_SHIFT)', '(5U << SMMUV3_VTCR_PS_SHIFT)'),
        ('root index uses the joined pages', IOMMU_BACKEND / 'page-table.c',
         'return (entries << format->RootPageShift) - 1U;',
         'return entries - 1U;'),
        ('root as large as the format', IOMMU_BACKEND / 'page-table.c',
         'return (size_t)DMA_IOMMU_PAGE_SIZE << format->RootPageShift;', 'return DMA_IOMMU_PAGE_SIZE;'),
        ('cap output to 48 bits', V3 / 'unit.c',
         'unit->AddressEncoding = outputAddressEncoding > 5U ? 5U : outputAddressEncoding;',
         'unit->AddressEncoding = outputAddressEncoding;'),
        ('observe generic unit failure', Path('kernel/memory/dma/iommu/unit.c'),
         'return atomic_load(&unit->Failure) == OS_EOK ? OS_EOK : OS_ECANCELLED;', 'return OS_EOK;'),
    )
    for mutation in mutations:
        host_run(output, mutation)
        print("Mutation rejected:", mutation[0], flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-smmuv3-") as directory:
        output = Path(directory)
        host_run(output)
        compile_target(output)
        if args.mutation_check:
            run_mutations(output)


if __name__ == "__main__":
    main()
