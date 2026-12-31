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

// Compiles the production kernel/arch/aarch64/iommu/smmu/units.c and iommu.c with
// the real shared boot unit list (kernel/memory/dma/iommu/boot-units.c) and
// checks how SMMU units are chosen, added to that list and looked up in
// normal boots. Each case builds a decoded IORT by hand. Fakes stand in for
// the IORT catalogue, IORT decoding and lookup, the SMMUv3 unit calls and the
// unit address limit. The fakes of testing/iommu/boot_units_fakes.inc stand
// in for the shared start state, the fault worker start and ThreadCreate, so
// the cases control every input and see every call. The list itself is
// tested in testing/iommu/boot_units_test.c.
#include <arch/iommu.h>
#include <os/osdefs.h>
#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Keep the kernel log out and count the lines instead.
#define _DEBUG_H_
static unsigned int g_errors;
static unsigned int g_warnings;
static unsigned int g_debugLines;
static char         g_lastLine[256];
static char         g_lastDebug[256];

// Every warning line in order, for the cases that check the order of the
// lines of a named component's check.
#define MAX_LINES 32
static char         g_lines[MAX_LINES][256];
static unsigned int g_lineCount;

static void __Log(unsigned int* counter, char* line, const char* format, ...)
    __attribute__((format(printf, 3, 4)));
static void __Log(unsigned int* counter, char* line, const char* format, ...)
{
    va_list arguments;

    va_start(arguments, format);
    assert(vsnprintf(line, 256, format, arguments) > 0);
    va_end(arguments);
    // Every line must start with the function name, or with "smmu:" for the
    // lines of a named component's check, which the screen shows.
    assert(strncmp(line, "ArmSMMUUnitsDiscover:", 21) == 0 ||
           strncmp(line, "smmu: ", 6) == 0 ||
           strncmp(line, "ArmSMMUUnitsCheckNamedComponent:", 32) == 0 ||
           strncmp(line, "ArmSMMUUnitsGetNamedComponentRoute:", 35) == 0 ||
           strncmp(line, "ArmSMMUUnitsResolveAcpiDevice:", 30) == 0 ||
           strncmp(line, "ArchIommuResolveAcpiDevice:", 27) == 0 ||
           strncmp(line, "ArmSMMUUnitsResolvePci:", 23) == 0 ||
           strncmp(line, "ArmSMMUUnitsGetTranslatedPciLimit:", 34) == 0 ||
           strncmp(line, "ArchIommuResolvePci:", 20) == 0 ||
           strncmp(line, "ArchIommuGetReservedMemory:", 27) == 0 ||
           strncmp(line, "ArchIommuDiscover:", 18) == 0 ||
           strncmp(line, "DMAIOMMUBootUnits", 17) == 0 ||
           strncmp(line, "__StartWaitingUnits:", 20) == 0 ||
           strncmp(line, "__RunWorker:", 12) == 0 ||
           strncmp(line, "__ProbeUnit:", 12) == 0);
    (*counter)++;
    if (counter == &g_warnings && g_lineCount < MAX_LINES) {
        memcpy(g_lines[g_lineCount++], line, 256);
    }
}

#define ERROR(...)   __Log(&g_errors, g_lastLine, __VA_ARGS__)
#define WARNING(...) __Log(&g_warnings, g_lastLine, __VA_ARGS__)
#define DEBUG(...)   __Log(&g_debugLines, g_lastDebug, __VA_ARGS__)
#define TRACE(...)   ((void)0)

#include "../iommu/boot_units_fakes.inc"

#define VALI_ARM64_SMMU
#ifndef ARM_SMMU_UNITS_SOURCE
#define ARM_SMMU_UNITS_SOURCE "../../kernel/arch/aarch64/iommu/smmu/units.c"
#endif
#ifndef ARM_SMMU_IOMMU_SOURCE
#define ARM_SMMU_IOMMU_SOURCE "../../kernel/arch/aarch64/iommu/smmu/iommu.c"
#endif
#include ARM_SMMU_UNITS_SOURCE
#include ARM_SMMU_IOMMU_SOURCE
#include "../../kernel/memory/dma/iommu/boot-units.c"
#ifndef ARM_SMMU_FIRMWARE_STATE_SOURCE
#define ARM_SMMU_FIRMWARE_STATE_SOURCE "../../kernel/arch/aarch64/iommu/smmu/mmu500/fwstate.c"
#endif
#include ARM_SMMU_FIRMWARE_STATE_SOURCE
#include "../../kernel/firmware/paths.c"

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
SMMUv3UnitConfigureInterrupts(
    _In_     SMMUv3Unit_t*       unit,
    _In_Opt_ SMMUv3FaultNotifyFn notify,
    _In_Opt_ void*               context)
{
    (void)unit;
    (void)notify;
    (void)context;
    return OS_EOK;
}

bool
SMMUv3UnitUsesInterrupts(
    _In_ SMMUv3Unit_t* unit)
{
    (void)unit;
    return false;
}

oserr_t
SMMUv3UnitDestroy(
    _InOut_ SMMUv3Unit_t** unit)
{
    if (unit != NULL) {
        *unit = NULL;
    }
    return OS_EOK;
}

static int                g_mmu500CreateCalls;
static uint64_t           g_mmu500CreatedBases[MAX_CREATES];
static SMMU500Unit_t*     g_mmu500FakeUnits[MAX_CREATES];
static int                g_mmu500BackendAnchors[MAX_CREATES];
static enum SMMU500StartMode g_mmu500StartModes[MAX_CREATES];
static bool               g_mmu500FailStart;
static bool               g_mmu500UsesInterrupts;
static int                g_mmu500StopCalls;
static int                g_mmu500IrqConfigCalls;

oserr_t
SMMU500UnitCreate(
    _In_    const ArmSMMUDescription_t* description,
    _InOut_ SMMU500Unit_t**             unitOut)
{
    assert(description != NULL && unitOut != NULL && *unitOut == NULL);
    assert(description->Kind == ArmSMMU500);
    assert(g_mmu500CreateCalls < MAX_CREATES);
    g_mmu500CreatedBases[g_mmu500CreateCalls] = description->RegisterBase;
    *unitOut = (SMMU500Unit_t*)&g_mmu500FakeUnits[g_mmu500CreateCalls];
    g_mmu500CreateCalls++;
    return OS_EOK;
}

