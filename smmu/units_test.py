#!/usr/bin/env python3
"""Validate how Arm SMMU units are chosen and started in normal boots."""
import argparse
import os
from pathlib import Path
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
UNITS = ROOT / "kernel/arch/aarch64/smmu/units.c"
IOMMU = ROOT / "kernel/arch/aarch64/smmu/iommu.c"


def host_run(output, mutant=None, mutation=None):
    """Build the test with the production files and run it.

    mutant is None or a (production file, mutant copy) pair. The copy then
    stands in for that file.
    """
    flags = [os.environ.get("CC", "clang"), "-std=c11", "-DVALI", "-fms-extensions",
             "-fasm-blocks", "-DKERNELAPI=", "-DKERNELABI=", "-DSERVICEAPI=static inline",
             "-DSERVICEABI=", "-DLIBC_KERNEL", "-D__LIBDS_KERNEL__", "-DTEST_ARM64",
             "-U__amd64__", "-D__aarch64__", '-DPRIuIN="zu"', '-DPRIiIN="zi"', '-DPRIxIN="zx"',
             "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-unused-parameter",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g"]
    for directory in ("testing/include", "kernel/include", "librt/libos/include",
                      "librt/libacpi/source/include", "librt/libfdt/include",
                      "kernel/arch/aarch64/smmu"):
        flags += ["-I" + str(ROOT / directory)]
    for directory in ("librt/libds/include", "librt/libddk/include", "boot/include"):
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
    """Build the production files with the Vali compiler, with and without the option."""
    compiler = os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang")
    flags = [compiler, "--target=aarch64-uml-vali", "-std=gnu11", "-fms-extensions",
             "-ffreestanding", "-nostdlibinc", "-O2", "-Wall", "-Werror", "-march=armv8-a",
             "-mno-outline-atomics", "-D__LIBDS_KERNEL__", "-DLIBC_KERNEL"]
    for directory in ("kernel/include", "boot/include", "librt/libc/include", "librt/libos/include",
                      "librt/libddk/include", "librt/libds/include", "librt/libacpi/source/include",
                      "librt/libfdt/include"):
        flags += ["-I" + str(ROOT / directory)]
    builds = (("units", UNITS, ["-DVALI_ARM64_SMMU"]),
              ("iommu-on", IOMMU, ["-DVALI_ARM64_SMMU"]),
              ("iommu-off", IOMMU, []))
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
            ("forget to mark the unit pending", UNITS,
             "atomic_store(&record->State, __ARM_SMMU_BOOT_UNIT_PENDING);", "(void)record;"),
            ("discover twice", UNITS, "if (g_discovery != NULL) {\n        ERROR",
             "if (g_discovery != NULL && false) {\n        ERROR"),
            ("log a missing IORT as an error", UNITS, "if (status == OS_ENOENT) {",
             "if (status == OS_ENOENT && false) {"),
            ("count skipped units as pending", UNITS,
             "if (atomic_load(&g_units[i].State) == __ARM_SMMU_BOOT_UNIT_PENDING) {",
             "if (atomic_load(&g_units[i].State) == __ARM_SMMU_BOOT_UNIT_PENDING || true) {"),
            ("start units that are not pending", UNITS,
             "if (atomic_load(&record->State) != __ARM_SMMU_BOOT_UNIT_PENDING) {",
             "if (atomic_load(&record->State) != __ARM_SMMU_BOOT_UNIT_PENDING && false) {"),
            ("record a failed start as started", UNITS, "if (startStatus != OS_EOK) {",
             "if (startStatus != OS_EOK && false) {"),
            ("leave a started unit pending", UNITS,
             "atomic_store(&record->State, __ARM_SMMU_BOOT_UNIT_STARTED);", "(void)record;"),
            ("report a missing IORT as refused", UNITS,
             "if (g_discovery == NULL) {\n        return OS_ENOENT;",
             "if (g_discovery == NULL) {\n        return OS_ENOTSUPPORTED;"),
            ("accept several stream IDs", UNITS, "if (route.RequesterCount != 1) {",
             "if (route.RequesterCount != 1 && false) {"),
            ("accept a root without coherent DMA", UNITS,
             "if (route.CachePolicy != SHMDeviceCacheCoherent) {",
             "if (route.CachePolicy != SHMDeviceCacheCoherent && false) {"),
            ("accept a unit index outside the table", UNITS,
             "if (route.UnitIndex >= g_discovery->UnitCount) {",
             "if (route.UnitIndex >= g_discovery->UnitCount && false) {"),
            ("accept a unit that is not started", UNITS,
             "if (atomic_load(&record->State) != __ARM_SMMU_BOOT_UNIT_STARTED) {",
             "if (atomic_load(&record->State) != __ARM_SMMU_BOOT_UNIT_STARTED && false) {"),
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
            ("skip the window lookup", IOMMU,
             "return AcpiPciGetMemoryWindows(segment, bus, windows, capacity, countOut);",
             "return OS_ENOTSUPPORTED;"),
            ("skip the route lookup", IOMMU,
             "return ArmSMMUUnitsResolvePci(segment, requesterId, routeOut);",
             "return OS_ENOTSUPPORTED;"),
            ("start with nothing pending", IOMMU, "if (!ArmSMMUUnitsPending()) {",
             "if (!ArmSMMUUnitsPending() && false) {"),
            ("create the thread after a failed begin", IOMMU,
             "if (status != OS_EOK) {\n        ERROR(\"ArchIommuStart: unit start could not begin",
             "if (status != OS_EOK && false) {\n        ERROR(\"ArchIommuStart: unit start could not begin"),
            ("leave waiters waiting after a failed thread", IOMMU,
             "finishStatus = DMAIOMMUStartFinish();", "finishStatus = OS_EOK;"),
            ("finish before the units are started", IOMMU,
             "    ArmSMMUUnitsStart();\n    status = DMAIOMMUStartFinish();",
             "    status = DMAIOMMUStartFinish();\n    ArmSMMUUnitsStart();"),
            ("never finish on the thread", IOMMU,
             "    ArmSMMUUnitsStart();\n    status = DMAIOMMUStartFinish();",
             "    ArmSMMUUnitsStart();\n    status = OS_EOK;"),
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
