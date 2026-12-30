"""Validate the boot-time IOMMU start state and its shared-deadline wait."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile
from shm_device_test import ROOT, run_host_test

SOURCE = ROOT / "kernel/memory/dma/iommu/start.c"
HEADER = str(ROOT / "kernel/memory/dma/iommu/start.h")


def compile_targets(output):
    """Build the production file with the Vali compiler for every kernel architecture."""
    compiler = os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang")
    includes = ["-I" + str(ROOT / path) for path in (
        "kernel/include", "boot/include", "librt/libc/include", "librt/libos/include",
        "librt/libddk/system/include", "librt/libds/include")]
    for arch in ("i386", "amd64", "aarch64"):
        flags = [compiler, "--target=" + arch + "-uml-vali", "-std=gnu11",
                 "-fms-extensions", "-ffreestanding", "-nostdlibinc", "-O2",
                 "-Wall", "-Werror", "-D__LIBDS_KERNEL__", "-D__OSCONFIG_ENABLE_MULTIPROCESSORS"]
        if arch == "aarch64":
            flags += ["-march=armv8-a", "-mno-outline-atomics"]
        subprocess.run(flags + includes + ["-c", str(SOURCE),
                       "-o", str(output / (arch + "-iommu-start.obj"))], check=True)
        print("DMA IOMMU start production compilation passed:", arch, flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    sources = ("testing/dma_iommu_start_test.c",)
    run_host_test("dma-iommu-start-test", HEADER, sources)
    with tempfile.TemporaryDirectory(prefix="vali-dma-iommu-start-") as directory:
        output = Path(directory)
        compile_targets(output)
        if not args.mutation_check:
            return
        original = SOURCE.read_text()
        mutations = (
            ("begin without a running clock", "if (frequency.QuadPart == 0) {", "if (false) {"),
            ("begin twice", "if (state != __IOMMU_START_NOTHING) {", "if (false) {"),
            ("finish when start is not running",
             "if (!atomic_compare_exchange_strong(&g_startState, &expected, __IOMMU_START_FINISHED)) {",
             "atomic_store(&g_startState, __IOMMU_START_FINISHED); if (false) {"),
            ("skip the wake", "status = FutexWake(&g_startState, INT_MAX, 0);", "status = OS_ENOENT;"),
            ("wake one waiter", "FutexWake(&g_startState, INT_MAX, 0)", "FutexWake(&g_startState, 1, 0)"),
            ("wake a private futex", "FutexWake(&g_startState, INT_MAX, 0)",
             "FutexWake(&g_startState, INT_MAX, 1)"),
            ("hide a failed wake", "if (status != OS_EOK && status != OS_ENOENT) {", "if (false) {"),
            ("skip the shared deadline", "if (elapsed >= DMA_IOMMU_START_TIMEOUT_NS) {", "if (elapsed == UINT64_MAX) {"),
            ("sleep once more at the deadline", "if (elapsed >= DMA_IOMMU_START_TIMEOUT_NS) {",
             "if (elapsed > DMA_IOMMU_START_TIMEOUT_NS) {"),
            ("deadline on the wall clock",
             "deadline.Seconds = (int64_t)((g_startTimestamp + DMA_IOMMU_START_TIMEOUT_NS) / NSEC_PER_SEC);",
             "SystemTimerGetWallClockTime(&deadline); "
             "deadline.Seconds += (int64_t)(DMA_IOMMU_START_TIMEOUT_NS / NSEC_PER_SEC);"),
            ("give every pass the full timeout",
             "deadline.Seconds = (int64_t)((g_startTimestamp + DMA_IOMMU_START_TIMEOUT_NS) / NSEC_PER_SEC);",
             "deadline.Seconds = (int64_t)(((uint64_t)now + DMA_IOMMU_START_TIMEOUT_NS) / NSEC_PER_SEC);"),
            ("wait on a private futex", "__IOMMU_START_RUNNING,\n            0,",
             "__IOMMU_START_RUNNING,\n            1,"),
            ("give up on a timeout",
             "status != OS_EINTERRUPTED && status != OS_ETIMEOUT", "status != OS_EINTERRUPTED"),
            ("retry a failed wait",
             "if (status != OS_EOK && status != OS_EINTERRUPTED && status != OS_ETIMEOUT) {", "if (false) {"),
        )
        for name, before, after in mutations:
            assert original.count(before) == 1, name
            mutant = output / "iommu_start_mutant.c"
            mutant.write_text(original.replace(before, after))
            extra = ('-DDMA_IOMMU_START_SOURCE="' + str(mutant) + '"',
                     "-I" + str(ROOT / "kernel/memory/dma/iommu"))
            run_host_test("dma-iommu-start-mutant", HEADER, sources, extra, mutation=name)
            print("Rejected DMA IOMMU start mutation:", name, flush=True)


if __name__ == "__main__":
    main()
