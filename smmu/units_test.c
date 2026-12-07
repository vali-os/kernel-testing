/**
 * Copyright, Philip Meulengracht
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
 */

// Compiles the production kernel/arch/aarch64/smmu/units.c and iommu.c and
// checks how SMMU units are chosen, started and polled in normal boots. Each
// case builds a decoded IORT by hand. Fakes stand in for the IORT catalogue,
// IORT decoding and lookup, the SMMUv3 unit calls, the unit address limit,
// the shared start state, the fault worker start and ThreadCreate, so the
// cases control every input and see every call.
#include <os/osdefs.h>
#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

// Keep the kernel log out and count the lines instead.
#define _DEBUG_H_
static unsigned int g_errors;
static unsigned int g_warnings;
static char         g_lastLine[256];

static void __Log(unsigned int* counter, const char* format, ...) __attribute__((format(printf, 2, 3)));
static void __Log(unsigned int* counter, const char* format, ...)
{
    va_list arguments;

    va_start(arguments, format);
    assert(vsnprintf(g_lastLine, sizeof(g_lastLine), format, arguments) > 0);
    va_end(arguments);
    // Error and warning lines must start with the function name.
    assert(strncmp(g_lastLine, "ArmSMMUUnitsDiscover:", 21) == 0 ||
           strncmp(g_lastLine, "ArmSMMUUnitsStart:", 18) == 0 ||
           strncmp(g_lastLine, "ArmSMMUUnitsResolvePci:", 23) == 0 ||
           strncmp(g_lastLine, "ArmSMMUUnitsGetTranslatedPciLimit:", 34) == 0 ||
           strncmp(g_lastLine, "ArchIommuResolvePci:", 20) == 0 ||
           strncmp(g_lastLine, "ArchIommuGetPciWindows:", 23) == 0 ||
           strncmp(g_lastLine, "ArchIommuDiscover:", 18) == 0 ||
           strncmp(g_lastLine, "ArchIommuStart:", 15) == 0 ||
           strncmp(g_lastLine, "ArchIommuPollUnit:", 18) == 0 ||
           strncmp(g_lastLine, "ArmSMMUUnitsPoll:", 17) == 0 ||
           strncmp(g_lastLine, "__StartUnits:", 13) == 0 ||
           strncmp(g_lastLine, "__ProbeUnit:", 12) == 0);
    (*counter)++;
}

#define ERROR(...)   __Log(&g_errors, __VA_ARGS__)
#define WARNING(...) __Log(&g_warnings, __VA_ARGS__)
#define DEBUG(...)   ((void)0)
#define TRACE(...)   ((void)0)

// iommu.c creates the start thread. Keep the threading header out and give
// it the three names it uses.
#define __THREADING_H__
typedef void (*ThreadEntry_t)(void*);
#define THREADING_KERNELMODE 0x00000000U
oserr_t ThreadCreate(const char* name, ThreadEntry_t entry, void* arguments, unsigned int flags,
                     uuid_t memorySpaceHandle, size_t kernelMaxStackSize, size_t userMaxStackSize,
                     uuid_t* handle);

#define VALI_ARM64_SMMU
#ifndef ARM_SMMU_UNITS_SOURCE
#define ARM_SMMU_UNITS_SOURCE "../../kernel/arch/aarch64/smmu/units.c"
#endif
#ifndef ARM_SMMU_IOMMU_SOURCE
#define ARM_SMMU_IOMMU_SOURCE "../../kernel/arch/aarch64/smmu/iommu.c"
#endif
#include ARM_SMMU_UNITS_SOURCE
#include ARM_SMMU_IOMMU_SOURCE

// The decoded IORT that the fake ArmSMMUDiscoverIort hands out.
static ArmSMMUDiscovery_t g_table;
static char               g_namedPath[] = "\\_SB.ETH0";
static int                g_catalogueAnchor;
static oserr_t            g_catalogueStatus;
static oserr_t            g_decodeStatus;
static int                g_decodeCalls;

// What the fake SMMUv3UnitCreate sees and returns.
#define MAX_CREATES ((int)ARM_SMMU_MAX_UNITS)

static int          g_createCalls;
static uint64_t     g_createdBases[MAX_CREATES];
static uint64_t     g_failingBase;
static SMMUv3Unit_t* g_fakeUnits[MAX_CREATES];

oserr_t
ArmIortGetCatalogue(
    _Out_ const ArmIortCatalogue_t** catalogueOut)
{
    if (g_catalogueStatus == OS_EOK) {
        *catalogueOut = (const ArmIortCatalogue_t*)&g_catalogueAnchor;
    }
    return g_catalogueStatus;
}

oserr_t
ArmSMMUDiscoverIort(
    _In_    const ArmIortCatalogue_t* catalogue,
    _InOut_ ArmSMMUDiscovery_t**      discoveryOut)
{
    assert(catalogue == (const ArmIortCatalogue_t*)&g_catalogueAnchor);
    assert(discoveryOut != NULL && *discoveryOut == NULL);
    g_decodeCalls++;
    if (g_decodeStatus != OS_EOK) {
        return g_decodeStatus;
    }
    *discoveryOut = &g_table;
    return OS_EOK;
}

oserr_t
SMMUv3UnitCreate(
    _In_    const ArmSMMUDescription_t* description,
    _InOut_ SMMUv3Unit_t**              unitOut)
{
    assert(description != NULL && unitOut != NULL && *unitOut == NULL);
    assert(description->Kind == ArmSMMUv3);
    assert(g_createCalls < MAX_CREATES);
    g_createdBases[g_createCalls] = description->RegisterBase;
    if (description->RegisterBase == g_failingBase) {
        g_createCalls++;
        return OS_ENOTSUPPORTED;
    }

    *unitOut = (SMMUv3Unit_t*)&g_fakeUnits[g_createCalls];
    g_createCalls++;
    return OS_EOK;
}

// What the fake SMMUv3UnitStart sees and returns.
static int           g_startCalls;
static SMMUv3Unit_t* g_startedUnits[MAX_CREATES];
static SMMUv3Unit_t* g_failingStart;
static bool          g_failEveryStart;

oserr_t
SMMUv3UnitStart(
    _In_ SMMUv3Unit_t* unit)
{
    assert(unit != NULL);
    assert(g_startCalls < MAX_CREATES);
    g_startedUnits[g_startCalls++] = unit;
    return unit == g_failingStart || g_failEveryStart ? OS_ETIMEOUT : OS_EOK;
}

