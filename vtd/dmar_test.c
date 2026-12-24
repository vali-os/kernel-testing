/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * Host test of the DMAR table decoder (kernel/arch/x86/iommu/dmar.c). The
 * runner (dmar_test.py) builds the production dmar.c with this file, with
 * the address and undefined behaviour sanitizers.
 *
 * - The DMAR table of QEMU 11.1.4 q35 with -device intel-iommu, as it was
 *   dumped from a running machine. Every decoded field and the lookups.
 * - Tables the test builds byte by byte, at the offsets of the VT-d
 *   specification. The builder does not use ACPICA's structures, so a wrong
 *   structure size in dmar.c can't make the test input match.
 * - Every refusal. A refused table must log one error and leave an empty
 *   catalogue that the lookups refuse.
 * - Cut tables and single changed bytes, which must never make the decoder
 *   read outside the table.
 *
 * Each table is handed to the decoder in an allocation of exactly its
 * length, so the address sanitizer stops a read past the end.
 */

#include "../../kernel/arch/x86/iommu/dmar.h"
#include <dma/iommu/backend.h>
#include <firmware/acpi/tables.h>
#include <log.h>
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Device entry type codes of the specification.
#define TEST_ENDPOINT  1
#define TEST_BRIDGE    2
#define TEST_IOAPIC    3
#define TEST_HPET      4
#define TEST_NAMESPACE 5

// Entry type codes of the specification.
#define TEST_UNIT     0
#define TEST_RESERVED 1
#define TEST_ATSR     2
#define TEST_RHSA     3
#define TEST_ANDD     4
#define TEST_SATC     5
#define TEST_SIDP     6

// Offsets in the table header.
#define TEST_LENGTH_OFFSET   4
#define TEST_CHECKSUM_OFFSET 9
#define TEST_WIDTH_OFFSET    36
#define TEST_HEADER_SIZE     48

// Room for the largest table the test builds: 257 device entries of 8 bytes
// with their unit headers.
#define TEST_TABLE_CAPACITY 8192

// The most entries whose start the builder remembers.
#define TEST_MAX_STARTS 64

// A path for the table builder: the number of steps, then the device and
// function bytes. PATH(0x1f, 2) is the one step 1f.2.
#define PATH(...) (uint32_t)(sizeof((const uint8_t[]){ __VA_ARGS__ }) / 2), (const uint8_t[]){ __VA_ARGS__ }

// A path for the lookups: the steps, then their number.
// STEPS({ 0x1f, 2 }) is the one step 1f.2.
#define STEPS(...) (const X86DmarPathStep_t[]){ __VA_ARGS__ }, \
    (uint32_t)(sizeof((const X86DmarPathStep_t[]){ __VA_ARGS__ }) / sizeof(X86DmarPathStep_t))

// The DMAR table of QEMU 11.1.4 q35 with -device intel-iommu and default
// options (build/iommu-5b-work/q35-dmar-default.bin, 112 bytes). Host address
// width 48, interrupt remapping flag set, one unit at 0xFED90000 without
// INCLUDE_PCI_ALL, an I/O APIC entry and five endpoint entries on bus 0.
static const uint8_t g_q35Table[] = {
    0x44, 0x4d, 0x41, 0x52, 0x70, 0x00, 0x00, 0x00, 0x01, 0x1f, 0x42, 0x4f, 0x43, 0x48, 0x53, 0x20,
    0x42, 0x58, 0x50, 0x43, 0x20, 0x20, 0x20, 0x20, 0x01, 0x00, 0x00, 0x00, 0x42, 0x58, 0x50, 0x43,
    0x01, 0x00, 0x00, 0x00, 0x2f, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xd9, 0xfe, 0x00, 0x00, 0x00, 0x00,
    0x03, 0x08, 0x00, 0x00, 0x00, 0xff, 0x00, 0x00, 0x01, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x01, 0x08, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x01, 0x08, 0x00, 0x00, 0x00, 0x00, 0x1f, 0x00,
    0x01, 0x08, 0x00, 0x00, 0x00, 0x00, 0x1f, 0x02, 0x01, 0x08, 0x00, 0x00, 0x00, 0x00, 0x1f, 0x03
};

struct TestTable {
    uint8_t  Bytes[TEST_TABLE_CAPACITY];
    uint32_t Length;
    // Offset of the entry that TestAddDevice adds to.
    uint32_t Entry;
    // Offsets where entries start, for the cut tables.
    uint32_t Starts[TEST_MAX_STARTS];
    uint32_t StartCount;
};

static X86DmarCatalogue_t g_catalogue;
static X86DmarCatalogue_t g_empty;
static struct TestTable   g_table;

// Log lines by level, the last error line and the debug lines for skipped
// entries.
static unsigned int g_logs[OSSYSLOGLEVEL_ERROR + 1];
static char         g_lastError[512];
static unsigned int g_skipLines;

// What the fake AcpiTableFind answers.
static oserr_t        g_findStatus;
static const uint8_t* g_findTable;
static size_t         g_findLength;
static unsigned int   g_findCalls;
static void*          g_findCopy;

void
LogAppendMessage(
    enum OSSysLogLevel level,
    const char*        format,
    ...)
{
    char    text[512];
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);

    assert(level <= OSSYSLOGLEVEL_ERROR);
    g_logs[level]++;
    if (level == OSSYSLOGLEVEL_ERROR) {
        memcpy(g_lastError, text, sizeof(g_lastError));
    }
    if (level == OSSYSLOGLEVEL_DEBUG && strncmp(text, "DMAR: skipped", 13) == 0) {
        g_skipLines++;
    }
}

// The kernel's table reader keeps tables mapped for good. The fake hands out
// a copy of exactly the table's length, which the next call replaces.
oserr_t
AcpiTableFind(
    const char*               signature,
    uint32_t                  instance,
    const ACPI_TABLE_HEADER** tableOut)
{
    assert(memcmp(signature, "DMAR", 4) == 0 && instance == 0 && tableOut != NULL);
    g_findCalls++;
    if (g_findStatus != OS_EOK) {
        return g_findStatus;
    }

    free(g_findCopy);
    g_findCopy = malloc(g_findLength);
    assert(g_findCopy != NULL);
    memcpy(g_findCopy, g_findTable, g_findLength);
    *tableOut = g_findCopy;
    return OS_EOK;
}

static void
TestResetLogs(void)
{
    memset(g_logs, 0, sizeof(g_logs));
    memset(g_lastError, 0, sizeof(g_lastError));
    g_skipLines = 0;
}

static void
TestPut16(
    uint8_t* bytes,
    uint32_t offset,
    uint16_t value)
{
    bytes[offset] = (uint8_t)value;
    bytes[offset + 1] = (uint8_t)(value >> 8);
}

static uint16_t
TestGet16(
    const uint8_t* bytes,
    uint32_t       offset)
{
    return (uint16_t)(bytes[offset] | (bytes[offset + 1] << 8));
}

static void
TestPut32(
    uint8_t* bytes,
    uint32_t offset,
    uint32_t value)
{
    TestPut16(bytes, offset, (uint16_t)value);
    TestPut16(bytes, offset + 2, (uint16_t)(value >> 16));
}

static void
TestPut64(
    uint8_t* bytes,
    uint32_t offset,
    uint64_t value)
{
    TestPut32(bytes, offset, (uint32_t)value);
    TestPut32(bytes, offset + 4, (uint32_t)(value >> 32));
}

// Sets the checksum byte so that the first length bytes sum to zero.
static void
TestFixChecksum(
    uint8_t* bytes,
    size_t   length)
{
    uint8_t sum = 0;

    bytes[TEST_CHECKSUM_OFFSET] = 0;
    for (size_t i = 0; i < length; i++) {
        sum = (uint8_t)(sum + bytes[i]);
    }
    bytes[TEST_CHECKSUM_OFFSET] = (uint8_t)(0x100 - sum);
}

// Starts a table with the given width field (address bits minus one) and
// header flags.
static void
TestBegin(
    uint8_t widthField,
    uint8_t flags)
{
    memset(&g_table, 0, sizeof(g_table));
    memcpy(g_table.Bytes, "DMAR", 4);
    g_table.Bytes[8] = 1;
    memcpy(g_table.Bytes + 10, "VALI  ", 6);
    g_table.Bytes[TEST_WIDTH_OFFSET] = widthField;
    g_table.Bytes[TEST_WIDTH_OFFSET + 1] = flags;
    g_table.Length = TEST_HEADER_SIZE;
}

// Adds an entry of the given type with length zero bytes after its header.
static uint32_t
TestAddEntry(
    uint16_t type,
    uint16_t length)
{
    uint32_t offset = g_table.Length;

    assert(offset + length <= TEST_TABLE_CAPACITY);
    assert(g_table.StartCount < TEST_MAX_STARTS);
    TestPut16(g_table.Bytes, offset, type);
    TestPut16(g_table.Bytes, offset + 2, length);
    g_table.Length += length;
    g_table.Entry = offset;
    g_table.Starts[g_table.StartCount++] = offset;
    return offset;
}

