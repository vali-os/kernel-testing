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
 * Host test of the x86 unit list (kernel/arch/x86/iommu/units.c) and of the
 * x86 hooks that call it (components/iommu.c and components/acpi-pci.c). The
 * runner (units_test.py) builds this file three times: without VALI_X86_IOMMU,
 * with it, and with VALI_X86_IOMMU_RESERVED_MEMORY as well.
 *
 * Everything below the hooks is production code: the DMAR decoder, the VT-d
 * backend with the generic DMA unit, the shared boot unit list and the x86
 * memory classifier with its saved memory map. The fakes of
 * testing/iommu/boot_units_fakes.inc stand in for the iommu thread, so a case
 * decides when the units start.
 *
 * The register model of model.h is one unit, at VTD_MODEL_REGISTER_BASE. Only
 * that unit can start. Cases with more units add plain register windows
 * (TestAddWindow), which can be read and stop the test on a write. The linker
 * sends the calls of the backend that depend on the register window through
 * the __wrap functions below, which choose between the model and a window.
 */

#include <arch/firmware.h>
#include <arch/iommu.h>
#include "model.h"
#include <x86/memory-map.h>
#include <firmware/acpi/tables.h>
#include <log.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "../iommu/boot_units_fakes.inc"

// The file under test and the hooks are included, so the cases can clear their
// state between two boots.
#include "../../kernel/arch/x86/iommu/units.c"
#include "../../kernel/arch/x86/iommu/iommu.c"
#include "../../kernel/arch/x86/firmware/acpi/acpi-pci.c"
#include "../../kernel/memory/dma/iommu/boot-units.c"

// Register offsets and bits, written out independently of registers.h.
#define TEST_CAP  0x08U
#define TEST_ECAP 0x10U
#define TEST_GSTS 0x1CU
#define TEST_PMEN 0x64U
#define TEST_TES  0x80000000U
#define TEST_QIES 0x04000000U
#define TEST_IRES 0x02000000U
#define TEST_EPM  0x80000000U
#define TEST_PRS  0x00000001U

// Device address limits of 3 and 4 level tables.
#define TEST_LIMIT_39BIT 0x7FFFFFFFFFULL
#define TEST_LIMIT_48BIT 0xFFFFFFFFFFFFULL

// Codes of the DMAR table.
#define TEST_UNIT      0
#define TEST_RESERVED  1
#define TEST_ENDPOINT  1
#define TEST_BRIDGE    2
#define TEST_IO_APIC   3
#define TEST_NAMESPACE 5
#define TEST_ALL       0x01U // The unit serves every device no other unit names.

// The register base of the model and of the plain windows after it.
#define TEST_BASE(index)  (VTD_MODEL_REGISTER_BASE + (uint64_t)(index) * 0x1000U)
#define TEST_MAX_WINDOWS  4U

#define TEST_MAX_LINES 64U

// Characters of a log line that fit on one row of the 1280x1024 screen, which
// has 181 columns. The time, the level and the core take the first 21.
#define TEST_ROW_LENGTH 160U

// The DMAR table of QEMU 11.1.4 q35 with -device intel-iommu, three PCIe root
// ports and a device behind one of them (docs/iommu-patch-5c.md, "QEMU facts").
// One unit without INCLUDE_PCI_ALL, endpoint entries for 00.0, 01.0, 1f.0,
// 1f.2 and 1f.3, and bridge entries for the ports at 02.0, 05.0 and 05.1.
static const uint8_t g_q35Table[] = {
    0x44, 0x4d, 0x41, 0x52, 0x88, 0x00, 0x00, 0x00, 0x01, 0xc4, 0x42, 0x4f, 0x43, 0x48, 0x53, 0x20,
    0x42, 0x58, 0x50, 0x43, 0x20, 0x20, 0x20, 0x20, 0x01, 0x00, 0x00, 0x00, 0x42, 0x58, 0x50, 0x43,
    0x01, 0x00, 0x00, 0x00, 0x2f, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x58, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xd9, 0xfe, 0x00, 0x00, 0x00, 0x00,
    0x03, 0x08, 0x00, 0x00, 0x00, 0xff, 0x00, 0x00, 0x01, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x01, 0x08, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x02, 0x08, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00,
    0x02, 0x08, 0x00, 0x00, 0x00, 0x00, 0x05, 0x00, 0x02, 0x08, 0x00, 0x00, 0x00, 0x00, 0x05, 0x01,
    0x01, 0x08, 0x00, 0x00, 0x00, 0x00, 0x1f, 0x00, 0x01, 0x08, 0x00, 0x00, 0x00, 0x00, 0x1f, 0x02,
    0x01, 0x08, 0x00, 0x00, 0x00, 0x00, 0x1f, 0x03
};

// The memory map of the machine. RAM that the kernel hands out ends at
// 0x7BFFFFFF, apart from one page at 0x7CA00000 between ranges of firmware. No
// entry lists 0x7C900000 to 0x7C9FFFFF or anything from 0x7D000000 up to 4 GiB.
static struct VBootMemoryEntry g_memoryMap[] = {
    { .Type = VBootMemoryType_Available, .PhysicalBase = 0x0,          .Length = 0x9F000 },
    { .Type = VBootMemoryType_Reserved,  .PhysicalBase = 0x9F000,      .Length = 0x1000 },
    { .Type = VBootMemoryType_Available, .PhysicalBase = 0x100000,     .Length = 0x7BF00000 },
    { .Type = VBootMemoryType_Reserved,  .PhysicalBase = 0x7C000000,   .Length = 0x800000 },
    { .Type = VBootMemoryType_NVS,       .PhysicalBase = 0x7C800000,   .Length = 0x100000 },
    { .Type = VBootMemoryType_Available, .PhysicalBase = 0x7CA00000,   .Length = 0x1000 },
    { .Type = VBootMemoryType_Reserved,  .PhysicalBase = 0x7CA01000,   .Length = 0x5FF000 },
    { .Type = VBootMemoryType_Available, .PhysicalBase = 0x100000000,  .Length = 0x80000000 },
};

// What the fake table reader answers, and the table a case builds.
static oserr_t      g_findStatus;
static unsigned int g_findCalls;
static uint8_t      g_table[512];
static uint32_t     g_tableLength;
static uint32_t     g_tableEntry;

// Every log line since TestBegin, with its level.
static struct {
    enum OSSysLogLevel Level;
    char               Text[256];
} g_lines[TEST_MAX_LINES];
static uint32_t g_lineCount;

// The plain register windows. Window i is at TEST_BASE(i + 1).
static uint32_t g_windows[TEST_MAX_WINDOWS][0x1000U / 4U];
static uint32_t g_windowCount;

// A register base that can't be mapped, or 0.
static uint64_t g_unmappableBase;

// Whether the last mapped window was the model's. The unit that is created next
// belongs to it, and its mutex is the one the model checks.
static bool     g_lastMapWasModel;
static Mutex_t* g_modelMutex;

oserr_t
AcpiTableFind(
    const char*               signature,
    uint32_t                  instance,
    const ACPI_TABLE_HEADER** tableOut)
{
    assert(memcmp(signature, "DMAR", 4) == 0 && instance == 0);
    g_findCalls++;
    if (g_findStatus == OS_EOK) {
        *tableOut = (const ACPI_TABLE_HEADER*)&g_table[0];
    }
    return g_findStatus;
}

void
__wrap_LogAppendMessage(
    enum OSSysLogLevel level,
    const char*        format,
    ...)
{
    va_list arguments;

    assert(g_lineCount < TEST_MAX_LINES);
    g_lines[g_lineCount].Level = level;
    va_start(arguments, format);
    vsnprintf(g_lines[g_lineCount].Text, sizeof(g_lines[0].Text), format, arguments);
    va_end(arguments);
    g_lineCount++;
}

uintptr_t __real_X86MapDevice(uint64_t physical, uint64_t length);
uintptr_t
__wrap_X86MapDevice(
    uint64_t physical,
    uint64_t length)
{
    g_lastMapWasModel = physical == VTD_MODEL_REGISTER_BASE;
    if (physical == g_unmappableBase) {
        return 0;
    }
    if (g_lastMapWasModel) {
        return __real_X86MapDevice(physical, length);
    }
    for (uint32_t i = 0; i < g_windowCount; i++) {
        if (physical == TEST_BASE(i + 1U)) {
            assert(length == sizeof(g_windows[i]));
            return (uintptr_t)&g_windows[i][0];
        }
    }
    assert(!"a register window that is not in the test was mapped");
    return 0;
}

// Tells whether base is a plain window and not the model.
static bool
TestIsWindow(
    uintptr_t base)
{
    return base >= (uintptr_t)&g_windows[0][0] && base < (uintptr_t)&g_windows[g_windowCount][0];
}

uint32_t __real_VTDTestRead32(uintptr_t base, unsigned int offset);
uint32_t
__wrap_VTDTestRead32(
    uintptr_t    base,
    unsigned int offset)
{
    return TestIsWindow(base) ? *(uint32_t*)(base + offset) : __real_VTDTestRead32(base, offset);
}

uint64_t __real_VTDTestRead64(uintptr_t base, unsigned int offset);
uint64_t
__wrap_VTDTestRead64(
    uintptr_t    base,
    unsigned int offset)
{
    uint32_t* words = (uint32_t*)(base + offset);

    return TestIsWindow(base) ? (words[0] | ((uint64_t)words[1] << 32)) : __real_VTDTestRead64(base, offset);
}

void __real_MutexConstruct(Mutex_t* mutex, unsigned int flags);
void
__wrap_MutexConstruct(
    Mutex_t*     mutex,
    unsigned int flags)
{
    if (g_lastMapWasModel) {
        g_modelMutex = mutex;
        __real_MutexConstruct(mutex, flags);
        return;
    }
    assert(pthread_mutex_init(&mutex->Native, NULL) == 0);
}

void __real_MutexDestruct(Mutex_t* mutex);
void
__wrap_MutexDestruct(
    Mutex_t* mutex)
{
    if (mutex == g_modelMutex) {
        g_modelMutex = NULL;
        __real_MutexDestruct(mutex);
        return;
    }
    assert(pthread_mutex_destroy(&mutex->Native) == 0);
}

// Number of lines of one level that hold both texts.
static uint32_t
TestCountLines(
    enum OSSysLogLevel level,
    const char*        first,
    const char*        second)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < g_lineCount; i++) {
        if (g_lines[i].Level == level && strstr(g_lines[i].Text, first) != NULL &&
            strstr(g_lines[i].Text, second) != NULL) {
            count++;
        }
    }
    return count;
}

// Number of report lines, whatever they say.
static uint32_t
TestCountReport(void)
{
    return TestCountLines(OSSYSLOGLEVEL_WARNING, "__ReportUnit: ", "") +
           TestCountLines(OSSYSLOGLEVEL_WARNING, "__ReportReservedRange: ", "");
}

// Number of warnings about decisions, which are all that belong to no report.
static uint32_t
TestCountDecisions(void)
{
    return TestCountLines(OSSYSLOGLEVEL_WARNING, "", "") - TestCountReport();
}

