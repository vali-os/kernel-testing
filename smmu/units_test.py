#!/usr/bin/env python3
"""Validate how Arm SMMU units are chosen, added to the shared boot unit list and looked up in normal boots."""
import argparse
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "testing"))
import arm64_modules

UNITS = Path(arm64_modules.source("smmu", "units.c", absolute=True))
IOMMU = Path(arm64_modules.source("smmu", "iommu.c", absolute=True))


def host_run(output, mutant=None, mutation=None):
    """Build the test with the production files and run it.

    mutant is None or a (production file, mutant copy) pair. The copy then
    stands in for that file.
    """
    flags = [os.environ.get("CC", "clang"), "-std=c11", "-DVALI", "-fms-extensions",
             "-D__OSCONFIG_ACPI_SUPPORT",
             "-fasm-blocks", "-DKERNELAPI=", "-DKERNELABI=", "-DSERVICEAPI=static inline",
             "-DSERVICEABI=", "-DLIBC_KERNEL", "-D__LIBDS_KERNEL__", "-DTEST_ARM64",
             "-U__amd64__", "-D__aarch64__", '-DPRIuIN="zu"', '-DPRIiIN="zi"', '-DPRIxIN="zx"',
             "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-unused-parameter",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g"]
    for directory in ("testing/include", "kernel/include", "librt/libos/include",
                      "librt/libacpi/source/include", "librt/libfdt/include",
                      arm64_modules.module_dir("smmu")):
        flags += ["-I" + str(ROOT / directory)]
    flags += arm64_modules.include_flags()
    for directory in ("librt/libds/include", "librt/libddk/system/include", "boot/include"):
        flags += ["-isystem", str(ROOT / directory)]
    if mutant is not None:
        macro = "ARM_SMMU_UNITS_SOURCE" if mutant[0] == UNITS else "ARM_SMMU_IOMMU_SOURCE"
        flags += ["-D" + macro + '="' + str(mutant[1]) + '"']
    binary = output / "units-test"
    subprocess.run(flags + [str(ROOT / "testing/smmu/units_test.c"), "-o", str(binary)], check=True)
    result = subprocess.run([str(binary)], timeout=30, capture_output=mutation is not None,
                            env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})
    if mutation is None:
        result.check_returncode()
    elif result.returncode != -signal.SIGABRT or b"Assertion" not in result.stderr:
        raise AssertionError(f"Mutation did not fail at an assertion: {mutation}\n"
                             + (result.stdout + result.stderr).decode(errors="replace"))


