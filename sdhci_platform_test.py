"""Check the SDHCI device tree slot: firmware node, SD configuration, supplies, clock and the board values."""
import argparse
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
STORAGE = ROOT / "modules/storage"
SD_DIRECTORY = ROOT / "librt/libddk/sd"
# Sources linked into the test, relative to modules/storage (with sd/ resolved
# to librt/libddk/sd). The time helpers of ddk/time.h and usched are replaced
# by the fake clock in sdhci_fake_host.inc.
TEST_SOURCES = ("sdhci/platform.c", "sd/firmware.c", "sdhci/variants/bcm2711.c", "sdhci/variants/bcm2712.c",
                "sdhci/variants/standard.c", "sdhci/pci.c",
                "sdhci/controller.c", "sdhci/access.c", "sdhci/bus.c", "sdhci/capabilities.c", "sdhci/dma.c",
                "sdhci/adma.c", "sdhci/request.c", "sdhci/tuning.c", "sdhci/diagnostics.c", "sdhci/interrupt.c", "sdhci/worker.c",
                "sdhci/event.c")
# Sources and headers that must also build for every Vali target.
TARGET_SOURCES = ("sdhci/platform.c", "sd/firmware.c")
HEADERS = ("sdhci/platform.h", "sd/firmware.h")

PLATFORM = "sdhci/platform.c"
CONTROLLER = "sdhci/controller.c"
INTERRUPT = "sdhci/interrupt.c"
CAPABILITIES = "sdhci/capabilities.c"

