#!/usr/bin/env python3
"""Check the shared IOMMU unit lifecycle with the real generic DMA unit and table memory pool."""
import argparse
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
IOMMU = Path("kernel/memory/dma/iommu")
BACKEND = IOMMU / "backend"
BASE = BACKEND / "unit-base.c"
# The test replaces the kernel mutex with a mock that records the holder.
MUTEX = """#ifndef __VALI_MUTEX_H__
#define __VALI_MUTEX_H__
typedef struct { int Unused; } Mutex_t;
#define MUTEX_FLAG_PLAIN 0
void MutexConstruct(Mutex_t*, unsigned int);
void MutexDestruct(Mutex_t*);
void MutexLock(Mutex_t*);
void MutexUnlock(Mutex_t*);
#endif
"""


def prepare(output):
    # Mutations run on a source copy. The copy keeps the repository layout, so
    # the relative includes of the sources resolve as they do in a normal build.
    paths = [BACKEND / name for name in ("unit-base.c", "memory.c")]
    paths += [IOMMU / name for name in ("unit.c", "unit_internal.h")]
    paths += [Path("testing/iommu/unit_base_test.c")]
    for source in paths:
        target = output / source
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(ROOT / source, target)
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
             "-include", str(output / "mutex.h"),
             "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-unused-parameter",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g"]
    for directory in ("testing/include", "kernel/include", "librt/libos/include"):
        flags += ["-I" + str(ROOT / directory)]
    for directory in ("librt/libds/include", "librt/libddk/system/include", "boot/include"):
        flags += ["-isystem", str(ROOT / directory)]
    sources = [output / "testing/iommu/unit_base_test.c", output / BASE, output / BACKEND / "memory.c",
               output / IOMMU / "unit.c", ROOT / "kernel/components/memory.c",
               ROOT / "kernel/utils/memory_stack.c", ROOT / "librt/libds/list.c"]
    binary = output / "unit-base-test"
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
    # The lifecycle is part of every kernel, so it must build for each
    # supported ABI with the production compiler.
    compiler = os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang")
    for arch in ("i386", "amd64", "aarch64"):
        flags = [compiler, "--target=" + arch + "-uml-vali", "-std=gnu11", "-fms-extensions",
                 "-ffreestanding", "-nostdlibinc", "-O2", "-Wall", "-Werror",
                 "-D__LIBDS_KERNEL__", "-DLIBC_KERNEL"]
        if arch == "aarch64":
            flags += ["-march=armv8-a", "-mno-outline-atomics"]
        for directory in ("kernel/include", "boot/include", "librt/libc/include", "librt/libos/include",
                          "librt/libddk/system/include", "librt/libds/include"):
            flags += ["-I" + str(ROOT / directory)]
        subprocess.run(flags + ["-c", str(ROOT / BASE), "-o", str(output / "unit-base.obj")], check=True)
        # The header must compile by itself under the production target ABI.
        header = output / "header.c"
        header.write_text('#include <dma/iommu/unit-base.h>\n')
        subprocess.run(flags + ["-fsyntax-only", str(header)], check=True)
        print("IOMMU unit lifecycle:", arch, "production and standalone header compilation passed", flush=True)


