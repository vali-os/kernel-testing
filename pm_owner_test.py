"""Check deviced's pm owner for the V3D power domain and reset, and the vali-v3d overlay."""
import argparse
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
FIRMWARE = ROOT / "boot/rpi/firmware"
OVERLAY = FIRMWARE / "overlays/vali-v3d.dts"
PM = "services/deviced/bus/platform/owners/pm.c"
DEPENDENCIES = "services/deviced/firmware/bindings/dependencies.c"

# Every board tree the firmware ships for the Pi 4 and Pi 5 families. The
# overlay must change only the status of the V3D node in each.
TREES = ("bcm2711-rpi-4-b", "bcm2711-rpi-400", "bcm2711-rpi-cm4", "bcm2711-rpi-cm4-io", "bcm2711-rpi-cm4s",
         "bcm2712-rpi-5-b", "bcm2712d0-rpi-5-b", "bcm2712-d-rpi-5-b", "bcm2712-rpi-500",
         "bcm2712-rpi-cm5-cm4io", "bcm2712-rpi-cm5-cm5io", "bcm2712-rpi-cm5l-cm4io", "bcm2712-rpi-cm5l-cm5io")

# The trees the owner test runs on, with the board facts pm_owner_test.c
# checks them against.
BOARDS = (("bcm2711-rpi-4-b", "pi4"), ("bcm2712-rpi-5-b", "pi5"), ("bcm2712-rpi-cm5-cm5io", "cm5"))

