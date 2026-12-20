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
               librt/libddk/include librt/libds/include librt/libgracht/include \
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
# The startup steps of main.c: without ACPI (Raspberry Pi), with ACPI
# (generic AArch64) and with ACPI and the fixed legacy devices (x86), which
# follow the ACPI device bus.
clang "${flags[@]}" "$root/testing/firmware/publication_service_test.c" -o "$temporary/startup"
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
     "        if (driver->Handle == driverHandle) {", "        if (1) {"),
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
     "        if (s->ControllerKeys & __CONTROLLER_KEY_WINDOWS) {", "        if (0) {"),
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
    "skip-removal": ("if (device->State == DmDeviceRemoving)", "if (0)"),
    "lose-address-limit": ("*descriptionOut = description;",
                           "description.AddressLimit = UINT64_MAX; *descriptionOut = description;"),
}
for name, (before, after) in mutations.items():
    if before not in source:
        raise SystemExit(f"mutation anchor missing: {name}")
    (output / f"{name}.c").write_text(source.replace(before, after, 1))
for name, filename, before, after in (
    ("allow-header", "services/deviced/bus/pci/device.c",
     "if (reg < PCI_STANDARD_HEADER_SIZE)", "if (0)"),
    ("skip-dma-enable", "services/deviced/core/devices.c",
     "if (enableDma)", "if (0)"),
    ("reject-ethernet-slots", "services/deviced/core/devices.c",
     "if (request == OSIOCTLREQUEST_BUS_CONTROL)",
     "if (request == (7 | __IOCTL_IN) || request == 8) { status = OS_ENOTSUPPORTED; goto done; }\n"
     "    if (request == OSIOCTLREQUEST_BUS_CONTROL)"),
    ("remove-active-request", "services/deviced/core/devices.c",
     "if (device->ActiveRequests != 1)", "if (0)"),
    # Translated PCI routes in __PciDescribeDma.
    ("translated-isolation-skipped", "services/deviced/bus/pci/device.c",
     "return PciDeviceCheckIsolation(device);", "return OS_EOK;"),
    ("translated-root-checked", "services/deviced/bus/pci/device.c",
     "if (device == device->Host->RootDevice) {\n        TRACE(", "if (0) {\n        TRACE("),
    ("translated-route-outside-lock", "services/deviced/bus/pci/device.c",
     "    PciCriticalSectionEnter();\n    status = __PciReadDmaRoute(device, &configured);\n"
     "    PciCriticalSectionLeave();\n",
     "    status = __PciReadDmaRoute(device, &configured);\n"),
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
):
    source = (root / filename).read_text()
    if source.count(before) != 1:
        raise SystemExit(f"mutation anchor missing: {name}")
    (output / f"{name}.c").write_text(source.replace(before, after))
PYTHON
    for mutation in skip-removal lose-address-limit allow-header skip-dma-enable reject-ethernet-slots remove-active-request \
                    translated-isolation-skipped translated-root-checked translated-route-outside-lock \
                    translated-kind-dropped translated-as-direct translated-limit-dropped \
                    translated-segment-dropped requester-function-dropped requester-slot-shift \
                    requester-bus-shift controller-kind-dropped controller-segment-dropped \
                    controller-requester-dropped controller-never-asked controller-bridge-ignored \
                    controller-firmware-host-asks controller-bridge-outside-lock controller-no-fallback \
                    controller-error-hidden controller-own-id-dropped controller-id-not-kept \
                    controller-query-host-id controller-allowed-by-host-id; do
        macro=DMA_DEVICE_SOURCE
        case "$mutation" in
            allow-header|translated-*|requester-*|controller-*) macro=PCI_DEVICE_SOURCE ;;
            skip-dma-enable|reject-ethernet-slots|remove-active-request) macro=DMA_REGISTRY_SOURCE ;;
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
fi
