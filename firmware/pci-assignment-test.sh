#!/usr/bin/env bash
# Host test of the BAR assigner (bus/pci/bar-assignment.c) and of the BAR probe
# (bus/pci/bars.c) in deviced. With --mutation-check, each mutation below is
# applied to a private copy of its source, and the test of that source must stop
# at a CHECK for every one of them.
set -euo pipefail
mutation_check=0
if [[ ${1:-} == --mutation-check && $# == 1 ]]; then
    mutation_check=1
elif [[ $# != 0 ]]; then
    echo "Usage: $0 [--mutation-check]" >&2
    exit 2
fi
root=$(cd "$(dirname "$0")/../.." && pwd)
temporary=$(mktemp -d -t vali-pci-assignment-XXXXXX)
trap 'rm -rf "$temporary"' EXIT
flags=(-std=c11 -fms-extensions -DKERNELAPI= -DKERNELABI= '-DSERVICEAPI=static inline' -DSERVICEABI=
       -D__time64_t=int64_t -DNDEBUG -Wno-macro-redefined
       -ffunction-sections -fdata-sections -Wl,--gc-sections
       -fsanitize=address,undefined -g)
for include in librt/libfdt/include kernel/include boot/include librt/libc/include librt/libos/include \
               librt/libddk/system/include librt/libds/include librt/libgracht/include \
               librt/libacpi/source/include services/deviced services/deviced/include; do
    flags+=(-I "$root/$include")
done
clang "${flags[@]}" -DVALI "$root/testing/firmware/pci_assignment_test.c" -o "$temporary/test"
"$temporary/test"
clang "${flags[@]}" -DVALI "$root/testing/firmware/pci_bar_probe_test.c" -o "$temporary/probe"
"$temporary/probe"

if [[ $mutation_check == 1 ]]; then
    python3 - "$root" "$temporary" <<'PYTHON'
from pathlib import Path
import sys

pci = Path(sys.argv[1]) / "services/deviced/bus/pci"
output = Path(sys.argv[2])
mutations = (
    ("unplaced-bar-stops-host",
     "            PciCriticalSectionEnter();\n            status = __GiveUpBar(device, i, status);\n"
     "            PciCriticalSectionLeave();\n            if (status != OS_EOK) {\n",
     "            if (status != OS_EOK) {\n"),
    ("decoding-left-on", "    if (command & decoding) {\n        command &=", "    if (0) {\n        command &="),
    ("wrong-kind-turned-off", "io ? PCI_COMMAND_PORTIO : PCI_COMMAND_MMIO;", "io ? PCI_COMMAND_MMIO : PCI_COMMAND_PORTIO;"),
    ("both-kinds-turned-off", "        command &= ~decoding;", "        command &= ~(PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO);"),
    ("decoding-not-read-back", "        if (readback != command) {", "        if (0) {"),
    ("unplaced-bar-reserves-its-address", "bar->State != PciBarAbsent && bar->State != PciBarUnplaced &&", "bar->State != PciBarAbsent &&"),
    ("placement-report-at-error-level", 'DEBUG("PCI placement host window', 'ERROR("PCI placement host window'),
    ("kind-ignored-in-answer", "bars[i].State == PciBarUnplaced && (bars[i].Space == PciAddressIo) == (io != 0)",
     "bars[i].State == PciBarUnplaced"),
    ("unknown-configuration-goes-on",
     "            if (device->Host->Status.State == PciHostConfigurationUnknown) {\n                return OS_EUNKNOWN;",
     "            if (0) {\n                return OS_EUNKNOWN;"),
    ("prefetchable-bridge-window-unused", "    if (!behindBridge || bar->Space != PciAddressMemory64 ||",
     "    if (1 || !behindBridge || bar->Space != PciAddressMemory64 ||"),
    ("prefetchable-bridge-window-first",
     "((window->Attributes & PCI_WINDOW_PREFETCHABLE) ? PciBridgeWindowPrefetchable : PciBridgeWindowMemory);",
     "((bar->Attributes & PCI_BAR_MEMORY_PREFETCHABLE) ? PciBridgeWindowPrefetchable : PciBridgeWindowMemory);"),
    ("prefetchable-bridge-window-for-32-bit",
     "    if (!behindBridge || bar->Space != PciAddressMemory64 ||\n", "    if (!behindBridge ||\n"),
    ("prefetchable-bridge-window-for-plain-bar",
     " bar->Space != PciAddressMemory64 ||\n        !(bar->Attributes & PCI_BAR_MEMORY_PREFETCHABLE)) {",
     " bar->Space != PciAddressMemory64) {"),
    ("missing-bridge-window-used", "            bridgeRange.Base == 0) {", "            0) {"),
    ("prefetchable-host-window-at-0-closed",
     "!(window->Attributes & PCI_WINDOW_PREFETCHABLE) &&\n            bridgeRange.Base == 0) {",
     "bridgeRange.Base == 0) {"),
    ("keep-only-window-filled", "    if (window->Attributes & PCI_WINDOW_KEEP_ONLY) {", "    if (0) {"),
    ("stuck-command-goes-on", "    if (host->Resources.Policy == PciHostWindowsAssignable) {\n        ERROR", "    if (0) {\n        ERROR"),
    ("stuck-command-not-noticed", "    if (commandReadback != disabled) {", "    if (0) {"),
    ("undone-command-not-checked", "        if (commandReadback != command) {\n            __SetConfigurationUnknown(device, index, \"the command register could not be restored\");",
     "        if (0) {\n            __SetConfigurationUnknown(device, index, \"the command register could not be restored\");"),
    ("command-after-assignment-not-checked", "    if (commandReadback != command) {\n        PciWrite16", "    if (0) {\n        PciWrite16"),
    ("bar-written-without-section",
     "            PciCriticalSectionEnter();\n            status = __ProgramBar(device, i, address);\n"
     "            PciCriticalSectionLeave();\n",
     "            status = __ProgramBar(device, i, address);\n"),
    ("bar-given-up-without-section",
     "            PciCriticalSectionEnter();\n            status = __GiveUpBar(device, i, status);\n"
     "            PciCriticalSectionLeave();\n",
     "            status = __GiveUpBar(device, i, status);\n"),
)
# The same for bars.c, tested by pci_bar_probe_test.c.
probe_mutations = (
    ("probe-without-section", "    PciCriticalSectionEnter();\n", "",
     "    PciCriticalSectionLeave();\n", ""),
    ("probe-section-after-command-read", "    PciCriticalSectionEnter();\n", "",
     "        PciWrite16(bus, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET,\n            command & ~",
     "        PciCriticalSectionEnter();\n"
     "        PciWrite16(bus, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET,\n            command & ~"),
    ("probe-host-bridge-decoding-off", "device->Base.Class == PCI_CLASS_BRIDGE &&", "0 &&"),
    ("probe-every-bridge-decodes", "        device->Base.Subclass == PCI_BRIDGE_SUBCLASS_HOST;", "        1;"),
    ("probe-class-ignored", "device->Base.Class == PCI_CLASS_BRIDGE &&", "1 &&"),
    ("probe-cardbus-as-device", "        return PCI_CARDBUS_BAR_COUNT;", "        return PCI_BAR_COUNT;"),
    ("probe-cardbus-multifunction", "(headerType & PCI_HEADER_TYPE_MASK) == PCI_HEADER_TYPE_CARDBUS",
     "headerType == PCI_HEADER_TYPE_CARDBUS"),
)


def write(name, source, *changes):
    for before, after in zip(changes[::2], changes[1::2]):
        if source.count(before) != 1:
            raise SystemExit(f"mutation anchor missing: {name}")
        source = source.replace(before, after)
    (output / f"{name}.c").write_text(source)


names = []
for name, *changes in mutations:
    write(name, (pci / "bar-assignment.c").read_text(), *changes)
    names.append(f"{name} PCI_ASSIGNMENT_SOURCE pci_assignment_test.c")
for name, *changes in probe_mutations:
    write(name, (pci / "bars.c").read_text(), *changes)
    names.append(f"{name} PCI_BARS_SOURCE pci_bar_probe_test.c")
(output / "names").write_text("\n".join(names) + "\n")
PYTHON
    while read -r mutation macro fixture; do
        clang "${flags[@]}" -DVALI "-D$macro=\"$temporary/$mutation.c\"" \
            "$root/testing/firmware/$fixture" -o "$temporary/$mutation"
        if timeout 60 "$temporary/$mutation" > "$temporary/$mutation.log" 2>&1; then
            echo "Mutation survived: $mutation" >&2
            exit 1
        fi
        if ! grep -Eq '^line [0-9]+:' "$temporary/$mutation.log"; then
            cat "$temporary/$mutation.log" >&2
            echo "Mutation did not reach a test assertion: $mutation" >&2
            exit 1
        fi
        echo "Mutation rejected: $mutation | $(grep -E '^line [0-9]+:' "$temporary/$mutation.log")"
    done < "$temporary/names"
fi