static uint32_t
TestAddUnit(
    uint8_t  flags,
    uint8_t  size,
    uint16_t segment,
    uint64_t address)
{
    uint32_t offset = TestAddEntry(TEST_UNIT, 16);

    g_table.Bytes[offset + 4] = flags;
    g_table.Bytes[offset + 5] = size;
    TestPut16(g_table.Bytes, offset + 6, segment);
    TestPut64(g_table.Bytes, offset + 8, address);
    return offset;
}

static uint32_t
TestAddReserved(
    uint16_t segment,
    uint64_t base,
    uint64_t end)
{
    uint32_t offset = TestAddEntry(TEST_RESERVED, 24);

    TestPut16(g_table.Bytes, offset + 6, segment);
    TestPut64(g_table.Bytes, offset + 8, base);
    TestPut64(g_table.Bytes, offset + 16, end);
    return offset;
}

// Adds a device entry to the last unit or reserved memory entry and grows
// that entry's length.
static void
TestAddDevice(
    uint8_t        type,
    uint8_t        enumerationId,
    uint8_t        bus,
    uint32_t       steps,
    const uint8_t* path)
{
    uint32_t offset = g_table.Length;
    uint32_t length = 6 + 2 * steps;

    assert(length <= UINT8_MAX && offset + length <= TEST_TABLE_CAPACITY);
    g_table.Bytes[offset] = type;
    g_table.Bytes[offset + 1] = (uint8_t)length;
    g_table.Bytes[offset + 4] = enumerationId;
    g_table.Bytes[offset + 5] = bus;
    memcpy(g_table.Bytes + offset + 6, path, 2 * steps);
    g_table.Length += length;
    TestPut16(g_table.Bytes, g_table.Entry + 2,
              (uint16_t)(TestGet16(g_table.Bytes, g_table.Entry + 2) + length));
}

// Sets the length field and the checksum.
static void
TestFinish(void)
{
    TestPut32(g_table.Bytes, TEST_LENGTH_OFFSET, g_table.Length);
    TestFixChecksum(g_table.Bytes, g_table.Length);
}

// Decodes a copy of exactly length bytes into a catalogue that starts out
// filled with a pattern, so a field the decoder forgets to set shows.
static oserr_t
TestDecode(
    const uint8_t* bytes,
    size_t         length)
{
    uint8_t* copy = malloc(length == 0 ? 1 : length);
    oserr_t  status;

    assert(copy != NULL);
    memcpy(copy, bytes, length);
    memset(&g_catalogue, 0xA5, sizeof(g_catalogue));
    status = X86DmarDecode(copy, length, &g_catalogue);
    free(copy);
    return status;
}

static void
TestExpectEmpty(void)
{
    DMAIOMMUReservedRange_t range;
    uint32_t                index = UINT32_MAX;
    uint32_t                count = UINT32_MAX;

    assert(memcmp(&g_catalogue, &g_empty, sizeof(g_catalogue)) == 0);
    assert(g_catalogue.State == X86DmarCatalogueEmpty);
    assert(X86DmarFindUnit(&g_catalogue, 0, 0, STEPS({ 0, 0 }), &index) == OS_EINVALPARAMS);
    assert(X86DmarFindReservedMemory(&g_catalogue, 0, 0, STEPS({ 0, 0 }), &range, 1, &count) == OS_EINVALPARAMS);
    assert(X86DmarMatchReservedMemory(&g_catalogue, 0, 0) == OS_EINVALPARAMS);
    assert(X86DmarCountReservedMemory(&g_catalogue, 0, &count) == OS_EINVALPARAMS);
    assert(X86DmarCountNamespaceDevices(&g_catalogue, 0, &count) == OS_EINVALPARAMS);
    assert(index == UINT32_MAX && count == UINT32_MAX);
}

// Decodes and expects the table to be refused with one error line and an
// empty catalogue.
static void
TestExpectRefused(
    const uint8_t* bytes,
    size_t         length,
    oserr_t        expected)
{
    oserr_t status;

    TestResetLogs();
    status = TestDecode(bytes, length);
    if (status != expected || g_logs[OSSYSLOGLEVEL_ERROR] != 1) {
        fprintf(stderr, "status %u, expected %u, %u error lines, last: %s\n",
                status, expected, g_logs[OSSYSLOGLEVEL_ERROR], g_lastError);
    }
    assert(status == expected);
    assert(g_logs[OSSYSLOGLEVEL_ERROR] == 1);
    TestExpectEmpty();
}

static void
TestExpectDecoded(
    const uint8_t* bytes,
    size_t         length)
{
    oserr_t status;

    TestResetLogs();
    status = TestDecode(bytes, length);
    if (status != OS_EOK) {
        fprintf(stderr, "status %u, last error: %s\n", status, g_lastError);
    }
    assert(status == OS_EOK);
    assert(g_logs[OSSYSLOGLEVEL_ERROR] == 0);
    assert(g_catalogue.State == X86DmarCatalogueDecoded);
}

static void
TestRefuseTable(
    oserr_t expected)
{
    TestFinish();
    TestExpectRefused(g_table.Bytes, g_table.Length, expected);
}

static void
TestDecodeTable(void)
{
    TestFinish();
    TestExpectDecoded(g_table.Bytes, g_table.Length);
}

static void
TestExpectDevice(
    uint32_t       index,
    uint8_t        type,
    uint8_t        enumerationId,
    uint8_t        bus,
    uint32_t       steps,
    const uint8_t* path)
{
    const X86DmarDevice_t* device = &g_catalogue.Devices[index];

    assert(index < g_catalogue.DeviceCount);
    assert(device->Type == (enum X86DmarDeviceType)type);
    assert(device->EnumerationID == enumerationId);
    assert(device->StartBus == bus);
    assert(device->PathLength == steps);
    for (uint32_t i = 0; i < steps; i++) {
        assert(device->Path[i].Device == path[2 * i]);
        assert(device->Path[i].Function == path[2 * i + 1]);
    }
}

static void
TestExpectUnit(
    uint32_t index,
    uint8_t  flags,
    uint16_t segment,
    uint64_t base,
    uint64_t length,
    uint32_t firstDevice,
    uint32_t deviceCount)
{
    const X86DmarUnit_t* unit = &g_catalogue.Units[index];

    assert(index < g_catalogue.UnitCount);
    assert(unit->Flags == flags);
    assert(unit->Segment == segment);
    assert(unit->RegisterBase == base);
    assert(unit->RegisterLength == length);
    assert(unit->FirstDevice == firstDevice);
    assert(unit->DeviceCount == deviceCount);
}

static void
TestExpectReserved(
    uint32_t index,
    uint16_t segment,
    uint64_t base,
    uint64_t end,
    uint32_t firstDevice,
    uint32_t deviceCount)
{
    const X86DmarReservedMemory_t* memory = &g_catalogue.ReservedMemory[index];

    assert(index < g_catalogue.ReservedMemoryCount);
    assert(memory->Segment == segment);
    assert(memory->Base == base);
    assert(memory->End == end);
    assert(memory->FirstDevice == firstDevice);
    assert(memory->DeviceCount == deviceCount);
}

// Looks a device up and expects the given unit, or UINT32_MAX for "no unit".
// A device without a unit is a normal answer and must not log an error.
static void
TestExpectUnitOf(
    uint16_t                 segment,
    uint8_t                  bus,
    const X86DmarPathStep_t* path,
    uint32_t                 steps,
    uint32_t                 expected)
{
    uint32_t index = UINT32_MAX;
    oserr_t  status;

    TestResetLogs();
    status = X86DmarFindUnit(&g_catalogue, segment, bus, path, steps, &index);
    if (expected == UINT32_MAX) {
        assert(status == OS_ENOENT);
        assert(index == UINT32_MAX);
    } else {
        assert(status == OS_EOK);
        assert(index == expected);
    }
    assert(g_logs[OSSYSLOGLEVEL_ERROR] == 0 && g_logs[OSSYSLOGLEVEL_WARNING] == 0);
}

static void
TestExpectReservedCount(
    uint32_t unitIndex,
    uint32_t expected)
{
    uint32_t count = UINT32_MAX;

    assert(X86DmarCountReservedMemory(&g_catalogue, unitIndex, &count) == OS_EOK);
    assert(count == expected);
}

