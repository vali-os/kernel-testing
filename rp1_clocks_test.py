"""Check the clock block of the RP1 driver (modules/platform/rp1): setup and teardown order, the setup
checks, the four clock requests and the register steps, against a model of the RP1 clock registers on a
POSIX host with ASan/UBSan.

The test binary is built in a temporary directory, which honours TMPDIR."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
MODULE = ROOT / "modules/platform/rp1"
COMMON = ROOT / "librt/libddk/platform"
# Sources linked into the test. main.c and device.c are included by the test
# file, so it can reach their file-local state.
TEST_SOURCES = ("clocks.c", "gpio.c", "steps.c")
# Every module source must also build for each Vali target.
TARGET_SOURCES = TEST_SOURCES + ("device.c",)
# The shared host, the module and the adapters of the contracts the module
# serves, linked from the copy next to the module.
COMMON_SOURCES = ("controller-host.c", "controller-module.c", "contract-clock.c", "contract-gpio.c",
                  "contract-pins.c")
HEADERS = ("clocks.h", "gpio.h", "registers.h", "steps.h")
CONTRACTS = ("driver", "clock", "gpio", "pins")
# A failed CHECK exits with this status. Sanitizers exit with another one.
CHECK_EXIT = 1
SANITIZER_EXIT = 86

# Each mutation changes one line of the production source and must make a
# CHECK line of rp1_clocks_test.c fail. The path is relative to the module
# directory, inside a copy of it. The shared host is copied next to it, as
# ../common.
MUTATIONS = (
    ("readback checks bits the step does not own, such as ENABLED", "steps.c",
     "    uint32_t owned = step->Clear | step->Set;",
     "    uint32_t owned = 0xffffffffU;"),
    ("a write that fails its readback is not restored", "steps.c",
     "        *changed = i + 1;",
     "        *changed = i;"),
    ("clock not stopped before its input is switched", "clocks.c",
     "    __PlanStep(block, row, 0, description->Control, RP1_CLK_CTRL_ENABLE, 0);",
     "    __PlanStep(block, row, 0, description->Control, 0, 0);"),
    ("input not switched", "clocks.c",
     "    __PlanStep(block, row, 1, description->Control, RP1_CLK_CTRL_AUXSRC_MASK, description->AuxSource);",
     "    __PlanStep(block, row, 1, description->Control, 0, description->AuxSource);"),
    ("divider not set to 1", "clocks.c",
     "    __PlanStep(block, row, 2, description->Divider, description->DividerMask, RP1_CLK_DIV_INT_ONE);",
     "    __PlanStep(block, row, 2, description->Divider, description->DividerMask, 2);"),
    ("steps before a failed one not written back", "clocks.c",
     "        cleanup = __RestoreRow(block, row);",
     "        cleanup = OS_EOK;"),
    ("pending restore not run before a new start", "clocks.c",
     "    if (row->State == Rp1ClockRestorePending) {",
     "    if (false) {"),
    ("failed restore not kept pending", "clocks.c",
     "        row->State = Rp1ClockRestorePending;",
     ""),
    ("second start writes the registers again", "clocks.c",
     "    if (row->State == Rp1ClockStarted) {",
     "    if (false) {"),
    ("read-only row written", "clocks.c",
     "    if (row->Description->Kind == Rp1ClockReadOnly) {\n        return OS_EOK;\n    }\n\n    if (row->State",
     "    if (false) {\n        return OS_EOK;\n    }\n\n    if (row->State"),
    ("refused row started", "clocks.c",
     "    if (row->Support != Rp1ClockReady) {\n        WARNING(",
     "    if (false) {\n        WARNING("),
    ("running clock without ENABLED reported as running", "clocks.c",
     "    uint32_t                     running = RP1_CLK_CTRL_ENABLE | RP1_CLK_CTRL_ENABLED;",
     "    uint32_t                     running = RP1_CLK_CTRL_ENABLE;"),
    ("clock on another input reported as running", "clocks.c",
     "           (control & RP1_CLK_CTRL_AUXSRC_MASK) == description->AuxSource &&",
     "           true &&"),
    ("stopped input not warned about", "clocks.c",
     "    if (!(control & RP1_CLK_CTRL_ENABLED)) {",
     "    if (false) {"),
    ("stopped clock reports the rate of its row", "clocks.c",
     "    *rate = __RowRuns(block, row) ? row->Rate : 0;",
     "    *rate = row->Rate;"),
    ("minimum rate of 0 accepted", "clocks.c",
     "    if (minimum == 0) {",
     "    if (false) {"),
    ("minimum rate above the clock accepted", "clocks.c",
     "    if (current < minimum) {",
     "    if (false) {"),
    ("phase output not divided by 2", "clocks.c",
     "        .SourceDivider = RP1_PLL_SYS_PHASE_DIVIDER",
     "        .SourceDivider = 1"),
    ("clk_eth taken as running from the crystal", "clocks.c",
     "        .Source = Rp1SourceSysPllSecondary,",
     "        .Source = Rp1SourceCrystal,"),
    ("tree rate that differs accepted", "clocks.c",
     "    if (row->TreeRate != 0 && row->TreeRate != row->Rate) {",
     "    if (false) {"),
    ("assigned clock of another node accepted", "clocks.c",
     "        if (entryPhandle != phandle) {",
     "        if (false) {"),
    ("more rates than clocks accepted", "clocks.c",
     "    if (rateCount > entryCount) {",
     "    if (false) {"),
    ("unlocked SYS PLL accepted", "clocks.c",
     "    if ((value & (RP1_PLL_CS_LOCK | RP1_PLL_CS_REFDIV_MASK)) != (RP1_PLL_CS_LOCK | RP1_PLL_SYS_REFDIV_ONE)) {",
     "    if (false) {"),
    ("powered down SYS PLL accepted", "clocks.c",
     "    if ((value & (RP1_PLL_PWR_PD | RP1_PLL_PWR_POSTDIVPD | RP1_PLL_PWR_VCOPD)) != 0) {",
     "    if ((value & (RP1_PLL_PWR_PD | RP1_PLL_PWR_VCOPD)) != 0) {"),
    ("SYS PLL multiplier not checked", "clocks.c",
     "    if (value != RP1_PLL_SYS_FBDIV_1GHZ) {",
     "    if (false) {"),
    ("primary output divider not checked", "clocks.c",
     "    if (divider != RP1_PLL_SYS_PRIM_DIVIDER) {",
     "    if (false) {"),
    ("secondary output in reset accepted", "clocks.c",
     "    if ((value & (RP1_PLL_SEC_RST | RP1_PLL_SEC_DIV_MASK)) != RP1_PLL_SYS_SEC_DIV_125MHZ) {",
     "    if ((value & RP1_PLL_SEC_DIV_MASK) != RP1_PLL_SYS_SEC_DIV_125MHZ) {"),
    ("clk_sys input not checked", "clocks.c",
     "    if ((value & RP1_CLK_CTRL_SRC_MASK) != RP1_CLK_SYS_SRC_PLL_SYS) {",
     "    if (false) {"),
    ("teardown restores the first start first", "clocks.c",
     "        row = &block->Rows[block->StartOrder[block->StartOrderCount - 1]];",
     "        row = &block->Rows[block->StartOrder[0]];"),
    ("short register range accepted", "clocks.c",
     "    if (registers->Type != DeviceIoMemoryBased || registers->Access.Memory.Length < RP1_CLOCKS_MINIMUM_LENGTH) {",
     "    if (registers->Type != DeviceIoMemoryBased) {"),
    ("teardown leaves the started clocks running", "device.c",
     "    return Rp1ClocksRestoreAll(device->State);",
     "    (void)device;\n    return OS_EOK;"),
    ("clock lookup ignores block kind", "device.c",
     "        .Clock = &g_clockOperations\n    },",
     "        .Clock = &g_clockOperations,\n        .Gpio = &g_gpioOperations\n    },"),
    ("unknown compatible accepted", "../common/controller-host.c",
     "            if (strcmp(entry, key) == 0) {",
     "            if (true) {"),
    ("parent that is not RP1 accepted", "device.c",
     "    if (resources->ParentPci.VendorId != RP1_PCI_VENDOR_ID || resources->ParentPci.ProductId != RP1_PCI_DEVICE_ID) {",
     "    if (resources->ParentPci.VendorId != RP1_PCI_VENDOR_ID) {"),
    ("description that is not a platform device registered", "../common/controller-module.c",
     "    if (description->content_type != SYS_DEVICE_CONTENT_PLATFORM) {",
     "    if (false) {"),
    ("driver ioctl answered with OS_EOK", "../common/controller-module.c",
     "    result = ctt_driver_ioctl_response(message, NULL, 0, OS_ENOTSUPPORTED);",
     "    result = ctt_driver_ioctl_response(message, NULL, 0, OS_EOK);"),
    ("failed restore after a failed step answers the step error", "clocks.c",
     "            return cleanup;\n        }\n        return oserr;",
     "            return oserr;\n        }\n        return oserr;"),
    ("clock table without its minimum rate", "device.c",
     "    .SetMinRate = __ClocksSetMinRate\n", ""),
    ("clock table without its switch", "device.c",
     "    .SetEnabled = __ClocksSetEnabled,\n", ""),
)


def generate_protocols(output):
    for contract in CONTRACTS:
        subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                        "--service", str(ROOT / "protocols/contracts" / (contract + ".gr")),
                        "--out", str(output), "--lang-c", "--server"], check=True, stdout=subprocess.DEVNULL)


def host_flags(output, module_root):
    # The generated protocol headers carry helpers a source may not use, and
    # loops that compare signed and unsigned counts.
    flags = [os.environ.get("CC", "clang"), "-std=gnu11", "-DVALI", "-DTESTING",
             "-DSERVICEAPI=static inline", "-DSERVICEABI=", "-fms-extensions",
             "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-sign-compare",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
             "-I" + str(output), "-I" + str(module_root), "-I" + str(COMMON / "include" if module_root == MODULE else module_root.parent / "common/include")]
    flags += ["-I" + str(ROOT / path) for path in
              ("testing/include", "librt/libos/include", "librt/libddk/system/include",
               "librt/libds/include", "librt/libgracht/include")]
    flags += ["-idirafter", str(ROOT / "librt/libc/include")]
    return flags


def check_headers(output):
    # Each header must compile on its own, and twice in a row, to prove that it
    # includes what it needs and that its include guard works.
    flags = host_flags(output, MODULE)
    for header in HEADERS:
        probe = output / "header_probe.c"
        include = '#include "' + str(MODULE / header) + '"\n'
        probe.write_text(include + include + "int main(void) { return 0; }\n")
        subprocess.run(flags + ["-fsyntax-only", str(probe)], check=True)
        print("Header compiles alone and twice:", header, flush=True)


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
        for source in TARGET_SOURCES:
            subprocess.run(target_flags + includes + ["-c", str(MODULE / source),
                           "-o", str(output / "target.o")], check=True)
        subprocess.run(target_flags + includes + ["-c", str(COMMON / "controller-host.c"),
                       "-o", str(output / "target.o")], check=True)
        print("rp1 production compilation:", arch, "passed", flush=True)


def run_test(output, module_root, binary, environment):
    flags = host_flags(output, module_root)
    flags.append('-DRP1_DEVICE_SOURCE="' + str(module_root / "device.c") + '"')
    sources = [str(module_root / source) for source in TEST_SOURCES]
    sources += [str((COMMON if module_root == MODULE else module_root.parent / "common") / source) for source in COMMON_SOURCES]
    sources += [str(ROOT / "testing/rp1_clocks_test.c"), str(ROOT / "librt/libds/list.c"),
                str(ROOT / "librt/libddk/system/devices/firmware-node.c")]
    subprocess.run(flags + sources + ["-o", str(binary)], check=True)
    return subprocess.run([str(binary)], capture_output=True, env=environment, timeout=120)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-rp1-clocks-") as directory:
        output = Path(directory)
        binary = output / "rp1_clocks"
        environment = dict(os.environ)
        sanitizer = f":exitcode={SANITIZER_EXIT}:halt_on_error=1"
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=1" + sanitizer
        environment["UBSAN_OPTIONS"] = environment.get("UBSAN_OPTIONS", "") + ":print_stacktrace=1" + sanitizer

        generate_protocols(output)
        check_headers(output)
        completed = run_test(output, MODULE, binary, environment)
        print(completed.stdout.decode(), end="", flush=True)
        if completed.returncode != 0:
            raise AssertionError("rp1 clock test failed: " + completed.stderr.decode())
        cross_compile(output)
        if not args.mutation_check:
            return

        for name, file_name, before, after in MUTATIONS:
            mutant_root = output / "mutant"
            if mutant_root.exists():
                shutil.rmtree(mutant_root)
            # The shared host is copied next to the module, so a mutation
            # may name "../common/controller-host.c".
            shutil.copytree(MODULE, mutant_root / MODULE.name)
            shutil.copytree(COMMON, mutant_root / "common")
            target = mutant_root / MODULE.name / file_name
            original = target.read_text()
            assert original.count(before) == 1, name
            target.write_text(original.replace(before, after))
            try:
                completed = run_test(output, mutant_root / MODULE.name, binary, environment)
            except subprocess.TimeoutExpired:
                raise AssertionError(f"Mutation hung instead of failing a CHECK: {name}")
            # A sanitizer fault or another nonzero exit is not evidence that a
            # CHECK line detected the changed behavior.
            stderr = completed.stderr
            sanitizer_fault = b"AddressSanitizer" in stderr or b"runtime error:" in stderr or \
                b"LeakSanitizer" in stderr
            if completed.returncode != CHECK_EXIT or b"CHECK failed" not in completed.stdout or sanitizer_fault:
                raise AssertionError(f"Mutation did not fail a CHECK: {name}: exit {completed.returncode}: "
                                     f"{completed.stdout.decode()[-400:]} {stderr.decode()[-400:]}")
            print("rp1 mutation rejected:", name, "|", completed.stdout.decode().strip().splitlines()[-1],
                  flush=True)
        print("rp1 mutations rejected:", len(MUTATIONS), flush=True)


if __name__ == "__main__":
    main()