// Number of warnings with exactly this text.
static uint32_t
TestCountExact(
    const char* text)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < g_lineCount; i++) {
        if (g_lines[i].Level == OSSYSLOGLEVEL_WARNING && strcmp(g_lines[i].Text, text) == 0) {
            count++;
        }
    }
    return count;
}

static void
TestPut(
    uint32_t offset,
    uint64_t value,
    uint32_t bytes)
{
    assert(offset + bytes <= sizeof(g_table));
    for (uint32_t i = 0; i < bytes; i++) {
        g_table[offset + i] = (uint8_t)(value >> (8U * i));
    }
}

// Starts an empty table with 48 host address bits.
static void
TestTableBegin(void)
{
    memset(g_table, 0, sizeof(g_table));
    memcpy(g_table, "DMAR", 4);
    g_table[36] = 47;
    g_tableLength = 48;
}

// Adds a unit entry at TEST_BASE(index).
static void
TestTableUnit(
    uint8_t  flags,
    uint16_t segment,
    uint32_t index)
{
    g_tableEntry = g_tableLength;
    TestPut(g_tableEntry, TEST_UNIT, 2);
    TestPut(g_tableEntry + 2, 16, 2);
    TestPut(g_tableEntry + 4, flags, 1);
    TestPut(g_tableEntry + 6, segment, 2);
    TestPut(g_tableEntry + 8, TEST_BASE(index), 8);
    g_tableLength += 16;
}

// Adds a reserved memory entry. last is the last byte of its range.
static void
TestTableReservedRange(
    uint16_t segment,
    uint64_t first,
    uint64_t last)
{
    g_tableEntry = g_tableLength;
    TestPut(g_tableEntry, TEST_RESERVED, 2);
    TestPut(g_tableEntry + 2, 24, 2);
    TestPut(g_tableEntry + 6, segment, 2);
    TestPut(g_tableEntry + 8, first, 8);
    TestPut(g_tableEntry + 16, last, 8);
    g_tableLength += 24;
}

// Adds a reserved memory entry of one page of firmware memory.
static void
TestTableReserved(
    uint16_t segment)
{
    TestTableReservedRange(segment, 0x7C000000ULL, 0x7C000FFFULL);
}

// Adds a device entry to the last entry. path holds a device and a function
// number for each of its steps.
static void
TestTablePath(
    uint8_t        type,
    uint8_t        startBus,
    const uint8_t* path,
    uint8_t        steps)
{
    TestPut(g_tableLength, type, 1);
    TestPut(g_tableLength + 1, 6U + 2U * steps, 1);
    TestPut(g_tableLength + 5, startBus, 1);
    for (uint32_t i = 0; i < 2U * steps; i++) {
        TestPut(g_tableLength + 6U + i, path[i], 1);
    }
    g_tableLength += 6U + 2U * steps;
    TestPut(g_tableEntry + 2, g_tableLength - g_tableEntry, 2);
}

// Adds a device entry of one path step on bus 0 to the last entry.
static void
TestTableDevice(
    uint8_t type,
    uint8_t device,
    uint8_t function)
{
    const uint8_t path[] = { device, function };

    TestTablePath(type, 0, path, 1);
}

// Sets the length and the checksum.
static void
TestTableEnd(void)
{
    uint8_t sum = 0;

    TestPut(4, g_tableLength, 4);
    g_table[9] = 0;
    for (uint32_t i = 0; i < g_tableLength; i++) {
        sum = (uint8_t)(sum + g_table[i]);
    }
    g_table[9] = (uint8_t)(0x100U - sum);
}

static void
TestTableQ35(void)
{
    memcpy(g_table, g_q35Table, sizeof(g_q35Table));
    g_tableLength = sizeof(g_q35Table);
}

// One INCLUDE_PCI_ALL unit for segment 0, the model.
static void
TestTableOneUnit(void)
{
    TestTableBegin();
    TestTableUnit(TEST_ALL, 0, 0);
    TestTableEnd();
}

// Starts a case as a machine that has just booted. The model holds the
// register values of QEMU.
static void
TestBegin(void)
{
    const struct VBoot boot = {
        .Memory = { sizeof(g_memoryMap) / sizeof(g_memoryMap[0]), sizeof(g_memoryMap[0]), (uintptr_t)&g_memoryMap[0] }
    };

    // The kernel saves the memory map long before discovery.
    g_lineCount = 0;
    assert(X86MemoryMapSave(&boot) == OS_EOK);
    VTDModelBegin(false);
    __ResetStartFakes();
    memset(g_windows, 0, sizeof(g_windows));
    g_windowCount = 0;
    g_unmappableBase = 0;
    g_findStatus = OS_EOK;
    g_findCalls = 0;
    g_lineCount = 0;
}

// Ends a case: frees every unit it left and clears the state of the unit list
// and of the boot unit list. VTDModelEnd checks that no memory is left.
static void
TestEnd(void)
{
    g_vtdModel.HeldStatus = 0;
    for (uint32_t i = 0; i < X86_DMAR_MAX_UNITS; i++) {
        assert(VTDUnitDestroy(&g_units[i].Unit) == OS_EOK);
    }
    memset(&g_catalogue, 0, sizeof(g_catalogue));
    memset(g_units, 0, sizeof(g_units));
    memset(g_bootUnits, 0, sizeof(g_bootUnits));
    g_bootUnitCount = 0;
    VTDModelEnd();
}

// Sets the capability register to 39-bit addresses and 3 level tables only.
static uint64_t
TestNarrow(
    uint64_t capability)
{
    return (capability & ~((0x1FULL << 8) | (0x3FULL << 16))) | (0x2ULL << 8) | (38ULL << 16);
}

// Adds a plain register window with the values of the model.
static uint32_t*
TestAddWindow(
    bool narrow)
{
    uint64_t  capability = narrow ? TestNarrow(VTD_MODEL_CAPABILITY) : VTD_MODEL_CAPABILITY;
    uint32_t* window = &g_windows[g_windowCount][0];

    assert(g_windowCount < TEST_MAX_WINDOWS - 1U);
    g_windowCount++;
    window[0] = VTD_MODEL_VERSION;
    window[TEST_CAP / 4U] = (uint32_t)capability;
    window[TEST_CAP / 4U + 1U] = (uint32_t)(capability >> 32);
    window[TEST_ECAP / 4U] = (uint32_t)VTD_MODEL_EXTENDED_CAPABILITY;
    return window;
}

// Asks for the DMA of a segment through the hook, with an output that starts
// out filled, and checks every field.
static void
TestExpectSegment(
    uint32_t segment,
    uint32_t status,
    uint32_t flags,
    uint64_t limit)
{
    OSFirmwareDmaRoute_t route;

    memset(&route, 0xA5, sizeof(route));
    assert(ArchAcpiGetPciSegmentDma(segment, &route) == OS_EOK);
    assert(route.Status == status && route.Flags == flags && route.AddressLimit == limit);
    assert(route.TableCoherent == (status == OS_EOK ? 1U : 0U) && route.Reserved == 0);
}

static void
TestExpectDirect(
    uint32_t segment)
{
    TestExpectSegment(segment, OS_EOK, ACPI_PCI_DMA_DIRECT, UINT64_MAX);
}

static void
TestExpectTranslated(
    uint32_t segment,
    uint64_t limit)
{
    TestExpectSegment(segment, OS_EOK, ACPI_PCI_DMA_TRANSLATED, limit);
}

static void
TestExpectNoRoute(
    uint32_t segment)
{
    TestExpectSegment(segment, OS_ENOTSUPPORTED, 0, 0);
}

// Asks for the DMA of an ACPI namespace device through the hook.
static void
TestExpectAcpiDevice(
    uint32_t status)
{
    OSFirmwareDmaRoute_t route;

    memset(&route, 0xA5, sizeof(route));
    assert(ArchIommuResolveAcpiDevice("\\_SB_.UAR0", &route) == OS_EOK);
    assert(route.Status == status && route.Reserved == 0);
    assert(route.Flags == (status == OS_EOK ? ACPI_PCI_DMA_DIRECT : 0U));
    assert(route.TableCoherent == (status == OS_EOK ? 1U : 0U));
    assert(route.AddressLimit == (status == OS_EOK ? UINT64_MAX : 0U));
}

// Resolves a function through the hook. A failure must leave the output alone.
static oserr_t
TestResolve(
    uint32_t         segment,
    uint32_t         id,
    uint8_t          rootBus,
    uint8_t          pathLength,
    uint8_t          first,
    uint8_t          second,
    DMAIOMMURoute_t* routeOut)
{
    OSDmaRequester_t requester = {
        .Kind = DMA_REQUESTER_PCI, .Segment = segment, .Id = id,
        .RootBus = rootBus, .PathLength = pathLength, .Path = { first, second }
    };
    DMAIOMMURoute_t  before;
    oserr_t          status;

    memset(routeOut, 0xA5, sizeof(*routeOut));
    before = *routeOut;
    status = ArchIommuResolvePci(&requester, routeOut);
    assert(status == OS_EOK || memcmp(&before, routeOut, sizeof(before)) == 0);
    return status;
}

#if defined(VALI_X86_IOMMU)
// A device on bus 0 that is its own path, so its requester ID is its path byte.
static oserr_t
TestResolveOnBus0(
    uint32_t segment,
    uint8_t  deviceFunction)
{
    DMAIOMMURoute_t route;

    return TestResolve(segment, deviceFunction, 0, 1, deviceFunction, 0, &route);
}

// Runs discovery and checks that no unit was added, that nothing was written
// to the model and that every created unit was freed again.
static void
TestDiscoverNoneAdded(void)
{
    assert(X86IommuUnitsDiscover() == OS_EOK);
    assert(g_bootUnitCount == 0 && g_vtdModel.Writes == 0 && g_heapCount == 0);
}

// No table and a table the decoder refuses. Every segment stays direct.
static void
TestWithoutUnits(void)
{
    const oserr_t errors[] = { OS_ENOENT, OS_EUNKNOWN };

    for (size_t i = 0; i < 3; i++) {
        TestBegin();
        TestTableOneUnit();
        if (i < 2) {
            g_findStatus = errors[i];
        } else {
            g_table[9]++;
        }

        ArchIommuDiscover();
        assert(g_findCalls == 1 && g_bootUnitCount == 0 && g_heapCount == 0);
        TestExpectDirect(0);
        TestExpectDirect(7);
        TestExpectAcpiDevice(OS_EOK);
        assert(TestResolveOnBus0(0, 0x08) == OS_ENOENT);

        // A machine without the table logs nothing. A refused table gives one
        // error with the reason and one warning with the result.
        assert(g_lineCount == (i == 0 ? 0U : 2U));
        assert(TestCountLines(OSSYSLOGLEVEL_ERROR, "DMAR", "") == (i == 0 ? 0U : 1U));
        assert(TestCountLines(OSSYSLOGLEVEL_WARNING, "ArchIommuDiscover", "direct DMA") == (i == 0 ? 0U : 1U));
        TestEnd();
    }

    TestBegin();
    g_findStatus = OS_ENOENT;
    assert(X86IommuUnitsDiscover() == OS_ENOENT);
    g_findStatus = OS_EUNKNOWN;
    assert(X86IommuUnitsDiscover() == OS_EUNKNOWN);
    TestEnd();
}

