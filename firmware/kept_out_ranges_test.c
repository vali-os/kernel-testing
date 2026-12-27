/**
 * Host test of the ranges that a new PCI address must keep out of
 * (services/deviced/bus/pci/kept-out-ranges.c). The ACPI tables, the answers of
 * the AML thread and the memory map are made up. pci-firmware-setup-test.sh
 * builds the test for a PC and for AArch64.
 *
 * Each table lives in a buffer of its exact size, so the address sanitizer
 * stops a read past its end.
 */
#ifndef KEPT_OUT_SOURCE
#define KEPT_OUT_SOURCE "../../services/deviced/bus/pci/kept-out-ranges.c"
#endif
#define realloc __TestRealloc
#include KEPT_OUT_SOURCE
#undef realloc
#include <stdarg.h>
#include <stdio.h>
#undef realloc
void* realloc(void* pointer, size_t size);

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

#if defined(__amd64__)
#define TEST_PC 1
#else
#define TEST_PC 0
#endif
// The fixed ranges of a PC come first in the list.
#define TEST_FIXED (TEST_PC ? 4U : 0U)

struct __Table {
    const char* Signature;
    uint8_t*    Data;
    uint32_t    Length;
    oserr_t     Status;
};

static struct __Table          g_tables[4];
static struct PciAddressWindow g_board[4];
static unsigned int            g_boardCount;
static oserr_t                 g_boardEnd;
static struct AcpiPciRoot      g_roots[3];
static unsigned int            g_rootCount;
static oserr_t                 g_rootEnd;
static struct PciAddressWindow g_rootWindows[3][4];
static uint32_t                g_failWindowRoot;
static OSFirmwareMemoryEntry_t g_map[8];
static unsigned int            g_mapCount;
static oserr_t                 g_mapStatus;
static unsigned int            g_mapQueries;
static unsigned int            g_tableReads;
static unsigned int            g_failRealloc;
static unsigned int            g_reallocs;
static unsigned int            g_warnings;
static char                    g_log[256];

void*
__TestRealloc(
    _In_ void*  pointer,
    _In_ size_t size)
{
    return ++g_reallocs == g_failRealloc ? NULL : realloc(pointer, size);
}

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    va_list arguments;

    CHECK(level == OSSYSLOGLEVEL_WARNING);
    va_start(arguments, format);
    vsnprintf(g_log, sizeof(g_log), format, arguments);
    va_end(arguments);
    g_warnings++;
}

oserr_t
AcpiQueryTable(
    _In_  const char*         signature,
    _Out_ ACPI_TABLE_HEADER** tableOut)
{
    void* copy;

    g_tableReads++;
    for (unsigned int i = 0; i < SIZEOF_ARRAY(g_tables); i++) {
        if (g_tables[i].Signature == NULL || strcmp(g_tables[i].Signature, signature)) {
            continue;
        }
        if (g_tables[i].Status != OS_EOK) {
            return g_tables[i].Status;
        }
        copy = malloc(g_tables[i].Length);
        CHECK(copy != NULL);
        memcpy(copy, g_tables[i].Data, g_tables[i].Length);
        *tableOut = copy;
        return OS_EOK;
    }
    return OS_ENOENT;
}

oserr_t
PciAcpiQuery(
    _In_  const struct AcpiPciQuery* query,
    _Out_ union AcpiPciResult*       result)
{
    CHECK(query->Reserved == 0 && query->BridgeCount == 0);
    if (query->Type == AcpiPciQueryMotherboard) {
        CHECK(query->RootId == 0);
        if (query->Index >= g_boardCount) {
            return g_boardEnd;
        }
        result->Window = g_board[query->Index];
        return OS_EOK;
    }
    if (query->Type == AcpiPciQueryRoot) {
        if (query->Index >= g_rootCount) {
            return g_rootEnd;
        }
        result->Root = g_roots[query->Index];
        return OS_EOK;
    }

    CHECK(query->Type == AcpiPciQueryWindow && query->RootId >= 1 && query->RootId <= g_rootCount);
    CHECK(query->Index < g_roots[query->RootId - 1].WindowCount);
    if (query->RootId == g_failWindowRoot) {
        return OS_ETIMEOUT;
    }
    result->Window = g_rootWindows[query->RootId - 1][query->Index];
    return OS_EOK;
}

