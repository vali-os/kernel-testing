#!/usr/bin/env python3
"""Check the shared IOMMU page table builder with the Arm format and a test format."""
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

IOMMU = Path("kernel/memory/dma/iommu/backend")
HEADERS = Path("kernel/include/dma/iommu")
TABLE = IOMMU / "page-table.c"
SMMU = Path(arm64_modules.module_dir("smmu-stage2"))
FORMAT = Path(arm64_modules.source("smmu-stage2", "stage2-format.c"))


def prepare(output):
    # Mutations run on a source copy. The copy keeps the repository layout, so
    # the relative includes of the sources resolve as they do in a normal build.
    paths = [IOMMU / name for name in ("page-table.c", "memory.c")]
    paths += [HEADERS / "page-table.h"]
    paths += [Path(arm64_modules.source("smmu-stage2", name)) for name in ("stage2.h", "stage2-format.c", "stage2-format.h")]
    paths += [Path("testing/iommu/page_table_test.c")]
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
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
             "-I" + str(output / "kernel/include")]
    for directory in ("testing/include", "kernel/include", "librt/libos/include"):
        flags += ["-I" + str(ROOT / directory)]
    flags += arm64_modules.include_flags(root=output) + arm64_modules.include_flags()
    for directory in ("librt/libds/include", "librt/libddk/system/include", "boot/include"):
        flags += ["-isystem", str(ROOT / directory)]
    sources = [output / "testing/iommu/page_table_test.c", output / TABLE, output / FORMAT,
               output / IOMMU / "memory.c", ROOT / "kernel/components/memory.c",
               ROOT / "kernel/utils/memory_stack.c", ROOT / "librt/libds/list.c"]
    binary = output / "page-table-test"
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
    # The builder is part of every kernel, so it must build for each supported
    # ABI with the production compiler.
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
        subprocess.run(flags + ["-c", str(ROOT / TABLE), "-o", str(output / "page-table.obj")], check=True)
        # The header must compile by itself under the production target ABI.
        header = output / "header.c"
        header.write_text('#include <dma/iommu/page-table.h>\n')
        subprocess.run(flags + ["-fsyntax-only", str(header)], check=True)
        print("IOMMU page tables:", arch, "production and standalone header compilation passed", flush=True)