// One idle unit is added and waits. The segment is translated at once, with the
// limit of 4 or of 3 level tables.
static void
TestOneUnit(void)
{
    enum DMAIOMMUBootUnitState state;

    for (int narrow = 0; narrow < 2; narrow++) {
        TestBegin();
        TestTableQ35();
        if (narrow) {
            VTDModelSet64(TEST_CAP, TestNarrow(VTDModelGet64(TEST_CAP)));
        }

        ArchIommuDiscover();
        assert(g_bootUnitCount == 1 && g_vtdModel.Writes == 0);
        assert(DMAIOMMUBootUnitsGetState(0, &state) == OS_EOK && state == DMAIOMMUBootUnitWaiting);
        assert(TestCountLines(OSSYSLOGLEVEL_DEBUG, "unit at fed90000, segment 0,", "as IOMMU unit 0") == 1);
        assert(TestCountLines(OSSYSLOGLEVEL_WARNING, "", "") == 0);
        assert(TestCountLines(OSSYSLOGLEVEL_ERROR, "", "") == 0);
        TestExpectTranslated(0, narrow ? TEST_LIMIT_39BIT : TEST_LIMIT_48BIT);
        TestExpectDirect(1);
        TestExpectDirect(0x10000);
        TestExpectAcpiDevice(OS_EOK);

        // The table is decoded once.
        assert(X86IommuUnitsDiscover() == OS_EBUSY);
        assert(g_findCalls == 1 && g_bootUnitCount == 1);
        TestEnd();
    }
}

// The backend gets the host address width and the register window of the table.
static void
TestDescription(void)
{
    TestBegin();
    TestTableOneUnit();
    g_table[36] = 38;
    TestTableEnd();
    assert(X86IommuUnitsDiscover() == OS_EOK);
    assert(g_units[0].Unit->Description.HostAddressWidth == 39);
    assert(g_units[0].Unit->Description.RegisterBase == VTD_MODEL_REGISTER_BASE);
    assert(g_units[0].Unit->Description.RegisterLength == VTD_MODEL_REGISTER_LENGTH);
    assert(g_units[0].Unit->Description.Segment == 0);
    TestEnd();
}

// Two units of one segment: the limit is the lowest one, in both orders.
static void
TestLowestLimit(void)
{
    for (uint32_t narrowUnit = 0; narrowUnit < 2; narrowUnit++) {
        TestBegin();
        TestAddWindow(narrowUnit == 1);
        if (narrowUnit == 0) {
            VTDModelSet64(TEST_CAP, TestNarrow(VTDModelGet64(TEST_CAP)));
        }
        TestTableBegin();
        TestTableUnit(0, 0, 0);
        TestTableDevice(TEST_ENDPOINT, 2, 0);
        TestTableUnit(TEST_ALL, 0, 1);
        TestTableEnd();
        assert(X86IommuUnitsDiscover() == OS_EOK);
        assert(g_bootUnitCount == 2);
        TestExpectTranslated(0, TEST_LIMIT_39BIT);
        TestEnd();
    }
}

// Each start rule that fails keeps the unit out of the list, with a line that
// names the rule, and a line for its segment. Only a translating unit takes
// the DMA of the segment away.
static void
TestStartRules(void)
{
    const struct {
        uint32_t    GlobalStatus;
        uint32_t    ProtectedMemory;
        bool        NoQueue;    // The unit has no queue, so create refuses it.
        bool        Unmappable; // The register window can't be mapped.
        bool        Reserved;   // A reserved memory entry names a device behind it.
        bool        Namespace;  // The unit has an ACPI namespace device entry.
        uint32_t    Errors;     // Error lines of the backend.
        const char* Rule;
    } cases[] = {
        { TEST_TES,               0,        false, false, false, false, 0, "firmware left translation on" },
        { TEST_TES | TEST_QIES,   TEST_EPM, false, false, true,  false, 0, "firmware left translation on" },
        { TEST_QIES,              0,        false, false, false, false, 0, "queue, interrupt remapping or protected" },
        { TEST_IRES,              0,        false, false, false, false, 0, "queue, interrupt remapping or protected" },
        { 0,                      TEST_EPM, false, false, false, false, 0, "queue, interrupt remapping or protected" },
        { 0,                      TEST_PRS, false, false, false, false, 0, "queue, interrupt remapping or protected" },
        { UINT32_MAX,             0,        false, false, false, false, 1, "its registers can't be read" },
        { 0,                      0,        false, true,  false, false, 1, "its registers can't be read" },
#if defined(VALI_X86_IOMMU_RESERVED_MEMORY)
        { 0,                      0,        false, false, true,  true,  0, "serves an ACPI namespace device" },
#else
        { 0,                      0,        false, false, true,  false, 0, "reserved memory entry names a device" },
        { 0,                      0,        false, false, true,  true,  0, "reserved memory entry names a device" },
#endif
        { 0,                      0,        false, false, false, true,  0, "serves an ACPI namespace device" },
        { 0,                      0,        true,  false, false, false, 1, "the VT-d backend refused it" },
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        bool translating = i < 2;

        TestBegin();
        g_vtdModel.Registers[TEST_GSTS / 4U] = cases[i].GlobalStatus;
        g_vtdModel.Registers[TEST_PMEN / 4U] = cases[i].ProtectedMemory;
        if (cases[i].NoQueue) {
            VTDModelSet64(TEST_ECAP, VTDModelGet64(TEST_ECAP) & ~2ULL);
        }
        g_unmappableBase = cases[i].Unmappable ? VTD_MODEL_REGISTER_BASE : 0;
        TestTableBegin();
        TestTableUnit(TEST_ALL, 0, 0);
        if (cases[i].Namespace) {
            TestTableDevice(TEST_NAMESPACE, 0x15, 1);
        }
        if (cases[i].Reserved) {
            TestTableReserved(0);
            TestTableDevice(TEST_ENDPOINT, 0x14, 0);
        }
        TestTableEnd();

        TestDiscoverNoneAdded();
        assert(TestCountLines(OSSYSLOGLEVEL_ERROR, "", "") == cases[i].Errors);
        assert(TestCountDecisions() == 2);
        assert(TestCountLines(OSSYSLOGLEVEL_WARNING, "__LogUnit: VT-d unit at fed90000, segment 0,",
                              cases[i].Rule) == 1);
        assert(TestCountLines(OSSYSLOGLEVEL_WARNING, translating ? "PCI segment 0 gets no DMA route"
                                                                 : "PCI segment 0 gets direct DMA",
                              cases[i].Rule) == 1);
        if (translating) {
            TestExpectNoRoute(0);
        } else {
            TestExpectDirect(0);
        }
        TestExpectDirect(1);
        TestExpectAcpiDevice(OS_EOK);
        assert(TestResolveOnBus0(0, 0x08) == OS_ENOTSUPPORTED);
        TestEnd();
    }
}

// A reserved memory entry counts for the unit that serves its device, and not
// for a unit of another segment.
static void
TestReservedElsewhere(void)
{
    TestBegin();
    TestTableBegin();
    TestTableUnit(TEST_ALL, 0, 0);
    TestTableReserved(1);
    TestTableDevice(TEST_ENDPOINT, 0x14, 0);
    TestTableEnd();
    assert(X86IommuUnitsDiscover() == OS_EOK && g_bootUnitCount == 1);
    TestExpectTranslated(0, TEST_LIMIT_48BIT);
    TestEnd();
}

// One bad unit keeps a good unit of its segment back, in both orders. The good
// unit was created and is freed again, without a register write.
static void
TestKeptBack(void)
{
    for (uint32_t goodFirst = 0; goodFirst < 2; goodFirst++) {
        uint32_t* window;

        TestBegin();
        window = TestAddWindow(false);
        window[TEST_GSTS / 4U] = TEST_IRES;
        TestTableBegin();
        TestTableUnit(0, 0, goodFirst ? 0 : 1);
        TestTableDevice(TEST_ENDPOINT, 2, 0);
        TestTableUnit(TEST_ALL, 0, goodFirst ? 1 : 0);
        TestTableEnd();

        TestDiscoverNoneAdded();
        assert(TestCountLines(OSSYSLOGLEVEL_WARNING, "__LogUnit: VT-d unit at fed90000, segment 0,",
                              "another unit of its segment") == 1);
        assert(TestCountLines(OSSYSLOGLEVEL_WARNING, "__LogUnit: VT-d unit at fed91000, segment 0,",
                              "queue, interrupt remapping") == 1);
        assert(TestCountLines(OSSYSLOGLEVEL_WARNING, "gets direct DMA, because of the unit at fed91000",
                              "queue, interrupt remapping") == 1);
        assert(TestCountDecisions() == 3);
        assert(TestCountLines(OSSYSLOGLEVEL_ERROR, "", "") == 0);
        TestExpectDirect(0);
        TestEnd();
    }

    // A translating unit decides the answer and is the one the line names,
    // also when another bad unit comes before it.
    TestBegin();
    TestAddWindow(false)[TEST_GSTS / 4U] = TEST_TES;
    g_vtdModel.Registers[TEST_GSTS / 4U] = TEST_IRES;
    TestTableBegin();
    TestTableUnit(0, 0, 0);
    TestTableDevice(TEST_ENDPOINT, 2, 0);
    TestTableUnit(TEST_ALL, 0, 1);
    TestTableEnd();
    TestDiscoverNoneAdded();
    assert(TestCountLines(OSSYSLOGLEVEL_WARNING, "gets no DMA route, because of the unit at fed91000",
                          "firmware left translation on") == 1);
    TestExpectNoRoute(0);
    TestEnd();
}

