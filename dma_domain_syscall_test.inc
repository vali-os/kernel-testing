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

// The system calls for translated domains (docs/iommu-patch-4b.md, B4), run
// over the real domain, manager, connection and layout code and the IOMMU
// simulator. Fakes stand in for the shared start wait and for the arch hooks
// that give the route and the firmware memory of each requester. The memory
// windows of the PCI root come in the request, as deviced passes them. Included
// by dma_iommu_bound_test.c.

#include <arch/iommu.h>
#include <dma/iommu.h>
#include "../kernel/memory/dma/domain_layout.h"

oserr_t ScDmaDomainCreate(uuid_t, const OSDmaDomainParameters_t*, OSDmaDomainId_t*);
oserr_t ScDmaDomainDestroy(uuid_t, const OSDmaDomainId_t*);
oserr_t ScDmaAttachmentRegisterTranslated(uuid_t, const OSDmaTranslatedAttachmentParameters_t*,
                                          OSDmaAttachmentId_t*);

// One requester as the fake route lookup knows it.
typedef struct __FakeRoute {
    uint16_t       Id;
    DMAIOMMUSim_t* Sim;
    uint32_t       HardwareID;
    uint64_t       AddressLimit;
    oserr_t        Status;
} __FakeRoute_t;

typedef struct __FakeDtRoute {
    uint32_t                  Phandle;
    DMAIOMMUSim_t*            Sim;
    uint32_t                  HardwareID;
    uint64_t                  AddressLimit;
    enum SHMDeviceCachePolicy CachePolicy;
    oserr_t                   Status;
} __FakeDtRoute_t;

#define __FAKE_ROUTES    5
#define __FAKE_DT_ROUTES 4

static __FakeRoute_t           g_fakeRoutes[__FAKE_ROUTES];
static __FakeDtRoute_t         g_fakeDtRoutes[__FAKE_DT_ROUTES];
static oserr_t                 g_fakeWaitStatus;
static int                     g_fakeWaitCalls;

// The requester of the last ArchIommuResolvePci call.
static OSDmaRequester_t        g_fakeRequester;

// The memory windows of the PCI root above bus 1 and bus 2. __DomainRequest
// passes them, once, as deviced does.
static struct PciAddressWindow g_fakeWindows[2];
static uint32_t                g_fakeWindowCount;

oserr_t
DMAIOMMUStartWait(void)
{
    g_fakeWaitCalls++;
    return g_fakeWaitStatus;
}

oserr_t
ArchIommuResolvePci(
    _In_  const OSDmaRequester_t* requester,
    _Out_ DMAIOMMURoute_t*        routeOut)
{
    assert(requester != NULL && requester->Kind == DMA_REQUESTER_PCI && requester->Segment == 0);
    assert(routeOut != NULL);
    g_fakeRequester = *requester;
    for (int i = 0; i < __FAKE_ROUTES; i++) {
        const __FakeRoute_t* route = &g_fakeRoutes[i];

        if (route->Id != requester->Id) {
            continue;
        }
        if (route->Status != OS_EOK) {
            return route->Status;
        }
        routeOut->Unit = DMAIOMMUSimUnit(route->Sim);
        routeOut->HardwareID = route->HardwareID;
        routeOut->AddressLimit = route->AddressLimit;
        routeOut->CachePolicy = SHMDeviceCacheCoherent;
        return OS_EOK;
    }
    return OS_ENOENT;
}

oserr_t
ArchIommuResolveDeviceTree(
    _In_  uint32_t         phandle,
    _Out_ DMAIOMMURoute_t* routeOut)
{
    assert(phandle != 0 && phandle != UINT32_MAX && routeOut != NULL);
    for (int i = 0; i < __FAKE_DT_ROUTES; i++) {
        const __FakeDtRoute_t* route = &g_fakeDtRoutes[i];

        if (route->Phandle != phandle) {
            continue;
        }
        if (route->Status != OS_EOK) {
            return route->Status;
        }
        routeOut->Unit = DMAIOMMUSimUnit(route->Sim);
        routeOut->HardwareID = route->HardwareID;
        routeOut->AddressLimit = route->AddressLimit;
        routeOut->CachePolicy = route->CachePolicy;
        return OS_EOK;
    }
    return OS_ENOENT;
}

static DMAIOMMUSim_t*           g_fakeAcpiSim;
static uint32_t                 g_fakeAcpiIds[DMA_MANAGER_MAX_ATTACHMENTS];
static uint32_t                 g_fakeAcpiIdCount;
static enum SHMDeviceCachePolicy g_fakeAcpiPolicy = SHMDeviceCacheNonCoherent;
static uint64_t                 g_fakeAcpiLimit = 0xFFFFFFFFFFULL;
static oserr_t                  g_fakeAcpiStatus = OS_ENOENT;

oserr_t
ArchIommuResolveAcpiDomain(
    _In_  const char*                path,
    _Out_ DMAIOMMUUnit_t**           unitOut,
    _Out_ uint32_t*                  hardwareIDs,
    _In_  uint32_t                   capacity,
    _Out_ uint32_t*                  countOut,
    _Out_ enum SHMDeviceCachePolicy* cachePolicyOut,
    _Out_ uint64_t*                  addressLimitOut)
{
    if (path == NULL || unitOut == NULL || hardwareIDs == NULL || capacity == 0 ||
        countOut == NULL || cachePolicyOut == NULL || addressLimitOut == NULL) {
        return OS_EINVALPARAMS;
    }
    if (g_fakeAcpiStatus != OS_EOK) {
        return g_fakeAcpiStatus;
    }
    if (g_fakeAcpiIdCount == 0 || g_fakeAcpiIdCount > capacity) {
        return OS_ENOTSUPPORTED;
    }
    DMAIOMMUUnit_t* unit = DMAIOMMUSimUnit(g_fakeAcpiSim);
    uint64_t        unitLimit = 0;

    if (DMAIOMMUUnitGetAddressLimit(unit, &unitLimit) != OS_EOK) {
        return OS_ENOTSUPPORTED;
    }
    memcpy(hardwareIDs, g_fakeAcpiIds, g_fakeAcpiIdCount * sizeof(uint32_t));
    *unitOut = unit;
    *countOut = g_fakeAcpiIdCount;
    *cachePolicyOut = g_fakeAcpiPolicy;
    *addressLimitOut = g_fakeAcpiLimit < unitLimit ? g_fakeAcpiLimit : unitLimit;
    return OS_EOK;
}

// The memory that firmware keeps in use through one fake requester. Every entry
// starts empty, so the other domain tests map no such memory.
typedef struct __FakeFirmwareMemory {
    uint32_t                Id;
    uint32_t                Count;
    DMAIOMMUReservedRange_t Ranges[DMA_IOMMU_MAX_FIRMWARE_RANGES];
    oserr_t                 Status;
} __FakeFirmwareMemory_t;

#define __FAKE_FIRMWARE_REQUESTERS 3

static __FakeFirmwareMemory_t  g_fakeFirmware[__FAKE_FIRMWARE_REQUESTERS];
static int                     g_fakeFirmwareCalls;

// The requester of the last ArchIommuGetReservedMemory call.
static OSDmaRequester_t        g_fakeFirmwareRequester;

oserr_t
ArchIommuGetReservedMemory(
    _In_  const OSDmaRequester_t*       requester,
    _Out_ struct DMAIOMMUReservedRange* ranges,
    _In_  uint32_t                      capacity,
    _Out_ uint32_t*                     countOut)
{
    assert(requester != NULL && ranges != NULL && countOut != NULL);
    assert(capacity == DMA_IOMMU_MAX_FIRMWARE_RANGES);
    g_fakeFirmwareCalls++;
    g_fakeFirmwareRequester = *requester;
    for (int i = 0; i < __FAKE_FIRMWARE_REQUESTERS; i++) {
        const __FakeFirmwareMemory_t* firmware = &g_fakeFirmware[i];

        if (firmware->Id != requester->Id) {
            continue;
        }
        if (firmware->Status != OS_EOK) {
            return firmware->Status;
        }
        memcpy(ranges, firmware->Ranges, firmware->Count * sizeof(DMAIOMMUReservedRange_t));
        *countOut = firmware->Count;
        return OS_EOK;
    }
    *countOut = 0;
    return OS_EOK;
}

