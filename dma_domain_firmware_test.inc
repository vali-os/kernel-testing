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

// The memory that firmware keeps in use through the devices of a translated
// domain (F2, F4, F5 and F6 of docs/iommu-patch-5e.md): ScDmaDomainCreate asks
// the architecture for the ranges of each requester, keeps them out of the
// address allocator, and maps them one to one before it connects the domain.
// One to one means that the device address equals the physical address. Destroy
// releases the mappings. Runs over the real domain, address, layout and
// allocator code and the IOMMU simulator. The fake hook and the request helpers
// come from dma_domain_syscall_test.inc, the watch on the connect step and
// __ExpectNothingLeft from dma_domain_doorbell_test.inc. Included by
// dma_iommu_bound_test.c after both.

// Gives one fake requester a list of firmware ranges.
static void
__SetFirmware(
    _In_ int                            index,
    _In_ uint32_t                       requester,
    _In_ const DMAIOMMUReservedRange_t* ranges,
    _In_ uint32_t                       count)
{
    assert(index < __FAKE_FIRMWARE_REQUESTERS && count <= DMA_IOMMU_MAX_FIRMWARE_RANGES);
    memset(&g_fakeFirmware[index], 0, sizeof(g_fakeFirmware[index]));
    g_fakeFirmware[index].Id = requester;
    g_fakeFirmware[index].Count = count;
    memcpy(g_fakeFirmware[index].Ranges, ranges, count * sizeof(DMAIOMMUReservedRange_t));
}

// Checks one mapped range: the domain keeps it in its list, it was logged once
// in the documented form, and the device with hardwareID reads and writes the
// physical memory at the same address. Another device reaches nothing.
static void
__ExpectFirmwareMapped(
    _In_ DMAIOMMUSim_t*               sim,
    _In_ const DMATranslatedDomain_t* domain,
    _In_ uint32_t                     hardwareID,
    _In_ uint64_t                     first,
    _In_ uint64_t                     last)
{
    const uint64_t probes[] = { first, last };
    char           line[160];
    uint32_t       found = 0;

    for (uint32_t i = 0; i < domain->FirmwareMappingCount; i++) {
        const DMAFirmwareMapping_t* firmware = &domain->FirmwareMappings[i];

        if (firmware->First == first && firmware->Last == last) {
            assert(firmware->Mapping->Direction == DMABidirectional);
            assert(firmware->Mapping->Segments[0].Address == first);
            assert(firmware->Mapping->Segments[0].Length == last - first + 1);
            found++;
        }
    }
    assert(found == 1);

    snprintf(line, sizeof(line), "__MapFirmwareRange: domain %llu maps firmware memory 0x%llx to 0x%llx one to one\n",
             (unsigned long long)domain->ID, (unsigned long long)first, (unsigned long long)last);
    assert(__CountText(g_boundDebugHistory, line) == 1);

    for (int i = 0; i < 2; i++) {
        SHMSG_t  span;
        uint32_t count = 0;

        assert(DMAIOMMUSimAccessHardwareID(sim, hardwareID, probes[i], 1, DMABidirectional, &span, 1, &count) == OS_EOK);
        assert(count == 1 && span.Address == probes[i] && span.Length == 1);
        assert(DMAIOMMUSimAccessHardwareID(sim, 0x99, probes[i], 1, DMAToDevice, &span, 1, &count) == OS_ENOENT);
    }
}

// Checks that a creation was refused with one error line that holds expected,
// and that nothing of the domain is left.
static void
__ExpectFirmwareRefused(
    _In_ DMAManager_t*                  manager,
    _In_ uuid_t                         handle,
    _In_ DMAIOMMUSim_t*                 sim,
    _In_ const OSDmaDomainParameters_t* request,
    _In_ oserr_t                        status,
    _In_ uint32_t                       lines,
    _In_ const char*                    expected)
{
    OSDmaDomainId_t id = { 0 };

    g_boundErrorHistory[0] = '\0';
    assert(ScDmaDomainCreate(handle, request, &id) == status);
    assert(__CountText(g_boundErrorHistory, "\n") == lines);
    assert(__CountText(g_boundErrorHistory, expected) == 1);
    __ExpectNothingLeft(manager, sim, &id);
}

