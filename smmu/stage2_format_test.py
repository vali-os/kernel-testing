#!/usr/bin/env python3
"""Check the Arm stage 2 descriptor bits and the table format of the SMMU backends."""
import argparse
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "testing"))
import arm64_modules

SMMU = Path(arm64_modules.module_dir("smmu-stage2"))
FORMAT = Path(arm64_modules.source("smmu-stage2", "stage2-format.c"))
HEADER = Path(arm64_modules.source("smmu-stage2", "stage2-format.h"))
STAGE2_HEADER = Path(arm64_modules.source("smmu-stage2", "stage2.h"))
IOMMU = Path("kernel/memory/dma/iommu")


def prepare(output):
    # Mutations run on a source copy. The copy keeps the repository layout, so
    # the relative includes of the sources resolve as they do in a normal build.
    paths = [Path(arm64_modules.source("smmu-stage2", name)) for name in ("stage2.h", "stage2-format.c", "stage2-format.h")]
    paths += [Path("testing/smmu/stage2_format_test.c")]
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
    flags += arm64_modules.include_flags(root=output) + arm64_modules.include_flags()
    for directory in ("librt/libds/include", "librt/libddk/system/include", "boot/include"):
        flags += ["-isystem", str(ROOT / directory)]
    sources = [output / "testing/smmu/stage2_format_test.c", output / FORMAT]
    binary = output / "stage2-format-test"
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
    flags = [os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang"),
             "--target=aarch64-uml-vali", "-std=gnu11", "-fms-extensions", "-ffreestanding",
             "-nostdlibinc", "-O2", "-Wall", "-Werror", "-march=armv8-a", "-mno-outline-atomics",
             "-D__LIBDS_KERNEL__", "-DLIBC_KERNEL"]
    for directory in ("kernel/include", "boot/include", "librt/libc/include", "librt/libos/include",
                      "librt/libddk/system/include", "librt/libds/include"):
        flags += ["-I" + str(ROOT / directory)]
    flags += arm64_modules.include_flags(root=output) + arm64_modules.include_flags()
    subprocess.run(flags + ["-c", str(ROOT / FORMAT), "-o", str(output / "stage2-format.obj")], check=True)
    # The headers must compile by themselves under the production target ABI.
    for name in (HEADER, STAGE2_HEADER):
        header = output / "header.c"
        header.write_text('#include "' + str(ROOT / name) + '"\n')
        subprocess.run(flags + ["-fsyntax-only", str(header)], check=True)
    print("SMMU stage-2 format: AArch64 production source and standalone headers passed", flush=True)


