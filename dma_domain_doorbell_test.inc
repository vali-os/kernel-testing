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

// The interrupt doorbells of translated domains (stage I5 of
// docs/gic-its-lpi-design.md): ScDmaDomainCreate maps the doorbell page of
// each requester before it connects the domain, destroy releases the
// mappings, and DMADoorbellGetPciDeviceAddress finds the device address of a
// page for the interrupt code. Runs over the real domain, address and
// doorbell code and the IOMMU simulator. The route fakes and the request
// helpers come from dma_domain_syscall_test.inc. Included by
// dma_iommu_bound_test.c after it.

#include <dma/doorbell.h>

// The doorbell pages of the tests: two GICv3 ITS units of QEMU virt. Their
// GITS_TRANSLATER registers are at offset 0x40 of these pages.
#define __DOORBELL_A 0x8090000ULL
#define __DOORBELL_B 0x80d0000ULL

// The doorbell page of each fake route, by index into g_fakeRoutes. 0 means
// the requester writes to no doorbell the kernel knows, as on x86. Every
// entry starts at 0, so the other domain tests map no doorbell.
static uint64_t g_fakeDoorbells[__FAKE_ROUTES];
static oserr_t  g_fakeDoorbellStatus;
static int      g_fakeDoorbellCalls;

// Model of InterruptPciMessageGetDoorbellPage. A status other than OS_EOK in
// g_fakeDoorbellStatus is a failed lookup, which no platform returns today but
// ScDmaDomainCreate must handle.
oserr_t
InterruptPciMessageGetDoorbellPage(
    _In_  uint32_t  segment,
    _In_  uint16_t  requesterId,
    _Out_ uint64_t* doorbellPageOut)
{
    assert(segment == 0 && doorbellPageOut != NULL);
    g_fakeDoorbellCalls++;
    if (g_fakeDoorbellStatus != OS_EOK) {
        return g_fakeDoorbellStatus;
    }
    for (int i = 0; i < __FAKE_ROUTES; i++) {
        if (g_fakeRoutes[i].Id == requesterId && g_fakeDoorbells[i] != 0) {
            *doorbellPageOut = g_fakeDoorbells[i];
            return OS_EOK;
        }
    }
    return OS_ENOTSUPPORTED;
}

// What a domain held when ScDmaDomainCreate connected it: the number of
// doorbells, whether all of them were installed, and what the interrupt
// code's lookup answered for requester 0x0100 and __DOORBELL_A then.
static bool     g_watchConnect;
static uint32_t g_doorbellsAtConnect;
static bool     g_doorbellsInstalledAtConnect;
static oserr_t  g_lookupAtConnect;

// The mappings of firmware memory at the same moment, for
// dma_domain_firmware_test.inc.
static uint32_t g_firmwareAtConnect;
static bool     g_firmwareInstalledAtConnect;

oserr_t __real_DMATranslatedDomainConnect(DMATranslatedDomain_t*);
oserr_t
__wrap_DMATranslatedDomainConnect(DMATranslatedDomain_t* domain)
{
    uint64_t address;

    if (g_watchConnect) {
        g_doorbellsAtConnect = domain->DoorbellCount;
        g_doorbellsInstalledAtConnect = true;
        for (uint32_t i = 0; i < domain->DoorbellCount; i++) {
            if (domain->Doorbells[i].Mapping == NULL ||
                domain->Doorbells[i].Mapping->State != DMAAddressMappingInstalled) {
                g_doorbellsInstalledAtConnect = false;
            }
        }
        g_lookupAtConnect = DMADoorbellGetPciDeviceAddress(0, 0x0100, __DOORBELL_A, &address);
        g_firmwareAtConnect = domain->FirmwareMappingCount;
        g_firmwareInstalledAtConnect = true;
        for (uint32_t i = 0; i < domain->FirmwareMappingCount; i++) {
            if (domain->FirmwareMappings[i].Mapping == NULL ||
                domain->FirmwareMappings[i].Mapping->State != DMAAddressMappingInstalled) {
                g_firmwareInstalledAtConnect = false;
            }
        }
    }
    return __real_DMATranslatedDomainConnect(domain);
}