oserr_t
SMMU500UnitSetStartMode(
    _In_ SMMU500Unit_t*        unit,
    _In_ enum SMMU500StartMode mode)
{
    ptrdiff_t index = (SMMU500Unit_t**)unit - g_mmu500FakeUnits;

    assert(index >= 0 && index < MAX_CREATES);
    g_mmu500StartModes[index] = mode;
    return OS_EOK;
}

oserr_t
SMMU500UnitConfigureInterrupts(
    _In_     SMMU500Unit_t*       unit,
    _In_Opt_ SMMU500FaultNotifyFn notify,
    _In_Opt_ void*                context)
{
    (void)unit;
    (void)notify;
    (void)context;
    g_mmu500IrqConfigCalls++;
    return OS_EOK;
}

bool
SMMU500UnitUsesInterrupts(
    _In_ SMMU500Unit_t* unit)
{
    (void)unit;
    return g_mmu500UsesInterrupts;
}

oserr_t
SMMU500UnitStart(
    _In_ SMMU500Unit_t* unit)
{
    assert(unit != NULL);
    return g_mmu500FailStart ? OS_ETIMEOUT : OS_EOK;
}

oserr_t
SMMU500UnitPoll(
    _In_  SMMU500Unit_t*   unit,
    _Out_ DMAIOMMUFault_t* faults,
    _In_  uint32_t         capacity,
    _Out_ uint32_t*        countOut)
{
    (void)unit;
    (void)faults;
    (void)capacity;
    *countOut = 0;
    return OS_EOK;
}

oserr_t
SMMU500UnitStop(
    _In_ SMMU500Unit_t* unit)
{
    (void)unit;
    g_mmu500StopCalls++;
    return OS_EOK;
}

DMAIOMMUUnit_t*
SMMU500UnitGetBackend(
    _In_ SMMU500Unit_t* unit)
{
    ptrdiff_t index = (SMMU500Unit_t**)unit - g_mmu500FakeUnits;

    assert(index >= 0 && index < MAX_CREATES);
    return (DMAIOMMUUnit_t*)&g_mmu500BackendAnchors[index];
}

oserr_t
SMMU500UnitDestroy(
    _InOut_ SMMU500Unit_t** unit)
{
    if (unit != NULL) {
        *unit = NULL;
    }
    return OS_EOK;
}

static oserr_t              g_acpiLookupStatus = OS_ENOENT;
static ArmSMMUDeviceRoute_t g_acpiLookupRoute;

