#!/usr/bin/env bash
# Host test of configuration access by segment and bus in deviced
# (PciConfigRead and PciConfigWrite in bus/pci/config.c, PciFindHost in
# bus/pci/host.c), which the AML handler of PCI_Config regions uses, and of
# the lock of the legacy configuration ports (bus/pci/hosts/legacy.c). It also
# checks what each host says about a read across a link that is down. It runs
# pci_host_test.c in its --config-access-only mode (pci_config_access_test.inc),
# built once without and once with the legacy ports. firmware/test.sh runs the
# whole of pci_host_test.c. With --mutation-check, each mutation below is
# applied to a private copy of its source, and the test must stop at a CHECK
# for every one of them. The working tree is never changed.
set -euo pipefail
mutation_check=0
if [[ ${1:-} == --mutation-check && $# == 1 ]]; then
    mutation_check=1
elif [[ $# != 0 ]]; then
    echo "Usage: $0 [--mutation-check]" >&2
    exit 2
fi
root=$(cd "$(dirname "$0")/../.." && pwd)
temporary=$(mktemp -d -t vali-pci-config-access-XXXXXX)
trap 'rm -rf "$temporary"' EXIT
flags=(-std=c11 -fms-extensions -DKERNELAPI= -DKERNELABI= '-DSERVICEAPI=static inline' -DSERVICEABI=
       -D__time64_t=int64_t -DNDEBUG -DVALI -Wno-macro-redefined
       -ffunction-sections -fdata-sections -Wl,--gc-sections
       -fsanitize=address,undefined -g)
for include in librt/libfdt/include kernel/include boot/include librt/libc/include librt/libos/include \
               librt/libddk/system/include librt/libds/include librt/libgracht/include \
               librt/libacpi/source/include services/deviced services/deviced/include; do
    flags+=(-I "$root/$include")
done
clang "${flags[@]}" "$root/testing/firmware/pci_host_test.c" -o "$temporary/access"
"$temporary/access" --config-access-only
clang "${flags[@]}" -D__OSCONFIG_HAS_LEGACY_PCI "$root/testing/firmware/pci_host_test.c" -o "$temporary/access-legacy"
"$temporary/access-legacy" --config-access-only

if [[ $mutation_check == 1 ]]; then
    python3 - "$root" "$temporary" <<'PYTHON'
from pathlib import Path
import sys

root = Path(sys.argv[1])
output = Path(sys.argv[2])
# (name, source macro, source, text, replacement). Mutations whose name starts
# with legacy- are built with the legacy ports.
mutations = (
    ("removing-host-used", "PCI_HOST_SOURCE", "services/deviced/bus/pci/host.c",
     "        if (host->Status.State == PciHostRemoving || host->Operations == NULL || !host->IoAcquired) {",
     "        if (host->Operations == NULL || !host->IoAcquired) {"),
    ("released-host-used", "PCI_HOST_SOURCE", "services/deviced/bus/pci/host.c",
     "        if (host->Status.State == PciHostRemoving || host->Operations == NULL || !host->IoAcquired) {",
     "        if (host->Status.State == PciHostRemoving || host->Operations == NULL) {"),
    ("bus-range-ignored", "PCI_HOST_SOURCE", "services/deviced/bus/pci/host.c",
     "        if (host->Identification.Segment != segment ||\n"
     "            bus < host->Identification.BusStart || bus > host->Identification.BusEnd) {",
     "        if (host->Identification.Segment != segment) {"),
    ("segment-ignored", "PCI_HOST_SOURCE", "services/deviced/bus/pci/host.c",
     "        if (host->Identification.Segment != segment ||\n            bus < host->Identification.BusStart",
     "        if (0 ||\n            bus < host->Identification.BusStart"),
    ("no-critical-section", "PCI_CONFIG_SOURCE", "services/deviced/bus/pci/config.c",
     "    PciCriticalSectionEnter();\n    host = PciFindHost(segment, bus);",
     "    host = PciFindHost(segment, bus);"),
    ("register-limit-ignored", "PCI_CONFIG_SOURCE", "services/deviced/bus/pci/config.c",
     "    if (reg >= limit || width > limit - reg) {\n        PciCriticalSectionLeave();\n        return OS_ENOTSUPPORTED;",
     "    if (0) {\n        PciCriticalSectionLeave();\n        return OS_ENOTSUPPORTED;"),
    ("alignment-ignored", "PCI_CONFIG_SOURCE", "services/deviced/bus/pci/config.c",
     "        (width != 1 && width != 2 && width != 4) || (reg & (width - 1)) != 0) {",
     "        (width != 1 && width != 2 && width != 4)) {"),
    ("slot-ignored", "PCI_CONFIG_SOURCE", "services/deviced/bus/pci/config.c",
     "    if (slot >= PCI_DEVICES_PER_BUS || function >= PCI_FUNCTIONS_PER_DEVICE ||",
     "    if (function >= PCI_FUNCTIONS_PER_DEVICE ||"),
    ("write-goes-nowhere", "PCI_CONFIG_SOURCE", "services/deviced/bus/pci/config.c",
     "        host->Operations->Write(host, bus, slot, function, reg, *value, width);\n", ""),
    ("read-value-lost", "PCI_CONFIG_SOURCE", "services/deviced/bus/pci/config.c",
     "    if (status == OS_EOK) {\n        *valueOut = value;\n    }", "    (void)value;"),
    ("legacy-read-unlocked", "PCI_LEGACY_SOURCE", "services/deviced/bus/pci/hosts/legacy.c",
     "    status = mtx_lock(&g_legacyPortLock);\n    if (status != thrd_success) {\n"
     "        ERROR(\"__LegacyRead",
     "    status = thrd_success;\n    if (status != thrd_success) {\n"
     "        ERROR(\"__LegacyRead"),
    ("legacy-write-unlocked", "PCI_LEGACY_SOURCE", "services/deviced/bus/pci/hosts/legacy.c",
     "    lockStatus = mtx_lock(&g_legacyPortLock);",
     "    lockStatus = thrd_success;"),
    ("legacy-unlocked-before-data", "PCI_LEGACY_SOURCE", "services/deviced/bus/pci/hosts/legacy.c",
     "    __LegacySelect(host, bus, slot, function, reg);\n"
     "    value = DeviceIoRead(&host->IoSpace, __LEGACY_DATA_PORT(reg, width), width);\n\n"
     "    status = mtx_unlock(&g_legacyPortLock);",
     "    __LegacySelect(host, bus, slot, function, reg);\n    status = mtx_unlock(&g_legacyPortLock);\n"
     "    value = DeviceIoRead(&host->IoSpace, __LEGACY_DATA_PORT(reg, width), width);\n"),
    ("legacy-down-link-unknown", "PCI_LEGACY_SOURCE", "services/deviced/bus/pci/hosts/legacy.c",
     "    bus->DownLinkRead = PciHostDownLinkReadsOnes;\n", ""),
    ("legacy-mcfg-down-link-unknown", "PCI_DISCOVERY_ECAM_SOURCE", "services/deviced/bus/pci/discovery-ecam.c",
     "        configuration.DownLinkRead = PciHostDownLinkReadsOnes;\n", ""),
    ("legacy-device-tree-down-link", "PCI_DISCOVERY_ECAM_SOURCE", "services/deviced/bus/pci/discovery-ecam.c",
     "    if (firmwareHost == NULL) {", "    if (1) {"),
    ("mcfg-down-link-without-ports", "PCI_DISCOVERY_ECAM_SOURCE", "services/deviced/bus/pci/discovery-ecam.c",
     "        .DownLinkRead = PciHostDownLinkUnknown,", "        .DownLinkRead = PciHostDownLinkReadsOnes,"),
    ("ecam-down-link-dropped", "PCI_ECAM_SOURCE", "services/deviced/bus/pci/hosts/ecam.c",
     "    host->DownLinkRead = configuration->DownLinkRead;\n", ""),
)
names = []
for name, macro, path, before, after in mutations:
    source = (root / path).read_text()
    if source.count(before) != 1:
        raise SystemExit(f"mutation anchor missing: {name}")
    (output / f"{name}.c").write_text(source.replace(before, after))
    names.append(f"{name} {macro}")
(output / "names").write_text("\n".join(names) + "\n")
PYTHON
    count=0
    while read -r mutation macro; do
        legacy=()
        if [[ $mutation == legacy-* ]]; then
            legacy=(-D__OSCONFIG_HAS_LEGACY_PCI)
        fi
        clang "${flags[@]}" "${legacy[@]}" "-D$macro=\"$temporary/$mutation.c\"" \
            "$root/testing/firmware/pci_host_test.c" -o "$temporary/$mutation"
        if "$temporary/$mutation" --config-access-only > "$temporary/$mutation.log" 2>&1; then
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
        count=$((count + 1))
    done < "$temporary/names"
    echo "$count mutations rejected"
fi
