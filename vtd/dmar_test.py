#!/usr/bin/env python3
"""Test the DMAR table decoder (kernel/arch/x86/iommu/dmar.c) on the host.

The production dmar.c and dmar.h are copied into a temporary tree with the
test, so a mutation never touches the working tree. The test is built as an
AMD64 program with the address and undefined behaviour sanitizers. Then
dmar.c is compiled for amd64-uml-vali with the kernel's flags, and dmar.h
is checked on its own.

--mutation-check breaks the decoder in copies of dmar.c, one change at a
time. A copy counts as rejected only when the test stops at an assertion,
with no sanitizer report.
"""
import argparse
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
DMAR = Path("kernel/arch/x86/iommu/dmar.c")
HEADER = Path("kernel/arch/x86/iommu/dmar.h")
TEST = Path("testing/vtd/dmar_test.c")

# (name, path, before, after). "before" must occur exactly once.
MUTATIONS = (
    # Header.
    ("checksum ignored", DMAR,
     "if (checksum != 0) {", "if (0) {"),
    ("length field below the table length accepted", DMAR,
     "if (dmar->Header.Length != length) {", "if (dmar->Header.Length > length) {"),
    ("length field above the table length accepted", DMAR,
     "if (dmar->Header.Length != length) {", "if (dmar->Header.Length < length) {"),
    ("signature ignored", DMAR,
     "if (memcmp(dmar->Header.Signature, ACPI_SIG_DMAR, ACPI_NAMESEG_SIZE) != 0) {", "if (0) {"),
    ("table shorter than the DMAR header accepted", DMAR,
     "if (length < sizeof(ACPI_TABLE_DMAR)) {", "if (length < sizeof(ACPI_TABLE_HEADER)) {"),
    ("width field taken as the width", DMAR,
     "width = (uint32_t)dmar->Width + 1;", "width = dmar->Width;"),
    ("narrow width accepted", DMAR,
     "if (width < __DMAR_MIN_ADDRESS_WIDTH ||", "if (0 ||"),
    ("width above 64 accepted", DMAR,
     "|| width > __DMAR_MAX_ADDRESS_WIDTH) {", ") {"),
    ("header flags not kept", DMAR,
     "catalogue->Flags = dmar->Flags;", "catalogue->Flags = 0;"),
    # Entries.
    ("entry of exactly a header refused", DMAR,
     "if (remaining < sizeof(ACPI_DMAR_HEADER)) {", "if (remaining <= sizeof(ACPI_DMAR_HEADER)) {"),
    ("entry shorter than its header accepted", DMAR,
     "if (header->Length < sizeof(ACPI_DMAR_HEADER) ||", "if (header->Length == 0 ||"),
    ("last entry refused", DMAR,
     "|| header->Length > remaining) {", "|| header->Length >= remaining) {"),
    ("unit entry shorter than its fields accepted", DMAR,
     "if (length < sizeof(ACPI_DMAR_HARDWARE_UNIT)) {", "if (length < sizeof(ACPI_DMAR_HEADER)) {"),
    ("reserved memory entry shorter than its fields accepted", DMAR,
     "if (length < sizeof(ACPI_DMAR_RESERVED_MEMORY)) {", "if (length < sizeof(ACPI_DMAR_HEADER)) {"),
    ("unit devices read one byte short", DMAR,
     "        offset + length,\n        &unit->FirstDevice,",
     "        offset + length - 1,\n        &unit->FirstDevice,"),
    ("reserved memory devices read from its fields", DMAR,
     "offset + (uint32_t)sizeof(ACPI_DMAR_RESERVED_MEMORY),",
     "offset + (uint32_t)sizeof(ACPI_DMAR_HARDWARE_UNIT),"),
    # Device entries.
    ("device entry without a path step accepted", DMAR,
     "if (scope->Length < sizeof(ACPI_DMAR_DEVICE_SCOPE) + sizeof(ACPI_DMAR_PCI_PATH) ||",
     "if (scope->Length < sizeof(ACPI_DMAR_DEVICE_SCOPE) ||"),
    ("last device entry refused", DMAR,
     "scope->Length > remaining ||", "scope->Length >= remaining ||"),
    ("half path step accepted", DMAR,
     "% sizeof(ACPI_DMAR_PCI_PATH) != 0) {", "% 1 != 0) {"),
    ("device type 0 kept", DMAR,
     "if (scope->EntryType < ACPI_DMAR_SCOPE_TYPE_ENDPOINT ||", "if (0 ||"),
    ("device type 6 kept", DMAR,
     "scope->EntryType > ACPI_DMAR_SCOPE_TYPE_NAMESPACE) {", "scope->EntryType > 6) {"),
    ("path of the limit refused", DMAR,
     "if (pathLength > X86_DMAR_MAX_PATH) {", "if (pathLength >= X86_DMAR_MAX_PATH) {"),
    ("device limit one short", DMAR,
     "if (catalogue->DeviceCount == X86_DMAR_MAX_DEVICES) {",
     "if (catalogue->DeviceCount == X86_DMAR_MAX_DEVICES - 1) {"),
    ("device number 32 accepted", DMAR,
     "steps[i].Device > __PCI_MAX_DEVICE", "steps[i].Device > 32"),
    ("function number 8 accepted", DMAR,
     "steps[i].Function > __PCI_MAX_FUNCTION", "steps[i].Function > 8"),
    ("device type not kept", DMAR,
     "device->Type = (enum X86DmarDeviceType)scope->EntryType;", "device->Type = X86DmarDeviceEndpoint;"),
    ("enumeration ID not kept", DMAR,
     "device->EnumerationID = scope->EnumerationId;", "device->EnumerationID = 0;"),
    ("start bus not kept", DMAR,
     "device->StartBus = scope->Bus;", "device->StartBus = 0;"),
    ("path function not kept", DMAR,
     "device->Path[i].Function = steps[i].Function;", "device->Path[i].Function = 0;"),
    # Units.
    ("unit limit one short", DMAR,
     "if (catalogue->UnitCount == X86_DMAR_MAX_UNITS) {",
     "if (catalogue->UnitCount == X86_DMAR_MAX_UNITS - 1) {"),
    ("register base zero accepted", DMAR,
     "if (entry->Address == 0 ||", "if (0 ||"),
    ("register base off a page accepted", DMAR,
     "(entry->Address & (__DMAR_PAGE_SIZE - 1)) != 0 ||", "0 ||"),
    ("register window past the address space accepted", DMAR,
     "registerLength - 1 > UINT64_MAX - entry->Address) {", "0) {"),
    ("register window to the last byte refused", DMAR,
     "registerLength - 1 > UINT64_MAX - entry->Address) {", "registerLength > UINT64_MAX - entry->Address) {"),
    ("register window size ignored", DMAR,
     "registerLength = __DMAR_PAGE_SIZE << (entry->Size & __DMAR_UNIT_SIZE_MASK);",
     "registerLength = __DMAR_PAGE_SIZE;"),
    ("upper size bits used", DMAR,
     "(entry->Size & __DMAR_UNIT_SIZE_MASK)", "(entry->Size & 0x1F)"),
    ("unit flags not kept", DMAR,
     "unit->Flags = entry->Flags;", "unit->Flags = 0;"),
    ("unit segment not kept", DMAR,
     "unit->Segment = entry->Segment;", "unit->Segment = 0;"),
    # Reserved memory.
    ("reserved memory limit one short", DMAR,
     "if (catalogue->ReservedMemoryCount == X86_DMAR_MAX_RESERVED_MEMORY) {",
     "if (catalogue->ReservedMemoryCount == X86_DMAR_MAX_RESERVED_MEMORY - 1) {"),
    ("reserved base off a page accepted", DMAR,
     "if ((entry->BaseAddress & (__DMAR_PAGE_SIZE - 1)) != 0 ||", "if (0 ||"),
    ("reserved end off a page accepted", DMAR,
     "(entry->EndAddress & (__DMAR_PAGE_SIZE - 1)) != __DMAR_PAGE_SIZE - 1 ||", "0 ||"),
    ("reserved end below base accepted", DMAR,
     "entry->EndAddress < entry->BaseAddress) {", "0) {"),
    ("reserved end not kept", DMAR,
     "memory->End = entry->EndAddress;", "memory->End = entry->BaseAddress + 0xFFF;"),
    ("reserved segment not kept", DMAR,
     "memory->Segment = entry->Segment;", "memory->Segment = 0;"),
    # Rules between units.
    ("overlapping windows accepted", DMAR,
     "if (unit->RegisterBase <= otherLast && other->RegisterBase <= unitLast) {", "if (0) {"),
    ("only equal bases refused", DMAR,
     "if (unit->RegisterBase <= otherLast && other->RegisterBase <= unitLast) {",
     "if (unit->RegisterBase == other->RegisterBase) {"),
    ("touching windows refused", DMAR,
     "if (unit->RegisterBase <= otherLast && other->RegisterBase <= unitLast) {",
     "if (unit->RegisterBase <= otherLast + 1 && other->RegisterBase <= unitLast + 1) {"),
    ("units of other segments compared", DMAR,
     "            if (unit->Segment != other->Segment) {\n                continue;",
     "            if (0) {\n                continue;"),
    ("one INCLUDE_PCI_ALL unit refused with any other", DMAR,
     "(other->Flags & X86_DMAR_UNIT_INCLUDE_PCI_ALL) != 0) {", "1) {"),
    ("two INCLUDE_PCI_ALL units accepted", DMAR,
     "(other->Flags & X86_DMAR_UNIT_INCLUDE_PCI_ALL) != 0) {", "0) {"),
    ("devices named by two units accepted", DMAR,
     "status = __CheckSharedDevices(catalogue, j, i);", "status = OS_EOK;"),
    ("bridge of the later unit not checked", DMAR,
     "__NamesDevice(left, right->StartBus, right->Path, right->PathLength) ||\n"
     "                __NamesDevice(right, left->StartBus, left->Path, left->PathLength)) {",
     "__NamesDevice(left, right->StartBus, right->Path, right->PathLength)) {"),
    ("I/O APIC of the later unit compared", DMAR,
     "            if (!__IsPciDevice(right)) {\n                continue;",
     "            if (0) {\n                continue;"),
    ("I/O APIC of the earlier unit compared", DMAR,
     "        if (!__IsPciDevice(left)) {\n            continue;",
     "        if (0) {\n            continue;"),
    # Lookups.
    ("endpoint names devices below it", DMAR,
     "        if (device->PathLength != pathLength) {", "        if (device->PathLength > pathLength) {"),
    ("bridge names only itself", DMAR,
     "        if (device->PathLength > pathLength) {", "        if (device->PathLength != pathLength) {"),
    ("I/O APIC entries matched", DMAR,
     "    } else {\n        return false;\n    }\n", "    }\n"),
    ("start bus not compared", DMAR,
     "if (device->StartBus != startBus) {", "if (0) {"),
    ("path device not compared", DMAR,
     "if (device->Path[i].Device != path[i].Device ||", "if (0 ||"),
    ("path function not compared", DMAR,
     "device->Path[i].Function != path[i].Function) {", "0) {"),
    ("INCLUDE_PCI_ALL unit wins", DMAR,
     "if (__AnyNamesDevice(catalogue, unit->FirstDevice, unit->DeviceCount, startBus, path, pathLength)) {",
     "if (0) {"),
    ("only the first device entry matched", DMAR,
     "    for (uint32_t i = 0; i < deviceCount; i++) {", "    for (uint32_t i = 0; i < 1 && i < deviceCount; i++) {"),
    ("named lookup ignores the segment", DMAR,
     "        if (unit->Segment != segment) {\n            continue;",
     "        if (0) {\n            continue;"),
    ("INCLUDE_PCI_ALL unit of another segment", DMAR,
     "if (unit->Segment == segment && (unit->Flags & X86_DMAR_UNIT_INCLUDE_PCI_ALL) != 0) {",
     "if ((unit->Flags & X86_DMAR_UNIT_INCLUDE_PCI_ALL) != 0) {"),
    ("lookup on a catalogue that is not decoded", DMAR,
     "        catalogue->State != X86DmarCatalogueDecoded) {\n        return OS_EINVALPARAMS;\n    }\n\n    // The decoder",
     "        0) {\n        return OS_EINVALPARAMS;\n    }\n\n    // The decoder"),
    ("empty path accepted", DMAR,
     "pathLength == 0 || unitIndexOut", "unitIndexOut"),
    # Decoding and reading.
    ("catalogue never marked decoded", DMAR,
     "    catalogue->State = X86DmarCatalogueDecoded;\n", ""),
    ("refused table leaves its records", DMAR,
     "    // the caller can't use part of a table.\n    memset(catalogue, 0, sizeof(*catalogue));\n", ""),
    ("catalogue not cleared first", DMAR,
     "    memset(catalogue, 0, sizeof(*catalogue));\n    if (table == NULL) {", "    if (table == NULL) {"),
    ("missing table logged as an error", DMAR,
     "if (status == OS_ENOENT) {\n        // No VT-d described.", "if (0) {\n        // No VT-d described."),
    ("read decodes only the header", DMAR,
     "X86DmarDecode(header, header->Length, catalogue);",
     "X86DmarDecode(header, sizeof(ACPI_TABLE_DMAR), catalogue);"),
    # Reserved memory count.
    ("reserved memory matched by its first device only", DMAR,
     "        if (foundIndex == unitIndex) {\n            return OS_EOK;\n        }\n",
     "        return foundIndex == unitIndex ? OS_EOK : OS_ENOENT;\n"),
    ("reserved memory counted for every unit", DMAR,
     "if (foundIndex == unitIndex) {", "if (1) {"),
    ("reserved memory of other units counted", DMAR,
     "        status = X86DmarMatchReservedMemory(catalogue, i, unitIndex);\n        if (status == OS_ENOENT) {\n            continue;",
     "        status = X86DmarMatchReservedMemory(catalogue, i, unitIndex);\n        if (status == OS_ENOENT) {\n            count++;\n            continue;"),
    ("reserved memory index past the entries accepted", DMAR,
     "memoryIndex >= catalogue->ReservedMemoryCount || unitIndex", "unitIndex"),
    ("reserved memory matched with a unit index past the units", DMAR,
     "memoryIndex >= catalogue->ReservedMemoryCount || unitIndex >= catalogue->UnitCount) {",
     "memoryIndex >= catalogue->ReservedMemoryCount) {"),
    ("reserved memory matched in a catalogue that is not decoded", DMAR,
     "if (catalogue == NULL || catalogue->State != X86DmarCatalogueDecoded ||\n        memoryIndex",
     "if (catalogue == NULL ||\n        memoryIndex"),
    ("unit index past the units accepted", DMAR,
     "unitIndex >= catalogue->UnitCount) {\n        return OS_EINVALPARAMS;\n    }\n\n    for (uint32_t i",
     "0) {\n        return OS_EINVALPARAMS;\n    }\n\n    for (uint32_t i"),
    ("I/O APIC of reserved memory counted", DMAR,
     "        if (!__IsPciDevice(device)) {\n            continue;\n        }\n\n        status",
     "        status"),
    # Reserved memory of one device.
    ("reserved memory of other segments listed", DMAR,
     "if (memory->Segment != segment ||\n", "if (0 ||\n"),
    ("reserved memory of every device listed", DMAR,
     "            !__AnyNamesDevice(catalogue, memory->FirstDevice, memory->DeviceCount, startBus, path, pathLength)) {",
     "            0) {"),
    ("reserved memory matched from the first device entry of the table", DMAR,
     "!__AnyNamesDevice(catalogue, memory->FirstDevice, memory->DeviceCount,",
     "!__AnyNamesDevice(catalogue, 0, memory->DeviceCount,"),
    ("reserved memory cut to the capacity", DMAR,
     "        if (count == capacity) {\n            return OS_ENOTSUPPORTED;\n        }\n",
     "        if (count == capacity) {\n            break;\n        }\n"),
    ("reserved memory of the full capacity refused", DMAR,
     "        if (count == capacity) {\n            return OS_ENOTSUPPORTED;", "        if (count + 1 >= capacity) {\n            return OS_ENOTSUPPORTED;"),
    ("last byte of reserved memory listed as the end", DMAR,
     "ranges[count].Last = memory->End;", "ranges[count].Last = memory->End + 1;"),
    ("count written for a list that does not fit", DMAR,
     "        if (count == capacity) {\n            return OS_ENOTSUPPORTED;", "        if (count == capacity) {\n            *countOut = count;\n            return OS_ENOTSUPPORTED;"),
    ("reserved memory of an empty path", DMAR,
     "pathLength == 0 || ranges == NULL ||", "ranges == NULL ||"),
    ("reserved memory of a catalogue that is not decoded", DMAR,
     "ranges == NULL || countOut == NULL ||\n        catalogue->State != X86DmarCatalogueDecoded) {",
     "ranges == NULL || countOut == NULL) {"),

    # Namespace device count.
    ("every device entry counted as a namespace device", DMAR,
     "if (catalogue->Devices[unit->FirstDevice + i].Type == X86DmarDeviceNamespace) {", "if (true) {"),
    ("no namespace device counted", DMAR,
     "if (catalogue->Devices[unit->FirstDevice + i].Type == X86DmarDeviceNamespace) {", "if (false) {"),
    ("namespace devices counted from the first device entry", DMAR,
     "catalogue->Devices[unit->FirstDevice + i].Type", "catalogue->Devices[i].Type"),
    ("namespace devices of every entry counted", DMAR,
     "i < unit->DeviceCount; i++) {\n        if (catalogue->Devices[unit->FirstDevice + i]",
     "unit->FirstDevice + i < catalogue->DeviceCount; i++) {\n        if (catalogue->Devices[unit->FirstDevice + i]"),
    ("only one namespace device counted", DMAR,
     "X86DmarDeviceNamespace) {\n            count++;", "X86DmarDeviceNamespace) {\n            count = 1;"),
    ("namespace count of a unit index past the units accepted", DMAR,
     "unitIndex >= catalogue->UnitCount) {\n        return OS_EINVALPARAMS;\n    }\n\n    unit =",
     "0) {\n        return OS_EINVALPARAMS;\n    }\n\n    unit ="),
    ("namespace count of a catalogue that is not decoded", DMAR,
     "catalogue->State != X86DmarCatalogueDecoded || unitIndex >= catalogue->UnitCount) {\n"
     "        return OS_EINVALPARAMS;\n    }\n\n    unit =",
     "unitIndex >= catalogue->UnitCount) {\n        return OS_EINVALPARAMS;\n    }\n\n    unit ="),
)