// One requester with a range inside the bounds of the domain and one below the
// first address that is handed out. Both are mapped after the doorbell and
// before the domain is connected. No buffer gets an address of them, and
// destroy releases them.
static void
__TestFirmwareLife(DMAManager_t* manager, uuid_t handle, DMAIOMMUSim_t* sim, DMAIOMMUSim_t* otherSim)
{
    const DMAIOMMUReservedRange_t ranges[] = { { 0x140000, 0x142FFF }, { 0x80000, 0x80FFF } };
    const uint16_t                one[] = { 0x0100 };
    const uuid_t                  devices[] = { 1720 };
    OSDmaDomainParameters_t       request;
    OSDmaDomainId_t               id = { 0 };
    DMATranslatedDomain_t*        domain;
    DMAIOVAAllocation_t*          first = NULL;
    DMAIOVAAllocation_t*          second = NULL;
    DMAIOVARequest_t              below = { .Length = 0x3F000, .Limit = __IOVA_LAST };
    DMAIOVARequest_t              granule = { .Length = 0x1000, .Limit = __IOVA_LAST };
    DMAIOMMUSimStats_t            stats;

    __ResetDoorbellFakes(sim, otherSim);
    __SetFirmware(0, 0x0100, ranges, 2);
    g_fakeDoorbells[0] = __DOORBELL_A;
    g_watchConnect = true;
    g_boundDebugHistory[0] = '\0';
    request = __DomainRequest(one, 1, devices, 1);
    assert(ScDmaDomainCreate(handle, &request, &id) == OS_EOK);

    // The hook gets the requester as the request names it, with its path.
    assert(g_fakeFirmwareCalls == 1);
    assert(!memcmp(&g_fakeFirmwareRequester, &request.Requesters[0], sizeof(g_fakeFirmwareRequester)));
    assert(g_firmwareAtConnect == 2 && g_firmwareInstalledAtConnect);

    domain = __FindDomain(manager, id.Value);
    assert(domain != NULL && domain->FirmwareMappingCount == 2 && domain->DoorbellCount == 1);
    __ExpectFirmwareMapped(sim, domain, 0x10, 0x140000, 0x142FFF);
    __ExpectFirmwareMapped(sim, domain, 0x10, 0x80000, 0x80FFF);
    assert(__CountText(g_boundDebugHistory, "maps firmware memory") == 2);

    // Firmware memory is ordinary memory for the unit, unlike the doorbell.
    DMAIOMMUSimSnapshot(sim, &stats);
    assert(stats.Mappings == 3 && stats.RegisterMappings == 1);

    // The doorbell has the first granule. Fill the space up to the range. The
    // next address lies right above it.
    assert(DMAIOVAAllocate(domain->AddressSpace->Translated.Allocator, &below, &first) == OS_EOK);
    assert(DMAIOVAAllocationRange(first)->First == 0x101000);
    assert(DMAIOVAAllocate(domain->AddressSpace->Translated.Allocator, &granule, &second) == OS_EOK);
    assert(DMAIOVAAllocationRange(second)->First == 0x143000);
    assert(DMAIOVAAllocationRelease(&second) == OS_EOK);
    assert(DMAIOVAAllocationRelease(&first) == OS_EOK);

    assert(ScDmaDomainDestroy(handle, &id) == OS_EOK);
    __ExpectNothingLeft(manager, sim, &(OSDmaDomainId_t) { 0 });

    // Without the doorbell, all of the bounds but the window and the range
    // inside them can be handed out.
    g_fakeDoorbells[0] = 0;
    assert(__CountFreeGranules(manager, handle, &request) == 256 - 1 - 3);
}