def compile_targets(output):
    """Build the production files with the Vali compiler: as in a generic AArch64
    build with ACPI, and iommu.c as in a Raspberry Pi build, without ACPI and
    without SMMU units."""
    compiler = os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang")
    flags = [compiler, "--target=aarch64-uml-vali", "-std=gnu11", "-fms-extensions",
             "-ffreestanding", "-nostdlibinc", "-O2", "-Wall", "-Werror", "-march=armv8-a",
             "-mno-outline-atomics", "-D__LIBDS_KERNEL__", "-DLIBC_KERNEL"]
    for directory in ("kernel/include", "boot/include", "librt/libc/include", "librt/libos/include",
                      "librt/libddk/system/include", "librt/libds/include", "librt/libacpi/source/include",
                      "librt/libfdt/include"):
        flags += ["-I" + str(ROOT / directory)]
    flags += arm64_modules.include_flags()
    acpi = "-D__OSCONFIG_ACPI_SUPPORT"
    builds = (("units", UNITS, ["-DVALI_ARM64_SMMU", acpi]),
              ("iommu-on", IOMMU, ["-DVALI_ARM64_SMMU", acpi]),
              ("iommu-rpi", IOMMU, []))
    for name, source, extra in builds:
        subprocess.run(flags + extra + ["-c", str(source), "-o", str(output / (name + ".obj"))], check=True)
    print("Arm SMMU units: AArch64 production compilation passed", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-smmu-units-") as directory:
        output = Path(directory)
        host_run(output)
        compile_targets(output)
        if not args.mutation_check:
            return
        # Each mutant keeps the variables of the check it disables in use, so it
        # still builds with -Werror and has to fail at an assertion.
        mutations = (
            ("start MMU-500 units", UNITS, "if (unit->Kind != ArmSMMUv3) {",
             "if (unit->Kind != ArmSMMUv3 && false) {"),
            ("count ranges of other units", UNITS, "if (range->UnitIndex != unitIndex) {",
             "if (range->UnitIndex != unitIndex && false) {"),
            ("ignore named components", UNITS,
             "if (source->AcpiPath != NULL || source->DeviceTreeDevice != NULL) {",
             "if ((source->AcpiPath != NULL || source->DeviceTreeDevice != NULL) && false) {"),
            ("start a unit no root uses", UNITS, "if (pciMappings == 0) {",
             "if (pciMappings == 0 && false) {"),
            ("ignore firmware-held IDs", UNITS, "if (discovery->HeldIds[i].UnitIndex == unitIndex) {",
             "if (discovery->HeldIds[i].UnitIndex == unitIndex && false) {"),
            ("keep a unit whose probe failed", UNITS, "if (createStatus != OS_EOK) {",
             "if (createStatus != OS_EOK && false) {"),
            ("forget to add the unit to the boot unit list", UNITS,
             "addStatus = DMAIOMMUBootUnitsAdd(&g_smmuv3BootOps, unit, &bootIndex);",
             "addStatus = OS_EOK;\n    bootIndex = 0;"),
            ("hide a refused add", UNITS,
             "if (addStatus != OS_EOK) {", "if (addStatus != OS_EOK && false) {"),
            ("forget the boot index of the unit", UNITS,
             "g_bootIndexes[unitIndex] = bootIndex;", "(void)bootIndex;"),
            ("log the discovery index as the unit index", UNITS,
             "(unsigned long long)description->RegisterBase, bootIndex);",
             "(unsigned long long)description->RegisterBase, unitIndex);"),
            ("keep stale boot indexes from before discovery", UNITS,
             "        g_bootIndexes[i] = __ARM_SMMU_NO_BOOT_INDEX;\n", ""),
            ("discover twice", UNITS, "if (g_discovery != NULL) {\n        ERROR",
             "if (g_discovery != NULL && false) {\n        ERROR"),
            ("log a missing IORT as an error", UNITS,
             "if (status == OS_ENOENT) {\n        TRACE(\"ArmSMMUUnitsDiscover",
             "if (status == OS_ENOENT && false) {\n        TRACE(\"ArmSMMUUnitsDiscover"),
            ("report a missing IORT as refused", UNITS,
             "any device.\n    if (g_discovery == NULL) {\n        return OS_ENOENT;",
             "any device.\n    if (g_discovery == NULL) {\n        return OS_ENOTSUPPORTED;"),
            ("accept several stream IDs", UNITS, "if (route.RequesterCount != 1) {",
             "if (route.RequesterCount != 1 && false) {"),
            ("accept a root without coherent DMA", UNITS,
             "if (route.CachePolicy != SHMDeviceCacheCoherent) {",
             "if (route.CachePolicy != SHMDeviceCacheCoherent && false) {"),
            ("accept a unit index outside the table", UNITS,
             "if (route.UnitIndex >= g_discovery->UnitCount) {",
             "if (route.UnitIndex >= g_discovery->UnitCount && false) {"),
            ("accept a unit that is not started", UNITS,
             "if (status == OS_ENOENT) {\n        TRACE(\"ArmSMMUUnitsResolvePci",
             "if (false) {\n        TRACE(\"ArmSMMUUnitsResolvePci"),
            ("resolve with the discovery index as list index", UNITS,
             "status = DMAIOMMUBootUnitsGetStartedUnit(g_bootIndexes[route.UnitIndex], &backend);",
             "status = DMAIOMMUBootUnitsGetStartedUnit(route.UnitIndex, &backend);"),
            ("hide a failed limit read", UNITS,
             "status = DMAIOMMUUnitGetAddressLimit(backend, &unitLimit);\n    if (status != OS_EOK) {",
             "status = DMAIOMMUUnitGetAddressLimit(backend, &unitLimit);\n    if (status != OS_EOK && false) {"),
            ("use the requester ID as stream ID", UNITS,
             "routeOut->HardwareID = route.Requesters[0];", "routeOut->HardwareID = requesterId;"),
            ("ignore the unit address limit", UNITS,
             "routeOut->AddressLimit = route.AddressLimit < unitLimit ? route.AddressLimit : unitLimit;",
             "routeOut->AddressLimit = route.AddressLimit;"),
            ("ignore the root address limit", UNITS,
             "routeOut->AddressLimit = route.AddressLimit < unitLimit ? route.AddressLimit : unitLimit;",
             "routeOut->AddressLimit = unitLimit;"),
            ("report a missing IORT as a refused root", UNITS,
             "if (g_discovery == NULL) {\n        return OS_ENOENT;\n    }\n\n    // PCI roots",
             "if (g_discovery == NULL) {\n        return OS_ENOTSUPPORTED;\n    }\n\n    // PCI roots"),
            ("count a named component as a root", UNITS,
             "if (source->AcpiPath != NULL || source->DeviceTreeDevice != NULL || source->Segment != segment) {",
             "if (source->Segment != segment) {"),
            ("accept a segment with two roots", UNITS,
             "if (root != NULL) {", "if (false) {"),
            ("report a missing root as refused", UNITS,
             "if (root == NULL) {\n        return OS_ENOENT;", "if (root == NULL) {\n        return OS_ENOTSUPPORTED;"),
            ("translate a root with an unusable route", UNITS,
             "if (root->Status != OS_EOK) {", "if (false) {"),
            ("translate a root without coherent DMA", UNITS,
             "if (root->CachePolicy != SHMDeviceCacheCoherent) {", "if (false) {"),
            ("count mappings with an error", UNITS,
             "if (range->Status != OS_EOK || range->UnitIndex >= g_discovery->UnitCount) {",
             "if (range->UnitIndex >= g_discovery->UnitCount) {"),
            ("count mappings past the unit table", UNITS,
             "if (range->Status != OS_EOK || range->UnitIndex >= g_discovery->UnitCount) {",
             "if (range->Status != OS_EOK) {"),
            ("translate for every unit state", UNITS,
             "if (state == DMAIOMMUBootUnitWaiting || state == DMAIOMMUBootUnitStarted) {",
             "if (status == OS_EOK) {"),
            ("stop translating once the unit started", UNITS,
             "if (state == DMAIOMMUBootUnitWaiting || state == DMAIOMMUBootUnitStarted) {",
             "if (state == DMAIOMMUBootUnitWaiting) {"),
            ("read the state with the discovery index as list index", UNITS,
             "status = DMAIOMMUBootUnitsGetState(g_bootIndexes[range->UnitIndex], &state);",
             "status = DMAIOMMUBootUnitsGetState(range->UnitIndex, &state);"),
            ("report no limit for a translated root", UNITS,
             "*addressLimitOut = root->AddressLimit;", "*addressLimitOut = UINT64_MAX;"),
            ("skip the route lookup", IOMMU,
             "return ArmSMMUUnitsResolvePci(requester->Segment, (uint16_t)requester->Id, routeOut);",
             "return OS_ENOTSUPPORTED;"),
            ("look up another segment", IOMMU,
             "return ArmSMMUUnitsResolvePci(requester->Segment, (uint16_t)requester->Id, routeOut);",
             "return ArmSMMUUnitsResolvePci(0, (uint16_t)requester->Id, routeOut);"),
            ("look up the first path step", IOMMU,
             "return ArmSMMUUnitsResolvePci(requester->Segment, (uint16_t)requester->Id, routeOut);",
             "return ArmSMMUUnitsResolvePci(requester->Segment, requester->Path[0], routeOut);"),
            ("refuse a requester without a path", IOMMU,
             "if (requester == NULL || routeOut == NULL) {",
             "if (requester == NULL || routeOut == NULL || requester->PathLength == 0) {"),
            # The calls that the boot unit list makes for an SMMUv3 unit.
            ("start without SMMUv3UnitStart", UNITS,
             "return SMMUv3UnitStart(unit);", "(void)unit;\n    return OS_EOK;"),
            ("poll without SMMUv3UnitPoll", UNITS,
             "return SMMUv3UnitPoll(unit, faults, capacity, countOut);",
             "(void)unit;\n    (void)faults;\n    (void)capacity;\n    *countOut = 0;\n    return OS_EOK;"),
            ("hand out no backend", UNITS,
             "return SMMUv3UnitGetBackend(unit);", "(void)unit;\n    return NULL;"),
            # D20: a named component behind an MMU-500 that is not started.
            ("read a unit again for every question", UNITS,
             "    if (g_firmwareStates[unitIndex] != NULL) {\n        return g_firmwareStates[unitIndex];",
             "    if (g_firmwareStates[unitIndex] != NULL && false) {\n        return g_firmwareStates[unitIndex];"),
            ("log the read only after it", UNITS,
             "    WARNING(\"smmu: reading MMU-500 at 0x%llx (read-only) for %s\",\n"
             "            (unsigned long long)description->RegisterBase, path);\n"
             "    registers = Arm64MapDevice(description->RegisterBase, description->RegisterLength);",
             "    registers = Arm64MapDevice(description->RegisterBase, description->RegisterLength);\n"
             "    WARNING(\"smmu: reading MMU-500 at 0x%llx (read-only) for %s\",\n"
             "            (unsigned long long)description->RegisterBase, path);"),
            ("judge a unit that is not an MMU-500", UNITS,
             "if (description->Kind != ArmSMMU500 || g_bootIndexes[unitIndex] != __ARM_SMMU_NO_BOOT_INDEX) {",
             "if (g_bootIndexes[unitIndex] != __ARM_SMMU_NO_BOOT_INDEX) {"),
            ("use an unreadable unit", UNITS,
             "    if (state->Kind != SMMU500FirmwareUnitRead) {\n        WARNING(\"smmu: %s: no DMA route, the MMU-500",
             "    if (state->Kind != SMMU500FirmwareUnitRead && false) {\n        WARNING(\"smmu: %s: no DMA route, the MMU-500"),
            ("check only the first stream", UNITS,
             "    for (uint32_t i = 0; i < route->RequesterCount; i++) {\n        verdict =",
             "    for (uint32_t i = 0; i < 1; i++) {\n        verdict ="),
            ("pass a failing stream", UNITS,
             "        if (!SMMU500StreamVerdictIsDirect(verdict)) {", "        if (!SMMU500StreamVerdictIsDirect(verdict) && false) {"),
            ("check only the first unit", UNITS,
             "        status = __CheckUnitStreams(unit, path, &route);\n        if (status != OS_EOK) {\n            break;\n        }",
             "        status = __CheckUnitStreams(unit, path, &route);\n        break;"),
            ("go on after a failing unit", UNITS,
             "        status = __CheckUnitStreams(unit, path, &route);\n        if (status != OS_EOK) {\n            break;\n        }",
             "        if (__CheckUnitStreams(unit, path, &route) != OS_EOK) {\n            status = OS_ENOTSUPPORTED;\n        }"),
            ("accept unusable IORT mappings", UNITS,
             "            WARNING(\"smmu: %s: no DMA route, its IORT mappings can't be used (%u)\", path, status);\n"
             "            status = OS_ENOTSUPPORTED;\n            break;",
             "            status = OS_EOK;\n            continue;"),
            ("accept a device with no unit", UNITS,
             "    if (status == OS_EOK && units == 0) {", "    if (status == OS_EOK && units == 0 && false) {"),
            ("give a named component behind an SMMU no check", IOMMU,
             "        status = ArmSMMUUnitsCheckNamedComponent(path);",
             "        status = OS_EOK;"),
            ("report no number of firmware ranges", IOMMU, "    *countOut = 0;\n", ""),
            ("accept a missing list for firmware ranges", IOMMU,
             "if (requester == NULL || ranges == NULL || countOut == NULL) {",
             "if (requester == NULL || countOut == NULL) {"),
            ("give a named component behind an SMMU no route", IOMMU,
             "        status = ArmSMMUUnitsCheckNamedComponent(path);",
             "        status = ArmSMMUUnitsCheckNamedComponent(path) == OS_EOK ? OS_ENOTSUPPORTED : OS_ENOTSUPPORTED;"),
        )
        for name, source, before, after in mutations:
            original = source.read_text()
            assert original.count(before) == 1, name
            mutant = output / ("mutant-" + source.name)
            mutant.write_text(original.replace(before, after))
            host_run(output, (source, mutant), name)
            print("Rejected Arm SMMU units mutation:", name, flush=True)

if __name__ == "__main__":
    main()