static void
__ResetDoorbellFakes(
    _In_ DMAIOMMUSim_t* sim,
    _In_ DMAIOMMUSim_t* otherSim)
{
    __ResetDomainCallFakes(sim, otherSim);
    memset(g_fakeDoorbells, 0, sizeof(g_fakeDoorbells));
    g_fakeDoorbellStatus = OS_EOK;
    g_fakeDoorbellCalls = 0;
    g_watchConnect = false;
    g_doorbellsAtConnect = UINT32_MAX;
    g_doorbellsInstalledAtConnect = false;
    g_lookupAtConnect = OS_EOK;
    g_firmwareAtConnect = UINT32_MAX;
    g_firmwareInstalledAtConnect = false;
}

// Finds the doorbell of a domain that maps page, or NULL.
static const DMADoorbellMapping_t*
__FindDoorbell(
    _In_ const DMATranslatedDomain_t* domain,
    _In_ uint64_t                     page)
{
    for (uint32_t i = 0; i < domain->DoorbellCount; i++) {
        if (domain->Doorbells[i].PhysicalPage == page) {
            return &domain->Doorbells[i];
        }
    }
    return NULL;
}

// Checks what a device of the domain reaches at the doorbell's device
// address: the doorbell page for a write, nothing for a read.
static void
__ExpectDoorbellReachable(
    _In_ DMAIOMMUSim_t*              sim,
    _In_ const DMATranslatedDomain_t* domain,
    _In_ const DMADoorbellMapping_t*  doorbell)
{
    SHMSG_t  span;
    uint32_t count = 0;

    assert(DMAIOMMUSimAccess(sim, domain->AddressSpace, doorbell->DeviceAddress + 0x40, 4,
                             DMAFromDevice, &span, 1, &count) == OS_EOK);
    assert(count == 1 && span.Address == doorbell->PhysicalPage + 0x40 && span.Length == 4);
    assert(DMAIOMMUSimAccess(sim, domain->AddressSpace, doorbell->DeviceAddress + 0x40, 4,
                             DMAToDevice, &span, 1, &count) == OS_EPERMISSIONS);
}

// Checks that a failed creation left nothing behind: no domain, no doorbell
// mapping, no address space, no hardware ID and no ID copied out.
static void
__ExpectNothingLeft(
    _In_ DMAManager_t*          manager,
    _In_ DMAIOMMUSim_t*         sim,
    _In_ const OSDmaDomainId_t* id)
{
    DMAIOMMUSimStats_t stats;

    __ExpectNoDomain(manager, sim, id);
    DMAIOMMUSimSnapshot(sim, &stats);
    assert(stats.Spaces == 0 && stats.Mappings == 0 && stats.RegisterMappings == 0);
}