// Ranges that overlap or touch give one mapping, also when two requesters name
// them. A range that joins two others takes in both, here the last two of the
// list. Each range that is left gets one mapping and one line.
static void
__TestFirmwareSharing(DMAManager_t* manager, uuid_t handle, DMAIOMMUSim_t* sim, DMAIOMMUSim_t* otherSim)
{
    const DMAIOMMUReservedRange_t first[] = {
        { 0x140000, 0x141FFF }, { 0x150000, 0x150FFF }, { 0x170000, 0x173FFF }, { 0x160000, 0x160FFF },
        { 0x162000, 0x162FFF } };
    const DMAIOMMUReservedRange_t second[] = {
        { 0x161000, 0x161FFF }, { 0x141000, 0x142FFF }, { 0x14F000, 0x14FFFF }, { 0x152000, 0x152FFF },
        { 0x171000, 0x171FFF }, { 0x16E000, 0x16EFFF } };
    const uint16_t                two[] = { 0x0100, 0x0108 };
    const uuid_t                  devices[] = { 1721, 1722 };
    OSDmaDomainParameters_t       request;
    OSDmaDomainParameters_t       deviceTree;
    OSDmaDomainId_t               id = { 0 };
    DMATranslatedDomain_t*        domain;

    __ResetDoorbellFakes(sim, otherSim);
    __SetFirmware(0, 0x0100, first, 5);
    __SetFirmware(1, 0x0108, second, 6);
    g_boundDebugHistory[0] = '\0';
    request = __DomainRequest(two, 2, devices, 2);
    assert(ScDmaDomainCreate(handle, &request, &id) == OS_EOK);
    assert(g_fakeFirmwareCalls == 2);
    domain = __FindDomain(manager, id.Value);
    assert(domain->FirmwareMappingCount == 6);
    for (uint32_t hardwareID = 0x10; hardwareID <= 0x11; hardwareID++) {
        __ExpectFirmwareMapped(sim, domain, hardwareID, 0x140000, 0x142FFF);
        __ExpectFirmwareMapped(sim, domain, hardwareID, 0x14F000, 0x150FFF);
        __ExpectFirmwareMapped(sim, domain, hardwareID, 0x152000, 0x152FFF);
        __ExpectFirmwareMapped(sim, domain, hardwareID, 0x160000, 0x162FFF);
        __ExpectFirmwareMapped(sim, domain, hardwareID, 0x16E000, 0x16EFFF);
        __ExpectFirmwareMapped(sim, domain, hardwareID, 0x170000, 0x173FFF);
    }
    assert(__CountText(g_boundDebugHistory, "maps firmware memory") == 6);
    assert(ScDmaDomainDestroy(handle, &id) == OS_EOK);
    __ExpectNothingLeft(manager, sim, &(OSDmaDomainId_t) { 0 });

    // A Device Tree requester is asked about as well.
    __SetFirmware(0, 100, &second[3], 1);
    g_fakeFirmwareCalls = 0;
    g_boundDebugHistory[0] = '\0';
    deviceTree = __DomainRequest(two, 1, devices, 1);
    deviceTree.Requesters[0] = (OSDmaRequester_t) { .Kind = DMA_REQUESTER_DEVICE_TREE, .Id = 100 };
    deviceTree.WindowCount = 0;
    memset(deviceTree.Windows, 0, sizeof(deviceTree.Windows));
    id.Value = 0;
    assert(ScDmaDomainCreate(handle, &deviceTree, &id) == OS_EOK);
    assert(g_fakeFirmwareCalls == 1);
    __ExpectFirmwareMapped(sim, __FindDomain(manager, id.Value), 0, 0x152000, 0x152FFF);
    assert(ScDmaDomainDestroy(handle, &id) == OS_EOK);

    // No requester has firmware memory. Nothing is mapped or logged, and no
    // list is kept.
    __ResetDoorbellFakes(sim, otherSim);
    g_watchConnect = true;
    g_boundDebugHistory[0] = '\0';
    id.Value = 0;
    assert(ScDmaDomainCreate(handle, &request, &id) == OS_EOK);
    domain = __FindDomain(manager, id.Value);
    assert(g_fakeFirmwareCalls == 2 && g_firmwareAtConnect == 0);
    assert(domain->FirmwareMappingCount == 0 && domain->FirmwareMappings == NULL);
    assert(__CountText(g_boundDebugHistory, "firmware memory") == 0);
    assert(__CountText(g_boundDebugHistory, "__LogCreatedDomain: domain") == 5);

    // A connected domain takes no firmware memory later.
    assert(DMATranslatedDomainMapFirmwareMemory(domain, &(DMAIOMMUReservedRange_t) { 0x80000, 0x80FFF }, 1) == OS_EBUSY);
    assert(domain->FirmwareMappingCount == 0 && domain->FirmwareMappings == NULL);
    assert(ScDmaDomainDestroy(handle, &id) == OS_EOK);
    __ExpectNothingLeft(manager, sim, &(OSDmaDomainId_t) { 0 });
}