// The map is sorted here. The kernel cuts an entry to the range.
oserr_t
FirmwareMemoryQuery(
    _In_  const OSFirmwareMemoryRange_t* range,
    _Out_ OSFirmwareMemoryEntry_t*       entryOut)
{
    uint64_t last = range->Base + range->Length - 1;
    uint64_t base;
    uint64_t limit;

    g_mapQueries++;
    CHECK(g_mapQueries < 100);
    CHECK(range->Length != 0 && range->Length - 1 <= UINT64_MAX - range->Base);
    if (g_mapStatus != OS_EOK) {
        return g_mapStatus;
    }
    for (unsigned int i = 0; i < g_mapCount; i++) {
        base = g_map[i].Base;
        limit = base + g_map[i].Length - 1;
        if (limit < range->Base || base > last) {
            continue;
        }
        base = base < range->Base ? range->Base : base;
        limit = limit > last ? last : limit;
        *entryOut = (OSFirmwareMemoryEntry_t) { .Base = base, .Length = limit - base + 1, .Type = g_map[i].Type };
        return OS_EOK;
    }
    return OS_ENOENT;
}

static void
__Reset(void)
{
    for (unsigned int i = 0; i < SIZEOF_ARRAY(g_tables); i++) {
        free(g_tables[i].Data);
    }
    memset(g_tables, 0, sizeof(g_tables));
    free(g_ranges);
    g_ranges = NULL;
    g_rangeCount = 0;
    g_rangeCapacity = 0;
    g_state = PciKeptOutNotLoaded;
    g_boardCount = 0;
    g_boardEnd = OS_ENOENT;
    g_rootCount = 0;
    g_rootEnd = OS_ENOENT;
    g_failWindowRoot = 0;
    g_mapCount = 0;
    g_mapStatus = OS_EOK;
    g_mapQueries = 0;
    g_tableReads = 0;
    g_failRealloc = 0;
    g_reallocs = 0;
    g_warnings = 0;
}

// Adds a table of length bytes, zeroed after its header.
static void*
__AddTable(
    _In_ unsigned int slot,
    _In_ const char*  signature,
    _In_ uint32_t     length)
{
    ACPI_TABLE_HEADER* header;

    g_tables[slot].Signature = signature;
    g_tables[slot].Length = length;
    g_tables[slot].Data = calloc(1, length);
    CHECK(g_tables[slot].Data != NULL);
    header = (void*)g_tables[slot].Data;
    memcpy(header->Signature, signature, 4);
    header->Length = length;
    return header;
}

// The MCFG reader checks the checksum.
static void
__Sum(
    _In_ unsigned int slot)
{
    ACPI_TABLE_HEADER* header = (void*)g_tables[slot].Data;
    uint8_t            sum = 0;

    header->Checksum = 0;
    for (uint32_t i = 0; i < g_tables[slot].Length; i++) {
        sum += g_tables[slot].Data[i];
    }
    header->Checksum = (uint8_t)-sum;
}

static void
__AddRoot(
    _In_ uint32_t windows)
{
    g_roots[g_rootCount] = (struct AcpiPciRoot) { .Id = g_rootCount + 1, .WindowCount = windows };
    g_rootCount++;
}

static void
__SetWindow(
    _In_ unsigned int root,
    _In_ unsigned int index,
    _In_ uint32_t     space,
    _In_ uint32_t     attributes,
    _In_ uint64_t     base,
    _In_ uint64_t     length)
{
    g_rootWindows[root][index] = (struct PciAddressWindow) {
        .Space = space, .Attributes = attributes, .BusBase = base, .PhysicalBase = base, .Length = length };
}

static void
__Expect(
    _In_ size_t                index,
    _In_ int                   isPort,
    _In_ uint64_t              base,
    _In_ uint64_t              limit,
    _In_ enum PciKeptOutSource source,
    _In_ uint32_t              rootId)
{
    const struct PciKeptOutRange* range = PciKeptOutRangeGet(index);

    CHECK(range != NULL);
    CHECK(range->IsPort == isPort);
    CHECK(range->Base == base);
    CHECK(range->Limit == limit);
    CHECK(range->Source == source);
    CHECK(range->RootId == rootId);
}

static void
__TestFixed(void)
{
    __Reset();
    CHECK(PciKeptOutRangesLoad() == PciKeptOutComplete);
    CHECK(PciKeptOutRangeGet(TEST_FIXED) == NULL && g_warnings == 0);
#if TEST_PC
    __Expect(0, 0, 0, 0xFFFFF, PciKeptOutLowMemory, 0);
    __Expect(1, 0, 0xFEC00000, 0xFEEFFFFF, PciKeptOutRegisters, 0);
    __Expect(2, 0, 0xFFE00000, 0xFFFFFFFF, PciKeptOutFlash, 0);
    __Expect(3, 1, 0, 0xFFF, PciKeptOutLowPorts, 0);
#endif
}