// One requester with a doorbell. The page is mapped after the domain is
// created and before it is connected, write-only, as device memory, at the
// lowest device address of the domain. A buffer mapped later gets another
// address. The lookup of the interrupt code finds the address once the
// domain is connected, and nothing after destroy, which releases the mapping.
static void
__TestDoorbellLife(DMAManager_t* manager, uuid_t handle, DMAIOMMUSim_t* sim, DMAIOMMUSim_t* otherSim)
{
    const uint16_t             one[] = { 0x0100 };
    const uuid_t               devices[] = { 1710 };
    OSDmaDomainParameters_t    request;
    OSDmaDomainId_t            id = { 0 };
    DMATranslatedDomain_t*     domain;
    const DMADoorbellMapping_t* doorbell;
    struct DMAAddressMapping*  buffer = NULL;
    SHMSG_t                    extent = { .Address = 0x40000000, .Length = 0x1000 };
    DMAIOMMUSimStats_t         stats;
    uint64_t                   address = 0;

    __ResetDoorbellFakes(sim, otherSim);
    g_fakeDoorbells[0] = __DOORBELL_A;
    g_watchConnect = true;
    request = __DomainRequest(one, 1, devices, 1);
    assert(ScDmaDomainCreate(handle, &request, &id) == OS_EOK);
    assert(g_fakeDoorbellCalls == 1);
    assert(g_doorbellsAtConnect == 1 && g_doorbellsInstalledAtConnect);
    assert(g_lookupAtConnect == OS_ENOENT);

    domain = __FindDomain(manager, id.Value);
    assert(domain != NULL && domain->DoorbellCount == 1);
    doorbell = __FindDoorbell(domain, __DOORBELL_A);
    assert(doorbell != NULL && doorbell->DeviceAddress == DMA_DOMAIN_FIRST_ADDRESS);
    assert(doorbell->Mapping->Direction == DMAFromDevice);
    DMAIOMMUSimSnapshot(sim, &stats);
    assert(stats.Mappings == 1 && stats.RegisterMappings == 1);
    __ExpectDoorbellReachable(sim, domain, doorbell);

    // The interrupt code finds the page. Another page, another function and
    // a function whose route is refused find nothing.
    assert(DMADoorbellGetPciDeviceAddress(0, 0x0100, __DOORBELL_A, &address) == OS_EOK);
    assert(address == DMA_DOMAIN_FIRST_ADDRESS);

    // The interrupt code does not know the path of the function, so the hook
    // gets none.
    assert(!memcmp(&g_fakeRequester, &(OSDmaRequester_t) { .Kind = DMA_REQUESTER_PCI, .Id = 0x0100 },
                   sizeof(g_fakeRequester)));
    address = 77;
    assert(DMADoorbellGetPciDeviceAddress(0, 0x0100, __DOORBELL_B, &address) == OS_ENOENT && address == 77);
    assert(DMADoorbellGetPciDeviceAddress(0, 0x0108, __DOORBELL_A, &address) == OS_ENOENT && address == 77);
    assert(DMADoorbellGetPciDeviceAddress(0, 0x0300, __DOORBELL_A, &address) == OS_ENOENT && address == 77);
    assert(DMADoorbellGetPciDeviceAddress(0, 0x0400, __DOORBELL_A, &address) == OS_ENOENT && address == 77);
    assert(DMADoorbellGetPciDeviceAddress(0, 0x0100, __DOORBELL_A, NULL) == OS_EINVALPARAMS);

    // A buffer of the domain never gets the doorbell's device address.
    assert(DMAAddressMappingPrepare(domain->AddressSpace, &extent, 1, __IOVA_LAST, DMABidirectional,
                                    NULL, &buffer) == OS_EOK);
    assert(buffer->Segments[0].Address != doorbell->DeviceAddress);
    assert(buffer->Segments[0].Address == DMA_DOMAIN_FIRST_ADDRESS + 0x1000);
    assert(DMAAddressMappingRelease(&buffer) == OS_EOK);

    // A second call to map doorbells is refused on a connected domain.
    assert(DMATranslatedDomainMapDoorbells(domain, (const uint64_t[]) { __DOORBELL_B }, 1) == OS_EBUSY);
    assert(domain->DoorbellCount == 1);

    // The doorbell mapping holds a space reference, which destroy releases
    // first, so the destroy succeeds.
    assert(ScDmaDomainDestroy(handle, &id) == OS_EOK);
    assert(manager->DomainCount == 0);
    assert(DMADoorbellGetPciDeviceAddress(0, 0x0100, __DOORBELL_A, &address) == OS_ENOENT);
    DMAIOMMUSimSnapshot(sim, &stats);
    assert(stats.Spaces == 0 && stats.Mappings == 0 && stats.RegisterMappings == 0);
    assert(stats.ReservedHardwareIDs == 0);
}