oserr_t
ArmSMMUResolveAcpiDevice(
    _In_  const ArmSMMUDiscovery_t* discovery,
    _In_  const char*               absolutePath,
    _Out_ ArmSMMUDeviceRoute_t*     routeOut)
{
    (void)discovery;
    (void)absolutePath;
    if (g_acpiLookupStatus != OS_EOK) {
        return g_acpiLookupStatus;
    }
    *routeOut = g_acpiLookupRoute;
    return OS_EOK;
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

/******************************************************************************
 * Fakes for the check of a named component behind an MMU-500 that is not
 * started (ArmSMMUUnitsCheckNamedComponent, D20).
 *****************************************************************************/

// The register windows of two MMU-500 units, as host memory. The production
// read macros read them directly.
#define WINDOW_SIZE 0x100000U
static uint32_t g_windows[2][WINDOW_SIZE / 4U];
static uint64_t g_windowBases[2] = { 0x15000000ULL, 0x3da0000ULL };
static int      g_maps[2];
static bool     g_failMaps;

// The stream IDs the IORT gives a named component on each unit.
static const char*          g_onUnitPath;
static ArmSMMUDeviceRoute_t g_onUnit[ARM_SMMU_MAX_UNITS];
static oserr_t              g_onUnitStatus[ARM_SMMU_MAX_UNITS];

// The IORT nodes iommu.c looks the path up in: an SMMU, a named component
// whose mappings lead to it, and one without an SMMU.
static ArmIortMapping_t g_nodeMappings[1] = { { .TargetIndex = 0 } };
static ArmIortNode_t    g_nodes[3];
static int              g_mutexDepth;

uintptr_t
Arm64MapDevice(
    _In_ uint64_t physical,
    _In_ uint64_t length)
{
    // The line that names the unit must be out before any register of it
    // can be read, so a read that hangs the machine leaves it on screen.
    assert(g_lineCount > 0 && strstr(g_lines[g_lineCount - 1], "smmu: reading MMU-500 at") != NULL);
    for (int i = 0; i < 2; i++) {
        if (physical == g_windowBases[i]) {
            assert(length == WINDOW_SIZE);
            g_maps[i]++;
            return g_failMaps ? 0 : (uintptr_t)&g_windows[i][0];
        }
    }
    assert(0 && "a unit that is not in the test was mapped");
    return 0;
}

// The static mutex of units.c refers to the default list comparison of libds.
int list_cmp_default(void* left, void* right) { return left != right; }

void* kmalloc(size_t length) { return malloc(length); }
void  kfree(void* memory) { free(memory); }

void
MutexLock(Mutex_t* mutex)
{
    assert(mutex == &g_firmwareStateLock && g_mutexDepth == 0);
    g_mutexDepth++;
}

void
MutexUnlock(Mutex_t* mutex)
{
    assert(mutex == &g_firmwareStateLock && g_mutexDepth == 1);
    g_mutexDepth--;
}

oserr_t
ArmSMMUResolveAcpiDeviceOnUnit(
    _In_  const ArmSMMUDiscovery_t* discovery,
    _In_  const char*               absolutePath,
    _In_  uint32_t                  unitIndex,
    _Out_ ArmSMMUDeviceRoute_t*     routeOut)
{
    assert(discovery == &g_table && unitIndex < discovery->UnitCount && g_mutexDepth == 1);
    if (g_onUnitPath == NULL || strcmp(absolutePath, g_onUnitPath) != 0) {
        return OS_ENOENT;
    }
    if (g_onUnitStatus[unitIndex] != OS_EOK) {
        return g_onUnitStatus[unitIndex];
    }
    if (g_onUnit[unitIndex].RequesterCount == 0) {
        return OS_ENOENT;
    }
    *routeOut = g_onUnit[unitIndex];
    return OS_EOK;
}

uint32_t
ArmIortGetNodeCount(
    _In_ const ArmIortCatalogue_t* catalogue)
{
    assert(catalogue == (const ArmIortCatalogue_t*)&g_catalogueAnchor);
    return sizeof(g_nodes) / sizeof(g_nodes[0]);
}

const ArmIortNode_t*
ArmIortGetNode(
    _In_ const ArmIortCatalogue_t* catalogue,
    _In_ uint32_t                  index)
{
    assert(catalogue == (const ArmIortCatalogue_t*)&g_catalogueAnchor && index < 3);
    return &g_nodes[index];
}

static void
__ResetNamedFakes(void)
{
    for (uint32_t i = 0; i < ARM_SMMU_MAX_UNITS; i++) {
        free(g_firmwareStates[i]);
        g_firmwareStates[i] = NULL;
    }
    memset(g_windows, 0, sizeof(g_windows));
    memset(g_maps, 0, sizeof(g_maps));
    memset(g_onUnit, 0, sizeof(g_onUnit));
    memset(g_onUnitStatus, 0, sizeof(g_onUnitStatus));
    memset(g_lines, 0, sizeof(g_lines));
    g_lineCount = 0;
    g_failMaps = false;
    g_onUnitPath = NULL;
    g_mutexDepth = 0;
}

static void
__Reset(void)
{
    g_discovery = NULL;
    memset(g_bootIndexes, 0, sizeof(g_bootIndexes));
    memset(g_bootUnits, 0, sizeof(g_bootUnits));
    g_bootUnitCount = 0;
    __ResetStartFakes();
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
    g_pollCalls = 0;
    g_polledUnit = NULL;
    g_polledCapacity = 0;
    g_pollStatus = OS_EOK;
    g_pollWrites = 0;
    g_lookupStatus = OS_EOK;
    memset(&g_lookupRoute, 0, sizeof(g_lookupRoute));
    g_lookupSegment = UINT32_MAX;
    g_lookupRequester = 0;
    g_unitLimit = UINT64_MAX;
    g_unitLimitStatus = OS_EOK;
    g_errors = 0;
    g_warnings = 0;
    g_debugLines = 0;
    g_lastLine[0] = '\0';
    g_lastDebug[0] = '\0';
    __ResetNamedFakes();
}

// Number of units that discovery added to the shared boot unit list.
static uint32_t
__Added(void)
{
    return g_bootUnitCount;
}

// The boot unit list state of a unit of the discovery table that was added.
static enum DMAIOMMUBootUnitState
__State(
    _In_ uint32_t unitIndex)
{
    enum DMAIOMMUBootUnitState state;

    assert(DMAIOMMUBootUnitsGetState(g_bootIndexes[unitIndex], &state) == OS_EOK);
    return state;
}

// The SMMUv3 unit that discovery added for a unit of the discovery table.
static SMMUv3Unit_t*
__Unit(
    _In_ uint32_t unitIndex)
{
    assert(g_bootIndexes[unitIndex] < g_bootUnitCount);
    return g_bootUnits[g_bootIndexes[unitIndex]].Unit;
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
    assert(__Added() == 0);
}

// A broken catalogue or a failed decode is an error, and no unit is added.
static void
TestDiscoveryFailures(void)
{
    __Reset();
    g_catalogueStatus = OS_EINVALPARAMS;
    assert(ArmSMMUUnitsDiscover() == OS_EINVALPARAMS);
    assert(g_decodeCalls == 0 && g_errors == 1);
    assert(__Added() == 0);

    __Reset();
    __AddUnit(ArmSMMUv3, 0x9050000);
    g_decodeStatus = OS_EOOM;
    assert(ArmSMMUUnitsDiscover() == OS_EOOM);
    assert(g_decodeCalls == 1 && g_errors == 1 && g_createCalls == 0);
    assert(__Added() == 0);
}

// The QEMU case of B1: one SMMUv3 unit that only a PCI root uses. Ranges to an
// ITS group on the same root do not count against the unit. The probed unit
// waits in the boot unit list, and the debug line ties its register address
// to its index there.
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
    assert(__Added() == 1 && g_bootIndexes[unit] == 0);
    assert(__State(unit) == DMAIOMMUBootUnitWaiting);
    assert(__Unit(unit) == (SMMUv3Unit_t*)&g_fakeUnits[0]);
    assert(g_debugLines == 1);
    assert(strcmp(g_lastDebug, "__ProbeUnit: SMMU at 9050000 is waiting to be started as IOMMU unit 0") == 0);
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
    assert(__Added() == 0 && g_bootIndexes[unit] == __ARM_SMMU_NO_BOOT_INDEX);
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
    assert(__Added() == 0);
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
    assert(__Added() == 0);
}

static void
TestUnusedUnitIsNotStarted(void)
{
    __Reset();
    __AddUnit(ArmSMMUv3, 0x9050000);

    assert(ArmSMMUUnitsDiscover() == OS_EOK);
    assert(g_createCalls == 0);
    __ExpectSkipped("no PCI root uses it");
    assert(__Added() == 0);
}

static void
TestFailedProbeIsNotAdded(void)
{
    uint32_t unit;

    __Reset();
    unit = __AddUnit(ArmSMMUv3, 0x9050000);
    __AddSource(false, 1, &unit);
    g_failingBase = 0x9050000;

    assert(ArmSMMUUnitsDiscover() == OS_EOK);
    assert(g_createCalls == 1);
    __ExpectSkipped("probing failed");
    assert(g_bootIndexes[unit] == __ARM_SMMU_NO_BOOT_INDEX);
    assert(__Added() == 0 && g_errors == 0);
}