// The tables. A PC reads all four, AArch64 the MCFG only.
static void
__TestTables(void)
{
    ACPI_MCFG_ALLOCATION*    ecam;
    ACPI_MADT_IO_APIC*       ioApic;
    ACPI_SUBTABLE_HEADER*    local;
    ACPI_TABLE_HPET*         hpet;
    ACPI_DMAR_HARDWARE_UNIT* unit;
    ACPI_DMAR_HEADER*        other;
    uint8_t*                 table;
    unsigned int             next = TEST_FIXED;

    __Reset();
    table = __AddTable(0, ACPI_SIG_MCFG, sizeof(ACPI_TABLE_MCFG) + 2 * sizeof(ACPI_MCFG_ALLOCATION));
    ecam = (void*)(table + sizeof(ACPI_TABLE_MCFG));
    ecam[0] = (ACPI_MCFG_ALLOCATION) { .Address = 0xE0000000, .EndBusNumber = 0xFF };
    ecam[1] = (ACPI_MCFG_ALLOCATION) { .Address = 0x4000000000, .PciSegment = 1, .StartBusNumber = 0x10,
                                       .EndBusNumber = 0x1F };
    __Sum(0);

    // A local APIC entry of 8 bytes, then two I/O APICs.
    table = __AddTable(1, ACPI_SIG_MADT, sizeof(ACPI_TABLE_MADT) + 8 + 2 * sizeof(ACPI_MADT_IO_APIC));
    local = (void*)(table + sizeof(ACPI_TABLE_MADT));
    local->Length = 8;
    ioApic = (void*)(table + sizeof(ACPI_TABLE_MADT) + 8);
    for (unsigned int i = 0; i < 2; i++) {
        ioApic[i].Header.Type = ACPI_MADT_TYPE_IO_APIC;
        ioApic[i].Header.Length = sizeof(ACPI_MADT_IO_APIC);
        ioApic[i].Address = 0xF0000000 + i * 0x100000;
    }

    hpet = __AddTable(2, ACPI_SIG_HPET, sizeof(ACPI_TABLE_HPET));
    hpet->Address.Address = 0xFED00000;

    // A reserved memory entry between two units.
    table = __AddTable(3, ACPI_SIG_DMAR, sizeof(ACPI_TABLE_DMAR) + 2 * sizeof(ACPI_DMAR_HARDWARE_UNIT) + 24);
    unit = (void*)(table + sizeof(ACPI_TABLE_DMAR));
    unit->Header.Length = sizeof(ACPI_DMAR_HARDWARE_UNIT);
    unit->Address = 0xFED90000;
    other = (void*)(unit + 1);
    other->Type = ACPI_DMAR_TYPE_RESERVED_MEMORY;
    other->Length = 24;
    unit = (void*)((uint8_t*)other + 24);
    unit->Header.Length = sizeof(ACPI_DMAR_HARDWARE_UNIT);
    unit->Address = 0xD0000000;
    unit->Size = 0xF2; // The upper bits are reserved. 4 pages.

    CHECK(PciKeptOutRangesLoad() == PciKeptOutComplete && g_warnings == 0);
    __Expect(next++, 0, 0xE0000000, 0xEFFFFFFF, PciKeptOutEcam, 0);
    __Expect(next++, 0, 0x4001000000, 0x4001FFFFFF, PciKeptOutEcam, 0);
#if TEST_PC
    __Expect(next++, 0, 0xF0000000, 0xF0000FFF, PciKeptOutIoApic, 0);
    __Expect(next++, 0, 0xF0100000, 0xF0100FFF, PciKeptOutIoApic, 0);
    __Expect(next++, 0, 0xFED00000, 0xFED00FFF, PciKeptOutHpet, 0);
    __Expect(next++, 0, 0xFED90000, 0xFED90FFF, PciKeptOutIommu, 0);
    __Expect(next++, 0, 0xD0000000, 0xD0003FFF, PciKeptOutIommu, 0);
    CHECK(g_tableReads == 4);
#else
    CHECK(g_tableReads == 1);
#endif
    CHECK(PciKeptOutRangeGet(next) == NULL);

    // The list is built once, whatever the tables say later.
    CHECK(PciKeptOutRangesLoad() == PciKeptOutComplete && PciKeptOutRangeGet(next) == NULL);
    CHECK(g_tableReads == (TEST_PC ? 4 : 1));

    // An HPET in I/O space or without an address, and an MCFG without entries.
    for (unsigned int i = 0; i < 2; i++) {
        __Reset();
        __AddTable(0, ACPI_SIG_MCFG, sizeof(ACPI_TABLE_MCFG));
        __Sum(0);
        hpet = __AddTable(2, ACPI_SIG_HPET, sizeof(ACPI_TABLE_HPET));
        hpet->Address.Address = i == 0 ? 0x70 : 0;
        hpet->Address.SpaceId = i == 0 ? ACPI_ADR_SPACE_SYSTEM_IO : ACPI_ADR_SPACE_SYSTEM_MEMORY;
        CHECK(PciKeptOutRangesLoad() == PciKeptOutComplete && g_warnings == 0);
        CHECK(PciKeptOutRangeGet(TEST_FIXED) == NULL);
    }
}

