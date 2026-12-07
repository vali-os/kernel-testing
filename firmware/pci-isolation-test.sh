#!/usr/bin/env bash
# Host test of PciFindExtendedCapability, the bridge and ACS rules of
# PciDeviceCheckIsolation (with its table of Root Ports that isolate without
# an ACS capability) and PciDeviceEnableAcs in services/deviced/bus/pci.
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
               librt/libddk/include librt/libds/include librt/libgracht/include \
               librt/libacpi/source/include services/deviced services/deviced/include; do
    flags+=(-I "$root/$include")
done

# The production sources must also build on their own, outside the test.
for source in config isolation; do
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
    ("function-never-checked", "isolation",
     "    if (multifunction) {\n        // A function that is not a bridge",
     "    if (0) {\n        // A function that is not a bridge"),
    ("function-always-checked", "isolation",
     "    if (multifunction) {\n        // A function that is not a bridge",
     "    if (1) {\n        // A function that is not a bridge"),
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
     "    if (capabilities == 0xFFFF || control == 0xFFFF) {\n        WARNING(\"PciDeviceCheckIsolation",
     "    if (0) {\n        WARNING(\"PciDeviceCheckIsolation"),
    ("check-truncated-capability", "isolation",
     "    if (offset > PCI_EXPRESS_CONFIG_SPACE_SIZE - PCI_ACS_REGISTERS_END) {\n        WARNING(\"PciDeviceCheckIsolation",
     "    if (0) {\n        WARNING(\"PciDeviceCheckIsolation"),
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
     "status = __PciCheckAcs(device, device, type, \"function\");",
     "status = __PciCheckAcs(device, device, PCI_EXPRESS_TYPE_ROOT_PORT, \"function\");"),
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
     "DEBUG(\"PciDeviceCheckIsolation",
     "TRACE(\"PciDeviceCheckIsolation"),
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
    if [[ $kind == config ]]; then
        extra=("-DCONFIG_SOURCE=\"$temporary/$name-$kind.c\"")
    else
        extra=("-DISOLATION_SOURCE=\"$temporary/$name-$kind.c\"")
    fi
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
