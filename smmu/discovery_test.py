#!/usr/bin/env python3
"""Validate production IORT discovery with sanitizers and target compilation."""
import argparse
import os
import re
from pathlib import Path
import signal
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "testing"))
import arm64_modules

SMMU_DISCOVERY = arm64_modules.source("smmu-discovery", "discovery.c")
SMMU_TABLE = arm64_modules.source("smmu-table", "table.c")
IORT_MAIN = arm64_modules.source("firmware-iort", "iort.c")
ACPI_TABLES = arm64_modules.source("firmware-acpi", "tables.c")
IORT_CAT = arm64_modules.source("firmware-iort", "iort-catalogue.c")
IORT_DMA = arm64_modules.source("firmware-iort", "iort-dma.c")
IORT_MSI = arm64_modules.source("firmware-iort", "iort-msi.c")
SMMU_IORT = arm64_modules.source("smmu-iort", "iort.c")
SMMU_IOMMU = arm64_modules.source("smmu", "iommu.c")

SOURCES = ("testing/smmu/discovery_test.c", SMMU_DISCOVERY, SMMU_TABLE,
           IORT_MAIN, ACPI_TABLES, IORT_CAT, IORT_DMA, IORT_MSI,
           SMMU_IORT, SMMU_IOMMU, "kernel/firmware/paths.c")


def host_run(output, replacement=None, mutation=None):
    flags = [os.environ.get("CC", "clang"), "-std=c11", "-DVALI", "-fms-extensions",
             "-fasm-blocks", "-DKERNELAPI=", "-DKERNELABI=", "-DSERVICEAPI=static inline",
             "-DSERVICEABI=", "-DLIBC_KERNEL", "-D__LIBDS_KERNEL__", "-DTEST_ARM64",
             "-D__OSCONFIG_ACPI_SUPPORT", "-DVALI_ARM64_SMMU",
             "-U__amd64__", "-D__aarch64__", '-DPRIuIN="zu"', '-DPRIiIN="zi"', '-DPRIxIN="zx"',
             "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-unused-parameter",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g"]
    for directory in ("testing/include", "kernel/include", "librt/libos/include",
                      "librt/libacpi/source/include", "librt/libfdt/include"):
        flags += ["-I" + str(ROOT / directory)]
    flags += arm64_modules.include_flags()
    for directory in ("librt/libds/include", "librt/libddk/system/include", "boot/include"):
        flags += ["-isystem", str(ROOT / directory)]
    sources = [str(replacement[1]) if replacement and source == replacement[0]
               else str(ROOT / source) for source in SOURCES]
    binary = output / "discovery-test"
    subprocess.run(flags + sources + ["-o", str(binary)], check=True)
    result = subprocess.run([str(binary)], timeout=30, capture_output=mutation is not None,
                            env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})
    if mutation is None:
        result.check_returncode()
    elif result.returncode != -signal.SIGABRT or b"Assertion" not in result.stderr:
        raise AssertionError(f"Mutation did not fail at an assertion: {mutation}\n"
                             + (result.stdout + result.stderr).decode(errors="replace"))