// Loads a list with one broken source. It is incomplete, logs one line with the
// name of the source, and stays like that.
static void
__ExpectBroken(
    _In_ const char* name)
{
    CHECK(PciKeptOutRangesLoad() == PciKeptOutIncomplete);
    CHECK(g_warnings == 1 && strstr(g_log, name) != NULL);
    CHECK(PciKeptOutRangesLoad() == PciKeptOutIncomplete && g_warnings == 1);
}

// Tables whose entries do not fit. The good entry before the bad one is kept.
static void
__TestBrokenTables(void)
{
    ACPI_TABLE_HEADER*       header;
    ACPI_MADT_IO_APIC*       ioApic;
    ACPI_DMAR_HARDWARE_UNIT* unit;
    ACPI_DMAR_HEADER*        dmarEntry;
    ACPI_SUBTABLE_HEADER*    entry;
    static const uint8_t     madtLengths[] = { 0, 1, 4, 200 };
    static const uint16_t    dmarLengths[] = { 0, 3, 8, 200 };

    __Reset();
    header = __AddTable(0, ACPI_SIG_MCFG, sizeof(ACPI_TABLE_MCFG) + sizeof(ACPI_MCFG_ALLOCATION));
    header->Checksum = 1;
    __ExpectBroken("MCFG");

    __Reset();
    __AddTable(0, ACPI_SIG_MCFG, sizeof(ACPI_TABLE_HEADER));
    g_tables[0].Status = OS_EOOM;
    __ExpectBroken("MCFG");

    if (!TEST_PC) {
        return;
    }

    for (unsigned int i = 0; i < SIZEOF_ARRAY(madtLengths); i++) {
        __Reset();
        ioApic = (void*)((uint8_t*)__AddTable(1, ACPI_SIG_MADT,
            sizeof(ACPI_TABLE_MADT) + 2 * sizeof(ACPI_MADT_IO_APIC)) + sizeof(ACPI_TABLE_MADT));
        ioApic[0].Header.Length = sizeof(ACPI_MADT_IO_APIC);
        ioApic[0].Header.Type = ACPI_MADT_TYPE_IO_APIC;
        ioApic[0].Address = 0xF0000000;
        ioApic[1].Header.Type = ACPI_MADT_TYPE_IO_APIC;
        ioApic[1].Header.Length = madtLengths[i];
        __ExpectBroken("APIC");
        __Expect(TEST_FIXED, 0, 0xF0000000, 0xF0000FFF, PciKeptOutIoApic, 0);
        CHECK(PciKeptOutRangeGet(TEST_FIXED + 1) == NULL);

        __Reset();
        unit = (void*)((uint8_t*)__AddTable(3, ACPI_SIG_DMAR,
            sizeof(ACPI_TABLE_DMAR) + 2 * sizeof(ACPI_DMAR_HARDWARE_UNIT)) + sizeof(ACPI_TABLE_DMAR));
        unit[0].Header.Length = sizeof(ACPI_DMAR_HARDWARE_UNIT);
        unit[0].Address = 0xFED90000;
        unit[1].Header.Length = dmarLengths[i];
        __ExpectBroken("DMAR");
        __Expect(TEST_FIXED, 0, 0xFED90000, 0xFED90FFF, PciKeptOutIommu, 0);
        CHECK(PciKeptOutRangeGet(TEST_FIXED + 1) == NULL);
    }

    // One byte is left after the last entry.
    __Reset();
    entry = (void*)((uint8_t*)__AddTable(1, ACPI_SIG_MADT, sizeof(ACPI_TABLE_MADT) + 9) + sizeof(ACPI_TABLE_MADT));
    entry->Length = 8;
    __ExpectBroken("APIC");
    __Reset();
    dmarEntry = (void*)((uint8_t*)__AddTable(3, ACPI_SIG_DMAR, sizeof(ACPI_TABLE_DMAR) + 27) + sizeof(ACPI_TABLE_DMAR));
    dmarEntry->Type = ACPI_DMAR_TYPE_RESERVED_MEMORY;
    dmarEntry->Length = 24;
    __ExpectBroken("DMAR");

    // Tables that are too short for their own fields.
    __Reset();
    __AddTable(1, ACPI_SIG_MADT, sizeof(ACPI_TABLE_MADT) - 1);
    __ExpectBroken("APIC");
    __Reset();
    __AddTable(2, ACPI_SIG_HPET, sizeof(ACPI_TABLE_HPET) - 1);
    __ExpectBroken("HPET");
    __Reset();
    __AddTable(3, ACPI_SIG_DMAR, sizeof(ACPI_TABLE_DMAR) - 1);
    __ExpectBroken("DMAR");
}

