#!/usr/bin/env python3
"""Check the shared IOMMU mapping steps (install, remove, destroy) with a fake backend."""
import argparse
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
IOMMU = Path("kernel/memory/dma/iommu")
MAPPING = IOMMU / "mapping.c"


def prepare(output):
    # Mutations run on a source copy. The copy keeps the repository layout, so
    # the relative includes of the sources resolve as they do in a normal build.
    paths = [IOMMU / name for name in ("mapping.c", "mapping.h", "deadline.h", "page-table.h", "memory.h")]
    paths += [Path("kernel/memory/dma") / name for name in ("backend.h", "iova.h")]
    paths += [Path("testing/iommu/table_mapping_test.c")]
    for source in paths:
        target = output / source
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(ROOT / source, target)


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
             "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-unused-parameter",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g"]
    for directory in ("testing/include", "kernel/include", "librt/libos/include"):
        flags += ["-I" + str(ROOT / directory)]
    for directory in ("librt/libds/include", "librt/libddk/include", "boot/include"):
        flags += ["-isystem", str(ROOT / directory)]
    sources = [output / "testing/iommu/table_mapping_test.c", output / MAPPING]
    binary = output / "table-mapping-test"
    subprocess.run(flags + [str(path) for path in sources] + ["-o", str(binary)], check=True)
    result = subprocess.run([str(binary)], timeout=60, capture_output=mutation is not None,
                            env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})
    if mutation is None:
        result.check_returncode()
    elif (result.returncode != -signal.SIGABRT or b"Assertion" not in result.stderr
          or b"AddressSanitizer" in result.stderr or b"runtime error:" in result.stderr):
        raise AssertionError(f"Mutation did not fail cleanly at an assertion: {mutation[0]}\n"
                             + (result.stdout + result.stderr).decode(errors="replace"))


def compile_target(output):
    # The mapping steps are part of every kernel, so they must build for each
    # supported ABI with the production compiler.
    compiler = os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang")
    for arch in ("i386", "amd64", "aarch64"):
        flags = [compiler, "--target=" + arch + "-uml-vali", "-std=gnu11", "-fms-extensions",
                 "-ffreestanding", "-nostdlibinc", "-O2", "-Wall", "-Werror",
                 "-D__LIBDS_KERNEL__", "-DLIBC_KERNEL"]
        if arch == "aarch64":
            flags += ["-march=armv8-a", "-mno-outline-atomics"]
        for directory in ("kernel/include", "boot/include", "librt/libc/include", "librt/libos/include",
                          "librt/libddk/include", "librt/libds/include"):
            flags += ["-I" + str(ROOT / directory)]
        subprocess.run(flags + ["-c", str(ROOT / MAPPING), "-o", str(output / "mapping.obj")], check=True)
        # The header must compile by itself under the production target ABI.
        header = output / "header.c"
        header.write_text('#include "' + str(ROOT / IOMMU / "mapping.h") + '"\n')
        subprocess.run(flags + ["-fsyntax-only", str(header)], check=True)
        print("IOMMU mapping steps:", arch, "production and standalone header compilation passed", flush=True)