def prepare(output, mutation):
    for path in (DMAR, HEADER, TEST):
        target = output / path
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(ROOT / path, target)
    if mutation:
        name, path, before, after = mutation
        source = (output / path).read_text()
        assert source.count(before) == 1, (name, source.count(before))
        (output / path).write_text(source.replace(before, after))


def build(output):
    flags = [os.environ.get("CC", "clang"), "-std=c11", "-DVALI", "-fms-extensions",
             "-fasm-blocks", "-DKERNELAPI=", "-DKERNELABI=", "-DSERVICEAPI=static inline",
             "-DSERVICEABI=", "-DLIBC_KERNEL", "-D__LIBDS_KERNEL__", "-D__amd64__",
             '-DPRIuIN="zu"', '-DPRIiIN="zi"', '-DPRIxIN="zx"', "-D__OSCONFIG_ACPI_SUPPORT",
             "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
             # A mutation can leave a local variable or a helper unused.
             "-Wno-unused-variable", "-Wno-unused-function",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g"]
    for directory in ("testing/include", "kernel/include", "librt/libos/include",
                      "librt/libacpi/source/include"):
        flags += ["-I" + str(ROOT / directory)]
    for directory in ("librt/libds/include", "librt/libddk/system/include", "boot/include"):
        flags += ["-isystem", str(ROOT / directory)]
    binary = output / "dmar-test"
    subprocess.run(flags + [str(output / TEST), str(output / DMAR), "-o", str(binary)], check=True)
    return binary


def host_run(output, mutation=None):
    prepare(output, mutation)
    binary = build(output)
    result = subprocess.run([str(binary)], timeout=120, capture_output=mutation is not None,
                            env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})
    if mutation is None:
        result.check_returncode()
        return
    text = result.stdout + result.stderr
    if (result.returncode != -signal.SIGABRT or b"Assertion" not in result.stderr
            or b"AddressSanitizer" in text or b"runtime error:" in text):
        raise AssertionError(f"Mutation did not fail cleanly at an assertion: {mutation[0]}\n"
                             + text.decode(errors="replace"))


