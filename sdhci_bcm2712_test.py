"""Check the BCM2712 SDHCI controller variant: config block, presence, pins, command queueing, capabilities, HS200 and HS400 with enhanced strobe."""
import argparse
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
STORAGE = ROOT / "modules/storage"
# Sources linked into the test, relative to modules/storage. The time
# helpers of ddk/time.h and usched are replaced by the fake clock in
# sdhci_fake_host.inc.
TEST_SOURCES = ("sdhci/variants/bcm2712.c", "sdhci/variants/standard.c", "sdhci/pci.c",
                "sdhci/controller.c", "sdhci/access.c", "sdhci/bus.c", "sdhci/capabilities.c", "sdhci/dma.c",
                "sdhci/adma.c", "sdhci/request.c", "sdhci/tuning.c", "sdhci/diagnostics.c", "sdhci/interrupt.c", "sdhci/worker.c",
                "sdhci/event.c")
# Sources and headers that must also build for every Vali target.
TARGET_SOURCES = ("sdhci/variants/bcm2712.c",)
HEADERS = ("sdhci/variants/bcm2712.h",)

BCM2712 = "sdhci/variants/bcm2712.c"

# Each mutation must make an assertion in sdhci_bcm2712_test.c fail. The path
# is relative to modules/storage, inside a copy of the source tree.
MUTATIONS = (
    ("SD UHS-I timings kept from the capability register", BCM2712,
     "    capabilitiesOut->Timings &= ~SD_HOST_TIMINGS_SD_UHS;\n",
     ""),
    ("SDR50 tuning bit kept", BCM2712,
     "    capabilitiesOut->Sdr50NeedsTuning = false;\n",
     ""),
    ("HS200 removed with the SD UHS-I timings", BCM2712,
     "    capabilitiesOut->Timings &= ~SD_HOST_TIMINGS_SD_UHS;",
     "    capabilitiesOut->Timings &= ~(SD_HOST_TIMINGS_SD_UHS | SD_HOST_TIMING_MMC_HS200);"),
    ("standard decoder without the variant's corrections", BCM2712,
     "    .InterpretCapabilities = __InterpretCapabilities,",
     "    .InterpretCapabilities = SDHCIStandardDecodeCapabilities,"),
    ("presence not forced for broken-cd", BCM2712,
     "    if (!values->Removable || (values->Flags & SDHCI_BOARD_BROKEN_CARD_DETECT) != 0) {",
     "    if (!values->Removable) {"),
    ("presence not forced for a soldered device", BCM2712,
     "    if (!values->Removable || (values->Flags & SDHCI_BOARD_BROKEN_CARD_DETECT) != 0) {",
     "    if ((values->Flags & SDHCI_BOARD_BROKEN_CARD_DETECT) != 0) {"),
    ("test level left as firmware set it", BCM2712,
     "    value &= ~(SDHCI_BCM2712_CFG_CTRL_SDCD_TEST_EN | SDHCI_BCM2712_CFG_CTRL_SDCD_TEST_LEV);",
     "    value &= ~SDHCI_BCM2712_CFG_CTRL_SDCD_TEST_EN;"),
    ("detect pin not selected for a host detect line", BCM2712,
     "    if ((values->Flags & SDHCI_BOARD_CARD_DETECT) != 0) {\n        return __PresenceFromPin;",
     "    if (false) {\n        return __PresenceFromPin;"),
    ("register written for a GPIO detect line", BCM2712,
     "    if (rule == __PresenceUnchanged) {\n        return OS_EOK;",
     "    if (false) {\n        return OS_EOK;"),
    ("presence not restored", BCM2712,
     "    status = __ApplyPresence(controller);",
     "    status = controller->Stages != 0 ? OS_EOK : __ApplyPresence(controller);"),
    ("queueing capability without its unit", BCM2712,
     "        (SDHCI_BCM2712_CQ_UNIT_1MHZ << SDHCI_BCM2712_CQ_UNIT_SHIFT) | frequencyMhz",
     "        frequencyMhz"),
    ("queueing capability not capped", BCM2712,
     "    if (frequencyMhz > SDHCI_BCM2712_CQ_FREQUENCY_MASK) {",
     "    if (false) {"),
    ("queueing capability zero below 1 MHz", BCM2712,
     "    if (frequencyMhz == 0) {\n        frequencyMhz = 1;",
     "    if (false) {\n        frequencyMhz = 1;"),
    ("command queueing engine left on", BCM2712,
     "    if ((configuration & SDHCI_BCM2712_CQHCI_ENABLE) == 0) {\n        return OS_EOK;",
     "    if (true) {\n        return OS_EOK;"),
    ("command queueing engine that stays on accepted", BCM2712,
     "    if ((configuration & SDHCI_BCM2712_CQHCI_ENABLE) != 0) {",
     "    if (false) {"),
    ("MMC pins for SD high speed", BCM2712,
     "    if (settings->Device != SDBusDeviceMmc) {\n        return false;",
     "    if (false) {\n        return false;"),
    ("MMC pins at default timing", BCM2712,
     "        default:\n            return false;",
     "        default:\n            return true;"),
    ("SD pins at HS200", BCM2712,
     "        case SDBusTimingMmcHs200:\n",
     ""),
    ("SD pins at MMC high speed", BCM2712,
     "        case SDBusTimingHighSpeed:\n",
     ""),
    ("delay line clock not selected for HS200", BCM2712,
     "(SDHCI_BOARD_MMC_HS200 | SDHCI_BOARD_MMC_HS400_ES)) == 0) {",
     "SDHCI_BOARD_MMC_HS400_ES) == 0) {"),
    ("delay line clock not selected for HS400 with enhanced strobe", BCM2712,
     "(SDHCI_BOARD_MMC_HS200 | SDHCI_BOARD_MMC_HS400_ES)) == 0) {",
     "SDHCI_BOARD_MMC_HS200) == 0) {"),
    ("delay line clock selected without a board flag", BCM2712,
     "    if ((controller->BoardValues.Flags & (SDHCI_BOARD_MMC_HS200 | SDHCI_BOARD_MMC_HS400_ES)) == 0) {\n"
     "        return OS_EOK;",
     "    if (false) {\n        return OS_EOK;"),
    ("50 MHz mode left on", BCM2712,
     "    value = previous & ~SDHCI_BCM2712_CFG_MAX_50MHZ_MODE_ENABLE;",
     "    value = previous;"),
    ("strap override not set", BCM2712,
     "    value |= SDHCI_BCM2712_CFG_MAX_50MHZ_MODE_STRAP_OVERRIDE;\n",
     ""),
    ("other bits of the 50 MHz mode register dropped", BCM2712,
     "    value = previous & ~SDHCI_BCM2712_CFG_MAX_50MHZ_MODE_ENABLE;",
     "    value = 0;"),
    ("delay line clock not restored", BCM2712,
     "    status = __SelectDelayLineClock(controller);",
     "    status = controller->Stages != 0 ? OS_EOK : __SelectDelayLineClock(controller);"),
    ("delay line clock selected after card presence", BCM2712,
     "    status = __SelectDelayLineClock(controller);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n\n"
     "    status = __ApplyPresence(controller);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n",
     "    status = __ApplyPresence(controller);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n\n"
     "    status = __SelectDelayLineClock(controller);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n"),
    ("config window ends before the 50 MHz mode register", BCM2712,
     "    .ConfigWindowSize = SDHCI_BCM2712_CONFIG_WINDOW_SIZE,",
     "    .ConfigWindowSize = SDHCI_BCM2712_CFG_CQ_CAPABILITY + 4U,"),
    ("old pin selection kept", BCM2712,
     "    value &= ~SDHCI_BCM2712_CFG_PIN_SEL_MASK;\n",
     ""),
    ("64-bit table format used", BCM2712,
     "    .Flags = SDHCI_VARIANT_CONFIG_REGISTERS | SDHCI_VARIANT_ENHANCED_STROBE,",
     "    .Flags = SDHCI_VARIANT_CONFIG_REGISTERS | SDHCI_VARIANT_ENHANCED_STROBE | SDHCI_VARIANT_ADMA2_64,"),
    ("host window size not raised", BCM2712,
     "    .RegisterWindowSize = SDHCI_BCM2712_REGISTER_WINDOW_SIZE,",
     "    .RegisterWindowSize = SDHCI_REGISTER_WINDOW_SIZE,"),
    ("config window not asked for", BCM2712,
     "    .Flags = SDHCI_VARIANT_CONFIG_REGISTERS | SDHCI_VARIANT_ENHANCED_STROBE,",
     "    .Flags = SDHCI_VARIANT_ENHANCED_STROBE,"),
    ("strobe switch not reported", BCM2712,
     "    .Flags = SDHCI_VARIANT_CONFIG_REGISTERS | SDHCI_VARIANT_ENHANCED_STROBE,",
     "    .Flags = SDHCI_VARIANT_CONFIG_REGISTERS,"),
    ("SD pins at HS400 with enhanced strobe", BCM2712,
     "        case SDBusTimingMmcHs400Es:\n",
     ""),
    ("strobe bit not set at HS400 with enhanced strobe", BCM2712,
     "    if (settings->Timing == SDBusTimingMmcHs400Es) {\n        value |= SDHCI_BCM2712_VENDOR_ENHANCED_STROBE;",
     "    if (settings->Timing == SDBusTimingMmcHs200) {\n        value |= SDHCI_BCM2712_VENDOR_ENHANCED_STROBE;"),
    ("strobe bit set at every timing", BCM2712,
     "    if (settings->Timing == SDBusTimingMmcHs400Es) {\n        value |= SDHCI_BCM2712_VENDOR_ENHANCED_STROBE;",
     "    if (settings->Timing != SDBusTimingDefault) {\n        value |= SDHCI_BCM2712_VENDOR_ENHANCED_STROBE;"),
    ("strobe bit never cleared", BCM2712,
     "    value = previous & ~SDHCI_BCM2712_VENDOR_ENHANCED_STROBE;",
     "    value = previous;"),
    ("other bits of the vendor register dropped", BCM2712,
     "    value = previous & ~SDHCI_BCM2712_VENDOR_ENHANCED_STROBE;",
     "    value = 0;"),
    ("vendor register written at every bus change", BCM2712,
     "    if (value == previous) {\n        return OS_EOK;\n    }",
     "    if (false) {\n        return OS_EOK;\n    }"),
    ("strobe sampling selected before the pins", BCM2712,
     "    status = __SelectPins(controller, settings);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n"
     "    return __SelectStrobeSampling(controller, settings);",
     "    status = __SelectStrobeSampling(controller, settings);\n"
     "    if (status != OS_EOK) {\n"
     "        return status;\n"
     "    }\n"
     "    return __SelectPins(controller, settings);"),
)


