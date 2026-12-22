"""Check the pm block of the brcm-soc module (modules/platform/brcm-soc): the
V3D power domain and reset of the BCM2711 and BCM2712 against a model of the
pm registers and the BCM2711 bus bridge, on a POSIX host with ASan/UBSan.
Also checks that the vali-v3d overlay changes only the status of the V3D
node of every bundled Pi 4 and Pi 5 tree, and builds every module source with
the Vali compiler."""
import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile

import brcm_soc_runner

ROOT = Path(__file__).resolve().parents[1]
FIRMWARE = ROOT / "boot/rpi/firmware"
OVERLAY = FIRMWARE / "overlays/vali-v3d.dts"

# Every board tree the firmware ships for the Pi 4 and Pi 5 families.
TREES = ("bcm2711-rpi-4-b", "bcm2711-rpi-400", "bcm2711-rpi-cm4", "bcm2711-rpi-cm4-io", "bcm2711-rpi-cm4s",
         "bcm2712-rpi-5-b", "bcm2712d0-rpi-5-b", "bcm2712-d-rpi-5-b", "bcm2712-rpi-500",
         "bcm2712-rpi-cm5-cm4io", "bcm2712-rpi-cm5-cm5io", "bcm2712-rpi-cm5l-cm4io", "bcm2712-rpi-cm5l-cm5io")

