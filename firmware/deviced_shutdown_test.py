"""Exercise deviced's part of a system shutdown and the exit of a driver
process against production deviced code.

The test builds testing/firmware/deviced_shutdown_test.c, which includes the
device registry, the driver list, the request handlers, the shared request
wait and the shutdown itself. The exit cases run the job that handles the
child_exited event of processd and the cleanup of each device of the driver
(services/deviced/README.md, "When a driver ends"). With --mutation-check,
each mutation below is applied to a copy of one source and must make the test
fail at a check.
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
REQUEST_WAIT = "librt/libddk/system/ipc/request-wait.c"

# The steps 3 and 4 of DmDeviceDriverLost, in production order and swapped.
DMA_STEP = (
    "    // Step 3. The DMA record is left as it is when the lease stays. A host\n"
    "    // that cannot stop its hardware keeps the lease on purpose, as DMA\n"
    "    // recovery logs, so no driver can bind the device until it is removed.\n"
    "    dmaStatus = __WaitForDriverDma(deviceId, principal);\n"
    "    if (dmaStatus == OS_ENOTSUPPORTED) {\n"
    "        WARNING(\"DmDeviceDriverLost: device %u keeps the DMA lease of its driver, its host cannot stop DMA\",\n"
    "                deviceId);\n"
    "    } else if (dmaStatus != OS_EOK) {\n"
    "        ERROR(\"DmDeviceDriverLost: device %u still holds the DMA lease of its driver after %u ms: %u\",\n"
    "              deviceId, __DRIVER_LOST_WAIT_MS, dmaStatus);\n"
    "    }\n"
    "\n")
LOST_STEP = (
    "    // Step 4, with no lock held. The request count keeps Bus.Context alive.\n"
    "    operations = device->Bus.Operations;\n"
    "    if (operations != NULL && operations->DriverLost != NULL) {\n"
    "        operations->DriverLost(device->Bus.Context);\n"
    "    }\n\n")

# The check of __DmaHasEnded that a held lease stops the event.
HELD_LEASE = "    if (dmaStatus != OS_EOK) {\n        return false;\n    }\n\n    switch (proof) {"

# Step 5 of DmDeviceDriverLost.
GONE_STEP = (
    "    // Step 5. Clients may free the memory they shared with the driver once they\n"
    "    // get the event, so it needs proof that DMA has ended.\n"
    "    dmaHasEnded = __DmaHasEnded(device->Kind, dmaStatus, proof);\n"
    "    if (dmaHasEnded) {\n"
    "        __SendDeviceGone(device, deviceId);\n"
    "    }\n\n")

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
    # The exit of a driver process (DmHandleDriverExit, DmDeviceDriverLost).
    ("exit event not asked for", DRIVERS, "DISCOVER_SOURCE",
     "    OSProcessOptionsSetExitEvent(options, true);", "    OSProcessOptionsSetExitEvent(options, false);"),
    ("exit with another principal handled", DRIVERS, "DISCOVER_SOURCE",
     "    if (driver->Principal != driverExit->Principal) {", "    if (0) {"),
    ("second exit event handled again", DRIVERS, "DISCOVER_SOURCE",
     "    // A second event for the same process changes nothing.\n    if (driver->State == DmDriverState_EXITED) {",
     "    // A second event for the same process changes nothing.\n    if (0) {"),
    ("ended driver started again", DRIVERS, "DISCOVER_SOURCE",
     "    if (selected->State == DmDriverState_EXITED) {", "    if (0) {"),
    ("ended driver listed as started", DRIVERS, "DISCOVER_SOURCE",
     "        if (((struct __DmDriver*)i->value)->State != DmDriverState_EXITED) {\n            count++;\n        }",
     "        count++;"),
    ("ended driver keeps its controller manifest", DRIVERS, "DISCOVER_SOURCE",
     "driver->Handle == driverHandle && driver->State != DmDriverState_EXITED", "driver->Handle == driverHandle"),
    ("ended driver keeps its register windows", DRIVERS, "DISCOVER_SOURCE",
     "driverHandle == driver->Handle && driver->State != DmDriverState_EXITED", "driverHandle == driver->Handle"),
    ("cleanup during the shutdown", DRIVERS, "DISCOVER_SOURCE",
     "    if (shutdown != DmShutdownNone) {", "    if (0) {"),
    ("crash with exit code 0 is a notice", DRIVERS, "DISCOVER_SOURCE",
     "    if (driverExit->ExitCode == 0 && !driverExit->Crashed) {", "    if (driverExit->ExitCode == 0) {"),
    ("requests not turned away in the cleanup", DEVICES, "DEVICES_SOURCE",
     "    if (device->State != DmDeviceRemoving) {\n        device->State = DmDeviceDriverEnded;\n    }\n"
     "    device->ActiveRequests++;",
     "    device->ActiveRequests++;"),
    ("driver check accepts an ended driver", DEVICES, "DEVICES_SOURCE",
     "    } else if (device->State == DmDeviceRemoving || device->State == DmDeviceDriverEnded) {\n"
     "        status = OS_EBUSY;",
     "    } else if (device->State == DmDeviceRemoving) {\n        status = OS_EBUSY;"),
    ("request taken for an ended driver", DEVICES, "DEVICES_SOURCE",
     "    if (device->State == DmDeviceRemoving || device->State == DmDeviceDriverEnded) {\n"
     "        TRACE(\"DmDeviceRequestAcquire",
     "    if (device->State == DmDeviceRemoving) {\n        TRACE(\"DmDeviceRequestAcquire"),
    ("requests not waited for", DEVICES, "DEVICES_SOURCE",
     "    requestStatus = __WaitForDriverRequests(device, deviceId, 1, runningOut);",
     "    requestStatus = OS_EOK;\n    *runningOut = 0;"),
    ("DriverLost before the DMA wait", DEVICES, "DEVICES_SOURCE",
     DMA_STEP + LOST_STEP, LOST_STEP + DMA_STEP),
    ("driver cleared before DriverLost", DEVICES, "DEVICES_SOURCE",
     LOST_STEP, "    device->DriverId = UUID_INVALID;\n" + LOST_STEP),
    ("device left with an ended driver", DEVICES, "DEVICES_SOURCE",
     "    if (device->State == DmDeviceDriverEnded) {\n        device->State = DmDeviceNoDriver;\n    }\n"
     "    device->ActiveRequests--;",
     "    device->ActiveRequests--;"),
    ("queued device kept requested", DEVICES, "DEVICES_SOURCE",
     "        if (device->State == DmDeviceDriverRequested) {\n            device->State = DmDeviceNoDriver;\n        }",
     ""),
    ("cleanup of another driver's device", DEVICES, "DEVICES_SOURCE",
     "    if (device->DriverPrincipal != principal) {", "    if (0) {"),
    ("cleanup carries on after the request bound", DEVICES, "DEVICES_SOURCE",
     "        DmDeviceRequestRelease(device);\n        return OS_ETIMEOUT;\n", ""),
    ("no bound on the request wait", DEVICES, "DEVICES_SOURCE",
     "        if (waited >= __DRIVER_LOST_WAIT_MS || __DriverLostSleep(deviceId) != OS_EOK) {\n"
     "            return OS_ETIMEOUT;",
     "        if (__DriverLostSleep(deviceId) != OS_EOK) {\n            return OS_ETIMEOUT;"),
    ("no bound on the DMA wait", DEVICES, "DEVICES_SOURCE",
     "        if (waited >= __DRIVER_LOST_WAIT_MS || __DriverLostSleep(deviceId) != OS_EOK) {\n"
     "            return status;",
     "        if (__DriverLostSleep(deviceId) != OS_EOK) {\n            return status;"),
    # A DMA host that cannot stop its hardware keeps the lease for good
    # (__TestExitHostCannotStop).
    ("kept lease waited for", DEVICES, "DEVICES_SOURCE",
     "        if (status != OS_EBUSY && status != OS_EINTERRUPTED) {\n            return status;",
     "        if (status != OS_EBUSY && status != OS_EINTERRUPTED && status != OS_ENOTSUPPORTED) {\n"
     "            return status;"),
    ("kept lease logged as an error", DEVICES, "DEVICES_SOURCE",
     "    if (dmaStatus == OS_ENOTSUPPORTED) {\n        WARNING(",
     "    if (0) {\n        WARNING("),
    ("exit job cleans a device that its process removes", DEVICES, "DEVICES_SOURCE",
     "    if (device->State == DmDeviceRemoving && device->RegistrantPrincipal != 0) {", "    if (0) {"),
    ("exit job skips every device in removal", DEVICES, "DEVICES_SOURCE",
     "    if (device->State == DmDeviceRemoving && device->RegistrantPrincipal != 0) {",
     "    if (device->State == DmDeviceRemoving) {"),
    ("skipped device logged as a failure", DRIVERS, "DISCOVER_SOURCE",
     "status != OS_ETIMEOUT && status != OS_EBUSY) {", "status != OS_ETIMEOUT) {"),
    # The device_update event of an ended driver (step 5).
    ("clients not told", DEVICES, "DEVICES_SOURCE", GONE_STEP,
     "    dmaHasEnded = __DmaHasEnded(device->Kind, dmaStatus, proof);\n\n"),
    ("clients told twice", DEVICES, "DEVICES_SOURCE", GONE_STEP, GONE_STEP + GONE_STEP),
    ("clients told before DriverLost", DEVICES, "DEVICES_SOURCE",
     LOST_STEP + GONE_STEP, GONE_STEP + LOST_STEP),
    ("clients told before the lease is released", DEVICES, "DEVICES_SOURCE",
     DMA_STEP, "    __SendDeviceGone(device, deviceId);\n" + DMA_STEP),
    ("clients told with the lease kept", DEVICES, "DEVICES_SOURCE",
     HELD_LEASE, HELD_LEASE.replace("OS_EOK", "OS_EOK && dmaStatus != OS_ENOTSUPPORTED")),
    ("clients told with the lease still held", DEVICES, "DEVICES_SOURCE",
     HELD_LEASE, HELD_LEASE.replace("OS_EOK", "OS_EOK && dmaStatus != OS_EBUSY")),
    ("clients told about a USB device", DEVICES, "DEVICES_SOURCE",
     "            return kind != DmDeviceDescriptionUsb;", "            return true;"),
    ("clients told about a device without a protocol", DEVICES, "DEVICES_SOURCE",
     "    if (device->Protocols.head == NULL && device->ClientNotice != DmClientNoticeDue) {", "    if (0) {"),
    ("clients told that the device is there", DEVICES, "DEVICES_SOURCE",
     "sys_device_event_device_update_all(__crt_get_service_server(), deviceId, 0);",
     "sys_device_event_device_update_all(__crt_get_service_server(), deviceId, 1);"),
    ("failed event not logged", DEVICES, "DEVICES_SOURCE",
     "    if (status != 0) {\n        WARNING(\"DmDeviceDriverLost: telling the clients",
     "    if (0) {\n        WARNING(\"DmDeviceDriverLost: telling the clients"),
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
            "librt/libfdt/include", "librt/libddk/system/include", "librt/libds/include",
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