static void
__TestMotherboard(void)
{
    unsigned int next = TEST_FIXED;

    __Reset();
    g_boardCount = 3;
    g_board[0] = (struct PciAddressWindow) { .Space = PciAddressMemory32, .PhysicalBase = 0xFD000000, .Length = 0x1000 };
    g_board[1] = (struct PciAddressWindow) { .Space = PciAddressIo, .PhysicalBase = 0x1800, .Length = 0x100 };
    g_board[2] = (struct PciAddressWindow) { .Space = PciAddressMemory64, .PhysicalBase = 0, .Length = UINT64_MAX };
    CHECK(PciKeptOutRangesLoad() == PciKeptOutComplete && g_warnings == 0);
    __Expect(next++, 0, 0xFD000000, 0xFD000FFF, PciKeptOutMotherboard, 0);
    if (TEST_PC) {
        __Expect(next++, 1, 0x1800, 0x18FF, PciKeptOutMotherboard, 0);
    }
    __Expect(next++, 0, 0, UINT64_MAX - 1, PciKeptOutMotherboard, 0);
    CHECK(PciKeptOutRangeGet(next) == NULL);

    __Reset();
    g_boardEnd = OS_ETIMEOUT;
    __ExpectBroken("motherboard");
}

static void
__TestRoots(void)
{
    unsigned int next = TEST_FIXED;

    __Reset();
    // Root 1: a memory window, ports, and a left out range.
    __AddRoot(3);
    __SetWindow(0, 0, PciAddressMemory32, 0, 0xC0000000, 0x10000000);
    __SetWindow(0, 1, PciAddressIo, 0, 0x2000, 0x1000);
    __SetWindow(0, 2, PciAddressMemory32, PCI_WINDOW_LEFT_OUT, 0xB0000000, 0x1000);
    // The CPU address counts, and the bus address does not.
    g_rootWindows[0][2].BusBase = 0x10000000;
    // Root 2: a range nobody could read, and a window up to the last address.
    __AddRoot(2);
    __SetWindow(1, 0, PciAddressMemory64, 0, 0xFFFFFFFF00000000ULL, 0x100000000ULL);
    __SetWindow(1, 1, PciAddressMemory64, PCI_WINDOW_LEFT_OUT | PCI_WINDOW_RANGE_UNKNOWN, 0, UINT64_MAX);
    // The map: an entry across the start of a window, two that touch, one that
    // is left out with its range, one inside the I/O window and one at the end.
    g_map[g_mapCount++] = (OSFirmwareMemoryEntry_t) { 0x2100, 0x100, OSFIRMWAREMEMORYENTRY_RESERVED, 0 };
    g_map[g_mapCount++] = (OSFirmwareMemoryEntry_t) { 0xB0000000, 0x1000, OSFIRMWAREMEMORYENTRY_RESERVED, 0 };
    g_map[g_mapCount++] = (OSFirmwareMemoryEntry_t) { 0xBFFFF000, 0x2000, OSFIRMWAREMEMORYENTRY_RAM, 0 };
    g_map[g_mapCount++] = (OSFirmwareMemoryEntry_t) { 0xC0001000, 0x1000, OSFIRMWAREMEMORYENTRY_RESERVED, 0 };
    g_map[g_mapCount++] = (OSFirmwareMemoryEntry_t) { 0xC8000000, 0x1000, OSFIRMWAREMEMORYENTRY_FIRMWARE, 0 };
    g_map[g_mapCount++] = (OSFirmwareMemoryEntry_t) { 0xFFFFFFFFFFFFF000ULL, 0x1000, OSFIRMWAREMEMORYENTRY_RESERVED, 0 };

    CHECK(PciKeptOutRangesLoad() == PciKeptOutComplete && g_warnings == 0);
    __Expect(next++, 0, 0xC0000000, 0xCFFFFFFF, PciKeptOutOtherRoot, 1);
    __Expect(next++, 0, 0xC0000000, 0xC0000FFF, PciKeptOutRam, 0);
    __Expect(next++, 0, 0xC0001000, 0xC0001FFF, PciKeptOutReserved, 0);
    __Expect(next++, 0, 0xC8000000, 0xC8000FFF, PciKeptOutRam, 0);
    __Expect(next++, TEST_PC, 0x2000, 0x2FFF, PciKeptOutOtherRoot, 1);
    if (!TEST_PC) {
        // The I/O window is memory for the CPU, so the map can say something
        // about it.
        __Expect(next++, 0, 0x2100, 0x21FF, PciKeptOutReserved, 0);
    }
    __Expect(next++, 0, 0xB0000000, 0xB0000FFF, PciKeptOutOtherRoot, 1);
    __Expect(next++, 0, 0xFFFFFFFF00000000ULL, UINT64_MAX, PciKeptOutOtherRoot, 2);
    __Expect(next++, 0, 0xFFFFFFFFFFFFF000ULL, UINT64_MAX, PciKeptOutReserved, 0);
    CHECK(PciKeptOutRangeGet(next) == NULL);
}