// Requesters that share a doorbell share one mapping. Requesters with
// different doorbells get one each, and a requester without a doorbell
// gets none.
static void
__TestDoorbellSharing(DMAManager_t* manager, uuid_t handle, DMAIOMMUSim_t* sim, DMAIOMMUSim_t* otherSim)
{
    const uint16_t          two[] = { 0x0100, 0x0108 };
    const uuid_t            devices[] = { 1711, 1712 };
    OSDmaDomainParameters_t request = __DomainRequest(two, 2, devices, 2);
    OSDmaDomainId_t         id = { 0 };
    DMATranslatedDomain_t*  domain;
    DMAIOMMUSimStats_t      stats;
    uint64_t                first;
    uint64_t                second;

    // One doorbell for both requesters.
    __ResetDoorbellFakes(sim, otherSim);
    g_fakeDoorbells[0] = __DOORBELL_A;
    g_fakeDoorbells[1] = __DOORBELL_A;
    assert(ScDmaDomainCreate(handle, &request, &id) == OS_EOK);
    domain = __FindDomain(manager, id.Value);
    assert(domain->DoorbellCount == 1 && g_fakeDoorbellCalls == 2);
    DMAIOMMUSimSnapshot(sim, &stats);
    assert(stats.RegisterMappings == 1);
    assert(DMADoorbellGetPciDeviceAddress(0, 0x0100, __DOORBELL_A, &first) == OS_EOK);
    assert(DMADoorbellGetPciDeviceAddress(0, 0x0108, __DOORBELL_A, &second) == OS_EOK);
    assert(first == second && first == domain->Doorbells[0].DeviceAddress);
    assert(ScDmaDomainDestroy(handle, &id) == OS_EOK);

    // Two doorbells.
    g_fakeDoorbells[1] = __DOORBELL_B;
    id.Value = 0;
    assert(ScDmaDomainCreate(handle, &request, &id) == OS_EOK);
    domain = __FindDomain(manager, id.Value);
    assert(domain->DoorbellCount == 2);
    assert(__FindDoorbell(domain, __DOORBELL_A) != NULL && __FindDoorbell(domain, __DOORBELL_B) != NULL);
    DMAIOMMUSimSnapshot(sim, &stats);
    assert(stats.RegisterMappings == 2);
    __ExpectDoorbellReachable(sim, domain, __FindDoorbell(domain, __DOORBELL_A));
    __ExpectDoorbellReachable(sim, domain, __FindDoorbell(domain, __DOORBELL_B));
    assert(DMADoorbellGetPciDeviceAddress(0, 0x0100, __DOORBELL_A, &first) == OS_EOK);
    assert(DMADoorbellGetPciDeviceAddress(0, 0x0108, __DOORBELL_B, &second) == OS_EOK);
    assert(first != second);
    assert(first == __FindDoorbell(domain, __DOORBELL_A)->DeviceAddress);
    assert(second == __FindDoorbell(domain, __DOORBELL_B)->DeviceAddress);
    assert(ScDmaDomainDestroy(handle, &id) == OS_EOK);

    // Only the second requester has a doorbell.
    g_fakeDoorbells[0] = 0;
    id.Value = 0;
    assert(ScDmaDomainCreate(handle, &request, &id) == OS_EOK);
    domain = __FindDomain(manager, id.Value);
    assert(domain->DoorbellCount == 1 && domain->Doorbells[0].PhysicalPage == __DOORBELL_B);
    assert(DMADoorbellGetPciDeviceAddress(0, 0x0100, __DOORBELL_A, &first) == OS_ENOENT);
    assert(ScDmaDomainDestroy(handle, &id) == OS_EOK);

    // No requester has a doorbell. Nothing is mapped and no list is kept.
    g_fakeDoorbells[1] = 0;
    id.Value = 0;
    assert(ScDmaDomainCreate(handle, &request, &id) == OS_EOK);
    domain = __FindDomain(manager, id.Value);
    assert(domain->DoorbellCount == 0 && domain->Doorbells == NULL);
    DMAIOMMUSimSnapshot(sim, &stats);
    assert(stats.Mappings == 0 && stats.RegisterMappings == 0);

    // A connected domain takes no doorbells later, as devices may already
    // write through it.
    assert(DMATranslatedDomainMapDoorbells(domain, (const uint64_t[]) { __DOORBELL_A }, 1) == OS_EBUSY);
    assert(domain->DoorbellCount == 0 && domain->Doorbells == NULL);
    assert(ScDmaDomainDestroy(handle, &id) == OS_EOK);
    assert(manager->DomainCount == 0);
}