// Expects the reserved memory entries of the given device, by their index in
// the catalogue. The output has room for exactly that many ranges and is filled
// first, so a write past them stops the test.
static void
TestExpectReservedOf(
    uint16_t                 segment,
    uint8_t                  bus,
    const X86DmarPathStep_t* path,
    uint32_t                 steps,
    uint32_t                 expectedCount,
    const uint32_t*          expected)
{
    DMAIOMMUReservedRange_t* ranges = malloc(expectedCount == 0 ? 1 : expectedCount * sizeof(*ranges));
    uint32_t                 count = UINT32_MAX;

    assert(ranges != NULL);
    TestResetLogs();
    assert(X86DmarFindReservedMemory(&g_catalogue, segment, bus, path, steps, ranges, expectedCount, &count)
           == OS_EOK);
    assert(count == expectedCount);
    for (uint32_t i = 0; i < count; i++) {
        assert(ranges[i].First == g_catalogue.ReservedMemory[expected[i]].Base);
        assert(ranges[i].Last == g_catalogue.ReservedMemory[expected[i]].End);
    }

    // One range less does not fit. The count stays as it was.
    if (expectedCount != 0) {
        count = UINT32_MAX;
        assert(X86DmarFindReservedMemory(&g_catalogue, segment, bus, path, steps, ranges, expectedCount - 1, &count)
               == OS_ENOTSUPPORTED);
        assert(count == UINT32_MAX);
    }
    assert(g_logs[OSSYSLOGLEVEL_ERROR] == 0 && g_logs[OSSYSLOGLEVEL_WARNING] == 0);
    free(ranges);
}

static void
TestExpectNamespaceCount(
    uint32_t unitIndex,
    uint32_t expected)
{
    uint32_t count = UINT32_MAX;

    assert(X86DmarCountNamespaceDevices(&g_catalogue, unitIndex, &count) == OS_EOK);
    assert(count == expected);
}

// Checks every field of the q35 catalogue.
static void
TestExpectQ35Catalogue(void)
{
    assert(g_catalogue.State == X86DmarCatalogueDecoded);
    assert(g_catalogue.HostAddressWidth == 48);
    assert(g_catalogue.Flags == 0x01);
    assert(g_catalogue.UnitCount == 1);
    assert(g_catalogue.ReservedMemoryCount == 0);
    assert(g_catalogue.DeviceCount == 6);
    TestExpectUnit(0, 0, 0, 0xFED90000ULL, 0x1000, 0, 6);
    TestExpectDevice(0, TEST_IOAPIC, 0, 0xff, PATH(0x00, 0));
    TestExpectDevice(1, TEST_ENDPOINT, 0, 0, PATH(0x00, 0));
    TestExpectDevice(2, TEST_ENDPOINT, 0, 0, PATH(0x01, 0));
    TestExpectDevice(3, TEST_ENDPOINT, 0, 0, PATH(0x1f, 0));
    TestExpectDevice(4, TEST_ENDPOINT, 0, 0, PATH(0x1f, 2));
    TestExpectDevice(5, TEST_ENDPOINT, 0, 0, PATH(0x1f, 3));

    // The records past the counts stay cleared.
    assert(memcmp(&g_catalogue.Units[1], &g_empty.Units[1], sizeof(X86DmarUnit_t)) == 0);
    assert(memcmp(&g_catalogue.Devices[6], &g_empty.Devices[6], sizeof(X86DmarDevice_t)) == 0);
}

static void
TestQ35(void)
{
    TestExpectDecoded(g_q35Table, sizeof(g_q35Table));
    assert(g_logs[OSSYSLOGLEVEL_WARNING] == 0 && g_skipLines == 0);
    TestExpectQ35Catalogue();

    // Each named endpoint leads to the unit. The SATA controller 1f.2 is the
    // boot disk's controller on q35.
    TestExpectUnitOf(0, 0, STEPS({ 0x00, 0 }), 0);
    TestExpectUnitOf(0, 0, STEPS({ 0x01, 0 }), 0);
    TestExpectUnitOf(0, 0, STEPS({ 0x1f, 0 }), 0);
    TestExpectUnitOf(0, 0, STEPS({ 0x1f, 2 }), 0);
    TestExpectUnitOf(0, 0, STEPS({ 0x1f, 3 }), 0);

    // A device that no entry names, a function that is not named, a device
    // below an endpoint, another bus, another segment, and the path of the
    // I/O APIC entry, which names no PCI device.
    TestExpectUnitOf(0, 0, STEPS({ 0x02, 0 }), UINT32_MAX);
    TestExpectUnitOf(0, 0, STEPS({ 0x1f, 1 }), UINT32_MAX);
    TestExpectUnitOf(0, 0, STEPS({ 0x1f, 2 }, { 0x00, 0 }), UINT32_MAX);
    TestExpectUnitOf(0, 1, STEPS({ 0x1f, 2 }), UINT32_MAX);
    TestExpectUnitOf(1, 0, STEPS({ 0x00, 0 }), UINT32_MAX);
    TestExpectUnitOf(0, 0xff, STEPS({ 0x00, 0 }), UINT32_MAX);

    TestExpectReservedCount(0, 0);
    TestExpectNamespaceCount(0, 0);
}

// Reading through the kernel's table reader: the q35 table, no table, a
// reader error and a damaged table.
static void
TestRead(void)
{
    uint8_t damaged[sizeof(g_q35Table)];

    assert(X86DmarRead(NULL) == OS_EINVALPARAMS);

    g_findStatus = OS_EOK;
    g_findTable = g_q35Table;
    g_findLength = sizeof(g_q35Table);
    g_findCalls = 0;
    TestResetLogs();
    memset(&g_catalogue, 0xA5, sizeof(g_catalogue));
    assert(X86DmarRead(&g_catalogue) == OS_EOK);
    assert(g_findCalls == 1 && g_logs[OSSYSLOGLEVEL_ERROR] == 0);
    TestExpectQ35Catalogue();

    // Most machines have no DMAR table. That logs nothing at all.
    g_findStatus = OS_ENOENT;
    TestResetLogs();
    memset(&g_catalogue, 0xA5, sizeof(g_catalogue));
    assert(X86DmarRead(&g_catalogue) == OS_ENOENT);
    assert(g_logs[OSSYSLOGLEVEL_ERROR] == 0 && g_logs[OSSYSLOGLEVEL_WARNING] == 0);
    TestExpectEmpty();

    g_findStatus = OS_EUNKNOWN;
    TestResetLogs();
    memset(&g_catalogue, 0xA5, sizeof(g_catalogue));
    assert(X86DmarRead(&g_catalogue) == OS_EUNKNOWN);
    assert(g_logs[OSSYSLOGLEVEL_ERROR] == 1);
    TestExpectEmpty();

    // The reader keeps a table with a wrong checksum. The decoder refuses it.
    memcpy(damaged, g_q35Table, sizeof(damaged));
    damaged[TEST_CHECKSUM_OFFSET]++;
    g_findStatus = OS_EOK;
    g_findTable = damaged;
    TestResetLogs();
    memset(&g_catalogue, 0xA5, sizeof(g_catalogue));
    assert(X86DmarRead(&g_catalogue) == OS_EINVALPARAMS);
    assert(g_logs[OSSYSLOGLEVEL_ERROR] == 1);
    TestExpectEmpty();

    free(g_findCopy);
    g_findCopy = NULL;
}

// Builds a table with three units, five reserved memory entries, every
// skipped entry type and two device entries of reserved types.
//
// Unit 0, segment 0: the endpoint 02.0 (a graphics unit), and a device
//   entry of reserved type 6 that is skipped.
// Unit 1, segment 0, INCLUDE_PCI_ALL: an I/O APIC, an HPET and an ACPI
//   namespace device, and a device entry of reserved type 0 that is skipped.
// Unit 2, segment 1, 8 KiB of registers: the bridge 03.0/00.0 on bus 0x80
//   (two steps) and an I/O APIC at 05.0 on bus 0x80.
// Reserved memory 0, segment 0: USB at 14.0, served by unit 1.
// Reserved memory 1, segment 0: graphics at 02.0, served by unit 0.
// Reserved memory 2, segment 1: two devices below the bridge of unit 2.
// Reserved memory 3, segment 2: a device no unit serves.
// Reserved memory 4, segment 0: only an I/O APIC, which is not a PCI device.
static void
TestBuildMixed(void)
{
    uint32_t offset;

    TestBegin(38, 0x05);
    TestAddUnit(0, 0, 0, 0xFED90000ULL);
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x02, 0));
    TestAddDevice(6, 0, 0, PATH(0x02, 1));
    offset = TestAddEntry(TEST_RHSA, 20);
    TestPut64(g_table.Bytes, offset + 8, 0xFED90000ULL);
    TestAddUnit(X86_DMAR_UNIT_INCLUDE_PCI_ALL, 0, 0, 0xFED91000ULL);
    TestAddDevice(TEST_IOAPIC, 2, 0xf0, PATH(0x1f, 0));
    TestAddDevice(TEST_HPET, 0, 0, PATH(0x1f, 0));
    TestAddDevice(0, 0, 0, PATH(0x1f, 0));
    TestAddDevice(TEST_NAMESPACE, 1, 0, PATH(0x15, 1));
    TestAddUnit(0, 1, 1, 0xFED92000ULL);
    TestAddDevice(TEST_BRIDGE, 0, 0x80, PATH(0x03, 0, 0x00, 0));
    TestAddDevice(TEST_IOAPIC, 3, 0x80, PATH(0x05, 0));
    TestAddReserved(0, 0x7C000000ULL, 0x7C7FFFFFULL);
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x14, 0));
    TestAddReserved(0, 0x80000000ULL, 0x8FFFFFFFULL);
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x02, 0));
    TestAddReserved(1, 0x1000ULL, 0x1FFFULL);
    TestAddDevice(TEST_ENDPOINT, 0, 0x80, PATH(0x03, 0, 0x00, 0, 0x01, 0));
    TestAddDevice(TEST_ENDPOINT, 0, 0x80, PATH(0x03, 0, 0x00, 0, 0x02, 0));
    TestAddReserved(2, 0x2000ULL, 0x2FFFULL);
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x01, 0));
    TestAddReserved(0, 0x3000ULL, 0x3FFFULL);
    TestAddDevice(TEST_IOAPIC, 2, 0xf0, PATH(0x1f, 0));
    TestAddEntry(TEST_ATSR, 8);
    offset = TestAddEntry(TEST_ANDD, 18);
    g_table.Bytes[offset + 7] = 1;
    memcpy(g_table.Bytes + offset + 8, "\\_SB.UAR0", 10);
    TestAddEntry(TEST_SATC, 8);
    TestAddEntry(TEST_SIDP, 8);
    TestAddEntry(9, 12);
    // A last entry of exactly the 4 byte entry header.
    TestAddEntry(0x1234, 4);
    TestFinish();
}