// A unit that the boot unit list refuses is logged and left as firmware set
// it up. It keeps no index, so its root is not translated.
static void
TestRefusedAddIsLogged(void)
{
    uint64_t limit = 0x1234;
    uint32_t unit;

    __Reset();
    unit = __AddUnit(ArmSMMUv3, 0x9050000);
    __AddSource(false, 1, &unit);
    g_table.Sources[0].CachePolicy = SHMDeviceCacheCoherent;
    g_bootUnitCount = DMA_IOMMU_MAX_UNITS;

    assert(ArmSMMUUnitsDiscover() == OS_EOK);
    assert(g_createCalls == 1 && g_warnings == 0 && g_errors == 2);
    assert(strstr(g_lastLine, "__ProbeUnit: SMMU at 9050000 is left as firmware set it up: "
                              "adding it to the boot unit list failed") != NULL);
    assert(g_bootIndexes[unit] == __ARM_SMMU_NO_BOOT_INDEX && g_debugLines == 0);
    assert(ArmSMMUUnitsGetTranslatedPciLimit(0, &limit) == OS_ENOTSUPPORTED && limit == 0x1234);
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
    assert(__Added() == 1 && __State(good) == DMAIOMMUBootUnitWaiting);
    assert(g_bootIndexes[named] == __ARM_SMMU_NO_BOOT_INDEX);
    assert(g_bootIndexes[held] == __ARM_SMMU_NO_BOOT_INDEX);
    assert(g_bootIndexes[failing] == __ARM_SMMU_NO_BOOT_INDEX);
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
    assert(__Added() == 1);
}

// Builds the B1 machine with two units that only PCI roots use and discovers
// them, so both wait in the boot unit list.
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
    assert(g_createCalls == 2 && __Added() == 2);
    *firstOut = ranges[0];
    *secondOut = ranges[1];
}

// The boot unit list starts each added unit through SMMUv3UnitStart and
// records the result. A skipped unit is never started. Its discovery index
// is not its index in the list, and the probe lines say which is which.
static void
TestStartReachesSMMUv3(void)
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
    assert(g_bootIndexes[good] == 0 && g_bootIndexes[failing] == 1);
    assert(strcmp(g_lastDebug, "__ProbeUnit: SMMU at 9070000 is waiting to be started as IOMMU unit 1") == 0);
    g_failingStart = __Unit(failing);

    DMAIOMMUBootUnitsStart();
    __RunStartThread();
    assert(g_startCalls == 2);
    assert(g_startedUnits[0] == __Unit(good));
    assert(g_startedUnits[1] == __Unit(failing));
    assert(g_bootIndexes[skipped] == __ARM_SMMU_NO_BOOT_INDEX);
    assert(__State(good) == DMAIOMMUBootUnitStarted);
    assert(__State(failing) == DMAIOMMUBootUnitStartFailed);
    assert(g_errors == 1 && strstr(g_lastLine, "IOMMU unit 1 failed") != NULL);
    assert(g_workerCalls == 1);
}

// With no unit added, the list neither begins start nor creates a thread, so
// waiters return at once.
static void
TestStartWithoutAddedUnits(void)
{
    __Reset();
    __AddUnit(ArmSMMU500, 0x9050000);
    ArchIommuDiscover();
    assert(g_warnings == 1);

    DMAIOMMUBootUnitsStart();
    assert(g_beginCalls == 0 && g_threadCalls == 0 && g_finishCalls == 0);
    assert(g_errors == 0);
}

static const DMAIOMMUUnit_t* const g_noUnit = (DMAIOMMUUnit_t*)0x77;

// The boot unit list polls a started unit through SMMUv3UnitPoll, with the
// caller's buffer and capacity, and hands out the backend of
// SMMUv3UnitGetBackend. Every status of SMMUv3UnitPoll is passed on.
static void
TestPollReachesSMMUv3(void)
{
    DMAIOMMUFault_t faults[4];
    DMAIOMMUUnit_t* unit = (DMAIOMMUUnit_t*)g_noUnit;
    uint32_t        count = 99;
    uint32_t        first;
    uint32_t        second;

    __DiscoverTwoUnits(&first, &second);
    DMAIOMMUBootUnitsStart();
    __RunStartThread();

    g_pollWrites = 2;
    assert(DMAIOMMUBootUnitsPoll(g_bootIndexes[second], &unit, faults, 4, &count) == OS_EOK && count == 2);
    assert(g_pollCalls == 1 && g_polledUnit == __Unit(second) && g_polledCapacity == 4);
    assert(unit == SMMUv3UnitGetBackend(__Unit(second)));
    assert(unit == (DMAIOMMUUnit_t*)&g_backendAnchors[1]);
    assert(faults[0].HardwareID == 0x50 && faults[1].HardwareID == 0x51);

    g_pollWrites = 1;
    g_pollStatus = OS_ECANCELLED;
    assert(DMAIOMMUBootUnitsPoll(g_bootIndexes[first], &unit, faults, 4, &count) == OS_ECANCELLED && count == 1);
    assert(g_polledUnit == __Unit(first) && unit == (DMAIOMMUUnit_t*)&g_backendAnchors[0]);
    assert(g_pollCalls == 2 && g_errors == 0);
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
    const OSDmaRequester_t requester = { .Kind = DMA_REQUESTER_PCI, .Segment = 1, .Id = requesterId };
    oserr_t                status;

    *routeOut = g_untouched;
    status = ArchIommuResolvePci(&requester, routeOut);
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
    // The function 01:01.0 behind the bridge 00:02.0.
    const OSDmaRequester_t behindBridge = {
        .Kind = DMA_REQUESTER_PCI, .Segment = 1, .Id = 0x0108, .PathLength = 2, .Path = { 0x10, 0x08 }
    };
    DMAIOMMURoute_t route;
    uint32_t        first;
    uint32_t        second;

    __DiscoverTwoUnits(&first, &second);
    DMAIOMMUBootUnitsStart();
    __RunStartThread();

    // The root's limit is the lower one.
    __Route(second, 0x210, 0xFFFFFFFFFULL);
    g_unitLimit = 0xFFFFFFFFFFFFULL;
    assert(__Resolve(0x0108, &route) == OS_EOK);
    assert(g_lookupSegment == 1 && g_lookupRequester == 0x0108);
    assert(route.Unit == (DMAIOMMUUnit_t*)&g_backendAnchors[1]);
    assert(route.HardwareID == 0x210);
    assert(route.AddressLimit == 0xFFFFFFFFFULL);
    assert(route.CachePolicy == SHMDeviceCacheCoherent);

    // The unit's limit is the lower one.
    g_unitLimit = 0xFFFFFFFULL;
    assert(__Resolve(0x0108, &route) == OS_EOK);
    assert(route.AddressLimit == 0xFFFFFFFULL);

    // A path changes nothing.
    route = g_untouched;
    assert(ArchIommuResolvePci(&behindBridge, &route) == OS_EOK);
    assert(g_lookupSegment == 1 && g_lookupRequester == 0x0108);
    assert(route.Unit == (DMAIOMMUUnit_t*)&g_backendAnchors[1] && route.HardwareID == 0x210);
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
    DMAIOMMUBootUnitsStart();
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
    DMAIOMMUBootUnitsStart();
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

    // A missing requester or output is refused before anything else.
    g_unitLimitStatus = OS_EOK;
    assert(ArchIommuResolvePci(NULL, &route) == OS_EINVALPARAMS);
    assert(ArchIommuResolvePci(&(OSDmaRequester_t) { .Kind = DMA_REQUESTER_PCI, .Segment = 1, .Id = 0x0100 },
                               NULL) == OS_EINVALPARAMS);
    assert(ArmSMMUUnitsResolvePci(1, 0x0100, NULL) == OS_EINVALPARAMS);
    assert(g_errors == 5);
}