// Segments are decided on their own. The table lists the units of segment 0
// around the unit of segment 1, so the index of a unit in the boot unit list
// differs from its index in the table.
static void
TestSegments(void)
{
    const struct { uint32_t Status; bool Added; uint32_t Route; } cases[] = {
        { 0,         true,  OS_EOK },
        { TEST_QIES, false, OS_EOK },
        { TEST_TES,  false, OS_ENOTSUPPORTED },
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        uint32_t* other;
        uint32_t* second;

        TestBegin();
        other = TestAddWindow(true);
        second = TestAddWindow(false);
        other[TEST_GSTS / 4U] = cases[i].Status;
        TestTableBegin();
        TestTableUnit(0, 0, 2);
        TestTableDevice(TEST_ENDPOINT, 2, 0);
        TestTableUnit(TEST_ALL, 1, 1);
        TestTableUnit(TEST_ALL, 0, 0);
        TestTableEnd();

        ArchIommuDiscover();
        assert(g_bootUnitCount == (cases[i].Added ? 3U : 2U));
        assert(TestCountLines(OSSYSLOGLEVEL_DEBUG, "unit at fed92000, segment 0,", "as IOMMU unit 0") == 1);
        assert(TestCountLines(OSSYSLOGLEVEL_DEBUG, "unit at fed90000, segment 0,", "as IOMMU unit 1") == 1);
        assert(TestCountLines(OSSYSLOGLEVEL_DEBUG, "unit at fed91000, segment 1,", "as IOMMU unit 2") ==
               (cases[i].Added ? 1U : 0U));
        TestExpectTranslated(0, TEST_LIMIT_48BIT);
        if (cases[i].Added) {
            TestExpectTranslated(1, TEST_LIMIT_39BIT);
        } else if (cases[i].Route == OS_EOK) {
            TestExpectDirect(1);
        } else {
            TestExpectNoRoute(1);
        }

        // Only the model can start. The start of the two windows is refused
        // before a register write, because they show translation on by then.
        other[TEST_GSTS / 4U] = TEST_TES;
        second[TEST_GSTS / 4U] = TEST_TES;
        DMAIOMMUBootUnitsStart();
        __RunStartThread();
        assert(TestResolveOnBus0(0, 0x10) == OS_ENOTSUPPORTED);
        assert(TestResolveOnBus0(0, 0x18) == OS_EOK);
        assert(TestResolveOnBus0(1, 0x18) == OS_ENOTSUPPORTED);
        assert(TestResolveOnBus0(2, 0x18) == OS_ENOENT);
        TestEnd();
    }
}

// The table of the Dell XPS 15 (docs/iommu-intel-hardware-run.md): one unit for
// the graphics, one for the rest, and a reserved memory entry for a device
// behind each. Every report line is checked in full. Only the build with
// VALI_X86_IOMMU_RESERVED_MEMORY starts the units, and the report is the same.
static void
TestReport(void)
{
    uint32_t  added = 0;
    uint32_t* window;

    TestBegin();
    window = TestAddWindow(true);
    window[TEST_ECAP / 4U] = 0x02U;
    TestTableBegin();
    TestTableUnit(0, 0, 0);
    TestTableDevice(TEST_ENDPOINT, 2, 0);
    TestTableUnit(TEST_ALL, 0, 1);
    TestTableReservedRange(0, 0x7C800000ULL, 0x7C8FFFFFULL);
    TestTableDevice(TEST_ENDPOINT, 0x14, 0);
    TestTableReservedRange(0, 0x7C000000ULL, 0x7C7FFFFFULL);
    TestTableDevice(TEST_ENDPOINT, 2, 0);
    TestTableEnd();
#if defined(VALI_X86_IOMMU_RESERVED_MEMORY)
    added = 2;
#endif

    assert(X86IommuUnitsDiscover() == OS_EOK);
    assert(g_bootUnitCount == added && g_vtdModel.Writes == 0);
    // The second unit can't pass a device through, so the build that starts it
    // names the function that stays blocked.
    assert(TestCountDecisions() == (added == 0 ? 3U : 1U) && TestCountLines(OSSYSLOGLEVEL_ERROR, "", "") == 0);
    assert(TestCountExact("__WarnFunctions: VT-d unit at fed91000, segment 0, can't pass through and refuses these "
                          "functions until they are connected: 00:14.0") == (added == 0 ? 0U : 1U));
    assert(TestCountReport() == 6);
    assert(TestCountExact("__ReportUnit: VT-d unit at fed90000, segment 0, status 0x0, "
                          "capability 0x80d2008c222f0606, extended 0xf00f4a, left on: nothing") == 1);
    assert(TestCountExact("__ReportUnit: VT-d unit at fed90000 has a queue, walks 3 and 4 table levels, "
                          "needs no write buffer flushes, can pass through, drains reads and writes") == 1);
    assert(TestCountExact("__ReportReservedRange: VT-d unit at fed90000, segment 0, reserved memory 0x7c000000 to "
                          "0x7c7fffff is reserved or device memory, map type 0 at 0x7c000000") == 1);
    assert(TestCountExact("__ReportUnit: VT-d unit at fed91000, segment 0, status 0x0, "
                          "capability 0x80d2008c22260206, extended 0x2, left on: nothing") == 1);
    assert(TestCountExact("__ReportUnit: VT-d unit at fed91000 has a queue, walks only 3 table levels, "
                          "needs no write buffer flushes, can't pass through, drains reads and writes") == 1);
    assert(TestCountExact("__ReportReservedRange: VT-d unit at fed91000, segment 0, reserved memory 0x7c800000 to "
                          "0x7c8fffff is firmware RAM, map type 3 at 0x7c800000") == 1);

    // The report is read from a photo, so each line must fit on one row.
    for (uint32_t i = g_lineCount - 6U; i < g_lineCount; i++) {
        assert(strlen(g_lines[i].Text) <= TEST_ROW_LENGTH);
    }

    // The lines of a unit stand together, after the lines about the decisions.
    assert(strstr(g_lines[g_lineCount - 6].Text, "fed90000, segment 0, status") != NULL);
    assert(strstr(g_lines[g_lineCount - 4].Text, "reserved memory 0x7c000000") != NULL);
    assert(strstr(g_lines[g_lineCount - 3].Text, "fed91000, segment 0, status") != NULL);
    assert(strstr(g_lines[g_lineCount - 1].Text, "reserved memory 0x7c800000") != NULL);
    TestEnd();
}

// A report names everything that firmware left on, also behind the first start
// rule that failed, and what a unit lacks.
static void
TestReportRegisters(void)
{
    const struct {
        uint32_t    Status;
        uint32_t    ProtectedMemory;
        uint64_t    Capability;
        uint64_t    Extended;
        const char* LeftOn;
        const char* Abilities;
    } cases[] = {
        { TEST_TES, 0, 0x200ULL, 0, " translation",
          "has no queue, walks only 3 table levels, needs no write buffer flushes, can't pass through, drains nothing" },
        { TEST_QIES, 0, 0x400ULL, 0, " queue",
          "has no queue, walks only 4 table levels, needs no write buffer flushes, can't pass through, drains nothing" },
        { TEST_IRES, 0, 0x10ULL, 0x2ULL, " interrupt-remapping",
          "has a queue, walks neither 3 nor 4 table levels, needs write buffer flushes, can't pass through, "
          "drains nothing" },
        { 0, TEST_PRS, 0x0080000000000000ULL, 0x40ULL, " protected-memory",
          "has no queue, walks neither 3 nor 4 table levels, needs no write buffer flushes, can pass through, "
          "drains only reads" },
        { TEST_TES | TEST_QIES | TEST_IRES, TEST_EPM, 0x0040000000000000ULL, 0,
          " translation queue interrupt-remapping protected-memory",
          "has no queue, walks neither 3 nor 4 table levels, needs no write buffer flushes, can't pass through, "
          "drains only writes" },
        { 0, 0, UINT64_MAX, UINT64_MAX, " nothing",
          "can't say what it supports: its capability registers read as all ones" },
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char text[256];

        TestBegin();
        TestTableOneUnit();
        g_vtdModel.Registers[TEST_GSTS / 4U] = cases[i].Status;
        g_vtdModel.Registers[TEST_PMEN / 4U] = cases[i].ProtectedMemory;
        VTDModelSet64(TEST_CAP, cases[i].Capability);
        VTDModelSet64(TEST_ECAP, cases[i].Extended);

        TestDiscoverNoneAdded();
        assert(TestCountReport() == 2 && TestCountDecisions() == 2);
        snprintf(text, sizeof(text), "__ReportUnit: VT-d unit at fed90000, segment 0, status 0x%x, capability 0x%llx, "
                 "extended 0x%llx, left on:%s", cases[i].Status, (unsigned long long)cases[i].Capability,
                 (unsigned long long)cases[i].Extended, cases[i].LeftOn);
        assert(TestCountExact(text) == 1);
        snprintf(text, sizeof(text), "__ReportUnit: VT-d unit at fed90000 %s", cases[i].Abilities);
        assert(TestCountExact(text) == 1);
        TestEnd();
    }
}

// A unit whose registers can't be read gets one line with the reason, and its
// reserved memory is still reported.
static void
TestReportUnreadable(void)
{
    for (uint32_t unmappable = 0; unmappable < 2; unmappable++) {
        TestBegin();
        TestTableBegin();
        TestTableUnit(TEST_ALL, 0, 0);
        TestTableReserved(0);
        TestTableDevice(TEST_ENDPOINT, 0x14, 0);
        TestTableEnd();
        if (unmappable) {
            g_unmappableBase = VTD_MODEL_REGISTER_BASE;
        } else {
            g_vtdModel.Registers[TEST_GSTS / 4U] = UINT32_MAX;
        }

        TestDiscoverNoneAdded();
        assert(TestCountReport() == 2);
        assert(TestCountLines(OSSYSLOGLEVEL_WARNING, "__ReportUnit: VT-d unit at fed90000, segment 0, can't be described",
                              unmappable ? "registers can't be mapped" : "status register reads as all ones") == 1);
        assert(TestCountLines(OSSYSLOGLEVEL_WARNING, "__ReportReservedRange: VT-d unit at fed90000", "0x7c000000") == 1);
        TestEnd();
    }
}

// What the report says about a reserved memory range: the class, and the memory
// map entry of the part that decided it. The class comes from the whole range,
// and an entry for a device of no unit gives no line.
static void
TestReportMemory(void)
{
    const struct { uint64_t First; uint64_t Last; const char* Text; } cases[] = {
        { 0x7D000000ULL,       0x7D000FFFULL,      "is reserved or device memory, not in the memory map" },
        { 0x7C000000ULL,       0x7C8FFFFFULL,      "is firmware RAM, map type 3 at 0x7c800000" },
        { 0x7C000000ULL,       0x7CFFFFFFULL,      "is kernel RAM, map type 4 at 0x7ca00000" },
        { 0x7BFFF000ULL,       0x7BFFFFFFULL,      "is kernel RAM, map type 4 at 0x7bfff000" },
        { 0x7C9FF000ULL,       0x7CA00FFFULL,      "is kernel RAM, map type 4 at 0x7ca00000" },
        { 0xFFFFFFFFFFFFF000ULL, UINT64_MAX,       "ends with the address space" },
        { 0,                   UINT64_MAX,         "ends with the address space" },
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char text[256];

        // Firmware left the unit on, so no build looks at the range before the
        // report does.
        TestBegin();
        g_vtdModel.Registers[TEST_GSTS / 4U] = TEST_IRES;
        TestTableBegin();
        TestTableUnit(TEST_ALL, 0, 0);
        TestTableReservedRange(1, 0x1000000ULL, 0x1000FFFULL);
        TestTableDevice(TEST_ENDPOINT, 0x14, 0);
        TestTableReservedRange(0, cases[i].First, cases[i].Last);
        TestTableDevice(TEST_ENDPOINT, 0x14, 0);
        TestTableEnd();

        TestDiscoverNoneAdded();
        assert(TestCountReport() == 3 && TestCountLines(OSSYSLOGLEVEL_ERROR, "", "") == 0);
        snprintf(text, sizeof(text), "__ReportReservedRange: VT-d unit at fed90000, segment 0, reserved memory 0x%llx "
                 "to 0x%llx %s", (unsigned long long)cases[i].First, (unsigned long long)cases[i].Last, cases[i].Text);
        assert(TestCountExact(text) == 1);
        TestEnd();
    }
}