static void
TestMixed(void)
{
    TestBuildMixed();
    TestExpectDecoded(g_table.Bytes, g_table.Length);

    // RHSA, ATSR, ANDD, SATC, SIDP, type 9 and type 0x1234 are skipped with a
    // debug line each. The device entries of type 6 and 0 with a warning.
    assert(g_skipLines == 7);
    assert(g_logs[OSSYSLOGLEVEL_WARNING] == 2);

    assert(g_catalogue.HostAddressWidth == 39);
    assert(g_catalogue.Flags == 0x05);
    assert(g_catalogue.UnitCount == 3);
    assert(g_catalogue.ReservedMemoryCount == 5);
    assert(g_catalogue.DeviceCount == 12);
    TestExpectUnit(0, 0, 0, 0xFED90000ULL, 0x1000, 0, 1);
    TestExpectUnit(1, X86_DMAR_UNIT_INCLUDE_PCI_ALL, 0, 0xFED91000ULL, 0x1000, 1, 3);
    TestExpectUnit(2, 0, 1, 0xFED92000ULL, 0x2000, 4, 2);
    TestExpectDevice(0, TEST_ENDPOINT, 0, 0, PATH(0x02, 0));
    TestExpectDevice(1, TEST_IOAPIC, 2, 0xf0, PATH(0x1f, 0));
    TestExpectDevice(2, TEST_HPET, 0, 0, PATH(0x1f, 0));
    TestExpectDevice(3, TEST_NAMESPACE, 1, 0, PATH(0x15, 1));
    TestExpectDevice(4, TEST_BRIDGE, 0, 0x80, PATH(0x03, 0, 0x00, 0));
    TestExpectDevice(5, TEST_IOAPIC, 3, 0x80, PATH(0x05, 0));
    TestExpectReserved(0, 0, 0x7C000000ULL, 0x7C7FFFFFULL, 6, 1);
    TestExpectReserved(1, 0, 0x80000000ULL, 0x8FFFFFFFULL, 7, 1);
    TestExpectReserved(2, 1, 0x1000ULL, 0x1FFFULL, 8, 2);
    TestExpectReserved(3, 2, 0x2000ULL, 0x2FFFULL, 10, 1);
    TestExpectReserved(4, 0, 0x3000ULL, 0x3FFFULL, 11, 1);
    TestExpectDevice(6, TEST_ENDPOINT, 0, 0, PATH(0x14, 0));
    TestExpectDevice(7, TEST_ENDPOINT, 0, 0, PATH(0x02, 0));
    TestExpectDevice(8, TEST_ENDPOINT, 0, 0x80, PATH(0x03, 0, 0x00, 0, 0x01, 0));
    TestExpectDevice(9, TEST_ENDPOINT, 0, 0x80, PATH(0x03, 0, 0x00, 0, 0x02, 0));
    TestExpectDevice(10, TEST_ENDPOINT, 0, 0, PATH(0x01, 0));
    TestExpectDevice(11, TEST_IOAPIC, 2, 0xf0, PATH(0x1f, 0));

    // The unit that names 02.0 wins over the INCLUDE_PCI_ALL unit. Every
    // other device of segment 0 goes to the INCLUDE_PCI_ALL unit, also one
    // below 02.0, which an endpoint entry does not name.
    TestExpectUnitOf(0, 0, STEPS({ 0x02, 0 }), 0);
    TestExpectUnitOf(0, 0, STEPS({ 0x02, 1 }), 1);
    TestExpectUnitOf(0, 0, STEPS({ 0x03, 0 }), 1);
    TestExpectUnitOf(0, 0, STEPS({ 0x02, 0 }, { 0x00, 0 }), 1);
    TestExpectUnitOf(0, 7, STEPS({ 0x1f, 0 }), 1);

    // A bridge entry names the bridge and every device below it, and nothing
    // above it or beside it. Segment 1 has no INCLUDE_PCI_ALL unit, and its
    // I/O APIC entry names no PCI device.
    TestExpectUnitOf(1, 0x80, STEPS({ 0x03, 0 }, { 0x00, 0 }), 2);
    TestExpectUnitOf(1, 0x80, STEPS({ 0x03, 0 }, { 0x00, 0 }, { 0x07, 3 }), 2);
    TestExpectUnitOf(1, 0x80, STEPS({ 0x03, 0 }, { 0x00, 0 }, { 0x07, 3 }, { 0x00, 1 }), 2);
    TestExpectUnitOf(1, 0x80, STEPS({ 0x03, 0 }), UINT32_MAX);
    TestExpectUnitOf(1, 0x80, STEPS({ 0x03, 0 }, { 0x01, 0 }, { 0x07, 3 }), UINT32_MAX);
    TestExpectUnitOf(1, 0x80, STEPS({ 0x03, 0 }, { 0x00, 1 }), UINT32_MAX);
    TestExpectUnitOf(1, 0x80, STEPS({ 0x03, 1 }, { 0x00, 0 }), UINT32_MAX);
    TestExpectUnitOf(1, 0x81, STEPS({ 0x03, 0 }, { 0x00, 0 }), UINT32_MAX);
    TestExpectUnitOf(1, 0x80, STEPS({ 0x05, 0 }), UINT32_MAX);
    TestExpectUnitOf(2, 0, STEPS({ 0x01, 0 }), UINT32_MAX);

    // Reserved memory 2 names two devices of unit 2 and counts once.
    // Reserved memory 3 has no unit, and reserved memory 4 names no PCI
    // device, so neither counts.
    TestExpectReservedCount(0, 1);
    TestExpectReservedCount(1, 1);
    TestExpectReservedCount(2, 1);

    // Only unit 1 has a namespace device entry.
    TestExpectNamespaceCount(0, 0);
    TestExpectNamespaceCount(1, 1);
    TestExpectNamespaceCount(2, 0);
}

// Every namespace device entry of a unit counts, wherever it is in the list.
// The entries of the next unit and of reserved memory do not.
static void
TestNamespaceCount(void)
{
    TestBegin(47, 0);
    TestAddUnit(0, 0, 0, 0xFED90000ULL);
    TestAddDevice(TEST_NAMESPACE, 1, 0, PATH(0x15, 0));
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x02, 0));
    TestAddDevice(TEST_NAMESPACE, 2, 0, PATH(0x15, 1));
    TestAddUnit(X86_DMAR_UNIT_INCLUDE_PCI_ALL, 0, 0, 0xFED91000ULL);
    TestAddDevice(TEST_NAMESPACE, 3, 0, PATH(0x15, 2));
    TestAddUnit(X86_DMAR_UNIT_INCLUDE_PCI_ALL, 0, 1, 0xFED92000ULL);
    TestAddReserved(1, 0x1000ULL, 0x1FFFULL);
    TestAddDevice(TEST_NAMESPACE, 4, 0, PATH(0x15, 3));
    TestDecodeTable();
    TestExpectNamespaceCount(0, 2);
    TestExpectNamespaceCount(1, 1);
    TestExpectNamespaceCount(2, 0);
}

// The number and the list of catalogue indices of TestExpectReservedOf.
#define ENTRIES(...) (uint32_t)(sizeof((const uint32_t[]){ __VA_ARGS__ }) / sizeof(uint32_t)), \
    (const uint32_t[]){ __VA_ARGS__ }
#define NO_ENTRIES 0, NULL

