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

// Domain IDs and the call state that keeps two system calls from working on
// one domain at the same time (docs/iommu-patch-4b.md, B4). Included by
// dma_iommu_bound_test.c, which provides the manager and simulator helpers.

static void
__TestDomainCalls(MSContextSecurity_t* service)
{
    uint32_t                    hardwareIDs[] = { 3, 4 };
    uuid_t                      devices[] = { 1600, 1601 };
    DMATranslatedDomainConfig_t first = __DomainConfig(200, 4096, &hardwareIDs[0], 1, &devices[0], 1);
    DMATranslatedDomainConfig_t second = __DomainConfig(201, 4096, &hardwareIDs[1], 1, &devices[1], 1);
    DMATranslatedDomain_t*      domain = NULL;
    DMATranslatedDomain_t*      unnamed = NULL;
    DMATranslatedDomain_t*      found = NULL;
    DMATranslatedDomain_t*      again = NULL;
    DMAIOMMUSim_t*              sim = __CreateIOMMUSim(4096);
    struct DMAAddressSpace*     extra;
    DMAManager_t*               manager;
    uuid_t                      managerHandle;
    uint64_t                    id = 0;

    g_current = service;
    manager = __CreateManager(&managerHandle);

    // IDs start at 1 and are never handed out twice, also when the domain that
    // got an ID is never created.
    assert(DMAManagerAllocateDomainID(manager, &id) == OS_EOK && id == 1);
    assert(DMAManagerAllocateDomainID(manager, &id) == OS_EOK && id == 2);
    assert(DMAManagerAllocateDomainID(NULL, &id) == OS_EINVALPARAMS && id == 2);
    assert(DMAManagerAllocateDomainID(manager, NULL) == OS_EINVALPARAMS);

    // A new domain belongs to its creating call until that call ends, so no
    // other call can reach it while it is set up.
    first.ID = id;
    assert(DMATranslatedDomainCreate(manager, DMAIOMMUSimUnit(sim), &first, &domain) == OS_EOK);
    assert(domain->ID == 2 && domain->CallState == DMADomainCallRunning);
    assert(DMATranslatedDomainBeginCall(manager, 2, &found) == OS_EBUSY && found == NULL);
    assert(DMATranslatedDomainConnect(domain) == OS_EOK);
    assert(DMATranslatedDomainEndCall(domain) == OS_EOK);
    assert(DMATranslatedDomainEndCall(domain) == OS_EBUSY);
    assert(DMATranslatedDomainEndCall(NULL) == OS_EINVALPARAMS);

    // Lookups by ID. ID 1 was handed out but never used for a domain.
    assert(DMATranslatedDomainBeginCall(NULL, 2, &found) == OS_EINVALPARAMS);
    assert(DMATranslatedDomainBeginCall(manager, 2, NULL) == OS_EINVALPARAMS);
    assert(DMATranslatedDomainBeginCall(manager, 1, &found) == OS_ENOENT && found == NULL);
    assert(DMATranslatedDomainBeginCall(manager, 2, &found) == OS_EOK && found == domain);
    assert(DMATranslatedDomainBeginCall(manager, 2, &again) == OS_EBUSY && again == NULL);
    assert(DMATranslatedDomainEndCall(found) == OS_EOK);
    found = NULL;

    // Two domains never share a nonzero ID. ID 0 marks a domain that no system
    // call can name. It does not conflict, and a lookup for 0 is refused.
    second.ID = 2;
    assert(DMATranslatedDomainCreate(manager, DMAIOMMUSimUnit(sim), &second, &unnamed) == OS_EBUSY);
    assert(unnamed == NULL);
    second.ID = 0;
    assert(DMATranslatedDomainCreate(manager, DMAIOMMUSimUnit(sim), &second, &unnamed) == OS_EOK);
    assert(DMATranslatedDomainConnect(unnamed) == OS_EOK);
    assert(DMATranslatedDomainBeginCall(manager, 0, &found) == OS_EINVALPARAMS && found == NULL);
    assert(DMATranslatedDomainDestroy(&unnamed) == OS_EOK);

    // A destroy that cannot finish leaves the domain Closing. The call then
    // ends, and a later call can find the domain and try again.
    assert(DMATranslatedDomainBeginCall(manager, 2, &found) == OS_EOK && found == domain);
    assert(DMAAddressSpaceAcquire(domain->AddressSpace) == OS_EOK);
    extra = domain->AddressSpace;
    assert(DMATranslatedDomainDestroy(&found) == OS_EBUSY && found == domain);
    assert(domain->State == DMATranslatedDomainClosing);
    assert(DMATranslatedDomainEndCall(found) == OS_EOK);
    DMAAddressSpaceRelease(&extra);
    found = NULL;

    // A destroyed domain can no longer be found, and its ID is not reused.
    assert(DMATranslatedDomainBeginCall(manager, 2, &found) == OS_EOK && found == domain);
    assert(DMATranslatedDomainDestroy(&found) == OS_EOK && found == NULL);
    domain = NULL;
    assert(DMATranslatedDomainBeginCall(manager, 2, &found) == OS_ENOENT && found == NULL);
    assert(DMAManagerAllocateDomainID(manager, &id) == OS_EOK && id == 3);

    // A manager can run out of IDs. The output stays unchanged.
    manager->NextDomainID = UINT64_MAX;
    assert(DMAManagerAllocateDomainID(manager, &id) == OS_EOVERFLOW && id == 3);

    assert(DMAIOMMUSimDestroy(&sim) == OS_EOK);
    __FinishDomainManager(&manager, managerHandle, service);
    puts("Translated domains: domain IDs and one system call at a time per domain passed");
}