// A PCI requester on the root bus, so its path has only the last step.
static OSDmaRequester_t
__PciRequester(
    _In_ uint16_t id)
{
    return (OSDmaRequester_t) {
        .Kind = DMA_REQUESTER_PCI, .Id = id, .RootBus = (uint8_t)(id >> 8), .PathLength = 1, .Path = { (uint8_t)id }
    };
}

static OSDmaDomainParameters_t
__DomainRequest(
    _In_ const uint16_t* requesters,
    _In_ uint32_t        requesterCount,
    _In_ const uuid_t*   devices,
    _In_ uint32_t        deviceCount)
{
    OSDmaDomainParameters_t parameters;

    memset(&parameters, 0, sizeof(parameters));
    parameters.Version = DMA_ATTACHMENT_VERSION;
    parameters.Host = 1;
    parameters.RequesterCount = requesterCount;
    parameters.DeviceCount = deviceCount;
    parameters.AddressLimit = UINT64_MAX;
    for (uint32_t i = 0; i < requesterCount; i++) {
        parameters.Requesters[i] = __PciRequester(requesters[i]);
    }
    for (uint32_t i = 0; i < deviceCount; i++) {
        parameters.Devices[i] = devices[i];
    }
    parameters.WindowCount = g_fakeWindowCount;
    memcpy(parameters.Windows, g_fakeWindows, g_fakeWindowCount * sizeof(struct PciAddressWindow));
    return parameters;
}

static OSDmaTranslatedAttachmentParameters_t
__MemberRequest(
    _In_ uint64_t domain,
    _In_ uuid_t   device)
{
    return (OSDmaTranslatedAttachmentParameters_t) {
        .Version = DMA_ATTACHMENT_VERSION, .Device = device, .Domain = { domain },
        .ResetGroup = 77, .AddressLimit = __IOVA_LAST
    };
}

// Finds a domain by ID without changing its call state.
static DMATranslatedDomain_t*
__FindDomain(
    _In_ DMAManager_t* manager,
    _In_ uint64_t      id)
{
    foreach (node, &manager->Domains) {
        DMATranslatedDomain_t* domain = node->value;

        if (domain->ID == id) {
            return domain;
        }
    }
    return NULL;
}

static void
__ResetDomainCallFakes(
    _In_ DMAIOMMUSim_t* sim,
    _In_ DMAIOMMUSim_t* otherSim)
{
    // 0x0100 and 0x0108 are on bus 1 behind sim. 0x0200 is on bus 2 behind
    // another unit. 0x0300 has a route that the lookup refuses.
    g_fakeRoutes[0] = (__FakeRoute_t) { 0x0100, sim, 0x10, __IOVA_LAST, OS_EOK };
    g_fakeRoutes[1] = (__FakeRoute_t) { 0x0108, sim, 0x11, 0x1BFFFF, OS_EOK };
    g_fakeRoutes[2] = (__FakeRoute_t) { 0x0200, otherSim, 0x20, __IOVA_LAST, OS_EOK };
    g_fakeRoutes[3] = (__FakeRoute_t) { 0x0300, sim, 0x30, __IOVA_LAST, OS_ENOTSUPPORTED };
    g_fakeRoutes[4] = (__FakeRoute_t) { 0x0101, sim, 0x10, __IOVA_LAST, OS_EOK };
    g_fakeDtRoutes[0] = (__FakeDtRoute_t) { 100, sim, 0, __IOVA_LAST, SHMDeviceCacheNonCoherent, OS_EOK };
    g_fakeDtRoutes[1] = (__FakeDtRoute_t) { 101, sim, 1, __IOVA_LAST, SHMDeviceCacheCoherent, OS_EOK };
    g_fakeDtRoutes[2] = (__FakeDtRoute_t) { 102, sim, 2, __IOVA_LAST, SHMDeviceCacheUnknown, OS_EOK };
    g_fakeDtRoutes[3] = (__FakeDtRoute_t) { 103, otherSim, 3, __IOVA_LAST, SHMDeviceCacheNonCoherent, OS_ENOTSUPPORTED };
    g_fakeWaitStatus = OS_EOK;
    g_fakeWaitCalls = 0;
    memset(g_fakeFirmware, 0, sizeof(g_fakeFirmware));
    g_fakeFirmwareCalls = 0;

    // One window inside the domain bounds, one far above them.
    g_fakeWindows[0] = (struct PciAddressWindow) {
        .Space = PciAddressMemory32, .BusBase = 0x180000, .PhysicalBase = 0x180000, .Length = 0x1000 };
    g_fakeWindows[1] = (struct PciAddressWindow) {
        .Space = PciAddressMemory32, .BusBase = 0x40000000, .PhysicalBase = 0x40000000, .Length = 0x100000 };
    g_fakeWindowCount = 2;
    g_boundCopyOverride = NULL;
    g_boundCopyHook = NULL;
    g_failCopy = -1;
}

static oserr_t
__FailCopyToUser(void* to, const void* from, size_t size)
{
    (void)to; (void)from; (void)size;
    return OS_EINVALPARAMS;
}

// Runs while a translated registration holds its domain, in the middle of
// copying the attachment ID out. Calls on the same domain must be refused.
static uuid_t   g_overlapManager;
static uint64_t g_overlapDomain;
static int      g_overlapRuns;

static void
__OverlapDuringRegistration(void)
{
    OSDmaDomainId_t                       id = { g_overlapDomain };
    OSDmaTranslatedAttachmentParameters_t other = __MemberRequest(g_overlapDomain, 1702);
    OSDmaAttachmentId_t                   attachment = { 99 };

    assert(ScDmaDomainDestroy(g_overlapManager, &id) == OS_EBUSY);
    assert(ScDmaAttachmentRegisterTranslated(g_overlapManager, &other, &attachment) == OS_EBUSY);
    assert(attachment.Value == 99);
    g_overlapRuns++;
}

// Checks that a creation never handed out a domain: nothing is registered,
// no hardware ID stays reserved and the output is untouched.
static void
__ExpectNoDomain(
    _In_ DMAManager_t*         manager,
    _In_ DMAIOMMUSim_t*        sim,
    _In_ const OSDmaDomainId_t* id)
{
    DMAIOMMUSimStats_t stats;

    assert(manager->DomainCount == 0);
    assert(id->Value == 0);
    DMAIOMMUSimSnapshot(sim, &stats);
    assert(stats.ReservedHardwareIDs == 0 && stats.InstalledHardwareIDs == 0);
}