// The reserved memory of one device. The table has:
// Reserved memory 0, segment 0: the endpoint 14.0.
// Reserved memory 1, segment 0: the endpoint 1a.0, then the bridge 1c.0.
// Reserved memory 2, segment 1: the endpoint 14.0.
// Reserved memory 3, segment 0: the endpoint 14.0 twice, with the range of 0.
// Reserved memory 4, segment 0: an I/O APIC with the path 14.0, and the endpoint
//   01.0 below the bridge 1c.0.
// Reserved memory 5, segment 0: the endpoint 14.0 on bus 1.
static void
TestReservedOfDevice(void)
{
    TestBegin(47, 0);
    TestAddUnit(X86_DMAR_UNIT_INCLUDE_PCI_ALL, 0, 0, 0xFED90000ULL);
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x02, 0));
    TestAddUnit(0, 0, 0, 0xFED91000ULL);
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x1a, 0));
    TestAddReserved(0, 0x7C000000ULL, 0x7C7FFFFFULL);
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x14, 0));
    TestAddReserved(0, 0x1000ULL, 0x1FFFULL);
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x1a, 0));
    TestAddDevice(TEST_BRIDGE, 0, 0, PATH(0x1c, 0));
    TestAddReserved(1, 0x3000ULL, 0x3FFFULL);
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x14, 0));
    TestAddReserved(0, 0x7C000000ULL, 0x7C7FFFFFULL);
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x14, 0));
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x14, 0));
    TestAddReserved(0, 0x5000ULL, 0x5FFFULL);
    TestAddDevice(TEST_IOAPIC, 0, 0, PATH(0x14, 0));
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x1c, 0, 0x01, 0));
    TestAddReserved(0, 0x6000ULL, 0x6FFFULL);
    TestAddDevice(TEST_ENDPOINT, 0, 1, PATH(0x14, 0));
    TestDecodeTable();

    // An endpoint entry names its own function only. Two entries with the same
    // range are both listed, and an entry that names it twice is listed once.
    TestExpectReservedOf(0, 0, STEPS({ 0x14, 0 }), ENTRIES(0, 3));
    TestExpectReservedOf(0, 0, STEPS({ 0x1a, 0 }), ENTRIES(1));
    TestExpectReservedOf(0, 1, STEPS({ 0x14, 0 }), ENTRIES(5));
    TestExpectReservedOf(0, 0, STEPS({ 0x14, 1 }), NO_ENTRIES);
    TestExpectReservedOf(0, 0, STEPS({ 0x15, 0 }), NO_ENTRIES);
    TestExpectReservedOf(0, 0, STEPS({ 0x14, 0 }, { 0x00, 0 }), NO_ENTRIES);
    TestExpectReservedOf(0, 0, STEPS({ 0x1a, 0 }, { 0x00, 0 }), NO_ENTRIES);
    TestExpectReservedOf(0, 2, STEPS({ 0x14, 0 }), NO_ENTRIES);

    // A bridge entry names the bridge and everything below it.
    TestExpectReservedOf(0, 0, STEPS({ 0x1c, 0 }), ENTRIES(1));
    TestExpectReservedOf(0, 0, STEPS({ 0x1c, 0 }, { 0x00, 0 }), ENTRIES(1));
    TestExpectReservedOf(0, 0, STEPS({ 0x1c, 0 }, { 0x01, 0 }), ENTRIES(1, 4));
    TestExpectReservedOf(0, 0, STEPS({ 0x1c, 0 }, { 0x01, 0 }, { 0x07, 3 }), ENTRIES(1));
    TestExpectReservedOf(0, 0, STEPS({ 0x1c, 1 }, { 0x01, 0 }), NO_ENTRIES);

    // Each segment has its own entries.
    TestExpectReservedOf(1, 0, STEPS({ 0x14, 0 }), ENTRIES(2));
    TestExpectReservedOf(1, 0, STEPS({ 0x1c, 0 }), NO_ENTRIES);
    TestExpectReservedOf(2, 0, STEPS({ 0x14, 0 }), NO_ENTRIES);

    // Which unit an entry belongs to. Entry 1 names a device of both units, and
    // no unit serves segment 1.
    assert(X86DmarMatchReservedMemory(&g_catalogue, 0, 0) == OS_EOK);
    assert(X86DmarMatchReservedMemory(&g_catalogue, 0, 1) == OS_ENOENT);
    assert(X86DmarMatchReservedMemory(&g_catalogue, 1, 0) == OS_EOK);
    assert(X86DmarMatchReservedMemory(&g_catalogue, 1, 1) == OS_EOK);
    assert(X86DmarMatchReservedMemory(&g_catalogue, 2, 0) == OS_ENOENT);
    assert(X86DmarMatchReservedMemory(&g_catalogue, 5, 0) == OS_EOK);
    assert(g_logs[OSSYSLOGLEVEL_ERROR] == 0);
    TestExpectReservedCount(0, 5);
    TestExpectReservedCount(1, 1);
}

// The calls refuse missing pointers, an empty path, an index past the units or
// the reserved memory entries, and a catalogue that is not decoded.
static void
TestArguments(void)
{
    X86DmarCatalogue_t*     catalogue = &g_catalogue;
    DMAIOMMUReservedRange_t range;
    uint32_t                value = UINT32_MAX;

    TestResetLogs();
    assert(X86DmarDecode(g_q35Table, sizeof(g_q35Table), NULL) == OS_EINVALPARAMS);
    memset(&g_catalogue, 0xA5, sizeof(g_catalogue));
    assert(X86DmarDecode(NULL, sizeof(g_q35Table), &g_catalogue) == OS_EINVALPARAMS);
    TestExpectEmpty();

    TestExpectDecoded(g_q35Table, sizeof(g_q35Table));
    assert(X86DmarFindUnit(NULL, 0, 0, STEPS({ 0x1f, 2 }), &value) == OS_EINVALPARAMS);
    assert(X86DmarFindUnit(catalogue, 0, 0, NULL, 1, &value) == OS_EINVALPARAMS);
    assert(X86DmarFindUnit(catalogue, 0, 0, STEPS({ 0x1f, 2 }), NULL) == OS_EINVALPARAMS);
    assert(X86DmarFindUnit(catalogue, 0, 0, (const X86DmarPathStep_t[]){ { 0x1f, 2 } }, 0, &value)
           == OS_EINVALPARAMS);
    assert(X86DmarFindReservedMemory(NULL, 0, 0, STEPS({ 0x1f, 2 }), &range, 1, &value) == OS_EINVALPARAMS);
    assert(X86DmarFindReservedMemory(catalogue, 0, 0, NULL, 1, &range, 1, &value) == OS_EINVALPARAMS);
    assert(X86DmarFindReservedMemory(catalogue, 0, 0, (const X86DmarPathStep_t[]){ { 0x1f, 2 } }, 0, &range, 1,
                                     &value) == OS_EINVALPARAMS);
    assert(X86DmarFindReservedMemory(catalogue, 0, 0, STEPS({ 0x1f, 2 }), NULL, 1, &value) == OS_EINVALPARAMS);
    assert(X86DmarFindReservedMemory(catalogue, 0, 0, STEPS({ 0x1f, 2 }), &range, 1, NULL) == OS_EINVALPARAMS);
    assert(X86DmarMatchReservedMemory(NULL, 0, 0) == OS_EINVALPARAMS);
    assert(X86DmarMatchReservedMemory(catalogue, 0, 0) == OS_EINVALPARAMS);
    assert(X86DmarCountReservedMemory(NULL, 0, &value) == OS_EINVALPARAMS);
    assert(X86DmarCountReservedMemory(catalogue, 0, NULL) == OS_EINVALPARAMS);
    assert(X86DmarCountReservedMemory(catalogue, 1, &value) == OS_EINVALPARAMS);
    assert(X86DmarCountNamespaceDevices(NULL, 0, &value) == OS_EINVALPARAMS);
    assert(X86DmarCountNamespaceDevices(catalogue, 0, NULL) == OS_EINVALPARAMS);
    assert(X86DmarCountNamespaceDevices(catalogue, 1, &value) == OS_EINVALPARAMS);
    assert(value == UINT32_MAX);

    // A catalogue that holds units but is not marked decoded is refused.
    catalogue->State = X86DmarCatalogueEmpty;
    assert(X86DmarFindUnit(catalogue, 0, 0, STEPS({ 0x1f, 2 }), &value) == OS_EINVALPARAMS);
    assert(X86DmarFindReservedMemory(catalogue, 0, 0, STEPS({ 0x1f, 2 }), &range, 1, &value) == OS_EINVALPARAMS);
    catalogue->ReservedMemoryCount = 1;
    assert(X86DmarMatchReservedMemory(catalogue, 0, 0) == OS_EINVALPARAMS);
    assert(X86DmarCountReservedMemory(catalogue, 0, &value) == OS_EINVALPARAMS);
    assert(X86DmarCountNamespaceDevices(catalogue, 0, &value) == OS_EINVALPARAMS);
    assert(value == UINT32_MAX);

    // An entry that is there, with a unit index past the units.
    catalogue->State = X86DmarCatalogueDecoded;
    assert(X86DmarMatchReservedMemory(catalogue, 0, 1) == OS_EINVALPARAMS);
    assert(g_logs[OSSYSLOGLEVEL_ERROR] == 0);
}