# Each mutation must make an assertion in sdhci_platform_test.c fail. The
# path is relative to modules/storage, inside a copy of the source tree.
MUTATIONS = (
    ("SDIO host not left alone", PLATFORM,
     "    if (platform->Configuration.Role != SDFirmwareRoleMemory) {",
     "    if (false) {"),
    ("vqmmc not taken over", PLATFORM,
     "    status = __ManageSupply(platform, SD_FIRMWARE_SUPPLY_VQMMC, SDHCI_PLATFORM_SUPPLY_VQMMC);",
     "    status = OS_EOK;"),
    ("card power switched before the signaling voltage", PLATFORM,
     "    if (!__HasSupply(platform, SD_FIRMWARE_SUPPLY_VQMMC)) {\n"
     "        platform->Signal = SDHCIPlatformSignal3V3;",
     "    if (__HasSupply(platform, SD_FIRMWARE_SUPPLY_VMMC)) {\n"
     "        (void)DeviceSupplySetState(platform->Device->Id, SDHCI_PLATFORM_SUPPLY_VMMC, true);\n"
     "    }\n"
     "    if (!__HasSupply(platform, SD_FIRMWARE_SUPPLY_VQMMC)) {\n"
     "        platform->Signal = SDHCIPlatformSignal3V3;"),
    ("1.8 V tried after any 3.3 V error", PLATFORM,
     "    if (status != OS_ENOTSUPPORTED) {\n"
     "        ERROR(\"SDHCI %u: selecting %u uV on %s failed: %u\", platform->Device->Id,\n"
     "            SDHCI_PLATFORM_SIGNAL_3V3_UV,",
     "    if (false) {\n"
     "        ERROR(\"SDHCI %u: selecting %u uV on %s failed: %u\", platform->Device->Id,\n"
     "            SDHCI_PLATFORM_SIGNAL_3V3_UV,"),
    ("no-1-8-v ignored", PLATFORM,
     "    if ((platform->Configuration.Voltages & SD_FIRMWARE_SIGNAL_1V8) == 0) {",
     "    if (false) {"),
    ("signaling choice not kept", PLATFORM,
     "        case SDHCIPlatformSignal1V8:\n"
     "            status = __SetSignalSupply(platform, SDHCI_PLATFORM_SIGNAL_1V8_UV);",
     "        case SDHCIPlatformSignal1V8:\n"
     "            status = __ChooseSignal(platform);"),
    ("1.8 V reported to the engine as 3.3 V", PLATFORM,
     "    *signalOut = platform->Signal == SDHCIPlatformSignal1V8 ? SDBusSignal180 : SDBusSignal330;",
     "    *signalOut = SDBusSignal330;"),
    ("broken card detect not passed on", PLATFORM,
     "    if (configuration->CardDetect == SDFirmwareCardDetectPolling) {",
     "    if (false) {"),
    ("config range position ignored", PLATFORM,
     "    uint32_t         index = platform->ConfigRegister;",
     "    uint32_t         index = platform->HostRegister;"),
    ("missing cfg range not named", PLATFORM,
     "    if (index == SDHCI_PLATFORM_REGISTER_NONE) {",
     "    if (false) {"),
    ("BRCMSTB fallback matched", PLATFORM,
     "    { \"brcm,bcm2712-sdhci\", &g_sdhciBcm2712Variant }",
     "    { \"brcm,bcm2712-sdhci\", &g_sdhciBcm2712Variant },\n    { \"brcm,sdhci-brcmstb\", &g_sdhciBcm2712Variant }"),
    ("always-on vmmc fails power off", PLATFORM,
     "    if (status == OS_ENOTSUPPORTED) {\n        // An always-on supply",
     "    if (false) {\n        // An always-on supply"),
    ("every power off error read as an always-on vmmc", PLATFORM,
     "    if (status == OS_ENOTSUPPORTED) {\n        // An always-on supply",
     "    if (status != OS_EOK) {\n        // An always-on supply"),
    ("host register position ignored", PLATFORM,
     "    uint32_t         index = platform->HostRegister;",
     "    uint32_t         index = 0;"),
    ("removable flag left to the slot type", PLATFORM,
     "    valuesOut->Removable = configuration->Removable != 0;",
     "    valuesOut->Removable = (capabilities->HostFlags & SD_HOST_FLAG_REMOVABLE) != 0;"),
    ("board clock limit ignored", PLATFORM,
     "    valuesOut->MaximumClockHz = configuration->MaxFrequency;",
     "    valuesOut->MaximumClockHz = 0;"),
    ("broken card detect used", PLATFORM,
     "    if (configuration->CardDetect == SDFirmwareCardDetectHost) {",
     "    if (true) {"),
    ("base clock mismatch not reported", CAPABILITIES,
     "        if (clockHz != 0 && capabilityClockHz != clockHz) {",
     "        if (false) {"),
    ("card supply left on at teardown", CONTROLLER,
     "    __SwitchCardSupplyOff(controller);\n",
     ""),
    ("board interrupt source hook not called", INTERRUPT,
     "    if (controller->Board->SelectInterruptSource != NULL) {",
     "    if (false) {"),
    ("platform interrupt source not selected", PLATFORM,
     "    .SelectInterruptSource = __SelectInterruptSource,",
     "    .SelectInterruptSource = NULL,"),
    ("missing bus-width not taken as four lines", PLATFORM,
     "        platform->Configuration.BusWidth = SDHCI_PLATFORM_DEFAULT_BUS_WIDTH;",
     "        platform->Configuration.BusWidth = 1;"),
    ("reg-names without a host range accepted", PLATFORM,
     "    status = DeviceFirmwareNodeStringIndex(node, \"reg-names\", \"host\", &platform->HostRegister, &count);\n"
     "    if (status != OS_EOK) {",
     "    status = DeviceFirmwareNodeStringIndex(node, \"reg-names\", \"host\", &platform->HostRegister, &count);\n"
     "    if (status != OS_EOK && status != OS_ENOENT) {"),
    ("reg-names count not checked", PLATFORM,
     "    if (count != ranges) {",
     "    if (false) {"),
    ("HS200 allowed without mmc-hs200-1_8v", PLATFORM,
     "    return (configuration->Timings & SD_FIRMWARE_TIMING_MMC_HS200_1V8) != 0 &&",
     "    return true &&"),
    ("no-1-8-v ignored for HS200", PLATFORM,
     "SD_FIRMWARE_TIMING_MMC_HS200_1V8) != 0 &&\n           (configuration->Voltages & SD_FIRMWARE_SIGNAL_1V8) != 0;",
     "SD_FIRMWARE_TIMING_MMC_HS200_1V8) != 0 &&\n           true;"),
    ("HS200 not passed on in the board values", PLATFORM,
     "        valuesOut->Flags |= SDHCI_BOARD_MMC_HS200;\n",
     ""),
    ("HS200 answer missing from the SD config line", PLATFORM,
     "        __BoardAllowsHs200(configuration) ? \"yes\" : \"no\",",
     "        \"no\","),
    ("HS400 with enhanced strobe allowed without mmc-hs400-1_8v", PLATFORM,
     "    return (configuration->Timings & SD_FIRMWARE_TIMING_MMC_HS400_1V8) != 0 &&",
     "    return true &&"),
    ("HS400 with enhanced strobe allowed without mmc-hs400-enhanced-strobe", PLATFORM,
     "           (configuration->Timings & SD_FIRMWARE_TIMING_MMC_HS400_STROBE) != 0 &&",
     "           true &&"),
    ("no-1-8-v ignored for HS400 with enhanced strobe", PLATFORM,
     "SD_FIRMWARE_TIMING_MMC_HS400_STROBE) != 0 &&\n           (configuration->Voltages & SD_FIRMWARE_SIGNAL_1V8) != 0;",
     "SD_FIRMWARE_TIMING_MMC_HS400_STROBE) != 0 &&\n           true;"),
    ("HS400 with enhanced strobe not passed on in the board values", PLATFORM,
     "        valuesOut->Flags |= SDHCI_BOARD_MMC_HS400_ES;\n",
     ""),
    ("HS400 with enhanced strobe answer missing from the SD config line", PLATFORM,
     "        __BoardAllowsHs400Es(configuration) ? \"yes\" : \"no\",",
     "        \"no\","),
    ("1.8 V answer missing from the SD config line", PLATFORM,
     "        (configuration->Voltages & SD_FIRMWARE_SIGNAL_1V8) != 0 ? \"yes\" : \"no\"",
     "        \"yes\""),
    ("signal switch not passed on in the board values", PLATFORM,
     "        valuesOut->Flags |= SDHCI_BOARD_SIGNAL_SWITCH;\n",
     ""),
    ("signal switch passed on without the probe", PLATFORM,
     "    if (platform->CanSwitchTo1V8) {\n        valuesOut->Flags |= SDHCI_BOARD_SIGNAL_SWITCH;",
     "    if (platform->Signal == SDHCIPlatformSignal3V3) {\n        valuesOut->Flags |= SDHCI_BOARD_SIGNAL_SWITCH;"),
    ("1.8 V never probed", PLATFORM,
     "            status = __FindSignalSwitch(platform);",
     "            status = OS_EOK;"),
    ("no-1-8-v ignored for the 1.8 V probe", PLATFORM,
     "        if ((platform->Configuration.Voltages & SD_FIRMWARE_SIGNAL_1V8) != 0) {",
     "        if (true) {"),
    ("supply without 1.8 V fails setup", PLATFORM,
     "    if (status == OS_ENOTSUPPORTED) {\n        NOTICE(\"SDHCI %u: %s cannot give 1.8 V",
     "    if (false) {\n        NOTICE(\"SDHCI %u: %s cannot give 1.8 V"),
    ("1.8 V probe error ignored", PLATFORM,
     "    if (status != OS_EOK) {\n"
     "        ERROR(\"SDHCI %u: selecting %u uV on %s failed: %u\", platform->Device->Id,\n"
     "            SDHCI_PLATFORM_SIGNAL_1V8_UV,",
     "    if (false) {\n"
     "        ERROR(\"SDHCI %u: selecting %u uV on %s failed: %u\", platform->Device->Id,\n"
     "            SDHCI_PLATFORM_SIGNAL_1V8_UV,"),
    ("vqmmc left at 1.8 V after the probe", PLATFORM,
     "    status = __SetSignalSupply(platform, SDHCI_PLATFORM_SIGNAL_3V3_UV);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n"
     "    NOTICE(",
     "    NOTICE("),
    ("failed return to 3.3 V ignored", PLATFORM,
     "    status = __SetSignalSupply(platform, SDHCI_PLATFORM_SIGNAL_3V3_UV);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n"
     "    NOTICE(",
     "    (void)__SetSignalSupply(platform, SDHCI_PLATFORM_SIGNAL_3V3_UV);\n"
     "    NOTICE("),
    ("switch hook not installed", PLATFORM,
     "    .SwitchSignalTo180 = __SwitchSignalTo180,",
     "    .SwitchSignalTo180 = NULL,"),
    ("switch hook asks for 3.3 V", PLATFORM,
     "    return __SetSignalSupply(platform, SDHCI_PLATFORM_SIGNAL_1V8_UV);",
     "    return __SetSignalSupply(platform, SDHCI_PLATFORM_SIGNAL_3V3_UV);"),
    ("switch hook runs on a slot that cannot switch", PLATFORM,
     "    if (!platform->CanSwitchTo1V8) {",
     "    if (false) {"),
    ("3.3 V not selected again at power on", PLATFORM,
     "        case SDHCIPlatformSignal3V3:\n"
     "            status = __SetSignalSupply(platform, SDHCI_PLATFORM_SIGNAL_3V3_UV);",
     "        case SDHCIPlatformSignal3V3:\n"
     "            status = OS_EOK;"),
    ("board values asked for before the signaling voltage", CONTROLLER,
     "    status = SDHCICapabilitiesSelectSignal(controller);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n"
     "    status = SDHCICapabilitiesApplyBoardValues(controller);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n",
     "    status = SDHCICapabilitiesApplyBoardValues(controller);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n"
     "    status = SDHCICapabilitiesSelectSignal(controller);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n"),
    ("reg length not checked against the stride", PLATFORM,
     "    if (stride == 0 || regLength == 0 || regLength % stride) {",
     "    if (stride == 0) {"),
)