// The report comes for every unit when one was not added, also for units of a
// segment that was, and when the table has a reserved memory entry that no unit
// serves. A table without either gives none.
static void
TestReportNeeded(void)
{
    for (uint32_t bad = 0; bad < 2; bad++) {
        for (uint32_t reserved = 0; reserved < 2; reserved++) {
            TestBegin();
            TestAddWindow(false)[TEST_GSTS / 4U] = bad ? TEST_QIES : 0;
            TestTableBegin();
            TestTableUnit(TEST_ALL, 0, 0);
            TestTableUnit(TEST_ALL, 1, 1);
            if (reserved) {
                TestTableReserved(2);
                TestTableDevice(TEST_ENDPOINT, 0x14, 0);
            }
            TestTableEnd();

            assert(X86IommuUnitsDiscover() == OS_EOK);
            assert(g_bootUnitCount == (bad ? 1U : 2U) && g_vtdModel.Writes == 0);
            assert(TestCountReport() == (bad || reserved ? 4U : 0U));
            assert(TestCountLines(OSSYSLOGLEVEL_WARNING, "__ReportUnit: VT-d unit at fed90000", "") ==
                   (bad || reserved ? 2U : 0U));
            assert(TestCountDecisions() == (bad ? 2U : 0U));
            TestExpectTranslated(0, TEST_LIMIT_48BIT);
            TestEnd();
        }
    }
}

// A segment that is kept back is decided before a good one. The units of the
// good segment are created by then and must be left alone.
static void
TestBadSegmentFirst(void)
{
    TestBegin();
    TestAddWindow(false)[TEST_GSTS / 4U] = TEST_QIES;
    TestTableBegin();
    TestTableUnit(TEST_ALL, 1, 1);
    TestTableUnit(TEST_ALL, 0, 0);
    TestTableEnd();
    assert(X86IommuUnitsDiscover() == OS_EOK);
    assert(g_bootUnitCount == 1);
    TestExpectDirect(1);
    TestExpectTranslated(0, TEST_LIMIT_48BIT);

    // The unit of segment 0 starts at index 0 of the boot unit list. A function
    // of segment 1 must not get it, as its own unit has no index.
    DMAIOMMUBootUnitsStart();
    __RunStartThread();
    assert(TestResolveOnBus0(0, 0x18) == OS_EOK);
    assert(TestResolveOnBus0(1, 0x18) == OS_ENOTSUPPORTED);
    TestEnd();
}

// Units that never start, to fill the boot unit list.
static oserr_t TestOtherStart(void* unit) { (void)unit; return OS_ENOTSUPPORTED; }
static oserr_t TestOtherPoll(void* unit, struct DMAIOMMUFault* faults, uint32_t capacity, uint32_t* countOut)
{
    (void)unit;
    (void)faults;
    (void)capacity;
    *countOut = 0;
    return OS_EOK;
}
static struct DMAIOMMUUnit* TestOtherBackend(void* unit) { return unit; }

// The boot unit list has no room for every unit of the segment. With room for
// one of two, the unit that was added will start and block DMA, so the segment
// gets no route. With no room at all nothing starts and DMA stays direct.
static void
TestListFull(void)
{
    static const DMAIOMMUBootUnitOps_t ops = { TestOtherStart, TestOtherPoll, TestOtherBackend, NULL };
    static int                         other;

    for (uint32_t room = 0; room < 2; room++) {
        uint32_t index;

        TestBegin();
        TestAddWindow(false);
        for (uint32_t i = 0; i < DMA_IOMMU_MAX_UNITS - room; i++) {
            assert(DMAIOMMUBootUnitsAdd(&ops, &other, &index) == OS_EOK);
        }
        TestTableBegin();
        TestTableUnit(0, 0, 0);
        TestTableDevice(TEST_ENDPOINT, 2, 0);
        TestTableUnit(TEST_ALL, 0, 1);
        TestTableEnd();
        assert(X86IommuUnitsDiscover() == OS_EOK);
        assert(g_bootUnitCount == DMA_IOMMU_MAX_UNITS);
        assert(TestCountLines(OSSYSLOGLEVEL_ERROR, "__AddSegment", "") == 2U - room);
        assert(TestCountLines(OSSYSLOGLEVEL_WARNING, "__LogUnit", "the boot unit list refused it") == 2U - room);
        assert(TestCountLines(OSSYSLOGLEVEL_DEBUG, "__LogUnit", "as IOMMU unit 7") == room);
        assert(g_units[1].Unit == NULL && (g_units[0].Unit != NULL) == (room == 1));
        if (room == 1) {
            TestExpectNoRoute(0);
        } else {
            TestExpectDirect(0);
        }
        assert(TestResolveOnBus0(0, 0x18) == OS_ENOTSUPPORTED);
        TestEnd();
    }
}

// The lookup of functions with the table of q35: while the unit waits, once it
// has started, and the calls the boot unit list makes for it.
static void
TestResolveFunctions(void)
{
    struct DMAIOMMUUnit* unit = NULL;
    DMAIOMMUFault_t      faults[2];
    DMAIOMMURoute_t      route;
    uint64_t             physical;
    uint32_t             count = 0;

    TestBegin();
    TestTableQ35();
    ArchIommuDiscover();

    // The unit waits. A function no unit names is told apart already.
    assert(TestResolve(0, 0xFA, 0, 1, 0xFA, 0, &route) == OS_ENOTSUPPORTED);
    assert(TestResolve(0, 0x18, 0, 1, 0x18, 0, &route) == OS_ENOENT);

    DMAIOMMUBootUnitsStart();
    __RunStartThread();
    assert(g_workerCalls == 1);
    assert((g_vtdModel.Registers[TEST_GSTS / 4U] & TEST_TES) != 0);

    // 1f.2 on the root bus, named by an endpoint entry.
    assert(TestResolve(0, 0xFA, 0, 1, 0xFA, 0, &route) == OS_EOK);
    assert(route.Unit == VTDUnitGetBackend(g_units[0].Unit) && route.HardwareID == 0xFA);
    assert(route.AddressLimit == TEST_LIMIT_48BIT && route.CachePolicy == SHMDeviceCacheCoherent);

    // 00.0 on bus 1 behind the root port 05.0, and on bus 2 behind 05.1. Only
    // the bridge entries of the ports name them. The hardware ID is 16 bits.
    assert(TestResolve(0, 0x0100, 0, 2, 0x28, 0x00, &route) == OS_EOK && route.HardwareID == 0x0100);
    assert(TestResolve(0, 0x10200, 0, 2, 0x29, 0x00, &route) == OS_EOK && route.HardwareID == 0x0200);

    // No unit names 03.0, 1f.1 (only 1f.0, 1f.2 and 1f.3 have entries), a device
    // behind 06.0, one behind 1f.0 (an endpoint entry names only itself), the
    // root bus 1 or segment 1.
    assert(TestResolve(0, 0xF9, 0, 1, 0xF9, 0, &route) == OS_ENOENT);
    assert(TestResolve(0, 0x18, 0, 1, 0x18, 0, &route) == OS_ENOENT);
    assert(TestResolve(0, 0x0100, 0, 2, 0x30, 0x00, &route) == OS_ENOENT);
    assert(TestResolve(0, 0x0100, 0, 2, 0xF8, 0x00, &route) == OS_ENOENT);
    assert(TestResolve(0, 0x1FA, 1, 1, 0xFA, 0, &route) == OS_ENOENT);
    assert(TestResolve(1, 0xFA, 0, 1, 0xFA, 0, &route) == OS_ENOENT);
    assert(TestResolve(0x10000, 0xFA, 0, 1, 0xFA, 0, &route) == OS_ENOENT);

    // An unknown path and a path that is too long.
    assert(TestResolve(0, 0xFA, 0, 0, 0, 0, &route) == OS_ENOTSUPPORTED);
    assert(TestCountLines(OSSYSLOGLEVEL_ERROR, "", "") == 0);
    assert(TestResolve(0, 0xFA, 0, DMA_PCI_PATH_MAX + 1, 0xFA, 0, &route) == OS_EINVALPARAMS);
    assert(TestCountLines(OSSYSLOGLEVEL_ERROR, "9 path steps", "") == 1);

    // The poll of the boot unit list reaches the unit. 1f.2 is in no domain,
    // so its DMA is refused and recorded.
    assert(VTDModelTranslate(0xFA, 0x1000, VTDModelRead, &physical) != VTD_MODEL_TRANSLATED);
    assert(DMAIOMMUBootUnitsPoll(0, &unit, &faults[0], 2, &count) == OS_EOK);
    assert(unit == VTDUnitGetBackend(g_units[0].Unit) && count == 1 && faults[0].HardwareID == 0xFA);

    TestExpectTranslated(0, TEST_LIMIT_48BIT);
    TestEnd();
}

// The boot unit list stops a VT-d unit through the backend. A halted core may
// hold the unit mutex, so the test holds it during the call. The first call
// turns translation off and logs one line, and the second finds it off.
static void
TestStopUnit(void)
{
    uint32_t commands;

    TestBegin();
    TestTableQ35();
    ArchIommuDiscover();
    DMAIOMMUBootUnitsStart();
    __RunStartThread();
    assert((g_vtdModel.Registers[TEST_GSTS / 4U] & TEST_TES) != 0);

    commands = g_vtdModel.CommandWrites;
    DMAIOMMUUnitLock(VTDUnitGetBackend(g_units[0].Unit));
    DMAIOMMUBootUnitsStop();
    DMAIOMMUBootUnitsStop();
    DMAIOMMUUnitUnlock(VTDUnitGetBackend(g_units[0].Unit));
    assert((g_vtdModel.Registers[TEST_GSTS / 4U] & TEST_TES) == 0);
    assert((g_vtdModel.Registers[TEST_GSTS / 4U] & TEST_QIES) != 0);
    assert(g_vtdModel.CommandWrites == commands + 1U);
    assert(TestCountLines(OSSYSLOGLEVEL_DEBUG, "VTDUnitStop: unit at fed90000 no longer translates", "") == 1);
    assert(TestCountLines(OSSYSLOGLEVEL_ERROR, "", "") == 0);

    // A unit is never destroyed after its stop, but TestEnd destroys it. Set
    // the status bit back, so the teardown finds the state it expects.
    g_vtdModel.Registers[TEST_GSTS / 4U] |= TEST_TES;
    TestEnd();
}