def run_mutations(output):
    mutations = (
        # Initialize.
        ("register base kept", BASE,
         "    base->RegisterBase = registerBase;\n", ""),
        ("register window passed to the mapping", BASE,
         "mapRegisters(registerBase, registerLength);", "mapRegisters(registerBase, 0);"),
        ("failed mapping refused", BASE,
         "if (base->Registers == 0) {", "if (false) {"),

        # Start.
        ("one caller starts the unit", BASE,
         "if (!atomic_compare_exchange_strong(&base->State, &expected, DMAIOMMUUnitBaseStarting)) {",
         "if (false) {"),
        ("start after ready reports health", BASE,
         "if (expected == DMAIOMMUUnitBaseReady) {", "if (false) {"),
        ("start after a failed start is cancelled", BASE,
         "expected == DMAIOMMUUnitBaseStartFailed ? OS_ECANCELLED : OS_EBUSY;", "OS_EBUSY;"),
        ("failed start is recorded", BASE,
         "status == OS_EOK ? DMAIOMMUUnitBaseReady : DMAIOMMUUnitBaseStartFailed",
         "DMAIOMMUUnitBaseReady"),
        ("start runs under the unit lock", BASE,
         "    DMAIOMMUUnitLock(base->Backend);\n    status = start(unit);",
         "    status = start(unit);\n    DMAIOMMUUnitLock(base->Backend);"),

        # Poll.
        ("poll rejects missing base", BASE,
         "if (base == NULL || poll == NULL || faults == NULL || countOut == NULL || capacity == 0) {",
         "if (base == NULL) {\n        return OS_EOK;\n    }\n"
         "    if (poll == NULL || faults == NULL || countOut == NULL || capacity == 0) {"),
        ("poll rejects missing callback", BASE,
         "if (base == NULL || poll == NULL || faults == NULL || countOut == NULL || capacity == 0) {",
         "if (base == NULL || faults == NULL || countOut == NULL || capacity == 0) {"),
        ("poll rejects missing fault buffer", BASE,
         "if (base == NULL || poll == NULL || faults == NULL || countOut == NULL || capacity == 0) {",
         "if (base == NULL || poll == NULL || countOut == NULL || capacity == 0) {"),
        ("poll rejects zero capacity", BASE,
         "if (base == NULL || poll == NULL || faults == NULL || countOut == NULL || capacity == 0) {",
         "if (base == NULL || poll == NULL || faults == NULL || countOut == NULL) {"),
        ("poll clears countOut before checking", BASE,
         "    if (countOut != NULL) {\n        *countOut = 0;\n    }\n", ""),
        ("no poll while probed", BASE,
         "if (state == DMAIOMMUUnitBaseProbed || ", "if ("),
        ("no poll while starting", BASE,
         "state == DMAIOMMUUnitBaseStarting || state == DMAIOMMUUnitBaseClosing) {",
         "state == DMAIOMMUUnitBaseClosing) {"),
        ("no poll while closing", BASE,
         "state == DMAIOMMUUnitBaseStarting || state == DMAIOMMUUnitBaseClosing) {",
         "state == DMAIOMMUUnitBaseStarting) {"),
        ("poll after a failed start still runs", BASE,
         "state == DMAIOMMUUnitBaseStarting || state == DMAIOMMUUnitBaseClosing) {",
         "state == DMAIOMMUUnitBaseStarting || state == DMAIOMMUUnitBaseClosing ||\n"
         "        state == DMAIOMMUUnitBaseStartFailed) {"),
        ("poll after a failed start is busy", BASE,
         "if (status == OS_EOK && state == DMAIOMMUUnitBaseStartFailed) {", "if (false) {"),

        # Destroy.
        ("open spaces block destruction", BASE,
         "if (base->Spaces.count != 0 ||", "if (false ||"),
        ("a running start blocks destruction", BASE,
         " || atomic_load(&base->State) == DMAIOMMUUnitBaseStarting) {", ") {"),
        ("destroy moves to closing", BASE,
         "    atomic_store(&base->State, DMAIOMMUUnitBaseClosing);\n", ""),
        ("unreliable completion pins memory", BASE,
         "if (DMAIOMMUUnitBaseIsUnreliable(base) || base->Memory.State == DMAIOMMUMemoryFailed) {",
         "if (base->Memory.State == DMAIOMMUMemoryFailed) {"),
        ("failed pool pins memory", BASE,
         "if (DMAIOMMUUnitBaseIsUnreliable(base) || base->Memory.State == DMAIOMMUMemoryFailed) {",
         "if (DMAIOMMUUnitBaseIsUnreliable(base)) {"),
        ("failed teardown keeps the generic unit", BASE,
         "    status = teardown(unit);\n    DMAIOMMUUnitUnlock(base->Backend);\n    if (status != OS_EOK) {\n        return status;\n    }\n",
         "    status = teardown(unit);\n    DMAIOMMUUnitUnlock(base->Backend);\n"),
        ("generic unit destroyed", BASE,
         "status = DMAIOMMUUnitDestroy(&base->Backend);", "status = OS_EOK;"),

        # Failure latch and the page table hook.
        ("failure latches unreliable completion", BASE,
         "    base->Completion = DMAIOMMUCompletionUnreliable;\n", ""),
        ("failure reaches the generic unit", BASE,
         "    DMAIOMMUUnitFail(base->Backend, status);\n", ""),
        ("page table hook fails the unit", BASE,
         "    DMAIOMMUUnitBaseFail(context, status);\n", "    (void)context;\n    (void)status;\n"),
        ("ready only in Ready", BASE,
         "return atomic_load(&base->State) == DMAIOMMUUnitBaseReady;",
         "return atomic_load(&base->State) != DMAIOMMUUnitBaseProbed;"),
    )
    for mutation in mutations:
        host_run(output, mutation)
        print("Mutation rejected:", mutation[0], flush=True)
    print("IOMMU unit lifecycle:", len(mutations), "mutations rejected", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-iommu-unit-base-") as directory:
        output = Path(directory)
        host_run(output)
        compile_target(output)
        if args.mutation_check:
            run_mutations(output)


if __name__ == "__main__":
    main()