// Two roots name the same addresses. The later root has its window as a left out
// range (pci-roots.c), and that range blocks the shared part in the window of the
// first root. So neither root gets anything new there.
static void
__TestSharedWindow(void)
{
    const struct PciKeptOutRange* range;
    PciHost_t                     first = { .AcpiRootId = 1 };
    PciHost_t                     second = { .AcpiRootId = 2 };
    uint64_t                      base;
    uint64_t                      limit;
    unsigned int                  blocked = 0;

    __Reset();
    __AddRoot(1);
    __SetWindow(0, 0, PciAddressMemory32, 0, 0xC0000000, 0x10000000);
    __AddRoot(2);
    __SetWindow(1, 0, PciAddressMemory32, 0, 0xE0000000, 0x1000000);
    __SetWindow(1, 1, PciAddressMemory32, PCI_WINDOW_LEFT_OUT, 0xC8000000, 0x10000000);
    CHECK(PciKeptOutRangesLoad() == PciKeptOutComplete && g_warnings == 0);
    __Expect(TEST_FIXED + 2, 0, 0xC8000000, 0xD7FFFFFF, PciKeptOutOtherRoot, 2);

    for (size_t i = TEST_FIXED; (range = PciKeptOutRangeGet(i)) != NULL; i++) {
        if (PciKeptOutRangeMatch(&first, &g_rootWindows[0][0], range, &base, &limit) == PciKeptOutBlocks) {
            CHECK(base == 0xC8000000 && limit == 0xCFFFFFFF);
            blocked++;
        }
        // The other window of the later root has nothing to do with it.
        CHECK(PciKeptOutRangeMatch(&second, &g_rootWindows[1][0], range, &base, &limit) == PciKeptOutOutside);
    }
    CHECK(blocked == 1);

    // A left out range over the whole window blocks all of it. Only the memory
    // map and the motherboard are ignored then.
    __Reset();
    __AddRoot(1);
    __AddRoot(1);
    __SetWindow(1, 0, PciAddressMemory32, PCI_WINDOW_LEFT_OUT, 0xC0000000, 0x10000000);
    CHECK(PciKeptOutRangesLoad() == PciKeptOutComplete);
    range = PciKeptOutRangeGet(TEST_FIXED + 1);
    CHECK(PciKeptOutRangeMatch(&first, &g_rootWindows[0][0], range, &base, &limit) == PciKeptOutBlocks);
    CHECK(base == 0xC0000000 && limit == 0xCFFFFFFF);
}

static void
__TestBrokenRoots(void)
{
    __Reset();
    g_rootEnd = OS_EUNKNOWN;
    __ExpectBroken("PCI roots");

    // The first root fails and the second works. The failure stays.
    __Reset();
    __AddRoot(1);
    __AddRoot(1);
    __SetWindow(1, 0, PciAddressMemory32, 0, 0xC0000000, 0x1000);
    g_failWindowRoot = 1;
    __ExpectBroken("PCI roots");
    __Expect(TEST_FIXED, 0, 0xC0000000, 0xC0000FFF, PciKeptOutOtherRoot, 2);

    // A map that the kernel could not keep is asked for once.
    __Reset();
    __AddRoot(2);
    __SetWindow(0, 0, PciAddressMemory32, 0, 0xC0000000, 0x1000);
    __SetWindow(0, 1, PciAddressMemory32, 0, 0xD0000000, 0x1000);
    __AddRoot(1);
    __SetWindow(1, 0, PciAddressMemory32, 0, 0xE0000000, 0x1000);
    g_mapStatus = OS_EINCOMPLETE;
    __ExpectBroken("memory map");
    CHECK(g_mapQueries == 1);
    __Expect(TEST_FIXED + 2, 0, 0xE0000000, 0xE0000FFF, PciKeptOutOtherRoot, 2);

    // One source fails first, and every later one works.
    __Reset();
    __AddTable(0, ACPI_SIG_MCFG, sizeof(ACPI_TABLE_HEADER));
    g_tables[0].Status = OS_EOOM;
    __AddRoot(1);
    __SetWindow(0, 0, PciAddressMemory32, 0, 0xC0000000, 0x1000);
    __ExpectBroken("MCFG");
    __Expect(TEST_FIXED, 0, 0xC0000000, 0xC0000FFF, PciKeptOutOtherRoot, 1);

    // Two failures give two lines.
    __Reset();
    g_boardEnd = OS_ETIMEOUT;
    g_rootEnd = OS_ETIMEOUT;
    CHECK(PciKeptOutRangesLoad() == PciKeptOutIncomplete && g_warnings == 2);
}