# Each mutation must make an assertion in pm_owner_test.c fail. The path is
# relative to the repository root. A mutation may change several places.
MUTATIONS = (
    ("password changed", PM,
     (("#define __PM_PASSWORD      0x5a000000U", "#define __PM_PASSWORD      0x5b000000U"),)),
    ("password added to the value read back", PM,
     (("(value & __PM_PASSWORD_MASK) | __PM_PASSWORD,", "value | __PM_PASSWORD,"),)),
    ("BCM2711 GRAFX offset", PM,
     (("#define __PM_GRAFX_BCM2711 0x10cU", "#define __PM_GRAFX_BCM2711 0x108U"),)),
    ("BCM2712 GRAFX offset", PM,
     (("#define __PM_GRAFX_BCM2712 0x304U", "#define __PM_GRAFX_BCM2712 0x300U"),)),
    ("reset bit", PM,
     (("#define __PM_GRAFX_V3D_RUN (1U << 6)", "#define __PM_GRAFX_V3D_RUN (1U << 5)"),)),
    ("slave control offset", PM,
     (("#define __BRIDGE_SLAVE_CONTROL  0x08U", "#define __BRIDGE_SLAVE_CONTROL  0x10U"),)),
    ("master control offset", PM,
     (("#define __BRIDGE_MASTER_CONTROL 0x0cU", "#define __BRIDGE_MASTER_CONTROL 0x14U"),)),
    ("identity offset", PM,
     (("#define __BRIDGE_IDENTITY       0x20U", "#define __BRIDGE_IDENTITY       0x1cU"),)),
    ("identity value", PM,
     (("#define __BRIDGE_IDENTITY_VALUE 0x62726467U", "#define __BRIDGE_IDENTITY_VALUE 0x62726468U"),)),
    ("bridge map length", PM,
     (("#define __BRIDGE_MAP_LENGTH     (__BRIDGE_IDENTITY + 4U)",
       "#define __BRIDGE_MAP_LENGTH     (__BRIDGE_IDENTITY)"),)),
    ("stop request bit", PM,
     (("#define __BRIDGE_STOP_REQUEST     (1U << 0)", "#define __BRIDGE_STOP_REQUEST     (1U << 2)"),)),
    ("acknowledge bit", PM,
     (("#define __BRIDGE_STOP_ACKNOWLEDGE (1U << 1)", "#define __BRIDGE_STOP_ACKNOWLEDGE (1U << 3)"),)),
    ("poll limit", PM,
     (("#define __BRIDGE_ACKNOWLEDGE_READS 1000U", "#define __BRIDGE_ACKNOWLEDGE_READS 999U"),)),
    ("no wait for a running side", PM,
     (("if (direction == __PmDirectionOn && !(value & __BRIDGE_STOP_ACKNOWLEDGE)) {",
       "if (direction == __PmDirectionOn) {"),)),
    ("no wait for a stopped side", PM,
     (("if (direction == __PmDirectionOff && (value & __BRIDGE_STOP_ACKNOWLEDGE)) {",
       "if (direction == __PmDirectionOff) {"),)),
    ("GRAFX write dropped", PM,
     (("    return __PmWrite(manager, &manager->Pm, manager->GrafxOffset, value);",
       "    (void)value;\n    return OS_EOK;"),)),
    ("bridge write dropped", PM,
     (("    status = __PmWrite(manager, &manager->Bridge, control, value);",
       "    status = OS_EOK;"),)),
    ("reset bit not set", PM,
     (("        value |= __PM_GRAFX_V3D_RUN;", "        (void)0;"),)),
    ("reset bit not cleared", PM,
     (("        value &= ~__PM_GRAFX_V3D_RUN;", "        (void)0;"),)),
    ("bridge side not started", PM,
     (("        value &= ~__BRIDGE_STOP_REQUEST;", "        (void)0;"),)),
    ("bridge side not stopped", PM,
     (("        value |= __BRIDGE_STOP_REQUEST;", "        (void)0;"),)),
    ("bridge before the reset bit at power on", PM,
     (("    __PmStepResetBit = 0,\n    __PmStepMaster,\n", "    __PmStepMaster = 0,\n    __PmStepResetBit,\n"),)),
    ("slave before master at power on", PM,
     (("    __PmStepMaster,\n    __PmStepSlave,\n", "    __PmStepSlave,\n    __PmStepMaster,\n"),)),
    ("power off in power on order", PM,
     (("    for (int step = __PmStepCount - 1; step >= 0; step--) {\n"
       "        status = __PmStep(manager, (enum __PmStep)step, __PmDirectionOff);",
       "    for (int step = 0; step < __PmStepCount; step++) {\n"
       "        status = __PmStep(manager, (enum __PmStep)step, __PmDirectionOff);"),)),
    ("bridge steps run on the BCM2712", PM,
     (("            if (manager->Chip != PlatformPmBcm2711) {\n                return OS_EOK;\n            }\n"
       "            status = __PmBridgeSide(manager, __BRIDGE_MASTER_CONTROL, direction);",
       "            status = __PmBridgeSide(manager, __BRIDGE_MASTER_CONTROL, direction);"),)),
    ("identity not checked", PM,
     (("    if (identity != __BRIDGE_IDENTITY_VALUE) {", "    if (0) {"),)),
    ("identity checked after the power on", PM,
     (("    status = __PmPrepareRegisters(manager);\n    if (status != OS_EOK) {\n        return status;\n    }\n\n"
       "    // Logs and undoes its own failure.\n    status = __PmPowerOn(manager);\n"
       "    if (status != OS_EOK) {\n        return status;\n    }\n",
       "    status = __PmRangeMap(manager, &manager->Pm, \"pm\");\n"
       "    if (status == OS_EOK && manager->Chip == PlatformPmBcm2711) {\n"
       "        status = __PmRangeMap(manager, &manager->Bridge, \"rpivid_asb\");\n    }\n"
       "    if (status != OS_EOK) {\n        return status;\n    }\n"
       "    status = __PmPowerOn(manager);\n    if (status != OS_EOK) {\n        return status;\n    }\n"
       "    status = __PmPrepareRegisters(manager);\n    if (status != OS_EOK) {\n        return status;\n    }\n"),)),
    ("second device allowed", PM,
     (("    if (manager->Reset == PlatformPmResetHeld) {", "    if (0) {"),)),
    ("faulted GPU powered on", PM,
     (("    if (manager->Gpu == PlatformPmGpuFaulted) {", "    if (0) {"),)),
    ("power on not undone", PM,
     (("            __PmUndoPowerOn(manager, step);", "            (void)__PmUndoPowerOn;"),)),
    ("power off not undone", PM,
     (("            __PmUndoPowerOff(manager, step);", "            (void)__PmUndoPowerOff;"),)),
    ("failed step left out of the power on undo", PM,
     (("    for (int step = failed; step >= 0; step--) {", "    for (int step = failed - 1; step >= 0; step--) {"),)),
    ("failed step left out of the power off undo", PM,
     (("    for (int step = failed; step < __PmStepCount; step++) {",
       "    for (int step = failed + 1; step < __PmStepCount; step++) {"),)),
    ("power on undo stops at its first failure", PM,
     (("        if (__PmStep(manager, (enum __PmStep)step, __PmDirectionOff) != OS_EOK) {\n            faulted = 1;\n",
       "        if (__PmStep(manager, (enum __PmStep)step, __PmDirectionOff) != OS_EOK) {\n            faulted = 1;\n"
       "            break;\n"),)),
    ("power off undo stops at its first failure", PM,
     (("        if (__PmStep(manager, (enum __PmStep)step, __PmDirectionOn) != OS_EOK) {\n            faulted = 1;\n",
       "        if (__PmStep(manager, (enum __PmStep)step, __PmDirectionOn) != OS_EOK) {\n            faulted = 1;\n"
       "            break;\n"),)),
    ("failed power on undo not marked faulted", PM,
     (("        ERROR(\"__PmUndoPowerOn: %s V3D could not be powered off again, it will not be powered on until a power off completes (%u)\",\n"
       "              manager->Name, OS_EDEVFAULT);\n        manager->Gpu = PlatformPmGpuFaulted;",
       "        ERROR(\"__PmUndoPowerOn: %s V3D could not be powered off again, it will not be powered on until a power off completes (%u)\",\n"
       "              manager->Name, OS_EDEVFAULT);\n        manager->Gpu = PlatformPmGpuOff;"),)),
    ("full power off keeps the fault", PM,
     (("    manager->Gpu = PlatformPmGpuOff;\n    return OS_EOK;\n}", "    return OS_EOK;\n}"),)),
    ("power domain selector not checked", PM,
     (("        return dependency->Arguments[0] == __PM_DOMAIN_GRAFX_V3D;", "        return 1;"),)),
    ("reset selector not checked", PM,
     (("        return dependency->Arguments[0] == __PM_RESET_V3D;", "        return 1;"),)),
    ("power domain powers the GPU", PM,
     (("    if (dependency->Kind == FdtPlatformReset) {\n        return __PmAcquireReset(manager, token);",
       "    if (1) {\n        return __PmAcquireReset(manager, token);"),)),
    ("reset stays held after release", PM,
     (("    manager->Reset = PlatformPmResetFree;", "    (void)0;"),)),
    ("bridge range not unmapped", PM,
     (("        status = __PmRangeUnmap(manager, &manager->Bridge, \"rpivid_asb\");", "        status = OS_EOK;"),)),
    ("owner removed while in use", PM,
     (("        if (DmDependencyUsers(manager->Node) != 0) {", "        if (0) {"),)),
    ("bridge range taken from asb", PM,
     (("            \"rpivid_asb\",\n            __BRIDGE_MINIMUM_LENGTH,", "            \"asb\",\n            __BRIDGE_MINIMUM_LENGTH,"),)),
    ("resets planned before clocks", DEPENDENCIES,
     (("        \"clocks\",\n        \"#clock-cells\",\n        FdtPlatformClock,",
       "        \"@resets\",\n        \"#reset-cells\",\n        FdtPlatformReset,"),
      ("        \"resets\",\n        \"#reset-cells\",\n        FdtPlatformReset,",
       "        \"clocks\",\n        \"#clock-cells\",\n        FdtPlatformClock,"),
      ("        \"@resets\",\n", "        \"resets\",\n"))),
    ("power domain planned after clocks", DEPENDENCIES,
     (("        \"power-domains\",\n        \"#power-domain-cells\",\n        FdtPlatformPower,",
       "        \"@clocks\",\n        \"#clock-cells\",\n        FdtPlatformClock,"),
      ("        \"clocks\",\n        \"#clock-cells\",\n        FdtPlatformClock,",
       "        \"power-domains\",\n        \"#power-domain-cells\",\n        FdtPlatformPower,"),
      ("        \"@clocks\",\n", "        \"clocks\",\n"))),
)