// Changes of the q35 table header.
static void
TestHeaderRefusals(void)
{
    uint8_t bytes[sizeof(g_q35Table) + 8];

    // Shorter than the 48 byte header, also with a length field that says so.
    TestExpectRefused(g_q35Table, 0, OS_EINVALPARAMS);
    TestExpectRefused(g_q35Table, 47, OS_EINVALPARAMS);
    memcpy(bytes, g_q35Table, 40);
    TestPut32(bytes, TEST_LENGTH_OFFSET, 40);
    TestFixChecksum(bytes, 40);
    TestExpectRefused(bytes, 40, OS_EINVALPARAMS);

    memcpy(bytes, g_q35Table, sizeof(g_q35Table));
    bytes[3] = 'S';
    TestFixChecksum(bytes, sizeof(g_q35Table));
    TestExpectRefused(bytes, sizeof(g_q35Table), OS_EINVALPARAMS);

    memcpy(bytes, g_q35Table, sizeof(g_q35Table));
    bytes[20]++;
    TestExpectRefused(bytes, sizeof(g_q35Table), OS_EINVALPARAMS);

    // The length field says less than the table has.
    memcpy(bytes, g_q35Table, sizeof(g_q35Table));
    TestPut32(bytes, TEST_LENGTH_OFFSET, sizeof(g_q35Table) - 8);
    TestFixChecksum(bytes, sizeof(g_q35Table));
    TestExpectRefused(bytes, sizeof(g_q35Table), OS_EINVALPARAMS);

    // The length field says more than the table has: cut after the header,
    // and cut in the middle of the unit.
    memcpy(bytes, g_q35Table, sizeof(g_q35Table));
    TestFixChecksum(bytes, TEST_HEADER_SIZE);
    TestExpectRefused(bytes, TEST_HEADER_SIZE, OS_EINVALPARAMS);
    memcpy(bytes, g_q35Table, sizeof(g_q35Table));
    TestFixChecksum(bytes, sizeof(g_q35Table) - 8);
    TestExpectRefused(bytes, sizeof(g_q35Table) - 8, OS_EINVALPARAMS);

    // Bytes after the table that the length field does not count.
    memset(bytes, 0, sizeof(bytes));
    memcpy(bytes, g_q35Table, sizeof(g_q35Table));
    TestExpectRefused(bytes, sizeof(bytes), OS_EINVALPARAMS);

    // Address widths: the field holds the width minus one, and 12 to 64
    // bits are accepted.
    for (unsigned int field = 0; field <= UINT8_MAX; field++) {
        memcpy(bytes, g_q35Table, sizeof(g_q35Table));
        bytes[TEST_WIDTH_OFFSET] = (uint8_t)field;
        TestFixChecksum(bytes, sizeof(g_q35Table));
        if (field >= 11 && field <= 63) {
            TestExpectDecoded(bytes, sizeof(g_q35Table));
            assert(g_catalogue.HostAddressWidth == field + 1);
        } else {
            TestExpectRefused(bytes, sizeof(g_q35Table), OS_EINVALPARAMS);
        }
    }
}

// Entries whose length is wrong.
static void
TestEntryRefusals(void)
{
    uint32_t offset;

    // One to three bytes after the last entry.
    for (uint32_t extra = 1; extra < 4; extra++) {
        TestBegin(47, 0);
        TestAddUnit(0, 0, 0, 0xFED90000ULL);
        g_table.Length += extra;
        TestRefuseTable(OS_EINVALPARAMS);
    }

    // Lengths zero to three.
    for (uint16_t length = 0; length < 4; length++) {
        TestBegin(47, 0);
        TestAddEntry(9, 8);
        TestPut16(g_table.Bytes, g_table.Entry + 2, length);
        TestRefuseTable(OS_EINVALPARAMS);
    }

    // A length of three where the next byte would start a valid entry. Read
    // with a shorter header limit, the table would be accepted.
    TestBegin(47, 0);
    offset = TestAddEntry(9, 7);
    TestPut16(g_table.Bytes, offset + 2, 3);
    g_table.Bytes[offset + 4] = 0x09;
    TestPut16(g_table.Bytes, offset + 5, 4);
    TestRefuseTable(OS_EINVALPARAMS);

    // An entry that runs past the end of the table by one byte.
    TestBegin(47, 0);
    TestAddUnit(0, 0, 0, 0xFED90000ULL);
    TestPut16(g_table.Bytes, g_table.Entry + 2, 17);
    TestRefuseTable(OS_EINVALPARAMS);

    // A hardware unit entry shorter than its 16 bytes of fields. The next
    // entry makes the missing bytes look like a valid address.
    TestBegin(47, 0);
    offset = TestAddEntry(TEST_UNIT, 12);
    TestPut32(g_table.Bytes, offset + 8, 0xFED90000U);
    TestAddEntry(9, 8);
    TestRefuseTable(OS_EINVALPARAMS);

    // A reserved memory entry shorter than its 24 bytes of fields. The next
    // entry makes the missing end address look valid (0x80FFF).
    TestBegin(47, 0);
    TestAddEntry(TEST_RESERVED, 16);
    TestAddEntry(0x0FFF, 8);
    TestRefuseTable(OS_EINVALPARAMS);
}

// Device entries whose length or path is wrong.
static void
TestDeviceRefusals(void)
{
    // One to five bytes left in the unit after the last device entry.
    for (uint32_t extra = 1; extra < 6; extra++) {
        TestBegin(47, 0);
        TestAddUnit(0, 0, 0, 0xFED90000ULL);
        TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x02, 0));
        g_table.Length += extra;
        TestPut16(g_table.Bytes, g_table.Entry + 2, (uint16_t)(16 + 8 + extra));
        TestRefuseTable(OS_EINVALPARAMS);
    }

    // Device entry lengths 0 to 7 hold no path step, and 9 holds half a step.
    for (uint8_t length = 0; length < 10; length++) {
        if (length == 8) {
            continue;
        }
        TestBegin(47, 0);
        TestAddUnit(0, 0, 0, 0xFED90000ULL);
        TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x02, 0));
        g_table.Bytes[g_table.Length - 7] = length;
        g_table.Length = g_table.Entry + 16 + (length < 6 ? 6 : length);
        TestPut16(g_table.Bytes, g_table.Entry + 2, (uint16_t)(g_table.Length - g_table.Entry));
        TestRefuseTable(OS_EINVALPARAMS);
    }

    // A device entry of 10 bytes in a unit that ends 8 bytes after its
    // fields. The last 2 bytes of the device entry (the step 09.0) also start
    // the next entry, as type 9 with length 4.
    TestBegin(47, 0);
    TestAddUnit(0, 0, 0, 0xFED90000ULL);
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x02, 0, 0x09, 0));
    TestPut16(g_table.Bytes, g_table.Entry + 2, 16 + 8);
    TestPut16(g_table.Bytes, g_table.Length, 4);
    g_table.Length += 2;
    TestRefuseTable(OS_EINVALPARAMS);

    // Device numbers above 31 and function numbers above 7, in the first or
    // a later path step.
    TestBegin(47, 0);
    TestAddUnit(0, 0, 0, 0xFED90000ULL);
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x20, 0));
    TestRefuseTable(OS_EINVALPARAMS);
    TestBegin(47, 0);
    TestAddUnit(0, 0, 0, 0xFED90000ULL);
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x1f, 8));
    TestRefuseTable(OS_EINVALPARAMS);
    TestBegin(47, 0);
    TestAddUnit(0, 0, 0, 0xFED90000ULL);
    TestAddDevice(TEST_BRIDGE, 0, 0, PATH(0x1c, 0, 0x00, 9));
    TestRefuseTable(OS_EINVALPARAMS);
    TestBegin(47, 0);
    TestAddReserved(0, 0x1000, 0x1FFF);
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0xff, 0));
    TestRefuseTable(OS_EINVALPARAMS);

    // The largest numbers are accepted.
    TestBegin(47, 0);
    TestAddUnit(0, 0, 0, 0xFED90000ULL);
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x1f, 7));
    TestDecodeTable();
    TestExpectUnitOf(0, 0, STEPS({ 0x1f, 7 }), 0);
}