static void
__TestDomainCreateRefusals(DMAManager_t* manager, uuid_t handle, DMAIOMMUSim_t* sim, DMAIOMMUSim_t* otherSim)
{
    const uint16_t          one[] = { 0x0100 };
    const uint16_t          twoUnits[] = { 0x0100, 0x0200 };
    const uuid_t            devices[] = { 1700, 1701 };
    OSDmaDomainParameters_t request = __DomainRequest(one, 1, devices, 1);
    OSDmaDomainParameters_t bad;
    OSDmaDomainId_t         id = { 0 };

    __ResetDomainCallFakes(sim, otherSim);

    // Requests that are refused before the kernel waits or takes an ID.
    bad = request; bad.Version = 2;
    assert(ScDmaDomainCreate(handle, &bad, &id) == OS_EINVALPARAMS);
    bad = request; bad.Flags = 1;
    assert(ScDmaDomainCreate(handle, &bad, &id) == OS_EINVALPARAMS);
    bad = request; bad.RequesterCount = 0;
    assert(ScDmaDomainCreate(handle, &bad, &id) == OS_EINVALPARAMS);
    // Every entry is valid and distinct, so only the count is wrong.
    bad = request;
    for (uint32_t i = 0; i < DMA_DOMAIN_MAX_MEMBERS; i++) {
        bad.Requesters[i] = __PciRequester((uint16_t)(0x0100 + i));
    }
    bad.RequesterCount = DMA_DOMAIN_MAX_MEMBERS + 1;
    assert(ScDmaDomainCreate(handle, &bad, &id) == OS_EINVALPARAMS);
    bad = request; bad.DeviceCount = 0;
    assert(ScDmaDomainCreate(handle, &bad, &id) == OS_EINVALPARAMS);
    bad = request; bad.DeviceCount = DMA_DOMAIN_MAX_MEMBERS + 1;
    assert(ScDmaDomainCreate(handle, &bad, &id) == OS_EINVALPARAMS);
    bad = request; bad.Devices[1] = 1701;
    assert(ScDmaDomainCreate(handle, &bad, &id) == OS_EINVALPARAMS);
    assert(strstr(g_lastBoundError, "DMAManagerPrepareDomain: invalid request") != NULL);
    g_failCopy = 0;
    assert(ScDmaDomainCreate(handle, &request, &id) == OS_EINVALPARAMS);
    assert(strstr(g_lastBoundError, "ScDmaDomainCreate: MemorySpaceCopyFromUser") != NULL);
    g_failCopy = -1;
    assert(ScDmaDomainCreate(UUID_INVALID, &request, &id) != OS_EOK);
    assert(g_fakeWaitCalls == 0 && manager->NextDomainID == 1);
    __ExpectNoDomain(manager, sim, &id);

    // Unit start did not finish in time.
    g_fakeWaitStatus = OS_ETIMEOUT;
    assert(ScDmaDomainCreate(handle, &request, &id) == OS_ETIMEOUT);
    assert(g_fakeWaitCalls == 1);
    g_fakeWaitStatus = OS_EOK;

    // Refused routes and requesters on two units.
    bad = request; bad.Requesters[0] = __PciRequester(0x0300);
    assert(ScDmaDomainCreate(handle, &bad, &id) == OS_ENOTSUPPORTED);
    bad = request; bad.Requesters[0] = __PciRequester(0x0400);
    assert(ScDmaDomainCreate(handle, &bad, &id) == OS_ENOENT);
    bad = __DomainRequest(twoUnits, 2, devices, 2);
    assert(ScDmaDomainCreate(handle, &bad, &id) == OS_ENOTSUPPORTED);

    // A limit that leaves no room above 1 MiB.
    bad = request; bad.AddressLimit = 0x100000;
    assert(ScDmaDomainCreate(handle, &bad, &id) == OS_ENOTSUPPORTED);

    // Two requesters with the same hardware ID, and an invalid device, are
    // refused when the domain itself is created.
    bad = __DomainRequest((const uint16_t[]) { 0x0100, 0x0101 }, 2, devices, 1);
    assert(ScDmaDomainCreate(handle, &bad, &id) == OS_EINVALPARAMS);
    bad = request; bad.Devices[0] = UUID_INVALID;
    assert(ScDmaDomainCreate(handle, &bad, &id) == OS_EINVALPARAMS);
    __ExpectNoDomain(manager, sim, &id);
    __ExpectNoDomain(manager, otherSim, &id);
}

// Calls ScDmaDomainCreate with a requester or window list that must be refused.
// The call must log exactly one error line that holds expected, and must
// neither wait for the units nor take a domain ID.
static void
__ExpectListRefused(
    _In_ DMAManager_t*                  manager,
    _In_ uuid_t                         handle,
    _In_ const OSDmaDomainParameters_t* request,
    _In_ const char*                    expected)
{
    OSDmaDomainId_t id = { 0 };
    uint64_t        nextID = manager->NextDomainID;
    int             waits = g_fakeWaitCalls;
    int             lines = 0;

    g_boundErrorHistory[0] = '\0';
    assert(ScDmaDomainCreate(handle, request, &id) == OS_EINVALPARAMS);
    for (const char* c = g_boundErrorHistory; *c != '\0'; c++) {
        lines += *c == '\n';
    }
    assert(lines == 1);
    assert(strstr(g_boundErrorHistory, expected) != NULL);
    assert(g_fakeWaitCalls == waits && manager->NextDomainID == nextID && id.Value == 0);
}

// The requester entries of a request: each kind of bad entry is refused with one
// log line that names the entry and the reason. A valid path reaches the
// architecture hook unchanged.
static void
__TestDomainRequesters(DMAManager_t* manager, uuid_t handle, DMAIOMMUSim_t* sim, DMAIOMMUSim_t* otherSim)
{
    const uint16_t          one[] = { 0x0108 };
    const uint16_t          twins[] = { 0x0108, 0x0108 };
    const uuid_t            devices[] = { 1700 };
    OSDmaDomainId_t         id = { 0 };
    OSDmaDomainParameters_t request;
    OSDmaDomainParameters_t behindBridge;
    OSDmaDomainParameters_t bad;

    __ResetDomainCallFakes(sim, otherSim);
    request = __DomainRequest(one, 1, devices, 1);

    // The same function behind the bridge 00:02.1.
    behindBridge = request;
    behindBridge.Requesters[0].RootBus = 0;
    behindBridge.Requesters[0].PathLength = 2;
    behindBridge.Requesters[0].Path[0] = 0x11;
    behindBridge.Requesters[0].Path[1] = 0x08;

    // The kind, the reserved bytes and the requester ID.
    bad = request; bad.Requesters[0].Kind = 4;
    __ExpectListRefused(manager, handle, &bad, "requester 0 of manager");
    __ExpectListRefused(manager, handle, &bad, "its kind is unknown: kind 4, segment 0, ID 0x108");
    bad = request; bad.Requesters[0].Reserved[0] = 1;
    __ExpectListRefused(manager, handle, &bad, "a reserved byte is not zero");
    bad = request; bad.Requesters[0].Reserved[1] = 1;
    __ExpectListRefused(manager, handle, &bad, "a reserved byte is not zero");
    bad = behindBridge; bad.Requesters[0].Id = 0x10108;
    __ExpectListRefused(manager, handle, &bad, "its requester ID is wider than 16 bits");
    bad = __DomainRequest(twins, 2, devices, 1);
    __ExpectListRefused(manager, handle, &bad, "requester 1 of manager");
    __ExpectListRefused(manager, handle, &bad, "it repeats an earlier entry");

    // The length of the path and its unused steps.
    bad = request; bad.Requesters[0].PathLength = 0; bad.Requesters[0].Path[0] = 0;
    __ExpectListRefused(manager, handle, &bad, "it has no path");
    bad = request; bad.Requesters[0].PathLength = DMA_PCI_PATH_MAX + 1;
    __ExpectListRefused(manager, handle, &bad, "its path is too long");
    __ExpectListRefused(manager, handle, &bad, "root bus 0x1, path of 9 steps");
    bad = request; bad.Requesters[0].Path[1] = 0x08;
    __ExpectListRefused(manager, handle, &bad, "an unused path step is not zero");
    bad = behindBridge; bad.Requesters[0].Path[DMA_PCI_PATH_MAX - 1] = 0x08;
    __ExpectListRefused(manager, handle, &bad, "an unused path step is not zero");

    // The last step is the function, and only a function without a bridge
    // above it is on the root bus.
    bad = request; bad.Requesters[0].Path[0] = 0x09;
    __ExpectListRefused(manager, handle, &bad, "its path does not end at the function");
    bad = behindBridge; bad.Requesters[0].Path[0] = 0x08; bad.Requesters[0].Path[1] = 0x11;
    __ExpectListRefused(manager, handle, &bad, "its path does not end at the function");
    bad = request; bad.Requesters[0].RootBus = 0;
    __ExpectListRefused(manager, handle, &bad, "its path has no bridge but starts on another bus");
    bad = behindBridge; bad.Requesters[0].RootBus = 1;
    __ExpectListRefused(manager, handle, &bad, "its path has a bridge but starts on the bus of the function");

    // An unused entry is zero in every field.
    bad = request; bad.Requesters[1].Kind = DMA_REQUESTER_PCI;
    __ExpectListRefused(manager, handle, &bad, "requester 1 of manager");
    __ExpectListRefused(manager, handle, &bad, "an unused entry is not zero");
    bad = request; bad.Requesters[1].Segment = 1;
    __ExpectListRefused(manager, handle, &bad, "an unused entry is not zero");
    bad = request; bad.Requesters[1].RootBus = 1;
    __ExpectListRefused(manager, handle, &bad, "an unused entry is not zero");
    bad = request; bad.Requesters[1].PathLength = 1;
    __ExpectListRefused(manager, handle, &bad, "an unused entry is not zero");
    bad = request; bad.Requesters[1].Path[0] = 1;
    __ExpectListRefused(manager, handle, &bad, "an unused entry is not zero");
    bad = request; bad.Requesters[1].Path[DMA_PCI_PATH_MAX - 1] = 1;
    __ExpectListRefused(manager, handle, &bad, "an unused entry is not zero");
    bad = request; bad.Requesters[1].Reserved[0] = 1;
    __ExpectListRefused(manager, handle, &bad, "a reserved byte is not zero");
    bad = request; bad.Requesters[DMA_DOMAIN_MAX_MEMBERS - 1].Id = 1;
    __ExpectListRefused(manager, handle, &bad, "requester 31 of manager");

    // The hook gets the path of the request: no bridge, one bridge, and as
    // many bridges as a path can hold.
    assert(ScDmaDomainCreate(handle, &request, &id) == OS_EOK);
    assert(!memcmp(&g_fakeRequester, &request.Requesters[0], sizeof(g_fakeRequester)));
    assert(ScDmaDomainDestroy(handle, &id) == OS_EOK);
    assert(ScDmaDomainCreate(handle, &behindBridge, &id) == OS_EOK);
    assert(!memcmp(&g_fakeRequester, &behindBridge.Requesters[0], sizeof(g_fakeRequester)));
    assert(ScDmaDomainDestroy(handle, &id) == OS_EOK);
    for (uint32_t i = 0; i < DMA_PCI_PATH_MAX - 1; i++) {
        behindBridge.Requesters[0].Path[i] = (uint8_t)(0x10 + i);
    }
    behindBridge.Requesters[0].Path[DMA_PCI_PATH_MAX - 1] = 0x08;
    behindBridge.Requesters[0].PathLength = DMA_PCI_PATH_MAX;
    assert(ScDmaDomainCreate(handle, &behindBridge, &id) == OS_EOK);
    assert(!memcmp(&g_fakeRequester, &behindBridge.Requesters[0], sizeof(g_fakeRequester)));
    assert(ScDmaDomainDestroy(handle, &id) == OS_EOK);
    assert(manager->DomainCount == 0);
}