def run_mutations(output):
    mutations = (
        ("device range limit", TABLE,
         "config->DeviceAddress > unit->AddressLimit ||", "false ||"),
        ("device range last byte", TABLE,
         "config->Length - 1 > unit->AddressLimit - config->DeviceAddress", "false"),
        ("physical output limit", TABLE,
         "address > unit->PhysicalLimit", "address > unit->AddressLimit"),
        ("physical output last byte", TABLE,
         "length - 1 > unit->PhysicalLimit - address", "false"),
        ("extents cover the range", TABLE,
         "if (total != config->Length) {", "if (false) {"),
        ("direction check", TABLE,
         "config->Direction != DMABidirectional) {", "false) {"),
        ("extent alignment", TABLE,
         "address % DMA_IOMMU_PAGE_SIZE != 0 ||", "false ||"),
        ("worst case page count", TABLE,
         "(config->DeviceAddress >> shift) + 1;", "(config->DeviceAddress >> shift);"),
        ("arena bound", TABLE,
         "if (count > unit->Memory->PageCount) {", "if (false) {"),
        ("arena bound from the pool size", TABLE,
         "if (count > unit->Memory->PageCount) {", "if (count > 512U) {"),
        ("mapping counter overflow", TABLE,
         "if (table->MappingCount == UINT32_MAX) {", "if (false) {"),
        ("return partial reservation", TABLE,
         "cleanupStatus = __FreePages(table, &mapping->SparePages);", "cleanupStatus = OS_EOK;"),
        ("count reservation", TABLE,
         "table->MappingCount++;", "table->MappingCount += 0;"),
        ("count release", TABLE,
         "table->MappingCount--;", "table->MappingCount -= 0;"),
        ("release without reservation", TABLE,
         "if (table->MappingCount == 0) {", "if (false) {"),
        ("fail the unit", TABLE,
         "table->Unit->Fail(table->Unit->Context, status);", "(void)status;"),
        ("failed root allocation latches", TABLE,
         "if (unit->Memory->State == DMAIOMMUMemoryFailed) {\n            ERROR(\"DMAIOMMUPageTableCreate",
         "if (false) {\n            ERROR(\"DMAIOMMUPageTableCreate"),
        ("failed page allocation latches", TABLE,
         "if (unit->Memory->State == DMAIOMMUMemoryFailed) {\n                ERROR(\"__ReservePages",
         "if (false) {\n                ERROR(\"__ReservePages"),
        ("barrier before publishing a table", TABLE,
         "unit->Barrier();", "(void)unit;"),
        ("existing leaf", TABLE,
         "if (__ReadEntry(leafTable, entrySize, leafIndex) != DMA_IOMMU_PAGE_TABLE_EMPTY) {", "if (false) {"),
        ("poll before every written page", TABLE,
         "status = poll(pollContext);\n            if (status != OS_EOK) {\n                return status;\n            }\n\n            deviceAddress = config->DeviceAddress + mapping->InstalledBytes;\n            status = __FindLeaf(table, mapping, deviceAddress, true, &leafTable, &leafIndex);",
         "deviceAddress = config->DeviceAddress + mapping->InstalledBytes;\n            status = __FindLeaf(table, mapping, deviceAddress, true, &leafTable, &leafIndex);"),
        ("poll before every cleared page", TABLE,
         "status = poll(pollContext);\n        if (status != OS_EOK) {\n            return status;\n        }\n\n        deviceAddress = mapping->Config->DeviceAddress",
         "deviceAddress = mapping->Config->DeviceAddress"),
        ("record installed prefix", TABLE,
         "mapping->InstalledBytes += DMA_IOMMU_PAGE_SIZE;", "mapping->InstalledBytes += 2 * DMA_IOMMU_PAGE_SIZE;"),
        ("clear removed leaf", TABLE,
         "status = __WriteEntry(table, leafTable, entrySize, leafIndex, DMA_IOMMU_PAGE_TABLE_EMPTY);", "status = OS_EOK;"),
        ("clear from the end of the prefix", TABLE,
         "mapping->InstalledBytes - DMA_IOMMU_PAGE_SIZE;", "mapping->InstalledBytes;"),
        ("shrink installed prefix", TABLE,
         "mapping->InstalledBytes -= DMA_IOMMU_PAGE_SIZE;", "mapping->InstalledBytes = 0;"),
        ("leaf output address", TABLE,
         "physicalAddress = config->Extents[index].Address + extentOffset;", "physicalAddress = config->Extents[index].Address;"),

        # The spare pages that are left after a full write go back to the pool.
        ("return the unused pages after a full write", TABLE,
         "    status = __FreePages(table, &mapping->SparePages);\n    if (status != OS_EOK) {\n        return status;\n    }\n    return OS_EOK;\n",
         "    return OS_EOK;\n"),
        ("report a failed return after a full write", TABLE,
         "    status = __FreePages(table, &mapping->SparePages);\n    if (status != OS_EOK) {\n        return status;\n    }\n    return OS_EOK;\n",
         "    (void)__FreePages(table, &mapping->SparePages);\n    return OS_EOK;\n"),
        ("failed page return latches", TABLE,
         "status);\n            return __FailTable(table, status);\n        }\n\n        if (list_remove(pages, &page->Link) != 0) {",
         "status);\n            return status;\n        }\n\n        if (list_remove(pages, &page->Link) != 0) {"),
        ("return the pages only after the last leaf", TABLE,
         "            mapping->InstalledBytes += DMA_IOMMU_PAGE_SIZE;\n",
         "            mapping->InstalledBytes += DMA_IOMMU_PAGE_SIZE;\n            (void)__FreePages(table, &mapping->SparePages);\n"),
        ("a write stopped by poll keeps its spare pages", TABLE,
         "            status = poll(pollContext);\n            if (status != OS_EOK) {\n",
         "            status = poll(pollContext);\n            if (status != OS_EOK) {\n                (void)__FreePages(table, &mapping->SparePages);\n"),
        ("a write stopped by an existing leaf keeps its spare pages", TABLE,
         "                return OS_EEXISTS;\n",
         "                (void)__FreePages(table, &mapping->SparePages);\n                return OS_EEXISTS;\n"),
        ("a write stopped by a damaged table keeps its spare pages", TABLE,
         "            status = __FindLeaf(table, mapping, deviceAddress, true, &leafTable, &leafIndex);\n            if (status != OS_EOK) {\n",
         "            status = __FindLeaf(table, mapping, deviceAddress, true, &leafTable, &leafIndex);\n            if (status != OS_EOK) {\n                (void)__FreePages(table, &mapping->SparePages);\n"),

        # Geometry: the shift of each depth comes from the level count and bits per level.
        ("shift formula", TABLE,
         "__FormatLevelBits(format) * (format->Levels - 1U - depth)",
         "__FormatLevelBits(format) * (format->Levels - depth)"),
        ("shift formula of a fixed 4-level walk", TABLE,
         "__FormatLevelBits(format) * (format->Levels - 1U - depth)",
         "__FormatLevelBits(format) * (3U - depth)"),
        ("walk depth", TABLE,
         "for (depth = 0; depth < format->Levels - 1U; depth++) {\n        index =",
         "for (depth = 0; depth < 3U; depth++) {\n        index ="),
        ("leaf index", TABLE,
         "*leafIndexOut = (address >> DMA_IOMMU_PAGE_SHIFT) & levelMask;", "*leafIndexOut = (address >> 21U) & levelMask;"),

        # The format callbacks, each ignored or given the wrong level.
        ("EncodeTable ignored", TABLE,
         "encoded = unit->Format->EncodeTable(page->Block.PhysicalAddress, level);",
         "encoded = page->Block.PhysicalAddress | 3ULL;"),
        ("EncodeTable with the next level", TABLE,
         "EncodeTable(page->Block.PhysicalAddress, level);", "EncodeTable(page->Block.PhysicalAddress, level + 1U);"),
        ("EncodeTable with the root level", TABLE,
         "EncodeTable(page->Block.PhysicalAddress, level);", "EncodeTable(page->Block.PhysicalAddress, 0);"),
        ("EncodeLeaf ignored", TABLE,
         "encoded = format->EncodeLeaf(\n                    physicalAddress,\n"
         "                    config->Direction,\n                    config->Kind\n                );",
         "(void)format;\n                encoded = physicalAddress | 3ULL;"),
        ("EncodeLeaf with the wrong direction", TABLE,
         "                    physicalAddress,\n                    config->Direction,\n                    config->Kind\n",
         "                    physicalAddress,\n                    DMABidirectional,\n                    config->Kind\n"),
        ("EncodeLeaf with the RAM kind", TABLE,
         "                    physicalAddress,\n                    config->Direction,\n                    config->Kind\n",
         "                    physicalAddress,\n                    config->Direction,\n                    DMAIOMMUPageRam\n"),
        ("EncodeLeaf with the device register kind", TABLE,
         "                    physicalAddress,\n                    config->Direction,\n                    config->Kind\n",
         "                    physicalAddress,\n                    config->Direction,\n                    DMAIOMMUPageDeviceRegister\n"),
        ("page kind check", TABLE,
         "if (config->Kind != DMAIOMMUPageRam && config->Kind != DMAIOMMUPageDeviceRegister) {", "if (false) {"),
        ("IsTable ignored", TABLE,
         "if (!unit->Format->IsTable(entry, level)) {", "if (false) {"),
        ("IsTable with the root level", TABLE,
         "if (!unit->Format->IsTable(entry, level)) {", "if (!unit->Format->IsTable(entry, 0)) {"),
        ("IsTable level passed from the walk", TABLE,
         "status = __FollowTableEntry(table, entry, depth, &current);",
         "status = __FollowTableEntry(table, entry, depth + 1U, &current);"),
        ("EncodeTable level passed from the walk", TABLE,
         "status = __LinkSparePage(table, mapping, current, index, depth);",
         "status = __LinkSparePage(table, mapping, current, index, 0);"),
        ("GetAddress ignored", TABLE,
         "physical = unit->Format->GetAddress(entry);", "physical = entry & 0x0000FFFFFFFFF000ULL;"),
        ("GetAddress replaced by the raw entry", TABLE,
         "physical = unit->Format->GetAddress(entry);", "physical = entry;"),

        # The Levels, entry width and leaf size hint checks at table creation.
        ("Levels validation", TABLE,
         "if (format->Levels < DMA_IOMMU_PAGE_TABLE_MIN_LEVELS || format->Levels > DMA_IOMMU_PAGE_TABLE_MAX_LEVELS) {",
         "if (false) {"),
        ("fewest levels", HEADERS / "page-table.h",
         "#define DMA_IOMMU_PAGE_TABLE_MIN_LEVELS 2U", "#define DMA_IOMMU_PAGE_TABLE_MIN_LEVELS 1U"),
        ("most levels", HEADERS / "page-table.h",
         "#define DMA_IOMMU_PAGE_TABLE_MAX_LEVELS 6U", "#define DMA_IOMMU_PAGE_TABLE_MAX_LEVELS 5U"),
        ("entry size and level bits pairing", TABLE,
         "if ((size_t)DMA_IOMMU_PAGE_SIZE != ((size_t)1U << levelBits) * entrySize) {", "if (false) {"),
        ("32-bit entry width", TABLE,
         "return format->EntrySize == 0 ? 8U : format->EntrySize;", "return 8U;"),
        ("10-bit level indexing", TABLE,
         "return format->LevelBits == 0 ? DMA_IOMMU_PAGE_TABLE_LEVEL_BITS : format->LevelBits;",
         "return DMA_IOMMU_PAGE_TABLE_LEVEL_BITS;"),
        ("leaf hint device alignment", TABLE,
         "uint64_t offsetInRun = deviceAddress & (size - 1ULL);",
         "(void)deviceAddress;\n        uint64_t offsetInRun = 0;"),
        ("leaf hint physical alignment", TABLE,
         "(physicalAddress & (size - 1ULL)) == offsetInRun &&", "((void)physicalAddress, true) &&"),
        ("leaf hint extent start", TABLE,
         "extentOffset >= offsetInRun &&", "true &&"),
        ("leaf hint extent end", TABLE,
         "extentLength - (extentOffset - offsetInRun) >= size) {", "((void)extentLength, true)) {"),
        ("address limit fits the levels", TABLE,
         "if (coveredBits < 64U && (unit->AddressLimit >> coveredBits) != 0) {", "if (false) {"),
        ("address limit one bit short", TABLE,
         "if (coveredBits < 64U && (unit->AddressLimit >> coveredBits) != 0) {",
         "if (coveredBits < 63U && (unit->AddressLimit >> (coveredBits + 1U)) != 0) {"),
        ("format callbacks are required", TABLE,
         "if (format->EncodeTable == NULL || format->EncodeLeaf == NULL ||\n        format->IsTable == NULL || format->GetAddress == NULL) {",
         "if (false) {"),

        # The four kinds of flushed range, and the context passed to Flush.
        ("flush the root", TABLE,
         "    __FlushEntries(table, table->Root.VirtualAddress, rootSize);\n", ""),
        ("flush a new table page", TABLE,
         "    __FlushEntries(table, page->Block.VirtualAddress, DMA_IOMMU_PAGE_SIZE);\n", ""),
        ("flush a new table page before the barrier", TABLE,
         "    __FlushEntries(table, page->Block.VirtualAddress, DMA_IOMMU_PAGE_SIZE);\n    unit->Barrier();\n",
         "    unit->Barrier();\n    __FlushEntries(table, page->Block.VirtualAddress, DMA_IOMMU_PAGE_SIZE);\n"),
        ("flush the parent entry", TABLE,
         "    __FlushEntries(table, __EntryPointer(parentTable, entrySize, entryIndex), entrySize);\n", ""),
        ("flush a written leaf", TABLE,
         "            __FlushEntries(table, __EntryPointer(leafTable, entrySize, leafIndex), entrySize);\n", ""),
        ("flush a cleared leaf", TABLE,
         "        __FlushEntries(table, __EntryPointer(leafTable, entrySize, leafIndex), entrySize);\n        mapping->InstalledBytes -=",
         "        mapping->InstalledBytes -="),
        ("flush context", TABLE,
         "unit->Flush(unit->Context, (const void*)entries, length);", "unit->Flush(NULL, (const void*)entries, length);"),

        # DMAIOMMUPageTableReadLeaf.
        ("read leaf above the limit", TABLE,
         "if (deviceAddress > unit->AddressLimit) {", "if (false) {"),
        ("read leaf entry not reset on error", TABLE,
         "    *entryOut = DMA_IOMMU_PAGE_TABLE_EMPTY;\n    if (deviceAddress", "    if (deviceAddress"),
        ("read leaf treats an empty entry on the way as damage", TABLE,
         "        if (entry == DMA_IOMMU_PAGE_TABLE_EMPTY) {\n            return OS_EOK;\n        }\n", ""),
        ("read leaf fails the unit", TABLE,
         "status = __DecodeTableEntry(table, entry, level, &current);",
         "status = __FollowTableEntry(table, entry, level, &current);"),
        ("read leaf passes the wrong level", TABLE,
         "status = __DecodeTableEntry(table, entry, level, &current);",
         "status = __DecodeTableEntry(table, entry, 0, &current);"),
        ("read leaf stops one level early", TABLE,
         "for (level = 0; level + 1U < unit->Format->Levels; level++) {",
         "for (level = 0; level + 2U < unit->Format->Levels; level++) {"),
        ("read leaf index", TABLE,
         "*entryOut = __ReadEntry(current, entrySize, (deviceAddress >> DMA_IOMMU_PAGE_SHIFT) & levelMask);",
         "*entryOut = __ReadEntry(current, entrySize, (deviceAddress >> 21U) & levelMask);"),
        ("read leaf table index", TABLE,
         "(deviceAddress >> __LevelShift(unit->Format, level)) & __IndexMask(unit->Format, level)",
         "(deviceAddress >> __LevelShift(unit->Format, 0)) & __IndexMask(unit->Format, level)"),

        # The Arm format as the builder uses it. Its own test checks the bits.
        ("Arm table entry type", FORMAT,
         "return (entry & ARM_SMMU_S2_TYPE_MASK) == ARM_SMMU_S2_TABLE;", "return entry != 0;"),
        ("Arm 3-level choice", FORMAT,
         "        return &g_format3Levels[0];", "        return &g_format4Levels;"),
        ("Arm level 0 start at 40 output bits", FORMAT,
         "if (__Level0StartAllowed(outputBits)) {\n        return &g_format4Levels;",
         "if (true) {\n        return &g_format4Levels;"),

        # A root of several joined pages.
        ("root index mask", TABLE,
         "return (entries << format->RootPageShift) - 1U;",
         "return entries - 1U;"),
        ("root index mask in the walk", TABLE,
         "index = (address >> __LevelShift(format, depth)) & __IndexMask(format, depth);",
         "index = (address >> __LevelShift(format, depth)) & levelMask;"),
        ("root index mask in a leaf read", TABLE,
         "& __IndexMask(unit->Format, level)", "& levelMask"),
        ("root size", TABLE,
         "return (size_t)DMA_IOMMU_PAGE_SIZE << format->RootPageShift;", "return DMA_IOMMU_PAGE_SIZE;"),
        ("root aligned to its size", TABLE,
         "        rootSize,\n        rootSize,\n", "        rootSize,\n        DMA_IOMMU_PAGE_SIZE,\n"),
        ("flush only the first root page", TABLE,
         "__FlushEntries(table, table->Root.VirtualAddress, rootSize);",
         "__FlushEntries(table, table->Root.VirtualAddress, DMA_IOMMU_PAGE_SIZE);"),
        ("address limit counts the root bits", TABLE,
         " +\n                  format->RootPageShift;", ";"),
        ("root page shift validation", TABLE,
         "if (format->RootPageShift > DMA_IOMMU_PAGE_TABLE_MAX_ROOT_PAGE_SHIFT) {", "if (false) {"),
        ("most root pages", HEADERS / "page-table.h",
         "#define DMA_IOMMU_PAGE_TABLE_MAX_ROOT_PAGE_SHIFT 4U", "#define DMA_IOMMU_PAGE_TABLE_MAX_ROOT_PAGE_SHIFT 5U"),
    )
    for mutation in mutations:
        host_run(output, mutation)
        print("Mutation rejected:", mutation[0], flush=True)
    print("IOMMU page tables:", len(mutations), "mutations rejected", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-iommu-page-table-") as directory:
        output = Path(directory)
        host_run(output)
        compile_target(output)
        if args.mutation_check:
            run_mutations(output)


if __name__ == "__main__":
    main()
