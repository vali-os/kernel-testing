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
               librt/libddk/system/include librt/libds/include librt/libgracht/include \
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
     "    if (device->IsBridge) {\n        return;\n    }\n\n    PciCriticalSectionEnter();\n",
     "    PciCriticalSectionEnter();\n"),
    ("translated-bus-master-kept", "scan",
     "settings & (uint16_t)~PCI_COMMAND_BUSMASTER",
     "settings"),
    ("attach-before-placement", "scan",
     "!device->IsBridge && __HasBarsToPlace(device)) {",
     "!device->IsBridge && 0) {"),
    ("fixed-host-deferred", "scan",
     "    if (device->Host->Resources.Policy != PciHostWindowsAssignable) {\n        return 0;\n    }\n",
     ""),
    ("filled-host-not-deferred", "scan",
     "    if (device->Host->Resources.Policy == PciHostWindowsKeepAndFill) {\n        return 1;\n    }\n",
     ""),
    ("rom-left-on", "scan",
     "    if (device->Host->AcpiRootId != 0) {\n        __PciDisableRom(device);", "    if (0) {\n        __PciDisableRom(device);"),
    ("rom-on-every-host", "scan",
     "    if (device->Host->AcpiRootId != 0) {\n        __PciDisableRom(device);", "    if (1) {\n        __PciDisableRom(device);"),
    ("rom-offset-of-a-device", "scan", "offset = PCI_BRIDGE_ROM_OFFSET;", "offset = PCI_ROM_OFFSET;"),
    ("rom-offset-of-a-bridge", "scan", "offset = PCI_ROM_OFFSET;", "offset = PCI_BRIDGE_ROM_OFFSET;"),
    ("rom-header-not-masked", "scan", "switch (device->Header->HeaderType & PCI_HEADER_TYPE_MASK) {",
     "switch (device->Header->HeaderType) {"),
    ("rom-of-cardbus", "scan", "            // The other header types have no such register.\n            return;",
     "            offset = PCI_ROM_OFFSET;\n            break;"),
    ("rom-that-is-off-written", "scan", "value == PCI_BAR_READ_FAILED || !(value & PCI_ROM_ENABLE)", "value == PCI_BAR_READ_FAILED"),
    ("rom-that-does-not-answer-written", "scan", "value == PCI_BAR_READ_FAILED || !(value & PCI_ROM_ENABLE)",
     "!(value & PCI_ROM_ENABLE)"),
    ("rom-address-cleared", "scan", "offset, value & ~PCI_ROM_ENABLE);", "offset, 0);"),
    ("rom-without-section", "scan",
     "    PciCriticalSectionEnter();\n    value = PciRead32(host, device->Bus, device->Slot, device->Function, offset);",
     "    value = PciRead32(host, device->Bus, device->Slot, device->Function, offset);",
     "        PciCriticalSectionLeave();\n        return;\n    }\n    PciWrite32(host, device->Bus, device->Slot, device->Function, offset, value",
     "        return;\n    }\n    PciWrite32(host, device->Bus, device->Slot, device->Function, offset, value",
     "    PciCriticalSectionLeave();\n\n    if (readback & PCI_ROM_ENABLE) {", "    if (readback & PCI_ROM_ENABLE) {"),
    ("rom-off-keeps-section", "scan",
     "        PciCriticalSectionLeave();\n        return;\n    }\n    PciWrite32(host, device->Bus, device->Slot, device->Function, offset, value",
     "        return;\n    }\n    PciWrite32(host, device->Bus, device->Slot, device->Function, offset, value"),
    ("rom-not-read-back", "scan", "    if (readback & PCI_ROM_ENABLE) {", "    if (0) {"),
    ("deferred-status-cleared", "scan",
     "        device->AttachmentStatus = OS_EBUSY;\n    } else if",
     "        device->AttachmentStatus = OS_EOK;\n    } else if"),
    ("link-checked-on-every-host", "scan",
     "if (bridge->Host->DownLinkRead == PciHostDownLinkUnknown && !__PciLinkIsUp(bridge)) {",
     "if (!__PciLinkIsUp(bridge)) {"),
    ("link-checked-on-no-host", "scan",
     "if (bridge->Host->DownLinkRead == PciHostDownLinkUnknown && !__PciLinkIsUp(bridge)) {",
     "if (0) {"),
    ("class-not-passed-on", "scan",
     "    resources.Base.Class = device->Header->Class;\n",
     ""),
    ("acs-without-section", "scan",
     "    PciCriticalSectionEnter();\n    status = PciDeviceEnableAcs(device);\n    PciCriticalSectionLeave();\n",
     "    status = PciDeviceEnableAcs(device);\n"),
    ("bus-mastering-section-after-read", "scan",
     "    PciCriticalSectionEnter();\n    settings = PciRead16(host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET);\n",
     "    settings = PciRead16(host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET);\n    PciCriticalSectionEnter();\n"),
    ("intx-section-after-read", "scan",
     "        PciCriticalSectionEnter();\n        pciSettings = PciRead16(device->Host, bus, slot, function, PCI_COMMAND_OFFSET);\n",
     "        pciSettings = PciRead16(device->Host, bus, slot, function, PCI_COMMAND_OFFSET);\n        PciCriticalSectionEnter();\n"),
    ("handled-function-section-after-read", "scan",
     "        PciCriticalSectionEnter();\n        settings = PciRead16(device->Host, bus, slot, function, PCI_COMMAND_OFFSET);\n",
     "        settings = PciRead16(device->Host, bus, slot, function, PCI_COMMAND_OFFSET);\n        PciCriticalSectionEnter();\n"),
    ("bus-numbers-without-section", "scan",
     "    PciCriticalSectionEnter();\n    numbers = PciRead32(",
     "    numbers = PciRead32(",
     "        PciCriticalSectionLeave();\n        WARNING(\"__PciWriteBusNumbers: bus numbers",
     "        WARNING(\"__PciWriteBusNumbers: bus numbers",
     "    PciCriticalSectionLeave();\n    if ((readback",
     "    if ((readback"),
    ("unreadable-command-keeps-section", "scan",
     "        PciCriticalSectionLeave();\n        WARNING(\"__PciPrepareTranslatedFunction: command",
     "        WARNING(\"__PciPrepareTranslatedFunction: command"),
    ("unreadable-bus-numbers-keep-section", "scan",
     "        PciCriticalSectionLeave();\n        WARNING(\"__PciWriteBusNumbers: bus numbers",
     "        WARNING(\"__PciWriteBusNumbers: bus numbers"),
    # The value after -1 is 0, so a zeroed host reads as all ones.
    ("zeroed-host-reads-ones", "host",
     "PciHostDownLinkUnknown = 0,",
     "PciHostDownLinkUnknown = -1,"),
]

names = []
for name, kind, *changes in mutations:
    source = sources[kind]
    for before, after in zip(changes[::2], changes[1::2]):
        if source.count(before) != 1:
            raise SystemExit(f"mutation anchor count {source.count(before)} != 1 for {name}")
        source = source.replace(before, after)
    if kind == "host":
        # A header is swapped through the include path, so it keeps its name.
        path = output / f"{name}-{kind}/bus/pci/host.h"
        path.parent.mkdir(parents=True)
    else:
        path = output / f"{name}-{kind}.c"
    path.write_text(source)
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
