"""Check the Qualcomm TLMM driver (modules/platform/qcom-tlmm, stage N4 of
docs/acpi-input-design.md) on a POSIX host with ASan/UBSan: the route rule
against the 17 interrupt resources of the Asus Zenbook A16's GIO0, the table
from GIC lines to PDC pins, and the PDC writes against a register model in
which any other device I/O fails (qcom_tlmm_test.c). The module sources must
also build for each Vali target when the Vali compiler is installed
(VALI_CLANG, default /usr/local/valicc/bin/clang).

--mutation-check builds changed copies of the driver and fails if the test
does not catch each change."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
MODULE = ROOT / "modules/platform/qcom-tlmm"
COMMON = ROOT / "librt/libddk/platform"
SOURCES = ("device.c", "route.c")
# The shared host, the module and the GPIO adapter, linked from the copy next
# to the module.
COMMON_SOURCES = ("controller-host.c", "controller-module.c", "contract-gpio.c")
CONTRACTS = ("driver", "gpio")

# Each mutation must make an assertion of qcom_tlmm_test.c fail. The path is
# relative to the module directory, inside a copy of it. The shared
# controller host is copied next to it, as ../common.
MUTATIONS = (
    ("summary resources routed", "route.c",
     "    if (resource < TLMM_SUMMARY_RESOURCES || resource >= resourceCount || resource >= TLMM_MAX_RESOURCES) {",
     "    if (resource >= resourceCount || resource >= TLMM_MAX_RESOURCES) {"),
    ("the pin one past the resources routed", "route.c",
     "    if (resource < TLMM_SUMMARY_RESOURCES || resource >= resourceCount || resource >= TLMM_MAX_RESOURCES) {",
     "    if (resource < TLMM_SUMMARY_RESOURCES || resource > resourceCount || resource >= TLMM_MAX_RESOURCES) {"),
    ("plain pins routed", "route.c",
     "    if (pin % TLMM_DIRECT_PIN_STEP != 0) {", "    if (0) {"),
    ("PDC table off by one", "route.c",
     "            *pdcPin = g_pdcRanges[i].Pin + (spi - g_pdcRanges[i].Spi);",
     "            *pdcPin = g_pdcRanges[i].Pin + (spi - g_pdcRanges[i].Spi) + 1;"),
    ("lines named by GSIV, not SPI", "route.c",
     "    spi = gsiv - __GIC_SPI_BASE;", "    spi = gsiv;"),
    ("level low written as level high", "route.c",
     "        return (flags & __FLAG_ACTIVE_LOW) ? __PDC_LEVEL_LOW : __PDC_LEVEL_HIGH;",
     "        return __PDC_LEVEL_HIGH;"),
    ("falling edge written as rising", "route.c",
     "    return (flags & __FLAG_ACTIVE_LOW) ? __PDC_EDGE_FALLING : __PDC_EDGE_RISING;",
     "    return __PDC_EDGE_RISING;"),
    ("other bits of IRQ_CFG lost", "route.c",
     "    value = (value & ~__PDC_IRQ_CFG_TYPE_MASK) | __PdcType(flags);",
     "    value = __PdcType(flags);"),
    ("enable never written", "route.c",
     "value | __PDC_IRQ_CFG_ENABLE, sizeof(uint32_t));", "value, sizeof(uint32_t));"),
    ("disconnect leaves the enable", "route.c",
     "value & ~__PDC_IRQ_CFG_ENABLE, sizeof(uint32_t));", "value, sizeof(uint32_t));"),
    ("unknown version used", "route.c",
     "    if (__PDC_VERSION_MAJOR(version) != 3 || __PDC_VERSION_MINOR(version) < 2) {", "    if (0) {"),
    ("version 4 taken for 3.2", "route.c",
     "    if (__PDC_VERSION_MAJOR(version) != 3 || __PDC_VERSION_MINOR(version) < 2) {",
     "    if (__PDC_VERSION_MAJOR(version) < 3 || __PDC_VERSION_MINOR(version) < 2) {"),
    ("route answered without a usable PDC", "device.c",
     "    if (device->Pdc.Layout != TLMMPdcLayoutConfigEnable) {\n        return OS_ENOTSUPPORTED;",
     "    if (0) {\n        return OS_ENOTSUPPORTED;"),
    ("route answered for a line without a PDC pin", "device.c",
     "    return TLMMPdcPinOfLine(device->Gsivs[*resource], pdcPin);",
     "    (void)TLMMPdcPinOfLine(device->Gsivs[*resource], pdcPin);\n    return OS_EOK;"),
    ("a connect for another line accepted", "device.c",
     "    if (oserr == OS_EOK && line != device->Gsivs[resource]) {", "    if (0) {"),
    ("the line refusal logged every time", "device.c",
     "        if (oserr == OS_EINVALPARAMS && device->PinLog[resource] == __TlmmPinLogQuiet) {",
     "        if (oserr == OS_EINVALPARAMS) {"),
    ("teardown with a connected pin", "device.c",
     "    if (__ConnectedCount(device) != 0) {\n        return OS_EBUSY;",
     "    if (__ConnectedCount(device) != 0 && 0) {\n        return OS_EBUSY;"),
    ("teardown with a connected pin, no stop hook", "device.c",
     "            .CanStop = __TlmmCanStop,\n", ""),
    ("a pin connected twice", "device.c",
     "    } else if (device->Pins[resource] == __TlmmPinConnected) {", "    } else if (0) {"),
    ("disconnect of a pin never connected", "device.c",
     "        device->Pins[resource] != __TlmmPinConnected) {", "        0) {"),
    ("PDC read before its line", "device.c",
     "    DEBUG(\"qcom-tlmm: %s: %u interrupt resources, %u routable, PDC registers at 0x%x, reading them now\",\n"
     "          device->Path, device->ResourceCount, __RoutableCount(device), TLMM_PDC_BASE);\n",
     ""),
    ("summary resources counted as routable", "device.c",
     "    return device->ResourceCount > TLMM_SUMMARY_RESOURCES ? device->ResourceCount - TLMM_SUMMARY_RESOURCES : 0;",
     "    return device->ResourceCount;"),
    ("teardown leaves the PDC mapped", "../common/controller-host.c",
     "        oserr = DeviceIoRelease(&device->Ranges[device->RangesAcquired - 1]);", "        oserr = OS_EOK;"),
    ("PDC that can't be mapped refuses the TLMM", "device.c",
     "        .RangeMode = PlatformControllerRangesOptional,\n", ""),
    ("unmapped PDC identified", "device.c",
     "    if (record->RangesAcquired == 0) {\n        return OS_EOK;\n    }\n", ""),
    ("TLMM refused without a PDC window", "device.c",
     "    oserr = __FindPdcWindow(record->DeviceId, device, &record->Ranges[0]);\n    if (oserr != OS_EOK) {\n"
     "        return OS_EOK;",
     "    oserr = __FindPdcWindow(record->DeviceId, device, &record->Ranges[0]);\n    if (oserr != OS_EOK) {\n"
     "        return oserr;"),
    ("PDC window taken by position", "device.c",
     "        if (io->Type == DeviceIoMemoryBased && io->Access.Memory.PhysicalBase == TLMM_PDC_BASE &&",
     "        if (io->Type == DeviceIoMemoryBased &&"),
    ("GPIO line calls served", "../common/contract-gpio.c",
     "        if (operations->GetValue == NULL) {\n            oserr = OS_ENOTSUPPORTED;",
     "        if (operations->GetValue == NULL) {\n            oserr = OS_EOK;"),
    ("GPIO table without its connect", "device.c",
     "    .InterruptConnect = __TlmmConnect,\n", ""),
    ("GPIO table without its route", "device.c",
     "    .InterruptRoute = __TlmmRoute,\n", ""),
)


def generate_protocols(output):
    for contract in CONTRACTS:
        subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                        "--service", str(ROOT / "protocols/contracts" / (contract + ".gr")),
                        "--out", str(output), "--lang-c", "--server"], check=True, stdout=subprocess.DEVNULL)


def host_flags(output, module_root):
    flags = [os.environ.get("CC", "clang"), "-std=gnu11", "-DVALI", "-DTESTING", "-D__TRACE",
             "-DSERVICEAPI=static inline", "-DSERVICEABI=", "-fms-extensions",
             "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-sign-compare",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
             "-I" + str(output), "-I" + str(module_root), "-I" + str(COMMON / "include" if module_root == MODULE else module_root.parent / "common/include")]
    flags += ["-I" + str(ROOT / path) for path in
              ("testing/include", "librt/libos/include", "librt/libddk/system/include",
               "librt/libds/include", "librt/libgracht/include")]
    flags += ["-idirafter", str(ROOT / "librt/libc/include")]
    return flags


def run_test(output, module_root, binary):
    flags = host_flags(output, module_root)
    sources = [str(module_root / source) for source in SOURCES]
    sources += [str((COMMON if module_root == MODULE else module_root.parent / "common") / source) for source in COMMON_SOURCES]
    sources += [str(ROOT / "testing/qcom_tlmm_test.c"), str(ROOT / "librt/libds/list.c")]
    subprocess.run(flags + sources + ["-o", str(binary)], check=True)
    environment = dict(os.environ)
    environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
    return subprocess.run([str(binary)], capture_output=True, env=environment, timeout=120)


def cross_compile(output):
    compiler = os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang")
    if not Path(compiler).exists():
        print("Vali compiler not found, cross-compilation skipped:", compiler, flush=True)
        return
    includes = ["-I" + str(output), "-I" + str(MODULE), "-I" + str(COMMON / "include")]
    includes += ["-I" + str(ROOT / path) for path in (
        "librt/libc/include", "librt/libos/include", "librt/libddk/system/include",
        "librt/libds/include", "librt/libgracht/include")]
    for arch in ("i386", "amd64", "aarch64"):
        target_flags = [compiler, "--target=" + arch + "-uml-vali", "-std=gnu11",
                        "-fms-extensions", "-ffreestanding", "-nostdlibinc", "-O2",
                        "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-sign-compare"]
        if arch == "aarch64":
            target_flags += ["-march=armv8-a", "-mno-outline-atomics"]
        for source in SOURCES:
            subprocess.run(target_flags + includes + ["-c", str(MODULE / source),
                           "-o", str(output / "target.o")], check=True)
        print("qcom-tlmm production compilation:", arch, "passed", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-qcom-tlmm-") as directory:
        output = Path(directory)
        generate_protocols(output)
        completed = run_test(output, MODULE, output / "qcom_tlmm")
        print(completed.stdout.decode(), end="", flush=True)
        if completed.returncode != 0:
            raise SystemExit("qcom-tlmm test failed: " + completed.stderr.decode()[-4000:])
        cross_compile(output)
        if not args.mutation_check:
            return

        for name, filename, before, after in MUTATIONS:
            copy = output / "mutant"
            shutil.rmtree(copy, ignore_errors=True)
            shutil.copytree(MODULE, copy / MODULE.name)
            shutil.copytree(COMMON, copy / "common")
            target = copy / MODULE.name / filename
            source = target.read_text()
            if source.count(before) != 1:
                raise SystemExit("mutation anchor missing: " + name)
            target.write_text(source.replace(before, after))
            try:
                completed = run_test(output, copy / MODULE.name, output / "mutant-binary")
            except subprocess.CalledProcessError:
                raise SystemExit("mutation does not build: " + name)
            if completed.returncode == 0:
                raise SystemExit("mutation survived: " + name)
            print("Mutation rejected:", name, flush=True)
        print(len(MUTATIONS), "mutations rejected", flush=True)


if __name__ == "__main__":
    main()