// The unit does not answer when the queue is turned on, so its start fails. The
// segment stays translated and its functions get no route.
static void
TestFailedStart(void)
{
    enum DMAIOMMUBootUnitState state;

    TestBegin();
    TestTableQ35();
    ArchIommuDiscover();
    g_vtdModel.HeldStatus = TEST_QIES;
    g_vtdModel.TimeStep = 10000000ULL;
    DMAIOMMUBootUnitsStart();
    __RunStartThread();
    assert(DMAIOMMUBootUnitsGetState(0, &state) == OS_EOK && state == DMAIOMMUBootUnitStartFailed);
    assert(TestResolveOnBus0(0, 0xFA) == OS_ENOTSUPPORTED);
    TestExpectTranslated(0, TEST_LIMIT_48BIT);
    g_vtdModel.TimeStep = 1000;
    TestEnd();
}

// ACPI namespace devices lose their direct DMA only when firmware left a unit
// translating that has an entry for one of them. One line says so at
// discovery, also with two such units, and the queries log nothing.
static void
TestNamespaceDevices(void)
{
    const struct { uint32_t Status; bool Namespace; bool Both; uint32_t Answer; } cases[] = {
        { TEST_TES,  true,  false, OS_ENOTSUPPORTED },
        { TEST_TES,  true,  true,  OS_ENOTSUPPORTED },
        { TEST_TES,  false, false, OS_EOK },
        { TEST_QIES, true,  false, OS_EOK },
        { 0,         true,  false, OS_EOK },
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        uint32_t lines;

        // The second unit is on segment 1. It is idle unless Both is set.
        TestBegin();
        TestAddWindow(false)[TEST_GSTS / 4U] = cases[i].Both ? TEST_TES : 0;
        g_vtdModel.Registers[TEST_GSTS / 4U] = cases[i].Status;
        TestTableBegin();
        TestTableUnit(TEST_ALL, 0, 0);
        if (cases[i].Namespace) {
            TestTableDevice(TEST_NAMESPACE, 0x15, 1);
        }
        TestTableUnit(TEST_ALL, 1, 1);
        TestTableDevice(TEST_NAMESPACE, 0x15, 2);
        TestTableEnd();

        ArchIommuDiscover();
        assert(TestCountLines(OSSYSLOGLEVEL_WARNING, "no ACPI namespace device gets DMA", "at fed90000") ==
               (cases[i].Answer == OS_EOK ? 0U : 1U));
        assert(TestCountLines(OSSYSLOGLEVEL_WARNING, "no ACPI namespace device gets DMA", "") ==
               (cases[i].Answer == OS_EOK ? 0U : 1U));
        lines = g_lineCount;
        TestExpectAcpiDevice(cases[i].Answer);
        TestExpectAcpiDevice(cases[i].Answer);
        assert(g_lineCount == lines);
        TestEnd();
    }
}

// Missing arguments of the calls of units.h.
static void
TestArguments(void)
{
    OSDmaRequester_t        requester = { .Kind = DMA_REQUESTER_PCI, .PathLength = 1 };
    DMAIOMMUReservedRange_t range;
    DMAIOMMURoute_t         route;
    uint32_t                count = 77;

    TestBegin();
    assert(X86IommuUnitsGetPciSegmentRoute(0, NULL) == OS_EINVALPARAMS);
    assert(X86IommuUnitsResolvePci(NULL, &route) == OS_EINVALPARAMS);
    assert(X86IommuUnitsResolvePci(&requester, NULL) == OS_EINVALPARAMS);
    assert(TestCountLines(OSSYSLOGLEVEL_ERROR, "missing", "") == 3);
    assert(X86IommuUnitsGetReservedMemory(NULL, &range, 1, &count) == OS_EINVALPARAMS);
    assert(X86IommuUnitsGetReservedMemory(&requester, NULL, 1, &count) == OS_EINVALPARAMS);
    assert(X86IommuUnitsGetReservedMemory(&requester, &range, 1, NULL) == OS_EINVALPARAMS);
    assert(count == 77 && TestCountLines(OSSYSLOGLEVEL_ERROR, "missing", "") == 6);
    TestEnd();
}

// Asks the hook for the reserved memory of a function on bus 0, or of device 0
// function 0 behind it when behindBridge is set. The list has room for one more
// entry than capacity, which must stay as it was.
static oserr_t
TestGetReserved(
    uint32_t                 segment,
    uint8_t                  deviceFunction,
    bool                     behindBridge,
    DMAIOMMUReservedRange_t* ranges,
    uint32_t                 capacity,
    uint32_t*                countOut)
{
    OSDmaRequester_t requester = {
        .Kind = DMA_REQUESTER_PCI, .Segment = segment, .Id = behindBridge ? 0x100U : deviceFunction,
        .PathLength = behindBridge ? 2 : 1, .Path = { deviceFunction, 0 }
    };
    oserr_t          status;

    *countOut = 77;
    ranges[capacity].First = 0xA5A5;
    status = ArchIommuGetReservedMemory(&requester, ranges, capacity, countOut);
    assert(ranges[capacity].First == 0xA5A5);
    assert(status == OS_EOK || *countOut == 77);
    return status;
}

#if defined(VALI_X86_IOMMU_RESERVED_MEMORY)
// Number of lines that say that an accepted range will be mapped.
static uint32_t
TestCountAccepted(
    const char* range)
{
    return TestCountLines(OSSYSLOGLEVEL_DEBUG, "__LogReservedMemory: VT-d unit at", range);
}

// Reserved memory that can be mapped does not keep a unit back. The hook lists
// the ranges of each function, and only those.
static void
TestReservedAccepted(void)
{
    DMAIOMMUReservedRange_t ranges[DMA_IOMMU_MAX_FIRMWARE_RANGES + 1];
    OSDmaRequester_t        requester = {
        .Kind = DMA_REQUESTER_PCI, .Id = 0xA0, .PathLength = 1, .Path = { 0xA0 }
    };
    const uint16_t          passed[] = { 0xA0, 0x10 };
    uint32_t                count;

    // 14.0 has firmware memory, and a range of Reserved, NVS and unlisted
    // memory. The bridge 1c.0 has the reserved page below 0xA0000 and page 0,
    // which the kernel never uses. 02.0 has unlisted memory on both sides of
    // the interrupt addresses, and the last page below the address limit. The
    // entry of segment 1 names RAM of the kernel, but no unit serves it.
    TestBegin();
    TestTableBegin();
    TestTableUnit(TEST_ALL, 0, 0);
    TestTableReservedRange(0, 0x7C000000ULL, 0x7C7FFFFFULL);
    TestTableDevice(TEST_ENDPOINT, 0x14, 0);
    TestTableReservedRange(0, 0x7C700000ULL, 0x7C9FFFFFULL);
    TestTableDevice(TEST_ENDPOINT, 0x14, 0);
    TestTableReservedRange(0, 0x9F000ULL, 0x9FFFFULL);
    TestTableDevice(TEST_BRIDGE, 0x1C, 0);
    TestTableReservedRange(0, 0x0ULL, 0xFFFULL);
    TestTableDevice(TEST_BRIDGE, 0x1C, 0);
    TestTableReservedRange(0, 0xFEDFF000ULL, 0xFEDFFFFFULL);
    TestTableDevice(TEST_ENDPOINT, 0x02, 0);
    TestTableReservedRange(0, 0xFEF00000ULL, 0xFEF00FFFULL);
    TestTableDevice(TEST_ENDPOINT, 0x02, 0);
    TestTableReservedRange(0, 0xFFFFFFFFF000ULL, 0xFFFFFFFFFFFFULL);
    TestTableDevice(TEST_ENDPOINT, 0x02, 0);
    TestTableReservedRange(1, 0x1000000ULL, 0x1000FFFULL);
    TestTableDevice(TEST_ENDPOINT, 0x14, 0);
    TestTableEnd();

    // The two warnings are about the entries of the bridge, whose devices are not
    // passed through (TestPassedFunctions).
    ArchIommuDiscover();
    assert(g_bootUnitCount == 1 && g_vtdModel.Writes == 0);
    assert(TestCountDecisions() == 2 && TestCountLines(OSSYSLOGLEVEL_WARNING, "name a bridge", "") == 2);
    assert(TestCountLines(OSSYSLOGLEVEL_ERROR, "", "") == 0);
    TestExpectTranslated(0, TEST_LIMIT_48BIT);

    // One line for each entry of the unit.
    assert(TestCountAccepted("fed90000, segment 0, will map reserved memory 0x7c000000 to 0x7c7fffff one to one") == 1);
    assert(TestCountAccepted("0x7c700000 to 0x7c9fffff") == 1 && TestCountAccepted("0x9f000 to 0x9ffff") == 1);
    assert(TestCountAccepted("0x0 to 0xfff ") == 1 && TestCountAccepted("0xfedff000 to 0xfedfffff") == 1);
    assert(TestCountAccepted("0xfef00000 to 0xfef00fff") == 1);
    assert(TestCountAccepted("0xfffffffff000 to 0xffffffffffff") == 1);
    assert(TestCountAccepted("") == 7);

    VTDModelExpectPassThrough(passed, 2);
    DMAIOMMUBootUnitsStart();
    __RunStartThread();
    assert(TestResolveOnBus0(0, 0xA0) == OS_EOK);

    // 14.0, the bridge 1c.0, a function behind it, and 02.0.
    assert(TestGetReserved(0, 0xA0, false, ranges, 8, &count) == OS_EOK && count == 2);
    assert(ranges[0].First == 0x7C000000ULL && ranges[0].Last == 0x7C7FFFFFULL);
    assert(ranges[1].First == 0x7C700000ULL && ranges[1].Last == 0x7C9FFFFFULL);
    assert(TestGetReserved(0, 0xE0, false, ranges, 8, &count) == OS_EOK && count == 2);
    assert(TestGetReserved(0, 0xE0, true, ranges, 8, &count) == OS_EOK && count == 2);
    assert(ranges[0].First == 0x9F000ULL && ranges[0].Last == 0x9FFFFULL);
    assert(ranges[1].First == 0 && ranges[1].Last == 0xFFFULL);
    assert(TestGetReserved(0, 0x10, false, ranges, 8, &count) == OS_EOK && count == 3);

    // 14.1, 15.0, a function behind the endpoint 14.0, another root bus and
    // another segment, also one whose low 16 bits are those of segment 0.
    assert(TestGetReserved(0, 0xA1, false, ranges, 8, &count) == OS_EOK && count == 0);
    assert(TestGetReserved(0, 0xA8, false, ranges, 8, &count) == OS_EOK && count == 0);
    assert(TestGetReserved(0, 0xA0, true, ranges, 8, &count) == OS_EOK && count == 0);
    assert(TestGetReserved(2, 0xA0, false, ranges, 8, &count) == OS_EOK && count == 0);
    assert(TestGetReserved(0x10000, 0xA0, false, ranges, 8, &count) == OS_EOK && count == 0);
    requester.RootBus = 1;
    assert(ArchIommuGetReservedMemory(&requester, ranges, 8, &count) == OS_EOK && count == 0);
    requester.RootBus = 0;

    // A device that is not a PCI function, and a path that is not known.
    requester.Kind = DMA_REQUESTER_DEVICE_TREE;
    count = 77;
    assert(ArchIommuGetReservedMemory(&requester, ranges, 8, &count) == OS_EOK && count == 0);
    requester.Kind = DMA_REQUESTER_PCI;
    requester.PathLength = 0;
    count = 77;
    assert(ArchIommuGetReservedMemory(&requester, ranges, 8, &count) == OS_EOK && count == 0);
    assert(TestCountLines(OSSYSLOGLEVEL_ERROR, "", "") == 0);

    // A path that is too long, and a list without room for every range.
    requester.PathLength = DMA_PCI_PATH_MAX + 1;
    count = 77;
    assert(ArchIommuGetReservedMemory(&requester, ranges, 8, &count) == OS_EINVALPARAMS && count == 77);
    assert(TestCountLines(OSSYSLOGLEVEL_ERROR, "9 path steps", "") == 1);
    assert(TestGetReserved(0, 0xA0, false, ranges, 2, &count) == OS_EOK && count == 2);
    assert(TestGetReserved(0, 0xA0, false, ranges, 1, &count) == OS_ENOTSUPPORTED);
    assert(TestCountLines(OSSYSLOGLEVEL_ERROR, "at most 1 reserved memory ranges of 0:00a0 failed", "") == 1);
    assert(TestCountLines(OSSYSLOGLEVEL_ERROR, "", "") == 2);
    TestEnd();
}

