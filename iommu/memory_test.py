#!/usr/bin/env python3
"""Check the shared IOMMU table memory pool against the real kernel allocators."""
import argparse
import os
from pathlib import Path
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
IOMMU = ROOT / "kernel/memory/dma/iommu/backend"
HEADERS = ROOT / "kernel/include/dma/iommu"


def host_run(output, mutation=None):
    files = {"memory.c": (IOMMU / "memory.c").read_text(),
             "memory.h": (HEADERS / "memory.h").read_text()}
    if mutation:
        name, source, before, after = mutation
        assert files[source].count(before) == 1, name
        files[source] = files[source].replace(before, after)
    (output / "memory.c").write_text(files["memory.c"])
    header_dir = output / "include/dma/iommu"
    header_dir.mkdir(parents=True, exist_ok=True)
    (header_dir / "memory.h").write_text(files["memory.h"])
    test = (ROOT / "testing/iommu/memory_test.c").read_text()
    (output / "test.c").write_text(test)
    flags = [os.environ.get("CC", "clang"), "-std=c11", "-DVALI", "-fms-extensions",
             "-fasm-blocks", "-DKERNELAPI=", "-DKERNELABI=", "-DSERVICEAPI=static inline",
             "-DSERVICEABI=", "-DLIBC_KERNEL", "-D__LIBDS_KERNEL__", "-DTEST_ARM64",
             "-U__amd64__", "-D__aarch64__", '-DPRIuIN="zu"', '-DPRIiIN="zi"', '-DPRIxIN="zx"',
             "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-unused-parameter",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
             "-I" + str(output / "include")]
    for directory in ("testing/include", "kernel/include", "librt/libos/include"):
        flags += ["-I" + str(ROOT / directory)]
    for directory in ("librt/libds/include", "librt/libddk/system/include", "boot/include"):
        flags += ["-isystem", str(ROOT / directory)]
    binary = output / "memory-test"
    sources = [output / "test.c", output / "memory.c", ROOT / "kernel/components/memory.c",
               ROOT / "kernel/utils/memory_stack.c"]
    subprocess.run(flags + [str(path) for path in sources]
                   + ["-Wl,--wrap=SystemMemoryReleaseAllocation", "-o", str(binary)], check=True)
    result = subprocess.run([str(binary)], timeout=60, capture_output=mutation is not None,
                            env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})
    if mutation is None:
        result.check_returncode()
    elif (result.returncode != -signal.SIGABRT or b"Assertion" not in result.stderr
          or b"AddressSanitizer" in result.stderr or b"runtime error:" in result.stderr):
        raise AssertionError(f"Mutation did not fail cleanly at an assertion: {mutation[0]}\n"
                             + (result.stdout + result.stderr).decode(errors="replace"))


def compile_target(output):
    # The shared helpers are part of every kernel, so they must build for each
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
        for name in ("memory", "deadline"):
            subprocess.run(flags + ["-c", str(IOMMU / (name + ".c")), "-o", str(output / (name + ".obj"))],
                           check=True)
            # Each header must compile by itself under the production target ABI.
            header = output / "header.c"
            header.write_text(f'#include <dma/iommu/{name}.h>\n')
            subprocess.run(flags + ["-fsyntax-only", str(header)], check=True)
        print("IOMMU table memory:", arch, "production and standalone header compilation passed", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-iommu-memory-") as directory:
        output = Path(directory)
        host_run(output)
        compile_target(output)
        if not args.mutation_check:
            return
        mutations = (
            ("physical final byte", "memory.c", "length - 1 > physicalLimit -", "length - 1 >= physicalLimit -"),
            ("physical base limit", "memory.c", "memory->Allocation.PhysicalBase > physicalLimit ||", "false ||"),
            ("arena zeroing", "memory.c", "memset((void*)memory->Mapping, 0, length);", "// Mutant omits initial zeroing."),
            ("block zeroing", "memory.c", "memset(block.VirtualAddress, 0, length);", "// Mutant exposes old descriptors."),
            ("persistent CPU mapping", "memory.c", "MAPPING_COMMIT | MAPPING_PERSISTENT", "MAPPING_COMMIT"),
            ("pool cache policy", "memory.c", "if (!memory->Allocation.Cached)", "if (memory->Allocation.Cached)"),
            ("physical alignment", "memory.c", "        length,\n        alignment,\n        0,\n        &physical",
             "        length,\n        0,\n        0,\n        &physical"),
            ("exact block length", "memory.c", "memory->BlockPages[first] != count", "false"),
            ("virtual offset", "memory.c", "block->VirtualAddress != (void*)(memory->Mapping + offset)", "false"),
            ("interior page tracking", "memory.c", "memory->BlockPages[first + i] = __INTERIOR_PAGE;", "memory->BlockPages[first + i] = 0;"),
            ("duplicate block rejection", "memory.c", "memset(&memory->BlockPages[first], 0, count * sizeof(*memory->BlockPages));", "// Mutant keeps released block metadata."),
            ("clear returned block", "memory.c", "memset(block, 0, sizeof(*block));", "// Mutant keeps the caller's record."),
            ("live block destruction", "memory.c", "if (memory->BlockCount != 0)", "if (false)"),
            ("closing allocation gate", "memory.c", "memory->State == DMAIOMMUMemoryReady ?", "memory->State != DMAIOMMUMemoryEmpty ?"),
            ("failed state latch", "memory.c", "memory->State = DMAIOMMUMemoryFailed;", "// Mutant leaves allocation enabled."),
            ("preserve unmap failure", "memory.c", "ERROR(\"DMAIOMMUMemoryDestroy: CPU unmap failed: %u\", status);\n            return status;", "ERROR(\"DMAIOMMUMemoryDestroy: CPU unmap failed: %u\", status);"),
            ("unmap exactly once", "memory.c", "memory->Mapping = 0;", "// Mutant repeats CPU unmap."),
            ("final free-page count", "memory.c", "MemoryStackFreeBlockCount(&memory->FreePages) != memory->PageCount", "false"),
            ("final block table", "memory.c", "memory->BlockPages[i] != 0", "false"),
            ("largest arena check", "memory.c", "length == 0 || length > DMA_IOMMU_MEMORY_MAX_SIZE) {", "length == 0) {"),
            ("largest arena size", "memory.h", "(UINT16_MAX - 1U)", "UINT16_MAX"),
            ("block larger than its arena", "memory.c",
             "if (memory->PageCount != 0 && length > memory->PageCount * DMA_IOMMU_MEMORY_PAGE_SIZE) {", "if (false) {"),
        )
        for mutation in mutations:
            host_run(output, mutation)
            print("Rejected arena mutation:", mutation[0], flush=True)


if __name__ == "__main__":
    main()
