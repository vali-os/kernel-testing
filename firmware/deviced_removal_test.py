"""Exercise the removal of a device that another process has registered
(sys_device unregister) against production deviced code.

The test builds testing/firmware/deviced_removal_test.c, which includes
services/deviced/core/removal.c with the registry, the driver list and the request
handlers, and the doubles of deviced_shutdown_test.c. With --mutation-check, each
mutation below is applied to a copy of one source and must make the test fail at a
check.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]

REMOVAL = "services/deviced/core/removal.c"
DRIVERS = "services/deviced/core/drivers.c"
DEVICES = "services/deviced/core/devices.c"
REQUESTS = "services/deviced/core/requests.c"

CHILD_CHECK = "        if (child->Device->ParentId == deviceId) {"
OWN_COUNT = "    status = __WaitForDriverRequests(device, deviceId, 0, &running);"

# name, source, macro that selects the source, text, replacement
MUTATIONS = (
    ("caller not checked", DEVICES, "DEVICES_SOURCE",
     "    if (principal == 0 || device->RegistrantPrincipal != principal) {", "    if (0) {"),
    ("sender without credentials accepted", DEVICES, "DEVICES_SOURCE",
     "    if (principal == 0 || device->RegistrantPrincipal != principal) {",
     "    if (device->RegistrantPrincipal != principal) {"),
    ("only the low half of the principal compared", DEVICES, "DEVICES_SOURCE",
     "    if (principal == 0 || device->RegistrantPrincipal != principal) {",
     "    if (principal == 0 || (uint32_t)device->RegistrantPrincipal != (uint32_t)principal) {"),
    ("registering process not kept", DEVICES, "DEVICES_SOURCE",
     "        deviceNode->RegistrantPrincipal = registration->Registrant->Principal;\n", ""),
    ("registering process not passed on", REQUESTS, "REQUESTS_SOURCE",
     "    status = DmDeviceCreate(device, flags, process, &result);",
     "    status = DmDeviceCreate(device, flags, NULL, &result);"),
    ("children not checked", DEVICES, "DEVICES_SOURCE", CHILD_CHECK, "        if (0) {"),
    ("state changed before the children are checked", DEVICES, "DEVICES_SOURCE",
     "    foreach (i, &g_devices) {\n        DmDevice_t* child = i->value;",
     "    device->State = DmDeviceRemoving;\n    foreach (i, &g_devices) {\n        DmDevice_t* child = i->value;"),
    ("second removal runs", DEVICES, "DEVICES_SOURCE",
     "    if (device->State == DmDeviceRemoving) {\n        usched_mtx_unlock(&g_dmDevicesLock);\n"
     "        WARNING(\"DmDeviceBeginRemoval", "    if (0) {\n        usched_mtx_unlock(&g_dmDevicesLock);\n"
     "        WARNING(\"DmDeviceBeginRemoval"),
    ("device not marked", DEVICES, "DEVICES_SOURCE",
     "    device->State = DmDeviceRemoving;\n    usched_mtx_unlock(&g_dmDevicesLock);\n    return OS_EOK;",
     "    usched_mtx_unlock(&g_dmDevicesLock);\n    return OS_EOK;"),
    ("removal takes its request count too early", DEVICES, "DEVICES_SOURCE", OWN_COUNT, "    status = OS_EOK;"),
    ("clients not told about a removal", DEVICES, "DEVICES_SOURCE",
     "        case DmDmaProofBus:\n            return true;", "        case DmDmaProofBus:\n            return false;"),
    ("clients told without the proof of the bus", DEVICES, "DEVICES_SOURCE",
     "        case DmDmaProofNone:\n            break;", "        case DmDmaProofNone:\n            return true;"),
    ("lease taken as the proof of a removal", REMOVAL, "REMOVAL_SOURCE",
     "    proof  = DmDmaProofNone;", "    proof  = DmDmaProofLease;"),
    ("proof of the bus not passed on", REMOVAL, "REMOVAL_SOURCE",
     "        proof  = DmDmaProofBus;", "        proof  = DmDmaProofLease;"),
    ("clients told while a DMA lease is held", DEVICES, "DEVICES_SOURCE",
     "    if (dmaStatus != OS_EOK) {\n        return false;\n    }\n\n    switch (proof) {", "    switch (proof) {"),
    ("clients told before the driver is asked", REMOVAL, "REMOVAL_SOURCE",
     "        driverStatus = __AskDriver(deviceId, removal.DriverId, reason);",
     "        __SendDeviceGone(DmDeviceFindLocked(deviceId), deviceId);\n"
     "        driverStatus = __AskDriver(deviceId, removal.DriverId, reason);"),
    ("clients told twice", REMOVAL, "REMOVAL_SOURCE",
     "    status = DmDeviceReleaseDriver(deviceId, proof);",
     "    if (proof == DmDmaProofBus) {\n        __SendDeviceGone(DmDeviceFindLocked(deviceId), deviceId);\n    }\n"
     "    status = DmDeviceReleaseDriver(deviceId, proof);"),
    ("device IDs start again after the last one", DEVICES, "DEVICES_SOURCE",
     "    if (g_nextDeviceId == UUID_INVALID) {", "    if (0) {"),
    ("ID of a removed device given out again", DEVICES, "DEVICES_SOURCE",
     "    list_remove(&g_devices, &device->Header);\n    usched_mtx_unlock(&g_dmDevicesLock);\n",
     "    list_remove(&g_devices, &device->Header);\n    g_nextDeviceId = deviceId;\n"
     "    usched_mtx_unlock(&g_dmDevicesLock);\n"),
    ("steps of the exit job run a second time", DEVICES, "DEVICES_SOURCE",
     "        if (device->DriverId == UUID_INVALID) {\n            // The cleanup after", "        if (0) {\n            // The cleanup after"),
    ("driver steps not run", DEVICES, "DEVICES_SOURCE",
     "        status = __UndoDriver(device, deviceId, principal, proof, &running, &dmaStatus);",
     "        status = OS_EOK;"),
    ("stuck request not logged", DEVICES, "DEVICES_SOURCE",
     "        ERROR(\"DmDeviceReleaseDriver: device %u still runs", "        TRACE(\"DmDeviceReleaseDriver: device %u still runs"),
    ("exit job cleans the device as well", DEVICES, "DEVICES_SOURCE",
     "    if (device->State == DmDeviceRemoving && device->RegistrantPrincipal != 0) {", "    if (0) {"),
    ("removal during a shutdown", DRIVERS, "DISCOVER_SOURCE",
     "    if (g_shutdownState != DmShutdownNone) {\n        usched_mtx_unlock(&g_driversLock);\n"
     "        NOTICE(\"DmDriverBeginRemoval", "    if (0) {\n        usched_mtx_unlock(&g_driversLock);\n"
     "        NOTICE(\"DmDriverBeginRemoval"),
    ("driver list lock not taken", DRIVERS, "DISCOVER_SOURCE",
     "    usched_mtx_lock(&g_driversLock);\n\n    // A stopped driver reads no more messages", "    // A stopped driver reads no more messages"),
    ("end of the driver not seen", DRIVERS, "DISCOVER_SOURCE",
     "            ended = driver->State == DmDriverState_EXITED;", "            ended = 0;"),
    ("every driver counts as ended", DRIVERS, "DISCOVER_SOURCE",
     "            ended = driver->State == DmDriverState_EXITED;", "            ended = 1;"),
    ("unknown flags accepted", REMOVAL, "REMOVAL_SOURCE",
     "    if (flags & ~DEVICE_UNREGISTER_FLAG_DMA_ENDED) {", "    if (0) {"),
    ("proof of the bus ignored", REMOVAL, "REMOVAL_SOURCE",
     "    if (flags & DEVICE_UNREGISTER_FLAG_DMA_ENDED) {", "    if (0) {"),
    ("proof assumed without the flag", REMOVAL, "REMOVAL_SOURCE",
     "    if (flags & DEVICE_UNREGISTER_FLAG_DMA_ENDED) {", "    if (1) {"),
    ("refusal of the registry ignored", REMOVAL, "REMOVAL_SOURCE",
     "    status = DmDriverBeginRemoval(deviceId, principal, &removal);\n    if (status != OS_EOK) {",
     "    status = DmDriverBeginRemoval(deviceId, principal, &removal);\n    if (0) {"),
    ("ended driver asked", REMOVAL, "REMOVAL_SOURCE",
     " && !DmDriverHasEnded(removal.DriverId)) {", ") {"),
    ("registering process not told that the driver ended", DEVICES, "DEVICES_SOURCE",
     "        __SendDriverEnded(deviceId, &registrant);\n", ""),
    ("registering process told while the driver is still set", DEVICES, "DEVICES_SOURCE",
     "    operations = device->Bus.Operations;\n\n    // The device may be freed",
     "    operations = device->Bus.Operations;\n    if (registrant.Principal != 0 && registrant.Principal != principal) {\n"
     "        sys_device_event_driver_ended_single(NULL, registrant.Client, deviceId);\n    }\n\n"
     "    // The device may be freed"),
    ("registering process told with the registry lock held", DEVICES, "DEVICES_SOURCE",
     "        __SendDriverEnded(deviceId, &registrant);\n",
     "        usched_mtx_lock(&g_dmDevicesLock);\n        __SendDriverEnded(deviceId, &registrant);\n"
     "        usched_mtx_unlock(&g_dmDevicesLock);\n"),
    ("a driver told about its own device", DEVICES, "DEVICES_SOURCE",
     "    if (registrant.Principal != 0 && registrant.Principal != principal) {", "    if (registrant.Principal != 0) {"),
    ("event for a device without a registering process", DEVICES, "DEVICES_SOURCE",
     "    if (registrant.Principal != 0 && registrant.Principal != principal) {",
     "    if (registrant.Principal != principal) {"),
    ("no event after a request that never returned", DEVICES, "DEVICES_SOURCE",
     "    if (registrant.Principal != 0 && registrant.Principal != principal) {",
     "    if (status == OS_EOK && registrant.Principal != 0 && registrant.Principal != principal) {"),
    ("event sent to a client that is not registered", DEVICES, "DEVICES_SOURCE",
     "    if (registrant->Client == GRACHT_CONN_INVALID) {", "    if (0) {"),
    ("connection of the registering process not kept", DEVICES, "DEVICES_SOURCE",
     "        deviceNode->RegistrantClient = registration->Registrant->Client;\n", ""),
    ("failed event not logged", DEVICES, "DEVICES_SOURCE",
     "        WARNING(\"DmDeviceDriverLost: device %u: telling process", "        TRACE(\"DmDeviceDriverLost: device %u: telling process"),
    ("client not registered with gracht", REQUESTS, "REQUESTS_SOURCE",
     "    if (gracht_server_register_client(message) != 0) {", "    if (0) {"),
    ("failed registration of the client ignored", REQUESTS, "REQUESTS_SOURCE",
     "    if (gracht_server_register_client(message) != 0) {",
     "    if (gracht_server_register_client(message) != 0 && 0) {"),
    ("clients forgotten when the driver ends", DEVICES, "DEVICES_SOURCE",
     "        device->ClientNotice = DmClientNoticeDue;\n", ""),
    ("notice kept for a device without a protocol", DEVICES, "DEVICES_SOURCE",
     "    if (!dmaHasEnded && device->Protocols.head != NULL) {", "    if (!dmaHasEnded) {"),
    ("clients that were told get a notice", DEVICES, "DEVICES_SOURCE",
     "    if (!dmaHasEnded && device->Protocols.head != NULL) {", "    if (device->Protocols.head != NULL) {"),
    ("notice not cleared", DEVICES, "DEVICES_SOURCE",
     "    device->ClientNotice = DmClientNoticeNone;\n", ""),
    ("notice sent without the proof", DEVICES, "DEVICES_SOURCE",
     "            if (dmaHasEnded) {\n                __SendDeviceGone", "            if (1) {\n                __SendDeviceGone"),
    ("notice never sent", DEVICES, "DEVICES_SOURCE",
     "            if (dmaHasEnded) {\n                __SendDeviceGone", "            if (0) {\n                __SendDeviceGone"),
    ("notice sent with a lease", DEVICES, "DEVICES_SOURCE",
     "device->DmaLeases == 0 ? OS_EOK : OS_EBUSY, proof", "OS_EOK, proof"),
    ("missing driver asked", REMOVAL, "REMOVAL_SOURCE",
     "removal.DriverId != UUID_INVALID && !DmDriver", "!DmDriver"),
    ("driver not asked", REMOVAL, "REMOVAL_SOURCE",
     "        driverStatus = __AskDriver(deviceId, removal.DriverId, reason);", "        driverStatus = OS_EOK;"),
    ("driver gets 20 s", REMOVAL, "REMOVAL_SOURCE",
     "#define __REMOVAL_DRIVER_LIMIT_MS 10000U", "#define __REMOVAL_DRIVER_LIMIT_MS 20000U"),
    ("unknown device is a failure", REMOVAL, "REMOVAL_SOURCE",
     "    if (status == OS_ENOENT) {", "    if (0) {"),
    ("ended driver is a failure", REMOVAL, "REMOVAL_SOURCE",
     "    if (DmDriverHasEnded(driverId)) {", "    if (0) {"),
    ("driver without support is an error", REMOVAL, "REMOVAL_SOURCE",
     "    if (status == OS_ENOTSUPPORTED) {", "    if (0) {"),
    ("undecodable answer accepted", REMOVAL, "REMOVAL_SOURCE",
     "    if (decoded != 0) {", "    if (0) {"),
    ("record kept", REMOVAL, "REMOVAL_SOURCE",
     "    status = DmDeviceDestroy(deviceId);", "    status = OS_EOK;"),
    ("record freed under an open request", REMOVAL, "REMOVAL_SOURCE",
     "    status = DmDeviceReleaseDriver(deviceId, proof);\n    if (status != OS_EOK) {",
     "    status = DmDeviceReleaseDriver(deviceId, proof);\n    if (0) {"),
    ("answer of the driver not passed on", REMOVAL, "REMOVAL_SOURCE",
     "    return driverStatus;\n", "    return OS_EOK;\n"),
    ("request answered with success", REQUESTS, "REQUESTS_SOURCE",
     "    status = sys_device_unregister_response(message, oserr);",
     "    status = sys_device_unregister_response(message, OS_EOK);"),
    ("flags not passed on", REQUESTS, "REQUESTS_SOURCE",
     "    oserr = DmDeviceUnregister(deviceId, principal, flags);",
     "    oserr = DmDeviceUnregister(deviceId, principal, 0);"),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-deviced-removal-") as directory:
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
        source = str(ROOT / "testing/firmware/deviced_removal_test.c")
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