// Creates a domain for requester 0x0100 and hands out 4 KiB device addresses
// until none is left. Every address must stay outside the passed windows.
// Returns how many addresses were handed out, and destroys the domain again.
static uint32_t
__CountFreeGranules(
    _In_ DMAManager_t*                  manager,
    _In_ uuid_t                         handle,
    _In_ const OSDmaDomainParameters_t* request)
{
    static DMAIOVAAllocation_t* allocations[257];
    DMAIOVARequest_t            granule = { .Length = 0x1000, .Limit = __IOVA_LAST };
    DMATranslatedDomain_t*      domain;
    OSDmaDomainId_t             id = { 0 };
    uint32_t                    count = 0;

    assert(ScDmaDomainCreate(handle, request, &id) == OS_EOK);
    domain = __FindDomain(manager, id.Value);
    assert(domain != NULL);
    while (DMAIOVAAllocate(domain->AddressSpace->Translated.Allocator, &granule, &allocations[count]) == OS_EOK) {
        const DMAIOVARange_t* range = DMAIOVAAllocationRange(allocations[count]);

        for (uint32_t i = 0; i < request->WindowCount; i++) {
            const struct PciAddressWindow* window = &request->Windows[i];

            assert(range->Last < window->BusBase || range->First > window->BusBase + window->Length - 1);
        }
        count++;
        assert(count <= 256);
    }

    for (uint32_t i = 0; i < count; i++) {
        assert(DMAIOVAAllocationRelease(&allocations[i]) == OS_EOK);
    }
    assert(ScDmaDomainDestroy(handle, &id) == OS_EOK);
    return count;
}

// The memory windows that deviced passes: each kind of bad entry is refused
// with one log line that names it, the limit holds, duplicates are refused,
// an empty list is accepted, and every passed window stays out of the device
// addresses of the domain.
static void
__TestDomainWindows(DMAManager_t* manager, uuid_t handle, DMAIOMMUSim_t* sim, DMAIOMMUSim_t* otherSim)
{
    const uint16_t          one[] = { 0x0100 };
    const uuid_t            devices[] = { 1700 };
    OSDmaDomainParameters_t request;
    OSDmaDomainParameters_t bad;

    __ResetDomainCallFakes(sim, otherSim);
    request = __DomainRequest(one, 1, devices, 1);

    // One bad entry each. Window 0 is at 0x180000, window 1 at 0x40000000.
    bad = request; bad.WindowCount = DMA_DOMAIN_MAX_WINDOWS + 1;
    __ExpectListRefused(manager, handle, &bad, "lists 33 windows, at most 32 are allowed");
    bad = request; bad.Windows[0].Space = PciAddressIo;
    __ExpectListRefused(manager, handle, &bad, "window 0 of manager");
    __ExpectListRefused(manager, handle, &bad, "it is not a memory window: space 1");
    bad = request; bad.Windows[1].Space = 0;
    __ExpectListRefused(manager, handle, &bad, "window 1 of manager");
    bad = request; bad.Windows[1].Space = PciAddressMemory64 + 1;
    __ExpectListRefused(manager, handle, &bad, "it is not a memory window: space 4");
    bad = request; bad.Windows[0].Attributes = 0x1;
    __ExpectListRefused(manager, handle, &bad, "window 0 of manager");
    __ExpectListRefused(manager, handle, &bad, "it has unknown attributes: space 2, attributes 0x1");
    bad = request; bad.Windows[1].Length = 0;
    __ExpectListRefused(manager, handle, &bad, "window 1 of manager");
    __ExpectListRefused(manager, handle, &bad, "its length is zero");
    bad = request; bad.Windows[1].BusBase = UINT64_MAX - 0xFFFF;
    __ExpectListRefused(manager, handle, &bad, "it wraps past the end of the bus addresses");
    bad = request; bad.Windows[1].PhysicalBase = UINT64_MAX - 0xFFFF;
    __ExpectListRefused(manager, handle, &bad, "it wraps past the end of the CPU addresses");
    bad = request; bad.Windows[1] = bad.Windows[0];
    __ExpectListRefused(manager, handle, &bad, "window 1 of manager");
    __ExpectListRefused(manager, handle, &bad, "it repeats an earlier entry");
    bad = request; bad.Windows[2] = bad.Windows[0];
    __ExpectListRefused(manager, handle, &bad, "window 2 of manager");
    __ExpectListRefused(manager, handle, &bad, "an unused entry is not zero");
    bad = request; bad.Windows[DMA_DOMAIN_MAX_WINDOWS - 1].Space = PciAddressMemory32;
    __ExpectListRefused(manager, handle, &bad, "window 31 of manager");

    // A window that ends on the last bus and CPU address does not wrap.
    bad = request; bad.Windows[1].BusBase = UINT64_MAX - 0xFFFFF; bad.Windows[1].PhysicalBase = UINT64_MAX - 0xFFFFF;
    assert(__CountFreeGranules(manager, handle, &bad) == 255);

    // Up to DMA_DOMAIN_MAX_WINDOWS different entries are accepted. These
    // overlap one another, so the layout merges them into 0x100000-0x120fff.
    bad = request;
    bad.WindowCount = DMA_DOMAIN_MAX_WINDOWS;
    for (uint32_t i = 0; i < DMA_DOMAIN_MAX_WINDOWS; i++) {
        bad.Windows[i] = (struct PciAddressWindow) { .Space = PciAddressMemory32,
            .BusBase = 0x100000 + i * 0x1000ULL, .PhysicalBase = 0x100000 + i * 0x1000ULL, .Length = 0x2000 };
    }
    assert(__CountFreeGranules(manager, handle, &bad) == 256 - 0x21);

    // An empty list is accepted, and the whole range is handed out.
    bad = request; bad.WindowCount = 0; memset(bad.Windows, 0, sizeof(bad.Windows));
    assert(__CountFreeGranules(manager, handle, &bad) == 256);

    // Every passed window stays free: a 32-bit window, a prefetchable 64-bit
    // window, one at the end of the range and one above it. A window with the
    // same bus addresses at another CPU address, as a second root can have,
    // is not a repeat and is accepted.
    bad = request;
    bad.WindowCount = 5;
    bad.Windows[0] = (struct PciAddressWindow) { .Space = PciAddressMemory32,
        .BusBase = 0x120000, .PhysicalBase = 0x80120000, .Length = 0x1000 };
    bad.Windows[1] = (struct PciAddressWindow) { .Space = PciAddressMemory64,
        .Attributes = PCI_WINDOW_PREFETCHABLE, .BusBase = 0x150000, .PhysicalBase = 0x150000, .Length = 0x3000 };
    bad.Windows[2] = (struct PciAddressWindow) { .Space = PciAddressMemory32,
        .BusBase = 0x1F0000, .PhysicalBase = 0x1F0000, .Length = 0x10000 };
    bad.Windows[3] = (struct PciAddressWindow) { .Space = PciAddressMemory64,
        .BusBase = 0x40000000, .PhysicalBase = 0x40000000, .Length = 0x100000 };
    bad.Windows[4] = bad.Windows[0];
    bad.Windows[4].PhysicalBase = 0x90120000;
    assert(__CountFreeGranules(manager, handle, &bad) == 256 - 1 - 3 - 16);
    assert(manager->DomainCount == 0);
}

