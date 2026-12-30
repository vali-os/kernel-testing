#!/usr/bin/env bash
set -euo pipefail
mutation_check=0
if [[ ${1:-} == --mutation-check && $# == 1 ]]; then
    mutation_check=1
elif [[ $# != 0 ]]; then
    echo "Usage: $0 [--mutation-check]" >&2
    exit 2
fi
root=$(cd "$(dirname "$0")/../.." && pwd)
temporary=$(mktemp -d -t vali-platform-XXXXXX)
trap 'rm -rf "$temporary"' EXIT
for service in device file process contracts/filesystem contracts/usbhost contracts/driver; do
    python3 "$root/librt/libgracht/generator/parser.py" --service "$root/protocols/$service.gr" \
        --out "$temporary" --lang-c --client --server
done
flags=(-std=c11 -fms-extensions -DKERNELAPI= -DKERNELABI= '-DSERVICEAPI=static inline' -DSERVICEABI=
       -D__time64_t=int64_t -DNDEBUG -DVALI -DMOLLENOS -Wno-macro-redefined -Wno-unused-command-line-argument
       -ffunction-sections -fdata-sections -Wl,--gc-sections -fsanitize=address,undefined -g
       -I "$temporary")
# deviced first: its firmware/acpi/*.h headers have the same names as the
# kernel's headers under kernel/include/firmware/acpi.
for include in services/deviced services/deviced/include \
               kernel/include boot/include librt/libc/include librt/libos/include librt/libfdt/include \
               librt/libddk/system/include librt/libds/include librt/libgracht/include \
               librt/libacpi/source/include librt/libyaml/include librt/libusb/include; do
    flags+=(-I "$root/$include")
done
for source in main core/publication core/devices core/dma-device core/requests core/drivers core/configparser core/match bus/rp1/child bus/rp1/publish; do
    clang "${flags[@]}" -fsyntax-only "$root/services/deviced/$source.c"
done
# The test parses the xHCI and TLMM drivers' manifests itself.
manifest=(-DXHCI_MANIFEST="\"$root/modules/serial/usb/xhci/xhci.yaml\""
          -DTLMM_MANIFEST="\"$root/modules/platform/qcom-tlmm/qcom-tlmm.yaml\"")
tlmm=(-DTLMM_MANIFEST="\"$root/modules/platform/qcom-tlmm/qcom-tlmm.yaml\"")
clang "${flags[@]}" "${manifest[@]}" "$root/testing/firmware/platform_device_test.c" -lyaml -o "$temporary/platform"
"$temporary/platform"
# The startup steps of main.c: without ACPI (Raspberry Pi, with the define
# that cmake sets for it, and without the boot framebuffer), with ACPI (generic
# AArch64) and with ACPI and the fixed legacy devices (x86), which follow the ACPI
# device bus.
clang "${flags[@]}" -D__OSCONFIG_RPI "$root/testing/firmware/publication_service_test.c" -o "$temporary/startup"
"$temporary/startup"
clang "${flags[@]}" -I "$root/librt/libacpi/source/include/platform" -D__OSCONFIG_ACPI_SUPPORT \
    "$root/testing/firmware/publication_service_test.c" -o "$temporary/startup-acpi"
"$temporary/startup-acpi"
clang "${flags[@]}" -I "$root/librt/libacpi/source/include/platform" -D__OSCONFIG_HAS_LEGACY_PCI \
    -D__OSCONFIG_ACPI_SUPPORT "$root/testing/firmware/publication_service_test.c" -o "$temporary/startup-legacy"
"$temporary/startup-legacy"
clang "${flags[@]}" "$root/testing/firmware/device_provider_test.c" -o "$temporary/providers"
"$temporary/providers"

if [[ $mutation_check == 1 ]]; then
    # Controller keys must come from the manifest of the driver with the
    # asked endpoint.
    python3 - "$root" "$temporary" <<'PYTHON'
from pathlib import Path
import sys

root = Path(sys.argv[1])
output = Path(sys.argv[2])
for name, filename, before, after in (
    ("manifest-any-driver", "services/deviced/core/drivers.c",
     "        if (driver->Handle == driverHandle && driver->State != DmDriverState_EXITED) {", "        if (1) {"),
    # A failed lookup must not undo a removal that started while it ran.
    ("lookup-undoes-removal", "services/deviced/core/devices.c",
     "if (device != NULL && device->State == DmDeviceDriverRequested &&", "if (device != NULL &&"),
    # The kernel drives a kernel-managed ACPI device, so no driver gets it.
    ("acpi-kernel-managed-bound", "services/deviced/core/devices.c",
     "    if (device->Kind == DmDeviceDescriptionAcpi &&\n", "    if (0 &&\n"),
    # An ACPI device is matched by its _HID and _CID list ("acpi-ids").
    ("acpi-identity-dropped", "services/deviced/core/devices.c",
     "        identification.Kind = DriverIdentityAcpi;", "        identification.Kind = DriverIdentityBus;"),
    # "acpi-ids" refuses a repeated ID and bytes that are not visible ASCII.
    ("acpi-id-repeat-accepted", "services/deviced/core/configparser.c",
     "        if (strcmp(entry->Name, value) == 0) {", "        if (0) {"),
    ("acpi-id-bytes-unchecked", "services/deviced/core/configparser.c",
     "        if (value[i] < 0x21 || value[i] > 0x7E) {", "        if (0) {"),
    # "register-windows" (stage N4): a window without a length, one that
    # wraps, a second list and a manifest without acpi-ids are refused.
    ("windows-missing-key-accepted", "services/deviced/core/configparser.c",
     "    if (s->WindowKeys != __WINDOW_KEYS_ALL) {", "    if (0) {"),
    ("windows-without-acpi-ids-accepted", "services/deviced/core/configparser.c",
     "    if (state.Driver.RegisterWindows.Count != 0 && state.Driver.AcpiIds.count == 0) {", "    if (0) {"),
    ("windows-wrap-accepted", "services/deviced/core/configparser.c",
     "    if (window->Length == 0 || window->Length - 1 > UINT64_MAX - window->Address) {",
     "    if (window->Length == 0) {"),
    ("windows-second-list-accepted", "services/deviced/core/configparser.c",
     "        if (s->SingleKeys & __SINGLE_KEY_WINDOWS) {", "        if (0) {"),
    # An ACPI description must travel as the ACPI variant.
    ("acpi-sent-as-base", "services/deviced/core/devices.c",
     "        case DmDeviceDescriptionAcpi:     return DeviceDescriptionAcpi;",
     "        case DmDeviceDescriptionAcpi:     return DeviceDescriptionBase;"),
):
    source = (root / filename).read_text()
    if source.count(before) != 1:
        raise SystemExit(f"mutation anchor missing: {name}")
    (output / f"{name}.c").write_text(source.replace(before, after))
PYTHON
    for mutation in manifest-any-driver lookup-undoes-removal acpi-kernel-managed-bound acpi-identity-dropped \
                    acpi-sent-as-base acpi-id-repeat-accepted acpi-id-bytes-unchecked \
                    windows-missing-key-accepted windows-wrap-accepted windows-second-list-accepted \
                    windows-without-acpi-ids-accepted; do
        macro=DISCOVER_SOURCE
        case "$mutation" in
            acpi-id-*|windows-*) macro=CONFIGPARSER_SOURCE ;;
            lookup-undoes-removal|acpi-*) macro=DEVICES_SOURCE ;;
        esac
        clang "${flags[@]}" "${manifest[@]}" -I "$root/services/deviced/core" "-D$macro=\"$temporary/$mutation.c\"" \
            "$root/testing/firmware/platform_device_test.c" -lyaml -o "$temporary/$mutation"
        if "$temporary/$mutation" > "$temporary/$mutation.log" 2>&1; then
            echo "Mutation survived: $mutation" >&2
            exit 1
        fi
        if ! grep -Eq '^line [0-9]+:' "$temporary/$mutation.log"; then
            cat "$temporary/$mutation.log" >&2
            echo "Mutation did not reach a test assertion: $mutation" >&2
            exit 1
        fi
        echo "Mutation rejected: $mutation"
    done

    # The xHCI manifest without PNP0D15: the laptop's USB3 would bind nothing.
    sed 's/^    - PNP0D15$//' "$root/modules/serial/usb/xhci/xhci.yaml" > "$temporary/xhci-no-cid.yaml"
    if cmp -s "$root/modules/serial/usb/xhci/xhci.yaml" "$temporary/xhci-no-cid.yaml"; then
        echo "mutation anchor missing: xhci-no-cid" >&2
        exit 1
    fi
    clang "${flags[@]}" -DXHCI_MANIFEST="\"$temporary/xhci-no-cid.yaml\"" "${tlmm[@]}" \
        "$root/testing/firmware/platform_device_test.c" -lyaml -o "$temporary/xhci-no-cid"
    if "$temporary/xhci-no-cid" > "$temporary/xhci-no-cid.log" 2>&1; then
        echo "Mutation survived: xhci-no-cid" >&2
        exit 1
    fi
    if ! grep -Eq '^line [0-9]+:' "$temporary/xhci-no-cid.log"; then
        cat "$temporary/xhci-no-cid.log" >&2
        echo "Mutation did not reach a test assertion: xhci-no-cid" >&2
        exit 1
    fi
    echo "Mutation rejected: xhci-no-cid"

    # The TLMM manifest with the _CID of GIO0: it would match by position 2
    # and any other QCOMFFEB device too.
    sed 's/^    - QCOM0F0C$/    - QCOMFFEB/' "$root/modules/platform/qcom-tlmm/qcom-tlmm.yaml" > "$temporary/tlmm-cid.yaml"
    if cmp -s "$root/modules/platform/qcom-tlmm/qcom-tlmm.yaml" "$temporary/tlmm-cid.yaml"; then
        echo "mutation anchor missing: tlmm-cid" >&2
        exit 1
    fi
    clang "${flags[@]}" -DXHCI_MANIFEST="\"$root/modules/serial/usb/xhci/xhci.yaml\"" \
        -DTLMM_MANIFEST="\"$temporary/tlmm-cid.yaml\"" \
        "$root/testing/firmware/platform_device_test.c" -lyaml -o "$temporary/tlmm-cid"
    if "$temporary/tlmm-cid" > "$temporary/tlmm-cid.log" 2>&1; then
        echo "Mutation survived: tlmm-cid" >&2
        exit 1
    fi
    if ! grep -Eq '^line [0-9]+:' "$temporary/tlmm-cid.log"; then
        cat "$temporary/tlmm-cid.log" >&2
        echo "Mutation did not reach a test assertion: tlmm-cid" >&2
        exit 1
    fi
    echo "Mutation rejected: tlmm-cid"

    # Build isolated copies. The working tree stays unchanged during mutation checks.
    python3 - "$root" "$temporary" <<'PYTHON'
from pathlib import Path
import sys

root = Path(sys.argv[1])
source = (root / "services/deviced/core/dma-device.c").read_text()
output = Path(sys.argv[2])
mutations = {
    "skip-removal": ("if (device->State == DmDeviceRemoving || device->State == DmDeviceDriverEnded) {\n        status = OS_EBUSY;",
                     "if (device->State == DmDeviceDriverEnded) {\n        status = OS_EBUSY;"),
    "skip-driver-ended": ("if (device->State == DmDeviceRemoving || device->State == DmDeviceDriverEnded) {\n        status = OS_EBUSY;",
                          "if (device->State == DmDeviceRemoving) {\n        status = OS_EBUSY;"),
    "lose-address-limit": ("*descriptionOut = description;",
                           "description.AddressLimit = UINT64_MAX; *descriptionOut = description;"),
}
for name, (before, after) in mutations.items():
    if before not in source:
        raise SystemExit(f"mutation anchor missing: {name}")
    (output / f"{name}.c").write_text(source.replace(before, after, 1))
# The order of the lease count around the question to the bus
# (__DevicePrepareDma). Each of these needs one or two changes.
lease_mutations = {
    "lease-counted-after-prepare": (
        ("    device->DmaLeases++;\n    usched_mtx_unlock", "    usched_mtx_unlock"),
        ("        lease->Device = device;\n", "        device->DmaLeases++;\n        lease->Device = device;\n"),
        ("    } else {\n        device->DmaLeases--;\n    }\n", "    }\n")),
    "lease-kept-after-failed-prepare": (
        ("    } else {\n        device->DmaLeases--;\n    }\n", "    }\n"),),
    "lease-prepare-under-registry-lock": (
        ("    device->DmaLeases++;\n    usched_mtx_unlock(&g_dmDevicesLock);\n", "    device->DmaLeases++;\n"),
        ("    // bus keeps nothing for a grant, so there is nothing to undo there.\n"
         "    usched_mtx_lock(&g_dmDevicesLock);\n", "")),
    "lease-not-released": (
        ("    current->Device->DmaLeases--;\n", ""),),
    "lease-answer-ignores-count": (
        ("    inUse = device != NULL && device->DmaLeases != 0;", "    inUse = 0;"),),
}
for name, edits in lease_mutations.items():
    text = source
    for before, after in edits:
        if text.count(before) != 1:
            raise SystemExit(f"mutation anchor missing: {name}")
        text = text.replace(before, after)
    (output / f"{name}.c").write_text(text)
for name, filename, before, after in (
    ("allow-header", "services/deviced/bus/pci/device.c",
     "if (reg < PCI_STANDARD_HEADER_SIZE)", "if (0)"),
    ("skip-dma-enable", "services/deviced/core/devices.c",
     "if (turnsDmaOn) {", "if (0) {"),
    ("reject-bus-requests", "services/deviced/core/devices.c",
     "if (request == OSIOCTLREQUEST_BUS_CONTROL)",
     "if (request == OSIOCTLREQUEST_FIRMWARE_NODE || request == OSIOCTLREQUEST_DEVICE_RESET) { return OS_ENOTSUPPORTED; }\n"
     "    if (request == OSIOCTLREQUEST_BUS_CONTROL)"),
    # Only a request that turns DMA on runs under the DMA lock
    # (__TestRequestDmaLock in device_provider_test.c).
    ("dma-lock-every-request", "services/deviced/core/devices.c",
     "    } else {\n        status = __RunBusControl(principal, deviceId, request, buffer, length);",
     "    } else {\n        usched_mtx_lock(&g_dmDmaLock);\n"
     "        status = __RunBusControl(principal, deviceId, request, buffer, length);\n"
     "        usched_mtx_unlock(&g_dmDmaLock);"),
    ("start-without-dma-lock", "services/deviced/core/devices.c",
     "*turnsDmaOnOut = *(const enum DeviceStage*)buffer == DeviceStart;",
     "*turnsDmaOnOut = *(const enum DeviceStage*)buffer == DeviceStart && 0;"),
    ("unlocked-driver-check-dropped", "services/deviced/core/devices.c",
     "    status = DmDeviceCheckDriver(deviceId, principal);\n    if (status != OS_EOK) {\n        goto done;\n    }\n\n"
     "    if (principal > UINT32_MAX) {\n        status = OS_EOVERFLOW;\n        goto done;\n    }\n\n"
     "    status = __RequestTurnsDmaOn(",
     "    if (principal > UINT32_MAX) {\n        status = OS_EOVERFLOW;\n        goto done;\n    }\n\n"
     "    status = __RequestTurnsDmaOn("),
    ("unlocked-request-reads-events", "services/deviced/core/devices.c",
     "    } else {\n        status = __RunBusControl(principal, deviceId, request, buffer, length);",
     "    } else {\n        (void)DmDmaDrainEventsLocked();\n"
     "        status = __RunBusControl(principal, deviceId, request, buffer, length);"),
    ("register-access-under-dma-lock", "services/deviced/core/devices.c",
     "    if (operations == NULL || operations->AccessRegister == NULL) {",
     "    usched_mtx_lock(&g_dmDmaLock);\n    if (operations == NULL || operations->AccessRegister == NULL) {"),
    ("truncate-driver-principal", "services/deviced/core/devices.c",
     "device->DriverId == UUID_INVALID || device->DriverPrincipal != principal) {",
     "device->DriverId == UUID_INVALID || (uint32_t)device->DriverPrincipal != (uint32_t)principal) {"),
    ("remove-active-request", "services/deviced/core/devices.c",
     "if (device->ActiveRequests != 1)", "if (0)"),
    # Translated PCI routes in __PciDescribeDma.
    ("translated-isolation-skipped", "services/deviced/bus/pci/device.c",
     "        return PciDeviceGetFunctionGroup(device, group);\n", "        ;\n"),
    ("translated-root-checked", "services/deviced/bus/pci/device.c",
     "configured->RouteKind == DmDmaRouteKindTranslated && device == device->Host->RootDevice) {\n        TRACE(",
     "0) {\n        TRACE("),
    ("translated-route-outside-lock", "services/deviced/bus/pci/device.c",
     "    PciCriticalSectionEnter();\n    status = __PciReadDmaRoute(device, &configured, &group);\n"
     "    PciCriticalSectionLeave();\n",
     "    status = __PciReadDmaRoute(device, &configured, &group);\n"),
    ("translated-kind-dropped", "services/deviced/bus/pci/device.c",
     "result.RouteKind = configured.RouteKind;", "result.RouteKind = DmDmaRouteKindDirect;"),
    ("translated-as-direct", "services/deviced/bus/pci/device.c",
     "if (configured.RouteKind == DmDmaRouteKindTranslated) {\n        result.AddressLimit",
     "if (0) {\n        result.AddressLimit"),
    ("translated-limit-dropped", "services/deviced/bus/pci/device.c",
     "result.AddressLimit = configured.AddressLimit;", "result.AddressLimit = UINT64_MAX;"),
    ("translated-segment-dropped", "services/deviced/bus/pci/device.c",
     "result.Segment = device->Host->Identification.Segment;", "result.Segment = 0;"),
    ("requester-function-dropped", "services/deviced/bus/pci/device.c",
     "(device->Slot << PCI_REQUESTER_SLOT_SHIFT) |\n        device->Function;",
     "(device->Slot << PCI_REQUESTER_SLOT_SHIFT);"),
    ("requester-slot-shift", "services/deviced/bus/pci/device.c",
     "#define PCI_REQUESTER_SLOT_SHIFT 3", "#define PCI_REQUESTER_SLOT_SHIFT 4"),
    ("requester-bus-shift", "services/deviced/bus/pci/device.c",
     "#define PCI_REQUESTER_BUS_SHIFT  8", "#define PCI_REQUESTER_BUS_SHIFT  7"),
    # The PCI path of a translated route (__PciReadDmaPath).
    ("path-not-read", "services/deviced/bus/pci/device.c",
     "        status = __PciReadDmaPath(device, &result);\n", "        status = OS_EOK;\n"),
    ("path-refusal-ignored", "services/deviced/bus/pci/device.c",
     "        status = __PciReadDmaPath(device, &result);\n        if (status != OS_EOK) {",
     "        status = __PciReadDmaPath(device, &result);\n        if (0) {"),
    ("path-length-dropped", "services/deviced/bus/pci/device.c",
     "    description->PathLength = (uint8_t)length;\n", ""),
    ("path-root-bus-of-function", "services/deviced/bus/pci/device.c",
     "description->RootBus = (uint8_t)current->Bus;", "description->RootBus = (uint8_t)device->Bus;"),
    ("path-root-bus-of-host", "services/deviced/bus/pci/device.c",
     "description->RootBus = (uint8_t)current->Bus;", "description->RootBus = (uint8_t)root->Bus;"),
    ("path-from-function-up", "services/deviced/bus/pci/device.c",
     "description->Path[length] = ", "description->Path[description->PathLength - 1 - length] = "),
    ("path-step-function-dropped", "services/deviced/bus/pci/device.c",
     "((current->Slot << PCI_REQUESTER_SLOT_SHIFT) | current->Function)",
     "(current->Slot << PCI_REQUESTER_SLOT_SHIFT)"),
    ("path-step-of-function", "services/deviced/bus/pci/device.c",
     "((current->Slot << PCI_REQUESTER_SLOT_SHIFT) | current->Function)",
     "((device->Slot << PCI_REQUESTER_SLOT_SHIFT) | device->Function)"),
    ("path-longest-refused", "services/deviced/bus/pci/device.c",
     "if (length > DMA_PCI_PATH_MAX) {", "if (length >= DMA_PCI_PATH_MAX) {"),
    ("path-refusal-silent", "services/deviced/bus/pci/device.c",
     "WARNING(\"__PciReadDmaPath:", "TRACE(\"__PciReadDmaPath:"),
    # The message interrupt controller of a function in
    # PciDeviceResolveInterruptController and the interrupt query.
    ("controller-kind-dropped", "services/deviced/bus/pci/device.c",
     ".Kind         = InterruptMessageControllerKindPciFunction,",
     ".Kind         = InterruptMessageControllerKindPlatform,"),
    ("controller-segment-dropped", "services/deviced/bus/pci/device.c",
     ".FirmwareNode = device->Host->Identification.Segment,", ".FirmwareNode = 0,"),
    ("controller-requester-dropped", "services/deviced/bus/pci/device.c",
     ".RequesterId  = __PciRequesterId(device)", ".RequesterId  = 0"),
    ("controller-never-asked", "services/deviced/bus/pci/device.c",
     "    if (__PciAsksOwnInterruptController(device)) {", "    if (0) {"),
    ("controller-bridge-ignored", "services/deviced/bus/pci/device.c",
     "    if (status != OS_EOK) {\n        TRACE(\"__PciAsksOwnInterruptController:",
     "    if (0) {\n        TRACE(\"__PciAsksOwnInterruptController:"),
    ("controller-firmware-host-asks", "services/deviced/bus/pci/device.c",
     "    if (device->Host->Firmware != NULL) {\n        return 0;\n    }\n\n    PciCriticalSectionEnter();",
     "    if (0) {\n        return 0;\n    }\n\n    PciCriticalSectionEnter();"),
    ("controller-bridge-outside-lock", "services/deviced/bus/pci/device.c",
     "    PciCriticalSectionEnter();\n    status = PciDeviceCheckBridges(device, &bridge, &type);\n    PciCriticalSectionLeave();\n",
     "    status = PciDeviceCheckBridges(device, &bridge, &type);\n"),
    ("controller-no-fallback", "services/deviced/bus/pci/device.c",
     "        } else if (status == OS_ENOTSUPPORTED) {", "        } else if (0) {"),
    ("controller-error-hidden", "services/deviced/bus/pci/device.c",
     "                query.RequesterId, status);\n            return status;",
     "                query.RequesterId, status);\n            return OS_EOK;"),
    ("controller-own-id-dropped", "services/deviced/bus/pci/device.c",
     "            controllerId = functionControllerId;", "            ;"),
    ("controller-id-not-kept", "services/deviced/bus/pci/device.c",
     "    device->InterruptControllerId = controllerId;", "    ;"),
    ("controller-query-host-id", "services/deviced/bus/pci/device.c",
     "support->ControllerID = device->InterruptControllerId;",
     "support->ControllerID = device->Host->InterruptControllerId;"),
    ("controller-allowed-by-host-id", "services/deviced/bus/pci/device.c",
     "PciIsMsiAvailable() && device->InterruptControllerId != UUID_INVALID &&",
     "PciIsMsiAvailable() && device->Host->InterruptControllerId != UUID_INVALID &&"),
    # The cleanup after a lost driver in __PciDriverLost (__TestPciDriverLost
    # in device_provider_test.c).
    ("lost-not-in-table", "services/deviced/bus/pci/device.c",
     "    .StopDma = __PciStopDma,\n    .DriverLost = __PciDriverLost\n",
     "    .StopDma = __PciStopDma\n"),
    ("lost-bus-control-kept", "services/deviced/bus/pci/device.c",
     "    status = __PciSetBusControl(device, &stopped);",
     "    status = OS_EOK;"),
    ("lost-bus-control-after-release", "services/deviced/bus/pci/device.c",
     "    status = __PciSetBusControl(device, &stopped);\n    if (status != OS_EOK) {\n"
     "        ERROR(\"__PciDriverLost: bus mastering and decoding of %u:%u:%u.%u stay as the driver left them (%u)\",\n"
     "            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function, status);\n"
     "    }\n    __PciReleaseMessageInterrupts(device, &access);",
     "    __PciReleaseMessageInterrupts(device, &access);\n    status = __PciSetBusControl(device, &stopped);\n"
     "    if (status != OS_EOK) {\n"
     "        ERROR(\"__PciDriverLost: bus mastering and decoding of %u:%u:%u.%u stay as the driver left them (%u)\",\n"
     "            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function, status);\n"
     "    }"),
    ("lost-outside-lock", "services/deviced/bus/pci/device.c",
     "    PciCriticalSectionEnter();\n    msiReserved = device->Msi.Stage != PciMsiUnused;\n"
     "    msixReserved = device->Msix != NULL;\n    status = __PciSetBusControl(device, &stopped);",
     "    msiReserved = device->Msi.Stage != PciMsiUnused;\n"
     "    msixReserved = device->Msix != NULL;\n    status = __PciSetBusControl(device, &stopped);\n"
     "    PciCriticalSectionEnter();"),
    ("lost-stops-after-bus-control", "services/deviced/bus/pci/device.c",
     "            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function, status);\n"
     "    }\n    __PciReleaseMessageInterrupts(device, &access);",
     "            device->Host->Identification.Segment, device->Bus, device->Slot, device->Function, status);\n"
     "        PciCriticalSectionLeave();\n        return;\n    }\n    __PciReleaseMessageInterrupts(device, &access);"),
    ("lost-msix-kept", "services/deviced/bus/pci/device.c",
     "    if (device->Msix != NULL) {\n        request.Strategy = INTERRUPT_STRATEGY_MSIX;",
     "    if (0) {\n        request.Strategy = INTERRUPT_STRATEGY_MSIX;"),
    ("lost-msix-not-disabled", "services/deviced/bus/pci/device.c",
     "        request.Operation = PciInterruptDisable;\n        status = PciMsixDeviceControl(device, &request);",
     "        request.Operation = PciInterruptRelease;\n        status = PciMsixDeviceControl(device, &request);"),
    ("lost-msix-other-allocation", "services/deviced/bus/pci/device.c",
     "        request.Allocation = PciMsixGetAllocation(device->Msix);",
     "        request.Allocation = 1;"),
    ("lost-msi-kept", "services/deviced/bus/pci/device.c",
     "    if (device->Msi.Stage != PciMsiUnused) {\n        request.Strategy = INTERRUPT_STRATEGY_MSI;",
     "    if (0) {\n        request.Strategy = INTERRUPT_STRATEGY_MSI;"),
    ("lost-msi-other-allocation", "services/deviced/bus/pci/device.c",
     "        request.Allocation = device->Msi.Allocation;",
     "        request.Allocation = 1;"),
    ("lost-msi-only-disabled", "services/deviced/bus/pci/device.c",
     "            request.Operation = PciInterruptRelease;\n            status = PciMsiControl(access, &device->Msi, &request);",
     "            status = OS_EOK;"),
    # The ACPI node of a function (__TestPciAcpiNode in device_provider_test.c).
    ("node-stop-not-asked", "services/deviced/bus/pci/device.c",
     "        status = PciAcpiNodeStop(device);", "        status = OS_EOK;"),
    ("node-stop-refusal-ignored", "services/deviced/bus/pci/device.c",
     "        status = PciAcpiNodeStop(device);\n        if (status != OS_EOK) {",
     "        status = PciAcpiNodeStop(device);\n        if (0) {"),
    ("node-prepared-after-failure", "services/deviced/bus/pci/device.c",
     "    if (status != OS_EOK) {\n        return status;\n    }\n\n    if (stage != DeviceStop) {\n        PciAcpiNodePrepare(device);\n    }\n    return OS_EOK;",
     "    if (stage != DeviceStop) {\n        PciAcpiNodePrepare(device);\n    }\n    return status;"),
    ("node-prepared-by-stop", "services/deviced/bus/pci/device.c",
     "    if (stage != DeviceStop) {\n        PciAcpiNodePrepare(device);", "    if (1) {\n        PciAcpiNodePrepare(device);"),
    ("node-disable-refused", "services/deviced/bus/pci/device.c",
     "        case OSIOCTLREQUEST_CONTROLLER_DISABLE:\n", ""),
    ("node-evaluate-refused", "services/deviced/bus/pci/device.c",
     "            return PciAcpiNodeEvaluate(device, buffer, length);", "            return OS_ENOTSUPPORTED;"),
    ("node-evaluate-with-lock", "services/deviced/bus/pci/device.c",
     "            return PciAcpiNodeEvaluate(device, buffer, length);",
     "            PciCriticalSectionEnter();\n            status = PciAcpiNodeEvaluate(device, buffer, length);\n"
     "            PciCriticalSectionLeave();\n            return status;"),
    ("node-kept-after-lost-driver", "services/deviced/bus/pci/device.c",
     "    PciAcpiNodeDriverLost(device);\n", ""),
    ("node-lost-after-bus-control", "services/deviced/bus/pci/device.c",
     "    PciAcpiNodeDriverLost(device);\n\n    PciCriticalSectionEnter();\n    msiReserved = device->Msi.Stage != PciMsiUnused;\n"
     "    msixReserved = device->Msix != NULL;\n    status = __PciSetBusControl(device, &stopped);",
     "    PciCriticalSectionEnter();\n    msiReserved = device->Msi.Stage != PciMsiUnused;\n"
     "    msixReserved = device->Msix != NULL;\n    status = __PciSetBusControl(device, &stopped);\n"
     "    PciCriticalSectionLeave();\n    PciAcpiNodeDriverLost(device);\n    PciCriticalSectionEnter();"),
    # One recovery group per PCI function: the DMA host of a route in
    # __PciDescribeDma and the stop in __PciStopDma (__TestPciStopDma and
    # __TestPciProvider in device_provider_test.c).
    # A DMA registration that can never work costs only its own device
    # (__TestPublicationWithoutDma in publication_test.inc).
    ("publish-every-error-permanent", "services/deviced/core/publication.c",
     "    return result.Outcome == DmStartupFailed;", "    return result.Outcome != DmStartupComplete;"),
    ("publish-no-error-permanent", "services/deviced/core/publication.c",
     "    return result.Outcome == DmStartupFailed;", "    return 0;"),
    ("publish-lost-dma-silent", "services/deviced/core/publication.c",
     "            ERROR(\"DmPublicationPrepareDma: device %u gets no DMA, its route cannot be registered: %u\",\n"
     "                  *entry->DeviceId, status);\n", ""),
    ("publish-lost-dma-asked-again", "services/deviced/core/publication.c",
     "            entry->State = __DmPublicationEntryWithoutDma;\n", ""),
    ("publish-lost-dma-not-bound", "services/deviced/core/publication.c",
     "            entry->State = __DmPublicationEntryWithoutDma;\n",
     "            entry->State = __DmPublicationEntryWithoutDma;\n            entry->BindingAllowed = 0;\n"),
    ("host-id-root", "services/deviced/bus/pci/device.c",
     "    description->HostId = group->Members[0]->DeviceId;",
     "    description->HostId = device->Host->RootDevice->DeviceId;"),
    ("host-id-unset-accepted", "services/deviced/bus/pci/device.c",
     "        if (member->DeviceId == UUID_INVALID) {\n            return OS_EBUSY;",
     "        if (0) {\n            return OS_EBUSY;"),
    ("stop-not-in-table", "services/deviced/bus/pci/device.c",
     "    .StopDma = __PciStopDma,\n", ""),
    ("stop-bus-master-kept", "services/deviced/bus/pci/device.c",
     "        settings & (uint16_t)~PCI_COMMAND_BUSMASTER);", "        settings);"),
    ("stop-other-bits-cleared", "services/deviced/bus/pci/device.c",
     "        settings & (uint16_t)~PCI_COMMAND_BUSMASTER);", "        0);"),
    ("stop-ok-while-bus-master-on", "services/deviced/bus/pci/device.c",
     "    if (settings == 0xFFFF || (settings & PCI_COMMAND_BUSMASTER)) {", "    if (settings == 0xFFFF) {"),
    ("stop-unreadable-written", "services/deviced/bus/pci/device.c",
     "    if (settings == 0xFFFF) {\n        PciCriticalSectionLeave();",
     "    if (0) {\n        PciCriticalSectionLeave();"),
    ("stop-outside-lock", "services/deviced/bus/pci/device.c",
     "    PciCriticalSectionEnter();\n"
     "    settings = PciRead16(device->Host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET);\n"
     "    if (settings == 0xFFFF) {",
     "    settings = PciRead16(device->Host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET);\n"
     "    PciCriticalSectionEnter();\n"
     "    if (settings == 0xFFFF) {"),
    ("stop-root-accepted", "services/deviced/bus/pci/device.c",
     "    if (device == device->Host->RootDevice || device->IsBridge || device->Handler != NULL) {",
     "    if (device->IsBridge || device->Handler != NULL) {"),
    ("stop-bridge-accepted", "services/deviced/bus/pci/device.c",
     "    if (device == device->Host->RootDevice || device->IsBridge || device->Handler != NULL) {",
     "    if (device == device->Host->RootDevice || device->Handler != NULL) {"),
    ("stop-handler-function-accepted", "services/deviced/bus/pci/device.c",
     "    if (device == device->Host->RootDevice || device->IsBridge || device->Handler != NULL) {",
     "    if (device == device->Host->RootDevice || device->IsBridge) {"),
):
    source = (root / filename).read_text()
    if source.count(before) != 1:
        raise SystemExit(f"mutation anchor missing: {name}")
    (output / f"{name}.c").write_text(source.replace(before, after))
PYTHON
    for mutation in skip-removal skip-driver-ended lose-address-limit lease-counted-after-prepare \
                    lease-kept-after-failed-prepare lease-prepare-under-registry-lock lease-not-released \
                    lease-answer-ignores-count allow-header skip-dma-enable reject-bus-requests remove-active-request \
                    dma-lock-every-request start-without-dma-lock unlocked-driver-check-dropped \
                    unlocked-request-reads-events register-access-under-dma-lock truncate-driver-principal \
                    translated-isolation-skipped translated-root-checked translated-route-outside-lock \
                    translated-kind-dropped translated-as-direct translated-limit-dropped \
                    translated-segment-dropped requester-function-dropped requester-slot-shift \
                    requester-bus-shift path-not-read path-refusal-ignored path-length-dropped \
                    path-root-bus-of-function path-root-bus-of-host path-from-function-up \
                    path-step-function-dropped path-step-of-function path-longest-refused path-refusal-silent \
                    controller-kind-dropped controller-segment-dropped \
                    controller-requester-dropped controller-never-asked controller-bridge-ignored \
                    controller-firmware-host-asks controller-bridge-outside-lock controller-no-fallback \
                    controller-error-hidden controller-own-id-dropped controller-id-not-kept \
                    controller-query-host-id controller-allowed-by-host-id \
                    lost-not-in-table lost-bus-control-kept lost-bus-control-after-release lost-outside-lock \
                    lost-stops-after-bus-control lost-msix-kept lost-msix-not-disabled lost-msix-other-allocation \
                    lost-msi-kept lost-msi-other-allocation lost-msi-only-disabled \
                    node-stop-not-asked node-stop-refusal-ignored node-prepared-after-failure node-prepared-by-stop \
                    node-disable-refused node-evaluate-refused node-evaluate-with-lock node-kept-after-lost-driver \
                    node-lost-after-bus-control \
                    publish-every-error-permanent publish-no-error-permanent publish-lost-dma-silent \
                    publish-lost-dma-asked-again publish-lost-dma-not-bound \
                    host-id-root host-id-unset-accepted stop-not-in-table stop-bus-master-kept \
                    stop-other-bits-cleared stop-ok-while-bus-master-on stop-unreadable-written stop-outside-lock \
                    stop-root-accepted stop-bridge-accepted stop-handler-function-accepted; do
        macro=DMA_DEVICE_SOURCE
        case "$mutation" in
            allow-header|translated-*|requester-*|path-*|controller-*|lost-*|node-*|host-id-*|stop-*) macro=PCI_DEVICE_SOURCE ;;
            publish-*) macro=PUBLICATION_SOURCE ;;
            skip-dma-enable|reject-bus-requests|remove-active-request|dma-lock-every-request| \
            start-without-dma-lock|unlocked-driver-check-dropped|unlocked-request-reads-events| \
            register-access-under-dma-lock|truncate-driver-principal) macro=DMA_REGISTRY_SOURCE ;;
        esac
        clang "${flags[@]}" -I "$root/services/deviced/core" -I "$root/services/deviced/bus/pci" \
            "-D$macro=\"$temporary/$mutation.c\"" \
            "$root/testing/firmware/device_provider_test.c" -o "$temporary/$mutation"
        if "$temporary/$mutation" > "$temporary/$mutation.log" 2>&1; then
            echo "Mutation survived: $mutation" >&2
            exit 1
        fi
        # A CHECK failure proves the assertion rejected the mutant. A crash or
        # sanitizer setup failure alone does not count as a passing mutation check.
        if ! grep -Eq '^line [0-9]+:' "$temporary/$mutation.log"; then
            cat "$temporary/$mutation.log" >&2
            echo "Mutation did not reach a test assertion: $mutation" >&2
            exit 1
        fi
        echo "Mutation rejected: $mutation"
    done

    # The step for the boot framebuffer runs in every build but that of the Raspberry
    # Pi, and last.
    python3 - "$root" "$temporary" <<'PYTHON'