// The shared start state and the start thread. The fake thread is not run
// at once. A case runs the captured entry when it wants the thread to run.
static int           g_beginCalls;
static oserr_t       g_beginResult;
static int           g_finishCalls;
static oserr_t       g_finishResult;
static int           g_waitCalls;
static int           g_threadCalls;
static oserr_t       g_threadResult;
static ThreadEntry_t g_threadEntry;
static bool          g_threadRunning;

oserr_t
DMAIOMMUStartBegin(void)
{
    // Start must begin before the thread that finishes it exists.
    assert(g_threadCalls == 0);
    g_beginCalls++;
    return g_beginResult;
}

oserr_t
DMAIOMMUStartFinish(void)
{
    // On the start thread, Finish comes after every pending unit was handled.
    if (g_threadRunning) {
        assert(!ArmSMMUUnitsPending());
    }
    g_finishCalls++;
    return g_finishResult;
}

oserr_t
DMAIOMMUStartWait(void)
{
    g_waitCalls++;
    return OS_ETIMEOUT;
}

// The fault worker start. The start thread calls it after Finish, and only
// when a unit started.
static int     g_workerCalls;
static oserr_t g_workerResult;

oserr_t
DMAIOMMUFaultWorkerStart(void)
{
    assert(g_threadRunning && g_finishCalls == 1);
    assert(ArmSMMUUnitsAnyStarted());
    g_workerCalls++;
    return g_workerResult;
}

// What the fake SMMUv3UnitPoll sees and returns. It writes g_pollWrites
// records for hardware ID 0x50, 0x51 and so on.
static int           g_pollCalls;
static SMMUv3Unit_t* g_polledUnit;
static uint32_t      g_polledCapacity;
static oserr_t       g_pollStatus;
static uint32_t      g_pollWrites;

oserr_t
SMMUv3UnitPoll(
    _In_  SMMUv3Unit_t*    unit,
    _Out_ DMAIOMMUFault_t* faults,
    _In_  uint32_t         capacity,
    _Out_ uint32_t*        countOut)
{
    assert(unit != NULL && faults != NULL && countOut != NULL);
    assert(g_pollWrites <= capacity);
    g_pollCalls++;
    g_polledUnit = unit;
    g_polledCapacity = capacity;
    for (uint32_t i = 0; i < g_pollWrites; i++) {
        faults[i] = (DMAIOMMUFault_t) { .Kind = DMAIOMMUFaultNoMapping, .HardwareID = 0x50 + i };
    }
    *countOut = g_pollWrites;
    return g_pollStatus;
}

oserr_t
ThreadCreate(
    _In_ const char*   name,
    _In_ ThreadEntry_t entry,
    _In_ void*         arguments,
    _In_ unsigned int  flags,
    _In_ uuid_t        memorySpaceHandle,
    _In_ size_t        kernelMaxStackSize,
    _In_ size_t        userMaxStackSize,
    _In_ uuid_t*       handle)
{
    assert(strcmp(name, "iommu-start") == 0);
    assert(entry != NULL && arguments == NULL && handle != NULL);
    assert(flags == THREADING_KERNELMODE && memorySpaceHandle == UUID_INVALID);
    assert(kernelMaxStackSize == 0 && userMaxStackSize == 0);
    assert(g_beginCalls == 1);
    g_threadCalls++;
    if (g_threadResult != OS_EOK) {
        return g_threadResult;
    }
    g_threadEntry = entry;
    *handle = 42;
    return OS_EOK;
}

// The IORT lookup. It is decoding code with its own tests, so here it only
// hands out the route that a case sets up.
static oserr_t              g_lookupStatus;
static ArmSMMUDeviceRoute_t g_lookupRoute;
static uint32_t             g_lookupSegment;
static uint16_t             g_lookupRequester;

oserr_t
ArmSMMUResolvePci(
    _In_  const ArmSMMUDiscovery_t* discovery,
    _In_  uint32_t                  segment,
    _In_  uint16_t                  requesterId,
    _Out_ ArmSMMUDeviceRoute_t*     routeOut)
{
    assert(discovery == &g_table && routeOut != NULL);
    g_lookupSegment = segment;
    g_lookupRequester = requesterId;
    if (g_lookupStatus != OS_EOK) {
        return g_lookupStatus;
    }
    *routeOut = g_lookupRoute;
    return OS_EOK;
}

// Each fake SMMUv3 unit has one generic backend unit with its own limit.
static int            g_backendAnchors[MAX_CREATES];
static uint64_t       g_unitLimit;
static oserr_t        g_unitLimitStatus;

DMAIOMMUUnit_t*
SMMUv3UnitGetBackend(
    _In_ SMMUv3Unit_t* unit)
{
    ptrdiff_t index = (SMMUv3Unit_t**)unit - g_fakeUnits;

    assert(index >= 0 && index < MAX_CREATES);
    return (DMAIOMMUUnit_t*)&g_backendAnchors[index];
}

oserr_t
DMAIOMMUUnitGetAddressLimit(
    _In_  DMAIOMMUUnit_t* unit,
    _Out_ uint64_t*       limitOut)
{
    assert(unit != NULL && limitOut != NULL);
    if (g_unitLimitStatus != OS_EOK) {
        return g_unitLimitStatus;
    }
    *limitOut = g_unitLimit;
    return OS_EOK;
}

// The ACPI root window lookup, which only hands out what a case sets up.
static int     g_windowCalls;
static oserr_t g_windowStatus;

oserr_t
AcpiPciGetMemoryWindows(
    _In_  uint32_t                 segment,
    _In_  uint8_t                  bus,
    _Out_ struct PciAddressWindow* windows,
    _In_  uint32_t                 capacity,
    _Out_ uint32_t*                countOut)
{
    assert(segment == 1 && bus == 0x20 && capacity == 4);
    g_windowCalls++;
    if (g_windowStatus != OS_EOK) {
        return g_windowStatus;
    }
    windows[0] = (struct PciAddressWindow) { .Space = PciAddressMemory32, .BusBase = 0x10000000, .Length = 0x1000 };
    *countOut = 1;
    return OS_EOK;
}