// The reserved ranges of the unit stay out of the device addresses of a
// domain. The unit has one range inside the domain bounds and one above them.
static void
__TestUnitReservedRanges(DMAManager_t* manager, uuid_t handle, DMAIOMMUSim_t* otherSim)
{
    const uint16_t          one[] = { 0x0100 };
    const uuid_t            devices[] = { 1700 };
    DMAIOMMUSimConfig_t     config = {
        .Unit = { .Granularity = 4096, .AddressLimit = __IOVA_LAST, .PhysicalLimit = UINT64_MAX,
                  .CompletionTimeoutNs = 100, .ReservedRangeCount = 2,
                  .ReservedRanges = { { 0xFEE00000, 0xFEEFFFFF }, { 0x140000, 0x142FFF } } },
        .QueueCapacity = 128
    };
    DMAIOVARequest_t        below = { .Length = 0x40000, .Limit = __IOVA_LAST };
    DMAIOVARequest_t        granule = { .Length = 0x1000, .Limit = __IOVA_LAST };
    DMAIOVAAllocation_t*    first = NULL;
    DMAIOVAAllocation_t*    second = NULL;
    DMAIOMMUSim_t*          sim = NULL;
    OSDmaDomainId_t         id = { 0 };
    DMATranslatedDomain_t*  domain;
    OSDmaDomainParameters_t request;

    assert(DMAIOMMUSimCreate(&config, &sim) == OS_EOK);
    __ResetDomainCallFakes(sim, otherSim);
    request = __DomainRequest(one, 1, devices, 1);
    request.WindowCount = 0;
    memset(request.Windows, 0, sizeof(request.Windows));
    assert(__CountFreeGranules(manager, handle, &request) == 256 - 3);

    // Fill the space below the range. The next address lies right above it.
    assert(ScDmaDomainCreate(handle, &request, &id) == OS_EOK);
    domain = __FindDomain(manager, id.Value);
    assert(domain != NULL);
    assert(DMAIOVAAllocate(domain->AddressSpace->Translated.Allocator, &below, &first) == OS_EOK);
    assert(DMAIOVAAllocationRange(first)->First == 0x100000);
    assert(DMAIOVAAllocate(domain->AddressSpace->Translated.Allocator, &granule, &second) == OS_EOK);
    assert(DMAIOVAAllocationRange(second)->First == 0x143000);
    assert(DMAIOVAAllocationRelease(&second) == OS_EOK);
    assert(DMAIOVAAllocationRelease(&first) == OS_EOK);
    assert(ScDmaDomainDestroy(handle, &id) == OS_EOK);

    // A window that overlaps the range is kept out together with it.
    request.WindowCount = 1;
    request.Windows[0] = (struct PciAddressWindow) { .Space = PciAddressMemory32,
        .BusBase = 0x142000, .PhysicalBase = 0x142000, .Length = 0x3000 };
    assert(__CountFreeGranules(manager, handle, &request) == 256 - 5);
    assert(manager->DomainCount == 0);
    assert(DMAIOMMUSimDestroy(&sim) == OS_EOK);
}

// The normal life of one domain: create, register, refusals on it, overlap,
// destroy while in use, remove and destroy.
static void
__TestDomainLife(DMAManager_t* manager, uuid_t handle, DMAIOMMUSim_t* sim, DMAIOMMUSim_t* otherSim)
{
    const uint16_t                        one[] = { 0x0100 };
    const uuid_t                          devices[] = { 1700 };
    OSDmaDomainParameters_t               request = __DomainRequest(one, 1, devices, 1);
    OSDmaTranslatedAttachmentParameters_t member;
    OSDmaTranslatedAttachmentParameters_t bad;
    OSDmaAttachmentId_t                   attachment = { 0 };
    OSDmaAttachmentId_t                   untouched = { 99 };
    OSDmaDomainId_t                       id = { 0 };
    OSDmaDomainId_t                       unknown = { 1000 };
    DMATranslatedDomain_t*                domain;
    DMAIOVAAllocation_t*                  first = NULL;
    DMAIOVAAllocation_t*                  second = NULL;
    DMAIOVARequest_t                      half = { .Length = 0x80000, .Limit = __IOVA_LAST };
    DMAIOMMUSimStats_t                    stats;
    uint64_t                              expected = manager->NextDomainID;

    __ResetDomainCallFakes(sim, otherSim);
    assert(ScDmaDomainCreate(handle, &request, &id) == OS_EOK);
    assert(id.Value == expected && g_fakeWaitCalls == 1);

    domain = __FindDomain(manager, id.Value);
    assert(domain != NULL && domain->CallState == DMADomainCallIdle);
    assert(domain->ConnectionState == DMAConnectionConnected);
    assert(domain->RequesterGroup == (id.Value | DMA_DOMAIN_REQUESTER_GROUP_BIT));
    assert(domain->AddressLimit == __IOVA_LAST && domain->Host == 1);
    assert(domain->HardwareIDCount == 1 && domain->HardwareIDs[0] == 0x10);
    assert(domain->DeviceCount == 1 && domain->Devices[0] == 1700);
    DMAIOMMUSimSnapshot(sim, &stats);
    assert(stats.InstalledHardwareIDs == 1);

    // The domain hands out addresses from 1 MiB, and never the window at
    // 0x180000. Half the space fits below the window. The rest above it is
    // one granule too short for a second half.
    assert(DMAIOVAAllocate(domain->AddressSpace->Translated.Allocator, &half, &first) == OS_EOK);
    assert(DMAIOVAAllocationRange(first)->First == 0x100000);
    assert(DMAIOVAAllocate(domain->AddressSpace->Translated.Allocator, &half, &second) == OS_ENOENT);
    assert(DMAIOVAAllocationRelease(&first) == OS_EOK);

    // Registration refusals leave the domain usable.
    bad = __MemberRequest(id.Value, 1700); bad.Version = 2;
    assert(ScDmaAttachmentRegisterTranslated(handle, &bad, &attachment) == OS_EINVALPARAMS);
    bad = __MemberRequest(unknown.Value, 1700);
    assert(ScDmaAttachmentRegisterTranslated(handle, &bad, &attachment) == OS_ENOENT);
    bad = __MemberRequest(id.Value, 1799);
    assert(ScDmaAttachmentRegisterTranslated(handle, &bad, &attachment) == OS_EINVALPARAMS);
    g_boundCopyOverride = __FailCopyToUser;
    member = __MemberRequest(id.Value, 1700);
    assert(ScDmaAttachmentRegisterTranslated(handle, &member, &attachment) == OS_EINVALPARAMS);
    g_boundCopyOverride = NULL;
    assert(attachment.Value == 0 && domain->Members == 0 && domain->CallState == DMADomainCallIdle);

    // Calls on the domain are refused while a registration holds it.
    g_overlapManager = handle;
    g_overlapDomain = id.Value;
    g_overlapRuns = 0;
    g_boundCopyHook = __OverlapDuringRegistration;
    assert(ScDmaAttachmentRegisterTranslated(handle, &member, &attachment) == OS_EOK);
    assert(g_overlapRuns == 1 && attachment.Value != 0);
    assert(domain->Members == 1 && domain->CallState == DMADomainCallIdle);

    // A domain with a registered device cannot be destroyed. The call ends,
    // and the domain can be used again.
    assert(ScDmaDomainDestroy(handle, &id) == OS_EBUSY);
    assert(domain->CallState == DMADomainCallIdle && manager->DomainCount == 1);
    assert(ScDmaAttachmentRegisterTranslated(handle, &member, &untouched) == OS_EOK);
    assert(untouched.Value == attachment.Value && domain->Members == 1);

    assert(ScDmaAttachmentRemove(handle, &attachment) == OS_EOK);
    __AckDomainEvents(manager);
    g_failCopy = 0;
    assert(ScDmaDomainDestroy(handle, &id) == OS_EINVALPARAMS);
    g_failCopy = -1;
    assert(ScDmaDomainDestroy(handle, &unknown) == OS_ENOENT);
    assert(ScDmaDomainDestroy(handle, &id) == OS_EOK);
    assert(manager->DomainCount == 0);
    assert(ScDmaDomainDestroy(handle, &id) == OS_ENOENT);
    DMAIOMMUSimSnapshot(sim, &stats);
    assert(stats.ReservedHardwareIDs == 0 && stats.InstalledHardwareIDs == 0);
}