// Register windows of hardware units.
static void
TestUnitRefusals(void)
{
    // A register base of zero, or one that is not on a 4 KiB page.
    TestBegin(47, 0);
    TestAddUnit(0, 0, 0, 0);
    TestRefuseTable(OS_EINVALPARAMS);
    TestBegin(47, 0);
    TestAddUnit(0, 0, 0, 0xFED90800ULL);
    TestRefuseTable(OS_EINVALPARAMS);
    TestBegin(47, 0);
    TestAddUnit(0, 0, 0, 0xFED90001ULL);
    TestRefuseTable(OS_EINVALPARAMS);

    // The window may end on the last byte of the address space, not past it.
    TestBegin(47, 0);
    TestAddUnit(0, 0, 0, 0xFFFFFFFFFFFFF000ULL);
    TestDecodeTable();
    TestExpectUnit(0, 0, 0, 0xFFFFFFFFFFFFF000ULL, 0x1000, 0, 0);
    TestBegin(47, 0);
    TestAddUnit(0, 1, 0, 0xFFFFFFFFFFFFF000ULL);
    TestRefuseTable(OS_EINVALPARAMS);

    // Bits 3:0 of the size field give the window in pages as a power of
    // two. The bits above them are not part of it.
    TestBegin(47, 0);
    TestAddUnit(0, 0x10, 0, 0xFED90000ULL);
    TestAddUnit(0, 0x0F, 1, 0x100000000ULL);
    TestDecodeTable();
    TestExpectUnit(0, 0, 0, 0xFED90000ULL, 0x1000, 0, 0);
    TestExpectUnit(1, 0, 1, 0x100000000ULL, 0x8000000, 0, 0);

    // Two units with the same register base, also in other segments.
    TestBegin(47, 0);
    TestAddUnit(0, 0, 0, 0xFED90000ULL);
    TestAddUnit(0, 0, 1, 0xFED90000ULL);
    TestRefuseTable(OS_EINVALPARAMS);

    // An 8 KiB window that overlaps the next page, in both orders.
    TestBegin(47, 0);
    TestAddUnit(0, 1, 0, 0xFED90000ULL);
    TestAddUnit(0, 0, 1, 0xFED91000ULL);
    TestRefuseTable(OS_EINVALPARAMS);
    TestBegin(47, 0);
    TestAddUnit(0, 0, 1, 0xFED91000ULL);
    TestAddUnit(0, 1, 0, 0xFED90000ULL);
    TestRefuseTable(OS_EINVALPARAMS);

    // Windows that touch without overlapping are fine.
    TestBegin(47, 0);
    TestAddUnit(0, 1, 0, 0xFED90000ULL);
    TestAddUnit(0, 0, 1, 0xFED92000ULL);
    TestDecodeTable();
    assert(g_catalogue.UnitCount == 2);

    // Two INCLUDE_PCI_ALL units in one segment. One in each segment is fine.
    TestBegin(47, 0);
    TestAddUnit(X86_DMAR_UNIT_INCLUDE_PCI_ALL, 0, 0, 0xFED90000ULL);
    TestAddUnit(X86_DMAR_UNIT_INCLUDE_PCI_ALL, 0, 0, 0xFED91000ULL);
    TestRefuseTable(OS_EINVALPARAMS);
    TestBegin(47, 0);
    TestAddUnit(X86_DMAR_UNIT_INCLUDE_PCI_ALL, 0, 0, 0xFED90000ULL);
    TestAddUnit(X86_DMAR_UNIT_INCLUDE_PCI_ALL, 0, 1, 0xFED91000ULL);
    TestDecodeTable();
    TestExpectUnitOf(0, 0, STEPS({ 0x02, 0 }), 0);
    TestExpectUnitOf(1, 0, STEPS({ 0x02, 0 }), 1);
    TestExpectUnitOf(2, 0, STEPS({ 0x02, 0 }), UINT32_MAX);
}

// Devices that two units of a segment name.
static void
TestSharedDevices(void)
{
    // The same endpoint in two units.
    TestBegin(47, 0);
    TestAddUnit(0, 0, 0, 0xFED90000ULL);
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x02, 0));
    TestAddUnit(0, 0, 0, 0xFED91000ULL);
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x03, 0));
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x02, 0));
    TestRefuseTable(OS_EINVALPARAMS);

    // An endpoint below a bridge of another unit, with the bridge in the
    // first unit and in the second unit.
    TestBegin(47, 0);
    TestAddUnit(0, 0, 0, 0xFED90000ULL);
    TestAddDevice(TEST_BRIDGE, 0, 0, PATH(0x1c, 0));
    TestAddUnit(0, 0, 0, 0xFED91000ULL);
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x1c, 0, 0x00, 0));
    TestRefuseTable(OS_EINVALPARAMS);
    TestBegin(47, 0);
    TestAddUnit(0, 0, 0, 0xFED90000ULL);
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x1c, 0, 0x00, 0));
    TestAddUnit(0, 0, 0, 0xFED91000ULL);
    TestAddDevice(TEST_BRIDGE, 0, 0, PATH(0x1c, 0));
    TestRefuseTable(OS_EINVALPARAMS);

    // The INCLUDE_PCI_ALL unit naming a device that another unit names.
    TestBegin(47, 0);
    TestAddUnit(0, 0, 0, 0xFED90000ULL);
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x02, 0));
    TestAddUnit(X86_DMAR_UNIT_INCLUDE_PCI_ALL, 0, 0, 0xFED91000ULL);
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x02, 0));
    TestRefuseTable(OS_EINVALPARAMS);

    // Accepted: the same path in other segments or on other buses, devices
    // beside a bridge, one unit naming a device twice, and an I/O APIC,
    // HPET or namespace entry whose path is that of a PCI device of another
    // unit.
    TestBegin(47, 0);
    TestAddUnit(0, 0, 0, 0xFED90000ULL);
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x02, 0));
    TestAddDevice(TEST_BRIDGE, 0, 0, PATH(0x1c, 0));
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x1c, 0, 0x00, 0));
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x02, 0));
    TestAddDevice(TEST_IOAPIC, 1, 0, PATH(0x1d, 0, 0x00, 0));
    TestAddUnit(0, 0, 1, 0xFED91000ULL);
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x02, 0));
    TestAddDevice(TEST_BRIDGE, 0, 0, PATH(0x1c, 0));
    TestAddUnit(0, 0, 0, 0xFED92000ULL);
    TestAddDevice(TEST_ENDPOINT, 0, 1, PATH(0x02, 0));
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x1c, 1, 0x00, 0));
    TestAddDevice(TEST_BRIDGE, 0, 0, PATH(0x1d, 0));
    TestAddDevice(TEST_IOAPIC, 0, 0, PATH(0x02, 0));
    TestAddDevice(TEST_HPET, 0, 0, PATH(0x1c, 0));
    TestAddDevice(TEST_NAMESPACE, 0, 0, PATH(0x1c, 0, 0x00, 0));
    TestDecodeTable();
    TestExpectUnitOf(0, 0, STEPS({ 0x02, 0 }), 0);
    TestExpectUnitOf(0, 0, STEPS({ 0x1c, 0 }, { 0x00, 0 }), 0);
    TestExpectUnitOf(1, 0, STEPS({ 0x02, 0 }), 1);
    TestExpectUnitOf(0, 1, STEPS({ 0x02, 0 }), 2);
    TestExpectUnitOf(0, 0, STEPS({ 0x1c, 1 }, { 0x00, 0 }), 2);
    TestExpectUnitOf(0, 0, STEPS({ 0x1d, 0 }, { 0x00, 0 }), 2);
}

// Reserved memory ranges.
static void
TestReservedRefusals(void)
{
    static const uint64_t refused[][2] = {
        // Base not on a page.
        { 0x1800, 0x1FFF },
        // End not on the last byte of a page.
        { 0x1000, 0x1FFE },
        { 0x1000, 0x2000 },
        // End below base.
        { 0x2000, 0x1FFF },
        { 0x3000, 0x0FFF },
    };
    static const uint64_t accepted[][2] = {
        { 0x0, 0xFFF },
        { 0x1000, 0x1FFF },
        { 0xFFFFFFFFFFFFF000ULL, UINT64_MAX },
        { 0x0, UINT64_MAX },
    };

    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        TestBegin(47, 0);
        TestAddReserved(0, refused[i][0], refused[i][1]);
        TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x14, 0));
        TestRefuseTable(OS_EINVALPARAMS);
    }

    for (size_t i = 0; i < sizeof(accepted) / sizeof(accepted[0]); i++) {
        TestBegin(47, 0);
        TestAddReserved(3, accepted[i][0], accepted[i][1]);
        TestDecodeTable();
        TestExpectReserved(0, 3, accepted[i][0], accepted[i][1], 0, 0);
    }
}

