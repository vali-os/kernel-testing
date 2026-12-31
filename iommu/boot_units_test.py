#!/usr/bin/env python3
"""Check the shared IOMMU boot unit list: adding units, the start thread, the poll, the queries and the stop."""
import argparse
import os
from pathlib import Path
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
LIST = ROOT / "kernel/memory/dma/iommu/boot-units.c"
HEADER = ROOT / "kernel/include/dma/iommu/boot-units.h"


def host_run(output, mutant=None, mutation=None):
    """Build the test with the production list and run it.

    mutant is None or the path of a changed copy of boot-units.c, which then
    stands in for the production file.
    """
    flags = [os.environ.get("CC", "clang"), "-std=c11", "-DVALI", "-fms-extensions",
             "-fasm-blocks", "-DKERNELAPI=", "-DKERNELABI=", "-DSERVICEAPI=static inline",
             "-DSERVICEABI=", "-DLIBC_KERNEL", "-D__LIBDS_KERNEL__", "-DTEST_ARM64",
             "-U__amd64__", "-D__aarch64__", '-DPRIuIN="zu"', '-DPRIiIN="zi"', '-DPRIxIN="zx"',
             "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-unused-parameter",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g"]
    for directory in ("testing/include", "kernel/include", "librt/libos/include"):
        flags += ["-I" + str(ROOT / directory)]
    for directory in ("librt/libds/include", "librt/libddk/system/include", "boot/include"):
        flags += ["-isystem", str(ROOT / directory)]
    if mutant is not None:
        # The copy lives outside the tree, so its relative includes are found
        # through the directory of the production file.
        flags += ["-I" + str(LIST.parent), '-DDMA_IOMMU_BOOT_UNITS_SOURCE="' + str(mutant) + '"']
    binary = output / "boot-units-test"
    subprocess.run(flags + [str(ROOT / "testing/iommu/boot_units_test.c"), "-o", str(binary)], check=True)
    result = subprocess.run([str(binary)], timeout=30, capture_output=mutation is not None,
                            env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})
    if mutation is None:
        result.check_returncode()
    elif (result.returncode != -signal.SIGABRT or b"Assertion" not in result.stderr
          or b"AddressSanitizer" in result.stderr or b"runtime error:" in result.stderr):
        raise AssertionError(f"Mutation did not fail cleanly at an assertion: {mutation}\n"
                             + (result.stdout + result.stderr).decode(errors="replace"))


def compile_targets(output):
    """The list is part of every kernel, so it must build for each supported ABI."""
    compiler = os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang")
    for arch in ("i386", "amd64", "aarch64"):
        flags = [compiler, "--target=" + arch + "-uml-vali", "-std=gnu11", "-fms-extensions",
                 "-ffreestanding", "-nostdlibinc", "-O2", "-Wall", "-Wextra", "-Wno-unused-parameter",
                 "-Werror", "-D__LIBDS_KERNEL__", "-DLIBC_KERNEL"]
        if arch == "aarch64":
            flags += ["-march=armv8-a", "-mno-outline-atomics"]
        for directory in ("kernel/include", "boot/include", "librt/libc/include", "librt/libos/include",
                          "librt/libddk/system/include", "librt/libds/include"):
            flags += ["-I" + str(ROOT / directory)]
        subprocess.run(flags + ["-c", str(LIST), "-o", str(output / "boot-units.obj")], check=True)
        # The header must compile by itself under the production target ABI.
        header = output / "header.c"
        header.write_text('#include <dma/iommu/boot-units.h>\n')
        subprocess.run(flags + ["-fsyntax-only", str(header)], check=True)
        print("IOMMU boot unit list:", arch, "production and standalone header compilation passed", flush=True)