// Each check of a reserved memory range that fails keeps the unit back, with a
// line for the range and the rule in the lines of the unit and its segment. The
// unit was created by then and is freed without a register write. The entry
// before the bad one is good, and is not reported as mapped.
static void
TestReservedRefused(void)
{
    const char* const limit = "it can't reach the memory of a reserved memory entry";
    const char* const interrupt = "holds addresses that it never translates";
    const char* const ram = "holds RAM that the kernel uses";
    const struct {
        uint8_t     HostBits; // Host address width of the table.
        bool        Narrow;   // The unit has 39-bit device addresses.
        uint64_t    First;
        uint64_t    Last;
        const char* Detail;   // End of the line for the range.
        const char* Rule;
    } cases[] = {
        // Above the device address limit, also with only the last page.
        { 48, true,  0x8000000000ULL,     0x8000000FFFULL,
          "device address limit is 0x7fffffffff and its physical limit 0xffffffffffff", limit },
        { 48, true,  0x7FFFFFF000ULL,     0x8000000FFFULL,     "0x7ffffff000 to 0x8000000fff: its device", limit },
        // Above the physical limit only.
        { 36, false, 0xFFFFFF000ULL,      0x1000000FFFULL,
          "device address limit is 0xffffffffffff and its physical limit 0xfffffffff", limit },
        // The whole address space, whose length does not fit in 64 bits.
        { 64, false, 0x0ULL,              UINT64_MAX,          "device address limit", limit },
        // First, last and middle page of the interrupt addresses, and a range
        // around all of them.
        { 48, false, 0xFEDFF000ULL,       0xFEE00FFFULL,       "it never translates 0xfee00000 to 0xfeefffff", interrupt },
        { 48, false, 0xFEEFF000ULL,       0xFEF00FFFULL,       "it never translates 0xfee00000 to 0xfeefffff", interrupt },
        { 48, false, 0xFEE10000ULL,       0xFEE10FFFULL,       "it never translates 0xfee00000 to 0xfeefffff", interrupt },
        { 48, false, 0xFE000000ULL,       0xFFFFFFFFULL,       "it never translates 0xfee00000 to 0xfeefffff", interrupt },
        // Kernel RAM: all of the range, its first page, its last page, and one
        // page in the middle of firmware and unlisted memory.
        { 48, false, 0x1000000ULL,        0x10FFFFFULL,        "at 0x1000000, memory map type 4", ram },
        { 48, false, 0x7BFFF000ULL,       0x7C000FFFULL,       "at 0x7bfff000, memory map type 4", ram },
        { 48, false, 0xFFFFF000ULL,       0x100000FFFULL,      "at 0x100000000, memory map type 4", ram },
        { 48, false, 0x7C000000ULL,       0x7CFFFFFFULL,       "at 0x7ca00000, memory map type 4", ram },
        // Page 0 is firmware RAM, and the page behind it is not.
        { 48, false, 0x0ULL,              0x1FFFULL,           "at 0x1000, memory map type 4", ram },
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        TestBegin();
        if (cases[i].Narrow) {
            VTDModelSet64(TEST_CAP, TestNarrow(VTDModelGet64(TEST_CAP)));
        }
        TestTableBegin();
        g_table[36] = (uint8_t)(cases[i].HostBits - 1U);
        TestTableUnit(TEST_ALL, 0, 0);
        TestTableReserved(0);
        TestTableDevice(TEST_ENDPOINT, 0x14, 0);
        TestTableReservedRange(0, cases[i].First, cases[i].Last);
        TestTableDevice(TEST_ENDPOINT, 0x02, 0);
        TestTableEnd();

        TestDiscoverNoneAdded();
        assert(TestCountLines(OSSYSLOGLEVEL_WARNING, "VT-d unit at fed90000, segment 0, can't map reserved memory",
                              cases[i].Detail) == 1);
        assert(TestCountLines(OSSYSLOGLEVEL_WARNING, "__LogUnit: VT-d unit at fed90000, segment 0,",
                              cases[i].Rule) == 1);
        assert(TestCountLines(OSSYSLOGLEVEL_WARNING, "PCI segment 0 gets direct DMA", cases[i].Rule) == 1);
        assert(TestCountDecisions() == 3);
        assert(TestCountLines(OSSYSLOGLEVEL_ERROR, "", "") == 0);
        assert(TestCountAccepted("") == 0);
        TestExpectDirect(0);
        assert(TestResolveOnBus0(0, 0xA0) == OS_ENOTSUPPORTED);
        TestEnd();
    }
}

// An entry is checked against the unit of its devices only. The entry above 39
// bits belongs to the unit with 48-bit addresses, so the narrow unit passes.
// With kernel RAM in the entry of one unit, both units of the segment are kept
// back, and the unit of the other segment is added.
static void
TestReservedSegments(void)
{
    for (uint32_t bad = 0; bad < 2; bad++) {
        TestBegin();
        TestAddWindow(true);
        TestAddWindow(false);
        TestTableBegin();
        TestTableUnit(0, 0, 0);
        TestTableDevice(TEST_ENDPOINT, 2, 0);
        TestTableUnit(TEST_ALL, 0, 1);
        TestTableUnit(TEST_ALL, 1, 2);
        TestTableReservedRange(0, 0x8000000000ULL, 0x8000000FFFULL);
        TestTableDevice(TEST_ENDPOINT, 2, 0);
        TestTableReservedRange(0, bad ? 0x7CA00000ULL : 0x7C000000ULL, bad ? 0x7CA00FFFULL : 0x7C000FFFULL);
        TestTableDevice(TEST_ENDPOINT, 0x14, 0);
        TestTableReservedRange(1, 0x7C001000ULL, 0x7C001FFFULL);
        TestTableDevice(TEST_ENDPOINT, 0x14, 0);
        TestTableEnd();

        ArchIommuDiscover();
        assert(g_vtdModel.Writes == 0 && TestCountLines(OSSYSLOGLEVEL_ERROR, "", "") == 0);
        assert(TestCountAccepted("fed92000, segment 1, will map reserved memory 0x7c001000 to 0x7c001fff") == 1);
        TestExpectTranslated(1, TEST_LIMIT_48BIT);
        if (bad == 0) {
            assert(g_bootUnitCount == 3 && TestCountDecisions() == 0);
            assert(TestCountAccepted("fed90000, segment 0, will map reserved memory 0x8000000000") == 1);
            assert(TestCountAccepted("fed91000, segment 0, will map reserved memory 0x7c000000") == 1);
            assert(TestCountAccepted("") == 3);
            TestExpectTranslated(0, TEST_LIMIT_39BIT);
        } else {
            assert(g_bootUnitCount == 1 && TestCountAccepted("") == 1);
            assert(g_units[0].Unit == NULL && g_units[1].Unit == NULL);
            assert(g_units[2].Unit->PassThrough.Count == 1);
            assert(TestCountLines(OSSYSLOGLEVEL_WARNING, "__LogUnit: VT-d unit at fed90000",
                                  "another unit of its segment") == 1);
            assert(TestCountLines(OSSYSLOGLEVEL_WARNING, "because of the unit at fed91000", "holds RAM") == 1);
            TestExpectDirect(0);
        }
        TestEnd();
    }
}

// Checks the functions that a unit will pass through, in order.
static void
TestExpectPassed(
    uint32_t        unitIndex,
    const uint16_t* requesterIDs,
    uint32_t        count)
{
    const VTDPassThrough_t* list = &g_units[unitIndex].Unit->PassThrough;

    assert(list->Count == count);
    for (uint32_t i = 0; i < count; i++) {
        assert(list->RequesterIDs[i] == requesterIDs[i] && list->States[i] == VTDPassThroughListed);
    }
}