def run_mutations(output):
    remove_invalidate = ("    status = ops->Invalidate(space, invalidation, start, &deadline);\n"
                         "    if (status != OS_EOK) {\n"
                         "        return __StepStopped(\"DMAIOMMUTableMappingRemove\", \"invalidating\", table, mapping, status);\n"
                         "    }\n\n")
    mutations = (
        # Install.
        ("install only from Prepared", MAPPING,
         "if (mapping->Phase != DMAIOMMUTableMappingPrepared) {", "if (false) {"),
        ("install marks the mapping installing", MAPPING,
         "    mapping->Phase = DMAIOMMUTableMappingInstalling;\n", ""),
        ("install starts the deadline", MAPPING,
         "    status = DMAIOMMUDeadlineBegin(timeoutNs, &deadline);\n    if (status != OS_EOK) {\n"
         "        return __StepStopped(\"DMAIOMMUTableMappingInstall\", \"starting the deadline\"",
         "    status = OS_EOK; deadline.Start = 0; deadline.Budget = timeoutNs;\n    if (status != OS_EOK) {\n"
         "        return __StepStopped(\"DMAIOMMUTableMappingInstall\", \"starting the deadline\""),
        ("install calls WaitReady", MAPPING,
         "        status = ops->WaitReady(space, &deadline);\n        if (status != OS_EOK) {\n"
         "            return __StepStopped(\"DMAIOMMUTableMappingInstall\"",
         "        status = OS_EOK;\n        if (status != OS_EOK) {\n"
         "            return __StepStopped(\"DMAIOMMUTableMappingInstall\""),
        ("install skips a NULL WaitReady", MAPPING,
         "    if (ops->WaitReady != NULL) {\n        status = ops->WaitReady(space, &deadline);\n"
         "        if (status != OS_EOK) {\n            return __StepStopped(\"DMAIOMMUTableMappingInstall\"",
         "    if (ops->WaitReady == NULL) {\n        status = ops->WaitReady(space, &deadline);\n"
         "        if (status != OS_EOK) {\n            return __StepStopped(\"DMAIOMMUTableMappingInstall\""),
        ("install stops when WaitReady fails", MAPPING,
         "        if (status != OS_EOK) {\n            return __StepStopped(\"DMAIOMMUTableMappingInstall\", \"waiting for the unit\"",
         "        if (false) {\n            return __StepStopped(\"DMAIOMMUTableMappingInstall\", \"waiting for the unit\""),
        ("install stops when writing leaves fails", MAPPING,
         "    if (status != OS_EOK) {\n        return __StepStopped(\"DMAIOMMUTableMappingInstall\", \"writing leaves\"",
         "    if (false) {\n        return __StepStopped(\"DMAIOMMUTableMappingInstall\", \"writing leaves\""),
        ("write poll checks the deadline", MAPPING,
         "    if (DMAIOMMUDeadlineExpired(poll->Deadline)) {\n        return OS_ETIMEOUT;\n    }\n    return poll->Ops->Check",
         "    if (false) {\n        return OS_ETIMEOUT;\n    }\n    return poll->Ops->Check"),
        ("write poll checks the unit", MAPPING,
         "    return poll->Ops->Check(poll->Space);", "    return OS_EOK;"),
        ("write poll checks the unit before the deadline", MAPPING,
         "    if (DMAIOMMUDeadlineExpired(poll->Deadline)) {\n        return OS_ETIMEOUT;\n    }\n    return poll->Ops->Check",
         "    if (poll->Ops->Check(poll->Space) != OS_EOK) {\n        return OS_ECANCELLED;\n    }\n"
         "    if (DMAIOMMUDeadlineExpired(poll->Deadline)) {\n        return OS_ETIMEOUT;\n    }\n    return poll->Ops->Check"),
        ("install runs the barrier", MAPPING,
         "    table->Unit->Barrier();\n    status = ops->Invalidate(", "    status = ops->Invalidate("),
        ("install barrier before the invalidation", MAPPING,
         "    table->Unit->Barrier();\n    status = ops->Invalidate(space, invalidation, DMAIOMMUTableMappingInvalidationNew, &deadline);\n",
         "    status = ops->Invalidate(space, invalidation, DMAIOMMUTableMappingInvalidationNew, &deadline);\n    table->Unit->Barrier();\n"),
        ("install sets up a new invalidation", MAPPING,
         "status = ops->Invalidate(space, invalidation, DMAIOMMUTableMappingInvalidationNew, &deadline);\n    if (status != OS_EOK) {\n        return __StepStopped(\"DMAIOMMUTableMappingInstall\"",
         "status = ops->Invalidate(space, invalidation, DMAIOMMUTableMappingInvalidationContinue, &deadline);\n    if (status != OS_EOK) {\n        return __StepStopped(\"DMAIOMMUTableMappingInstall\""),
        ("install stops when the invalidation fails", MAPPING,
         "    if (status != OS_EOK) {\n        return __StepStopped(\"DMAIOMMUTableMappingInstall\", \"invalidating\"",
         "    if (false) {\n        return __StepStopped(\"DMAIOMMUTableMappingInstall\", \"invalidating\""),
        ("install marks the mapping installed", MAPPING,
         "    mapping->Phase = DMAIOMMUTableMappingInstalled;\n", ""),

        # Remove.
        ("removed mapping returns at once", MAPPING,
         "    if (mapping->Phase == DMAIOMMUTableMappingRemoved) {\n        return OS_EOK;\n    }\n", ""),
        ("remove starts the deadline", MAPPING,
         "    status = DMAIOMMUDeadlineBegin(timeoutNs, &deadline);\n    if (status != OS_EOK) {\n"
         "        return __StepStopped(\"DMAIOMMUTableMappingRemove\", \"starting the deadline\"",
         "    status = OS_EOK; deadline.Start = 0; deadline.Budget = timeoutNs;\n    if (status != OS_EOK) {\n"
         "        return __StepStopped(\"DMAIOMMUTableMappingRemove\", \"starting the deadline\""),
        ("remove calls WaitReady", MAPPING,
         "        status = ops->WaitReady(space, &deadline);\n        if (status != OS_EOK) {\n"
         "            return __StepStopped(\"DMAIOMMUTableMappingRemove\"",
         "        status = OS_EOK;\n        if (status != OS_EOK) {\n"
         "            return __StepStopped(\"DMAIOMMUTableMappingRemove\""),
        ("remove skips a NULL WaitReady", MAPPING,
         "    if (ops->WaitReady != NULL) {\n        status = ops->WaitReady(space, &deadline);\n"
         "        if (status != OS_EOK) {\n            return __StepStopped(\"DMAIOMMUTableMappingRemove\"",
         "    if (ops->WaitReady == NULL) {\n        status = ops->WaitReady(space, &deadline);\n"
         "        if (status != OS_EOK) {\n            return __StepStopped(\"DMAIOMMUTableMappingRemove\""),
        ("remove stops when WaitReady fails", MAPPING,
         "        if (status != OS_EOK) {\n            return __StepStopped(\"DMAIOMMUTableMappingRemove\", \"waiting for the unit\"",
         "        if (false) {\n            return __StepStopped(\"DMAIOMMUTableMappingRemove\", \"waiting for the unit\""),
        ("remove starts at WaitInstall", MAPPING,
         "    if (mapping->Phase < DMAIOMMUTableMappingWaitInstall) {", "    if (false) {"),
        ("remove waits only when IsWaiting says so", MAPPING,
         "if (ops->IsWaiting(invalidation)) {", "if (true) {"),
        ("remove waits for the install invalidation", MAPPING,
         "if (ops->IsWaiting(invalidation)) {", "if (false) {"),
        ("remove goes on with the install invalidation", MAPPING,
         "ops->Invalidate(space, invalidation, DMAIOMMUTableMappingInvalidationContinue, &deadline);\n            if",
         "ops->Invalidate(space, invalidation, DMAIOMMUTableMappingInvalidationNew, &deadline);\n            if"),
        ("remove keeps WaitInstall on a stopped wait", MAPPING,
         "            if (status != OS_EOK) {\n                return __StepStopped(\"DMAIOMMUTableMappingRemove\"",
         "            if (false) {\n                return __StepStopped(\"DMAIOMMUTableMappingRemove\""),
        ("remove moves on to ClearLeaves", MAPPING,
         "        mapping->Phase = DMAIOMMUTableMappingClearLeaves;\n", ""),
        # Carried over from the SMMU-500 backend ("preserve clear phase on timeout").
        ("preserve clear phase on timeout", MAPPING,
         "status = __ClearLeaves(table, mapping, ops, space, &deadline);\n        if (status != OS_EOK) {",
         "status = __ClearLeaves(table, mapping, ops, space, &deadline);\n        if (false) {"),
        ("clear poll checks the deadline", MAPPING,
         "    if (DMAIOMMUDeadlineExpired(poll->Deadline)) {\n        return OS_ETIMEOUT;\n    }\n    return OS_EOK;",
         "    if (poll->Deadline == NULL) {\n        return OS_ETIMEOUT;\n    }\n    return OS_EOK;"),
        ("clear poll ignores unit errors", MAPPING,
         "        return OS_ETIMEOUT;\n    }\n    return OS_EOK;\n}",
         "        return OS_ETIMEOUT;\n    }\n    return poll->Ops->Check(poll->Space);\n}"),
        ("clear stops when clearing fails", MAPPING,
         "    status = DMAIOMMUPageTableClearLeaves(table, &mapping->Table, __PollLeafClear, &poll);\n    if (status != OS_EOK) {",
         "    status = DMAIOMMUPageTableClearLeaves(table, &mapping->Table, __PollLeafClear, &poll);\n    if (false) {"),
        ("clear runs the barrier", MAPPING,
         "    table->Unit->Barrier();\n    return OS_EOK;", "    return OS_EOK;"),
        # Carried over from the SMMU-500 backend and the mixed suite
        # ("complete removal invalidation").
        ("complete removal invalidation after the clear", MAPPING,
         "mapping->Phase = DMAIOMMUTableMappingInvalidate;", "mapping->Phase = DMAIOMMUTableMappingRemoved; return OS_EOK;"),
        ("remove keeps Invalidate on a stopped invalidation", MAPPING,
         "        mapping->Phase = DMAIOMMUTableMappingInvalidate;\n", ""),
        ("remove sets up a new invalidation after the clear", MAPPING,
         "        start = DMAIOMMUTableMappingInvalidationNew;\n", ""),
        ("remove goes on with an invalidation an earlier call set up", MAPPING,
         "    start = DMAIOMMUTableMappingInvalidationContinue;\n    if",
         "    start = DMAIOMMUTableMappingInvalidationNew;\n    if"),
        # Carried over from the SMMUv3 backend and the mixed suite
        # ("complete removal invalidation").
        ("complete removal invalidation", MAPPING,
         remove_invalidate + "    mapping->Phase = DMAIOMMUTableMappingRemoved;",
         "    (void)start;\n    mapping->Phase = DMAIOMMUTableMappingRemoved;"),
        ("remove stops when the invalidation fails", MAPPING,
         "    if (status != OS_EOK) {\n        return __StepStopped(\"DMAIOMMUTableMappingRemove\", \"invalidating\"",
         "    if (false) {\n        return __StepStopped(\"DMAIOMMUTableMappingRemove\", \"invalidating\""),
        ("remove marks the mapping removed", MAPPING,
         "    mapping->Phase = DMAIOMMUTableMappingRemoved;\n    return OS_EOK;\n}", "    return OS_EOK;\n}"),

        # Destroy.
        ("destroy only from Prepared or Removed", MAPPING,
         "if (mapping->Phase != DMAIOMMUTableMappingPrepared && mapping->Phase != DMAIOMMUTableMappingRemoved) {",
         "if (false) {"),
        ("destroy from Prepared", MAPPING,
         "if (mapping->Phase != DMAIOMMUTableMappingPrepared && mapping->Phase != DMAIOMMUTableMappingRemoved) {",
         "if (mapping->Phase != DMAIOMMUTableMappingRemoved) {"),
        ("destroy from Removed", MAPPING,
         "if (mapping->Phase != DMAIOMMUTableMappingPrepared && mapping->Phase != DMAIOMMUTableMappingRemoved) {",
         "if (mapping->Phase != DMAIOMMUTableMappingPrepared) {"),
        ("destroy fails the unit", MAPPING,
         "        table->Unit->Fail(table->Unit->Context, OS_EBUSY);\n", ""),
        ("destroy fails the unit with OS_EBUSY", MAPPING,
         "table->Unit->Fail(table->Unit->Context, OS_EBUSY);", "table->Unit->Fail(table->Unit->Context, OS_EUNKNOWN);"),
        ("destroy passes a failed release on", MAPPING,
         "        return status;\n    }\n    return OS_EOK;\n}", "    }\n    return OS_EOK;\n}"),
    )
    for mutation in mutations:
        host_run(output, mutation)
        print("Mutation rejected:", mutation[0], flush=True)
    print("IOMMU mapping steps:", len(mutations), "mutations rejected", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-iommu-table-mapping-") as directory:
        output = Path(directory)
        host_run(output)
        compile_target(output)
        if args.mutation_check:
            run_mutations(output)


if __name__ == "__main__":
    main()