static void
__Reset(void)
{
    g_discovery = NULL;
    memset(g_units, 0, sizeof(g_units));
    memset(&g_table, 0, sizeof(g_table));
    memset(g_createdBases, 0, sizeof(g_createdBases));
    g_catalogueStatus = OS_EOK;
    g_decodeStatus = OS_EOK;
    g_decodeCalls = 0;
    g_createCalls = 0;
    g_failingBase = 0;
    g_startCalls = 0;
    memset(g_startedUnits, 0, sizeof(g_startedUnits));
    g_failingStart = NULL;
    g_failEveryStart = false;
    g_beginCalls = 0;
    g_beginResult = OS_EOK;
    g_finishCalls = 0;
    g_finishResult = OS_EOK;
    g_waitCalls = 0;
    g_workerCalls = 0;
    g_workerResult = OS_EOK;
    g_pollCalls = 0;
    g_polledUnit = NULL;
    g_polledCapacity = 0;
    g_pollStatus = OS_EOK;
    g_pollWrites = 0;
    g_threadCalls = 0;
    g_threadResult = OS_EOK;
    g_threadEntry = NULL;
    g_threadRunning = false;
    g_lookupStatus = OS_EOK;
    memset(&g_lookupRoute, 0, sizeof(g_lookupRoute));
    g_lookupSegment = UINT32_MAX;
    g_lookupRequester = 0;
    g_unitLimit = UINT64_MAX;
    g_unitLimitStatus = OS_EOK;
    g_windowCalls = 0;
    g_windowStatus = OS_EOK;
    g_errors = 0;
    g_warnings = 0;
    g_lastLine[0] = '\0';
}

// Adds a unit to the decoded IORT and returns its discovery index.
static uint32_t
__AddUnit(
    _In_ enum ArmSMMUKind kind,
    _In_ uint64_t         registerBase)
{
    ArmSMMUDescription_t* unit = &g_table.Units[g_table.UnitCount];

    unit->Kind = kind;
    unit->RegisterBase = registerBase;
    unit->RegisterLength = 0x20000;
    return g_table.UnitCount++;
}

// Adds a PCI root (no device path) or a named component with one ID range
// per entry in unitIndices. UINT32_MAX stands for a range to an ITS group or
// to an SMMU that discovery could not use.
static void
__AddSource(
    _In_ bool            named,
    _In_ uint32_t        rangeCount,
    _In_ const uint32_t* unitIndices)
{
    ArmSMMUSource_t* source = &g_table.Sources[g_table.SourceCount++];

    source->AcpiPath = named ? g_namedPath : NULL;
    source->FirstRange = g_table.RangeCount;
    source->RangeCount = rangeCount;
    source->Status = OS_EOK;
    for (uint32_t i = 0; i < rangeCount; i++) {
        ArmSMMURouteRange_t* range = &g_table.Ranges[g_table.RangeCount++];

        range->InputFirst = i * 0x100U;
        range->InputLast = i * 0x100U + 0xFFU;
        range->OutputFirst = i * 0x100U;
        range->UnitIndex = unitIndices[i];
        range->Status = unitIndices[i] == UINT32_MAX ? OS_ENOENT : OS_EOK;
    }
}

static void
__AddHeldIds(
    _In_ uint32_t unitIndex)
{
    ArmSMMUFirmwareHeldIds_t* ids = &g_table.HeldIds[g_table.HeldIdCount++];

    ids->UnitIndex = unitIndex;
    ids->First = 0x40;
    ids->Last = 0x47;
}

static void
__ExpectSkipped(
    _In_ const char* reason)
{
    assert(g_warnings == 1);
    assert(strstr(g_lastLine, reason) != NULL);
}

// A machine without an IORT has no SMMU. That is normal, so nothing is logged.
static void
TestNoIort(void)
{
    __Reset();
    g_catalogueStatus = OS_ENOENT;
    assert(ArmSMMUUnitsDiscover() == OS_ENOENT);
    assert(g_decodeCalls == 0 && g_errors == 0 && g_warnings == 0);
    assert(!ArmSMMUUnitsPending());
}

// A broken catalogue or a failed decode is an error, and no unit is pending.
static void
TestDiscoveryFailures(void)
{
    __Reset();
    g_catalogueStatus = OS_EINVALPARAMS;
    assert(ArmSMMUUnitsDiscover() == OS_EINVALPARAMS);
    assert(g_decodeCalls == 0 && g_errors == 1);
    assert(!ArmSMMUUnitsPending());

    __Reset();
    __AddUnit(ArmSMMUv3, 0x9050000);
    g_decodeStatus = OS_EOOM;
    assert(ArmSMMUUnitsDiscover() == OS_EOOM);
    assert(g_decodeCalls == 1 && g_errors == 1 && g_createCalls == 0);
    assert(!ArmSMMUUnitsPending());
}

// The QEMU case of B1: one SMMUv3 unit that only a PCI root uses. Ranges to an
// ITS group on the same root do not count against the unit.
static void
TestPciOnlyUnitIsProbed(void)
{
    uint32_t unit;
    uint32_t ranges[2];

    __Reset();
    unit = __AddUnit(ArmSMMUv3, 0x9050000);
    ranges[0] = unit;
    ranges[1] = UINT32_MAX;
    __AddSource(false, 2, ranges);

    assert(ArmSMMUUnitsDiscover() == OS_EOK);
    assert(g_createCalls == 1 && g_createdBases[0] == 0x9050000);
    assert(g_warnings == 0 && g_errors == 0);
    assert(g_units[unit].State == __ARM_SMMU_BOOT_UNIT_PENDING);
    assert(g_units[unit].Unit == (SMMUv3Unit_t*)&g_fakeUnits[0]);
    assert(ArmSMMUUnitsPending());
}

// A named component behind the unit keeps the unit as firmware set it up,
// even when a PCI root uses it as well.
static void
TestNamedComponentKeepsUnitOff(void)
{
    uint32_t unit;

    __Reset();
    unit = __AddUnit(ArmSMMUv3, 0x9050000);
    __AddSource(false, 1, &unit);
    __AddSource(true, 1, &unit);

    assert(ArmSMMUUnitsDiscover() == OS_EOK);
    assert(g_createCalls == 0);
    __ExpectSkipped("not a PCI root");
    assert(!ArmSMMUUnitsPending());
}

static void
TestMmu500IsNotStarted(void)
{
    uint32_t unit;

    __Reset();
    unit = __AddUnit(ArmSMMU500, 0x9050000);
    __AddSource(false, 1, &unit);

    assert(ArmSMMUUnitsDiscover() == OS_EOK);
    assert(g_createCalls == 0);
    __ExpectSkipped("only SMMUv3");
    assert(!ArmSMMUUnitsPending());
}