def compile_targets(output):
    compiler = os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang")
    flags = [compiler, "--target=aarch64-uml-vali", "-std=gnu11", "-fms-extensions",
             "-ffreestanding", "-nostdlibinc", "-O2", "-Wall", "-Werror", "-march=armv8-a",
             "-mno-outline-atomics", "-D__LIBDS_KERNEL__", "-DLIBC_KERNEL", "-D__OSCONFIG_ACPI_SUPPORT",
             "-DVALI_ARM64_SMMU"]
    for directory in ("kernel/include", "boot/include", "librt/libc/include", "librt/libos/include",
                      "librt/libddk/system/include", "librt/libds/include", "librt/libacpi/source/include",
                      "librt/libfdt/include"):
        flags += ["-I" + str(ROOT / directory)]
    flags += arm64_modules.include_flags()
    for index, source in enumerate(SOURCES[1:]):
        subprocess.run(flags + ["-c", str(ROOT / source), "-o", str(output / f"source-{index}.obj")], check=True)
    print("Arm SMMU discovery: AArch64 production compilation passed", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-smmu-discovery-") as directory:
        output = Path(directory)
        host_run(output)
        compile_targets(output)
        if not args.mutation_check:
            return
        mutations = (
            ("true revision-0 root refused", IORT_MAIN,
             "    if (fixedEnd < IORT_ROOT_REVISION1_END) {\n        return ArmIortAddressSizeNotStated;",
             "    if (fixedEnd < IORT_ROOT_REVISION1_END) {\n        return ArmIortAddressSizeStated;"),
            ("revision-1 layout under label 0 ignored", IORT_MAIN,
             "if (fixedEnd < IORT_ROOT_REVISION1_END) {", "if (fixedEnd != 0) {"),
            ("field read inside the mappings", IORT_MAIN,
             "if (fixedEnd < IORT_ROOT_REVISION1_END) {", "if (fixedEnd < IORT_ROOT_ADDRESS_SIZE) {"),
            ("reserved bytes not checked", IORT_MAIN,
             "bytes[IORT_ROOT_ADDRESS_SIZE + 3]) {", "false) {"),
            ("unstated limit narrowed", IORT_MAIN,
             "node->AddressLimit = ARM_IORT_UNSTATED_LIMIT;", "node->AddressLimit = 0xffffffffULL;"),
            ("stated zero width accepted", IORT_MAIN,
             "        if (addressBits == 0) {", "        if (false) {"),
            ("revision-1 width ignored", IORT_MAIN,
             "if (node->Header->Revision == 0) {", "if (node->Header->Revision <= 1) {"),
            ("address size not recorded", IORT_MAIN,
             "    node->AddressSize = addressSize;\n", ""),
            ("ITS group membership", IORT_MSI,
             "if (!member)", "if (member && false)"),
            ("ITS MADT identity", IORT_MSI,
             "gic->ItsControllers[i].Identifier == identifier", "true"),
            ("MSI control exclusion", IORT_MSI,
             "if (mapping->IsOwnInterruptMapping)", "if (false)"),
            ("MSI range end", IORT_MSI,
             "input > mapping->InputLast", "input >= mapping->InputLast"),
            ("MSI output translation", IORT_MSI,
             "input - mapping->InputFirst", "input"),
            ("MSI segment identity", IORT_MSI,
             "node->Segment != segment", "false"),
            ("MSI ambiguity", IORT_MSI,
             "if (*mappingOut != NULL)", "if (false)"),
            ("MSI single mapping", IORT_MSI,
             "mapping->MapsAllInputsToOne ? 0 :", "false ? 0 :"),
            ("MSI independent DMA policy", IORT_MSI,
             "deviceId = __TranslateId(mapping, requesterId);",
             "if (ArmIortGetNode(catalogue, mapping->TargetIndex)->DmaStatus != OS_EOK) return OS_ENOTSUPPORTED; deviceId = __TranslateId(mapping, requesterId);"),
            ("IORT node identity", IORT_MAIN,
             "node->Identifier = parsed->Header->Identifier;", "node->Identifier = i;"),
            ("MSI ITS identifiers", IORT_MAIN,
             "memcpy(identifiers, bytes + node->FixedLength, its->ItsCount * sizeof(uint32_t));",
             "memset(identifiers, 0, its->ItsCount * sizeof(uint32_t)); (void)bytes;"),
            ("direct CCA", IORT_DMA,
             "root->CachePolicy != SHMDeviceCacheCoherent ||", "false ||"),
            ("direct CPM", IORT_DMA,
             "!root->HardwareCoherent ||", "false ||"),
            ("direct DACS", IORT_DMA,
             "!root->UsesDeviceMemoryAttributes)", "false)"),
            ("direct requester coverage", IORT_DMA,
             "covered != UINT16_MAX + 1U", "covered == 0"),
            ("direct requester bounds", IORT_MAIN,
             "(uint64_t)entry->InputBase + entry->IdCount > UINT16_MAX", "false"),
            ("direct duplicate root", IORT_DMA,
             "if (root != NULL) {", "if (false) {"),
            ("direct source eligibility", IORT_DMA,
             "root->DmaStatus != OS_EOK ||", "false ||"),
            ("direct address limit", IORT_DMA,
             "*addressLimitOut = root->AddressLimit;", "*addressLimitOut = UINT64_MAX;"),
            ("RMR descriptor budget", IORT_MAIN,
             "rmr->RmrCount > ARM_IORT_MAX_RANGES - parser->RmrDescriptorCount", "false"),
            ("SID inclusive upper bound", SMMU_DISCOVERY,
             "input > range->InputLast", "input >= range->InputLast"),
            ("RMR unit identity", SMMU_DISCOVERY,
             "ids->UnitIndex == unitIndex &&", "true &&"),
            ("RMR rejection", SMMU_DISCOVERY,
             "return true;", "return false;"),
            ("single mapping arithmetic", SMMU_DISCOVERY,
             "if (!range->MapsToOneId)", "if (true)"),
            ("SMMUv3 interrupt trigger", IORT_MAIN,
             "        smmu->EventGsiv,\n        1,\n", "        smmu->EventGsiv,\n        0,\n"),
            ("node reference boundary", IORT_MAIN,
             "parser->Nodes[i].Offset == offset", "parser->Nodes[i].Offset <= offset && offset < parser->Nodes[i].Offset + parser->Nodes[i].Header->Length"),
            ("RID overlap", IORT_MAIN,
             "__Overlaps(left->InputFirst, left->InputLast, right->InputFirst, right->InputLast)",
             "false && __Overlaps(left->InputFirst, left->InputLast, right->InputFirst, right->InputLast)"),
            ("wired interrupt SPI check", IORT_MAIN,
             "if (!Arm64GicIsSpiId(line)) {", "if (false) {"),
            ("cycle detection", IORT_MAIN,
             "if (remaining == before) {\n            return OS_EINVALPARAMS;", "if (remaining == before) {\n            return OS_EOK;"),
            # ACPI paths in one spelling (D28) and the DMA answer for a path (D11).
            ("path padding left out", "kernel/firmware/paths.c",
             "while (segment < __ACPI_NAME_LENGTH) {", "while (0) {"),
            ("lowercase names accepted", "kernel/firmware/paths.c",
             "return (character >= 'A' && character <= 'Z') || character == '_';",
             "return (character >= 'A' && character <= 'Z') || character == '_' || (character >= 'a' && character <= 'z');"),
            ("long name segments accepted", "kernel/firmware/paths.c",
             "if (segment == __ACPI_NAME_LENGTH ||", "if (segment == 8 ||"),
            ("padded path without room for its NUL", "kernel/firmware/paths.c",
             "if (out >= outputLength) {", "if (out > outputLength) {"),
            ("IORT path compared as written", SMMU_DISCOVERY,
             "status = AcpiPathNormalize(source->AcpiPath, SIZE_MAX, candidate, sizeof(candidate));",
             "status = OS_EOK; strcpy(candidate, source->AcpiPath);"),
            ("named lookup on one unit takes every unit", SMMU_DISCOVERY,
             "if (unitIndex != ARM_SMMU_ANY_UNIT && range->UnitIndex != unitIndex) {", "if (false) {"),
            ("named lookup on one unit takes no unit", SMMU_DISCOVERY,
             "if (unitIndex != ARM_SMMU_ANY_UNIT && range->UnitIndex != unitIndex) {",
             "if (unitIndex != ARM_SMMU_ANY_UNIT) {"),
            ("named lookup on a unit past the table", SMMU_DISCOVERY,
             "if (routeOut == NULL || discovery == NULL || unitIndex >= discovery->UnitCount) {",
             "if (routeOut == NULL || discovery == NULL) {"),
            ("named component found as written", SMMU_IOMMU,
             "status = AcpiPathNormalize(node->AcpiPath, SIZE_MAX, candidate, sizeof(candidate));",
             "status = OS_EOK; strcpy(candidate, node->AcpiPath);"),
            ("named component behind an SMMU gets direct DMA", SMMU_IOMMU,
             "if (__MapsToSmmu(catalogue, node)) {", "if (false) {"),
            ("named component coherency ignored", SMMU_IOMMU,
             "routeOut->TableCoherent = node->CachePolicy == SHMDeviceCacheCoherent ? 1 : 0;",
             "routeOut->TableCoherent = 1;"),
            ("named component limit ignored", SMMU_IOMMU,
             "routeOut->AddressLimit = node->AddressLimit;", "routeOut->AddressLimit = UINT64_MAX;"),
            ("unknown path answered as found", SMMU_IOMMU,
             "    if (node == NULL) {\n        routeOut->Status = OS_ENOENT;",
             "    if (node == NULL) {\n        routeOut->Status = OS_EOK;"),
        )
        for name, source, old, new in mutations:
            original = (ROOT / source).read_text()
            assert original.count(old) == 1, name
            # Keep source-relative includes valid without editing the worktree.
            changed = original.replace(old, new)
            parent = (ROOT / source).parent
            changed = re.sub(r'#include "([^"]+)"',
                             lambda match: '#include "' + str(parent / match[1]) + '"', changed)
            mutant = output / "mutant.c"
            mutant.write_text(changed)
            host_run(output, (source, mutant), name)
            print("Rejected discovery mutation:", name, flush=True)


if __name__ == "__main__":
    main()