// No requester has memory that firmware keeps in use, as a unit with an IORT
// RMR node for one of its stream IDs is not started (F2 of
// docs/iommu-patch-5e.md).
static void
TestReservedMemoryHook(void)
{
    const OSDmaRequester_t  requester = { .Kind = DMA_REQUESTER_PCI, .Segment = 1, .Id = 0x0100 };
    DMAIOMMUReservedRange_t ranges[DMA_IOMMU_MAX_FIRMWARE_RANGES];
    uint32_t                count = 77;

    __Reset();
    assert(ArchIommuGetReservedMemory(NULL, ranges, DMA_IOMMU_MAX_FIRMWARE_RANGES, &count) == OS_EINVALPARAMS);
    assert(ArchIommuGetReservedMemory(&requester, NULL, DMA_IOMMU_MAX_FIRMWARE_RANGES, &count) == OS_EINVALPARAMS);
    assert(ArchIommuGetReservedMemory(&requester, ranges, DMA_IOMMU_MAX_FIRMWARE_RANGES, NULL) == OS_EINVALPARAMS);
    assert(count == 77 && g_errors == 3);
    assert(ArchIommuGetReservedMemory(&requester, ranges, DMA_IOMMU_MAX_FIRMWARE_RANGES, &count) == OS_EOK);
    assert(count == 0 && g_errors == 3);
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

    g_failingStart = __Unit(failing);
    DMAIOMMUBootUnitsStart();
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

// A root is translated when one usable mapping leads to a unit that waits to
// be started or has started. The answer is for the whole root, before start.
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
    // The record past the table points at the waiting unit, so only the
    // index check keeps it out.
    g_table.Ranges[range].UnitIndex = g_table.UnitCount;
    g_bootIndexes[g_table.UnitCount] = g_bootIndexes[unit];
    assert(__Translated(0) == OS_ENOTSUPPORTED);
    g_bootIndexes[g_table.UnitCount] = __ARM_SMMU_NO_BOOT_INDEX;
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
    DMAIOMMUBootUnitsStart();
    __RunStartThread();
    assert(__Translated(0) == OS_EOK);
    atomic_store(&g_bootUnits[g_bootIndexes[unit]].State, DMAIOMMUBootUnitStartFailed);
    assert(__Translated(0) == OS_ENOTSUPPORTED);

    // A segment split over two root nodes is refused.
    atomic_store(&g_bootUnits[g_bootIndexes[unit]].State, DMAIOMMUBootUnitStarted);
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

    // A unit behind a skipped one has discovery index 1 but list index 0. The
    // state is read at its list index.
    __Reset();
    __AddUnit(ArmSMMU500, 0x9030000);
    unit = __AddUnit(ArmSMMUv3, 0x9050000);
    __AddTranslatedRoot(unit);
    assert(ArmSMMUUnitsDiscover() == OS_EOK);
    assert(g_bootIndexes[unit] == 0);
    assert(__Translated(0) == OS_EOK);
}


/******************************************************************************
 * Named components behind an MMU-500 that is not started (D20).
 *****************************************************************************/

// Writes the Zenbook's MMU-500 layout into a window: 186 slots, 111 banks of
// 4 KiB pages after 128 global pages, USFCFG 1. Bank 2 is nested with
// translation off, bank 108 translates.
static void
__Mmu500Window(
    _In_ int window)
{
    uint32_t* registers = g_windows[window];

    registers[0x000 / 4] = 0x00240406U;
    registers[0x020 / 4] = 0x7C017EBAU;
    registers[0x024 / 4] = 0x6000006FU;
    registers[0x03C / 4] = 0x24U;
    registers[(0x1000U + 4U * 2U) / 4U] = 0x00036B03U;
    registers[(0x80000U + 0x1000U * 2U) / 4U] = 0xE0U;
    registers[(0x1000U + 4U * 108U) / 4U] = 108U;
    registers[(0x80000U + 0x1000U * 108U) / 4U] = 0xE1U;
}

// One slot of a window: valid, matching stream ID with mask, into a bank.
static void
__Mmu500Slot(
    _In_ int      window,
    _In_ uint32_t slot,
    _In_ uint32_t streamId,
    _In_ uint32_t mask,
    _In_ uint32_t bank)
{
    g_windows[window][(0x800U + 4U * slot) / 4U] = 0x80000000U | (mask << 16) | streamId;
    g_windows[window][(0xC00U + 4U * slot) / 4U] = 0x03000000U | bank;
}

static void
__NamedStreams(
    _In_ uint32_t unitIndex,
    _In_ uint32_t first,
    _In_ uint32_t count)
{
    g_onUnit[unitIndex].UnitIndex = unitIndex;
    g_onUnit[unitIndex].RequesterCount = count;
    for (uint32_t i = 0; i < count; i++) {
        g_onUnit[unitIndex].Requesters[i] = first + i;
    }
}

