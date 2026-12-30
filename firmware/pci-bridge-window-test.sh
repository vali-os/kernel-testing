#!/usr/bin/env bash
# Host test of the bridge windows that deviced opens on an ACPI host and of the
# forwarding that it turns on (bus/pci/bridge-windows.c). It is built for the host and
# for a 32-bit CPU, whose addresses end at 4 GiB. With --mutation-check, each mutation
# below is applied to a private copy of its source, and one of the two builds must stop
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
temporary=$(mktemp -d -t vali-pci-windows-XXXXXX)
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
source=$root/testing/firmware/pci_bridge_window_test.c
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
windows = (
    # Which windows are opened at all.
    ("open-window-written", "    return window->Verdict == PciSetupClosed && window->Failure", "    return window->Failure"),
    ("io-bar-counted", "bar->Size != alignment || bar->Space == PciAddressIo", "bar->Size != alignment"),
    ("bar-that-works-counted", "entry->Verdict == PciSetupMissing && entry->Failure == PciPlacementNotFailed) {\n                __AddToLayout",
     "entry->Failure == PciPlacementNotFailed) {\n                __AddToLayout"),
    ("failed-window-tried-again", " && window->Failure != PciPlacementNotWritten;", ";"),
    ("closed-window-before-the-open-one", "    if (PciPlacementFind(entry, &address) == OS_EOK) {", "    if (0) {"),
    ("no-other-window", "    if (PciPlacementFind(entry, &address) == OS_EOK) {",
     "    if (PciPlacementFind(entry, &address) == OS_EOK || !__PciRangeIsEmpty(&normal->Range) || !__PciRangeIsEmpty(&prefetch->Range)) {"),
    ("window-opened-around-an-open-one", "        if (device->IsBridge && PciBridgePassesEverything(device)) {",
     "        if (device->IsBridge && (PciBridgePassesEverything(device) || "
     "PciRecordedWindowEntry(bridge->Host->FirmwareSetup, device, PciBridgeWindowMemory)->Verdict == PciSetupKept)) {"),
    ("prefetchable-ignored", "    if ((bar->Attributes & PCI_BAR_MEMORY_PREFETCHABLE) && __CanOpen(prefetch)) {", "    if (0) {"),
    ("prefetchable-for-every-bar", "    if ((bar->Attributes & PCI_BAR_MEMORY_PREFETCHABLE) && __CanOpen(prefetch)) {", "    if (__CanOpen(prefetch)) {"),
    ("open-prefetchable-window-written", "PCI_BAR_MEMORY_PREFETCHABLE) && __CanOpen(prefetch)) {", "PCI_BAR_MEMORY_PREFETCHABLE)) {"),
    ("failed-bar-counted", "entry->Verdict == PciSetupMissing && entry->Failure == PciPlacementNotFailed) {", "entry->Verdict == PciSetupMissing) {"),
    # The choice of the window.
    ("32-bit-bar-in-64-bit-window", "(prefetch->Width == PciPrefetch64Bit && bar->Space == PciAddressMemory64)", "prefetch->Width == PciPrefetch64Bit"),
    ("32-bit-window-ignored", "prefetch->Width == PciPrefetch32Bit ||\n", "0 ||\n"),
    ("64-bit-window-ignored", "(prefetch->Width == PciPrefetch64Bit && bar->Space == PciAddressMemory64)", "0"),
    ("missing-window-used", "        if (prefetch->Width == PciPrefetch32Bit ||", "        if (prefetch->Width == PciPrefetchNone || prefetch->Width == PciPrefetch32Bit ||"),
    # The test of the prefetchable window.
    ("tested-every-time", "        if (prefetch->Width == PciPrefetchNotTested) {", "        if (1) {"),
    ("tested-without-section", "    uint32_t              value;\n\n    PciCriticalSectionEnter();\n", "    uint32_t              value;\n\n    PciCriticalSectionLeave();\n"),
    ("test-keeps-the-section", "    PciCriticalSectionLeave();\n    return width;", "    return width;"),
    ("upper-half-not-tested", "width = value != 0 ? PciPrefetch64Bit : PciPrefetch32Bit;", "width = PciPrefetch64Bit;"),
    ("upper-half-always-narrow", "width = value != 0 ? PciPrefetch64Bit : PciPrefetch32Bit;", "width = PciPrefetch32Bit;"),
    ("missing-window-not-noticed", "width = value != 0 ? PciPrefetch32Bit : PciPrefetchNone;", "width = PciPrefetch32Bit;"),
    ("narrow-window-as-missing", "width = value != 0 ? PciPrefetch32Bit : PciPrefetchNone;", "width = PciPrefetchNone;"),
    ("unknown-kind-as-32-bit", "    } else if (value != PCI_BAR_READ_FAILED && type == 0) {", "    } else if (value != PCI_BAR_READ_FAILED) {"),
    ("unknown-kind-as-64-bit", "    if (value != PCI_BAR_READ_FAILED && type == PCI_BRIDGE_PREFETCH_TYPE_64BIT) {", "    if (value != PCI_BAR_READ_FAILED && type != 0) {"),
    ("no-answer-tested", "    } else if (value != PCI_BAR_READ_FAILED && type == 0) {", "    } else if (value == PCI_BAR_READ_FAILED || type == 0) {"),
    ("test-lower-half-first", """        __Write32(bridge, PCI_BRIDGE_PREFETCH_LIMIT_UPPER_OFFSET, 0);
        __Write32(bridge, PCI_BRIDGE_PREFETCH_BASE_UPPER_OFFSET, PCI_BRIDGE_PREFETCH_UPPER_OFF);
        __Write32(bridge, PCI_BRIDGE_PREFETCH_BASE_OFFSET, PCI_BRIDGE_MEMORY_WINDOW_OFF);
""", """        __Write32(bridge, PCI_BRIDGE_PREFETCH_BASE_OFFSET, PCI_BRIDGE_MEMORY_WINDOW_OFF);
        __Write32(bridge, PCI_BRIDGE_PREFETCH_LIMIT_UPPER_OFFSET, 0);
        __Write32(bridge, PCI_BRIDGE_PREFETCH_BASE_UPPER_OFFSET, PCI_BRIDGE_PREFETCH_UPPER_OFF);
"""),
    # The size.
    ("alignment-of-the-last-one", "    if (layout->Alignment < alignment) {", "    if (1) {"),
    ("alignment-of-the-first-one", "    if (layout->Alignment < alignment) {", "    if (layout->Alignment == 0) {"),
    ("contents-not-aligned", "    offset = (layout->Size + alignment - 1) & ~(alignment - 1);", "    offset = layout->Size;"),
    ("wrapped-offset-used", "    if (offset < layout->Size || bar->Size", "    if (bar->Size"),
    ("wrapped-size-used", "    if (offset < layout->Size || bar->Size > UINT64_MAX - offset) {", "    if (offset < layout->Size) {"),
    ("small-alignment-first", "    for (int bit = 63; bit >= 0; bit--) {", "    for (int bit = 0; bit <= 63; bit++) {"),
    ("largest-bars-skipped", "    for (int bit = 63; bit >= 0; bit--) {", "    for (int bit = 21; bit >= 0; bit--) {"),
    ("small-bars-skipped", "    for (int bit = 63; bit >= 0; bit--) {", "    for (int bit = 63; bit >= 20; bit--) {"),
    ("inner-windows-not-counted", "            if (entry != NULL && entry->Alignment == alignment) {", "            if (0) {"),
    ("outer-bridge-first", """    foreach (element, &bridge->Children) {
        device = element->value;
        if (device->IsBridge) {
            __SizeBridge(device);
        }
    }

    // Nothing behind""", """    // Nothing behind"""),
    ("size-not-rounded", "            entry->Size = (layouts[i].Size + PCI_BRIDGE_MEMORY_BLOCK_SIZE - 1) &\n                ~(uint64_t)(PCI_BRIDGE_MEMORY_BLOCK_SIZE - 1);",
     "            entry->Size = layouts[i].Size;"),
    ("alignment-below-a-block", "        if (entry->Alignment < PCI_BRIDGE_MEMORY_BLOCK_SIZE) {", "        if (0) {"),
    ("sizes-of-the-last-round", "        setup->Entries[i].Size = 0;\n        setup->Entries[i].Alignment = 0;\n", ""),
    # Subtractive decode.
    ("subtractive-window-opened", "    if (PciBridgePassesEverything(bridge)) {\n        return;\n    }\n", ""),
    ("behind-subtractive-not-counted", "        if (device->IsBridge && PciBridgePassesEverything(device)) {", "        if (0) {"),
    ("behind-every-bridge-counted", "        if (device->IsBridge && PciBridgePassesEverything(device)) {", "        if (device->IsBridge) {"),
    ("inner-bus-first", """    for (int bit = 63; bit >= 0; bit--) {
        __AddAlignment(bridge, parent, 1ULL << bit, layouts);
    }

    foreach (element, &parent->Children) {
        device = element->value;
        if (device->IsBridge && PciBridgePassesEverything(device)) {
            __AddBus(bridge, device, layouts);
        }
    }
""", """    foreach (element, &parent->Children) {
        device = element->value;
        if (device->IsBridge && PciBridgePassesEverything(device)) {
            __AddBus(bridge, device, layouts);
        }
    }

    for (int bit = 63; bit >= 0; bit--) {
        __AddAlignment(bridge, parent, 1ULL << bit, layouts);
    }
"""),
    # Writing a window.
    ("upper-limit-not-closed", "        __Write32(entry->Device, PCI_BRIDGE_PREFETCH_LIMIT_UPPER_OFFSET, 0);\n", ""),
    ("upper-base-not-closed", "        __Write32(entry->Device, PCI_BRIDGE_PREFETCH_BASE_UPPER_OFFSET, PCI_BRIDGE_PREFETCH_UPPER_OFF);\n", ""),
    ("written-without-section", "    PciCriticalSectionEnter();\n    status = __WriteWindow(entry, &range);\n    PciCriticalSectionLeave();\n", "    status = __WriteWindow(entry, &range);\n"),
    ("write-keeps-the-section", "    status = __WriteWindow(entry, &range);\n    PciCriticalSectionLeave();\n", "    status = __WriteWindow(entry, &range);\n"),
    ("lower-half-not-checked", "    if (readback.Low == registers.Low && ", "    if ("),
    ("upper-base-not-checked", " && readback.UpperBase == registers.UpperBase &&", " &&"),
    ("upper-limit-not-checked", " &&\n        readback.UpperLimit == registers.UpperLimit) {", ") {"),
    ("no-answer-written", "    if (__Read32(bridge, PCI_VENDOR_ID_OFFSET) == PCI_BAR_READ_FAILED) {", "    if (0) {"),
    ("failed-window-not-closed", "    __WriteRegisters(entry, &closed);\n", ""),
    ("closed-window-stops-the-host", "    if (__RegistersAreClosed(&after)) {", "    if (0) {"),
    ("every-window-counts-as-closed", "    if (__RegistersAreClosed(&after)) {", "    if (1) {"),
    ("window-as-before-stops-the-host", "    if (after.Low == before->Low && after", "    if (0 && after"),
    ("window-never-stops-the-host", "    if (after.Low == before->Low && after.UpperBase == before->UpperBase && after.UpperLimit == before->UpperLimit) {", "    if (1) {"),
    ("closed-without-the-upper-base", "        .UpperBase = PCI_BRIDGE_PREFETCH_UPPER_OFF,", "        .UpperBase = 0,"),
    ("closed-check-without-upper-halves", "    uint64_t base = ((uint64_t)registers->UpperBase << 32) |\n", "    uint64_t base = 0 |\n"),
    ("type-bits-compared", "    readback.Low &= PCI_BRIDGE_MEMORY_BASE_MASK | PCI_BRIDGE_MEMORY_LIMIT_MASK;\n", ""),
    ("host-goes-on-after-a-lost-window", "    if (bridge->Host->Status.State == PciHostConfigurationUnknown) {\n        return OS_EUNKNOWN;", "    if (0) {\n        return OS_EUNKNOWN;"),
    ("failure-not-recorded", "        entry->Failure = PciPlacementNotWritten;\n", "        entry->Failure = PciPlacementNoAddress;\n"),
    ("place-not-found-is-final", "        entry->Failure = PciPlacementNoAddress;\n", "        entry->Failure = PciPlacementNotWritten;\n"),
    ("range-not-recorded", "    entry->Range = range;\n", ""),
    ("limit-one-more", "    range.Limit = range.Base + entry->Size - 1;", "    range.Limit = range.Base + entry->Size;"),
    # Forwarding.
    ("refused-bar-works", "(entry->Verdict == PciSetupKept || entry->Verdict == PciSetupPlaced) &&\n                !PciFunction", "1 &&\n                !PciFunction"),
    ("placed-bar-does-not-work", "(entry->Verdict == PciSetupKept || entry->Verdict == PciSetupPlaced) &&\n                !PciFunction", "entry->Verdict == PciSetupKept &&\n                !PciFunction"),
    ("kept-bar-does-not-work", "(entry->Verdict == PciSetupKept || entry->Verdict == PciSetupPlaced) &&\n                !PciFunction", "entry->Verdict == PciSetupPlaced &&\n                !PciFunction"),
    ("beside-a-refused-bar", " &&\n                !PciFunctionHasUnplacedBar(device->Resources.Bars, io)) {", ") {"),
    ("nearest-bridge-only", "        if (__HasWorkingBar(device, io)) {\n            return 1;\n        }\n", ""),
    ("either-kind-works", "            if (entry != NULL && entry->IsIo == io &&\n                (entry->Verdict == PciSetupKept", "            if (entry != NULL &&\n                (entry->Verdict == PciSetupKept"),
    ("nothing-behind-forwarded", "        if (wanted == 0) {\n            continue;\n        }\n", ""),
    ("no-bus-mastering", "        status = __ForwardBridge(device, wanted | PCI_COMMAND_BUSMASTER);", "        status = __ForwardBridge(device, wanted);"),
    ("inner-bridges-not-forwarded", "            status = PciBridgesForward(device);", "            status = OS_EOK;"),
    ("behind-a-stuck-bridge", "        if (status == OS_EOK) {\n            status = PciBridgesForward", "        if (1) {\n            status = PciBridgesForward"),
    ("inner-stop-ignored", "            status = PciBridgesForward(device);\n            if (status != OS_EOK) {", "            status = PciBridgesForward(device);\n            if (0) {"),
    ("host-goes-on-after-a-lost-command", "        if (device->Host->Status.State == PciHostConfigurationUnknown) {", "        if (0) {"),
    ("written-when-on-already", "    if (missing == 0) {", "    if (0) {"),
    ("other-command-bits-lost", "    enabled = command | bits;", "    enabled = bits;"),
    ("command-without-section", "    uint16_t   restored;\n\n    PciCriticalSectionEnter();\n", "    uint16_t   restored;\n\n    PciCriticalSectionLeave();\n"),
    ("command-not-checked", "    if (readback == enabled) {", "    if (1) {"),
    ("command-not-put-back", "    __WriteCommand(bridge, command);\n", ""),
    ("put-back-not-checked", "    if (restored != command) {", "    if (0) {"),
    # Bus mastering behind a bridge.
    ("dma-stopped-for-forwarding", "    if (missing & PCI_COMMAND_BUSMASTER) {\n        status", "    if (1) {\n        status"),
    ("stop-without-section", "    uint16_t readback;\n\n    PciCriticalSectionEnter();\n", "    uint16_t readback;\n\n    PciCriticalSectionLeave();\n"),
    ("stop-keeps-the-section", "command == disabled) {\n        PciCriticalSectionLeave();\n", "command == disabled) {\n"),
    ("stop-not-checked", "(readback & PCI_COMMAND_BUSMASTER)) {", "0) {"),
    ("dma-not-stopped", "        status = __StopDmaBehind(bridge, &stopped);", "        status = OS_EOK;"),
    ("dma-stopped-on-one-bus", "device->IsBridge ? __StopDmaBehind(device, stopped) : ", "device->IsBridge ? OS_EOK : "),
    ("bridges-stopped-too", "        status = device->IsBridge ? __StopDmaBehind(device, stopped) : __TurnBusMasteringOff(device, stopped);",
     "        status = __TurnBusMasteringOff(device, stopped);\n        if (status == OS_EOK) {\n            status = __StopDmaBehind(device, stopped);\n        }"),
    ("stopped-count", "    (*stopped)++;", "    *stopped = 1;"),
    ("no-answer-stopped", "    if (command == PCI_COMMAND_READ_FAILED || command == disabled) {", "    if (command == disabled) {"),
    ("stopped-when-off-already", "    if (command == PCI_COMMAND_READ_FAILED || command == disabled) {", "    if (command == PCI_COMMAND_READ_FAILED) {"),
    ("running-dma-forwarded", "            missing &= (uint16_t)~PCI_COMMAND_BUSMASTER;", "            missing |= PCI_COMMAND_BUSMASTER;"),
    ("running-dma-stops-everything", "            missing &= (uint16_t)~PCI_COMMAND_BUSMASTER;", "            missing = 0;"),
    ("running-dma-ends-the-walk", "            missing &= (uint16_t)~PCI_COMMAND_BUSMASTER;", "            return OS_EDEVFAULT;"),
    ("running-dma-one-bus-goes-on", "        if (status != OS_EOK) {\n            return status;\n        }\n    }\n    return OS_EOK;\n}\n\n// Turns bits", "    }\n    return OS_EOK;\n}\n\n// Turns bits"),
    ("one-function-in-the-line", 'stopped == 1 ? "" : "s"', '"s"'),
    # Forwarding that would do harm.
    ("own-bar-ignored", "entry->Verdict != PciSetupKept && entry->Verdict != PciSetupPlaced) {\n            WARNING", "0) {\n            WARNING"),
    ("shared-window-ignored", "        if (other != NULL) {", "        if (0) {"),
    ("window-at-0-left-open", "        status = io ? OS_EDEVFAULT : __CloseWindowAtZero(bridge, PciRecordedWindowEntry(setup, bridge, i));", "        status = io ? OS_EDEVFAULT : OS_EOK;"),
    ("ports-window-at-0-ignored", "        status = io ? OS_EDEVFAULT : __Close", "        status = io ? OS_EOK : __Close"),
    ("window-at-0-that-stays-ignored", "        if (status != OS_EOK) {\n            WARNING(\"PCI %u:%u:%u.%u %s forwarding stays off, a window", "        if (0) {\n            WARNING(\"PCI %u:%u:%u.%u %s forwarding stays off, a window"),
    ("window-at-0-host-goes-on", "        if (status == OS_EUNKNOWN) {\n            return status;\n        }\n        if (status != OS_EOK) {\n            WARNING", "        if (status != OS_EOK) {\n            WARNING"),
    ("window-at-0-not-tested", "    if (entry->Window == PciBridgeWindowPrefetchable && entry->Width == PciPrefetchNotTested) {", "    if (0) {"),
    ("missing-window-counts", "    if (entry->Window == PciBridgeWindowPrefetchable && entry->Width == PciPrefetchNone) {", "    if (0) {"),
    ("window-at-0-closed-without-section", "    PciCriticalSectionEnter();\n    before = __ReadRegisters(entry);", "    before = __ReadRegisters(entry);"),
    ("window-at-0-keeps-the-section", "    status = __CloseWindow(entry, &before);\n    PciCriticalSectionLeave();\n", "    status = __CloseWindow(entry, &before);\n"),
    ("both-kinds-stay-off", "            missing &= (uint16_t)~decoding;", "            missing &= (uint16_t)~(PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO);"),
    ("unsafe-kind-goes-on", "            missing &= (uint16_t)~decoding;", "            (void)decoding;"),
    ("unsafe-kind-ends-the-walk", "            missing &= (uint16_t)~decoding;", "            return OS_EDEVFAULT;"),
    ("unsafe-host-goes-on", "        status = __PrepareForwarding(bridge, io);\n        if (status == OS_EUNKNOWN) {", "        status = __PrepareForwarding(bridge, io);\n        if (0) {"),
    ("only-memory-is-checked", "        status = __PrepareForwarding(bridge, io);", "        status = io ? OS_EOK : __PrepareForwarding(bridge, io);"),
    ("checked-when-on-already", "        if (!(missing & decoding)) {", "        if (!(wanted & decoding)) {"),
    ("visited-behind-a-bridge-that-passes-nothing", "        return (command & wanted) != 0 ? OS_EOK : OS_EDEVFAULT;", "        return OS_EOK;"),
    ("not-visited-behind-a-bridge-that-was-on", "        return (command & wanted) != 0 ? OS_EOK : OS_EDEVFAULT;", "        return OS_EDEVFAULT;"),
    ("own-bar-of-either-kind", "        if (entry != NULL && entry->IsIo == io && entry->Verdict != PciSetupKept", "        if (entry != NULL && entry->Verdict != PciSetupKept"),
    ("shared-with-one-that-is-off", "        if (__ReadCommand(entry->Device) & decoding) {", "        if (1) {"),
    ("shared-with-what-is-behind", "            PciIsBridgeAbove(bridge, entry->Device) ||\n", ""),
    ("shared-with-the-window-above", "            (entry->Window != PciBridgeWindowCount && PciIsBridgeAbove(entry->Device, bridge))) {", "            0) {"),
    ("shared-without-overlap", "entry->Device == bridge || !__PciRangesOverlap(&range, window) ||", "entry->Device == bridge ||"),
    ("shared-kind-of-command", "    uint16_t                       decoding = io ? PCI_COMMAND_PORTIO : PCI_COMMAND_MMIO;", "    uint16_t                       decoding = 7;"),
)
placement = (
    ("window-aligned-to-its-size", "entry->Window == PciBridgeWindowCount ? bar->Size : entry->Alignment", "bar->Size"),
    ("window-opened-although-not-needed", "            if (entry->Alignment > largestAlignment) {", "            if (entry->Alignment >= largestAlignment) {"),
    ("window-opened-twice", "entry->Verdict != PciSetupClosed || entry->Failure != PciPlacementNotFailed", "entry->Failure != PciPlacementNotFailed"),
    ("window-tried-for-ever", "entry->Verdict != PciSetupClosed || entry->Failure != PciPlacementNotFailed", "entry->Verdict != PciSetupClosed"),
    ("windows-never-next", "device->IsBridge && i <= PciBridgeWindowPrefetchable; i++", "0 && i <= PciBridgeWindowPrefetchable; i++"),
    ("normal-window-only", "device->IsBridge && i <= PciBridgeWindowPrefetchable; i++", "device->IsBridge && i <= PciBridgeWindowMemory; i++"),
    ("reason-prefetchable-window-for-a-plain-bar", "__IsPrefetchable(bar) ? PciBridgeWindowPrefetchable : PciBridgeWindowMemory;",
     "PciBridgeWindowPrefetchable;"),
    ("reason-inner-window", "                failed = window;\n", "                return window;\n"),
    ("reason-for-ports", "    if (bar->Space == PciAddressIo) {\n        return NULL;\n    }\n", ""),
    ("reason-window-not-written", "window->Failure == PciPlacementNotWritten ? \"bridge", "0 ? \"bridge"),
    ("reason-not-written-missing", "(window->Alignment != 0 || window->Failure == PciPlacementNotWritten)", "window->Alignment != 0"),
    ("reason-of-every-closed-window", "(window->Alignment != 0 || window->Failure == PciPlacementNotWritten)", "1"),
)
assignment = (
    ("sized-once", "        PciBridgeWindowsSize(root);\n",
     "        static size_t g_counted;\n        if (g_counted != (size_t)root->Host->FirmwareSetup) {\n"
     "            g_counted = (size_t)root->Host->FirmwareSetup;\n            PciBridgeWindowsSize(root);\n        }\n"),
    ("never-forwarded", "    return PciBridgesForward(root);\n", "    return OS_EOK;\n"),
    ("opened-does-not-count", "entry->Verdict == PciSetupPlaced || entry->Verdict == PciSetupOpened ||", "entry->Verdict == PciSetupPlaced ||"),
    ("failed-window-does-not-count", "            (entry->Window != PciBridgeWindowCount && entry->Failure == PciPlacementNotWritten)) {", "            0) {"),
    ("rounds-without-an-end", "        changesBefore = changes;\n", "        changesBefore = 0;\n"),
)
setup = (
    ("opened-not-in-the-summary", "                counts.OpenedWindows++;\n", ""),
    ("window-as-plain-memory", "        bar->Attributes = PCI_BAR_MEMORY_PREFETCHABLE;\n", ""),
    ("window-always-64-bit", "        if (entry->Width == PciPrefetch64Bit) {", "        if (1) {"),
    ("window-never-64-bit", "        if (entry->Width == PciPrefetch64Bit) {", "        if (0) {"),
)

names = []
for group, source, macro in ((windows, "bridge-windows.c", "PCI_WINDOWS_SOURCE"),
                             (placement, "bar-placement.c", "PCI_PLACEMENT_SOURCE"),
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
