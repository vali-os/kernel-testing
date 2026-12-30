#!/usr/bin/env bash
# Host test of PciFindExtendedCapability, PciDeviceGetFunctionGroup (the bridge
# and ACS rules, the table of Root Ports that isolate without an ACS capability
# and the function groups) and PciDeviceEnableAcs in services/deviced/bus/pci,
# and of the DMA description and the DMA stop of a function group (device.c).
# With --mutation-check, each listed mutation must fail a test assertion.
set -euo pipefail

mutation_check=0
if [[ ${1:-} == --mutation-check && $# == 1 ]]; then
    mutation_check=1
elif [[ $# != 0 ]]; then
    echo "Usage: $0 [--mutation-check]" >&2
    exit 2
fi

root=$(cd "$(dirname "$0")/../.." && pwd)
temporary=$(mktemp -d -t vali-pci-isolation-XXXXXX)
trap 'rm -rf "$temporary"' EXIT

flags=(-std=c11 -fms-extensions -DKERNELAPI= -DKERNELABI= '-DSERVICEAPI=static inline' -DSERVICEABI=
       -D__time64_t=int64_t -DNDEBUG -DVALI -Wno-macro-redefined
       -ffunction-sections -fdata-sections -Wl,--gc-sections
       -fsanitize=address,undefined -g)
for include in librt/libfdt/include kernel/include boot/include librt/libc/include librt/libos/include \
               librt/libddk/system/include librt/libds/include librt/libgracht/include \
               librt/libacpi/source/include services/deviced services/deviced/include \
               services/deviced/bus/pci; do
    flags+=(-I "$root/$include")
done

# The production sources must also build on their own, outside the test.
for source in config isolation device; do
    clang "${flags[@]}" -Wno-unused-command-line-argument -Wall -Werror -c \
        "$root/services/deviced/bus/pci/$source.c" -o "$temporary/$source.o"
done

clang "${flags[@]}" "$root/testing/firmware/pci_isolation_test.c" -o "$temporary/test"
"$temporary/test"

if [[ $mutation_check == 0 ]]; then
    exit 0
fi

python3 - "$root" "$temporary" <<'PYTHON'
from pathlib import Path
import sys

root = Path(sys.argv[1])
output = Path(sys.argv[2])
sources = {
    "config": (root / "services/deviced/bus/pci/config.c").read_text(),
    "isolation": (root / "services/deviced/bus/pci/isolation.c").read_text(),
    "device": (root / "services/deviced/bus/pci/device.c").read_text(),
}

mutations = [
    # PciFindExtendedCapability
    ("extended-space-guard", "config",
     "    if (!host->IsExtended) {\n        return 0;\n    }\n\n    // The list always starts",
     "    // The list always starts"),
    ("extended-all-ones", "config",
     "if (header == 0 || header == 0xFFFFFFFF) {",
     "if (header == 0) {"),
    ("extended-next-mask", "config",
     "(header >> PCI_EXTENDED_CAPABILITY_NEXT_SHIFT) & PCI_EXTENDED_CAPABILITY_NEXT_MASK",
     "(header >> PCI_EXTENDED_CAPABILITY_NEXT_SHIFT) & 0xFFFU"),
    ("extended-low-pointer", "config",
     "if (offset < PCI_EXTENDED_CAPABILITY_START) {",
     "if (offset == 0) {"),
    ("extended-entry-limit", "config",
     "for (i = 0; i < PCI_EXTENDED_CAPABILITY_LIST_MAX_ENTRIES; i++) {",
     "for (i = 0; ; i++) {"),
    # Bridge rule
    ("bridge-accepts-pci-bridge", "isolation",
     "            type == PCI_EXPRESS_TYPE_DOWNSTREAM_PORT) {\n            continue;",
     "            type == PCI_EXPRESS_TYPE_DOWNSTREAM_PORT ||\n"
     "            type == PCI_EXPRESS_TYPE_PCI_BRIDGE) {\n            continue;"),
    ("bridge-accepts-pci-to-express", "isolation",
     "            type == PCI_EXPRESS_TYPE_DOWNSTREAM_PORT) {\n            continue;",
     "            type == PCI_EXPRESS_TYPE_DOWNSTREAM_PORT ||\n"
     "            type == PCI_EXPRESS_TYPE_PCI_TO_EXPRESS) {\n            continue;"),
    ("bridge-accepts-conventional", "isolation",
     "            type == PCI_EXPRESS_TYPE_DOWNSTREAM_PORT) {\n            continue;",
     "            type == PCI_EXPRESS_TYPE_DOWNSTREAM_PORT ||\n"
     "            type == -1) {\n            continue;"),
    ("bridge-rejects-root-port", "isolation",
     "        if (type == PCI_EXPRESS_TYPE_ROOT_PORT ||\n            type == PCI_EXPRESS_TYPE_UPSTREAM_PORT",
     "        if (type == PCI_EXPRESS_TYPE_UPSTREAM_PORT"),
    ("bridge-rule-skipped", "isolation",
     "status = PciDeviceCheckBridges(device, &bridge, &type);",
     "status = OS_EOK;"),
    # ACS rule
    ("upstream-never-checked", "isolation",
     "if (!__PciIsMultifunction(bridge, headerType)) {\n                continue;",
     "if (1) {\n                continue;"),
    ("upstream-always-checked", "isolation",
     "if (!__PciIsMultifunction(bridge, headerType)) {\n                continue;",
     "if (0) {\n                continue;"),
    ("multifunction-from-header-only", "isolation",
     "return device->Function != 0 || (headerType & PCI_HEADER_TYPE_MULTIFUNCTION) != 0;",
     "return (headerType & PCI_HEADER_TYPE_MULTIFUNCTION) != 0;"),
    ("multifunction-header-ignored", "isolation",
     "return device->Function != 0 || (headerType & PCI_HEADER_TYPE_MULTIFUNCTION) != 0;",
     "return device->Function != 0;"),
    ("path-not-checked", "isolation",
     "        status = __PciCheckAcs(device, bridge, type, __PciPortTypeName(type));\n"
     "        if (status != OS_EOK) {\n            return status;\n        }\n",
     ""),
    ("unreported-bits-required", "isolation",
     "missing = capabilities & PCI_ACS_ISOLATION_BITS & (uint16_t)~control;",
     "missing = PCI_ACS_ISOLATION_BITS & (uint16_t)~control;"),
    ("control-ignored", "isolation",
     "missing = capabilities & PCI_ACS_ISOLATION_BITS & (uint16_t)~control;",
     "missing = 0;"),
    ("check-unreadable-registers", "isolation",
     "    if (capabilities == 0xFFFF || control == 0xFFFF) {\n        WARNING(\"PciDeviceGetFunctionGroup",
     "    if (0) {\n        WARNING(\"PciDeviceGetFunctionGroup"),
    ("check-truncated-capability", "isolation",
     "    if (offset > PCI_EXPRESS_CONFIG_SPACE_SIZE - PCI_ACS_REGISTERS_END) {\n        WARNING(\"PciDeviceGetFunctionGroup",
     "    if (0) {\n        WARNING(\"PciDeviceGetFunctionGroup"),
    ("check-dead-header", "isolation",
     "if (headerType == 0xFF) {",
     "if (0) {"),
    ("no-extended-space-bridge", "isolation",
     "if (multifunction || device->Parent != host->RootDevice) {",
     "if (multifunction) {"),
    ("no-extended-space-multifunction", "isolation",
     "if (multifunction || device->Parent != host->RootDevice) {",
     "if (device->Parent != host->RootDevice) {"),
    # Table of Root Ports that isolate without an ACS capability
    ("table-skipped", "isolation",
     "knownPort = __PciFindAcsRootPort(target, type);",
     "knownPort = NULL;"),
    ("table-vendor-ignored", "isolation",
     "if (g_pciAcsRootPorts[i].VendorId == vendorId && g_pciAcsRootPorts[i].DeviceId == deviceId) {",
     "if (g_pciAcsRootPorts[i].DeviceId == deviceId) {"),
    ("table-device-ignored", "isolation",
     "if (g_pciAcsRootPorts[i].VendorId == vendorId && g_pciAcsRootPorts[i].DeviceId == deviceId) {",
     "if (g_pciAcsRootPorts[i].VendorId == vendorId) {"),
    ("table-any-port-type", "isolation",
     "    if (type != PCI_EXPRESS_TYPE_ROOT_PORT) {\n        return NULL;",
     "    if (0) {\n        return NULL;"),
    ("table-function-as-root-port", "isolation",
     "status = __PciReadAcs(device, function, type, \"function\", &state);",
     "status = __PciReadAcs(device, function, PCI_EXPRESS_TYPE_ROOT_PORT, \"function\", &state);"),
    ("table-entry-bits", "isolation",
     "0x0120, PCI_ACS_ISOLATION_BITS,",
     "0x0120, PCI_ACS_ISOLATION_BITS & ~PCI_ACS_UPSTREAM_FORWARDING,"),
    ("table-entry-0400-removed", "isolation",
     "    { __PCI_VENDOR_ID_QUALCOMM, 0x0400, PCI_ACS_ISOLATION_BITS, \"Qualcomm QDF2xxx Root Port\" },\n",
     ""),
    ("table-entry-0401-removed", "isolation",
     "    { __PCI_VENDOR_ID_QUALCOMM, 0x0401, PCI_ACS_ISOLATION_BITS, \"Qualcomm QDF2xxx Root Port\" },\n",
     ""),
    ("table-entry-0115-removed", "isolation",
     "    { __PCI_VENDOR_ID_QUALCOMM, 0x0115, PCI_ACS_ISOLATION_BITS, \"Qualcomm SA8775P Root Port\" },\n",
     ""),
    ("table-entry-0111-removed", "isolation",
     "    { __PCI_VENDOR_ID_QUALCOMM, 0x0111, PCI_ACS_ISOLATION_BITS, \"Qualcomm Hamoa Root Port\" },\n",
     ""),
    ("table-entry-0120-removed", "isolation",
     ",\n    { __PCI_VENDOR_ID_QUALCOMM, 0x0120, PCI_ACS_ISOLATION_BITS, \"Qualcomm Glymur Root Port\" }\n",
     "\n"),
    ("table-failed-read-matches", "isolation",
     "            vendorId, deviceId);\n        return NULL;",
     "            vendorId, deviceId);\n        return &g_pciAcsRootPorts[SIZEOF_ARRAY(g_pciAcsRootPorts) - 1];"),
    ("table-debug-line-missing", "isolation",
     "DEBUG(\"PciDeviceGetFunctionGroup",
     "TRACE(\"PciDeviceGetFunctionGroup"),
    # Function groups (PciDeviceGetFunctionGroup)
    ("group-never", "isolation",
     "    if (multifunction) {\n        status = __PciIsFunctionSeparate(",
     "    if (0) {\n        status = __PciIsFunctionSeparate("),
    ("group-single-function-checked", "isolation",
     "    if (multifunction) {\n        status = __PciIsFunctionSeparate(",
     "    if (1) {\n        status = __PciIsFunctionSeparate("),
    ("group-of-separate-function", "isolation",
     "    if (!separate) {\n        return __PciCollectFunctionGroup(",
     "    if (multifunction) {\n        return __PciCollectFunctionGroup("),
    ("group-path-not-checked", "isolation",
     "    // function, whatever its group would be.\n    status = __PciCheckAcsPath(device);",
     "    // function, whatever its group would be.\n    status = OS_EOK;"),
    ("group-without-the-rules-before-acs", "isolation",
     "    TRACE(\"PciDeviceGetFunctionGroup(%u:%u:%u.%u)\",\n"
     "        device->Host->Identification.Segment, device->Bus, device->Slot, device->Function);\n\n"
     "    status = __PciCheckBeforeAcs(device, &multifunction);\n    if (status != OS_EOK) {",
     "    status = __PciCheckBeforeAcs(device, &multifunction);\n    if (device == device->Host->RootDevice) {"),
    ("group-takes-separate-siblings", "isolation",
     "            if (separate) {\n                continue;", "            if (0) {\n                continue;"),
    ("group-member-warns", "isolation",
     "    *separateOut = state.Missing == 0;",
     "    if (state.Missing != 0) {\n        WARNING(\"no ACS\");\n    }\n"
     "    *separateOut = state.Missing == 0;"),
    ("group-any-capability-separates", "isolation",
     "    *separateOut = state.Missing == 0;",
     "    *separateOut = state.Missing == 0 || state.Offset != 0;"),
    ("group-table-ignored", "isolation",
     "    type = PciReadExpressPortType(function, &offset, &capabilities);", "    type = -1;"),
    ("group-sibling-header-unread", "isolation",
     "    if (PciReadHeaderType(sibling->Host, sibling->Bus, sibling->Slot, sibling->Function) == 0xFF) {",
     "    if (0) {"),
    ("group-skips-unreadable-sibling", "isolation",
     "            status = __PciIsSiblingSeparate(device, function, &separate);\n"
     "            if (status != OS_EOK) {\n                return status;",
     "            status = __PciIsSiblingSeparate(device, function, &separate);\n"
     "            if (status != OS_EOK) {\n                continue;"),
    ("group-unreadable-registers-are-off", "isolation",
     "    status = __PciReadAcs(device, function, type, \"function\", &state);\n"
     "    if (status != OS_EOK) {\n        return status;",
     "    status = __PciReadAcs(device, function, type, \"function\", &state);\n"
     "    if (status != OS_EOK) {\n        *separateOut = 0;\n        return OS_EOK;"),
    ("group-with-bridge", "isolation",
     "        if (function->IsBridge) {", "        if (0) {"),
    ("group-with-its-own-bridge", "isolation",
     "        if (function->IsBridge) {", "        if (function->IsBridge && function != device) {"),
    ("group-across-slots", "isolation",
     "        if (function->Bus == device->Bus && function->Slot == device->Slot) {",
     "        if (function->Bus == device->Bus) {"),
    ("group-across-buses", "isolation",
     "        if (function->Bus == device->Bus && function->Slot == device->Slot) {",
     "        if (function->Slot == device->Slot) {"),
    ("group-unsorted", "isolation",
     "        function = functions[i];", "        function = functions[PCI_FUNCTION_GROUP_MAX - 1 - i];"),
    ("group-misses-function-7", "isolation",
     "    for (unsigned int i = 0; i < PCI_FUNCTION_GROUP_MAX; i++) {",
     "    for (unsigned int i = 0; i < PCI_FUNCTION_GROUP_MAX - 1; i++) {"),
    # The DMA description of a member (__PciDescribeGroup)
    ("describe-translated-alone", "device",
     "    if (routeKind == DmDmaRouteKindTranslated) {", "    if (0) {"),
    ("describe-direct-group", "device",
     "    if (routeKind == DmDmaRouteKindTranslated) {", "    if (1) {"),
    ("describe-host-is-the-function", "device",
     "    description->HostId = group->Members[0]->DeviceId;", "    description->HostId = device->DeviceId;"),
    ("describe-host-is-the-last-member", "device",
     "    description->HostId = group->Members[0]->DeviceId;",
     "    description->HostId = group->Members[group->Count - 1]->DeviceId;"),
    ("describe-member-without-id", "device",
     "        if (member->DeviceId == UUID_INVALID) {", "        if (device->DeviceId == UUID_INVALID) {"),
    ("describe-function-as-other-member", "device",
     "        if (member != device) {", "        if (1) {"),
    ("describe-member-requester", "device",
     "                .RequesterId = __PciRequesterId(member)", "                .RequesterId = __PciRequesterId(device)"),
    ("describe-member-device", "device",
     "                .DeviceId = member->DeviceId,", "                .DeviceId = device->DeviceId,"),
    # The DMA stop of a group (__PciStopDma)
    ("stop-host-function-only", "device",
     "        PciHostIsTranslated(device->Host) ? DmDmaRouteKindTranslated : DmDmaRouteKindDirect,",
     "        DmDmaRouteKindDirect,"),
    ("stop-group-on-direct-host", "device",
     "        PciHostIsTranslated(device->Host) ? DmDmaRouteKindTranslated : DmDmaRouteKindDirect,",
     "        DmDmaRouteKindTranslated,"),
    ("stop-ends-at-first-failure", "device",
     "            status = memberStatus;\n", "            status = memberStatus;\n            break;\n"),
    ("stop-last-member-decides", "device",
     "        if (memberStatus != OS_EOK) {\n            status = memberStatus;\n        }\n",
     "        status = memberStatus;\n"),
    ("stop-member-with-handler", "device",
     "        status = __PciCheckCanStopDma(group.Members[i]);", "        status = OS_EOK;"),
    ("stop-unknown-group-is-final", "device",
     "device->Host->Identification.Segment, device->Bus, device->Slot, device->Function, status);\n"
     "        return OS_EDEVFAULT;\n    }\n\n    for (",
     "device->Host->Identification.Segment, device->Bus, device->Slot, device->Function, status);\n"
     "        return status;\n    }\n\n    for ("),
    ("stop-group-outside-lock", "device",
     "    PciCriticalSectionEnter();\n    status = __PciReadDmaGroup(\n        device,\n"
     "        PciHostIsTranslated(device->Host) ? DmDmaRouteKindTranslated : DmDmaRouteKindDirect,\n"
     "        &group\n    );\n    PciCriticalSectionLeave();\n",
     "    status = __PciReadDmaGroup(\n        device,\n"
     "        PciHostIsTranslated(device->Host) ? DmDmaRouteKindTranslated : DmDmaRouteKindDirect,\n"
     "        &group\n    );\n"),
    # ACS enabling
    ("enable-unreported-bits", "isolation",
     "wanted = capabilities & PCI_ACS_ISOLATION_BITS;",
     "wanted = PCI_ACS_ISOLATION_BITS;"),
    ("enable-drops-other-bits", "isolation",
     "        control | wanted\n    );",
     "        wanted\n    );"),
    ("enable-always-writes", "isolation",
     "    if ((control & wanted) == wanted) {\n        return OS_EOK;\n    }\n",
     ""),
    ("enable-readback", "isolation",
     "if (readback == 0xFFFF || (readback & wanted) != wanted) {",
     "if (0) {"),
    ("enable-unreadable-registers", "isolation",
     "    if (capabilities == 0xFFFF || control == 0xFFFF) {\n        WARNING(\"PciDeviceEnableAcs",
     "    if (0) {\n        WARNING(\"PciDeviceEnableAcs"),
    ("enable-truncated-capability", "isolation",
     "    if (offset > PCI_EXPRESS_CONFIG_SPACE_SIZE - PCI_ACS_REGISTERS_END) {\n        WARNING(\"PciDeviceEnableAcs",
     "    if (0) {\n        WARNING(\"PciDeviceEnableAcs"),
]

names = []
for name, kind, before, after in mutations:
    source = sources[kind]
    if source.count(before) != 1:
        raise SystemExit(f"mutation anchor count {source.count(before)} != 1 for {name}")
    (output / f"{name}-{kind}.c").write_text(source.replace(before, after))
    names.append(f"{name}:{kind}")

(output / "mutations.txt").write_text("\n".join(names) + "\n")
PYTHON

rejected=0
while IFS=: read -r name kind; do
    case $kind in
        config) macro=CONFIG_SOURCE ;;
        isolation) macro=ISOLATION_SOURCE ;;
        device) macro=PCI_DEVICE_SOURCE ;;
    esac
    extra=("-D$macro=\"$temporary/$name-$kind.c\"")
    # A mutation that does not compile proves nothing, so a build failure
    # stops the run instead of counting as rejected.
    if ! clang "${flags[@]}" "${extra[@]}" "$root/testing/firmware/pci_isolation_test.c" -o "$temporary/$name"; then
        echo "Mutation did not compile: $name" >&2
        exit 1
    fi
    if output=$("$temporary/$name" 2>&1); then
        echo "Mutation survived: $name" >&2
        exit 1
    fi
    if ! grep -Eq '^line [0-9]+:' <<<"$output" || grep -Eq 'Sanitizer|runtime error:' <<<"$output"; then
        echo "Mutation crashed instead of failing a check: $name" >&2
        echo "$output" >&2
        exit 1
    fi
    echo "PCI isolation mutation rejected: $name"
    rejected=$((rejected + 1))
done < "$temporary/mutations.txt"
echo "PCI isolation: $rejected mutations rejected"
