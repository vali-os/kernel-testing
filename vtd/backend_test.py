#!/usr/bin/env python3
"""Test the VT-d unit and invalidation queue (kernel/arch/x86/iommu/vtd) on the host.

The backend runs against a register model of a VT-d unit, with the real
generic DMA unit, table memory pool, unit lifecycle, SystemMemory and
MemoryStack. The production sources and the tests are copied into a
temporary tree, so a mutation never touches the working tree. The test is
built with the address and undefined behaviour sanitizers and -Werror. Then
every production source of the backend is compiled for amd64-uml-vali with
the kernel's flags, and every new header is checked on its own.

The backend's files join the kernel build in slice 5B.5, together with the
ten backend callbacks (docs/iommu-patch-5b.md). Until then this runner is
the only build of them, and unused_operations.c stands in for the callbacks.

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
TEST_SOURCES = ("model.c", "register_model.c", "backend_test.c", "unused_operations.c")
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
     "if ((globalStatus & VTD_GLOBAL_TRANSLATION) != 0) {", "if (false) {"),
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
     "    // Nothing has been written to the unit yet. If the budget cannot begin,\n"
     "    // the start fails and VTDUnitDestroy frees the memory without a register\n"
     "    // write.\n"
     "    status = DMAIOMMUDeadlineBegin(DMA_IOMMU_WAIT_MAX_NS, &deadline);\n"
     "    if (status != OS_EOK) {\n        return status;\n    }\n",
     "    status = DMAIOMMUDeadlineBegin(DMA_IOMMU_WAIT_MAX_NS, &deadline);\n"
     "    if (status != OS_EOK) {\n        return status;\n    }\n\n"
     "    status = __AllocateControlMemory(unit);\n    if (status != OS_EOK) {\n"
     "        if (unit->Base.Memory.State == DMAIOMMUMemoryFailed) {\n"
     "            DMAIOMMUUnitBaseFail(&unit->Base, status);\n        }\n        return status;\n    }\n"),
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
)


def prepare(output, mutation):
    paths = list((ROOT / VTD).glob("*.[ch]")) + [ROOT / X86_IOMMU / "mmio.h"]
    paths += [ROOT / TESTS / name for name in TEST_SOURCES + ("model.h",)]
    paths += [ROOT / IOMMU / name for name in ("memory.c", "memory.h", "deadline.c", "deadline.h",
                                               "unit-base.c", "unit-base.h")]
    paths += [ROOT / DMA / name for name in ("backend.h", "private.h", "iova.h", "unit.c")]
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
    for directory in ("testing/include", "kernel/include", "librt/libos/include"):
        flags += ["-I" + str(ROOT / directory)]
    for directory in ("librt/libds/include", "librt/libddk/include", "boot/include"):
        flags += ["-isystem", str(ROOT / directory)]
    sources = [output / VTD / name for name in ("unit.c", "queue.c")]
    sources += [output / TESTS / name for name in TEST_SOURCES]
    sources += [output / IOMMU / name for name in ("memory.c", "deadline.c", "unit-base.c")]
    sources += [output / DMA / "unit.c"]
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
    for directory in ("kernel/include", "boot/include", "librt/libc/include", "librt/libos/include",
                      "librt/libddk/include", "librt/libds/include"):
        flags += ["-I" + str(ROOT / directory)]
    for name in ("unit.c", "queue.c"):
        subprocess.run(flags + ["-c", str(ROOT / VTD / name), "-o", str(output / (name + ".obj"))],
                       check=True)
    headers = [ROOT / VTD / (name + ".h") for name in ("vtd", "private", "registers")]
    headers += [ROOT / X86_IOMMU / "mmio.h"]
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


if __name__ == "__main__":
    main()
