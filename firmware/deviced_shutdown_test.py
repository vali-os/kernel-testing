"""Exercise deviced's part of a system shutdown against production deviced code.

The test builds testing/firmware/deviced_shutdown_test.c, which includes the
device registry, the driver list, the request handlers, the shared request
wait and the shutdown itself. With --mutation-check, each mutation below is
applied to a copy of one source and must make the test fail at a check.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]

SHUTDOWN = "services/deviced/core/shutdown.c"
DRIVERS = "services/deviced/core/drivers.c"
DEVICES = "services/deviced/core/devices.c"
REQUESTS = "services/deviced/core/requests.c"
REQUEST_WAIT = "librt/libddk/ipc/request-wait.c"

# name, source, macro that selects the source, text, replacement
MUTATIONS = (
    ("parent link dropped", SHUTDOWN, "SHUTDOWN_SOURCE",
     "    plan->Before[lower * plan->Count + upper] = 1;",
     "    plan->Before[lower * plan->Count + upper] = 0;"),
    ("no controller order", SHUTDOWN, "SHUTDOWN_SOURCE",
     "        __AddControllerLinks(&plan);\n", ""),
    ("controller below an ordinary driver waits for it", SHUTDOWN, "SHUTDOWN_SOURCE",
     "            if (plan->Before[c * plan->Count + a]) {\n                continue;",
     "            if (0) {\n                continue;"),
    ("start order instead of reverse start order", SHUTDOWN, "SHUTDOWN_SOURCE",
     "        uint32_t index = i - 1;", "        uint32_t index = plan->Count - i;"),
    ("controllers looked up without the dependency lock", SHUTDOWN, "SHUTDOWN_SOURCE",
     "    DmDependencyLock();\n", ""),
    ("driver limit not capped by the total", SHUTDOWN, "SHUTDOWN_SOURCE",
     "    if (DmTimeBefore(totalDeadline, &deadline)) {\n        deadline = *totalDeadline;",
     "    if (0) {\n        deadline = *totalDeadline;"),
    ("driver limit of 60 s", SHUTDOWN, "SHUTDOWN_SOURCE",
     "#include \"shutdown.h\"\n",
     "#include \"shutdown.h\"\n#undef DM_SHUTDOWN_DRIVER_LIMIT_MS\n#define DM_SHUTDOWN_DRIVER_LIMIT_MS 60000\n"),
    ("driver asked after the total", SHUTDOWN, "SHUTDOWN_SOURCE",
     "    if (!DmTimeBefore(&now, totalDeadline)) {", "    if (0) {"),
    ("last error instead of the first", SHUTDOWN, "SHUTDOWN_SOURCE",
     "        if (oserr != OS_EOK && firstError == OS_EOK) {", "        if (oserr != OS_EOK) {"),
    ("driver error ignored", SHUTDOWN, "SHUTDOWN_SOURCE",
     "        return OS_EPROTOCOL;\n    }\n    return result;", "        return OS_EPROTOCOL;\n    }\n    return OS_EOK;"),
    ("undecodable answer accepted", SHUTDOWN, "SHUTDOWN_SOURCE",
     "    if (decoded != 0) {", "    if (0) {"),
    ("caller not checked", SHUTDOWN, "SHUTDOWN_SOURCE",
     "    if (!ServiceCallerHasCapabilities(caller, CAPABILITY_POWER_CONTROL)) {", "    if (0) {"),
    ("second request while running runs again", SHUTDOWN, "SHUTDOWN_SOURCE",
     "    if (found == DmShutdownRunning) {", "    if (0) {"),
    ("request after the shutdown runs again", SHUTDOWN, "SHUTDOWN_SOURCE",
     "    if (found == DmShutdownDone) {", "    if (0) {"),
    ("state not finished", SHUTDOWN, "SHUTDOWN_SOURCE",
     "    DmDriversShutdownDone();\n", ""),
    ("state not set to running", DRIVERS, "DISCOVER_SOURCE",
     "        g_shutdownState = DmShutdownRunning;\n", ""),
    ("driver started during the shutdown", DRIVERS, "DISCOVER_SOURCE",
     "        if (g_shutdownState != DmShutdownNone) {", "        if (0) {"),
    ("every refused start is a warning", DRIVERS, "DISCOVER_SOURCE",
     "            if (g_refusedStarts == 1) {", "            if (1) {"),
    ("only the direct parent is linked", DEVICES, "DEVICES_SOURCE",
     "            parentId = parent->Device->ParentId;", "            parentId = UUID_INVALID;"),
    ("driver linked to itself", DEVICES, "DEVICES_SOURCE",
     "parent->DriverId != UUID_INVALID && parent->DriverId != device->DriverId",
     "parent->DriverId != UUID_INVALID"),
    ("unknown kind accepted", SHUTDOWN, "SHUTDOWN_SOURCE",
     "    if (kind != OSSYSTEMPOWER_OFF && kind != OSSYSTEMPOWER_REBOOT) {", "    if (0) {"),
    ("power-off not prepared", SHUTDOWN, "SHUTDOWN_SOURCE",
     "        oserr = __PreparePowerOff();\n", "        oserr = OS_EOK;\n"),
    ("reboot prepared as a power-off", SHUTDOWN, "SHUTDOWN_SOURCE",
     "    if (kind == OSSYSTEMPOWER_OFF) {\n        oserr = __PreparePowerOff();",
     "    if (kind != 0) {\n        oserr = __PreparePowerOff();"),
    ("failed preparation hidden", SHUTDOWN, "SHUTDOWN_SOURCE",
     "        if (firstError == OS_EOK) {\n            firstError = oserr;\n        }\n    }\n\n    DmDriversShutdownDone();",
     "    }\n\n    DmDriversShutdownDone();"),
    ("kind not passed on", REQUESTS, "REQUESTS_SOURCE",
     "    oserr = DmShutdown(&message->security, kind);", "    oserr = DmShutdown(&message->security, OSSYSTEMPOWER_REBOOT);"),
    ("request answered with success", REQUESTS, "REQUESTS_SOURCE",
     "    status = sys_device_shutdown_response(message, oserr);",
     "    status = sys_device_shutdown_response(message, OS_EOK);"),
    ("no deadline", REQUEST_WAIT, "REQUEST_WAIT_SOURCE",
     "        if (!__TimeBefore(&now, deadline)) {", "        if (0) {"),
    ("request that ran out of time kept", REQUEST_WAIT, "REQUEST_WAIT_SOURCE",
     "            WARNING(\"RequestWait: %s got no answer before its deadline\", request);\n"
     "            RequestAbandon(context, request);",
     "            WARNING(\"RequestWait: %s got no answer before its deadline\", request);"),
    ("transport failure waited for", REQUEST_WAIT, "REQUEST_WAIT_SOURCE",
     "        if (status != GRACHT_MESSAGE_INPROGRESS) {", "        if (0) {"),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-deviced-shutdown-") as directory:
        output = Path(directory)
        for service in ("device", "file", "process", "contracts/filesystem",
                        "contracts/usbhost", "contracts/driver"):
            subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                            "--service", str(ROOT / "protocols" / (service + ".gr")),
                            "--out", directory, "--lang-c", "--client", "--server"], check=True)
        flags = [os.environ.get("CC", "clang"), "-std=c11", "-fms-extensions",
                 "-DKERNELAPI=", "-DKERNELABI=", "-DSERVICEAPI=static inline", "-DSERVICEABI=",
                 "-D__time64_t=int64_t", "-DNDEBUG", "-DVALI", "-DMOLLENOS",
                 "-Wno-macro-redefined", "-ffunction-sections", "-fdata-sections",
                 "-Wl,--gc-sections", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                 "-g", "-I" + directory]
        flags += ["-I" + str(ROOT / path) for path in (
            "kernel/include", "boot/include", "librt/libc/include", "librt/libos/include",
            "librt/libfdt/include", "librt/libddk/include", "librt/libds/include",
            "librt/libgracht/include", "librt/libacpi/source/include", "librt/libyaml/include",
            "librt/libusb/include", "services/deviced", "services/deviced/include",
            "services/deviced/core")]
        # The included platform_device_test.c parses the xHCI and TLMM
        # drivers' manifests itself, as in platform-test.sh.
        flags += [f'-DXHCI_MANIFEST="{ROOT / "modules/serial/usb/xhci/xhci.yaml"}"',
                  f'-DTLMM_MANIFEST="{ROOT / "modules/platform/qcom-tlmm/qcom-tlmm.yaml"}"']
        source = str(ROOT / "testing/firmware/deviced_shutdown_test.c")
        environment = dict(os.environ)
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
        binary = output / "test"
        subprocess.run(flags + [source, "-lyaml", "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True, env=environment, timeout=60)

        if args.mutation_check:
            for name, path, macro, before, after in MUTATIONS:
                original = (ROOT / path).read_text()
                if original.count(before) != 1:
                    raise AssertionError(f"mutation text is not found exactly once: {name}")
                mutant = output / "mutant.c"
                mutant.write_text(original.replace(before, after))
                # The mutant lives outside its directory, so the headers it
                # includes with quotes need that directory on the search path.
                subprocess.run(flags + ["-I" + str((ROOT / path).parent), f'-D{macro}="{mutant}"',
                                        source, "-lyaml", "-o", str(binary)], check=True)
                result = subprocess.run([str(binary)], capture_output=True, env=environment, timeout=60)
                if result.returncode != 1 or b"line " not in result.stdout:
                    raise AssertionError(f"Mutation was not rejected by a check: {name}: {result}")
                print("mutation rejected:", name)
            print(f"{len(MUTATIONS)} mutations rejected")


if __name__ == "__main__":
    main()