static void
TestFirmwareHeldIdsKeepUnitOff(void)
{
    uint32_t unit;

    __Reset();
    unit = __AddUnit(ArmSMMUv3, 0x9050000);
    __AddSource(false, 1, &unit);
    __AddHeldIds(unit);

    assert(ArmSMMUUnitsDiscover() == OS_EOK);
    assert(g_createCalls == 0);
    __ExpectSkipped("RMR");
    assert(!ArmSMMUUnitsPending());
}

static void
TestUnusedUnitIsNotStarted(void)
{
    __Reset();
    __AddUnit(ArmSMMUv3, 0x9050000);

    assert(ArmSMMUUnitsDiscover() == OS_EOK);
    assert(g_createCalls == 0);
    __ExpectSkipped("no PCI root uses it");
    assert(!ArmSMMUUnitsPending());
}

static void
TestFailedProbeIsNotPending(void)
{
    uint32_t unit;

    __Reset();
    unit = __AddUnit(ArmSMMUv3, 0x9050000);
    __AddSource(false, 1, &unit);
    g_failingBase = 0x9050000;

    assert(ArmSMMUUnitsDiscover() == OS_EOK);
    assert(g_createCalls == 1);
    __ExpectSkipped("probing failed");
    assert(g_units[unit].State == __ARM_SMMU_BOOT_UNIT_SKIPPED);
    assert(!ArmSMMUUnitsPending());
}

// Each unit is judged on its own ranges and its own held IDs. A named
// component, held IDs or a failed probe on one unit leave the others alone.
static void
TestUnitsAreJudgedSeparately(void)
{
    uint32_t good;
    uint32_t named;
    uint32_t held;
    uint32_t failing;
    uint32_t pciRanges[4];

    __Reset();
    good = __AddUnit(ArmSMMUv3, 0x9050000);
    named = __AddUnit(ArmSMMUv3, 0x9070000);
    held = __AddUnit(ArmSMMUv3, 0x9090000);
    failing = __AddUnit(ArmSMMUv3, 0x90B0000);
    pciRanges[0] = good;
    pciRanges[1] = named;
    pciRanges[2] = held;
    pciRanges[3] = failing;
    __AddSource(false, 4, pciRanges);
    __AddSource(true, 1, &named);
    __AddHeldIds(held);
    g_failingBase = 0x90B0000;

    assert(ArmSMMUUnitsDiscover() == OS_EOK);
    assert(g_createCalls == 2);
    assert(g_createdBases[0] == 0x9050000 && g_createdBases[1] == 0x90B0000);
    assert(g_warnings == 3 && g_errors == 0);
    assert(g_units[good].State == __ARM_SMMU_BOOT_UNIT_PENDING);
    assert(g_units[named].State == __ARM_SMMU_BOOT_UNIT_SKIPPED);
    assert(g_units[held].State == __ARM_SMMU_BOOT_UNIT_SKIPPED);
    assert(g_units[failing].State == __ARM_SMMU_BOOT_UNIT_SKIPPED);
    assert(ArmSMMUUnitsPending());
}

// Discovery runs once. A second call is refused and probes nothing again.
static void
TestSecondDiscoveryIsRefused(void)
{
    uint32_t unit;

    __Reset();
    unit = __AddUnit(ArmSMMUv3, 0x9050000);
    __AddSource(false, 1, &unit);

    assert(ArmSMMUUnitsDiscover() == OS_EOK);
    assert(ArmSMMUUnitsDiscover() == OS_EBUSY);
    assert(g_decodeCalls == 1 && g_createCalls == 1 && g_errors == 1);
    assert(ArmSMMUUnitsPending());
}

// Runs the captured iommu-start thread to its end.
static void
__RunStartThread(void)
{
    assert(g_threadEntry != NULL);
    g_threadRunning = true;
    g_threadEntry(NULL);
    g_threadRunning = false;
}

// Builds the B1 machine with two units that only PCI roots use and discovers
// them, so both are pending.
static void
__DiscoverTwoUnits(
    _Out_ uint32_t* firstOut,
    _Out_ uint32_t* secondOut)
{
    uint32_t ranges[2];

    __Reset();
    ranges[0] = __AddUnit(ArmSMMUv3, 0x9050000);
    ranges[1] = __AddUnit(ArmSMMUv3, 0x9070000);
    __AddSource(false, 2, ranges);
    assert(ArmSMMUUnitsDiscover() == OS_EOK);
    assert(g_createCalls == 2 && ArmSMMUUnitsPending());
    *firstOut = ranges[0];
    *secondOut = ranges[1];
}

// Start runs SMMUv3UnitStart on pending units only, and records each result.
// A unit that fails to start is logged and stays failed.
static void
TestStartRecordsEachUnit(void)
{
    uint32_t skipped;
    uint32_t good;
    uint32_t failing;
    uint32_t ranges[2];

    __Reset();
    skipped = __AddUnit(ArmSMMU500, 0x9030000);
    good = __AddUnit(ArmSMMUv3, 0x9050000);
    failing = __AddUnit(ArmSMMUv3, 0x9070000);
    ranges[0] = good;
    ranges[1] = failing;
    __AddSource(false, 1, &skipped);
    __AddSource(false, 2, ranges);
    assert(ArmSMMUUnitsDiscover() == OS_EOK);
    assert(g_warnings == 1 && g_createCalls == 2);
    g_failingStart = g_units[failing].Unit;

    ArmSMMUUnitsStart();
    assert(g_startCalls == 2);
    assert(g_startedUnits[0] == g_units[good].Unit);
    assert(g_startedUnits[1] == g_units[failing].Unit);
    assert(g_units[skipped].State == __ARM_SMMU_BOOT_UNIT_SKIPPED);
    assert(g_units[good].State == __ARM_SMMU_BOOT_UNIT_STARTED);
    assert(g_units[failing].State == __ARM_SMMU_BOOT_UNIT_START_FAILED);
    assert(g_errors == 1 && strstr(g_lastLine, "9070000") != NULL);
    assert(!ArmSMMUUnitsPending());

    // A unit is started once. A second pass finds nothing to start.
    ArmSMMUUnitsStart();
    assert(g_startCalls == 2);
}