// Sets up two MMU-500 units of the Zenbook (0x15000000 first, as in its
// IORT, then 0x3da0000), and the IORT nodes of iommu.c for path.
static void
__TwoMmu500(
    _In_ const char* path,
    _In_ const char* iortPath)
{
    uint32_t units[2];

    __Reset();
    units[0] = __AddUnit(ArmSMMU500, g_windowBases[0]);
    units[1] = __AddUnit(ArmSMMU500, g_windowBases[1]);
    g_table.Units[units[0]].RegisterLength = WINDOW_SIZE;
    g_table.Units[units[1]].RegisterLength = WINDOW_SIZE;
    // A PCI root on each, so discovery decodes them. Neither is started.
    __AddSource(false, 2, units);
    __Mmu500Window(0);
    __Mmu500Window(1);
    g_onUnitPath = path;

    memset(g_nodes, 0, sizeof(g_nodes));
    g_nodes[0].Type = ArmIortSmmu;
    g_nodes[1].Type = ArmIortNamedComponent;
    g_nodes[1].AcpiPath = iortPath;
    g_nodes[1].MappingCount = 1;
    g_nodes[1].Mappings = g_nodeMappings;
    g_nodes[1].CachePolicy = SHMDeviceCacheNonCoherent;
    g_nodes[1].AddressLimit = 0xFFFFFFFFFFULL;
    g_nodes[2].Type = ArmIortNamedComponent;
    g_nodes[2].AcpiPath = "\\_SB.UFS0";
    g_nodes[2].CachePolicy = SHMDeviceCacheCoherent;
    g_nodes[2].AddressLimit = UINT64_MAX;

    assert(ArmSMMUUnitsDiscover() == OS_EOK);
    assert(__Added() == 0 && g_createCalls == 0);
    g_warnings = 0;
    g_lineCount = 0;
}

static void
__ExpectLine(
    _In_ unsigned int index,
    _In_ const char*  text)
{
    if (index >= g_lineCount || strstr(g_lines[index], text) == NULL) {
        printf("line %u: expected \"%s\", got \"%s\"\n", index, text, index < g_lineCount ? g_lines[index] : "");
        assert(0);
    }
}

// USB3 of the Zenbook: one stream, bank 2 with translation off. The unit is
// read once with a line before and after, and the device gets direct DMA
// with the limit and coherency of its IORT node. A second device on the same
// unit does not read it again.
static void
TestNamedComponentDirect(void)
{
    OSFirmwareDmaRoute_t route;

    __TwoMmu500("\\_SB_.USB3", "\\_SB.USB3");
    __Mmu500Slot(0, 10, 0xDA0, 0, 2);
    __Mmu500Slot(0, 7, 0x1420, 0, 2);
    __NamedStreams(0, 0xDA0, 1);

    memset(&route, 0xa5, sizeof(route));
    assert(ArchIommuResolveAcpiDevice("\\_SB_.USB3", &route) == OS_EOK);
    assert(route.Status == OS_EOK && route.Flags == ACPI_PCI_DMA_DIRECT);
    assert(route.TableCoherent == 0 && route.AddressLimit == 0xFFFFFFFFFFULL);
    assert(g_maps[0] == 1 && g_maps[1] == 0 && g_mutexDepth == 0);
    assert(g_lineCount == 3);
    __ExpectLine(0, "smmu: reading MMU-500 at 0x15000000 (read-only) for \\_SB_.USB3");
    __ExpectLine(1, "smmu: read MMU-500 at 0x15000000: sCR0 0x240406, sIDR0 0x7c017eba, sIDR1 0x6000006f, "
                    "revision 0x24, 128 of 186 slots read, 111 banks");
    __ExpectLine(2, "smmu: \\_SB_.USB3: the MMU-500 at 0x15000000 passes its streams untranslated (count 1), "
                    "stream 0xda0 goes to a bank with translation off (slot 10, bank 2)");

    // Another device on the same unit: no second read.
    g_onUnitPath = "\\_SB_.URS0";
    __NamedStreams(0, 0x1420, 1);
    g_nodes[1].AcpiPath = "\\_SB.URS0";
    g_lineCount = 0;
    assert(ArchIommuResolveAcpiDevice("\\_SB_.URS0", &route) == OS_EOK && route.Status == OS_EOK);
    assert(g_maps[0] == 1 && g_lineCount == 1);
    __ExpectLine(0, "smmu: \\_SB_.URS0: the MMU-500 at 0x15000000 passes its streams untranslated (count 1)");

    // A device without an SMMU mapping is not checked at all.
    g_lineCount = 0;
    assert(ArchIommuResolveAcpiDevice("\\_SB_.UFS0", &route) == OS_EOK);
    assert(route.Status == OS_EOK && route.TableCoherent == 1 && g_lineCount == 0);
}

// GPU0 of the Zenbook: twenty streams on the unit at 0x15000000 and six on
// the unit at 0x3da0000. Both units are read once, in the order of the IORT,
// each with its line before and after. The answer is no route once one
// stream fails, and a second question reads nothing again.
static void
TestNamedComponentTwoUnits(void)
{
    OSFirmwareDmaRoute_t route;

    __TwoMmu500("\\_SB_.GPU0", "\\_SB.GPU0");
    // Twenty streams 0x400 to 0x413 through one masked slot into bank 2.
    __Mmu500Slot(0, 3, 0x400, 0x1F, 2);
    __NamedStreams(0, 0x400, 20);
    // Six streams 0x10 to 0x15: five into bank 2, the fourth into bank 108,
    // which translates.
    __Mmu500Slot(1, 1, 0x13, 0x0, 108);
    __Mmu500Slot(1, 0, 0x10, 0x0, 2);
    __Mmu500Slot(1, 2, 0x11, 0x0, 2);
    __Mmu500Slot(1, 3, 0x12, 0x0, 2);
    __Mmu500Slot(1, 4, 0x14, 0x0, 2);
    __Mmu500Slot(1, 5, 0x15, 0x0, 2);
    __NamedStreams(1, 0x10, 6);

    memset(&route, 0xa5, sizeof(route));
    assert(ArchIommuResolveAcpiDevice("\\_SB_.GPU0", &route) == OS_EOK);
    assert(route.Status == OS_ENOTSUPPORTED && route.Flags == 0 && route.AddressLimit == 0);
    assert(g_maps[0] == 1 && g_maps[1] == 1 && g_mutexDepth == 0);
    assert(g_lineCount == 6);
    __ExpectLine(0, "smmu: reading MMU-500 at 0x15000000 (read-only) for \\_SB_.GPU0");
    __ExpectLine(1, "smmu: read MMU-500 at 0x15000000: ");
    __ExpectLine(2, "smmu: \\_SB_.GPU0: the MMU-500 at 0x15000000 passes its streams untranslated (count 20)");
    __ExpectLine(3, "smmu: reading MMU-500 at 0x3da0000 (read-only) for \\_SB_.GPU0");
    __ExpectLine(4, "smmu: read MMU-500 at 0x3da0000: ");
    __ExpectLine(5, "smmu: \\_SB_.GPU0: no DMA route, stream 0x13 on the MMU-500 at 0x3da0000 "
                    "goes to a bank with translation on (slot 1, bank 108)");

    // Asked again: the same answer, without a read.
    g_lineCount = 0;
    assert(ArchIommuResolveAcpiDevice("\\_SB_.GPU0", &route) == OS_EOK && route.Status == OS_ENOTSUPPORTED);
    assert(g_maps[0] == 1 && g_maps[1] == 1 && g_lineCount == 2);
    __ExpectLine(1, "no DMA route, stream 0x13 on the MMU-500 at 0x3da0000");

    // When the first unit fails, the second is never read.
    __TwoMmu500("\\_SB_.GPU0", "\\_SB.GPU0");
    __Mmu500Slot(0, 3, 0x400, 0x1F, 108);
    __NamedStreams(0, 0x400, 20);
    __NamedStreams(1, 0x10, 6);
    assert(ArchIommuResolveAcpiDevice("\\_SB_.GPU0", &route) == OS_EOK && route.Status == OS_ENOTSUPPORTED);
    assert(g_maps[0] == 1 && g_maps[1] == 0 && g_lineCount == 3);
    __ExpectLine(2, "stream 0x400 on the MMU-500 at 0x15000000 goes to a bank with translation on");
}