// Each fixed limit: the largest table that fits is decoded, one more is
// refused with OS_ENOTSUPPORTED.
static void
TestLimits(void)
{
    // Units.
    for (uint32_t count = X86_DMAR_MAX_UNITS; count <= X86_DMAR_MAX_UNITS + 1; count++) {
        TestBegin(47, 0);
        for (uint32_t i = 0; i < count; i++) {
            TestAddUnit(0, 0, (uint16_t)i, 0xFED90000ULL + i * 0x1000ULL);
        }
        if (count == X86_DMAR_MAX_UNITS) {
            TestDecodeTable();
            assert(g_catalogue.UnitCount == X86_DMAR_MAX_UNITS);
            TestExpectUnit(X86_DMAR_MAX_UNITS - 1, 0, X86_DMAR_MAX_UNITS - 1,
                           0xFED90000ULL + (X86_DMAR_MAX_UNITS - 1) * 0x1000ULL, 0x1000, 0, 0);
        } else {
            TestRefuseTable(OS_ENOTSUPPORTED);
        }
    }

    // Reserved memory entries.
    for (uint32_t count = X86_DMAR_MAX_RESERVED_MEMORY; count <= X86_DMAR_MAX_RESERVED_MEMORY + 1; count++) {
        TestBegin(47, 0);
        for (uint32_t i = 0; i < count; i++) {
            TestAddReserved(0, i * 0x1000ULL, i * 0x1000ULL + 0xFFF);
        }
        if (count == X86_DMAR_MAX_RESERVED_MEMORY) {
            TestDecodeTable();
            assert(g_catalogue.ReservedMemoryCount == X86_DMAR_MAX_RESERVED_MEMORY);
        } else {
            TestRefuseTable(OS_ENOTSUPPORTED);
        }
    }

    // Device entries, spread over a unit and a reserved memory entry. The
    // skipped device entries of a reserved type take no room.
    for (uint32_t count = X86_DMAR_MAX_DEVICES; count <= X86_DMAR_MAX_DEVICES + 1; count++) {
        TestBegin(47, 0);
        TestAddUnit(0, 0, 0, 0xFED90000ULL);
        for (uint32_t i = 0; i < count / 2; i++) {
            TestAddDevice(TEST_ENDPOINT, 0, (uint8_t)(i / 32), PATH((uint8_t)(i % 32), 0));
            TestAddDevice(7, 0, 0, PATH(0, 0));
        }
        // The reserved memory entry names the devices of the unit again.
        TestAddReserved(0, 0x1000, 0x1FFF);
        for (uint32_t i = 0; i < count - count / 2; i++) {
            TestAddDevice(TEST_ENDPOINT, 0, (uint8_t)(i / 32), PATH((uint8_t)(i % 32), 0));
        }
        if (count == X86_DMAR_MAX_DEVICES) {
            TestDecodeTable();
            assert(g_catalogue.DeviceCount == X86_DMAR_MAX_DEVICES);
            TestExpectUnit(0, 0, 0, 0xFED90000ULL, 0x1000, 0, X86_DMAR_MAX_DEVICES / 2);
            TestExpectReserved(0, 0, 0x1000, 0x1FFF, X86_DMAR_MAX_DEVICES / 2, X86_DMAR_MAX_DEVICES / 2);
            TestExpectReservedCount(0, 1);
        } else {
            TestRefuseTable(OS_ENOTSUPPORTED);
        }
    }

    // Path steps.
    TestBegin(47, 0);
    TestAddUnit(0, 0, 0, 0xFED90000ULL);
    TestAddDevice(TEST_BRIDGE, 0, 0, PATH(1, 0, 2, 0, 3, 0, 4, 0, 5, 0, 6, 0, 7, 0, 8, 1));
    TestDecodeTable();
    TestExpectDevice(0, TEST_BRIDGE, 0, 0, PATH(1, 0, 2, 0, 3, 0, 4, 0, 5, 0, 6, 0, 7, 0, 8, 1));
    TestExpectUnitOf(0, 0, STEPS({ 1, 0 }, { 2, 0 }, { 3, 0 }, { 4, 0 }, { 5, 0 }, { 6, 0 },
                                 { 7, 0 }, { 8, 1 }, { 9, 0 }), 0);
    TestBegin(47, 0);
    TestAddUnit(0, 0, 0, 0xFED90000ULL);
    TestAddDevice(TEST_BRIDGE, 0, 0, PATH(1, 0, 2, 0, 3, 0, 4, 0, 5, 0, 6, 0, 7, 0, 8, 0, 9, 0));
    TestRefuseTable(OS_ENOTSUPPORTED);
}

// A refusal in a later entry, after units, reserved memory and devices were
// already read, still leaves an empty catalogue.
static void
TestLateRefusal(void)
{
    TestBuildMixed();
    TestAddUnit(0, 0, 3, 0xFED94000ULL);
    TestAddDevice(TEST_ENDPOINT, 0, 0, PATH(0x02, 9));
    TestRefuseTable(OS_EINVALPARAMS);

    TestBuildMixed();
    TestAddUnit(X86_DMAR_UNIT_INCLUDE_PCI_ALL, 0, 0, 0xFED94000ULL);
    TestRefuseTable(OS_EINVALPARAMS);
}

// Checks what a decoded catalogue promises: counts within the limits, the
// device ranges of units and reserved memory inside the device records, and
// every named PCI device found again by the lookup.
static void
TestCheckCatalogue(void)
{
    uint32_t count;

    assert(g_catalogue.UnitCount <= X86_DMAR_MAX_UNITS);
    assert(g_catalogue.ReservedMemoryCount <= X86_DMAR_MAX_RESERVED_MEMORY);
    assert(g_catalogue.DeviceCount <= X86_DMAR_MAX_DEVICES);
    for (uint32_t i = 0; i < g_catalogue.UnitCount; i++) {
        const X86DmarUnit_t* unit = &g_catalogue.Units[i];

        assert(unit->FirstDevice + unit->DeviceCount <= g_catalogue.DeviceCount);
        for (uint32_t j = 0; j < unit->DeviceCount; j++) {
            const X86DmarDevice_t* device = &g_catalogue.Devices[unit->FirstDevice + j];
            uint32_t               index = UINT32_MAX;

            assert(device->PathLength >= 1 && device->PathLength <= X86_DMAR_MAX_PATH);
            if (device->Type == X86DmarDeviceEndpoint || device->Type == X86DmarDeviceBridge) {
                assert(X86DmarFindUnit(&g_catalogue, unit->Segment, device->StartBus, device->Path,
                                       device->PathLength, &index) == OS_EOK);
                assert(index == i);
            }
        }
        assert(X86DmarCountReservedMemory(&g_catalogue, i, &count) == OS_EOK);
        assert(count <= g_catalogue.ReservedMemoryCount);
    }
    for (uint32_t i = 0; i < g_catalogue.ReservedMemoryCount; i++) {
        const X86DmarReservedMemory_t* memory = &g_catalogue.ReservedMemory[i];

        assert(memory->FirstDevice + memory->DeviceCount <= g_catalogue.DeviceCount);
        assert(memory->Base < memory->End);
    }
}

// Cuts the mixed table at every length, and changes every byte of it, with
// the length field and the checksum fixed so the change reaches the entries.
// A cut table is decoded only when the cut falls between two entries.
static void
TestCutAndChangedTables(void)
{
    static const uint8_t values[] = { 0x00, 0xFF, 0x01, 0x80 };
    uint8_t              bytes[TEST_TABLE_CAPACITY];
    uint32_t             length;
    oserr_t              status;

    TestBuildMixed();
    length = g_table.Length;
    for (uint32_t cut = 0; cut < length; cut++) {
        bool boundary = cut == TEST_HEADER_SIZE;

        for (uint32_t i = 0; i < g_table.StartCount; i++) {
            boundary = boundary || g_table.Starts[i] == cut;
        }

        memcpy(bytes, g_table.Bytes, cut);
        if (cut >= TEST_HEADER_SIZE) {
            TestPut32(bytes, TEST_LENGTH_OFFSET, cut);
            TestFixChecksum(bytes, cut);
        }
        TestResetLogs();
        status = TestDecode(bytes, cut);
        if (boundary) {
            assert(status == OS_EOK);
            TestCheckCatalogue();
        } else {
            assert(status != OS_EOK && g_logs[OSSYSLOGLEVEL_ERROR] == 1);
            TestExpectEmpty();
        }
    }

    for (uint32_t position = 0; position < length; position++) {
        for (size_t v = 0; v < sizeof(values); v++) {
            memcpy(bytes, g_table.Bytes, length);
            bytes[position] = (uint8_t)(position % 2 == 0 ? values[v] : bytes[position] ^ values[v]);
            if (position != TEST_CHECKSUM_OFFSET) {
                TestFixChecksum(bytes, length);
            }
            TestResetLogs();
            status = TestDecode(bytes, length);
            if (status == OS_EOK) {
                TestCheckCatalogue();
            } else {
                assert(g_logs[OSSYSLOGLEVEL_ERROR] == 1);
                TestExpectEmpty();
            }
        }
    }
}

int
main(void)
{
    memset(&g_empty, 0, sizeof(g_empty));
    // First, as it checks that a refused call clears the catalogue before
    // any other case relies on that.
    TestArguments();
    TestQ35();
    TestRead();
    TestMixed();
    TestNamespaceCount();
    TestReservedOfDevice();
    TestHeaderRefusals();
    TestEntryRefusals();
    TestDeviceRefusals();
    TestUnitRefusals();
    TestSharedDevices();
    TestReservedRefusals();
    TestLimits();
    TestLateRefusal();
    TestCutAndChangedTables();
    puts("DMAR decoder: all cases passed");
    return 0;
}