// The number of ranges: the hook refuses a requester with too many, the domain
// holds 16, and the layout must have room for them next to the windows.
static void
__TestFirmwareLimits(DMAManager_t* manager, uuid_t handle, DMAIOMMUSim_t* sim, DMAIOMMUSim_t* otherSim)
{
    const uint16_t          three[] = { 0x0100, 0x0108, 0x0101 };
    const uuid_t            devices[] = { 1723, 1724 };
    DMAIOMMUReservedRange_t ranges[17];
    OSDmaDomainParameters_t request;
    OSDmaDomainParameters_t noWindows;
    OSDmaDomainId_t         id = { 0 };

    __ResetDoorbellFakes(sim, otherSim);
    for (uint32_t i = 0; i < 17; i++) {
        ranges[i] = (DMAIOMMUReservedRange_t) { 0x110000 + i * 0x2000ULL, 0x110FFF + i * 0x2000ULL };
    }

    // The hook refuses the second requester. The line names it.
    g_fakeFirmware[0] = (__FakeFirmwareMemory_t) { .Id = 0x0108, .Status = OS_ENOTSUPPORTED };
    request = __DomainRequest(three, 2, devices, 2);
    __ExpectFirmwareRefused(manager, handle, sim, &request, OS_ENOTSUPPORTED, 1,
                            "requester 0:108: ArchIommuGetReservedMemory failed: 8");

    // 16 ranges of two requesters fit when nothing else is kept out.
    __SetFirmware(0, 0x0100, &ranges[0], 8);
    __SetFirmware(1, 0x0108, &ranges[8], 8);
    noWindows = request;
    noWindows.WindowCount = 0;
    memset(noWindows.Windows, 0, sizeof(noWindows.Windows));
    assert(ScDmaDomainCreate(handle, &noWindows, &id) == OS_EOK);
    assert(__FindDomain(manager, id.Value)->FirmwareMappingCount == DMA_DOMAIN_MAX_RESERVED);
    assert(ScDmaDomainDestroy(handle, &id) == OS_EOK);

    // With the window inside the bounds there are 17. The layout refuses that
    // with a line of its own.
    __ExpectFirmwareRefused(manager, handle, sim, &request, OS_ENOTSUPPORTED, 2,
                            "has no room for firmware range 15");

    // The seventeenth range comes with the third requester, which the line
    // names. It has the hardware ID of the first one, which is never looked at.
    __SetFirmware(2, 0x0101, &ranges[16], 1);
    request = __DomainRequest(three, 3, devices, 2);
    __ExpectFirmwareRefused(manager, handle, sim, &request, OS_ENOTSUPPORTED, 1,
                            "requester 0:101: more than 16 ranges of firmware memory");
}

// Every way the mapping step can fail fails the creation, and the domain is
// discarded with nothing left: a range above the limit of the unit, a refused
// backend preparation, and an install that fails on the second range, after the
// first was mapped. The requester works again afterwards.
static void
__TestFirmwareFailures(DMAManager_t* manager, uuid_t handle, DMAIOMMUSim_t* sim, DMAIOMMUSim_t* otherSim)
{
    const DMAIOMMUReservedRange_t ranges[] = { { 0x140000, 0x142FFF }, { 0x150000, 0x150FFF } };
    const DMAIOMMUReservedRange_t high = { 0x200000, 0x200FFF };
    const uint16_t                one[] = { 0x0100 };
    const uuid_t                  devices[] = { 1725 };
    DMAIOMMUSimControl_t          control = { 0 };
    OSDmaDomainParameters_t       request;
    OSDmaDomainId_t               id = { 0 };

    __ResetDoorbellFakes(sim, otherSim);
    request = __DomainRequest(one, 1, devices, 1);
    __SetFirmware(0, 0x0100, ranges, 2);

    g_prepareMappingStatus = OS_EOOM;
    __ExpectFirmwareRefused(manager, handle, sim, &request, OS_EOOM, 4,
                            "__MapFirmwareRange: domain");
    assert(strstr(g_lastBoundError, "DMAManagerPrepareDomain: DMATranslatedDomainMapFirmwareMemory domain") != NULL);
    assert(strstr(g_lastBoundError, "2 ranges failed: 9") != NULL);

    control.FailurePoint = DMAIOMMUSimFailureInstallEntry;
    control.AfterSteps = 3;
    control.FailureStatus = OS_EUNKNOWN;
    assert(DMAIOMMUSimSetControl(sim, &control) == OS_EOK);
    __ExpectFirmwareRefused(manager, handle, sim, &request, OS_EUNKNOWN, 4,
                            "DMAAddressMappingInstall of 0x150000 to 0x150fff failed");

    // The unit translates up to 0x1fffff, so it cannot map the range one to one.
    __SetFirmware(0, 0x0100, &high, 1);
    __ExpectFirmwareRefused(manager, handle, sim, &request, OS_EINVALPARAMS, 3,
                            "DMAAddressMappingPrepareFixed of 0x200000 to 0x200fff failed");

    __SetFirmware(0, 0x0100, ranges, 2);
    assert(ScDmaDomainCreate(handle, &request, &id) == OS_EOK);
    assert(__FindDomain(manager, id.Value)->FirmwareMappingCount == 2);
    assert(ScDmaDomainDestroy(handle, &id) == OS_EOK);
    __ExpectNothingLeft(manager, sim, &(OSDmaDomainId_t) { 0 });
}