// Which functions each unit gets. The unit at index 0 names 02.0 and the root
// port 1c.0. The unit at index 1 serves the rest of segment 0, and the unit at
// index 2 segment 1. Only endpoint entries with one step count, and only for the
// unit that serves the function.
static void
TestPassedFunctions(void)
{
    const uint8_t  behindPort[] = { 0x1C, 0, 0, 0 };
    const uint8_t  behindOther[] = { 0x1D, 0, 0, 1 };
    const uint8_t  lastFunction[] = { 0x1F, 7 };
    const uint16_t first[] = { 0x0010 };
    const uint16_t second[] = { 0x00A0, 0x40FF };
    const uint16_t third[] = { 0x0010 };
    uint64_t       physical;

    TestBegin();
    TestAddWindow(false);
    TestAddWindow(false);
    TestTableBegin();
    TestTableUnit(0, 0, 1);
    TestTableDevice(TEST_ENDPOINT, 2, 0);
    TestTableDevice(TEST_BRIDGE, 0x1C, 0);
    TestTableUnit(TEST_ALL, 0, 0);
    TestTableUnit(TEST_ALL, 1, 2);
    // Both units of segment 0 have a function in this entry, and 14.0 is in it
    // twice. The I/O APIC entry names no PCI function.
    TestTableReservedRange(0, 0x7C000000ULL, 0x7C000FFFULL);
    TestTableDevice(TEST_ENDPOINT, 0x14, 0);
    TestTableDevice(TEST_ENDPOINT, 2, 0);
    TestTableDevice(TEST_IO_APIC, 0x15, 0);
    TestTableDevice(TEST_ENDPOINT, 0x14, 0);
    // 14.0 again, and a function on the root bus 0x40.
    TestTableReservedRange(0, 0x7C001000ULL, 0x7C001FFFULL);
    TestTableDevice(TEST_ENDPOINT, 0x14, 0);
    TestTablePath(TEST_ENDPOINT, 0x40, lastFunction, 1);
    // A bridge, and a function behind it: two device entries and one warning.
    TestTableReservedRange(0, 0x7C002000ULL, 0x7C002FFFULL);
    TestTableDevice(TEST_BRIDGE, 0x1C, 0);
    TestTablePath(TEST_ENDPOINT, 0, behindPort, 2);
    // A function behind a bridge that the second unit serves.
    TestTableReservedRange(0, 0x7C003000ULL, 0x7C003FFFULL);
    TestTablePath(TEST_ENDPOINT, 0, behindOther, 2);
    TestTableReservedRange(1, 0x7C004000ULL, 0x7C004FFFULL);
    TestTableDevice(TEST_ENDPOINT, 2, 0);
    TestTableEnd();

    ArchIommuDiscover();
    assert(g_bootUnitCount == 3 && g_vtdModel.Writes == 0);
    assert(TestCountLines(OSSYSLOGLEVEL_ERROR, "", "") == 0);
    TestExpectPassed(0, first, 1);
    TestExpectPassed(1, second, 2);
    TestExpectPassed(2, third, 1);
    assert(TestCountDecisions() == 2);
    assert(TestCountLines(OSSYSLOGLEVEL_WARNING,
                          "__ListFirmwareFunctions: VT-d unit at fed91000, segment 0, blocks devices of reserved "
                          "memory 0x7c002000 to 0x7c002fff until they are connected: 2 of its device entries name "
                          "a bridge or a device behind one", "") == 1);
    assert(TestCountLines(OSSYSLOGLEVEL_WARNING, "unit at fed90000, segment 0, blocks devices of reserved memory "
                          "0x7c003000 to 0x7c003fff", ": 1 of its device entries") == 1);

    // Only the model can start. Its functions reach memory, and others do not.
    VTDModelExpectPassThrough(second, 2);
    assert(VTDUnitStart(g_units[1].Unit) == OS_EOK);
    assert(TestCountLines(OSSYSLOGLEVEL_WARNING, "passes these functions through until they are connected: "
                          "00:14.0 40:1f.7", "") == 1);
    assert(VTDModelTranslate(0xA0, 0x7C000010ULL, VTDModelRead, &physical) == VTD_MODEL_TRANSLATED);
    assert(physical == 0x7C000010ULL);
    assert(VTDModelTranslate(0x10, 0x7C000010ULL, VTDModelRead, &physical) != VTD_MODEL_TRANSLATED);
    TestEnd();
}

// 16 functions fit. With more, one warning gives the number of device entries
// that did not. An entry for a function in the full list is not one of them.
static void
TestPassedLimit(void)
{
    for (uint32_t extra = 0; extra < 3; extra++) {
        uint16_t expected[VTD_MAX_PASS_THROUGH];

        TestBegin();
        TestTableBegin();
        TestTableUnit(TEST_ALL, 0, 0);
        TestTableReserved(0);
        for (uint32_t i = 0; i < VTD_MAX_PASS_THROUGH + extra; i++) {
            TestTableDevice(TEST_ENDPOINT, (uint8_t)(i + 1U), 0);
            if (i < VTD_MAX_PASS_THROUGH) {
                expected[i] = (uint16_t)((i + 1U) << 3);
            }
        }
        TestTableDevice(TEST_ENDPOINT, 1, 0);
        TestTableEnd();

        ArchIommuDiscover();
        TestExpectPassed(0, expected, VTD_MAX_PASS_THROUGH);
        assert(g_bootUnitCount == 1 && TestCountDecisions() == (extra != 0 ? 1U : 0U));
        assert(TestCountLines(OSSYSLOGLEVEL_WARNING, "unit at fed90000, segment 0, passes at most 16 functions "
                              "through. It blocks those of", extra == 2 ? "of 2 more device" : "of 1 more device") ==
               (extra != 0 ? 1U : 0U));
        assert(TestCountLines(OSSYSLOGLEVEL_ERROR, "", "") == 0);
        TestEnd();
    }
}

// A unit that can't pass a device through is added and started all the same. The
// function is refused, and one warning names it.
static void
TestPassedWithoutAbility(void)
{
    uint64_t physical;

    TestBegin();
    VTDModelSet64(TEST_ECAP, VTDModelGet64(TEST_ECAP) & ~0x40ULL);
    TestTableBegin();
    TestTableUnit(TEST_ALL, 0, 0);
    TestTableReserved(0);
    TestTableDevice(TEST_ENDPOINT, 0x14, 0);
    TestTableEnd();

    ArchIommuDiscover();
    assert(g_bootUnitCount == 1 && g_units[0].Unit->PassThrough.Count == 0);
    assert(TestCountDecisions() == 1);
    assert(TestCountLines(OSSYSLOGLEVEL_WARNING, "unit at fed90000, segment 0, can't pass through and refuses these "
                          "functions until they are connected: 00:14.0", "") == 1);
    assert(TestCountLines(OSSYSLOGLEVEL_ERROR, "", "") == 0);

    DMAIOMMUBootUnitsStart();
    __RunStartThread();
    assert(TestResolveOnBus0(0, 0xA0) == OS_EOK && TestCountDecisions() == 1);
    assert(VTDModelTranslate(0xA0, 0x7C000010ULL, VTDModelRead, &physical) != VTD_MODEL_TRANSLATED);
    TestEnd();
}

// A table without reserved memory gives the unit no list.
static void
TestPassedNothing(void)
{
    TestBegin();
    TestTableOneUnit();
    ArchIommuDiscover();
    assert(g_units[0].Unit->PassThrough.Count == 0 && g_units[0].Unit->DomainIDs[0] == 1U);
    DMAIOMMUBootUnitsStart();
    __RunStartThread();
    assert(TestResolveOnBus0(0, 0xA0) == OS_EOK && TestCountLines(OSSYSLOGLEVEL_WARNING, "", "") == 0);
    TestEnd();
}
#else
// Without the option, the hook lists nothing, also for a function that the
// table names. Its unit is kept back.
static void
TestReservedOptionOff(void)
{
    DMAIOMMUReservedRange_t ranges[2];
    uint32_t                count;

    TestBegin();
    TestTableBegin();
    TestTableUnit(TEST_ALL, 0, 0);
    TestTableReserved(0);
    TestTableDevice(TEST_ENDPOINT, 0x14, 0);
    TestTableEnd();
    TestDiscoverNoneAdded();
    assert(TestCountLines(OSSYSLOGLEVEL_DEBUG, "__LogReservedMemory", "") == 0);
    assert(TestGetReserved(0, 0xA0, false, ranges, 1, &count) == OS_EOK && count == 0);
    assert(TestGetReserved(0, 0xA0, false, ranges, 0, &count) == OS_EOK && count == 0);
    TestEnd();
}
#endif
#else
// Without VALI_X86_IOMMU the hooks never look for a table, also when there is
// one with a unit that firmware left translating.
static void
TestOptionOff(void)
{
    DMAIOMMURoute_t route;

    TestBegin();
    TestTableBegin();
    TestTableUnit(TEST_ALL, 0, 0);
    TestTableDevice(TEST_NAMESPACE, 0x15, 1);
    TestTableEnd();
    g_vtdModel.Registers[TEST_GSTS / 4U] = TEST_TES;
    ArchIommuDiscover();
    assert(g_findCalls == 0 && g_bootUnitCount == 0 && g_lineCount == 0);
    TestExpectDirect(0);
    TestExpectDirect(7);
    TestExpectAcpiDevice(OS_EOK);
    assert(TestResolve(0, 0x08, 0, 1, 0x08, 0, &route) == OS_ENOTSUPPORTED);
    TestEnd();
}
#endif

// Missing arguments of the hooks, and the hook that x86 never supports.
static void
TestHookArguments(void)
{
    OSDmaRequester_t     requester = { .Kind = DMA_REQUESTER_PCI, .PathLength = 1 };
    OSFirmwareDmaRoute_t answer;
    DMAIOMMURoute_t      route;

    TestBegin();
    assert(ArchAcpiGetPciSegmentDma(0, NULL) == OS_EINVALPARAMS);
    assert(ArchIommuResolvePci(NULL, &route) == OS_EINVALPARAMS);
    assert(ArchIommuResolvePci(&requester, NULL) == OS_EINVALPARAMS);
    assert(ArchIommuResolveAcpiDevice(NULL, &answer) == OS_EINVALPARAMS);
    assert(ArchIommuResolveAcpiDevice("\\_SB_.UAR0", NULL) == OS_EINVALPARAMS);
    assert(ArchIommuResolveDeviceTree(1, NULL) == OS_EINVALPARAMS);
    assert(ArchIommuResolveDeviceTree(1, &route) == OS_ENOTSUPPORTED);
    TestEnd();
}

// The hook refuses missing arguments. Without a decoded table no requester has
// memory that firmware keeps in use, in all three builds.
static void
TestReservedMemoryHook(void)
{
    OSDmaRequester_t        requester = { .Kind = DMA_REQUESTER_PCI, .PathLength = 1 };
    DMAIOMMUReservedRange_t ranges[DMA_IOMMU_MAX_FIRMWARE_RANGES];
    uint32_t                count = 77;

    TestBegin();
    assert(ArchIommuGetReservedMemory(NULL, ranges, DMA_IOMMU_MAX_FIRMWARE_RANGES, &count) == OS_EINVALPARAMS);
    assert(ArchIommuGetReservedMemory(&requester, NULL, DMA_IOMMU_MAX_FIRMWARE_RANGES, &count) == OS_EINVALPARAMS);
    assert(ArchIommuGetReservedMemory(&requester, ranges, DMA_IOMMU_MAX_FIRMWARE_RANGES, NULL) == OS_EINVALPARAMS);
    assert(count == 77);
    assert(ArchIommuGetReservedMemory(&requester, ranges, DMA_IOMMU_MAX_FIRMWARE_RANGES, &count) == OS_EOK);
    assert(count == 0);
    TestEnd();
}

int
main(void)
{
    TestHookArguments();
    TestReservedMemoryHook();
#if defined(VALI_X86_IOMMU)
    TestArguments();
    TestWithoutUnits();
    TestOneUnit();
    TestDescription();
    TestLowestLimit();
    TestStartRules();
    TestReservedElsewhere();
    TestKeptBack();
    TestSegments();
    TestReport();
    TestReportRegisters();
    TestReportUnreadable();
    TestReportMemory();
    TestReportNeeded();
    TestBadSegmentFirst();
    TestListFull();
    TestResolveFunctions();
    TestStopUnit();
    TestFailedStart();
    TestNamespaceDevices();
#if defined(VALI_X86_IOMMU_RESERVED_MEMORY)
    TestReservedAccepted();
    TestReservedRefused();
    TestReservedSegments();
    TestPassedFunctions();
    TestPassedLimit();
    TestPassedWithoutAbility();
    TestPassedNothing();
    puts("x86 IOMMU units: all cases passed with VALI_X86_IOMMU_RESERVED_MEMORY");
#else
    TestReservedOptionOff();
    puts("x86 IOMMU units: all cases passed with VALI_X86_IOMMU");
#endif
#else
    TestOptionOff();
    puts("x86 IOMMU units: all cases passed without VALI_X86_IOMMU");
#endif
    return 0;
}