// Refusals that do not depend on a stream: a unit that can't be judged is
// kept so and never read again, a window that can't be mapped counts as
// read, an SMMUv3 is never read, and unusable IORT mappings refuse.
static void
TestNamedComponentRefusals(void)
{
    OSFirmwareDmaRoute_t route;
    uint32_t             v3;

    // sIDR0 reads all ones: a block without its clock.
    __TwoMmu500("\\_SB_.USB3", "\\_SB.USB3");
    g_windows[0][0x020 / 4] = UINT32_MAX;
    __NamedStreams(0, 0xDA0, 1);
    assert(ArchIommuResolveAcpiDevice("\\_SB_.USB3", &route) == OS_EOK && route.Status == OS_ENOTSUPPORTED);
    __ExpectLine(1, "smmu: read MMU-500 at 0x15000000: it can't be used: sIDR0 or sIDR1 reads 0 or all ones");
    __ExpectLine(2, "no DMA route, the MMU-500 at 0x15000000 can't be judged");
    g_windows[0][0x020 / 4] = 0x7C017EBAU;
    assert(ArchIommuResolveAcpiDevice("\\_SB_.USB3", &route) == OS_EOK && route.Status == OS_ENOTSUPPORTED);
    assert(g_maps[0] == 1);

    // The window can't be mapped: never mapped again.
    __TwoMmu500("\\_SB_.USB3", "\\_SB.USB3");
    g_failMaps = true;
    __NamedStreams(0, 0xDA0, 1);
    assert(ArchIommuResolveAcpiDevice("\\_SB_.USB3", &route) == OS_EOK && route.Status == OS_ENOTSUPPORTED);
    __ExpectLine(1, "it can't be used: its register window could not be mapped");
    g_failMaps = false;
    assert(ArchIommuResolveAcpiDevice("\\_SB_.USB3", &route) == OS_EOK && route.Status == OS_ENOTSUPPORTED);
    assert(g_maps[0] == 1);

    // One stream of several fails: the line names it.
    __TwoMmu500("\\_SB_.USB3", "\\_SB.USB3");
    __Mmu500Slot(0, 10, 0xDA0, 0, 2);
    __Mmu500Slot(0, 12, 0xDA2, 0, 2);
    __Mmu500Slot(0, 11, 0xDA1, 0, 0x70);
    __NamedStreams(0, 0xDA0, 3);
    assert(ArchIommuResolveAcpiDevice("\\_SB_.USB3", &route) == OS_EOK && route.Status == OS_ENOTSUPPORTED);
    __ExpectLine(2, "stream 0xda1 on the MMU-500 at 0x15000000 goes to a bank past the last bank (slot 11, bank 112)");

    // Unusable IORT mappings, and a device with no mapping to any unit.
    __TwoMmu500("\\_SB_.USB3", "\\_SB.USB3");
    g_onUnitStatus[1] = OS_ENOTSUPPORTED;
    assert(ArchIommuResolveAcpiDevice("\\_SB_.USB3", &route) == OS_EOK && route.Status == OS_ENOTSUPPORTED);
    __ExpectLine(0, "no DMA route, its IORT mappings can't be used");
    __TwoMmu500("\\_SB_.USB3", "\\_SB.USB3");
    assert(ArchIommuResolveAcpiDevice("\\_SB_.USB3", &route) == OS_EOK && route.Status == OS_ENOTSUPPORTED);
    __ExpectLine(0, "no IORT mapping of it leads to an SMMU unit");
    assert(g_maps[0] == 0 && g_maps[1] == 0);

    // An SMMUv3 that a named component uses is never read.
    __Reset();
    v3 = __AddUnit(ArmSMMUv3, 0x9050000);
    __AddSource(true, 1, &v3);
    assert(ArmSMMUUnitsDiscover() == OS_EOK);
    g_onUnitPath = "\\_SB_.USB3";
    __NamedStreams(v3, 0xDA0, 1);
    g_warnings = 0;
    g_lineCount = 0;
    assert(ArmSMMUUnitsCheckNamedComponent("\\_SB_.USB3") == OS_ENOTSUPPORTED);
    __ExpectLine(0, "not a stopped MMU-500");
    assert(g_maps[0] == 0 && g_maps[1] == 0);

    // Without a decoded IORT, and without a path.
    __Reset();
    assert(ArmSMMUUnitsCheckNamedComponent("\\_SB_.USB3") == OS_ENOTSUPPORTED);
    assert(ArmSMMUUnitsCheckNamedComponent(NULL) == OS_EINVALPARAMS);
    __Reset();
}