// Several requesters and devices in one domain. The domain limit is the
// lowest of the request and every route. Both requesters sit below one root,
// whose windows the request lists once.
static void
__TestSharedDomain(DMAManager_t* manager, uuid_t handle, DMAIOMMUSim_t* sim, DMAIOMMUSim_t* otherSim)
{
    const uint16_t                        two[] = { 0x0108, 0x0100 };
    const uuid_t                          devices[] = { 1702, 1701 };
    OSDmaDomainParameters_t               request = __DomainRequest(two, 2, devices, 2);
    OSDmaTranslatedAttachmentParameters_t member;
    OSDmaAttachmentId_t                   attachments[2] = { { 0 }, { 0 } };
    OSDmaDomainId_t                       id = { 0 };
    DMATranslatedDomain_t*                domain;

    __ResetDomainCallFakes(sim, otherSim);
    request.AddressLimit = 0x1DFFFF;
    assert(ScDmaDomainCreate(handle, &request, &id) == OS_EOK);
    domain = __FindDomain(manager, id.Value);
    assert(domain != NULL && domain->AddressLimit == 0x1BFFFF);
    assert(domain->HardwareIDCount == 2 && domain->HardwareIDs[0] == 0x10 && domain->HardwareIDs[1] == 0x11);

    for (int i = 0; i < 2; i++) {
        member = __MemberRequest(id.Value, devices[i]);
        member.AddressLimit = 0x1BFFFF;
        assert(ScDmaAttachmentRegisterTranslated(handle, &member, &attachments[i]) == OS_EOK);
    }
    assert(domain->Members == 2);

    // The second domain of a requester is refused while the first holds it.
    request = __DomainRequest(&two[1], 1, (const uuid_t[]) { 1703 }, 1);
    assert(ScDmaDomainCreate(handle, &request, &(OSDmaDomainId_t) { 0 }) == OS_EBUSY);

    for (int i = 0; i < 2; i++) {
        assert(ScDmaAttachmentRemove(handle, &attachments[i]) == OS_EOK);
    }
    __AckDomainEvents(manager);
    assert(ScDmaDomainDestroy(handle, &id) == OS_EOK);
}

// The address limit of a domain member. The attachment keeps the lower of
// the limit in the registration and the limit of the domain. The first device
// repeats the failed boot: the domain request and the registration both carry
// UINT64_MAX, and the route of 0x0108 lowers the domain to 0x1BFFFF. The
// second device asks for 0x17FFFF, which is below the domain's limit.
static void
__TestMemberLimits(DMAManager_t* manager, uuid_t handle, DMAIOMMUSim_t* sim, DMAIOMMUSim_t* otherSim,
                   MSContextSecurity_t* service, MSContextSecurity_t* driver)
{
    const uint16_t                        two[] = { 0x0108, 0x0100 };
    const uuid_t                          devices[] = { 1704, 1705 };
    OSDmaDomainParameters_t               request = __DomainRequest(two, 2, devices, 2);
    OSDmaTranslatedAttachmentParameters_t member;
    OSDmaAttachmentId_t                   attachments[2] = { { 0 }, { 0 } };
    OSDmaAttachmentId_t                   repeat = { 0 };
    OSDmaAttachmentId_t                   untouched = { 99 };
    OSDmaDomainId_t                       id = { 0 };
    DMATranslatedDomain_t*                domain;
    OSDmaBindingResult_t                  bindings[2];
    uuid_t                                contextHandles[2];
    SHMDeviceContext_t*                   contexts[2];
    DMAIOVAAllocation_t*                  low = NULL;
    DMAIOVARequest_t                      lowRange = { .Length = 0x80000, .Limit = __IOVA_LAST };
    paddr_t                               page = 0x100000000ULL;
    struct OSDmaMapParameters             map = { .Offset = 0, .Length = 4096,
                                                  .Direction = DMAToDevice, .Flags = DMA_MAP_REQUIRE_DIRECT };
    struct OSDmaMappingResult             mapping;

    __ResetDomainCallFakes(sim, otherSim);
    assert(request.AddressLimit == UINT64_MAX);
    assert(ScDmaDomainCreate(handle, &request, &id) == OS_EOK);
    domain = __FindDomain(manager, id.Value);
    assert(domain != NULL && domain->AddressLimit == 0x1BFFFF);

    // A limit above the domain's limit is not an error. The attachment keeps
    // the domain's limit, so the same request again is a repeat registration.
    member = __MemberRequest(id.Value, devices[0]);
    member.AddressLimit = UINT64_MAX;
    assert(ScDmaAttachmentRegisterTranslated(handle, &member, &attachments[0]) == OS_EOK);
    assert(__FindTestAttachment(manager, attachments[0].Value)->Configuration.AddressLimit == 0x1BFFFF);
    assert(ScDmaAttachmentRegisterTranslated(handle, &member, &repeat) == OS_EOK);
    assert(repeat.Value == attachments[0].Value && domain->Members == 1);

    // A limit below the domain's limit is kept as it is. Asking again with a
    // limit that ends at the domain's limit is another setup for the device.
    member = __MemberRequest(id.Value, devices[1]);
    member.AddressLimit = 0x17FFFF;
    assert(ScDmaAttachmentRegisterTranslated(handle, &member, &attachments[1]) == OS_EOK);
    assert(__FindTestAttachment(manager, attachments[1].Value)->Configuration.AddressLimit == 0x17FFFF);
    assert(ScDmaAttachmentRegisterTranslated(handle, &member, &repeat) == OS_EOK);
    assert(repeat.Value == attachments[1].Value && domain->Members == 2);
    member.AddressLimit = UINT64_MAX;
    assert(ScDmaAttachmentRegisterTranslated(handle, &member, &untouched) == OS_EBUSY);
    assert(untouched.Value == 99 && domain->Members == 2);

    // Contexts opened without a limit of their own get the attachment's limit.
    for (int i = 0; i < 2; i++) {
        bindings[i] = __BindAttachment(manager, &(OSDmaBindParameters_t) {
            .Attachment = attachments[i].Value, .Principal = driver->GlobalHandleID, .RequestId = 1 });
    }
    g_current = driver;
    for (int i = 0; i < 2; i++) {
        contexts[i] = __OpenLimitedTranslatedContext(bindings[i], UINT64_MAX, &contextHandles[i]);
        assert(contexts[i]->AddressSpace == domain->AddressSpace);
    }
    assert(contexts[0]->AddressLimit == 0x1BFFFF && contexts[1]->AddressLimit == 0x17FFFF);

    // Fill the domain from 1 MiB up to 0x17FFFF. The only free addresses left
    // are above the window at 0x180000. The device with the lower limit cannot
    // reach them. The other device gets an address at most at 0x1BFFFF.
    assert(DMAIOVAAllocate(domain->AddressSpace->Translated.Allocator, &lowRange, &low) == OS_EOK);
    assert(DMAIOVAAllocationRange(low)->First == 0x100000 && DMAIOVAAllocationRange(low)->Last == 0x17FFFF);
    __CreateBuffer(&page, 1, 0, 4096, SHM_COMMIT);
    __RegisterTestBuffer();
    assert(ScDmaMapShm(contextHandles[1], g_buffer->ID, &map, &mapping) == OS_ENOENT);
    assert(ScDmaMapShm(contextHandles[0], g_buffer->ID, &map, &mapping) == OS_EOK);
    assert(mapping.SegmentCount == 1 && mapping.InlineSegment.Length == 4096);
    assert(mapping.InlineSegment.Address >= 0x181000 && mapping.InlineSegment.Address + 4095 <= 0x1BFFFF);

    assert(ScResourceRelease(mapping.Handle) == OS_EOK);
    assert(DestroyHandle(g_buffer->ID) == OS_EOK);
    for (int i = 0; i < 2; i++) {
        assert(ScResourceRelease(contextHandles[i]) == OS_EOK);
        assert(DestroyHandle(bindings[i].Handle) == OS_EOK);
    }
    __Drain();
    assert(g_buffer == NULL);
    assert(DMAIOVAAllocationRelease(&low) == OS_EOK);
    g_current = service;
    __AckDomainEvents(manager);
    for (int i = 0; i < 2; i++) {
        assert(ScDmaAttachmentRemove(handle, &attachments[i]) == OS_EOK);
    }
    __AckDomainEvents(manager);
    assert(ScDmaDomainDestroy(handle, &id) == OS_EOK);
}

