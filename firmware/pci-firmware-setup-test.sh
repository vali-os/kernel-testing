#!/usr/bin/env bash
# Host test of what deviced records about the PCI setup of an ACPI machine: the
# bridge windows and the BARs without an address that works
# (bus/pci/firmware-setup.c), and the ranges that a new address must keep out of
# (bus/pci/kept-out-ranges.c). The ranges are tested as on a PC and as on
# AArch64. With --mutation-check, each mutation below is applied to a private
# copy of its source, and the test of that source must stop at a CHECK for every
# one of them.
set -euo pipefail
mutation_check=0
if [[ ${1:-} == --mutation-check && $# == 1 ]]; then
    mutation_check=1
elif [[ $# != 0 ]]; then
    echo "Usage: $0 [--mutation-check]" >&2
    exit 2
fi
root=$(cd "$(dirname "$0")/../.." && pwd)
temporary=$(mktemp -d -t vali-pci-setup-XXXXXX)
trap 'rm -rf "$temporary"' EXIT
flags=(-std=c11 -fms-extensions -DKERNELAPI= -DKERNELABI= '-DSERVICEAPI=static inline' -DSERVICEABI=
       -D__time64_t=int64_t -DNDEBUG -DVALI -Wno-macro-redefined
       -ffunction-sections -fdata-sections -Wl,--gc-sections
       -fsanitize=address,undefined -fno-sanitize-recover=all -g)
arm64=(-U__amd64__ -D__aarch64__)
for include in librt/libfdt/include kernel/include boot/include librt/libc/include librt/libos/include \
               librt/libddk/system/include librt/libds/include librt/libgracht/include \
               librt/libacpi/source/include services/deviced services/deviced/include; do
    flags+=(-I "$root/$include")
done
clang "${flags[@]}" "$root/testing/firmware/pci_firmware_setup_test.c" -o "$temporary/setup"
"$temporary/setup"
clang "${flags[@]}" "$root/testing/firmware/kept_out_ranges_test.c" -o "$temporary/ranges"
"$temporary/ranges"
clang "${flags[@]}" "${arm64[@]}" "$root/testing/firmware/kept_out_ranges_test.c" -o "$temporary/ranges-arm64"
"$temporary/ranges-arm64"

if [[ $mutation_check == 1 ]]; then
    python3 - "$root" "$temporary" <<'PYTHON'
from pathlib import Path
import sys

pci = Path(sys.argv[1]) / "services/deviced/bus/pci"
output = Path(sys.argv[2])
PREFETCH_CHECK = "            if (bar->Attributes & PCI_BAR_MEMORY_PREFETCHABLE) {\n                continue;"
setup_mutations = (
    # The reader of the bridge windows.
    ("reader-without-section", "    PciCriticalSectionEnter();\n", "", "    PciCriticalSectionLeave();\n", ""),
    ("reader-section-late", "    PciCriticalSectionEnter();\n", "",
     "            range.Base |= (uint64_t)PciRead32(host, bridge->Bus, bridge->Slot,",
     "            PciCriticalSectionEnter();\n            range.Base |= (uint64_t)PciRead32(host, bridge->Bus, bridge->Slot,"),
    ("reader-io-type-leaves-early",
     "        } else if (value & PCI_BRIDGE_IO_TYPE_MASK) {\n            range = PCI_ADDRESS_RANGE_EMPTY;",
     "        } else if (value & PCI_BRIDGE_IO_TYPE_MASK) {\n            return PCI_ADDRESS_RANGE_EMPTY;"),
    ("reader-memory-type-leaves-early",
     "        } else if (value & PCI_BRIDGE_MEMORY_TYPE_MASK) {\n            range = PCI_ADDRESS_RANGE_EMPTY;",
     "        } else if (value & PCI_BRIDGE_MEMORY_TYPE_MASK) {\n            return PCI_ADDRESS_RANGE_EMPTY;"),
    ("reader-io-upper-dropped", "            range.Limit |= value & PCI_BRIDGE_IO_UPPER_LIMIT_MASK;\n", ""),
    ("reader-prefetch-upper-dropped",
     "            range.Limit |= (uint64_t)PciRead32(host, bridge->Bus, bridge->Slot,\n"
     "                bridge->Function, PCI_BRIDGE_PREFETCH_LIMIT_UPPER_OFFSET) << 32;\n", ""),
    # The windows.
    ("window-at-0-open", "__PciRangeIsEmpty(&entry.Range) || entry.Range.Base == 0", "__PciRangeIsEmpty(&entry.Range)"),
    ("closed-window-kept", "__PciRangeIsEmpty(&entry.Range) || entry.Range.Base == 0", "entry.Range.Base == 0"),
    ("conflict-ignored", "            } else if (__WindowConflicts(setup, &entry)) {", "            } else if (0) {"),
    ("conflict-with-bridge-above", "!PciIsBridgeAbove(other->Device, window->Device) && ", ""),
    ("conflict-with-itself", " && other->Device != window->Device &&", " &&"),
    ("conflict-across-kinds", "other->Verdict == PciSetupKept && other->IsIo == window->IsIo", "other->Verdict == PciSetupKept"),
    ("conflict-with-a-conflict", "        if (other->Verdict == PciSetupKept && other->IsIo", "        if (other->IsIo"),
    ("nested-bridges-not-recorded", "        __RecordBridges(device, setup);\n", ""),
    # A BAR and the host windows.
    ("host-prefetch-reason", "    if (status == OS_ENOTSUPPORTED) {", "    if (0) {"),
    ("host-left-out-reason", "__PciRangesOverlap(&leftOut, range)", "0"),
    ("host-left-out-other-kind", "(window->Space == PciAddressIo) == (bar->Space == PciAddressIo) && __PciRangesOverlap(&leftOut",
     "__PciRangesOverlap(&leftOut"),
    ("host-windows-ignored", "    if (bar->State == PciBarAssigned) {", "    if (1) {"),
    # A BAR and the bridges.
    ("bridges-ignored", "!__FitsHost(device, bar, &range, reason) || !__FitsBridges(setup, device, bar, &range, reason) ||",
     "!__FitsHost(device, bar, &range, reason) ||"),
    ("only-nearest-bridge", "            return 0;\n        }\n    }\n    return 1;\n}\n\n// Checks that nothing recorded",
     "            return 0;\n        }\n        break;\n    }\n    return 1;\n}\n\n// Checks that nothing recorded"),
    ("bridge-prefetch-rule", PREFETCH_CHECK, "            if (1) {\n                continue;"),
    ("bridge-prefetch-unused", PREFETCH_CHECK, "            if (0) {\n                continue;"),
    ("bridge-prefetch-for-io", "        if (!io && __PciRangeContains(&window, range)) {", "        if (__PciRangeContains(&window, range)) {"),
    ("bridge-io-as-memory", "io ? PciBridgeWindowIo : PciBridgeWindowMemory);\n        if (__PciRangeContains",
     "PciBridgeWindowMemory);\n        if (__PciRangeContains"),
    ("subtractive-is-a-limit", "        if (!PciBridgePassesEverything(bridge)) {", "        if (1) {"),
    ("subtractive-ends-the-walk", "    return 1;\n}\n\n// Checks that nothing recorded",
     "    return 1;\n}\n\n// Checks that nothing recorded",
     "        if (!PciBridgePassesEverything(bridge)) {\n            snprintf(reason, __REASON_LENGTH, \"bridge",
     "        if (PciBridgePassesEverything(bridge)) {\n            return 1;\n        }\n        {\n"
     "            snprintf(reason, __REASON_LENGTH, \"bridge"),
    # Overlaps.
    ("overlaps-ignored", " ||\n               !__IsFree(setup, device, entry.IsIo, &range, reason)) {", ") {"),
    ("overlap-across-kinds", "entry->IsIo != io || entry->Verdict", "entry->Verdict"),
    ("overlap-with-conflict", "entry->IsIo != io || entry->Verdict == PciSetupConflict ||", "entry->IsIo != io ||"),
    ("overlap-with-path", "        if (!PciIsBridgeAbove(other, device)) {\n            snprintf(reason, __REASON_LENGTH, \"overlaps",
     "        if (1) {\n            snprintf(reason, __REASON_LENGTH, \"overlaps"),
    ("overlap-with-window-ignored", "        if (!PciIsBridgeAbove(other, device)) {\n            snprintf(reason, __REASON_LENGTH, \"overlaps",
     "        if (0) {\n            snprintf(reason, __REASON_LENGTH, \"overlaps"),
    ("own-window-is-above", "for (above = PciBridgeAbove(device); above != NULL;", "for (above = device; above != NULL;"),
    ("missing-bar-holds-range", "        entry.OldRange = range;\n", "        entry.OldRange = range;\n        entry.Range = range;\n"),
    ("missing-bar-old-range-dropped", "        entry.OldRange = range;\n", ""),
    ("missing-bar-old-range-without-decoding", "    if (entry.Verdict == PciSetupMissing && decodes) {", "    if (entry.Verdict == PciSetupMissing) {"),
    ("old-range-unused", "__PciRangeIsEmpty(&entry->OldRange) ? entry->Range : entry->OldRange;", "entry->Range;"),
    ("kept-bar-holds-nothing", "    } else {\n        entry.Range = range;\n    }\n", "    }\n"),
    # The order.
    ("decoding-order-swapped", "    __RecordBars(root, __DecodingPassOn, setup);\n    __RecordBars(root, __DecodingPassOff, setup);\n",
     "    __RecordBars(root, __DecodingPassOff, setup);\n    __RecordBars(root, __DecodingPassOn, setup);\n"),
    ("decoding-one-bit", "decoding = bar->Space == PciAddressIo ? PCI_COMMAND_PORTIO : PCI_COMMAND_MMIO;",
     "decoding = PCI_COMMAND_MMIO;"),
    ("second-pass-missing", "    __RecordBars(root, __DecodingPassOff, setup);\n", ""),
    ("bars-behind-bridges-missing", "        __RecordBars(device, pass, setup);\n", ""),
    ("bars-before-bridges", "    __RecordBridges(root, setup);\n    __RecordBars(root, __DecodingPassOn, setup);\n",
     "    __RecordBars(root, __DecodingPassOn, setup);\n    __RecordBridges(root, setup);\n"),
    # The reason of an unassigned BAR.
    ("closed-bridge-not-named", "        if (__PciRangeIsEmpty(&window) && !PciBridgePassesEverything(bridge)) {", "        if (0) {"),
    ("closed-bridge-prefetch", "        if (__PciRangeIsEmpty(&window) && !io && (bar->Attributes & PCI_BAR_MEMORY_PREFETCHABLE)) {", "        if (0) {"),
    ("closed-bridge-prefetch-for-all", "        if (__PciRangeIsEmpty(&window) && !io && (bar->Attributes & PCI_BAR_MEMORY_PREFETCHABLE)) {",
     "        if (__PciRangeIsEmpty(&window)) {"),
    ("closed-bridge-subtractive", "        if (__PciRangeIsEmpty(&window) && !PciBridgePassesEverything(bridge)) {", "        if (__PciRangeIsEmpty(&window)) {"),
    # Functions left alone.
    ("ide-warned", "bar->State == PciBarInvalid || __IsUnusedIdeBar(device->Header, index)", "bar->State == PciBarInvalid"),
    ("ide-one-channel", "(index < 2 ? PCI_IDE_PRIMARY_NATIVE_MODE : PCI_IDE_SECONDARY_NATIVE_MODE)", "PCI_IDE_PRIMARY_NATIVE_MODE"),
    ("ide-bus-master-bar", " || index > 3) {", ") {"),
    ("ide-every-storage", " || header->Subclass != PCI_STORAGE_SUBCLASS_IDE || index", " || index"),
    ("invalid-warned", "bar->State == PciBarInvalid || __IsUnusedIdeBar", "__IsUnusedIdeBar"),
    ("host-bridge-warned", "header->Class == PCI_CLASS_BRIDGE && header->Subclass == PCI_BRIDGE_SUBCLASS_HOST", "0"),
    ("no-class-warned", "header->Class == PCI_CLASS_NONE && header->Subclass == 0", "0"),
    ("no-class-too-wide", "header->Class == PCI_CLASS_NONE && header->Subclass == 0", "header->Class == PCI_CLASS_NONE"),
    ("interrupt-controller-warned", "return header->Class == PCI_CLASS_PERIPHERAL &&", "return 0 &&"),
    ("interrupt-controller-too-wide", " && header->Subclass == PCI_PERIPHERAL_SUBCLASS_PIC &&", " &&"),
    ("interrupt-controller-off", " &&\n        (command & (PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO)) != 0;", ";"),
    ("interrupt-controller-one-kind", "(command & (PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO)) != 0;", "(command & PCI_COMMAND_MMIO) != 0;"),
    ("left-alone-holds-nothing", "        if (decodes && bar->State != PciBarUnassigned) {", "        if (0) {"),
    ("left-alone-always-holds", "        if (decodes && bar->State != PciBarUnassigned) {", "        if (bar->State != PciBarUnassigned) {"),
    ("left-alone-at-0-holds", "        if (decodes && bar->State != PciBarUnassigned) {", "        if (decodes) {"),
    # The display.
    ("display-every-class", "device->Header->Class == PCI_CLASS_VIDEO && ", ""),
    ("display-io", "PCI_CLASS_VIDEO && !entry.IsIo && decodes", "PCI_CLASS_VIDEO && decodes"),
    ("display-not-decoding", "!entry.IsIo && decodes &&\n        bar->State", "!entry.IsIo &&\n        bar->State"),
    ("display-at-0", "!entry.IsIo && decodes &&\n        bar->State != PciBarUnassigned) {", "!entry.IsIo && decodes) {"),
    ("display-range-free", "        entry.Verdict = PciSetupStays;\n        entry.Range = range;\n", "        entry.Verdict = PciSetupStays;\n"),
    ("display-as-missing", "        entry.Verdict = PciSetupStays;\n", ""),
    # The log.
    ("warning-missing", "        WARNING(\"PCI %u:%u:%u.%u BAR%u is missing", "        DEBUG(\"PCI %u:%u:%u.%u BAR%u is missing"),
    ("warning-for-every-missing-bar", "    if (entry.Verdict == PciSetupMissing && canPlace) {", "    if (0) {"),
    ("stays-not-said", "entry.Verdict == PciSetupStays ? \", display, stays\"", "0 ? \", display, stays\""),
    ("range-line-limit", "count++ >= __MAX_LOGGED_RANGES", "count++ >= __MAX_LOGGED_RANGES + 1"),
    ("range-rest-silent", "    if (count > __MAX_LOGGED_RANGES) {", "    if (0) {"),
    ("range-rest-always", "    if (count > __MAX_LOGGED_RANGES) {", "    if (count >= __MAX_LOGGED_RANGES) {"),
    ("range-ignored-although-it-blocks", "match == PciKeptOutBlocks || (match == PciKeptOutIgnored && found == PciKeptOutOutside)",
     "match != PciKeptOutOutside && found != PciKeptOutIgnored"),
    ("range-last-window-decides", "match == PciKeptOutBlocks || (match == PciKeptOutIgnored && found == PciKeptOutOutside)",
     "match != PciKeptOutOutside"),
    ("range-ignored-not-said", "found == PciKeptOutIgnored ?", "0 ?"),
    ("gap-first", "        if (gapLimit - address >= gapLength) {", "        if (gapLength == 0) {"),
    ("gap-last", "        if (gapLimit - address >= gapLength) {", "        if (1) {"),
    ("gap-setup-ignored", "        if (entry->IsIo == (window->Space == PciAddressIo)) {", "        if (0) {"),
    ("gap-kept-out-ignored", "&rangeOut->Limit) != PciKeptOutBlocks", "&rangeOut->Limit) != PciKeptOutIgnored"),
    ("gap-other-kind", "        if (entry->IsIo == (window->Space == PciAddressIo)) {", "        if (1) {"),
    ("gap-one-byte-short", "UINT64_MAX : gapLimit - address + 1;", "UINT64_MAX : gapLimit - address;"),
    ("gap-nearest-used", "range.Base > address && (*next == 0 || range.Base < *next)", "range.Base > address"),
    ("gap-none-used-above", "        if (next != 0 && next <= windowLimit) {", "        if (next <= windowLimit) {"),
    ("gap-used-end", "            *limit = range.Limit;\n", "            *limit = range.Limit + 1;\n"),
    ("gap-used-first-byte", "range.Base <= address && range.Limit >= address", "range.Base < address && range.Limit >= address"),
    ("gap-used-last-byte", "range.Base <= address && range.Limit >= address", "range.Base <= address && range.Limit > address"),
    ("summary-left-out", "    if (host->Resources.Policy != PciHostWindowsKeepAndFill) {", "    if (0) {"),
    ("summary-left-out-text", "    if (setup->Placing == PciPlacingWindowLeftOut) {", "    if (0) {"),
    ("summary-incomplete", "    } else if (keptOut != PciKeptOutComplete) {", "    } else if (0) {"),
    ("summary-incomplete-text", "    } else if (setup->Placing == PciPlacingRangesUnknown) {", "    } else if (0) {"),
    ("host-without-windows-filled", "    } else if (host->Resources.Count == 0) {", "    } else if (0) {"),
    ("summary-no-window-text", "    } else if (setup->Placing == PciPlacingNoWindow) {", "    } else if (0) {"),
    ("summary-stays-not-counted", "            case PciSetupMissing:\n            case PciSetupStays:\n", "            case PciSetupStays:\n                break;\n            case PciSetupMissing:\n"),
    ("summary-conflict-closed", "counts.OpenWindows += entry->Verdict != PciSetupClosed;", "counts.OpenWindows += entry->Verdict == PciSetupKept;"),
    # When the pass runs.
    ("runs-again", " ||\n        host->FirmwareSetupState != PciFirmwareSetupNotRecorded) {", ") {"),
    ("fails-again", "        host->FirmwareSetupState = PciFirmwareSetupFailed;\n", ""),
    ("every-policy", "(host->Resources.Policy != PciHostWindowsFixed && host->Resources.Policy != PciHostWindowsKeepAndFill) ||\n", "0 ||\n"),
    ("list-after-section", "    keptOut = PciKeptOutRangesLoad();\n",
     "    __RecordBridges(root, setup);\n    setup->Count = 0;\n    keptOut = PciKeptOutRangesLoad();\n"),
)
# The range helpers, in the header. The placement uses them too.
header_mutations = (
    ("window-one-short", "inner->Limit <= outer->Limit", "inner->Limit < outer->Limit"),
    ("window-one-long", "inner->Base >= outer->Base && inner->Limit <= outer->Limit", "inner->Base >= outer->Base && inner->Base <= outer->Limit"),
    ("overlap-touching", "first->Base <= second->Limit && second->Base <= first->Limit",
     "first->Base <= second->Limit + 1 && second->Base <= first->Limit + 1"),
    ("overlap-first-byte", "first->Base <= second->Limit && second->Base <= first->Limit",
     "first->Base <= second->Limit - 0x1000 && second->Base <= first->Limit"),
)
# The scan must not warn about a BAR that the pass warns about.
bars_mutations = (
    ("scan-warns-about-outside", '            TRACE("PciDescribeBar: segment', '            WARNING("PciDescribeBar: segment'),
)
resources_mutations = (
    ("scan-warns-about-unassigned", "if (PciHostHasWindows(&host->Resources) && PciBarNeedsAddress",
     "if (host->Resources.Policy == PciHostWindowsAssignable && PciBarNeedsAddress"),
)
range_mutations = (
    ("fixed-low-memory", "    status = __AddRange(0, 0, __LOW_MEMORY_LIMIT, PciKeptOutLowMemory, 0);", "    status = OS_EOK;"),
    ("fixed-registers", "    status = __AddRange(0, __FIXED_REGISTERS_BASE, __FIXED_REGISTERS_LIMIT, PciKeptOutRegisters, 0);", "    status = OS_EOK;"),
    ("fixed-flash", "    status = __AddRange(0, __BIOS_FLASH_BASE, __BIOS_FLASH_LIMIT, PciKeptOutFlash, 0);", "    status = OS_EOK;"),
    ("fixed-ports", "    return __AddRange(1, 0, __LOW_PORTS_LIMIT, PciKeptOutLowPorts, 0);", "    return OS_EOK;"),
    ("madt-not-read", "    { ACPI_SIG_MADT, __ReadIoApics },\n", ""),
    ("hpet-not-read", "    { ACPI_SIG_HPET, __ReadHpet },\n", ""),
    ("dmar-not-read", "    { ACPI_SIG_DMAR, __ReadVtdUnits },\n", ""),
    ("ecam-not-read", "    { ACPI_SIG_MCFG, __ReadEcam },\n", ""),
    ("madt-every-type", "        if (entry->Type == ACPI_MADT_TYPE_IO_APIC) {", "        if (1) {"),
    ("dmar-every-type", "        if (entry->Type == ACPI_DMAR_TYPE_HARDWARE_UNIT) {", "        if (1) {"),
    ("madt-entry-past-end", "entry->Length < sizeof(ACPI_SUBTABLE_HEADER) || entry->Length > table->Length - offset",
     "entry->Length < sizeof(ACPI_SUBTABLE_HEADER)"),
    ("madt-entry-too-short", "            if (entry->Length < sizeof(ACPI_MADT_IO_APIC)) {", "            if (0) {"),
    ("dmar-entry-past-end", "entry->Length < sizeof(ACPI_DMAR_HEADER) || entry->Length > table->Length - offset",
     "entry->Length < sizeof(ACPI_DMAR_HEADER)"),
    ("dmar-entry-too-short", "            if (entry->Length < sizeof(ACPI_DMAR_HARDWARE_UNIT)) {", "            if (0) {"),
    ("madt-short-table", "    if (table->Length < sizeof(ACPI_TABLE_MADT)) {", "    if (0) {"),
    ("dmar-short-table", "    if (table->Length < sizeof(ACPI_TABLE_DMAR)) {", "    if (0) {"),
    ("dmar-size-ignored", "__REGISTER_PAGE_LENGTH << (unit->Size & __VTD_SIZE_MASK)", "__REGISTER_PAGE_LENGTH"),
    ("dmar-size-reserved-bits", "(unit->Size & __VTD_SIZE_MASK)", "(unit->Size & 0x1F)"),
    ("hpet-io-space", "hpet->Address.SpaceId != ACPI_ADR_SPACE_SYSTEM_MEMORY || ", ""),
    ("hpet-address-0", " || hpet->Address.Address == 0) {", ") {"),
    ("ecam-first-bus", "entries[i].Address + ((uint64_t)entries[i].StartBusNumber << 20)", "entries[i].Address"),
    ("ecam-last-bus", "((uint64_t)entries[i].EndBusNumber + 1)", "((uint64_t)entries[i].EndBusNumber)"),
    ("ecam-first-entry-only", "    for (size_t i = 0; i < count; i++) {\n        // The address", "    for (size_t i = 0; i < 1; i++) {\n        // The address"),
    ("ecam-not-validated", "    status = PciValidateMcfg(table, table->Length);", "    status = OS_EOK;"),
    ("ecam-empty-is-a-fault", "    if (status == OS_ENOENT) {\n        // The table lists no window.", "    if (0) {\n        // The table lists no window."),
    ("missing-table-is-a-fault", "    if (status == OS_ENOENT || status == OS_ENOTSUPPORTED) {", "    if (0) {"),
    ("motherboard-not-read", '    __NoteSource("motherboard devices", __ReadMotherboard());\n', ""),
    ("motherboard-fault-hidden", '__NoteSource("motherboard devices", __ReadMotherboard());', "__ReadMotherboard();"),
    ("motherboard-ports-as-memory", "__AddLength(result.Window.Space == PciAddressIo, result", "__AddLength(0, result"),
    ("roots-fault-hidden", '    __NoteSource("PCI roots", rootStatus);\n', ""),
    ("map-fault-hidden", '    __NoteSource("memory map", mapStatus);\n', ""),
    ("map-fault-overwritten", "        if (*mapStatus == OS_EOK) {", "        if (1) {"),
    ("incomplete-overwritten", "    __ReadRoots(&rootStatus, &mapStatus);\n", "    __ReadRoots(&rootStatus, &mapStatus);\n    g_state = PciKeptOutComplete;\n"),
    ("built-again", "    if (g_state != PciKeptOutNotLoaded) {", "    if (0) {"),
    ("unknown-range-used", "        if (result.Window.Attributes & PCI_WINDOW_RANGE_UNKNOWN) {", "        if (0) {"),
    ("root-window-bus-address", "__AddLength(__IsPortWindow(&result.Window), result.Window.PhysicalBase,",
     "__AddLength(__IsPortWindow(&result.Window), result.Window.BusBase,"),
    ("left-out-range-dropped", "PCI_WINDOW_RANGE_UNKNOWN) {", "PCI_WINDOW_LEFT_OUT) {"),
    ("map-of-left-out-range", "(result.Window.Attributes & PCI_WINDOW_LEFT_OUT) || __IsPort", "__IsPort"),
    ("map-first-entry-only", "        if (entryLimit >= windowLimit) {", "        if (1) {"),
    ("map-end-not-checked", "        if (entryLimit >= windowLimit) {", "        if (0) {"),
    ("map-next-start", "        range.Base = entryLimit + 1;", "        range.Base = entryLimit;"),
    ("map-type", "entry.Type == OSFIRMWAREMEMORYENTRY_RESERVED ?", "entry.Type != OSFIRMWAREMEMORYENTRY_RAM ?"),
    ("root-id-dropped", "PciKeptOutOtherRoot, root->Id);", "PciKeptOutOtherRoot, 0);"),
    ("memory-fault-hidden", "            return OS_EOOM;", "            return OS_EOK;"),
    ("end-not-checked", "length - 1 > UINT64_MAX - base ? UINT64_MAX : base + length - 1", "base + length"),
    ("match-own-root", "    if (range->Source == PciKeptOutOtherRoot && range->RootId == host->AcpiRootId) {", "    if (0) {"),
    ("match-own-root-any-source", "    if (range->Source == PciKeptOutOtherRoot && range->RootId", "    if (range->RootId"),
    ("match-kind", "isPort != range->IsPort || ", ""),
    ("match-start", "range->Limit < base ||", "range->Limit <= base ||"),
    ("match-end", "range->Base > limit) {", "range->Base >= limit) {"),
    ("cover-never", "        range->Base <= base && range->Limit >= limit) {", "        0) {"),
    ("cover-start", "        range->Base <= base && range->Limit >= limit) {", "        range->Limit >= limit) {"),
    ("cover-end", "        range->Base <= base && range->Limit >= limit) {", "        range->Base <= base) {"),
    ("cover-reserved", "(range->Source == PciKeptOutReserved || range->Source == PciKeptOutMotherboard)", "(range->Source == PciKeptOutMotherboard)"),
    ("cover-motherboard", "(range->Source == PciKeptOutReserved || range->Source == PciKeptOutMotherboard)", "(range->Source == PciKeptOutReserved)"),
    ("cover-ram", "(range->Source == PciKeptOutReserved ||", "(range->Source <= PciKeptOutReserved ||"),
    ("cover-every-source", "(range->Source == PciKeptOutReserved || range->Source == PciKeptOutMotherboard) &&", "1 &&"),
    ("bus-offset-base", "*baseOut = base - window->PhysicalBase + window->BusBase;", "*baseOut = base;"),
    ("bus-offset-limit", "*limitOut = limit - window->PhysicalBase + window->BusBase;", "*limitOut = limit;"),
    ("cut-start", "    base = range->Base > base ? range->Base : base;", "    base = range->Base;"),
    ("cut-end", "    limit = range->Limit < limit ? range->Limit : limit;", "    limit = range->Limit;"),
)
# These need the AArch64 build.
arm64_mutations = (
    ("arm64-fixed-ranges", "#if defined(__amd64__) || defined(__i386__)", "#if 1"),
    ("arm64-motherboard-ports", "        if (result.Window.Space == PciAddressIo && !__HAS_PORTS) {", "        if (0) {"),
    ("arm64-io-window-as-ports", "    return window->Space == PciAddressIo && __HAS_PORTS;", "    return window->Space == PciAddressIo;"),
    ("arm64-match-ports", "window->Space == PciAddressIo && host->IoResourcePolicy == PciIoResourcePorts;", "window->Space == PciAddressIo;"),
)


def write(name, source, *changes):
    for before, after in zip(changes[::2], changes[1::2]):
        if source.count(before) != 1:
            raise SystemExit(f"mutation anchor missing: {name}: {source.count(before)}")
        source = source.replace(before, after)
    (output / f"{name}.c").write_text(source)


names = []
for group, source, macro, fixture, arch in (
        (setup_mutations, "firmware-setup.c", "PCI_SETUP_SOURCE", "pci_firmware_setup_test.c", "host"),
        (header_mutations, "firmware-setup.h", "UNUSED_SOURCE", "pci_firmware_setup_test.c", "header"),
        (bars_mutations, "bars.c", "PCI_BARS_SOURCE", "pci_firmware_setup_test.c", "host"),
        (resources_mutations, "bar-resources.c", "PCI_RESOURCES_SOURCE", "pci_firmware_setup_test.c", "host"),
        (range_mutations, "kept-out-ranges.c", "KEPT_OUT_SOURCE", "kept_out_ranges_test.c", "host"),
        (arm64_mutations, "kept-out-ranges.c", "KEPT_OUT_SOURCE", "kept_out_ranges_test.c", "arm64")):
    for name, *changes in group:
        write(name, (pci / source).read_text(), *changes)
        names.append(f"{name} {macro} {fixture} {arch}")
(output / "names").write_text("\n".join(names) + "\n")
PYTHON
    while read -r mutation macro fixture arch; do
        extra=()
        [[ $arch == arm64 ]] && extra=("${arm64[@]}")
        if [[ $arch == header ]]; then
            # A copy of the header that is found before the one of the tree.
            mkdir -p "$temporary/$mutation-include/bus/pci"
            cp "$temporary/$mutation.c" "$temporary/$mutation-include/bus/pci/firmware-setup.h"
            extra=(-I "$temporary/$mutation-include")
        fi
        clang "${extra[@]}" "${flags[@]}" "-D$macro=\"$temporary/$mutation.c\"" \
            "$root/testing/firmware/$fixture" -o "$temporary/$mutation"
        status=0
        timeout 60 "$temporary/$mutation" > "$temporary/$mutation.log" 2>&1 || status=$?
        if [[ $status == 0 ]]; then
            echo "Mutation survived: $mutation" >&2
            exit 1
        fi
        # A walk over a window that never reaches its end.
        if [[ $status == 124 ]]; then
            echo "Mutation rejected: $mutation | the test does not end"
            continue
        fi
        # A read past the end of a table is caught by the address sanitizer.
        if ! grep -Eq '^line [0-9]+:|ERROR: AddressSanitizer: heap-buffer-overflow' "$temporary/$mutation.log"; then
            cat "$temporary/$mutation.log" >&2
            echo "Mutation did not reach a test assertion: $mutation" >&2
            exit 1
        fi
        echo "Mutation rejected: $mutation | $(grep -E -m1 '^line [0-9]+:|ERROR: AddressSanitizer' "$temporary/$mutation.log")"
    done < "$temporary/names"
fi