def compile_target(output):
    flags = [os.environ.get("VALI_CLANG", "/usr/local/valicc/bin/clang"),
             "--target=amd64-uml-vali", "-std=gnu11", "-fms-extensions", "-ffreestanding",
             "-nostdlibinc", "-O2", "-Wall", "-Werror", "-mno-sse", "-Wno-address-of-packed-member",
             "-D__LIBDS_KERNEL__", "-DLIBC_KERNEL", "-D__OSCONFIG_ACPI_SUPPORT"]
    for directory in ("kernel/include", "boot/include", "librt/libc/include", "librt/libos/include",
                      "librt/libddk/system/include", "librt/libds/include", "librt/libacpi/source/include"):
        flags += ["-I" + str(ROOT / directory)]
    subprocess.run(flags + ["-c", str(ROOT / DMAR), "-o", str(output / "dmar.obj")], check=True)
    header = output / "header.c"
    header.write_text('#include "' + str(ROOT / HEADER) + '"\n')
    subprocess.run(flags + ["-fsyntax-only", str(header)], check=True)
    print("DMAR decoder: AMD64 production compilation and standalone header passed", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-dmar-") as temporary:
        host_run(Path(temporary) / "original")
        compile_target(Path(temporary))
        if args.mutation_check:
            for index, mutation in enumerate(MUTATIONS):
                host_run(Path(temporary) / f"mutation-{index}", mutation)
                print(f"Rejected mutation: {mutation[0]}", flush=True)


if __name__ == "__main__":
    main()