// Before discovery, or after a failed discovery, start does nothing.
static void
TestStartWithoutDiscovery(void)
{
    __Reset();
    ArmSMMUUnitsStart();
    assert(g_startCalls == 0 && g_errors == 0);
}

// With nothing pending, the hook neither begins start nor creates a thread,
// so waiters return at once.
static void
TestHookWithoutPendingUnits(void)
{
    __Reset();
    __AddUnit(ArmSMMU500, 0x9050000);
    ArchIommuDiscover();
    assert(g_warnings == 1);

    ArchIommuStart();
    assert(g_beginCalls == 0 && g_threadCalls == 0 && g_finishCalls == 0);
    assert(g_errors == 0);
}

// The normal path: begin, create the thread, and let the thread start the
// units and finish. Nothing is started before the thread runs.
static void
TestHookStartsUnitsInThread(void)
{
    uint32_t first;
    uint32_t second;

    __DiscoverTwoUnits(&first, &second);
    ArchIommuStart();
    assert(g_beginCalls == 1 && g_threadCalls == 1);
    assert(g_startCalls == 0 && g_finishCalls == 0);
    assert(ArmSMMUUnitsPending());

    __RunStartThread();
    assert(g_startCalls == 2 && g_finishCalls == 1);
    assert(g_units[first].State == __ARM_SMMU_BOOT_UNIT_STARTED);
    assert(g_units[second].State == __ARM_SMMU_BOOT_UNIT_STARTED);
    assert(g_workerCalls == 1);
    assert(g_errors == 0);

    // The wait goes to the shared start state.
    assert(ArchIommuWaitStarted() == OS_ETIMEOUT);
    assert(g_waitCalls == 1);
}

// If start cannot begin, no thread is created, nothing is finished and the
// units stay unstarted.
static void
TestHookWhenBeginFails(void)
{
    uint32_t first;
    uint32_t second;

    __DiscoverTwoUnits(&first, &second);
    g_beginResult = OS_ENOTSUPPORTED;
    ArchIommuStart();
    assert(g_beginCalls == 1 && g_threadCalls == 0 && g_finishCalls == 0);
    assert(g_errors == 1 && strstr(g_lastLine, "ArchIommuStart") != NULL);
    assert(g_startCalls == 0);
}

// If the thread cannot be created, the hook finishes start itself, so no
// caller waits for the whole deadline. The units stay unstarted.
static void
TestHookWhenThreadFails(void)
{
    uint32_t first;
    uint32_t second;

    __DiscoverTwoUnits(&first, &second);
    g_threadResult = OS_EOOM;
    ArchIommuStart();
    assert(g_beginCalls == 1 && g_threadCalls == 1 && g_finishCalls == 1);
    assert(g_errors == 1 && strstr(g_lastLine, "iommu-start thread failed") != NULL);
    assert(g_startCalls == 0 && g_workerCalls == 0);
    assert(g_units[first].State == __ARM_SMMU_BOOT_UNIT_PENDING);
    assert(g_units[second].State == __ARM_SMMU_BOOT_UNIT_PENDING);

    // A failed Finish on that path is logged as well.
    __DiscoverTwoUnits(&first, &second);
    g_threadResult = OS_EOOM;
    g_finishResult = OS_EUNKNOWN;
    ArchIommuStart();
    assert(g_finishCalls == 1 && g_errors == 2);
    assert(strstr(g_lastLine, "ArchIommuStart: recording") != NULL);
}

// A failed Finish on the start thread is logged. The units are still started.
static void
TestThreadWhenFinishFails(void)
{
    uint32_t first;
    uint32_t second;

    __DiscoverTwoUnits(&first, &second);
    g_finishResult = OS_EUNKNOWN;
    ArchIommuStart();
    __RunStartThread();
    assert(g_startCalls == 2 && g_finishCalls == 1);
    assert(g_errors == 1 && strstr(g_lastLine, "__StartUnits") != NULL);
    assert(g_units[first].State == __ARM_SMMU_BOOT_UNIT_STARTED);
    assert(g_workerCalls == 1);
}

// The fault worker is only started when at least one unit started. A worker
// that cannot be started is logged, and the units stay started.
static void
TestThreadStartsFaultWorker(void)
{
    uint32_t first;
    uint32_t second;

    // One unit fails to start, the other starts. The worker is needed.
    __DiscoverTwoUnits(&first, &second);
    g_failingStart = g_units[first].Unit;
    ArchIommuStart();
    __RunStartThread();
    assert(g_units[first].State == __ARM_SMMU_BOOT_UNIT_START_FAILED);
    assert(g_units[second].State == __ARM_SMMU_BOOT_UNIT_STARTED);
    assert(g_workerCalls == 1 && g_errors == 1);

    // No unit started, so nothing can be polled and no worker is started.
    __DiscoverTwoUnits(&first, &second);
    g_failEveryStart = true;
    ArchIommuStart();
    __RunStartThread();
    assert(g_startCalls == 2 && g_finishCalls == 1 && g_errors == 2);
    assert(!ArmSMMUUnitsAnyStarted());
    assert(g_workerCalls == 0);

    // A failed worker start is logged after the units were started.
    __DiscoverTwoUnits(&first, &second);
    g_workerResult = OS_EOOM;
    ArchIommuStart();
    __RunStartThread();
    assert(g_workerCalls == 1 && g_finishCalls == 1);
    assert(g_errors == 1 && strstr(g_lastLine, "__StartUnits: starting the IOMMU fault worker failed") != NULL);
    assert(g_units[first].State == __ARM_SMMU_BOOT_UNIT_STARTED);
    assert(g_units[second].State == __ARM_SMMU_BOOT_UNIT_STARTED);
}

// The answer of ArmSMMUUnitsAnyStarted follows the recorded unit states.
static void
TestAnyStarted(void)
{
    uint32_t first;
    uint32_t second;

    __Reset();
    assert(!ArmSMMUUnitsAnyStarted());

    __DiscoverTwoUnits(&first, &second);
    assert(!ArmSMMUUnitsAnyStarted());
    atomic_store(&g_units[first].State, __ARM_SMMU_BOOT_UNIT_START_FAILED);
    assert(!ArmSMMUUnitsAnyStarted());
    atomic_store(&g_units[second].State, __ARM_SMMU_BOOT_UNIT_STARTED);
    assert(ArmSMMUUnitsAnyStarted());

    // A record past the decoded unit count is never read.
    atomic_store(&g_units[second].State, __ARM_SMMU_BOOT_UNIT_SKIPPED);
    atomic_store(&g_units[g_table.UnitCount].State, __ARM_SMMU_BOOT_UNIT_STARTED);
    assert(!ArmSMMUUnitsAnyStarted());
    atomic_store(&g_units[g_table.UnitCount].State, __ARM_SMMU_BOOT_UNIT_SKIPPED);
}