def run_mutations(output):
    # Each mutant keeps the variables of the check it disables in use, so it
    # still builds with -Werror and has to fail at an assertion.
    mutations = (
        # Adding units.
        ("accept a unit without a Start call",
         "if (ops == NULL || ops->Start == NULL || ops->Poll == NULL",
         "if (ops == NULL || ops->Poll == NULL"),
        ("accept a unit without a Poll call",
         "ops->Start == NULL || ops->Poll == NULL || ops->GetBackend == NULL ||",
         "ops->Start == NULL || ops->GetBackend == NULL ||"),
        ("accept a unit without a GetBackend call",
         "ops->Poll == NULL || ops->GetBackend == NULL ||\n        unit == NULL",
         "ops->Poll == NULL ||\n        unit == NULL"),
        ("accept a missing unit",
         "        unit == NULL || indexOut == NULL) {",
         "        indexOut == NULL) {"),
        ("refuse the last free record",
         "if (g_bootUnitCount == DMA_IOMMU_MAX_UNITS) {",
         "if (g_bootUnitCount == DMA_IOMMU_MAX_UNITS - 1) {"),
        ("report a full list as success",
         "    return OS_ENOTSUPPORTED;\n    }\n\n    record = &g_bootUnits[g_bootUnitCount];",
         "    return OS_EOK;\n    }\n\n    record = &g_bootUnits[g_bootUnitCount];"),
        ("forget the calls of the unit",
         "    record->Ops = ops;\n", ""),
        ("forget the unit",
         "    record->Unit = unit;\n", ""),
        ("add a unit without its waiting state",
         "    atomic_store(&record->State, DMAIOMMUBootUnitWaiting);\n", ""),
        ("hand out index 0 to every unit",
         "*indexOut = g_bootUnitCount++;", "*indexOut = 0;\n    g_bootUnitCount++;"),

        # The start on the boot core.
        ("begin start with nothing waiting",
         "if (!__AnyUnitIn(DMAIOMMUBootUnitWaiting)) {", "if (false) {"),
        ("create the thread after a failed begin",
         "if (status != OS_EOK) {\n        ERROR(\"DMAIOMMUBootUnitsStartWorker: unit start could not begin",
         "if (status != OS_EOK && false) {\n        ERROR(\"DMAIOMMUBootUnitsStartWorker: unit start could not begin"),
        ("leave waiters waiting after a failed thread",
         "finishStatus = DMAIOMMUStartFinish();", "finishStatus = OS_EOK;"),
        ("hide a failed finish after a failed thread",
         "if (finishStatus != OS_EOK) {", "if (false) {"),

        # The start thread.
        ("finish before the units are started",
         "    __StartWaitingUnits();\n    status = DMAIOMMUStartFinish();",
         "    status = DMAIOMMUStartFinish();\n    __StartWaitingUnits();"),
        ("never finish on the thread",
         "    __StartWaitingUnits();\n    status = DMAIOMMUStartFinish();",
         "    __StartWaitingUnits();\n    status = OS_EOK;"),
        ("hide a failed finish on the thread",
         "if (status != OS_EOK) {\n        ERROR(\"__RunWorker: recording",
         "if (false) {\n        ERROR(\"__RunWorker: recording"),
        ("start units that are not waiting",
         "if (atomic_load(&record->State) != DMAIOMMUBootUnitWaiting) {",
         "if (atomic_load(&record->State) != DMAIOMMUBootUnitWaiting && false) {"),
        ("record a failed start as started",
         "if (startStatus != OS_EOK) {", "if (startStatus != OS_EOK && false) {"),
        ("leave a failed unit waiting",
         "            atomic_store(&record->State, DMAIOMMUBootUnitStartFailed);\n", ""),
        ("leave a started unit waiting",
         "        atomic_store(&record->State, DMAIOMMUBootUnitStarted);\n", ""),
        ("log the wrong unit as started",
         "DEBUG(\"__StartWaitingUnits: IOMMU unit %u started\", i);",
         "DEBUG(\"__StartWaitingUnits: IOMMU unit %u started\", 0U);"),
        ("start the worker with no started unit",
         "if (!__AnyUnitIn(DMAIOMMUBootUnitStarted)) {", "if (false) {"),
        ("count a failed unit as started",
         "if (atomic_load(&g_bootUnits[i].State) == state) {",
         "if (atomic_load(&g_bootUnits[i].State) >= state) {"),
        ("look for units past the unit count",
         "for (uint32_t i = 0; i < g_bootUnitCount; i++) {\n        if (atomic_load(&g_bootUnits[i].State) == state) {",
         "for (uint32_t i = 0; i < DMA_IOMMU_MAX_UNITS; i++) {\n        if (atomic_load(&g_bootUnits[i].State) == state) {"),
        ('never run the worker',
         "        if (waitMode != __WorkerWaitPolled) {\n            atomic_exchange_explicit(&g_faultPendingMask, 0, memory_order_acq_rel);\n        }\n        g_faultPoll();\n",
         "        if (waitMode != __WorkerWaitPolled) {\n            atomic_exchange_explicit(&g_faultPendingMask, 0, memory_order_acq_rel);\n        }\n"),
        ("run the worker before finish",
         "    __StartWaitingUnits();\n    status = DMAIOMMUStartFinish();",
         "    __StartWaitingUnits();\n    g_faultPoll();\n    status = DMAIOMMUStartFinish();"),

        # The fault loop on the thread.
        ("end the fault loop after one round",
         "    for (;;) {\n        int observed =",
         "    for (int round = 0; round < 1; round++) {\n        int observed ="),
        ("poll without sleeping",
         "            status = SchedulerSleep(&deadline);\n            if (status != OS_EOK && status != OS_EINTERRUPTED) {\n                ERROR(\"__RunWorker: sleeping between two rounds failed: %u\", status);\n            }",
         "            status = OS_EOK;\n            (void)status;"),
        ("sleep for the wrong period",
         "            SystemTimerGetMonotonicTime(&deadline);\n            OSTimestampAddNsec(&deadline, &deadline, DMA_IOMMU_FAULT_POLL_PERIOD_NS);\n\n            status = SchedulerSleep(&deadline);",
         "            SystemTimerGetMonotonicTime(&deadline);\n            OSTimestampAddNsec(&deadline, &deadline, 10 * DMA_IOMMU_FAULT_POLL_PERIOD_NS);\n\n            status = SchedulerSleep(&deadline);"),
        ("skip the round after an early wake",
         "            status = SchedulerSleep(&deadline);\n            if (status != OS_EOK && status != OS_EINTERRUPTED) {\n                ERROR(\"__RunWorker: sleeping between two rounds failed: %u\", status);\n            }",
         "            status = SchedulerSleep(&deadline);\n            if (status == OS_EINTERRUPTED) {\n                continue;\n            }\n            if (status != OS_EOK && status != OS_EINTERRUPTED) {\n                ERROR(\"__RunWorker: sleeping between two rounds failed: %u\", status);\n            }"),
        ("hide a failed sleep",
         "if (status != OS_EOK && status != OS_EINTERRUPTED) {\n                ERROR(\"__RunWorker: sleeping between two rounds failed: %u\", status);",
         "if (false) {\n                ERROR(\"__RunWorker: sleeping between two rounds failed: %u\", status);"),
        ("log an early wake as a failed sleep",
         "if (status != OS_EOK && status != OS_EINTERRUPTED) {\n                ERROR(\"__RunWorker: sleeping between two rounds failed: %u\", status);",
         "if (status != OS_EOK) {\n                ERROR(\"__RunWorker: sleeping between two rounds failed: %u\", status);"),
        ("log a failed sleep under another function's name",
         '            status = SchedulerSleep(&deadline);\n            if (status != OS_EOK && status != OS_EINTERRUPTED) {\n                ERROR("__RunWorker: sleeping between',
         '            status = SchedulerSleep(&deadline);\n            if (status != OS_EOK && status != OS_EINTERRUPTED) {\n                ERROR("DMAIOMMUProcessFaults: sleeping between'),

        # The queries.
        ("read a state past the unit count",
         "    if (index >= g_bootUnitCount) {\n        return OS_ENOENT;\n    }\n\n"
         "    *stateOut = atomic_load(&g_bootUnits[index].State);",
         "    if (index >= DMA_IOMMU_MAX_UNITS) {\n        return OS_ENOENT;\n    }\n\n"
         "    *stateOut = atomic_load(&g_bootUnits[index].State);"),
        ("give out a unit past the unit count",
         "    if (index >= g_bootUnitCount) {\n        return OS_ENOENT;\n    }\n\n"
         "    record = &g_bootUnits[index];\n    if (atomic_load(&record->State) != DMAIOMMUBootUnitStarted) {\n"
         "        return OS_ENOENT;\n    }\n\n    *unitOut = record->Ops->GetBackend(record->Unit);\n    return OS_EOK;",
         "    if (index >= DMA_IOMMU_MAX_UNITS) {\n        return OS_ENOENT;\n    }\n\n"
         "    record = &g_bootUnits[index];\n    if (atomic_load(&record->State) != DMAIOMMUBootUnitStarted) {\n"
         "        return OS_ENOENT;\n    }\n\n    *unitOut = record->Ops->GetBackend(record->Unit);\n    return OS_EOK;"),
        ("give out a unit that has not started",
         "        return OS_ENOENT;\n    }\n\n    *unitOut = record->Ops->GetBackend(record->Unit);\n    return OS_EOK;",
         "        (void)0;\n    }\n\n    *unitOut = record->Ops->GetBackend(record->Unit);\n    return OS_EOK;"),

        # The poll.
        ("accept a missing unit output",
         "if (unitOut == NULL || faults == NULL || capacity == 0 || countOut == NULL) {\n        ERROR(\"DMAIOMMUBootUnitsPoll",
         "if (faults == NULL || capacity == 0 || countOut == NULL) {\n        ERROR(\"DMAIOMMUBootUnitsPoll"),
        ("accept a missing record buffer",
         "if (unitOut == NULL || faults == NULL || capacity == 0 || countOut == NULL) {\n        ERROR(\"DMAIOMMUBootUnitsPoll",
         "if (unitOut == NULL || capacity == 0 || countOut == NULL) {\n        ERROR(\"DMAIOMMUBootUnitsPoll"),
        ("poll with a zero capacity",
         "if (unitOut == NULL || faults == NULL || capacity == 0 || countOut == NULL) {\n        ERROR(\"DMAIOMMUBootUnitsPoll",
         "if (unitOut == NULL || faults == NULL || countOut == NULL) {\n        ERROR(\"DMAIOMMUBootUnitsPoll"),
        ("poll a unit that is not started",
         "if (atomic_load(&record->State) != DMAIOMMUBootUnitStarted) {\n        return OS_ENOENT;\n    }\n\n"
         "    // The Poll call",
         "if (atomic_load(&record->State) != DMAIOMMUBootUnitStarted && false) {\n        return OS_ENOENT;\n    }\n\n"
         "    // The Poll call"),
        ("poll a unit that failed to start",
         "if (atomic_load(&record->State) != DMAIOMMUBootUnitStarted) {\n        return OS_ENOENT;\n    }\n\n"
         "    // The Poll call",
         "if (atomic_load(&record->State) == DMAIOMMUBootUnitWaiting) {\n        return OS_ENOENT;\n    }\n\n"
         "    // The Poll call"),
        ("poll past the unit list",
         "    *countOut = 0;\n    if (index >= g_bootUnitCount) {",
         "    *countOut = 0;\n    if (index >= DMA_IOMMU_MAX_UNITS) {"),
        ("leave the count unset for a missing unit",
         "    *countOut = 0;\n    if (index >= g_bootUnitCount) {",
         "    if (index >= g_bootUnitCount) {"),
        ("hide a failed unit",
         "return record->Ops->Poll(record->Unit, faults, capacity, countOut);",
         "(void)record->Ops->Poll(record->Unit, faults, capacity, countOut);\n    return OS_EOK;"),
        ("leave the unit output unset",
         "    *unitOut = record->Ops->GetBackend(record->Unit);\n    return record->Ops->Poll(",
         "    return record->Ops->Poll("),

        # The stop before a power-off or reset.
        ("refuse a unit without a Stop call",
         "ops->Poll == NULL || ops->GetBackend == NULL ||\n        unit == NULL",
         "ops->Poll == NULL || ops->GetBackend == NULL || ops->Stop == NULL ||\n        unit == NULL"),
        ("end the stop at a unit without a Stop call",
         "        if (record->Ops->Stop == NULL) {\n            continue;",
         "        if (record->Ops->Stop == NULL) {\n            break;"),
        ("stop only the started units",
         "if (record->Ops->Stop == NULL) {",
         "if (record->Ops->Stop == NULL || atomic_load(&g_bootUnits[i].State) != DMAIOMMUBootUnitStarted) {"),
        ("leave a unit whose start failed on",
         "if (record->Ops->Stop == NULL) {",
         "if (record->Ops->Stop == NULL || atomic_load(&g_bootUnits[i].State) == DMAIOMMUBootUnitStartFailed) {"),
        ("leave a waiting unit on",
         "if (record->Ops->Stop == NULL) {",
         "if (record->Ops->Stop == NULL || atomic_load(&g_bootUnits[i].State) == DMAIOMMUBootUnitWaiting) {"),
        ("stop without the unit",
         "status = record->Ops->Stop(record->Unit);", "status = record->Ops->Stop(NULL);"),
        ("stop a unit twice",
         "        status = record->Ops->Stop(record->Unit);\n",
         "        (void)record->Ops->Stop(record->Unit);\n        status = record->Ops->Stop(record->Unit);\n"),
        ("stop records past the unit count",
         "DMAIOMMUBootUnitsStop(void)\n{\n    for (uint32_t i = 0; i < g_bootUnitCount; i++) {\n        const __BootUnit_t* record",
         "DMAIOMMUBootUnitsStop(void)\n{\n    for (uint32_t i = 0; i < g_bootUnitCount + 1U; i++) {\n        const __BootUnit_t* record"),
        ("end the stop at a failed unit",
         "stopping IOMMU unit %u failed: %u\", i, status);\n",
         "stopping IOMMU unit %u failed: %u\", i, status);\n            return;\n"),
        ("hide a failed stop",
         "if (status != OS_EOK) {\n            ERROR(\"DMAIOMMUBootUnitsStop",
         "if (false) {\n            ERROR(\"DMAIOMMUBootUnitsStop"),
        ("name the wrong unit in the stop line",
         "stopping IOMMU unit %u failed: %u\", i, status);", "stopping IOMMU unit %u failed: %u\", 0U, status);"),
    )
    original = LIST.read_text()
    for name, before, after in mutations:
        assert original.count(before) == 1, (name, original.count(before))
        mutant = output / "mutant-boot-units.c"
        mutant.write_text(original.replace(before, after))
        host_run(output, mutant, name)
        print("Rejected IOMMU boot unit list mutation:", name, flush=True)
    print("IOMMU boot unit list:", len(mutations), "mutations rejected", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-iommu-boot-units-") as directory:
        output = Path(directory)
        host_run(output)
        compile_targets(output)
        if args.mutation_check:
            run_mutations(output)


if __name__ == "__main__":
    main()