// The list outgrows its first size. A lack of memory leaves it incomplete.
static void
__TestMemory(void)
{
    for (unsigned int fail = 0; fail < 3; fail++) {
        __Reset();
        g_failRealloc = fail;
        __AddRoot(4);
        __AddRoot(4);
        __AddRoot(4);
        for (unsigned int i = 0; i < 12; i++) {
            __SetWindow(i / 4, i % 4, PciAddressMemory32, 0, 0x80000000 + i * 0x1000000ULL, 0x1000000);
        }
        g_mapCount = 8;
        for (unsigned int i = 0; i < 8; i++) {
            g_map[i] = (OSFirmwareMemoryEntry_t) { 0x80000000 + i * 0x2000, 0x1000, OSFIRMWAREMEMORYENTRY_RESERVED, 0 };
        }
        // Eight more, so that the count passes 32.
        g_boardCount = 4;
        for (unsigned int i = 0; i < 4; i++) {
            g_board[i] = (struct PciAddressWindow) { .Space = PciAddressMemory32, .PhysicalBase = i, .Length = 1 };
        }
        {
            ACPI_TABLE_HEADER*    header = __AddTable(0, ACPI_SIG_MCFG,
                sizeof(ACPI_TABLE_MCFG) + 12 * sizeof(ACPI_MCFG_ALLOCATION));
            ACPI_MCFG_ALLOCATION* entries = (void*)((uint8_t*)header + sizeof(ACPI_TABLE_MCFG));

            for (unsigned int i = 0; i < 12; i++) {
                entries[i] = (ACPI_MCFG_ALLOCATION) { .Address = 0x100000000ULL + ((uint64_t)i << 28),
                                                      .PciSegment = (UINT16)i, .EndBusNumber = 0xFF };
            }
            __Sum(0);
        }

        CHECK(PciKeptOutRangesLoad() == (fail == 0 ? PciKeptOutComplete : PciKeptOutIncomplete));
        if (fail == 0) {
            CHECK(g_reallocs == 2 && PciKeptOutRangeGet(TEST_FIXED + 35) != NULL);
            CHECK(PciKeptOutRangeGet(TEST_FIXED + 36) == NULL);
            __Expect(TEST_FIXED, 0, 0x100000000ULL, 0x10FFFFFFFULL, PciKeptOutEcam, 0);
            __Expect(TEST_FIXED + 35, 0, 0x8B000000, 0x8BFFFFFF, PciKeptOutOtherRoot, 3);
        } else {
            CHECK(g_warnings != 0);
        }
    }
}

static enum PciKeptOutMatch
__Match(
    _In_  uint32_t              space,
    _In_  enum PciKeptOutSource source,
    _In_  int                   isPort,
    _In_  uint64_t              base,
    _In_  uint64_t              limit,
    _Out_ uint64_t*             blockedBase,
    _Out_ uint64_t*             blockedLimit)
{
    // The CPU sees the window 0x100000000 above its bus address.
    static const struct PciAddressWindow template = {
        .BusBase = 0xC0000000, .PhysicalBase = 0x1C0000000ULL, .Length = 0x10000000 };
    PciHost_t               host = { .AcpiRootId = 1,
        .IoResourcePolicy = TEST_PC ? PciIoResourcePorts : PciIoResourceMemory };
    struct PciAddressWindow window = template;
    struct PciKeptOutRange  range = { .IsPort = isPort, .Base = base, .Limit = limit, .Source = source,
        .RootId = source == PciKeptOutOtherRoot ? 2 : 0 };

    window.Space = space;
    *blockedBase = *blockedLimit = 0;
    return PciKeptOutRangeMatch(&host, &window, &range, blockedBase, blockedLimit);
}