static const DMAIOMMUUnit_t* const g_noUnit = (DMAIOMMUUnit_t*)0x77;

// Polls index through the hook. A status that has no unit leaves the unit
// output unchanged.
static oserr_t
__Poll(
    _In_  uint32_t         index,
    _Out_ DMAIOMMUFault_t* faults,
    _Out_ uint32_t*        countOut)
{
    DMAIOMMUUnit_t* unit = (DMAIOMMUUnit_t*)g_noUnit;
    oserr_t         status;

    *countOut = 99;
    status = ArchIommuPollUnit(index, &unit, faults, 4, countOut);
    if (status == OS_ENOENT || status == OS_EINVALPARAMS) {
        assert(unit == g_noUnit);
    } else {
        assert(unit == SMMUv3UnitGetBackend(g_units[index].Unit));
    }
    return status;
}

// Only a started unit is polled. Every other index answers OS_ENOENT with
// no records and never reaches SMMUv3UnitPoll, and nothing is logged for it.
static void
TestPollOnlyStartedUnits(void)
{
    DMAIOMMUFault_t faults[4];
    DMAIOMMUUnit_t* unit = NULL;
    uint32_t        count;
    uint32_t        skipped;
    uint32_t        good;
    uint32_t        failing;
    uint32_t        ranges[2];

    // No IORT was decoded.
    __Reset();
    assert(__Poll(0, faults, &count) == OS_ENOENT && count == 0);

    __Reset();
    skipped = __AddUnit(ArmSMMU500, 0x9030000);
    good = __AddUnit(ArmSMMUv3, 0x9050000);
    failing = __AddUnit(ArmSMMUv3, 0x9070000);
    ranges[0] = good;
    ranges[1] = failing;
    __AddSource(false, 1, &skipped);
    __AddSource(false, 2, ranges);
    assert(ArmSMMUUnitsDiscover() == OS_EOK);
    g_warnings = 0;

    // Both units are still pending.
    assert(__Poll(good, faults, &count) == OS_ENOENT && count == 0);
    assert(__Poll(failing, faults, &count) == OS_ENOENT && count == 0);

    g_failingStart = g_units[failing].Unit;
    ArmSMMUUnitsStart();
    g_errors = 0;
    assert(__Poll(skipped, faults, &count) == OS_ENOENT && count == 0);
    assert(__Poll(failing, faults, &count) == OS_ENOENT && count == 0);
    assert(__Poll(DMA_IOMMU_MAX_UNITS, faults, &count) == OS_ENOENT && count == 0);

    // A record past the decoded unit count is never read, even one that
    // looks started.
    g_units[g_table.UnitCount].Unit = (SMMUv3Unit_t*)&g_fakeUnits[g_table.UnitCount];
    atomic_store(&g_units[g_table.UnitCount].State, __ARM_SMMU_BOOT_UNIT_STARTED);
    assert(__Poll(g_table.UnitCount, faults, &count) == OS_ENOENT && count == 0);
    memset(&g_units[g_table.UnitCount], 0, sizeof(g_units[0]));
    assert(__Poll(UINT32_MAX, faults, &count) == OS_ENOENT && count == 0);
    assert(g_pollCalls == 0);
    assert(g_errors == 0 && g_warnings == 0);

    // The started unit is polled with the caller's buffer and capacity.
    g_pollWrites = 2;
    assert(__Poll(good, faults, &count) == OS_EOK && count == 2);
    assert(g_pollCalls == 1 && g_polledUnit == g_units[good].Unit && g_polledCapacity == 4);
    assert(faults[0].HardwareID == 0x50 && faults[1].HardwareID == 0x51);

    // Every status of SMMUv3UnitPoll is passed on, and records written with a
    // failure stay valid.
    g_pollWrites = 1;
    g_pollStatus = OS_ECANCELLED;
    assert(__Poll(good, faults, &count) == OS_ECANCELLED && count == 1);
    g_pollWrites = 0;
    g_pollStatus = OS_EBUSY;
    assert(__Poll(good, faults, &count) == OS_EBUSY && count == 0);
    assert(g_pollCalls == 3 && g_errors == 0);

    // Missing outputs and a zero capacity are refused by both entries, and
    // the unit is not polled.
    count = 99;
    assert(ArmSMMUUnitsPoll(good, NULL, faults, 4, &count) == OS_EINVALPARAMS);
    assert(ArmSMMUUnitsPoll(good, &unit, NULL, 4, &count) == OS_EINVALPARAMS);
    assert(ArmSMMUUnitsPoll(good, &unit, faults, 0, &count) == OS_EINVALPARAMS);
    assert(ArmSMMUUnitsPoll(good, &unit, faults, 4, NULL) == OS_EINVALPARAMS);
    assert(g_errors == 4 && strncmp(g_lastLine, "ArmSMMUUnitsPoll:", 17) == 0);
    assert(ArchIommuPollUnit(good, NULL, faults, 4, &count) == OS_EINVALPARAMS);
    assert(ArchIommuPollUnit(good, &unit, NULL, 4, &count) == OS_EINVALPARAMS);
    assert(ArchIommuPollUnit(good, &unit, faults, 0, &count) == OS_EINVALPARAMS);
    assert(ArchIommuPollUnit(good, &unit, faults, 4, NULL) == OS_EINVALPARAMS);
    assert(g_errors == 8 && strncmp(g_lastLine, "ArchIommuPollUnit:", 18) == 0);
    assert(unit == NULL && count == 99 && g_pollCalls == 3);
}

// Sets up the lookup to return one coherent stream ID on unitIndex.
static void
__Route(
    _In_ uint32_t unitIndex,
    _In_ uint32_t streamId,
    _In_ uint64_t addressLimit)
{
    g_lookupRoute.UnitIndex = unitIndex;
    g_lookupRoute.RequesterCount = 1;
    g_lookupRoute.Requesters[0] = streamId;
    g_lookupRoute.CachePolicy = SHMDeviceCacheCoherent;
    g_lookupRoute.AddressLimit = addressLimit;
}