def run_mutations(output):
    mutations = (
        ("read-only permission", FORMAT,
         "if (direction != DMAToDevice) {", "if (true) {"),
        ("write-only permission", FORMAT,
         "if (direction != DMAFromDevice) {", "if (true) {"),
        ("bidirectional read", FORMAT,
         "if (direction != DMAFromDevice) {", "if (direction == DMAToDevice) {"),
        ("bidirectional write", FORMAT,
         "if (direction != DMAToDevice) {", "if (direction == DMAFromDevice) {"),
        ("execute never", FORMAT,
         "ARM_SMMU_S2_ACCESS_FLAG | ARM_SMMU_S2_EXECUTE_NEVER |", "ARM_SMMU_S2_ACCESS_FLAG |"),
        ("access flag", FORMAT,
         "ARM_SMMU_S2_PAGE | ARM_SMMU_S2_ACCESS_FLAG |", "ARM_SMMU_S2_PAGE |"),
        ("leaf memory type", FORMAT,
         "attributes |= ARM_SMMU_S2_NORMAL_WRITE_BACK;", "attributes |= ARM_SMMU_S2_NORMAL_UNCACHED;"),
        ("leaf shareability", FORMAT,
         "ARM_SMMU_S2_EXECUTE_NEVER |\n                 ARM_SMMU_S2_OUTER_SHAREABLE;",
         "ARM_SMMU_S2_EXECUTE_NEVER |\n                 ARM_SMMU_S2_INNER_SHAREABLE;"),
        ("device register page kind ignored", FORMAT,
         "if (kind == DMAIOMMUPageDeviceRegister) {", "if (false) {"),
        ("RAM mapped as device memory", FORMAT,
         "if (kind == DMAIOMMUPageDeviceRegister) {", "if (true) {"),
        ("device register memory type", FORMAT,
         "attributes |= ARM_SMMU_S2_DEVICE_NGNRE;", "attributes |= ARM_SMMU_S2_NORMAL_UNCACHED;"),
        ("device register pages as nGnRnE", STAGE2_HEADER,
         "#define ARM_SMMU_S2_DEVICE_NGNRE      (1ULL << 2)", "#define ARM_SMMU_S2_DEVICE_NGNRE      (0ULL << 2)"),
        ("device register pages as GRE", STAGE2_HEADER,
         "#define ARM_SMMU_S2_DEVICE_NGNRE      (1ULL << 2)", "#define ARM_SMMU_S2_DEVICE_NGNRE      (3ULL << 2)"),
        ("leaf output address", FORMAT,
         "return pageAddress | attributes;", "return attributes;"),
        ("table descriptor type", FORMAT,
         "return tableAddress | ARM_SMMU_S2_TABLE;", "return tableAddress | 1ULL;"),
        ("table entry type", FORMAT,
         "return (entry & ARM_SMMU_S2_TYPE_MASK) == ARM_SMMU_S2_TABLE;", "return entry != 0;"),
        ("table address mask", FORMAT,
         "return entry & ARM_SMMU_S2_ADDRESS_MASK;", "return entry & ~0xFFFULL;"),
        ("3 levels up to 39 bits", STAGE2_HEADER,
         "#define ARM_SMMU_S2_LEVEL1_INPUT_BITS 39U", "#define ARM_SMMU_S2_LEVEL1_INPUT_BITS 38U"),
        ("level 0 at 40 output bits", FORMAT,
         "return outputBits != ARM_SMMU_S2_NO_LEVEL0_OUTPUT_BITS_40 && outputBits != ARM_SMMU_S2_NO_LEVEL0_OUTPUT_BITS_42;",
         "return outputBits != ARM_SMMU_S2_NO_LEVEL0_OUTPUT_BITS_42;"),
        ("level 0 at 42 output bits", FORMAT,
         "return outputBits != ARM_SMMU_S2_NO_LEVEL0_OUTPUT_BITS_40 && outputBits != ARM_SMMU_S2_NO_LEVEL0_OUTPUT_BITS_42;",
         "return outputBits != ARM_SMMU_S2_NO_LEVEL0_OUTPUT_BITS_40;"),
        ("no level 0 below 44 output bits", FORMAT,
         "return outputBits != ARM_SMMU_S2_NO_LEVEL0_OUTPUT_BITS_40 && outputBits != ARM_SMMU_S2_NO_LEVEL0_OUTPUT_BITS_42;",
         "return outputBits >= 44U;"),
        ("level 0 chosen by the input size", FORMAT,
         "if (__Level0StartAllowed(outputBits)) {\n        return &g_format4Levels;",
         "if (inputBits >= 40U) {\n        return &g_format4Levels;"),
        ("joined root size follows the input bits", FORMAT,
         "return &g_format3Levels[inputBits - ARM_SMMU_S2_LEVEL1_INPUT_BITS];",
         "return &g_format3Levels[1];"),
        ("root of 8 pages", FORMAT,
         ".GetAddress = __GetAddress, .RootPageShift = 3U }", ".GetAddress = __GetAddress, .RootPageShift = 2U }"),
        ("input limit without a level 0 start", FORMAT,
         "    return outputBits;\n}",
         "    return ARM_SMMU_S2_LEVEL1_INPUT_BITS + ARM_SMMU_S2_MAX_ROOT_PAGE_SHIFT;\n}"),
        ("input limit at 44 output bits", FORMAT,
         "        return ARM_SMMU_S2_LEVEL0_INPUT_BITS;", "        return 44U;"),
        ("refuse input wider than the limit", FORMAT,
         "if (inputBits > ArmSMMUStage2InputBitsLimit(outputBits)) {", "if (false) {"),
        ("4-level count", FORMAT,
         "    .Levels        = 4U,", "    .Levels        = 5U,"),
        ("3-level count", FORMAT,
         "{ .Levels = 3U, .EncodeTable = __EncodeTable, .EncodeLeaf = __EncodeLeaf,\n"
         "      .IsTable = __IsTable, .GetAddress = __GetAddress, .RootPageShift = 0U },",
         "{ .Levels = 4U, .EncodeTable = __EncodeTable, .EncodeLeaf = __EncodeLeaf,\n"
         "      .IsTable = __IsTable, .GetAddress = __GetAddress, .RootPageShift = 0U },"),
        ("root level", HEADER,
         "return ARM_SMMU_S2_LEVEL_COUNT - format->Levels;", "return 4U - format->Levels - 1U;"),
        ("unit pool size", HEADER,
         "#define ARM_SMMU_MEMORY_POOL_SIZE (2U * 1024U * 1024U)",
         "#define ARM_SMMU_MEMORY_POOL_SIZE (4U * 1024U * 1024U)"),
        ("write-only descriptor permission", STAGE2_HEADER, "(1ULL << 7)", "(3ULL << 6)"),
        ("execute-never extension", STAGE2_HEADER, "(1ULL << 54)", "(3ULL << 53)"),
        ("descriptor address mask", STAGE2_HEADER, "0x0000FFFFFFFFF000ULL", "0x000FFFFFFFFFF000ULL"),
        ("level count", STAGE2_HEADER,
         "#define ARM_SMMU_S2_LEVEL_COUNT       4U", "#define ARM_SMMU_S2_LEVEL_COUNT       5U"),
    )
    for mutation in mutations:
        host_run(output, mutation)
        print("Mutation rejected:", mutation[0], flush=True)
    print("SMMU stage-2 format:", len(mutations), "mutations rejected", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-smmu-stage2-format-") as directory:
        output = Path(directory)
        host_run(output)
        compile_target(output)
        if args.mutation_check:
            run_mutations(output)


if __name__ == "__main__":
    main()