# Each mutation must make a CHECK in brcm_soc_pm_test.c fail.
MUTATIONS = (
    ("password changed", "pm.h",
     "#define PM_PASSWORD      0x5a000000U", "#define PM_PASSWORD      0x5b000000U"),
    ("password added to the value read back", "pm.c",
     "(value & PM_PASSWORD_MASK) | PM_PASSWORD,", "value | PM_PASSWORD,"),
    ("BCM2711 GRAFX offset", "pm.h",
     "#define PM_GRAFX_BCM2711 0x10cU", "#define PM_GRAFX_BCM2711 0x108U"),
    ("BCM2712 GRAFX offset", "pm.h",
     "#define PM_GRAFX_BCM2712 0x304U", "#define PM_GRAFX_BCM2712 0x300U"),
    ("reset bit", "pm.h",
     "#define PM_GRAFX_V3D_RUN (1U << 6)", "#define PM_GRAFX_V3D_RUN (1U << 5)"),
    ("slave control offset", "pm.h",
     "#define PM_BRIDGE_SLAVE_CONTROL  0x08U", "#define PM_BRIDGE_SLAVE_CONTROL  0x10U"),
    ("master control offset", "pm.h",
     "#define PM_BRIDGE_MASTER_CONTROL 0x0cU", "#define PM_BRIDGE_MASTER_CONTROL 0x14U"),
    ("identity offset", "pm.h",
     "#define PM_BRIDGE_IDENTITY       0x20U", "#define PM_BRIDGE_IDENTITY       0x1cU"),
    ("identity value", "pm.h",
     "#define PM_BRIDGE_IDENTITY_VALUE 0x62726467U", "#define PM_BRIDGE_IDENTITY_VALUE 0x62726468U"),
    ("bridge length not checked", "pm.h",
     "#define PM_BRIDGE_MINIMUM_LENGTH (PM_BRIDGE_IDENTITY + 4U)",
     "#define PM_BRIDGE_MINIMUM_LENGTH (PM_BRIDGE_IDENTITY)"),
    ("pm length not checked", "pm.c",
     "    oserr = __CheckWindow(block, pm, \"pm\", block->GrafxOffset + 4U);",
     "    oserr = __CheckWindow(block, pm, \"pm\", block->GrafxOffset);"),
    ("stop request bit", "pm.h",
     "#define PM_BRIDGE_STOP_REQUEST     (1U << 0)", "#define PM_BRIDGE_STOP_REQUEST     (1U << 2)"),
    ("acknowledge bit", "pm.h",
     "#define PM_BRIDGE_STOP_ACKNOWLEDGE (1U << 1)", "#define PM_BRIDGE_STOP_ACKNOWLEDGE (1U << 3)"),
    ("poll limit", "pm.h",
     "#define PM_BRIDGE_ACKNOWLEDGE_READS 1000U", "#define PM_BRIDGE_ACKNOWLEDGE_READS 999U"),
    ("no wait for a running side", "pm.c",
     "if (direction == __PmDirectionOn && !(value & PM_BRIDGE_STOP_ACKNOWLEDGE)) {",
     "if (direction == __PmDirectionOn) {"),
    ("no wait for a stopped side", "pm.c",
     "if (direction == __PmDirectionOff && (value & PM_BRIDGE_STOP_ACKNOWLEDGE)) {",
     "if (direction == __PmDirectionOff) {"),
    ("GRAFX write dropped", "pm.c",
     "    return __PmWrite(block, block->Pm, block->GrafxOffset, value);",
     "    (void)value;\n    return OS_EOK;"),
    ("bridge write dropped", "pm.c",
     "    oserr = __PmWrite(block, block->Bridge, control, value);",
     "    oserr = OS_EOK;"),
    ("reset bit not set", "pm.c",
     "        value |= PM_GRAFX_V3D_RUN;", "        (void)0;"),
    ("reset bit not cleared", "pm.c",
     "        value &= ~PM_GRAFX_V3D_RUN;", "        (void)0;"),
    ("bridge side not started", "pm.c",
     "        value &= ~PM_BRIDGE_STOP_REQUEST;", "        (void)0;"),
    ("bridge side not stopped", "pm.c",
     "        value |= PM_BRIDGE_STOP_REQUEST;", "        (void)0;"),
    ("bridge before the reset bit at power on", "pm.c",
     "    __PmStepResetBit = 0,\n    __PmStepMaster,\n", "    __PmStepMaster = 0,\n    __PmStepResetBit,\n"),
    ("slave before master at power on", "pm.c",
     "    __PmStepMaster,\n    __PmStepSlave,\n", "    __PmStepSlave,\n    __PmStepMaster,\n"),
    ("power off in power on order", "pm.c",
     "    for (int step = __PmStepCount - 1; step >= 0; step--) {\n"
     "        oserr = __PmStep(block, (enum __PmStep)step, __PmDirectionOff);",
     "    for (int step = 0; step < __PmStepCount; step++) {\n"
     "        oserr = __PmStep(block, (enum __PmStep)step, __PmDirectionOff);"),
    ("bridge steps run on the BCM2712", "pm.c",
     "        case __PmStepMaster:\n            if (block->Chip != PmChipBcm2711) {\n                return OS_EOK;\n            }\n",
     "        case __PmStepMaster:\n"),
    ("identity not checked", "pm.c",
     "        if (identity != PM_BRIDGE_IDENTITY_VALUE) {", "        if (0) {"),
    ("identity checked after the power on", "pm.c",
     "    // The bridge must answer with its identity before anything is written.\n"
     "    if (block->Chip == PmChipBcm2711) {",
     "    for (int step = 0; step < __PmStepCount; step++) {\n"
     "        oserr = __PmStep(block, (enum __PmStep)step, __PmDirectionOn);\n"
     "        if (oserr != OS_EOK) {\n            return oserr;\n        }\n    }\n"
     "    if (block->Chip == PmChipBcm2711) {"),
    ("faulted GPU powered on", "pm.c",
     "    if (block->Gpu == PmGpuFaulted) {", "    if (0) {"),
    ("power on not undone", "pm.c",
     "            __PmUndoPowerOn(block, step);", "            (void)__PmUndoPowerOn;"),
    ("power off not undone", "pm.c",
     "            __PmUndoPowerOff(block, step);", "            (void)__PmUndoPowerOff;"),
    ("failed step left out of the power on undo", "pm.c",
     "    for (int step = failed; step >= 0; step--) {", "    for (int step = failed - 1; step >= 0; step--) {"),
    ("failed step left out of the power off undo", "pm.c",
     "    for (int step = failed; step < __PmStepCount; step++) {",
     "    for (int step = failed + 1; step < __PmStepCount; step++) {"),
    ("power on undo stops at its first failure", "pm.c",
     "        if (__PmStep(block, (enum __PmStep)step, __PmDirectionOff) != OS_EOK) {\n"
     "            result = PmGpuFaulted;\n",
     "        if (__PmStep(block, (enum __PmStep)step, __PmDirectionOff) != OS_EOK) {\n"
     "            result = PmGpuFaulted;\n            break;\n"),
    ("power off undo stops at its first failure", "pm.c",
     "        if (__PmStep(block, (enum __PmStep)step, __PmDirectionOn) != OS_EOK) {\n"
     "            result = PmGpuFaulted;\n",
     "        if (__PmStep(block, (enum __PmStep)step, __PmDirectionOn) != OS_EOK) {\n"
     "            result = PmGpuFaulted;\n            break;\n"),
    ("failed power on undo not marked faulted", "pm.c",
     "        if (__PmStep(block, (enum __PmStep)step, __PmDirectionOff) != OS_EOK) {\n"
     "            result = PmGpuFaulted;\n",
     "        if (__PmStep(block, (enum __PmStep)step, __PmDirectionOff) != OS_EOK) {\n"),
    ("full power off keeps the fault", "pm.c",
     "    block->Gpu = PmGpuOff;\n    return OS_EOK;\n}", "    return OS_EOK;\n}"),
    ("power domain number not checked", "pm.c",
     "    if (domain != PM_DOMAIN_GRAFX_V3D) {", "    if (0) {"),
    ("reset number not checked", "pm.c",
     "    if (reset != PM_RESET_V3D) {", "    if (0) {"),
    ("power domain powers the GPU", "pm.c",
     "    // Power domain 1 changes nothing, see the file description.\n    return OS_EOK;",
     "    return __PmPowerOn(block);"),
    ("bridge range taken from asb", "pm.c",
     "        oserr = __FindRange(node, \"rpivid_asb\", &block->BridgeRange);",
     "        oserr = __FindRange(node, \"asb\", &block->BridgeRange);"),
    ("bridge range not mapped or unmapped", "device.c",
     "        device->RangeCount = 2;", "        device->RangeCount = 1;"),
    ("ranges taken by position", "pm.c",
     "        if (strcmp(names + offset, name) == 0) {",
     "        if ((strcmp(name, \"pm\") == 0 && position == 0) || (strcmp(name, \"pm\") != 0 && position == 2)) {"),
    ("pm block without the power domain kind", "device.c",
     "            .Describe = __Pm2711Describe,\n            .SelectRanges = __PmSelectRanges,\n"
     "            .Check = __PmCheck,\n            .Restore = __PmRestore\n        },\n"
     "        .Reset = &g_pmResetOperations,\n        .PowerDomain = &g_pmPowerDomainOperations\n",
     "            .Describe = __Pm2711Describe,\n            .SelectRanges = __PmSelectRanges,\n"
     "            .Check = __PmCheck,\n            .Restore = __PmRestore\n        },\n"
     "        .Reset = &g_pmResetOperations\n"),
    ("pm block without the power domain contract", "device.c",
     "        .Describe = __Pm2711Describe,", "        .Describe = __Pm2712Describe,"),
    ("pm lookup accepts a dvp block", "device.c",
     "        .Clock = &g_dvpClockOperations,\n        .Reset = &g_dvpResetOperations\n",
     "        .Clock = &g_dvpClockOperations,\n        .Reset = &g_dvpResetOperations,\n"
     "        .PowerDomain = &g_pmPowerDomainOperations\n"),
    ("pm reset assert powers on", "device.c",
     "    return PmResetSet(state, line, asserted ? 1 : 0);", "    return PmResetSet(state, line, asserted ? 0 : 0);"),
    ("pm reset deassert powers off", "device.c",
     "    return PmResetSet(state, line, asserted ? 1 : 0);", "    return PmResetSet(state, line, asserted ? 1 : 1);"),
    ("pm reset table without its function", "device.c",
     "    .Set = __PmResetSet\n", ""),
    ("pm power domain table without its function", "device.c",
     "    .SetEnabled = __PmDomainSetEnabled\n", ""),
)