from pathlib import Path
import sys

root = Path(sys.argv[1])
output = Path(sys.argv[2])
source = (root / "services/deviced/main.c").read_text()
test = (root / "testing/firmware/publication_service_test.c").read_text()
include = '"../../services/deviced/main.c"'
step = '#ifndef __OSCONFIG_RPI\n    { "boot framebuffer", BootFramebufferEnumerate },\n#endif\n'
table = "static const struct __StartupStep g_startupSteps[] = {\n"
if source.count(step) != 1 or source.count(table) != 1 or test.count(include) != 1:
    raise SystemExit("mutation anchor missing: boot framebuffer step")
for name, text in (("framebuffer-step-missing", source.replace(step, "")),
                   ("framebuffer-step-first", source.replace(step, "").replace(table, table + step))):
    (output / f"{name}-main.c").write_text(text)
    (output / f"{name}.c").write_text(test.replace(include, f'"{output}/{name}-main.c"'))
PYTHON
    for mutation in framebuffer-step-missing framebuffer-step-first; do
        clang "${flags[@]}" -I "$root/librt/libacpi/source/include/platform" -D__OSCONFIG_ACPI_SUPPORT \
            "$temporary/$mutation.c" -o "$temporary/$mutation"
        if "$temporary/$mutation" > "$temporary/$mutation.log" 2>&1; then
            echo "Mutation survived: $mutation" >&2
            exit 1
        fi
        if ! grep -Eq '^line [0-9]+: !strcmp\(g_stepOrder' "$temporary/$mutation.log"; then
            cat "$temporary/$mutation.log" >&2
            echo "Mutation did not reach the check of the step order: $mutation" >&2
            exit 1
        fi
        echo "Mutation rejected: $mutation"
    done
fi