// Every way the doorbell step can fail fails the creation, and the domain is
// discarded with nothing left: a failed lookup of the page, no free device
// address, a refused backend preparation and a failed backend install. The
// same requester can be used again afterwards.
static void
__TestDoorbellFailures(DMAManager_t* manager, uuid_t handle, DMAIOMMUSim_t* sim, DMAIOMMUSim_t* otherSim)
{
    const uint16_t          one[] = { 0x0100 };
    const uuid_t            devices[] = { 1713 };
    OSDmaDomainParameters_t request;
    OSDmaDomainParameters_t full;
    OSDmaDomainId_t         id = { 0 };
    DMAIOMMUSimControl_t    control = { 0 };
    uint64_t                expected = manager->NextDomainID;

    __ResetDoorbellFakes(sim, otherSim);
    g_fakeDoorbells[0] = __DOORBELL_A;
    request = __DomainRequest(one, 1, devices, 1);

    // The lookup fails. Nothing is created, and the domain ID is used up.
    g_fakeDoorbellStatus = OS_EINVALPARAMS;
    assert(ScDmaDomainCreate(handle, &request, &id) == OS_EINVALPARAMS);
    assert(strstr(g_lastBoundError, "__FindDoorbellPages: domain") != NULL);
    assert(strstr(g_lastBoundError, "requester 0:0100: InterruptPciMessageGetDoorbellPage failed") != NULL);
    __ExpectNothingLeft(manager, sim, &id);
    assert(manager->NextDomainID == expected + 1);
    g_fakeDoorbellStatus = OS_EOK;

    // The domain has no free device address: its only granule is a PCI
    // window.
    full = request;
    full.AddressLimit = DMA_DOMAIN_FIRST_ADDRESS + 0xFFF;
    full.WindowCount = 1;
    memset(full.Windows, 0, sizeof(full.Windows));
    full.Windows[0] = (struct PciAddressWindow) { .Space = PciAddressMemory32,
        .BusBase = DMA_DOMAIN_FIRST_ADDRESS, .PhysicalBase = DMA_DOMAIN_FIRST_ADDRESS, .Length = 0x1000 };
    assert(ScDmaDomainCreate(handle, &full, &id) == OS_ENOENT);
    assert(strstr(g_boundErrorHistory, "__MapDoorbell: domain") != NULL);
    assert(strstr(g_lastBoundError, "DMAManagerPrepareDomain: DMATranslatedDomainMapDoorbells domain") != NULL);
    __ExpectNothingLeft(manager, sim, &id);

    // The backend refuses to prepare the mapping.
    g_boundErrorHistory[0] = '\0';
    g_prepareMappingStatus = OS_EOOM;
    assert(ScDmaDomainCreate(handle, &request, &id) == OS_EOOM);
    assert(g_prepareMappingStatus == OS_EOK);
    assert(strstr(g_boundErrorHistory, "page 0x8090000") != NULL);
    __ExpectNothingLeft(manager, sim, &id);

    // The backend fails to install it, after the mapping was recorded.
    control.FailurePoint = DMAIOMMUSimFailureInstallEntry;
    control.FailureStatus = OS_EUNKNOWN;
    assert(DMAIOMMUSimSetControl(sim, &control) == OS_EOK);
    assert(ScDmaDomainCreate(handle, &request, &id) == OS_EUNKNOWN);
    assert(strstr(g_boundErrorHistory, "DMAAddressMappingInstall of doorbell page 0x8090000 failed") != NULL);
    __ExpectNothingLeft(manager, sim, &id);

    // The requester works again.
    assert(ScDmaDomainCreate(handle, &request, &id) == OS_EOK);
    assert(__FindDomain(manager, id.Value)->DoorbellCount == 1);
    assert(ScDmaDomainDestroy(handle, &id) == OS_EOK);
    __ExpectNothingLeft(manager, sim, &(OSDmaDomainId_t) { 0 });
}