def dts(path):
    return subprocess.run(["dtc", "-q", "-I", "dtb", "-O", "dts", str(path)], check=True,
                          capture_output=True, text=True).stdout


def check_overlay():
    # The overlay is compiled the way the build compiles it. On each board
    # tree the V3D node must read "okay" after the overlay is applied, and
    # with the node's status put back as it was, the merged tree must be the
    # board tree again, byte for byte in its source form.
    with tempfile.TemporaryDirectory(prefix="vali-v3d-overlay-") as directory:
        output = Path(directory)
        dtbo = output / "vali-v3d.dtbo"
        subprocess.run(["dtc", "-@", "-q", "-I", "dts", "-O", "dtb", "-o", str(dtbo), str(OVERLAY)], check=True)
        for tree in TREES:
            base = FIRMWARE / (tree + ".dtb")
            merged = output / (tree + "-v3d.dtb")
            subprocess.run(["fdtoverlay", "-i", str(base), "-o", str(merged), str(dtbo)], check=True)
            path = subprocess.run(["fdtget", "-t", "s", str(base), "/__symbols__", "v3d"], check=True,
                                  capture_output=True, text=True).stdout.strip()
            before = subprocess.run(["fdtget", "-t", "s", str(base), path, "status"], capture_output=True, text=True)
            after = subprocess.run(["fdtget", "-t", "s", str(merged), path, "status"], check=True,
                                   capture_output=True, text=True).stdout.strip()
            assert after == "okay", (tree, after)
            restored = output / (tree + "-restored.dtb")
            shutil.copyfile(merged, restored)
            if before.returncode == 0:
                subprocess.run(["fdtput", "-t", "s", str(restored), path, "status", before.stdout.strip()],
                               check=True)
            else:
                subprocess.run(["fdtput", "-d", str(restored), path, "status"], check=True)
            assert dts(restored) == dts(base), tree
            print("Overlay changes only the V3D status:", tree, path,
                  (before.stdout.strip() if before.returncode == 0 else "(none)"), "-> okay", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    check_overlay()
    brcm_soc_runner.run("brcm-soc pm test", "brcm_soc_pm_test.c", "brcm-soc pm", MUTATIONS, args.mutation_check)


if __name__ == "__main__":
    main()