// Failures after the domain was created undo it, so the requester can be
// used again.
static void
__TestDomainCreateUndo(DMAManager_t* manager, uuid_t handle, DMAIOMMUSim_t* sim, DMAIOMMUSim_t* otherSim)
{
    const uint16_t          one[] = { 0x0100 };
    const uuid_t            devices[] = { 1700 };
    OSDmaDomainParameters_t request = __DomainRequest(one, 1, devices, 1);
    OSDmaDomainId_t         id = { 0 };
    DMAIOMMUSimControl_t    control = { 0 };

    // The ID cannot be copied out.
    __ResetDomainCallFakes(sim, otherSim);
    g_boundCopyOverride = __FailCopyToUser;
    assert(ScDmaDomainCreate(handle, &request, &id) == OS_EINVALPARAMS);
    g_boundCopyOverride = NULL;
    assert(strstr(g_lastBoundError, "ScDmaDomainCreate: MemorySpaceCopyToUser") != NULL);
    __ExpectNoDomain(manager, sim, &id);

    // The unit refuses to connect the hardware ID.
    control.FailurePoint = DMAIOMMUSimFailureConnectEntry;
    control.FailureStatus = OS_EUNKNOWN;
    assert(DMAIOMMUSimSetControl(sim, &control) == OS_EOK);
    assert(ScDmaDomainCreate(handle, &request, &id) == OS_EUNKNOWN);
    assert(strstr(g_lastBoundError, "DMAManagerPrepareDomain: DMATranslatedDomainConnect") != NULL);
    __ExpectNoDomain(manager, sim, &id);

    // The same requester works again afterwards.
    assert(ScDmaDomainCreate(handle, &request, &id) == OS_EOK);
    assert(ScDmaDomainDestroy(handle, &id) == OS_EOK);
}

// Connect and the cleanup after it both time out. The domain stays behind
// with its hardware ID reserved. No system call can reach it, and a new
// domain for the same requester is refused.
static void
__TestLeftoverDomain(DMAManager_t* manager, uuid_t handle, DMAIOMMUSim_t* sim, DMAIOMMUSim_t* otherSim)
{
    const uint16_t          one[] = { 0x0100 };
    const uuid_t            devices[] = { 1700 };
    OSDmaDomainParameters_t request = __DomainRequest(one, 1, devices, 1);
    OSDmaDomainId_t         id = { 0 };
    OSDmaDomainId_t         leftoverID;
    DMAIOMMUSimControl_t    control = { .CompletionDelayNs = 150 };
    DMATranslatedDomain_t*  leftover;
    DMATranslatedDomain_t*  found = NULL;
    oserr_t                 status;

    __ResetDomainCallFakes(sim, otherSim);
    leftoverID.Value = manager->NextDomainID;
    assert(DMAIOMMUSimSetControl(sim, &control) == OS_EOK);
    assert(ScDmaDomainCreate(handle, &request, &id) == OS_ETIMEOUT);
    assert(strstr(g_lastBoundError, "__DiscardCreatedDomain: domain") != NULL);
    assert(id.Value == 0 && manager->DomainCount == 1);

    leftover = __FindDomain(manager, leftoverID.Value);
    assert(leftover != NULL && leftover->CallState == DMADomainCallRunning);
    assert(leftover->State == DMATranslatedDomainClosing);
    assert(DMATranslatedDomainBeginCall(manager, leftoverID.Value, &found) == OS_EBUSY && found == NULL);
    assert(ScDmaDomainDestroy(handle, &leftoverID) == OS_EBUSY);

    control.CompletionDelayNs = 0;
    assert(DMAIOMMUSimSetControl(sim, &control) == OS_EOK);
    assert(ScDmaDomainCreate(handle, &request, &id) == OS_EBUSY && id.Value == 0);

    // Clean up behind the test's back. The kernel itself never does this.
    do {
        assert(DMAIOMMUSimAdvance(sim, 1000) == OS_EOK);
        status = DMATranslatedDomainDestroy(&leftover);
    } while (status == OS_ETIMEOUT);
    assert(status == OS_EOK && manager->DomainCount == 0);
}