// The rules of DMATranslatedDomainMapDoorbells itself, on a domain that no
// system call created and that is not connected yet.
static void
__TestMapDoorbellRefusals(DMAManager_t* manager, DMAIOMMUSim_t* sim)
{
    uint32_t                    hardwareID = 0x40;
    uuid_t                      device = 1714;
    DMATranslatedDomainConfig_t config = __DomainConfig(300, 4096, &hardwareID, 1, &device, 1);
    DMATranslatedDomain_t*      domain = NULL;
    const uint64_t              pages[] = { __DOORBELL_A, __DOORBELL_B };
    DMAIOMMUSimStats_t          stats;

    assert(DMATranslatedDomainCreate(manager, DMAIOMMUSimUnit(sim), &config, &domain) == OS_EOK);
    assert(DMATranslatedDomainMapDoorbells(NULL, pages, 1) == OS_EINVALPARAMS);
    assert(DMATranslatedDomainMapDoorbells(domain, NULL, 1) == OS_EINVALPARAMS);
    assert(DMATranslatedDomainMapDoorbells(domain, pages, 2) == OS_EINVALPARAMS);
    assert(domain->Doorbells == NULL && domain->DoorbellCount == 0);

    // A page that is not 4 KiB aligned is refused by the mapping path, and
    // stays out of the list.
    assert(DMATranslatedDomainMapDoorbells(domain, (const uint64_t[]) { __DOORBELL_A + 0x40 }, 1) ==
           OS_EINVALPARAMS);
    assert(domain->DoorbellCount == 0);
    assert(DMATranslatedDomainMapDoorbells(domain, pages, 1) == OS_EBUSY);

    assert(DMATranslatedDomainDestroy(&domain) == OS_EOK && domain == NULL);
    DMAIOMMUSimSnapshot(sim, &stats);
    assert(stats.Spaces == 0 && stats.Mappings == 0);

    // An empty list maps nothing and keeps no list.
    assert(DMATranslatedDomainCreate(manager, DMAIOMMUSimUnit(sim), &config, &domain) == OS_EOK);
    assert(DMATranslatedDomainMapDoorbells(domain, NULL, 0) == OS_EOK);
    assert(domain->Doorbells == NULL && domain->DoorbellCount == 0);
    assert(DMATranslatedDomainMapDoorbells(domain, pages, 1) == OS_EOK);
    assert(domain->DoorbellCount == 1 && domain->Doorbells[0].DeviceAddress == __IOVA_FIRST);
    assert(DMATranslatedDomainDestroy(&domain) == OS_EOK && domain == NULL);
    DMAIOMMUSimSnapshot(sim, &stats);
    assert(stats.Spaces == 0 && stats.Mappings == 0 && stats.RegisterMappings == 0);
}

// A doorbell that cannot be released stops the destroy. The release goes
// newest first, and the simulator fails the second removal, so the newer
// doorbell is gone and the older one stays with its mapping. The destroy
// answers the error, and the domain stays registered with its hardware IDs
// disconnected, so no other domain can take them. A second destroy releases
// the rest and succeeds.
static void
__TestDoorbellReleaseFailure(DMAManager_t* manager, uuid_t handle, DMAIOMMUSim_t* sim, DMAIOMMUSim_t* otherSim)
{
    const uint16_t          two[] = { 0x0100, 0x0108 };
    const uuid_t            devices[] = { 1715, 1716 };
    OSDmaDomainParameters_t request = __DomainRequest(two, 2, devices, 2);
    OSDmaDomainId_t         id = { 0 };
    DMATranslatedDomain_t*  domain;
    DMAIOMMUSimControl_t    control = { 0 };
    DMAIOMMUSimStats_t      stats;

    __ResetDoorbellFakes(sim, otherSim);
    g_fakeDoorbells[0] = __DOORBELL_A;
    g_fakeDoorbells[1] = __DOORBELL_B;
    assert(ScDmaDomainCreate(handle, &request, &id) == OS_EOK);
    domain = __FindDomain(manager, id.Value);
    assert(domain->DoorbellCount == 2 && domain->Doorbells[0].PhysicalPage == __DOORBELL_A);

    control.FailurePoint = DMAIOMMUSimFailureRemoveEntry;
    control.AfterSteps = 1;
    control.FailureStatus = OS_EUNKNOWN;
    assert(DMAIOMMUSimSetControl(sim, &control) == OS_EOK);
    g_boundErrorHistory[0] = '\0';
    assert(ScDmaDomainDestroy(handle, &id) == OS_EUNKNOWN);
    assert(strstr(g_boundErrorHistory, "__ReleaseDoorbells: domain") != NULL);
    assert(strstr(g_boundErrorHistory, "releasing doorbell page 0x8090000 at device address 0x100000") != NULL);

    assert(__FindDomain(manager, id.Value) == domain && manager->DomainCount == 1);
    assert(domain->State == DMATranslatedDomainClosing && domain->CallState == DMADomainCallIdle);
    assert(domain->DoorbellCount == 1 && domain->Doorbells != NULL);
    assert(domain->Doorbells[0].PhysicalPage == __DOORBELL_A && domain->Doorbells[0].Mapping != NULL);
    assert(domain->Doorbells[1].Mapping == NULL);
    DMAIOMMUSimSnapshot(sim, &stats);
    assert(stats.RegisterMappings == 1 && stats.Spaces == 1);

    // The connection is already destroyed, so the unit holds no route. The
    // registered domain still keeps its hardware IDs from other domains.
    assert(stats.InstalledHardwareIDs == 0 && stats.ReservedHardwareIDs == 0);
    assert(domain->Connection == NULL && domain->HardwareIDCount == 2);

    // The simulator fails only once, so the second destroy finishes.
    assert(ScDmaDomainDestroy(handle, &id) == OS_EOK);
    assert(manager->DomainCount == 0);
    DMAIOMMUSimSnapshot(sim, &stats);
    assert(stats.Spaces == 0 && stats.Mappings == 0 && stats.RegisterMappings == 0);
    assert(stats.ReservedHardwareIDs == 0);
}

