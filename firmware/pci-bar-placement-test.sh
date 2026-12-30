#!/usr/bin/env bash
# Host test of the addresses that BARs get on an ACPI host: the search
# (bus/pci/bar-placement.c) and the writes (bus/pci/bar-assignment.c) in deviced. It
# is built for the host and for a 32-bit CPU, whose addresses end at 4 GiB. With
# --mutation-check, each mutation below is applied to a private copy of its source,
# and one of the two builds must stop at a CHECK for every one of them.
set -euo pipefail
mutation_check=0
if [[ ${1:-} == --mutation-check && $# == 1 ]]; then
    mutation_check=1
elif [[ $# != 0 ]]; then
    echo "Usage: $0 [--mutation-check]" >&2
    exit 2
fi
root=$(cd "$(dirname "$0")/../.." && pwd)
temporary=$(mktemp -d -t vali-pci-placement-XXXXXX)
trap 'rm -rf "$temporary"' EXIT
flags=(-std=c11 -fms-extensions -DKERNELAPI= -DKERNELABI= '-DSERVICEAPI=static inline' -DSERVICEABI=
       -D__time64_t=int64_t -DNDEBUG -DVALI -Wno-macro-redefined
       -ffunction-sections -fdata-sections -Wl,--gc-sections -g)
sanitize=(-fsanitize=address,undefined -fno-sanitize-recover=all)
for include in librt/libfdt/include kernel/include boot/include librt/libc/include librt/libos/include \
               librt/libddk/system/include librt/libds/include librt/libgracht/include \
               librt/libacpi/source/include services/deviced services/deviced/include; do
    flags+=(-I "$root/$include")
done
source=$root/testing/firmware/pci_bar_placement_test.c
clang "${flags[@]}" "${sanitize[@]}" "$source" -o "$temporary/test"
"$temporary/test"
clang -m32 "${flags[@]}" "$source" -o "$temporary/test32"
"$temporary/test32"

if [[ $mutation_check == 1 ]]; then
    python3 - "$root" "$temporary" <<'PYTHON'
from pathlib import Path
import sys

pci = Path(sys.argv[1]) / "services/deviced/bus/pci"
output = Path(sys.argv[2])
placement = (
    # The windows of the host.
    ("io-in-memory-window", "    if ((window->Space == PciAddressIo) != (bar->Space == PciAddressIo)) {", "    if (0) {"),
    ("keep-only-window-filled", "    if (window->Attributes & PCI_WINDOW_KEEP_ONLY) {", "    if (0) {"),
    ("plain-bar-in-prefetchable-window", "    return __IsPrefetchable(bar) || !(window->Attributes & PCI_WINDOW_PREFETCHABLE);", "    return 1;"),
    ("prefetchable-host-window-unused", "    return __IsPrefetchable(bar) || !(window", "    return !(window"),
    ("first-window-wins", "address != 0 && (lowest == 0 || address < lowest)", "address != 0 && lowest == 0"),
    ("last-window-wins", "address != 0 && (lowest == 0 || address < lowest)", "address != 0"),
    # What is in use.
    ("ranges-to-keep-out-ignored", "    if (used == NULL || used->Window",
     "    if (used == NULL) {\n        return 0;\n    }\n    if (used->Window"),
    ("other-bars-ignored", "used->Window == PciBridgeWindowCount ||\n", "0 ||\n"),
    ("other-bridges-ignored", "        !PciIsBridgeAbove(used->Device, search->Entry->Device)) {", "        0) {"),
    ("bridges-above-in-the-way", "        !PciIsBridgeAbove(used->Device, search->Entry->Device)) {", "        1) {"),
    ("own-windows-as-above", "!PciIsBridgeAbove(used->Device, search->Entry->Device)) {",
     "(used->Device != search->Entry->Device && !PciIsBridgeAbove(used->Device, search->Entry->Device))) {"),
    ("shared-part-filled", "        !PciIsBridgeAbove(used->Device, search->Entry->Device)) {",
     "        (used->Verdict != PciSetupConflict && !PciIsBridgeAbove(used->Device, search->Entry->Device))) {"),
    ("plain-bar-in-prefetchable-window-above", "used->Window == PciBridgeWindowPrefetchable && !__IsPrefetchable(search->Bar);", "0;"),
    ("prefetchable-window-above-in-the-way", "used->Window == PciBridgeWindowPrefetchable && !__IsPrefetchable(search->Bar);",
     "used->Window == PciBridgeWindowPrefetchable;"),
    # The bridges.
    ("only-nearest-bridge", "            return 0;\n        }\n    }\n    return 1;\n}\n\n// Cuts",
     "            return 0;\n        }\n        break;\n    }\n    return 1;\n}\n\n// Cuts"),
    ("only-outer-bridge", "        if (!__BridgePasses(search, bridge, range, next)) {",
     "        if (PciBridgeAbove(bridge) == NULL && !__BridgePasses(search, bridge, range, next)) {"),
    ("bridges-ignored", "        if (!__BridgePasses(search, bridge, range, next)) {", "        if (0) {"),
    ("io-through-memory-window", "        first = last = PciBridgeWindowIo;", "        first = last = PciBridgeWindowMemory;"),
    ("prefetchable-window-never", "        last = PciBridgeWindowPrefetchable;", "        last = PciBridgeWindowMemory;"),
    ("no-preference", "        if (search->Bridges == __BridgeWindowsPrefetchable) {", "        if (0) {"),
    ("no-fallback-to-normal-window", "    for (int bridges = first; bridges <= __BridgeWindowsAll; bridges++) {",
     "    for (int bridges = first; bridges <= first; bridges++) {"),
    ("next-window-highest", "window.Base < *next)", "window.Base > *next)"),
    ("next-window-behind", "window.Base > range->Base && ", ""),
    ("subtractive-is-a-limit", "search->Bridges == __BridgeWindowsAll && PciBridgePassesEverything(bridge);", "0;"),
    ("subtractive-without-preference", "search->Bridges == __BridgeWindowsAll && PciBridgePassesEverything(bridge);",
     "PciBridgePassesEverything(bridge);"),
    ("every-bridge-subtractive", "search->Bridges == __BridgeWindowsAll && PciBridgePassesEverything(bridge);",
     "search->Bridges == __BridgeWindowsAll;"),
    # The limits.
    ("ports-above-16-bits", "isPort ? UINT16_MAX : UINTPTR_MAX;", "UINTPTR_MAX;"),
    ("port-limit-everywhere", "    isPort = window->Space == PciAddressIo && search->Entry->Device->Host->IoResourcePolicy == PciIoResourcePorts;",
     "    isPort = window->Space == PciAddressIo;"),
    ("cpu-limit-64-bit", "isPort ? UINT16_MAX : UINTPTR_MAX;", "isPort ? UINT16_MAX : UINT64_MAX;"),
    ("cpu-start-not-checked", "    if (window->PhysicalBase > cpuLimit) {", "    if (0) {"),
    ("cpu-end-not-checked", "    if (window->Length - 1 > cpuLimit - window->PhysicalBase) {", "    if (0) {"),
    ("cpu-end-one-more", "        range.Limit = window->BusBase + (cpuLimit - window->PhysicalBase);",
     "        range.Limit = window->BusBase + (cpuLimit - window->PhysicalBase) + 0x1000;"),
    ("cpu-limit-as-bus-address", "        range.Limit = window->BusBase + (cpuLimit - window->PhysicalBase);", "        range.Limit = cpuLimit;"),
    ("address-0-given-out", "    uint64_t                       first = 1;", "    uint64_t                       first = 0;"),
    ("io-floor-missing", "        first = PCI_BAR_IO_FIRST_ADDRESS;", "        first = 1;"),
    ("io-floor-on-a-pc-only", "    if (search->Bar->Space == PciAddressIo) {\n        first = PCI_BAR", "    if (isPort) {\n        first = PCI_BAR"),
    ("io-floor-for-memory", "    if (search->Bar->Space == PciAddressIo) {\n        first = PCI_BAR", "    if (1) {\n        first = PCI_BAR"),
    ("high-below-4-gib", "        if (range.Base <= UINT32_MAX) {", "        if (0) {"),
    ("low-above-4-gib", "    if (range.Limit > UINT32_MAX) {", "    if (0) {"),
    ("low-first", "high = bar->Space == PciAddressMemory64; high >= 0; high--", "high = 0; high <= (bar->Space == PciAddressMemory64); high++"),
    ("high-only", "high = bar->Space == PciAddressMemory64; high >= 0; high--", "high = bar->Space == PciAddressMemory64; high >= (bar->Space == PciAddressMemory64); high--"),
    ("high-for-every-bar", "high = bar->Space == PciAddressMemory64;", "high = bar->Space != PciAddressIo;"),
    ("below-1-mib-ignored", "PCI_BAR_MEMORY_TYPE_BELOW_1MB &&", "PCI_BAR_MEMORY_TYPE_BELOW_1MB && 0 &&"),
    # The alignment.
    ("isa-ports-used", "& PCI_ISA_PORT_BITS)) {", "& 0)) {"),
    ("isa-one-bit", "& PCI_ISA_PORT_BITS)) {", "& 0x100)) {"),
    ("isa-rule-everywhere", "search->Bar->Space == PciAddressIo && search->Entry->Device->Host->IoResourcePolicy == PciIoResourcePorts &&\n",
     "search->Bar->Space == PciAddressIo &&\n"),
    ("isa-rule-for-memory", "search->Bar->Space == PciAddressIo && search->Entry->Device->Host->IoResourcePolicy == PciIoResourcePorts &&\n",
     "search->Entry->Device->Host->IoResourcePolicy == PciIoResourcePorts &&\n"),
    ("not-aligned", "    return (address + alignment - 1) & ~(alignment - 1);\n}", "    return address;\n}"),
    ("last-address-not-checked", "            search->Bar->Size - 1 > limits.Limit - range.Base) {", "            0) {"),
    ("in-use-not-checked", "__IsRangeFree(search, &range, &next) && ", ""),
    ("wrapped-address-used", "        if (range.Base < address || range.Base > limits.Limit ||", "        if (range.Base > limits.Limit ||"),
    # The reasons of a refusal.
    ("reason-not-written", "    if (entry->Failure == PciPlacementNotWritten) {", "    if (0) {"),
    ("reason-no-window", "    if (!__HasWindow(entry)) {", "    if (0) {"),
    ("reason-window-without-limits", "            if (!__PciRangeIsEmpty(&limits)) {\n                return 1;", "            if (1) {\n                return 1;"),
    ("reason-window-of-any-kind", "        if (!__AcceptsBar(search.Window, search.Bar)) {\n            continue;\n        }\n        for (int high = search.Bar",
     "        for (int high = search.Bar"),
    ("reason-closed-bridge", "    bridge = PciClosedBridgeAbove(host->FirmwareSetup, entry->Device, bar);\n", "    bridge = NULL;\n"),
    ("reason-behind-bridge", "    bridge = PciBridgeAbove(entry->Device);\n    if (bridge != NULL) {", "    bridge = NULL;\n    if (bridge != NULL) {"),
    # Who is next.
    ("smallest-first", "            if (alignment > largestAlignment) {", "            if (largest == NULL || alignment < largestAlignment) {"),
    ("equal-size-last-first", "            if (alignment > largestAlignment) {", "            if (alignment >= largestAlignment) {"),
    ("kept-bar-moved", "entry->Verdict != PciSetupMissing || ", "entry->Verdict == PciSetupClosed || "),
    ("display-moved", "entry->Verdict != PciSetupMissing || ", "(entry->Verdict != PciSetupMissing && entry->Verdict != PciSetupStays) || "),
    ("left-alone-moved", "entry->Verdict != PciSetupMissing || ", "(entry->Verdict != PciSetupMissing && entry->Verdict != PciSetupLeftAlone) || "),
)
assignment = (
    ("placed-where-nothing-may", "        if (host->FirmwareSetup->Placing == PciPlacingPossible) {", "        if (1) {"),
    ("placed-with-an-incomplete-list", "Placing == PciPlacingPossible) {", "Placing != PciPlacingWindowLeftOut) {"),
    ("placed-after-a-lost-window", "Placing == PciPlacingPossible) {", "Placing != PciPlacingRangesUnknown) {"),
    ("conflict-not-marked", "            bar->State = PciBarConflict;\n", ""),
    ("display-not-marked", "entry->Verdict != PciSetupMissing && entry->Verdict != PciSetupStays) {", "entry->Verdict != PciSetupMissing) {"),
    ("kept-bar-marked", "        if (entry->Verdict != PciSetupMissing && entry->Verdict != PciSetupStays) {\n            continue;",
     "        if (entry->Window != PciBridgeWindowCount) {\n            continue;"),
    ("written-without-section", "    PciCriticalSectionEnter();\n    status = __ProgramBar(device, entry->Bar, address);\n    PciCriticalSectionLeave();\n",
     "    status = __ProgramBar(device, entry->Bar, address);\n"),
    ("write-failure-as-no-address", "        entry->Failure = PciPlacementNotWritten;", "        entry->Failure = PciPlacementNoAddress;"),
    ("write-failure-as-placed", "    if (status != OS_EOK) {\n        entry->Failure = PciPlacementNotWritten;\n        return OS_EOK;\n    }\n", ""),
    ("new-range-not-recorded", "    entry->Range = (struct PciAddressRange){ bar->BusAddress, bar->BusAddress + bar->Size - 1 };\n", ""),
    ("old-range-stays", "    entry->OldRange = PCI_ADDRESS_RANGE_EMPTY;\n", ""),
    ("placed-line-new-address", "        (unsigned long long)oldAddress);", "        (unsigned long long)bar->BusAddress);"),
    ("buses-behind-bridges-skipped", "        if (device->IsBridge) {\n            status = __PlaceBus(device);", "        if (0) {\n            status = __PlaceBus(device);"),
    ("inner-bus-first", """    while ((entry = PciPlacementNext(parent)) != NULL) {
        status = entry->Window == PciBridgeWindowCount ? __PlaceBar(entry) : PciBridgeWindowOpen(entry);
        if (status != OS_EOK) {
            return status;
        }
    }

    foreach (element, &parent->Children) {
        device = element->value;
        if (device->IsBridge) {
            status = __PlaceBus(device);
            if (status != OS_EOK) {
                return status;
            }
        }
    }
""", """    foreach (element, &parent->Children) {
        device = element->value;
        if (device->IsBridge) {
            status = __PlaceBus(device);
            if (status != OS_EOK) {
                return status;
            }
        }
    }
    while ((entry = PciPlacementNext(parent)) != NULL) {
        status = entry->Window == PciBridgeWindowCount ? __PlaceBar(entry) : PciBridgeWindowOpen(entry);
        if (status != OS_EOK) {
            return status;
        }
    }
"""),
    ("one-round-only", "    } while (changes != changesBefore);", "    } while (0);"),
    ("description-not-updated", "    *bar = *description;\n", ""),
    ("summary-missing", "        PciFirmwareSetupLogSummary(host);\n", ""),
    # The refusal.
    ("refused-where-nothing-may-be-placed", "            status = __SettleMissingBars(root);\n            if (status != OS_EOK) {\n                return status;\n            }\n        }\n",
     "            status = __SettleMissingBars(root);\n            if (status != OS_EOK) {\n                return status;\n            }\n        }\n        while (__RefuseNext(root, 0)) {\n        }\n"),
    ("never-refused", "    while (__RefuseNext(root, 0)) {\n    }\n", ""),
    ("old-range-not-freed-by-refusal", "    } while (__RefuseNext(root, 1));", "    } while (0);"),
    ("every-missing-bar-frees-a-range", "    } while (__RefuseNext(root, 1));", "    } while (__RefuseNext(root, 0));"),
    ("functions-behind-bridges-not-refused", "        if (__RefuseNext(device, decoding)) {\n            return 1;\n        }\n", ""),
    ("only-memory-refused", "        for (int io = 0; io < 2; io++) {\n            if (__HasUnsettledBar", "        for (int io = 0; io < 1; io++) {\n            if (__HasUnsettledBar"),
    ("refused-for-both-kinds", "io ? PCI_COMMAND_PORTIO : PCI_COMMAND_MMIO);\n    if (status != OS_EOK) {\n        __MarkStuck", "PCI_COMMAND_PORTIO | PCI_COMMAND_MMIO);\n    if (status != OS_EOK) {\n        __MarkStuck"),
    ("refused-for-the-other-kind", "io ? PCI_COMMAND_PORTIO : PCI_COMMAND_MMIO);\n    if (status != OS_EOK) {\n        __MarkStuck", "io ? PCI_COMMAND_MMIO : PCI_COMMAND_PORTIO);\n    if (status != OS_EOK) {\n        __MarkStuck"),
    ("refused-bars-of-both-kinds", "entry->Verdict == PciSetupMissing && entry->IsIo == io &&\n            entry->Failure != PciPlacementStuckCommand) {",
     "entry->Verdict == PciSetupMissing &&\n            entry->Failure != PciPlacementStuckCommand) {"),
    ("refused-decoding-left-on", "    if (command & decoding) {\n        disabled", "    if (0) {\n        disabled"),
    ("refused-decoding-written-when-off", "    if (command & decoding) {\n        disabled", "    if (1) {\n        disabled"),
    ("refused-every-command-bit", "        disabled = command & ~decoding;", "        disabled = 0;"),
    ("refused-without-section", "    PciCriticalSectionEnter();\n    command = PciRead16", "    command = PciRead16"),
    ("refused-section-kept", "    }\n    PciCriticalSectionLeave();\n    return status;\n}\n\n// Leaves a BAR", "    }\n    return status;\n}\n\n// Leaves a BAR"),
    ("refused-state-missing", "        device->Resources.Bars[missing[i]->Bar].State = PciBarUnplaced;\n", ""),
    ("refused-verdict-missing-range", "        missing[i]->OldRange = PCI_ADDRESS_RANGE_EMPTY;\n", ""),
    ("refused-count-of-others", "count - 1);", "count);"),
    ("refused-others-not-said", "    if (count > 1) {", "    if (0) {"),
    ("refused-line-one-bar", 'count > 1 ? "have" : "has"', '"has"'),
    ("refused-line-kind", '        io ? "I/O" : "memory", missing[0]->Bar, &more[0]', '        "memory", missing[0]->Bar, &more[0]'),
    # What a refusal must not take away.
    ("bridge-refused", "    if (device->IsBridge) {\n        return \"bridge\";", "    if (0) {\n        return \"bridge\";"),
    ("bridge-memory-only", "    if (device->IsBridge) {\n        return \"bridge\";", "    if (device->IsBridge && !io) {\n        return \"bridge\";"),
    ("display-refused", '        return "display";', '        return NULL;'),
    ("display-that-is-off", "header->Class == PCI_CLASS_VIDEO && (command & PCI_COMMAND_MMIO)) {", "header->Class == PCI_CLASS_VIDEO) {"),
    ("display-ports", "    if (!io && header->Class == PCI_CLASS_VIDEO", "    if (header->Class == PCI_CLASS_VIDEO"),
    ("ide-refused", '        return "IDE ports";', '        return NULL;'),
    ("ide-memory", "    if (io && header->Class == PCI_CLASS_STORAGE", "    if (header->Class == PCI_CLASS_STORAGE"),
    ("ide-both-channels-only", "(header->Interface & native) != native) {", "(header->Interface & native) == 0) {"),
    ("ide-native", "        (header->Interface & native) != native) {", "        1) {"),
    ("ide-every-storage", " && header->Subclass == PCI_STORAGE_SUBCLASS_IDE &&", " &&"),
    ("stays-verdict-missing", "    entry->Verdict = PciSetupStays;\n    WARNING", "    entry->Failure = PciPlacementStuckCommand;\n    WARNING"),
    ("needed-decoding-turned-off", "        for (unsigned int i = 0; i < count; i++) {\n            __LeaveBar(missing[i], neededFor);\n        }\n        return;\n",
     "        for (unsigned int i = 0; i < count; i++) {\n            __LeaveBar(missing[i], neededFor);\n        }\n        __TurnDecodingOff(device, missing[0]->Bar, io ? PCI_COMMAND_PORTIO : PCI_COMMAND_MMIO);\n        return;\n"),
    # A command register that keeps its decoding.
    ("stuck-command-stops-the-host", "    if (host->Resources.Policy == PciHostWindowsAssignable) {\n        ERROR", "    if (1) {\n        ERROR"),
    ("stuck-command-not-noticed-while-placing", "    if (commandReadback != disabled) {", "    if (0) {"),
    ("stuck-command-not-noticed-while-refusing", "        if (readback != disabled) {", "        if (0) {"),
    ("stuck-command-not-put-back", "    PciWrite16(host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET, command);\n    restored", "    restored"),
    ("stuck-command-tried-again-while-placing", "    if (status == OS_EDEVFAULT) {\n        __MarkStuckCommand(device);\n        return OS_EOK;\n    }\n", ""),
    ("stuck-command-one-bar-only", "        if (entry != NULL && entry->Verdict == PciSetupMissing) {\n            entry->Failure = PciPlacementStuckCommand;",
     "        if (entry != NULL && entry->Verdict == PciSetupMissing && i == 0) {\n            entry->Failure = PciPlacementStuckCommand;"),
    ("stuck-command-refused-all-the-same", "    if (status != OS_EOK) {\n        __MarkStuckCommand(device);\n        return;\n    }\n", ""),
    ("stopped-host-goes-on", "    if (device->Host->Status.State == PciHostConfigurationUnknown) {\n        return OS_EUNKNOWN;\n    }\n    if (status == OS_EDEVFAULT) {",
     "    if (status == OS_EDEVFAULT) {"),
    ("command-after-placement-not-checked", "    if (commandReadback != command) {\n        PciWrite16", "    if (0) {\n        PciWrite16"),
    ("command-after-undoing-not-checked", "        if (commandReadback != command) {\n            __SetConfigurationUnknown", "        if (0) {\n            __SetConfigurationUnknown"),
    ("stopped-host-called-again", "    if (host->Status.State == PciHostConfigurationUnknown) {\n        return host->Status.Error;", "    if (0) {\n        return host->Status.Error;"),
    ("lower-half-not-checked", "    matched = readback == value;", "    matched = 1;"),
    ("upper-half-not-checked", "        matched = readbackHigh == (uint32_t)(address >> 32);", "        matched = 1;"),
    ("lower-half-not-restored", "        PciWrite32(host, device->Bus, device->Slot, device->Function, reg, low);\n", ""),
    ("upper-half-not-restored",
     "            PciWrite32(host, device->Bus, device->Slot, device->Function, reg + PCI_BAR_REGISTER_SIZE, high);\n", ""),
    ("command-not-restored",
     "        PciWrite16(host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET, command);\n"
     "        commandReadback = PciRead16(host, device->Bus, device->Slot, device->Function, PCI_COMMAND_OFFSET);\n"
     "        if (commandReadback != command) {\n            __SetConfigurationUnknown(device, index, \"the command register could not be restored\");\n        }\n",
     ""),
    ("decoding-on-while-written", "    disabled = command & ~(PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO | PCI_COMMAND_BUSMASTER);", "    disabled = command;"),
)
setup = (
    ("old-range-unused", "__PciRangeIsEmpty(&entry->OldRange) ? entry->Range : entry->OldRange;", "entry->Range;"),
    ("old-range-without-decoding", "    if (entry.Verdict == PciSetupMissing && decodes) {", "    if (entry.Verdict == PciSetupMissing) {"),
    ("placed-not-counted", "                counts.Placed++;\n", ""),
    ("placed-not-missing-before", "                counts.Placed++;\n                counts.Missing++;\n", "                counts.Placed++;\n"),
    ("refused-not-counted", "                counts.Refused++;\n", ""),
    ("host-without-windows-refused", "    } else if (host->Resources.Count == 0) {", "    } else if (0) {"),
    ("recorded-again", " ||\n        host->FirmwareSetupState != PciFirmwareSetupNotRecorded) {", ") {"),
)

names = []
for group, source, macro in ((placement, "bar-placement.c", "PCI_PLACEMENT_SOURCE"),
                             (assignment, "bar-assignment.c", "PCI_ASSIGNMENT_SOURCE"),
                             (setup, "firmware-setup.c", "PCI_SETUP_SOURCE")):
    text = (pci / source).read_text()
    for name, before, after in group:
        if text.count(before) != 1:
            raise SystemExit(f"mutation anchor missing: {name}: {text.count(before)}")
        (output / f"{name}.c").write_text(text.replace(before, after))
        names.append(f"{name} {macro}")
(output / "names").write_text("\n".join(names) + "\n")
PYTHON
    while read -r mutation macro; do
        rejected=
        for bits in 64 32; do
            extra=("${sanitize[@]}")
            [[ $bits == 32 ]] && extra=(-m32)
            clang "${flags[@]}" "${extra[@]}" "-D$macro=\"$temporary/$mutation.c\"" "$source" -o "$temporary/$mutation"
            status=0
            timeout 60 "$temporary/$mutation" > "$temporary/$mutation.log" 2>&1 || status=$?
            [[ $status == 0 ]] && continue
            # A search that stopped moving up never ends.
            if [[ $status == 124 ]]; then
                rejected="the search does not end ($bits-bit)"
                break
            fi
            if ! grep -Eq '^line [0-9]+:' "$temporary/$mutation.log"; then
                cat "$temporary/$mutation.log" >&2
                echo "Mutation did not reach a test assertion: $mutation" >&2
                exit 1
            fi
            rejected="$(grep -E -m1 '^line [0-9]+:' "$temporary/$mutation.log") ($bits-bit)"
            break
        done
        if [[ -z $rejected ]]; then
            echo "Mutation survived: $mutation" >&2
            [[ -n ${KEEP_GOING:-} ]] && continue
            exit 1
        fi
        echo "Mutation rejected: $mutation | $rejected"
    done < "$temporary/names"
fi