static void
__TestMatch(void)
{
    static const enum PciKeptOutSource blocking[] = {
        PciKeptOutRam, PciKeptOutOtherRoot, PciKeptOutEcam, PciKeptOutIoApic, PciKeptOutHpet, PciKeptOutIommu,
        PciKeptOutLowMemory, PciKeptOutRegisters, PciKeptOutFlash
    };
    static const enum PciKeptOutSource ignored[] = { PciKeptOutReserved, PciKeptOutMotherboard };
    struct PciAddressWindow window = { .Space = PciAddressMemory32, .BusBase = 0, .PhysicalBase = 0, .Length = UINT64_MAX };
    struct PciKeptOutRange  range = { .Base = 0, .Limit = UINT64_MAX, .Source = PciKeptOutOtherRoot, .RootId = 1 };
    PciHost_t               host = { .AcpiRootId = 1 };
    uint64_t                base;
    uint64_t                limit;

    // Inside, across both ends, one byte at both ends and right next to it.
    CHECK(__Match(3, PciKeptOutRam, 0, 0x1C1000000ULL, 0x1C1000FFFULL, &base, &limit) == PciKeptOutBlocks);
    CHECK(base == 0xC1000000 && limit == 0xC1000FFF);
    CHECK(__Match(3, PciKeptOutRam, 0, 0x100000000ULL, 0x1C0000FFFULL, &base, &limit) == PciKeptOutBlocks);
    CHECK(base == 0xC0000000 && limit == 0xC0000FFF);
    CHECK(__Match(3, PciKeptOutRam, 0, 0x1CFFFF000ULL, UINT64_MAX, &base, &limit) == PciKeptOutBlocks);
    CHECK(base == 0xCFFFF000 && limit == 0xCFFFFFFF);
    CHECK(__Match(3, PciKeptOutRam, 0, 0, 0x1C0000000ULL, &base, &limit) == PciKeptOutBlocks);
    CHECK(base == 0xC0000000 && limit == 0xC0000000);
    CHECK(__Match(3, PciKeptOutRam, 0, 0x1CFFFFFFFULL, UINT64_MAX, &base, &limit) == PciKeptOutBlocks);
    CHECK(base == 0xCFFFFFFF && limit == 0xCFFFFFFF);
    CHECK(__Match(3, PciKeptOutRam, 0, 0, 0x1BFFFFFFFULL, &base, &limit) == PciKeptOutOutside);
    CHECK(__Match(3, PciKeptOutRam, 0, 0x1D0000000ULL, UINT64_MAX, &base, &limit) == PciKeptOutOutside);
    // The bus address of the window is no CPU address.
    CHECK(__Match(3, PciKeptOutRam, 0, 0xC1000000, 0xC1000FFF, &base, &limit) == PciKeptOutOutside);

    // A range over the whole window. One byte less on either side blocks.
    for (unsigned int i = 0; i < SIZEOF_ARRAY(blocking); i++) {
        CHECK(__Match(3, blocking[i], 0, 0x1C0000000ULL, 0x1CFFFFFFFULL, &base, &limit) == PciKeptOutBlocks);
        CHECK(base == 0xC0000000 && limit == 0xCFFFFFFF);
    }
    for (unsigned int i = 0; i < SIZEOF_ARRAY(ignored); i++) {
        CHECK(__Match(3, ignored[i], 0, 0x1C0000000ULL, 0x1CFFFFFFFULL, &base, &limit) == PciKeptOutIgnored);
        CHECK(__Match(3, ignored[i], 0, 0, UINT64_MAX, &base, &limit) == PciKeptOutIgnored);
        CHECK(__Match(3, ignored[i], 0, 0x1C0000001ULL, 0x1CFFFFFFFULL, &base, &limit) == PciKeptOutBlocks);
        CHECK(__Match(3, ignored[i], 0, 0x1C0000000ULL, 0x1CFFFFFFEULL, &base, &limit) == PciKeptOutBlocks);
    }

    // Ports and memory are apart. An I/O window is made of ports on a PC only.
    CHECK(__Match(3, PciKeptOutRam, 1, 0x1C1000000ULL, 0x1C1000FFFULL, &base, &limit) == PciKeptOutOutside);
    CHECK(__Match(1, PciKeptOutRam, 1, 0x1C1000000ULL, 0x1C1000FFFULL, &base, &limit) ==
          (TEST_PC ? PciKeptOutBlocks : PciKeptOutOutside));
    CHECK(__Match(1, PciKeptOutRam, 0, 0x1C1000000ULL, 0x1C1000FFFULL, &base, &limit) ==
          (TEST_PC ? PciKeptOutOutside : PciKeptOutBlocks));

    // A root does not block its own window. The largest ranges there are.
    CHECK(PciKeptOutRangeMatch(&host, &window, &range, &base, &limit) == PciKeptOutOutside);
    range.RootId = 2;
    CHECK(PciKeptOutRangeMatch(&host, &window, &range, &base, &limit) == PciKeptOutBlocks);
    CHECK(base == 0 && limit == UINT64_MAX - 1);
    // Another source with the number of the root by chance.
    range.Source = PciKeptOutEcam;
    range.RootId = 1;
    CHECK(PciKeptOutRangeMatch(&host, &window, &range, &base, &limit) == PciKeptOutBlocks);
}

static void
__TestNames(void)
{
    for (unsigned int i = PciKeptOutRam; i <= PciKeptOutLowPorts; i++) {
        CHECK(strcmp(PciKeptOutSourceName(i), "unknown"));
        for (unsigned int j = PciKeptOutRam; j < i; j++) {
            CHECK(strcmp(PciKeptOutSourceName(i), PciKeptOutSourceName(j)));
        }
    }
}

int
main(void)
{
    __TestFixed();
    __TestTables();
    __TestBrokenTables();
    __TestMotherboard();
    __TestRoots();
    __TestSharedWindow();
    __TestBrokenRoots();
    __TestMemory();
    __TestMatch();
    __TestNames();
    __Reset();
    printf("PCI ranges to keep out of (%s): sources, broken tables, incomplete lists, windows covered as a whole and "
           "CPU addresses passed\n", TEST_PC ? "PC" : "AArch64");
    return 0;
}