// The rules of DMATranslatedDomainMapFirmwareMemory itself, on a domain that no
// system call created. Its allocator hands out from 0x10000 to 0x1fffff.
static void
__TestMapFirmwareRefusals(DMAManager_t* manager, DMAIOMMUSim_t* sim)
{
    const DMAIOMMUReservedRange_t outside[] = { { 0x8000, 0x8FFF }, { 0x2000, 0x3FFF } };
    const DMAIOMMUReservedRange_t inside = { 0x20000, 0x20FFF };
    uint32_t                      hardwareID = 0x41;
    uuid_t                        device = 1726;
    DMATranslatedDomainConfig_t   config = __DomainConfig(301, 4096, &hardwareID, 1, &device, 1);
    DMATranslatedDomain_t*        domain = NULL;
    DMAIOMMUReservedRange_t       many[DMA_DOMAIN_MAX_RESERVED + 1];
    DMAIOMMUSimStats_t            stats;

    for (uint32_t i = 0; i <= DMA_DOMAIN_MAX_RESERVED; i++) {
        many[i] = (DMAIOMMUReservedRange_t) { 0x200000 + i * 0x2000ULL, 0x200FFF + i * 0x2000ULL };
    }
    assert(DMATranslatedDomainCreate(manager, DMAIOMMUSimUnit(sim), &config, &domain) == OS_EOK);
    assert(DMATranslatedDomainMapFirmwareMemory(NULL, outside, 1) == OS_EINVALPARAMS);
    assert(DMATranslatedDomainMapFirmwareMemory(domain, NULL, 1) == OS_EINVALPARAMS);
    assert(DMATranslatedDomainMapFirmwareMemory(domain, many, DMA_DOMAIN_MAX_RESERVED + 1) == OS_EINVALPARAMS);
    assert(domain->FirmwareMappings == NULL && domain->FirmwareMappingCount == 0);

    // An empty list maps nothing and keeps no list.
    assert(DMATranslatedDomainMapFirmwareMemory(domain, NULL, 0) == OS_EOK);
    assert(domain->FirmwareMappings == NULL && domain->FirmwareMappingCount == 0);

    // A range that the allocator can hand out is refused and stays out of the
    // list. The list is there from then on, so a second call is refused.
    assert(DMATranslatedDomainMapFirmwareMemory(domain, &inside, 1) == OS_EINVALPARAMS);
    assert(domain->FirmwareMappingCount == 0);
    assert(DMATranslatedDomainMapFirmwareMemory(domain, outside, 1) == OS_EBUSY);
    assert(DMATranslatedDomainDestroy(&domain) == OS_EOK && domain == NULL);

    assert(DMATranslatedDomainCreate(manager, DMAIOMMUSimUnit(sim), &config, &domain) == OS_EOK);
    assert(DMATranslatedDomainMapFirmwareMemory(domain, outside, 2) == OS_EOK);
    assert(domain->FirmwareMappingCount == 2);
    assert(domain->FirmwareMappings[0].First == 0x8000 && domain->FirmwareMappings[1].Last == 0x3FFF);
    assert(DMATranslatedDomainDestroy(&domain) == OS_EOK && domain == NULL);
    DMAIOMMUSimSnapshot(sim, &stats);
    assert(stats.Spaces == 0 && stats.Mappings == 0);
}