static const DMAIOMMURoute_t g_untouched = {
    .Unit = (DMAIOMMUUnit_t*)0x1234, .HardwareID = 0xABCD, .AddressLimit = 0x55
};

// Resolves and checks that a refusal leaves the route as it was.
static oserr_t
__Resolve(
    _In_  uint16_t         requesterId,
    _Out_ DMAIOMMURoute_t* routeOut)
{
    oserr_t status;

    *routeOut = g_untouched;
    status = ArchIommuResolvePci(1, requesterId, routeOut);
    if (status != OS_EOK) {
        assert(memcmp(routeOut, &g_untouched, sizeof(*routeOut)) == 0);
    }
    return status;
}

// A function behind a started unit gets the unit's backend, its own stream
// ID and the lower of the root's and the unit's address limits.
static void
TestResolveStartedUnit(void)
{
    DMAIOMMURoute_t route;
    uint32_t        first;
    uint32_t        second;

    __DiscoverTwoUnits(&first, &second);
    ArchIommuStart();
    __RunStartThread();

    // The root's limit is the lower one.
    __Route(second, 0x210, 0xFFFFFFFFFULL);
    g_unitLimit = 0xFFFFFFFFFFFFULL;
    assert(__Resolve(0x0108, &route) == OS_EOK);
    assert(g_lookupSegment == 1 && g_lookupRequester == 0x0108);
    assert(route.Unit == (DMAIOMMUUnit_t*)&g_backendAnchors[1]);
    assert(route.HardwareID == 0x210);
    assert(route.AddressLimit == 0xFFFFFFFFFULL);

    // The unit's limit is the lower one.
    g_unitLimit = 0xFFFFFFFULL;
    assert(__Resolve(0x0108, &route) == OS_EOK);
    assert(route.AddressLimit == 0xFFFFFFFULL);
    assert(g_errors == 0 && g_warnings == 0);
}

// The lookup answers for the firmware route. A missing route stays OS_ENOENT,
// and a refused one keeps its own status.
static void
TestResolvePassesLookupErrors(void)
{
    DMAIOMMURoute_t route;
    uint32_t        first;
    uint32_t        second;

    __DiscoverTwoUnits(&first, &second);
    ArchIommuStart();
    __RunStartThread();

    g_lookupStatus = OS_ENOENT;
    assert(__Resolve(0x0100, &route) == OS_ENOENT);
    g_lookupStatus = OS_ENOTSUPPORTED;
    assert(__Resolve(0x0100, &route) == OS_ENOTSUPPORTED);
}

// The checks that 4B adds on top of the firmware route.
static void
TestResolveRefusals(void)
{
    DMAIOMMURoute_t route;
    uint32_t        first;
    uint32_t        second;

    __DiscoverTwoUnits(&first, &second);
    ArchIommuStart();
    __RunStartThread();

    // Two stream IDs for one function.
    __Route(first, 0x100, UINT64_MAX);
    g_lookupRoute.RequesterCount = 2;
    g_lookupRoute.Requesters[1] = 0x101;
    assert(__Resolve(0x0100, &route) == OS_ENOTSUPPORTED);
    assert(g_warnings == 1 && strstr(g_lastLine, "2 stream IDs") != NULL);

    // A root without coherent DMA.
    __Route(first, 0x100, UINT64_MAX);
    g_lookupRoute.CachePolicy = SHMDeviceCacheNonCoherent;
    assert(__Resolve(0x0100, &route) == OS_ENOTSUPPORTED);
    assert(g_warnings == 2 && strstr(g_lastLine, "coherent") != NULL);

    // A unit index outside the table.
    __Route(5, 0x100, UINT64_MAX);
    assert(__Resolve(0x0100, &route) == OS_ENOTSUPPORTED);
    assert(g_errors == 1);

    // A failed read of the unit limit.
    __Route(first, 0x100, UINT64_MAX);
    g_unitLimitStatus = OS_EINVALPARAMS;
    assert(__Resolve(0x0100, &route) == OS_EINVALPARAMS);
    assert(g_errors == 2);

    // A missing output is refused before anything else.
    g_unitLimitStatus = OS_EOK;
    assert(ArchIommuResolvePci(1, 0x0100, NULL) == OS_EINVALPARAMS);
    assert(ArmSMMUUnitsResolvePci(1, 0x0100, NULL) == OS_EINVALPARAMS);
    assert(g_errors == 4);
}

// Only a started unit gives a route. Pending, skipped and failed units do not.
static void
TestResolveNeedsStartedUnit(void)
{
    DMAIOMMURoute_t route;
    uint32_t        skipped;
    uint32_t        good;
    uint32_t        failing;
    uint32_t        ranges[2];

    __Reset();
    skipped = __AddUnit(ArmSMMU500, 0x9030000);
    good = __AddUnit(ArmSMMUv3, 0x9050000);
    failing = __AddUnit(ArmSMMUv3, 0x9070000);
    ranges[0] = good;
    ranges[1] = failing;
    __AddSource(false, 1, &skipped);
    __AddSource(false, 2, ranges);
    assert(ArmSMMUUnitsDiscover() == OS_EOK);

    // Discovered but not started yet.
    __Route(good, 0x100, UINT64_MAX);
    assert(__Resolve(0x0100, &route) == OS_ENOTSUPPORTED);

    g_failingStart = g_units[failing].Unit;
    ArchIommuStart();
    __RunStartThread();
    assert(__Resolve(0x0100, &route) == OS_EOK);

    __Route(failing, 0x200, UINT64_MAX);
    assert(__Resolve(0x0200, &route) == OS_ENOTSUPPORTED);
    __Route(skipped, 0x300, UINT64_MAX);
    assert(__Resolve(0x0300, &route) == OS_ENOTSUPPORTED);
}

// Without a decoded IORT, no SMMU translates for any function.
static void
TestResolveWithoutIort(void)
{
    DMAIOMMURoute_t route;

    __Reset();
    g_catalogueStatus = OS_ENOENT;
    assert(ArmSMMUUnitsDiscover() == OS_ENOENT);
    g_lookupStatus = OS_EUNKNOWN;
    assert(__Resolve(0x0100, &route) == OS_ENOENT);
    assert(g_lookupSegment == UINT32_MAX);
}