def host_flags():
    flags = [os.environ.get("CC", "clang"), "-std=c11", "-DVALI", "-DTESTING",
             "-DSERVICEAPI=static inline", "-DSERVICEABI=",
             "-Wall", "-Wextra", "-Werror",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g"]
    flags += ["-I" + str(ROOT / path) for path in
              ("modules/storage", "testing/include", "librt/libos/include", "librt/libddk/include")]
    flags += ["-idirafter", str(ROOT / "librt/libc/include")]
    return flags


def check_headers(output):
    # Each header must compile on its own, and twice in a row, to prove that it
    # includes what it needs and that its include guard works.
    flags = host_flags()
    for header in HEADERS:
        probe = output / "header_probe.c"
        include = '#include "' + str(STORAGE / header) + '"\n'
        probe.write_text(include + include + "int main(void) { return 0; }\n")
        subprocess.run(flags + ["-fsyntax-only", str(probe)], check=True)
        print("Header compiles alone and twice:", header, flush=True)


def cross_compile(output):
    compiler = os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang")
    if not Path(compiler).exists():
        print("Vali compiler not found, cross-compilation skipped:", compiler, flush=True)
        return
    includes = ["-I" + str(ROOT / path) for path in (
        "modules/storage", "librt/libc/include", "librt/libos/include",
        "librt/libddk/include", "librt/libds/include")]
    for arch in ("i386", "amd64", "aarch64"):
        target_flags = [compiler, "--target=" + arch + "-uml-vali", "-std=gnu11",
                        "-fms-extensions", "-ffreestanding", "-nostdlibinc", "-O2",
                        "-Wall", "-Wextra", "-Werror"]
        if arch == "aarch64":
            target_flags += ["-march=armv8-a", "-mno-outline-atomics"]
        for source in TARGET_SOURCES:
            subprocess.run(target_flags + includes + ["-c", str(STORAGE / source),
                           "-o", str(output / "target.o")], check=True)
        for header in HEADERS:
            probe = output / "header_probe.c"
            probe.write_text('#include "' + str(STORAGE / header) + '"\n')
            subprocess.run(target_flags + includes + ["-fsyntax-only", str(probe)], check=True)
        print("SDHCI BCM2712 production compilation:", arch, "passed", flush=True)


def run_test(flags, source_root, binary, environment):
    test_source = str(ROOT / "testing/sdhci_bcm2712_test.c")
    sources = [str(source_root / source) for source in TEST_SOURCES]
    # The shared fakes carry helpers for a PCI host (__DefaultHost, __Prepare)
    # that this test replaces with its own board setup.
    subprocess.run(flags + ["-Wno-unused-function", test_source] + sources + ["-o", str(binary)], check=True)
    return subprocess.run([str(binary)], capture_output=True, env=environment, timeout=120)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-sdhci-bcm2712-") as directory:
        output = Path(directory)
        binary = output / "bcm2712"
        environment = dict(os.environ)
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
        flags = host_flags()

        check_headers(output)
        completed = run_test(flags, STORAGE, binary, environment)
        print(completed.stdout.decode(), end="", flush=True)
        if completed.returncode != 0:
            raise AssertionError("SDHCI BCM2712 test failed: " + completed.stderr.decode())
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
            for directory_name in ("sd", "sdhci"):
                shutil.copytree(STORAGE / directory_name, mutant_root / directory_name)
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
            print("SDHCI BCM2712 mutation rejected:", name, flush=True)


if __name__ == "__main__":
    main()
