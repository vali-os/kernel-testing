#!/usr/bin/env bash
# Host test of PciFindCapability, PCIe link and slot scanning, pending bridge
# bus numbering, scan recovery, and the ACS and bus mastering setup on hosts
# with translated DMA in services/deviced/bus/pci. With --mutation-check, each
# listed mutation must fail a test assertion.
set -euo pipefail

mutation_check=0
if [[ ${1:-} == --mutation-check && $# == 1 ]]; then
    mutation_check=1
elif [[ $# != 0 ]]; then
    echo "Usage: $0 [--mutation-check]" >&2
    exit 2
fi

root=$(cd "$(dirname "$0")/../.." && pwd)
temporary=$(mktemp -d -t vali-pci-link-scan-XXXXXX)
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

clang "${flags[@]}" "$root/testing/firmware/pci_link_scan_test.c" -o "$temporary/test"
"$temporary/test"

if [[ $mutation_check == 0 ]]; then
    exit 0
fi

python3 - "$root" "$temporary" <<'PYTHON'
from pathlib import Path
import sys

root = Path(sys.argv[1])
output = Path(sys.argv[2])
config_src = (root / "services/deviced/bus/pci/config.c").read_text()
scan_src = (root / "services/deviced/bus/pci/scan.c").read_text()
host_src = (root / "services/deviced/bus/pci/host.h").read_text()
sources = {"config": config_src, "scan": scan_src, "host": host_src}

mutations = [
    ("capability-status-bit", "config",
     "!(status & PCI_STATUS_CAPABILITIES_LIST)", "0"),
    ("capability-header-type", "config",
     "headerType != PCI_HEADER_TYPE_NORMAL && headerType != PCI_HEADER_TYPE_BRIDGE", "0"),
    ("capability-pointer-mask", "config",
     "offset &= (uint8_t)~PCI_CAPABILITY_LIST_ALIGNMENT_MASK;", ""),
    ("capability-dead-read", "config",
     "if (capabilityId == 0xFF) {", "if (0) {"),
    ("link-single-slot", "scan",
     "if (type == PCI_EXPRESS_TYPE_ROOT_PORT || type == PCI_EXPRESS_TYPE_DOWNSTREAM_PORT) {\n        return 1;\n    }",
     ""),
    ("truncated-pcie-capability", "scan",
     "if (offset > PCI_CONFIG_SPACE_SIZE - PCI_EXPRESS_LINK_REGISTERS_END) {",
     "if (0) {"),
    ("dll-active-check", "scan",
     "up = (linkStatus & PCI_EXPRESS_LINK_DLL_ACTIVE) != 0;",
     "up = 1;"),
    ("non-dll-training-check", "scan",
     "!(linkStatus & PCI_EXPRESS_LINK_TRAINING) && ",
     ""),
    ("bus-write-readback", "scan",
     "if ((readback & ~PCI_BRIDGE_LATENCY_TIMER_MASK) != (numbers & ~PCI_BRIDGE_LATENCY_TIMER_MASK)) {",
     "if (0) {"),
    ("incomplete-scan-guard", "scan",
     "while (host->Status.State == PciHostReady &&\n           (bridge = __PciNextPendingBridge(host, NULL)) != NULL) {",
     "while ((bridge = __PciNextPendingBridge(host, NULL)) != NULL) {"),
    ("sizing-subtree-guard", "scan",
     "    while (host->Status.State == PciHostReady &&\n           (child = __PciNextPendingBridge(host, bridge)) != NULL) {\n        __PciNumberBridge(child);\n    }\n    if (host->Status.State != PciHostReady) {\n        return;\n    }",
     "    while ((child = __PciNextPendingBridge(host, bridge)) != NULL) {\n        __PciNumberBridge(child);\n    }"),
    ("subordinate-shrink", "scan",
     "if (highest != end) {",
     "if (0) {"),
    ("translated-preparation-skipped", "scan",
     "    if (PciHostIsTranslated(device->Host)) {\n        __PciPrepareTranslatedFunction(device);",
     "    if (0) {\n        __PciPrepareTranslatedFunction(device);"),
    ("direct-host-prepared", "scan",
     "    if (PciHostIsTranslated(device->Host)) {\n        __PciPrepareTranslatedFunction(device);",
     "    if (1) {\n        __PciPrepareTranslatedFunction(device);"),
    ("translated-acs-skipped", "scan",
     "    status = PciDeviceEnableAcs(device);\n",
     "    status = OS_EOK;\n"),
    ("translated-bridge-bus-master-cleared", "scan",
     "    if (device->IsBridge) {\n        return;\n    }\n\n    settings = PciRead16(",
     "    settings = PciRead16("),
    ("translated-bus-master-kept", "scan",
     "settings & (uint16_t)~PCI_COMMAND_BUSMASTER",
     "settings"),
    ("attach-before-placement", "scan",
     "!device->IsBridge && __HasBarsToPlace(device)) {",
     "!device->IsBridge && 0) {"),
    ("fixed-host-deferred", "scan",
     "    if (device->Host->Resources.Policy != PciHostWindowsAssignable) {\n        return 0;\n    }\n",
     ""),
    ("deferred-status-cleared", "scan",
     "        device->AttachmentStatus = OS_EBUSY;\n    } else if",
     "        device->AttachmentStatus = OS_EOK;\n    } else if"),
    ("link-checked-on-every-host", "scan",
     "if (bridge->Host->DownLinkRead == PciHostDownLinkUnknown && !__PciLinkIsUp(bridge)) {",
     "if (!__PciLinkIsUp(bridge)) {"),
    ("link-checked-on-no-host", "scan",
     "if (bridge->Host->DownLinkRead == PciHostDownLinkUnknown && !__PciLinkIsUp(bridge)) {",
     "if (0) {"),
    # The value after -1 is 0, so a zeroed host reads as all ones.
    ("zeroed-host-reads-ones", "host",
     "PciHostDownLinkUnknown = 0,",
     "PciHostDownLinkUnknown = -1,"),
]

names = []
for name, kind, before, after in mutations:
    source = sources[kind]
    if source.count(before) != 1:
        raise SystemExit(f"mutation anchor count {source.count(before)} != 1 for {name}")
    if kind == "host":
        # A header is swapped through the include path, so it keeps its name.
        path = output / f"{name}-{kind}/bus/pci/host.h"
        path.parent.mkdir(parents=True)
    else:
        path = output / f"{name}-{kind}.c"
    path.write_text(source.replace(before, after))
    names.append(f"{name}:{kind}")

(output / "mutations.txt").write_text("\n".join(names) + "\n")
PYTHON

while IFS=: read -r name kind; do
    if [[ $kind == config ]]; then
        extra=("-DCONFIG_SOURCE=\"$temporary/$name-$kind.c\"")
    elif [[ $kind == host ]]; then
        extra=(-I "$temporary/$name-$kind")
    else
        extra=("-DSCAN_SOURCE=\"$temporary/$name-$kind.c\"")
    fi
    # The extra include path of a changed header must come before the others.
    clang "${extra[@]}" "${flags[@]}" "$root/testing/firmware/pci_link_scan_test.c" -o "$temporary/$name"
    if output=$("$temporary/$name" 2>&1); then
        echo "Mutation survived: $name" >&2
        exit 1
    fi
    if ! grep -Eq '^line [0-9]+:' <<<"$output" || grep -Eq 'Sanitizer|runtime error:' <<<"$output"; then
        echo "Mutation crashed instead of failing a check: $name" >&2
        echo "$output" >&2
        exit 1
    fi
    echo "PCI link scan mutation rejected: $name"
done < "$temporary/mutations.txt"