def host_flags():
    flags = [os.environ.get("CC", "clang"), "-std=c11", "-fms-extensions", "-DKERNELAPI=", "-DKERNELABI=",
             "-DSERVICEAPI=static inline", "-DSERVICEABI=", "-D__time64_t=int64_t", "-DVALI",
             "-Wall", "-Wextra", "-Werror", "-Wno-macro-redefined", "-Wno-unused-function",
             "-Wno-unused-parameter", "-Wno-unused-command-line-argument",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g"]
    # The host's C library comes first, so assert() and stdio are the
    # host's. The Vali C library only fills in what the host lacks.
    for include in ("testing/include", "kernel/include", "boot/include", "librt/libos/include",
                    "librt/libfdt/include", "librt/libddk/include", "librt/libds/include",
                    "librt/libgracht/include", "librt/libacpi/source/include",
                    "services/deviced", "services/deviced/include"):
        flags += ["-I", str(ROOT / include)]
    flags += ["-idirafter", str(ROOT / "librt/libc/include")]
    return flags


def apply_overlay(output, dtbo, tree):
    merged = output / (tree + "-v3d.dtb")
    subprocess.run(["fdtoverlay", "-i", str(FIRMWARE / (tree + ".dtb")), "-o", str(merged), str(dtbo)], check=True)
    return merged


def dts(path):
    return subprocess.run(["dtc", "-q", "-I", "dtb", "-O", "dts", str(path)], check=True,
                          capture_output=True, text=True).stdout


def check_overlay(output):
    # The overlay is compiled the way the build compiles it. On each board
    # tree the V3D node must read "okay" after the overlay is applied, and
    # with the node's status put back as it was, the merged tree must be the
    # board tree again, byte for byte in its source form.
    dtbo = output / "vali-v3d.dtbo"
    subprocess.run(["dtc", "-@", "-q", "-I", "dts", "-O", "dtb", "-o", str(dtbo), str(OVERLAY)], check=True)
    merged = {}
    for tree in TREES:
        base = FIRMWARE / (tree + ".dtb")
        path = subprocess.run(["fdtget", "-t", "s", str(base), "/__symbols__", "v3d"], check=True,
                              capture_output=True, text=True).stdout.strip()
        before = subprocess.run(["fdtget", "-t", "s", str(base), path, "status"], capture_output=True, text=True)
        merged[tree] = apply_overlay(output, dtbo, tree)
        after = subprocess.run(["fdtget", "-t", "s", str(merged[tree]), path, "status"], check=True,
                               capture_output=True, text=True).stdout.strip()
        assert after == "okay", (tree, after)
        restored = output / (tree + "-restored.dtb")
        shutil.copyfile(merged[tree], restored)
        if before.returncode == 0:
            subprocess.run(["fdtput", "-t", "s", str(restored), path, "status", before.stdout.strip()], check=True)
        else:
            subprocess.run(["fdtput", "-d", str(restored), path, "status"], check=True)
        assert dts(restored) == dts(base), tree
        print("Overlay changes only the V3D status:", tree, path,
              (before.stdout.strip() if before.returncode == 0 else "(none)"), "-> okay", flush=True)
    return merged


def run_test(flags, sources, binary, merged, environment):
    command = flags + [f"-D{name}=\"{path}\"" for name, path in sources.items()]
    subprocess.run(command + [str(ROOT / "testing/pm_owner_test.c"), str(ROOT / "librt/libfdt/parser.c"),
                              "-o", str(binary)], check=True)
    results = []
    for tree, board in BOARDS:
        results.append(subprocess.run([str(binary), str(merged[tree]), board], capture_output=True,
                                      env=environment, timeout=120))
        if results[-1].returncode != 0:
            break
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-pm-owner-") as directory:
        output = Path(directory)
        environment = dict(os.environ)
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
        flags = host_flags()
        merged = check_overlay(output)

        for completed in run_test(flags, {}, output / "pm", merged, environment):
            print(completed.stdout.decode(), end="", flush=True)
            if completed.returncode != 0:
                raise AssertionError("pm owner test failed: " + completed.stderr.decode())
        if not args.mutation_check:
            return

        for name, file_name, replacements in MUTATIONS:
            content = (ROOT / file_name).read_text()
            for before, after in replacements:
                assert content.count(before) == 1, (name, before)
                content = content.replace(before, after)
            mutant = output / ("mutant-" + Path(file_name).name)
            mutant.write_text(content)
            key = "PM_SOURCE" if file_name == PM else "DEPENDENCIES_SOURCE"
            results = run_test(flags, {key: str(mutant)}, output / "mutant", merged, environment)
            failed = results[-1]
            # A sanitizer crash or an arbitrary nonzero exit is not evidence
            # that a regression assertion detected the changed behavior.
            sanitizer_fault = b"AddressSanitizer" in failed.stderr or b"runtime error:" in failed.stderr
            if failed.returncode != -signal.SIGABRT or b"Assertion" not in failed.stderr or sanitizer_fault:
                raise AssertionError(f"Mutation did not fail an assertion: {name}: {failed.stderr.decode()[-2000:]}")
            print("pm owner mutation rejected:", name, flush=True)


if __name__ == "__main__":
    main()