// Verifies allowlisted MMU-500 units (0x15000000 and 0x03DA0000) start in
// preserve-firmware mode with interrupts configured, while unknown bases or
// units with PCI/RMR mappings stay unstarted. Also verifies translated route
// flags, domain resolution, failed-start refusal, and lockless Stop.
static void
TestAllowlistedMmu500AndTranslatedDomain(void)
{
    OSFirmwareDmaRoute_t route;
    DMAIOMMUUnit_t*      backend = NULL;
    uint32_t             hids[8];
    uint32_t             hidCount = 0;
    enum SHMDeviceCachePolicy policy = SHMDeviceCacheUnknown;
    uint64_t             limit = 0;
    uint32_t             unit;

    // 0x15000000 with named component only -> added in preserve-firmware mode.
    __Reset();
    g_mmu500CreateCalls = 0;
    g_mmu500IrqConfigCalls = 0;
    g_mmu500StopCalls = 0;
    g_mmu500FailStart = false;
    unit = __AddUnit(ArmSMMU500, 0x15000000ULL);
    __AddSource(true, 1, &unit);
    assert(ArmSMMUUnitsDiscover() == OS_EOK);
    assert(g_mmu500CreateCalls == 1 && g_mmu500CreatedBases[0] == 0x15000000ULL);
    assert(g_mmu500StartModes[0] == SMMU500StartPreserveFirmware);
    assert(g_mmu500IrqConfigCalls == 1);
    assert(__Added() == 1);

    // Route query sees ACPI_PCI_DMA_TRANSLATED while waiting.
    memset(g_nodes, 0, sizeof(g_nodes));
    g_nodes[0].Type = ArmIortSmmu;
    g_nodes[1].Type = ArmIortNamedComponent;
    g_nodes[1].AcpiPath = "\\_SB.USB3";
    g_nodes[1].MappingCount = 1;
    g_nodes[1].Mappings = g_nodeMappings;
    g_nodes[1].CachePolicy = SHMDeviceCacheNonCoherent;
    g_nodes[1].AddressLimit = 0xFFFFFFFFFFULL;
    g_onUnitPath = "\\_SB_.USB3";
    __NamedStreams(unit, 0xDA0, 2);
    assert(ArchIommuResolveAcpiDevice("\\_SB_.USB3", &route) == OS_EOK);
    assert(route.Status == OS_EOK && route.Flags == ACPI_PCI_DMA_TRANSLATED);

    // Start the unit and resolve domain.
    g_acpiLookupStatus = OS_EOK;
    g_acpiLookupRoute = (ArmSMMUDeviceRoute_t) {
        .UnitIndex = unit,
        .RequesterCount = 2,
        .Requesters = { 0xDA0, 0xDA1 },
        .CachePolicy = SHMDeviceCacheNonCoherent,
        .AddressLimit = 0xFFFFFFFFFFULL
    };
    g_unitLimit = 0xFFFFFFFFULL;
    g_unitLimitStatus = OS_EOK;
    DMAIOMMUBootUnitsStart();
    __RunStartThread();
    assert(ArchIommuResolveAcpiDomain("\\_SB_.USB3", &backend, hids, 8, &hidCount, &policy, &limit) == OS_EOK);
    assert(backend == (DMAIOMMUUnit_t*)&g_mmu500BackendAnchors[0]);
    assert(hidCount == 2 && hids[0] == 0xDA0 && hids[1] == 0xDA1);
    assert(policy == SHMDeviceCacheNonCoherent && limit == 0xFFFFFFFFULL);

    // Stop calls SMMU500UnitStop.
    DMAIOMMUBootUnitsStop();
    assert(g_mmu500StopCalls == 1);

    // 0x03DA0000 start failure refuses route.
    __Reset();
    g_mmu500CreateCalls = 0;
    g_mmu500FailStart = true;
    unit = __AddUnit(ArmSMMU500, 0x03DA0000ULL);
    __AddSource(true, 1, &unit);
    assert(ArmSMMUUnitsDiscover() == OS_EOK);
    assert(g_mmu500CreateCalls == 1 && g_mmu500CreatedBases[0] == 0x03DA0000ULL);
    DMAIOMMUBootUnitsStart();
    __RunStartThread();
    g_onUnitPath = "\\_SB_.GPU0";
    g_nodes[1].AcpiPath = "\\_SB.GPU0";
    __NamedStreams(unit, 0x10, 1);
    assert(ArchIommuResolveAcpiDevice("\\_SB_.GPU0", &route) == OS_EOK);
    assert(route.Status == OS_ENOTSUPPORTED);
    g_mmu500FailStart = false;
    g_acpiLookupStatus = OS_ENOENT;

    // Non-allowlisted MMU-500 base stays unstarted even with named component only.
    __Reset();
    g_mmu500CreateCalls = 0;
    unit = __AddUnit(ArmSMMU500, 0x16000000ULL);
    __AddSource(true, 1, &unit);
    assert(ArmSMMUUnitsDiscover() == OS_EOK);
    assert(g_mmu500CreateCalls == 0 && __Added() == 0);
}

int
main(void)
{
    TestNoIort();
    TestDiscoveryFailures();
    TestPciOnlyUnitIsProbed();
    TestNamedComponentKeepsUnitOff();
    TestMmu500IsNotStarted();
    TestFirmwareHeldIdsKeepUnitOff();
    TestUnusedUnitIsNotStarted();
    TestFailedProbeIsNotAdded();
    TestRefusedAddIsLogged();
    TestUnitsAreJudgedSeparately();
    TestSecondDiscoveryIsRefused();
    TestStartReachesSMMUv3();
    TestStartWithoutAddedUnits();
    TestPollReachesSMMUv3();
    TestResolveStartedUnit();
    TestResolvePassesLookupErrors();
    TestResolveRefusals();
    TestReservedMemoryHook();
    TestResolveNeedsStartedUnit();
    TestResolveWithoutIort();
    TestTranslatedRoot();
    TestNamedComponentDirect();
    TestNamedComponentTwoUnits();
    TestNamedComponentRefusals();
    TestAllowlistedMmu500AndTranslatedDomain();
    printf("Arm SMMU unit tests passed\n");
    return 0;
}