static void
__TestDeviceTreeRequesters(
    _In_ DMAManager_t*  manager,
    _In_ uuid_t         handle,
    _In_ DMAIOMMUSim_t* sim,
    _In_ DMAIOMMUSim_t* otherSim)
{
    OSDmaDomainParameters_t base;
    OSDmaDomainParameters_t bad;
    OSDmaDomainId_t         id = { 0 };
    DMATranslatedDomain_t*  domain;

    __ResetDomainCallFakes(sim, otherSim);
    memset(&base, 0, sizeof(base));
    base.Version = DMA_ATTACHMENT_VERSION;
    base.Host = 1;
    base.RequesterCount = 1;
    base.DeviceCount = 1;
    base.AddressLimit = UINT64_MAX;
    base.Requesters[0] = (OSDmaRequester_t) { .Kind = DMA_REQUESTER_DEVICE_TREE, .Id = 100 };
    base.Devices[0] = 1700;

    // Device Tree requesters cannot carry PCI root windows, nonzero segments,
    // invalid phandles or a PCI path, or be mixed with PCI requesters.
    bad = base;
    bad.WindowCount = 1;
    bad.Windows[0] = g_fakeWindows[0];
    assert(ScDmaDomainCreate(handle, &bad, &id) == OS_EINVALPARAMS);

    bad = base;
    bad.Requesters[0].Segment = 1;
    __ExpectListRefused(manager, handle, &bad, "a Device Tree node cannot have a segment");

    bad = base;
    bad.Requesters[0].Id = 0;
    __ExpectListRefused(manager, handle, &bad, "its phandle is invalid");

    bad = base;
    bad.Requesters[0].Id = UINT32_MAX;
    __ExpectListRefused(manager, handle, &bad, "its phandle is invalid");

    bad = base;
    bad.Requesters[0].RootBus = 1;
    __ExpectListRefused(manager, handle, &bad, "a Device Tree node cannot have a PCI path");

    bad = base;
    bad.Requesters[0].PathLength = 1;
    __ExpectListRefused(manager, handle, &bad, "a Device Tree node cannot have a PCI path");

    bad = base;
    bad.Requesters[0].Path[DMA_PCI_PATH_MAX - 1] = 1;
    __ExpectListRefused(manager, handle, &bad, "a Device Tree node cannot have a PCI path");

    bad = base;
    bad.RequesterCount = 2;
    bad.Requesters[1] = __PciRequester(0x0100);
    __ExpectListRefused(manager, handle, &bad, "its kind differs from the first requester");

    // Unknown route cache policy, mixed cache policies across requesters, and
    // unknown phandles are refused.
    bad = base;
    bad.Requesters[0].Id = 102;
    assert(ScDmaDomainCreate(handle, &bad, &id) == OS_ENOTSUPPORTED);

    bad = base;
    bad.RequesterCount = 2;
    bad.Requesters[1] = (OSDmaRequester_t) { .Kind = DMA_REQUESTER_DEVICE_TREE, .Id = 101 };
    assert(ScDmaDomainCreate(handle, &bad, &id) == OS_ENOTSUPPORTED);

    bad = base;
    bad.Requesters[0].Id = 999;
    assert(ScDmaDomainCreate(handle, &bad, &id) == OS_ENOENT);

    // A valid non-coherent Device Tree domain succeeds without PCI doorbells.
    assert(ScDmaDomainCreate(handle, &base, &id) == OS_EOK && id.Value != 0);
    domain = __FindDomain(manager, id.Value);
    assert(domain != NULL && domain->CachePolicy == SHMDeviceCacheNonCoherent);
    assert(ScDmaDomainDestroy(handle, &id) == OS_EOK);
    id.Value = 0;
    __ExpectNoDomain(manager, sim, &id);
}

static void
__TestAcpiRequesters(DMAManager_t* manager, uuid_t handle, DMAIOMMUSim_t* sim, DMAIOMMUSim_t* otherSim)
{
    OSDmaDomainParameters_t base = { 0 };
    OSDmaDomainParameters_t bad;
    OSDmaDomainId_t         id = { 0 };
    DMATranslatedDomain_t*  domain;

    __ResetDomainCallFakes(sim, otherSim);
    base.Version = DMA_ATTACHMENT_VERSION;
    base.Host = 1;
    base.RequesterCount = 1;
    base.DeviceCount = 1;
    base.AddressLimit = 0xFFFFFFFFFFULL;
    base.Requesters[0] = (OSDmaRequester_t) { .Kind = DMA_REQUESTER_ACPI };
    base.Devices[0] = 1800;
    strcpy(base.AcpiPath, "\\_SB_.USB3");

    // Validation rejections.
    bad = base;
    bad.AcpiPath[0] = 'U';
    assert(ScDmaDomainCreate(handle, &bad, &id) == OS_EINVALPARAMS);

    bad = base;
    bad.AcpiPath[DMA_ACPI_PATH_MAX - 1] = 'x';
    assert(ScDmaDomainCreate(handle, &bad, &id) == OS_EINVALPARAMS);

    bad = base;
    bad.RequesterCount = 2;
    bad.Requesters[1] = (OSDmaRequester_t) { .Kind = DMA_REQUESTER_ACPI };
    assert(ScDmaDomainCreate(handle, &bad, &id) == OS_EINVALPARAMS);

    bad = base;
    bad.WindowCount = 1;
    bad.Windows[0] = (struct PciAddressWindow) {
        .Space = PciAddressMemory32, .BusBase = 0x1000, .PhysicalBase = 0x1000, .Length = 0x1000
    };
    assert(ScDmaDomainCreate(handle, &bad, &id) == OS_EINVALPARAMS);

    bad = base;
    bad.Requesters[0].Segment = 1;
    __ExpectListRefused(manager, handle, &bad, "an ACPI device cannot have a segment");

    bad = base;
    bad.Requesters[0].Id = 5;
    __ExpectListRefused(manager, handle, &bad, "an ACPI device cannot have a numeric requester ID");

    bad = base;
    bad.Requesters[0].RootBus = 1;
    __ExpectListRefused(manager, handle, &bad, "an ACPI device cannot have a PCI path");

    // Non-ACPI requester must keep AcpiPath zeroed.
    bad = (OSDmaDomainParameters_t) { 0 };
    bad.Version = DMA_ATTACHMENT_VERSION;
    bad.Host = 1;
    bad.RequesterCount = 1;
    bad.DeviceCount = 1;
    bad.AddressLimit = 0xFFFFFFFFFFULL;
    bad.Requesters[0] = (OSDmaRequester_t) { .Kind = DMA_REQUESTER_DEVICE_TREE, .Id = 100 };
    bad.Devices[0] = 1801;
    bad.AcpiPath[0] = '\\';
    assert(ScDmaDomainCreate(handle, &bad, &id) == OS_EINVALPARAMS);

    // Valid multi-SID ACPI domain succeeds and connects all hardware IDs.
    g_fakeAcpiSim = sim;
    g_fakeAcpiIds[0] = 0x0DA0;
    g_fakeAcpiIds[1] = 0x0DA1;
    g_fakeAcpiIdCount = 2;
    g_fakeAcpiPolicy = SHMDeviceCacheNonCoherent;
    g_fakeAcpiLimit = 0xFFFFFFFFFFULL;
    g_fakeAcpiStatus = OS_EOK;
    assert(ScDmaDomainCreate(handle, &base, &id) == OS_EOK && id.Value != 0);
    domain = __FindDomain(manager, id.Value);
    assert(domain != NULL && domain->HardwareIDCount == 2);
    assert(domain->CachePolicy == SHMDeviceCacheNonCoherent);
    assert(ScDmaDomainDestroy(handle, &id) == OS_EOK);
    g_fakeAcpiStatus = OS_ENOENT;
    g_fakeAcpiIdCount = 0;
}

static void
__TestDomainSystemCalls(MSContextSecurity_t* service, MSContextSecurity_t* driver)
{
    DMAIOMMUSim_t* sim = __CreateIOMMUSim(4096);
    DMAIOMMUSim_t* otherSim = __CreateIOMMUSim(4096);
    DMAManager_t*  manager;
    uuid_t         handle;

    g_current = service;
    manager = __CreateManager(&handle);
    __TestDomainCreateRefusals(manager, handle, sim, otherSim);
    __TestDomainRequesters(manager, handle, sim, otherSim);
    __TestDeviceTreeRequesters(manager, handle, sim, otherSim);
    __TestAcpiRequesters(manager, handle, sim, otherSim);
    __TestDomainWindows(manager, handle, sim, otherSim);
    __TestUnitReservedRanges(manager, handle, otherSim);
    __TestDomainLife(manager, handle, sim, otherSim);
    __TestSharedDomain(manager, handle, sim, otherSim);
    __TestMemberLimits(manager, handle, sim, otherSim, service, driver);
    __TestDomainCreateUndo(manager, handle, sim, otherSim);
    __TestLeftoverDomain(manager, handle, sim, otherSim);
    __ResetDomainCallFakes(sim, otherSim);
    assert(DMAIOMMUSimDestroy(&otherSim) == OS_EOK);
    assert(DMAIOMMUSimDestroy(&sim) == OS_EOK);
    __FinishDomainManager(&manager, handle, service);
    puts("Translated domain system calls: create, requester paths, root windows, unit ranges, register, member limits, destroy, overlap and undo passed");
}