// The doorbell lookup of a manager that was closed while its caller still
// holds a reference answers OS_ECANCELLED and leaves the output alone. The
// handle close marks the manager Closed (__CloseManager in manager.c), and
// the caller's reference keeps the record alive. The lookup through the PCI
// function finds no manager at all then.
static void
__TestDoorbellClosedManager(DMAManager_t** manager, uuid_t handle, DMAIOMMUSim_t* sim,
                            MSContextSecurity_t* service)
{
    uint64_t address = 77;

    assert(DMAManagerFindDoorbell(*manager, DMAIOMMUSimUnit(sim), 0x10, __DOORBELL_A, &address) == OS_ENOENT);
    assert(DMAManagerFindDoorbell(NULL, DMAIOMMUSimUnit(sim), 0x10, __DOORBELL_A, &address) == OS_EINVALPARAMS);
    assert(DMAManagerFindDoorbell(*manager, NULL, 0x10, __DOORBELL_A, &address) == OS_EINVALPARAMS);
    assert(DMAManagerFindDoorbell(*manager, DMAIOMMUSimUnit(sim), 0x10, __DOORBELL_A, NULL) == OS_EINVALPARAMS);
    assert(address == 77);

    g_current = service;
    __AckDomainEvents(*manager);
    assert((*manager)->DomainCount == 0);
    assert(DestroyHandle(handle) == OS_EOK);
    assert((*manager)->State == DMAManagerClosed);
    assert(DMAManagerFindDoorbell(*manager, DMAIOMMUSimUnit(sim), 0x10, __DOORBELL_A, &address) == OS_ECANCELLED);
    assert(address == 77);
    assert(DMADoorbellGetPciDeviceAddress(0, 0x0100, __DOORBELL_A, &address) == OS_ENOENT && address == 77);
    DMAManagerRelease(manager);
    __Drain();
}

static void
__TestDomainDoorbells(MSContextSecurity_t* service)
{
    DMAIOMMUSim_t* sim = __CreateIOMMUSim(4096);
    DMAIOMMUSim_t* otherSim = __CreateIOMMUSim(4096);
    DMAManager_t*  manager;
    uuid_t         handle;

    g_current = service;
    manager = __CreateManager(&handle);
    __TestDoorbellLife(manager, handle, sim, otherSim);
    __TestDoorbellSharing(manager, handle, sim, otherSim);
    __TestDoorbellFailures(manager, handle, sim, otherSim);
    __TestMapDoorbellRefusals(manager, sim);
    __TestDoorbellReleaseFailure(manager, handle, sim, otherSim);
    __ResetDoorbellFakes(sim, otherSim);
    __TestDoorbellClosedManager(&manager, handle, sim, service);
    assert(DMAIOMMUSimDestroy(&otherSim) == OS_EOK);
    assert(DMAIOMMUSimDestroy(&sim) == OS_EOK);
    puts("Translated domain doorbells: mapped before connect, shared, looked up, released, a failed release, "
         "a closed manager and failures undone passed");
}