def host_flags():
    flags = [os.environ.get("CC", "clang"), "-std=c11", "-DVALI", "-DTESTING",
             "-DSERVICEAPI=static inline", "-DSERVICEABI=",
             "-Wall", "-Wextra", "-Werror",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g"]
    flags += ["-I" + str(ROOT / path) for path in
              ("modules/storage", "librt/libddk/sd/include", "testing/include", "librt/libos/include", "librt/libddk/system/include")]
    flags += ["-idirafter", str(ROOT / "librt/libc/include")]
    return flags


def resolve_path(source_root, relative):
    if source_root == STORAGE and relative.startswith("sd/"):
        name = relative[len("sd/"):]
        return SD_DIRECTORY / ("include/ddk/sd/" + name if name.endswith(".h") else name)
    return source_root / relative


def check_headers(output):
    # Each header must compile on its own, and twice in a row, to prove that it
    # includes what it needs and that its include guard works.
    flags = host_flags()
    for header in HEADERS:
        probe = output / "header_probe.c"
        include = '#include "' + str(resolve_path(STORAGE, header)) + '"\n'
        probe.write_text(include + include + "int main(void) { return 0; }\n")
        subprocess.run(flags + ["-fsyntax-only", str(probe)], check=True)
        print("Header compiles alone and twice:", header, flush=True)


def cross_compile(output):
    compiler = os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang")
    if not Path(compiler).exists():
        print("Vali compiler not found, cross-compilation skipped:", compiler, flush=True)
        return
    includes = ["-I" + str(ROOT / path) for path in (
        "modules/storage", "librt/libddk/sd/include", "librt/libc/include", "librt/libos/include",
        "librt/libddk/system/include", "librt/libds/include")]
    for arch in ("i386", "amd64", "aarch64"):
        target_flags = [compiler, "--target=" + arch + "-uml-vali", "-std=gnu11",
                        "-fms-extensions", "-ffreestanding", "-nostdlibinc", "-O2",
                        "-Wall", "-Wextra", "-Werror"]
        if arch == "aarch64":
            target_flags += ["-march=armv8-a", "-mno-outline-atomics"]
        for source in TARGET_SOURCES:
            subprocess.run(target_flags + includes + ["-c", str(resolve_path(STORAGE, source)),
                           "-o", str(output / "target.o")], check=True)
        for header in HEADERS:
            probe = output / "header_probe.c"
            probe.write_text('#include "' + str(resolve_path(STORAGE, header)) + '"\n')
            subprocess.run(target_flags + includes + ["-fsyntax-only", str(probe)], check=True)
        print("SDHCI platform production compilation:", arch, "passed", flush=True)


def run_test(flags, source_root, binary, environment):
    test_source = str(ROOT / "testing/sdhci_platform_test.c")
    sources = [str(resolve_path(source_root, source)) for source in TEST_SOURCES]
    # The firmware node wrapper is real, only the device request below it is faked.
    sources.append(str(ROOT / "librt/libddk/system/devices/firmware-node.c"))
    # The shared fakes carry helpers for a PCI host (__DefaultHost, __Prepare)
    # that this test does not use.
    subprocess.run(flags + ["-Wno-unused-function", test_source] + sources + ["-o", str(binary)], check=True)
    return subprocess.run([str(binary)], capture_output=True, env=environment, timeout=120)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-sdhci-platform-") as directory:
        output = Path(directory)
        binary = output / "platform"
        environment = dict(os.environ)
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
        flags = host_flags()

        check_headers(output)
        completed = run_test(flags, STORAGE, binary, environment)
        print(completed.stdout.decode(), end="", flush=True)
        if completed.returncode != 0:
            raise AssertionError("SDHCI platform test failed: " + completed.stderr.decode())
        cross_compile(output)
        if not args.mutation_check:
            return

        # The mutant sources include their headers by relative path, so the
        # sd and sdhci directories are copied together. The test itself keeps
        # using the original headers.
        for name, file_name, before, after in MUTATIONS:
            mutant_root = output / "mutant"
            if mutant_root.exists():
                shutil.rmtree(mutant_root)
            shutil.copytree(SD_DIRECTORY, mutant_root / "sd")
            shutil.copytree(STORAGE / "sdhci", mutant_root / "sdhci")
            target = mutant_root / file_name
            original = target.read_text()
            assert original.count(before) == 1, name
            target.write_text(original.replace(before, after))
            completed = run_test(flags, mutant_root, binary, environment)
            # A sanitizer crash or an arbitrary nonzero exit is not evidence
            # that a regression assertion detected the changed behavior.
            sanitizer_fault = b"AddressSanitizer" in completed.stderr or b"runtime error:" in completed.stderr
            if completed.returncode != -signal.SIGABRT or b"Assertion" not in completed.stderr or sanitizer_fault:
                raise AssertionError(f"Mutation did not fail an assertion: {name}: {completed.stderr.decode()}")
            print("SDHCI platform mutation rejected:", name, flush=True)


if __name__ == "__main__":
    main()