// Builds a PCI root on segment 0 with a range to an ITS group first and one
// to unit, so the query must look past the first range. The root keeps DMA
// coherent and has a 40-bit limit.
static uint32_t
__AddTranslatedRoot(
    _In_ uint32_t unit)
{
    const uint32_t   ranges[2] = { UINT32_MAX, unit };
    ArmSMMUSource_t* source = &g_table.Sources[g_table.SourceCount];

    __AddSource(false, 2, ranges);
    source->CachePolicy = SHMDeviceCacheCoherent;
    source->AddressLimit = 0xFFFFFFFFFFULL;
    return source->FirstRange + 1;
}

static oserr_t
__Translated(
    _In_ uint32_t segment)
{
    uint64_t limit = 0x1234;
    oserr_t  status;

    status = ArmSMMUUnitsGetTranslatedPciLimit(segment, &limit);
    assert(status == OS_EOK ? limit == 0xFFFFFFFFFFULL : limit == 0x1234);
    return status;
}

// A root is translated when one usable mapping leads to a unit that is
// pending or started. The answer is for the whole root, before start.
static void
TestTranslatedRoot(void)
{
    ArmSMMUSource_t* named;
    uint32_t         unit;
    uint32_t         range;
    uint32_t         its = UINT32_MAX;

    __Reset();
    assert(__Translated(0) == OS_ENOENT);
    assert(ArmSMMUUnitsGetTranslatedPciLimit(0, NULL) == OS_EINVALPARAMS);
    assert(g_errors == 1);

    __Reset();
    unit = __AddUnit(ArmSMMUv3, 0x9050000);
    range = __AddTranslatedRoot(unit);
    // A named component on segment 1 is not a PCI root of that segment.
    named = &g_table.Sources[g_table.SourceCount];
    __AddSource(true, 1, &its);
    named->Segment = 1;
    assert(ArmSMMUUnitsDiscover() == OS_EOK);
    assert(__Translated(0) == OS_EOK);
    assert(__Translated(1) == OS_ENOENT);
    assert(g_warnings == 0 && g_errors == 0);

    // A mapping with an error, or to an index past the unit table, does not count.
    g_table.Ranges[range].Status = OS_ENOTSUPPORTED;
    assert(__Translated(0) == OS_ENOTSUPPORTED);
    g_table.Ranges[range].Status = OS_EOK;
    g_table.Ranges[range].UnitIndex = g_table.UnitCount;
    g_units[g_table.UnitCount].State = __ARM_SMMU_BOOT_UNIT_PENDING;
    assert(__Translated(0) == OS_ENOTSUPPORTED);
    g_units[g_table.UnitCount].State = __ARM_SMMU_BOOT_UNIT_SKIPPED;
    g_table.Ranges[range].UnitIndex = unit;

    // The root itself must have a usable route that keeps DMA coherent.
    g_table.Sources[0].Status = OS_ENOTSUPPORTED;
    assert(__Translated(0) == OS_ENOTSUPPORTED);
    g_table.Sources[0].Status = OS_EOK;
    g_table.Sources[0].CachePolicy = SHMDeviceCacheNonCoherent;
    assert(__Translated(0) == OS_ENOTSUPPORTED);
    g_table.Sources[0].CachePolicy = SHMDeviceCacheCoherent;
    assert(g_warnings == 2 && strstr(g_lastLine, "coherent") != NULL);

    // A started unit still counts. A unit that failed to start does not.
    ArchIommuStart();
    __RunStartThread();
    assert(__Translated(0) == OS_EOK);
    g_units[unit].State = __ARM_SMMU_BOOT_UNIT_START_FAILED;
    assert(__Translated(0) == OS_ENOTSUPPORTED);

    // A segment split over two root nodes is refused.
    g_units[unit].State = __ARM_SMMU_BOOT_UNIT_STARTED;
    __AddTranslatedRoot(unit);
    g_warnings = 0;
    assert(__Translated(0) == OS_ENOTSUPPORTED);
    assert(g_warnings == 1 && strstr(g_lastLine, "more than one PCI root") != NULL);

    // A unit that discovery skipped never makes its root translated.
    __Reset();
    unit = __AddUnit(ArmSMMU500, 0x9030000);
    __AddTranslatedRoot(unit);
    assert(ArmSMMUUnitsDiscover() == OS_EOK);
    assert(__Translated(0) == OS_ENOTSUPPORTED);
}

// The root windows come from the ACPI root list, and errors pass through.
static void
TestPciWindows(void)
{
    struct PciAddressWindow windows[4];
    uint32_t                count = 0;

    __Reset();
    assert(ArchIommuGetPciWindows(1, 0x20, windows, 4, &count) == OS_EOK);
    assert(count == 1 && windows[0].BusBase == 0x10000000 && g_windowCalls == 1);

    g_windowStatus = OS_ENOENT;
    assert(ArchIommuGetPciWindows(1, 0x20, windows, 4, &count) == OS_ENOENT);
    assert(ArchIommuGetPciWindows(1, 0x20, NULL, 4, &count) == OS_EINVALPARAMS);
    assert(ArchIommuGetPciWindows(1, 0x20, windows, 4, NULL) == OS_EINVALPARAMS);
    assert(g_windowCalls == 2 && g_errors == 2);
}

int
main(void)
{
    // Before discovery, nothing is pending.
    __Reset();
    assert(!ArmSMMUUnitsPending());

    TestNoIort();
    TestDiscoveryFailures();
    TestPciOnlyUnitIsProbed();
    TestNamedComponentKeepsUnitOff();
    TestMmu500IsNotStarted();
    TestFirmwareHeldIdsKeepUnitOff();
    TestUnusedUnitIsNotStarted();
    TestFailedProbeIsNotPending();
    TestUnitsAreJudgedSeparately();
    TestSecondDiscoveryIsRefused();
    TestStartRecordsEachUnit();
    TestStartWithoutDiscovery();
    TestHookWithoutPendingUnits();
    TestHookStartsUnitsInThread();
    TestHookWhenBeginFails();
    TestHookWhenThreadFails();
    TestThreadWhenFinishFails();
    TestThreadStartsFaultWorker();
    TestAnyStarted();
    TestPollOnlyStartedUnits();
    TestResolveStartedUnit();
    TestResolvePassesLookupErrors();
    TestResolveRefusals();
    TestResolveNeedsStartedUnit();
    TestResolveWithoutIort();
    TestPciWindows();
    TestTranslatedRoot();
    printf("Arm SMMU unit tests passed\n");
    return 0;
}
