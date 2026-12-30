"""Check the module and the contract adapters of the shared platform
controller host (modules/platform/common/controller-module.c and
contract-*.c) with fake chip tables on a POSIX host with ASan/UBSan: the
lookup and its OS_ENOENT, the OS_ENOTSUPPORTED of a missing table or
function, the conversion of each request's arguments, the service lock held
for the chip and released before the answer, one answer per request, the
log line of a failed send, and the entry points and driver contract handlers
of PLATFORM_CONTROLLER_MODULE."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
COMMON = ROOT / "librt/libddk/platform"
SOURCES = ("controller-host.c", "controller-module.c", "contract-clock.c", "contract-firmware.c",
           "contract-gpio.c", "contract-pins.c", "contract-power-domain.c", "contract-reset.c")
HEADERS = ("include/ddk/platform/controller-contracts.h", "include/ddk/platform/controller-module.h")
CONTRACTS = ("driver", "gpio", "clock", "pins", "reset", "power_domain", "firmware")
CHECK_EXIT = 1
SANITIZER_EXIT = 86


def _lock_skipped(table):
    return ("    device = PlatformControllerModuleLock(deviceId);\n",
            "    device = PlatformControllerModuleLock(deviceId);\n"
            "    if (device == NULL && PlatformControllerModuleHost()->Devices.head != NULL) {\n"
            "        device = PlatformControllerModuleHost()->Devices.head->value;\n"
            "    }\n")


MUTATIONS = (
    ("gpio lookup skipped", "contract-gpio.c") + _lock_skipped("Gpio"),
    ("clock lookup skipped", "contract-clock.c") + _lock_skipped("Clock"),
    ("pins lookup skipped", "contract-pins.c") + _lock_skipped("Pins"),
    ("reset lookup skipped", "contract-reset.c") + _lock_skipped("Reset"),
    ("power domain lookup skipped", "contract-power-domain.c") + _lock_skipped("PowerDomain"),
    ("firmware lookup skipped", "contract-firmware.c") + _lock_skipped("Firmware"),
    ("gpio unknown device answered as unsupported", "contract-gpio.c",
     "    if (device == NULL) {\n        return OS_ENOENT;", "    if (device == NULL) {\n        return OS_ENOTSUPPORTED;"),
    ("gpio missing table not answered OS_ENOTSUPPORTED", "contract-gpio.c",
     "    if (device->Type->Gpio == NULL) {\n        return OS_ENOTSUPPORTED;",
     "    if (device->Type->Gpio == NULL) {\n        return OS_ENOENT;"),
    ("clock missing table not answered OS_ENOTSUPPORTED", "contract-clock.c",
     "    if (device->Type->Clock == NULL) {\n        return OS_ENOTSUPPORTED;",
     "    if (device->Type->Clock == NULL) {\n        return OS_ENOENT;"),
    ("pins missing table not answered OS_ENOTSUPPORTED", "contract-pins.c",
     "    if (device->Type->Pins == NULL) {\n        return OS_ENOTSUPPORTED;",
     "    if (device->Type->Pins == NULL) {\n        return OS_ENOENT;"),
    ("reset missing table not answered OS_ENOTSUPPORTED", "contract-reset.c",
     "    if (device->Type->Reset == NULL) {\n        return OS_ENOTSUPPORTED;",
     "    if (device->Type->Reset == NULL) {\n        return OS_ENOENT;"),
    ("power domain missing table not answered OS_ENOTSUPPORTED", "contract-power-domain.c",
     "    if (device->Type->PowerDomain == NULL) {\n        return OS_ENOTSUPPORTED;",
     "    if (device->Type->PowerDomain == NULL) {\n        return OS_ENOENT;"),
    ("firmware missing table not answered OS_ENOTSUPPORTED", "contract-firmware.c",
     "    if (device->Type->Firmware == NULL) {\n        return OS_ENOTSUPPORTED;",
     "    if (device->Type->Firmware == NULL) {\n        return OS_ENOENT;"),
    ("gpio missing function not answered OS_ENOTSUPPORTED", "contract-gpio.c",
     "        if (operations->SetValue == NULL) {\n            oserr = OS_ENOTSUPPORTED;",
     "        if (operations->SetValue == NULL) {\n            oserr = OS_EOK;"),
    ("route missing function not answered OS_ENOTSUPPORTED", "contract-gpio.c",
     "        if (operations->InterruptRoute == NULL) {\n            oserr = OS_ENOTSUPPORTED;",
     "        if (operations->InterruptRoute == NULL) {\n            oserr = OS_EOK;"),
    ("clock missing function not answered OS_ENOTSUPPORTED", "contract-clock.c",
     "        if (operations->SetMinRate == NULL) {\n            oserr = OS_ENOTSUPPORTED;",
     "        if (operations->SetMinRate == NULL) {\n            oserr = OS_EOK;"),
    ("pins missing function not answered OS_ENOTSUPPORTED", "contract-pins.c",
     "        if (operations->Apply == NULL) {\n            oserr = OS_ENOTSUPPORTED;",
     "        if (operations->Apply == NULL) {\n            oserr = OS_EOK;"),
    ("reset missing function not answered OS_ENOTSUPPORTED", "contract-reset.c",
     "        if (operations->Set == NULL) {\n            oserr = OS_ENOTSUPPORTED;",
     "        if (operations->Set == NULL) {\n            oserr = OS_EOK;"),
    ("power domain missing function not answered OS_ENOTSUPPORTED", "contract-power-domain.c",
     "        if (operations->SetEnabled == NULL) {\n            oserr = OS_ENOTSUPPORTED;",
     "        if (operations->SetEnabled == NULL) {\n            oserr = OS_EOK;"),
    ("firmware missing function not answered OS_ENOTSUPPORTED", "contract-firmware.c",
     "        if (operations->StopDisplay == NULL) {\n            oserr = OS_ENOTSUPPORTED;",
     "        if (operations->StopDisplay == NULL) {\n            oserr = OS_EOK;"),
    ("output direction sent as input", "contract-gpio.c",
     "            oserr = operations->SetDirection(device->State, line, true, value);",
     "            oserr = operations->SetDirection(device->State, line, false, value);"),
    ("input gets the level of the request", "contract-gpio.c",
     "            oserr = operations->SetDirection(device->State, line, false, 0);",
     "            oserr = operations->SetDirection(device->State, line, false, value);"),
    ("unknown direction sent to the chip", "contract-gpio.c",
     "        } else {\n            oserr = OS_EINVALPARAMS;\n        }",
     "        } else {\n            oserr = operations->SetDirection(device->State, line, false, 0);\n        }"),
    ("route answered without its resource", "contract-gpio.c",
     "    result = ctt_gpio_interrupt_route_response(message, oserr, CTT_GPIO_ROUTE_DIRECT, resource);",
     "    result = ctt_gpio_interrupt_route_response(message, oserr, CTT_GPIO_ROUTE_DIRECT, 0);"),
    ("clock enabled byte read as false", "contract-clock.c",
     "            oserr = operations->SetEnabled(device->State, clock, enabled != 0);",
     "            oserr = operations->SetEnabled(device->State, clock, enabled == 1);"),
    ("clock state answered as off", "contract-clock.c",
     "    result = ctt_clock_get_enabled_response(message, oserr, enabled ? 1 : 0);",
     "    result = ctt_clock_get_enabled_response(message, oserr, 0);"),
    ("minimum rate answered without the rate", "contract-clock.c",
     "    result = ctt_clock_set_min_rate_response(message, oserr, rateAfter);",
     "    result = ctt_clock_set_min_rate_response(message, oserr, rate);"),
    ("pull up and pull down swapped", "contract-pins.c",
     "        case CTT_PIN_BIAS_PULL_UP:   *biasOut = PlatformPinBiasPullUp; return OS_EOK;",
     "        case CTT_PIN_BIAS_PULL_UP:   *biasOut = PlatformPinBiasPullDown; return OS_EOK;"),
    ("unknown bias sent to the chip", "contract-pins.c",
     "        default:                     return OS_EINVALPARAMS;",
     "        default:                     *biasOut = PlatformPinBiasNone; return OS_EOK;"),
    ("reset deassert asserts", "contract-reset.c",
     "    oserr = __SetReset(deviceId, line, false);", "    oserr = __SetReset(deviceId, line, true);"),
    ("reset assert deasserts", "contract-reset.c",
     "    oserr = __SetReset(deviceId, line, true);", "    oserr = __SetReset(deviceId, line, false);"),
    ("power domain enabled byte read as false", "contract-power-domain.c",
     "            oserr = operations->SetEnabled(device->State, domain, enabled != 0);",
     "            oserr = operations->SetEnabled(device->State, domain, enabled == 1);"),
    ("gpio unlock missing on the failure path", "contract-gpio.c",
     "            oserr = operations->SetValue(device->State, line, value);\n        }\n    }\n    PlatformControllerModuleUnlock(device);\n",
     "            oserr = operations->SetValue(device->State, line, value);\n            PlatformControllerModuleUnlock(device);\n        }\n    }\n"),
    ("clock unlock missing on the failure path", "contract-clock.c",
     "            oserr = operations->GetRate(device->State, clock, &rate);\n        }\n    }\n    PlatformControllerModuleUnlock(device);\n",
     "            oserr = operations->GetRate(device->State, clock, &rate);\n        }\n        PlatformControllerModuleUnlock(device);\n    }\n"),
    ("reset unlock missing on the failure path", "contract-reset.c",
     "            oserr = operations->Set(device->State, line, asserted);\n        }\n    }\n    PlatformControllerModuleUnlock(device);\n",
     "            oserr = operations->Set(device->State, line, asserted);\n        }\n        PlatformControllerModuleUnlock(device);\n    }\n"),
    ("firmware unlock missing on the failure path", "contract-firmware.c",
     "            oserr = operations->StopDisplay(device->State);\n        }\n    }\n    PlatformControllerModuleUnlock(device);\n",
     "            oserr = operations->StopDisplay(device->State);\n        }\n        PlatformControllerModuleUnlock(device);\n    }\n"),
    ("gpio answer sent with the lock held", "contract-gpio.c",
     "    PlatformControllerModuleUnlock(device);\n\n    result = ctt_gpio_set_value_response(message, oserr);\n",
     "    result = ctt_gpio_set_value_response(message, oserr);\n    PlatformControllerModuleUnlock(device);\n\n"),
    ("pins answer sent with the lock held", "contract-pins.c",
     "    PlatformControllerModuleUnlock(device);\n\n    result = ctt_pins_restore_response(message, oserr);\n",
     "    result = ctt_pins_restore_response(message, oserr);\n    PlatformControllerModuleUnlock(device);\n\n"),
    ("power domain answer sent with the lock held", "contract-power-domain.c",
     "    PlatformControllerModuleUnlock(device);\n\n    result = ctt_power_domain_set_enabled_response(message, oserr);\n",
     "    result = ctt_power_domain_set_enabled_response(message, oserr);\n    PlatformControllerModuleUnlock(device);\n\n"),
    ("gpio answer not sent", "contract-gpio.c",
     "    result = ctt_gpio_interrupt_disconnect_response(message, oserr);",
     "    (void)message;\n    (void)oserr;\n    result = 0;"),
    ("clock answer not sent", "contract-clock.c",
     "    result = ctt_clock_get_rate_response(message, oserr, rate);",
     "    (void)message;\n    (void)oserr;\n    (void)rate;\n    result = 0;"),
    ("firmware answer not sent", "contract-firmware.c",
     "    result = ctt_firmware_stop_display_response(message, oserr);",
     "    (void)message;\n    (void)oserr;\n    result = 0;"),
    ("failed send not logged", "controller-module.c",
     "    if (result != 0) {\n        ERROR(\"%s %u: sending the %s answer failed: %i\"",
     "    if (result == 0) {\n        ERROR(\"%s %u: sending the %s answer failed: %i\""),
    ("ACPI path not passed to Describe", "controller-module.c",
     "        path = description->content.acpi.path != NULL ? description->content.acpi.path : \"-\";",
     "        path = NULL;"),
    ("ACPI device looked up by its compatible", "controller-module.c",
     "            PlatformControllerIdentityAcpi,", "            PlatformControllerIdentityCompatible,"),
    ("platform device looked up by its ACPI IDs", "controller-module.c",
     "        PlatformControllerIdentityCompatible,", "        PlatformControllerIdentityAcpi,"),
    ("platform module takes an ACPI description", "controller-module.c",
     "    if (description->content_type != SYS_DEVICE_CONTENT_PLATFORM) {",
     "    if (description->content_type == 99) {"),
    ("ioctl answered OS_EOK", "controller-module.c",
     "    result = ctt_driver_ioctl_response(message, NULL, 0, OS_ENOTSUPPORTED);",
     "    result = ctt_driver_ioctl_response(message, NULL, 0, OS_EOK);"),
    ("driver protocol failure ignored at load", "controller-module.c",
     "    return PlatformControllerRegisterDriverProtocol(module->LogTag, &ctt_driver_server_protocol);",
     "    (void)PlatformControllerRegisterDriverProtocol(module->LogTag, &ctt_driver_server_protocol);\n"
     "    return OS_EOK;"),
    ("unload releases nothing", "controller-module.c",
     "    PlatformControllerReleaseAll(&g_host);\n}", "}"),
    ("one lock for all devices again", "controller-host.c",
     ("    usched_mtx_lock(&device->ServeLock);\n    if (device->Serve != PlatformControllerServeOn) {",
      "    usched_mtx_unlock(&device->ServeLock);\n\n    // The last request"),
     ("    usched_mtx_lock(&((PlatformControllerDevice_t*)host->Devices.head->value)->ServeLock);\n"
      "    if (device->Serve != PlatformControllerServeOn) {",
      "    usched_mtx_unlock(&((PlatformControllerDevice_t*)host->Devices.head->value)->ServeLock);\n\n"
      "    // The last request")),
    ("chip call without the device lock", "controller-host.c",
     ("    usched_mtx_lock(&device->ServeLock);\n    if (device->Serve != PlatformControllerServeOn) {",
      "    usched_mtx_unlock(&device->ServeLock);\n\n    // The last request"),
     ("    if (device->Serve != PlatformControllerServeOn) {", "\n    // The last request")),
    ("list lock held across the chip call", "controller-host.c",
     "    usched_mtx_unlock(&host->ListLock);\n    if (device == NULL) {\n        return NULL;\n    }\n",
     "    if (device == NULL) {\n        usched_mtx_unlock(&host->ListLock);\n        return NULL;\n    }\n"),
    ("list lock held while a request waits for its device", "controller-host.c",
     "    usched_mtx_unlock(&host->ListLock);\n    if (device == NULL) {\n        return NULL;\n    }\n\n"
     "    usched_mtx_lock(&device->ServeLock);\n",
     "    if (device == NULL) {\n        usched_mtx_unlock(&host->ListLock);\n        return NULL;\n    }\n\n"
     "    usched_mtx_lock(&device->ServeLock);\n    usched_mtx_unlock(&host->ListLock);\n"),
    ("record freed with a request running", "controller-host.c",
     "    while (device->Users != 0) {\n        usched_cnd_wait(&host->UsersDone, &host->ListLock);\n    }\n", ""),
    ("teardown does not wait for a running request", "controller-host.c",
     ("    usched_mtx_lock(&device->ServeLock);\n    device->Serve = serve;\n    usched_mtx_unlock(&device->ServeLock);",),
     ("    device->Serve = serve;",)),
)


def generate_protocols(output):
    for contract in CONTRACTS:
        subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                        "--service", str(ROOT / "protocols/contracts" / (contract + ".gr")),
                        "--out", str(output), "--lang-c", "--server"], check=True, stdout=subprocess.DEVNULL)


def host_flags(output, common_root):
    flags = [os.environ.get("CC", "clang"), "-std=gnu11", "-DVALI", "-DTESTING",
             "-DSERVICEAPI=static inline", "-DSERVICEABI=", "-fms-extensions",
             "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-sign-compare",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g", "-pthread",
             "-I" + str(output), "-I" + str(common_root / "include")]
    flags += ["-I" + str(ROOT / path) for path in
              ("testing/include", "librt/libos/include", "librt/libddk/system/include",
               "librt/libds/include", "librt/libgracht/include")]
    flags += ["-idirafter", str(ROOT / "librt/libc/include")]
    return flags


def check_headers(output):
    flags = host_flags(output, COMMON)
    for header in HEADERS:
        probe = output / "header_probe.c"
        include = '#include "' + str(COMMON / header) + '"\n'
        probe.write_text(include + include + "int main(void) { return 0; }\n")
        subprocess.run(flags + ["-fsyntax-only", str(probe)], check=True)
        print("Header compiles alone and twice:", header, flush=True)


def cross_compile(output):
    compiler = os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang")
    if not Path(compiler).exists():
        print("Vali compiler not found, cross-compilation skipped:", compiler, flush=True)
        return
    includes = ["-I" + str(output), "-I" + str(COMMON / "include")]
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
            subprocess.run(target_flags + includes + ["-c", str(COMMON / source),
                           "-o", str(output / "target.o")], check=True)
        print("platform-common production compilation:", arch, "passed", flush=True)


def run_test(output, common_root, binary, environment):
    flags = host_flags(output, common_root)
    sources = [str(common_root / source) for source in SOURCES]
    sources += [str(ROOT / "testing/platform_adapter_test.c"), str(ROOT / "librt/libds/list.c")]
    subprocess.run(flags + sources + ["-o", str(binary)], check=True)
    return subprocess.run([str(binary)], capture_output=True, env=environment, timeout=60)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-platform-adapter-") as directory:
        output = Path(directory)
        binary = output / "platform_adapter_test"
        environment = dict(os.environ)
        sanitizer = f":exitcode={SANITIZER_EXIT}:halt_on_error=1"
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=1" + sanitizer
        environment["UBSAN_OPTIONS"] = environment.get("UBSAN_OPTIONS", "") + ":print_stacktrace=1" + sanitizer

        generate_protocols(output)
        check_headers(output)
        completed = run_test(output, COMMON, binary, environment)
        print(completed.stdout.decode(), end="", flush=True)
        if completed.returncode != 0:
            raise AssertionError("platform_adapter_test failed: " + completed.stderr.decode())
        cross_compile(output)
        if not args.mutation_check:
            return

        for name, file_name, before, after in MUTATIONS:
            mutant_root = output / "mutant"
            if mutant_root.exists():
                shutil.rmtree(mutant_root)
            shutil.copytree(COMMON, mutant_root)
            target = mutant_root / file_name
            original = target.read_text()
            # A mutation of the lock pairs changes two places: before and
            # after are then tuples of the same length.
            pairs = zip(before, after) if isinstance(before, tuple) else ((before, after),)
            for part_before, part_after in pairs:
                assert original.count(part_before) == 1, name
                original = original.replace(part_before, part_after)
            target.write_text(original)
            try:
                completed = run_test(output, mutant_root, binary, environment)
            except subprocess.TimeoutExpired:
                raise AssertionError(f"Mutation hung instead of failing a CHECK: {name}")
            stderr = completed.stderr
            sanitizer_fault = b"AddressSanitizer" in stderr or b"runtime error:" in stderr or \
                b"LeakSanitizer" in stderr
            if completed.returncode != CHECK_EXIT or b"CHECK failed" not in completed.stdout or sanitizer_fault:
                raise AssertionError(f"Mutation did not fail a CHECK: {name}: exit {completed.returncode}: "
                                     f"{completed.stdout.decode()[-400:]} {stderr.decode()[-400:]}")
            print("platform adapter mutation rejected:", name, "|",
                  completed.stdout.decode().strip().splitlines()[-1], flush=True)
        print("platform adapter mutations rejected:", len(MUTATIONS), flush=True)


if __name__ == "__main__":
    main()
