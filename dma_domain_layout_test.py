"""Validate the address settings of translated DMA domains (B5 of docs/iommu-patch-4b.md)."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile
from shm_device_test import ROOT, run_host_test

SOURCE = ROOT / "kernel/memory/dma/domain_layout.c"
HEADER = str(ROOT / "kernel/memory/dma/domain_layout.h")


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
                       "-o", str(output / (arch + "-domain-layout.obj"))], check=True)
        print("DMA domain layout production compilation passed:", arch, flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    sources = ("testing/dma_domain_layout_test.c",)
    run_host_test("dma-domain-layout-test", HEADER, sources)
    with tempfile.TemporaryDirectory(prefix="vali-dma-domain-layout-") as directory:
        output = Path(directory)
        compile_targets(output)
        if not args.mutation_check:
            return
        original = SOURCE.read_text()
        mutations = (
            ("accept domain ID 0", "id == 0 || (id & DMA_DOMAIN_REQUESTER_GROUP_BIT) != 0",
             "(id & DMA_DOMAIN_REQUESTER_GROUP_BIT) != 0"),
            ("forget the requester group bit", "layout.RequesterGroup = id | DMA_DOMAIN_REQUESTER_GROUP_BIT;",
             "layout.RequesterGroup = id;"),
            ("start the bounds at 0", "layout.Bounds.First = DMA_DOMAIN_FIRST_ADDRESS;",
             "layout.Bounds.First = 0;"),
            ("round the limit up", "last = (addressLimit & ~mask) - 1;", "last = addressLimit | mask;"),
            ("accept a limit with no room", "if (last < DMA_DOMAIN_FIRST_ADDRESS + mask) {", "if (false) {"),
            ("accept invalid windows", "if (!__PciWindowValid(window)) {", "if (false) {"),
            ("reserve port I/O windows", "if (window->Space == PciAddressIo) {", "if (false) {"),
            ("narrow windows to granules", "range.First = window->BusBase & ~mask;",
             "range.First = (window->BusBase + mask) & ~mask;"),
            ("keep windows outside the bounds",
             "if (range.Last < layout->Bounds.First || range.First > layout->Bounds.Last) {", "if (false) {"),
            ("skip cutting below the bounds", "if (range.First < layout->Bounds.First) {", "if (false) {"),
            ("skip cutting above the bounds", "if (range.Last > layout->Bounds.Last) {", "if (false) {"),
            ("never merge", "if (range.First > entry->Last || entry->First > range.Last) {", "if (true) {"),
            ("skip the entry after a merge", "        layout->ReservedCount--;\n    }",
             "        layout->ReservedCount--;\n        index++;\n    }"),
            ("leave the list unsorted", "if (layout->Reserved[index].First > range.First) {", "if (false) {"),
            ("refuse a full list one entry early", "if (layout->ReservedCount == DMA_DOMAIN_MAX_RESERVED) {",
             "if (layout->ReservedCount == DMA_DOMAIN_MAX_RESERVED - 1) {"),
            ("hide a full list",
             "| mask;\n\n        status = __AddReservedInBounds(&layout, range);\n        if (status != OS_EOK) {",
             "| mask;\n\n        status = __AddReservedInBounds(&layout, range);\n        if (false) {"),
            # The reserved ranges of the unit.
            ("accept a missing list of unit ranges", "        (unitRanges == NULL && unitRangeCount != 0) ||\n", ""),
            ("ignore the unit ranges", "for (uint32_t i = 0; i < unitRangeCount; i++) {",
             "for (uint32_t i = 0; i < unitRangeCount && false; i++) {"),
            ("ignore every unit range after the first", "for (uint32_t i = 0; i < unitRangeCount; i++) {",
             "for (uint32_t i = 0; i < unitRangeCount && i < 1; i++) {"),
            ("reserve the first unit range each time",
             ".First = unitRanges[i].First, .Last = unitRanges[i].Last", ".First = unitRanges[0].First, .Last = unitRanges[0].Last"),
            ("reserve one granule of a unit range", ".Last = unitRanges[i].Last",
             ".Last = unitRanges[i].First | mask"),
            ("add unit ranges without cutting them",
             ".Last = unitRanges[i].Last };\n\n        status = __AddReservedInBounds(&layout, range);",
             ".Last = unitRanges[i].Last };\n\n        status = __AddReserved(&layout, range);"),
            ("hide a full list from a unit range",
             ".Last = unitRanges[i].Last };\n\n        status = __AddReservedInBounds(&layout, range);\n"
             "        if (status != OS_EOK) {",
             ".Last = unitRanges[i].Last };\n\n        status = __AddReservedInBounds(&layout, range);\n"
             "        if (false) {"),
            # The memory that firmware keeps in use (F5 of docs/iommu-patch-5e.md).
            ("accept a missing list of firmware ranges",
             "        (firmwareRanges == NULL && firmwareRangeCount != 0) ||\n", ""),
            ("ignore the firmware ranges", "for (uint32_t i = 0; i < firmwareRangeCount; i++) {",
             "for (uint32_t i = 0; i < firmwareRangeCount && false; i++) {"),
            ("ignore every firmware range after the first", "for (uint32_t i = 0; i < firmwareRangeCount; i++) {",
             "for (uint32_t i = 0; i < firmwareRangeCount && i < 1; i++) {"),
            ("reserve one granule of a firmware range", ".Last = firmwareRanges[i].Last",
             ".Last = firmwareRanges[i].First | mask"),
            ("add firmware ranges without cutting them",
             ".Last = firmwareRanges[i].Last };\n\n        status = __AddReservedInBounds(&layout, range);",
             ".Last = firmwareRanges[i].Last };\n\n        status = __AddReserved(&layout, range);"),
            ("hide a full list from a firmware range",
             ".Last = firmwareRanges[i].Last };\n\n        status = __AddReservedInBounds(&layout, range);\n"
             "        if (status != OS_EOK) {",
             ".Last = firmwareRanges[i].Last };\n\n        status = __AddReservedInBounds(&layout, range);\n"
             "        if (false) {"),
        )
        for name, before, after in mutations:
            assert original.count(before) == 1, name
            mutant = output / "domain_layout_mutant.c"
            mutant.write_text(original.replace(before, after))
            extra = ('-DDMA_DOMAIN_LAYOUT_SOURCE="' + str(mutant) + '"',
                     "-I" + str(ROOT / "kernel/memory/dma"))
            run_host_test("dma-domain-layout-mutant", HEADER, sources, extra, mutation=name)
            print("Rejected DMA domain layout mutation:", name, flush=True)


if __name__ == "__main__":
    main()