// The mappings go after the hardware IDs are disconnected, newest first. A
// disconnect that fails keeps all of them, as the devices can still reach them.
// A release that fails keeps the entries that are left, the doorbell and the
// address space, and the next destroy goes on from there.
static void
__TestFirmwareReleaseFailures(DMAManager_t* manager, uuid_t handle, DMAIOMMUSim_t* sim, DMAIOMMUSim_t* otherSim)
{
    const DMAIOMMUReservedRange_t ranges[] = { { 0x140000, 0x140FFF }, { 0x150000, 0x150FFF } };
    const uint16_t                one[] = { 0x0100 };
    const uuid_t                  devices[] = { 1727 };
    OSDmaDomainParameters_t       request;
    OSDmaDomainId_t               id = { 0 };
    DMATranslatedDomain_t*        domain;
    DMAIOMMUSimControl_t          control = { 0 };
    DMAIOMMUSimStats_t            stats;

    __ResetDoorbellFakes(sim, otherSim);
    __SetFirmware(0, 0x0100, ranges, 2);
    g_fakeDoorbells[0] = __DOORBELL_A;
    request = __DomainRequest(one, 1, devices, 1);
    g_boundDebugHistory[0] = '\0';
    assert(ScDmaDomainCreate(handle, &request, &id) == OS_EOK);
    domain = __FindDomain(manager, id.Value);

    // The disconnect fails.
    control.FailurePoint = DMAIOMMUSimFailureDisconnectEntry;
    control.FailureStatus = OS_EUNKNOWN;
    assert(DMAIOMMUSimSetControl(sim, &control) == OS_EOK);
    assert(ScDmaDomainDestroy(handle, &id) == OS_EUNKNOWN);
    assert(domain->FirmwareMappingCount == 2 && domain->DoorbellCount == 1);
    __ExpectFirmwareMapped(sim, domain, 0x10, 0x140000, 0x140FFF);
    __ExpectFirmwareMapped(sim, domain, 0x10, 0x150000, 0x150FFF);

    // The disconnect works, and the release of the second range fails.
    control.FailurePoint = DMAIOMMUSimFailureRemoveEntry;
    control.AfterSteps = 1;
    assert(DMAIOMMUSimSetControl(sim, &control) == OS_EOK);
    g_boundErrorHistory[0] = '\0';
    assert(ScDmaDomainDestroy(handle, &id) == OS_EUNKNOWN);
    assert(__CountText(g_boundErrorHistory, "releasing firmware memory 0x140000 to 0x140fff failed") == 1);
    assert(__CountText(g_boundErrorHistory, "firmware memory cleanup of domain") == 1);
    assert(__FindDomain(manager, id.Value) == domain && domain->State == DMATranslatedDomainClosing);
    assert(domain->FirmwareMappingCount == 1 && domain->FirmwareMappings != NULL);
    assert(domain->FirmwareMappings[0].Mapping != NULL && domain->FirmwareMappings[1].Mapping == NULL);
    assert(domain->DoorbellCount == 1 && domain->AddressSpace != NULL);
    DMAIOMMUSimSnapshot(sim, &stats);
    assert(stats.InstalledHardwareIDs == 0 && stats.Mappings == 2 && stats.Spaces == 1);

    // The simulator fails only once, so the next destroy finishes.
    assert(ScDmaDomainDestroy(handle, &id) == OS_EOK);
    __ExpectNothingLeft(manager, sim, &(OSDmaDomainId_t) { 0 });
}

static void
__TestDomainFirmwareMemory(MSContextSecurity_t* service)
{
    DMAIOMMUSim_t* sim = __CreateIOMMUSim(4096);
    DMAIOMMUSim_t* otherSim = __CreateIOMMUSim(4096);
    DMAManager_t*  manager;
    uuid_t         handle;

    g_current = service;
    manager = __CreateManager(&handle);
    __TestFirmwareLife(manager, handle, sim, otherSim);
    __TestFirmwareSharing(manager, handle, sim, otherSim);
    __TestFirmwareLimits(manager, handle, sim, otherSim);
    __TestFirmwareFailures(manager, handle, sim, otherSim);
    __TestMapFirmwareRefusals(manager, sim);
    __TestFirmwareReleaseFailures(manager, handle, sim, otherSim);
    __ResetDoorbellFakes(sim, otherSim);
    assert(DMAIOMMUSimDestroy(&otherSim) == OS_EOK);
    assert(DMAIOMMUSimDestroy(&sim) == OS_EOK);
    __FinishDomainManager(&manager, handle, service);
    puts("Translated domain firmware memory: mapped one to one before connect, merged, limited, released after "
         "disconnect, failures undone passed");
}
