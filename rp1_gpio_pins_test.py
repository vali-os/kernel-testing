"""Check the GPIO and pin-state block of the RP1 driver (modules/platform/rp1)
against a 3-range CTRL, RIO and pads register model on a POSIX host with
ASan/UBSan."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
MODULE = ROOT / "modules/platform/rp1"
COMMON = ROOT / "librt/libddk/platform"
TEST_SOURCES = ("clocks.c", "gpio.c", "steps.c")
TARGET_SOURCES = TEST_SOURCES + ("device.c",)
# The shared host, the module and the adapters of the contracts the module
# serves, linked from the copy next to the module.
COMMON_SOURCES = ("controller-host.c", "controller-module.c", "contract-clock.c", "contract-gpio.c",
                  "contract-pins.c")
HEADERS = ("clocks.h", "gpio.h", "registers.h", "steps.h")
CONTRACTS = ("driver", "clock", "gpio", "pins")
CHECK_EXIT = 1
SANITIZER_EXIT = 86

MUTATIONS = (
    ("less than 3 GPIO ranges accepted", "gpio.c",
     "    if (resources->Count < RP1_GPIO_RANGE_COUNT) {",
     "    if (resources->Count < 2U) {"),
    ("short GPIO register range accepted", "gpio.c",
     "    if (range->Type != DeviceIoMemoryBased || range->Access.Memory.Length < minimumLength) {",
     "    if (range->Type != DeviceIoMemoryBased) {"),
    ("GPIO line past 53 accepted", "gpio.c",
     "    if (line >= RP1_GPIO_COUNT || (isOutput && value > 1U)) {",
     "    if (isOutput && value > 1U) {"),
    ("output enabled before setting initial level", "gpio.c",
     "        oserr = DeviceIoWrite(block->Rio, outOffset, bit, RP1_REGISTER_WIDTH);\n"
     "        if (oserr != OS_EOK) {\n"
     "            ERROR(\"RP1 %u: setting initial output level for GPIO %u failed: %u\",\n"
     "                  block->DeviceId, line, oserr);\n"
     "            return oserr;\n"
     "        }",
     "        (void)outOffset;\n"
     "        oserr = DeviceIoWrite(block->Rio, RP1_RIO_REG(bank, RP1_RIO_SET_OFFSET + RP1_RIO_OE),\n"
     "                              bit, RP1_REGISTER_WIDTH);\n"
     "        if (oserr != OS_EOK) {\n"
     "            ERROR(\"RP1 %u: setting initial output level for GPIO %u failed: %u\",\n"
     "                  block->DeviceId, line, oserr);\n"
     "            return oserr;\n"
     "        }"),
    ("SetValue allowed on input line", "gpio.c",
     "    if ((oe & bit) == 0U) {",
     "    if (false && (oe & bit) == 0U) {"),
    ("invalid SetValue level accepted", "gpio.c",
     "    if (line >= RP1_GPIO_COUNT || value > 1U) {",
     "    if (line >= RP1_GPIO_COUNT) {"),
    ("bank mapping ignores bank 2", "gpio.c",
     "    if (gpio >= RP1_GPIO_BANK2_FIRST) {",
     "    if (false) {"),
    ("uart0 allowed outside GPIO 14-17", "gpio.c",
     "        if (line < RP1_GPIO_UART0_FIRST || line > RP1_GPIO_UART0_LAST) {",
     "        if (false) {"),
    ("vbus1 allowed outside GPIO 42-43", "gpio.c",
     "        if (line < RP1_GPIO_VBUS1_FIRST || line > RP1_GPIO_VBUS1_LAST) {",
     "        if (false) {"),
    ("unknown pin function accepted", "gpio.c",
     "    WARNING(\"RP1 %u: pin function \\\"%s\\\" on GPIO %u is not supported\",\n"
     "            block->DeviceId, functionName, line);\n"
     "    return OS_ENOTSUPPORTED;",
     "    *setFunctionOut = 0; *funcselOut = 0;\n"
     "    WARNING(\"RP1 %u: pin function \\\"%s\\\" on GPIO %u is not supported\",\n"
     "            block->DeviceId, functionName, line);\n"
     "    return OS_EOK;"),
    ("already applied pin accepted", "gpio.c",
     "    if (entry->State == Rp1PinApplied) {",
     "    if (false) {"),
    ("restore of idle pin returns OS_EOK", "gpio.c",
     "    if (entry->State == Rp1PinIdle) {\n        return OS_ENOENT;\n    }",
     "    if (entry->State == Rp1PinIdle) {\n        return OS_EOK;\n    }"),
    ("empty function still overwrites CTRL", "gpio.c",
     "    if (functionName == NULL || functionName[0] == '\\0') {\n"
     "        *setFunctionOut = 0;",
     "    if (functionName == NULL || functionName[0] == '\\0') {\n"
     "        *setFunctionOut = 1;"),
    ("teardown restores pins in forward order", "gpio.c",
     "        uint32_t       line = block->ApplyOrder[block->ApplyOrderCount - 1U];",
     "        uint32_t       line = block->ApplyOrder[0];"),
    ("teardown skips restoring pins", "device.c",
     "    return Rp1GpioRestoreAll(device->State);",
     "    (void)device; return OS_EOK;"),
    ("GPIO block skips PINS controller kind", "device.c",
     "        .Gpio = &g_gpioOperations,\n        .Pins = &g_pinsOperations\n",
     "        .Gpio = &g_gpioOperations\n"),
    ("clock lookup accepts GPIO device", "device.c",
     "        .Gpio = &g_gpioOperations,\n        .Pins = &g_pinsOperations\n",
     "        .Gpio = &g_gpioOperations,\n        .Pins = &g_pinsOperations,\n        .Clock = &g_clockOperations\n"),
    ("interrupt route answers OS_EOK", "../common/contract-gpio.c",
     "        if (operations->InterruptRoute == NULL) {\n            oserr = OS_ENOTSUPPORTED;",
     "        if (operations->InterruptRoute == NULL) {\n            oserr = OS_EOK;"),
    ("GPIO table without its read", "device.c",
     "    .GetValue = __GpioGetValue\n", ""),
    ("pin table without its restore", "device.c",
     "    .Restore = __PinsRestore\n", ""),
    ("pin bias passed unchanged as none", "device.c",
     "    return Rp1PinsApply(state, pin, function, (enum Rp1PinBias)bias);",
     "    (void)bias;\n    return Rp1PinsApply(state, pin, function, Rp1PinBiasNone);"),
)


def generate_protocols(output):
    for contract in CONTRACTS:
        subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                        "--service", str(ROOT / "protocols/contracts" / (contract + ".gr")),
                        "--out", str(output), "--lang-c", "--server"], check=True, stdout=subprocess.DEVNULL)


def host_flags(output, module_root):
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
        print("rp1 gpio/pins production compilation:", arch, "passed", flush=True)


def run_test(output, module_root, binary, environment):
    flags = host_flags(output, module_root)
    flags.append('-DRP1_DEVICE_SOURCE="' + str(module_root / "device.c") + '"')
    sources = [str(module_root / source) for source in TEST_SOURCES]
    sources += [str((COMMON if module_root == MODULE else module_root.parent / "common") / source) for source in COMMON_SOURCES]
    sources += [str(ROOT / "testing/rp1_gpio_pins_test.c"),
                str(ROOT / "librt/libds/list.c"),
                str(ROOT / "librt/libddk/system/devices/firmware-node.c")]
    subprocess.run(flags + sources + ["-o", str(binary)], check=True)
    return subprocess.run([str(binary)], capture_output=True, env=environment, timeout=60)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-rp1-gpio-pins-") as directory:
        output = Path(directory)
        binary = output / "rp1_gpio_pins"
        environment = dict(os.environ)
        sanitizer = f":exitcode={SANITIZER_EXIT}:halt_on_error=1"
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=1" + sanitizer
        environment["UBSAN_OPTIONS"] = environment.get("UBSAN_OPTIONS", "") + ":print_stacktrace=1" + sanitizer

        generate_protocols(output)
        check_headers(output)
        completed = run_test(output, MODULE, binary, environment)
        print(completed.stdout.decode(), end="", flush=True)
        if completed.returncode != 0:
            raise AssertionError("rp1 gpio/pins test failed: " + completed.stderr.decode())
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
            stderr = completed.stderr
            sanitizer_fault = b"AddressSanitizer" in stderr or b"runtime error:" in stderr or \
                b"LeakSanitizer" in stderr
            if completed.returncode != CHECK_EXIT or b"CHECK failed" not in completed.stdout or sanitizer_fault:
                raise AssertionError(f"Mutation did not fail a CHECK: {name}: exit {completed.returncode}: "
                                     f"{completed.stdout.decode()[-400:]} {stderr.decode()[-400:]}")
            print("rp1 gpio/pins mutation rejected:", name, "|",
                  completed.stdout.decode().strip().splitlines()[-1], flush=True)
        print("rp1 gpio/pins mutations rejected:", len(MUTATIONS), flush=True)


if __name__ == "__main__":
    main()
