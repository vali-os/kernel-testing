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
 *
 * Mixed native SMMU backends through real manager, grants and SHM operations.
 * The fault worker cases drive the production DMAIOMMUFaultWorkerRound
 * against both backends (docs/iommu-patch-4b.md, B7).
 */

#define main __BoundRegressionMain
// mixed_support.inc wraps the pool release with its own memory checks.
#define DMA_TEST_EXTERNAL_POOL_RELEASE
#include "../dma_bound_test.c"
#undef main
#include "v3/model.h"
#include "mmu500/model.h"
#include "../../kernel/memory/dma/private.h"
#include "mixed_support.inc"
#include "../../kernel/memory/dma/iommu-faults.h"
#include "../../kernel/memory/dma/iommu-start.h"
#include "../../kernel/memory/dma/iommu/boot-units.h"
#include <dma/iommu.h>
#include <setjmp.h>
#include <sys/wait.h>
#include <unistd.h>

#define __MIXED_IOVA_LAST 0x1fffffULL
#define __MIXED_DOMAINS 4U
#define __MIXED_UNKNOWN_SID 99U // A Stream ID that no domain of any fixture holds.

// Four independent domains let one generation fail while a reset peer and an
// unrelated domain on the other generation remain distinguishable.
typedef struct __MixedDomain {
    unsigned int          Backend;
    uint32_t              SID;
    DMATranslatedDomain_t* Domain;
    uint64_t              Attachment;
    OSDmaBindingResult_t   Binding;
    uuid_t                ContextHandle;
    SHMDeviceContext_t*    Context;
} __MixedDomain_t;

typedef struct __MixedFixture {
    MSContextSecurity_t* Service;
    MSContextSecurity_t* Driver;
    DMAManager_t*        Manager;
    uuid_t              ManagerHandle;
    unsigned int        Count;
    __MixedDomain_t      Domains[__MIXED_DOMAINS];
} __MixedFixture_t;

static void
__AckMixedEvents(
    _In_ DMAManager_t* manager)
{
    DMAAttachmentEventBatch_t batch;

    do {
        assert(DMAManagerSnapshotEvents(manager, DMA_MANAGER_MAX_EVENTS, &batch) == OS_EOK);
        assert(DMAManagerFinishEvents(manager, &batch, true) == OS_EOK);
    } while (batch.Count != 0);
}

static DMATranslatedDomainConfig_t
__MixedConfig(
    _In_ uint64_t        key,
    _In_ const uint32_t* sid,
    _In_ const uuid_t*   device,
    _In_ uint64_t        first)
{
    return (DMATranslatedDomainConfig_t) {
        .Host = 1, .RequesterGroup = key, .CachePolicy = SHMDeviceCacheCoherent,
        .AddressLimit = __MIXED_IOVA_LAST, .HardwareIDs = sid, .HardwareIDCount = 1,
        .Devices = device, .DeviceCount = 1,
        .AddressSpace = { .Bounds = { first, __MIXED_IOVA_LAST }, .Granularity = __MIXED_PAGE_SIZE }
    };
}

static void
__PrepareMixedFixture(
    _InOut_ __MixedFixture_t*    fixture,
    _In_    MSContextSecurity_t* service,
    _In_    MSContextSecurity_t* driver,
    _In_    unsigned int         count,
    _In_    bool                 sharedReset,
    _In_    bool                 equalAddresses)
{
    unsigned int index;

    assert(count == 2 || count == 4);
    memset(fixture, 0, sizeof(*fixture));
    fixture->Service = service;
    fixture->Driver = driver;
    fixture->Count = count;
    __MixedStart();
    g_current = service;
    fixture->Manager = __CreateManager(&fixture->ManagerHandle);
    for (index = 0; index < count; index++) {
        __MixedDomain_t* entry = &fixture->Domains[index];
        uuid_t device = 1800 + index;
        DMATranslatedDomainConfig_t config;
        DMATranslatedAttachmentParameters_t parameters;
        DMAAttachmentRegistration_t* registration = NULL;
        OSDmaAttachmentId_t attachment;

        entry->Backend = index % __MixedBackendCount;
        entry->SID = 7 + index / __MixedBackendCount;
        config = __MixedConfig(300 + index, &entry->SID, &device,
            equalAddresses ? 0x10000 : (index + 1) * 0x10000);
        assert(DMATranslatedDomainCreate(fixture->Manager, g_mixedUnits[entry->Backend],
            &config, &entry->Domain) == OS_EOK);
        assert(entry->Domain->ConnectionSpace == entry->Domain->AddressSpace);
        assert(atomic_load(&entry->Domain->AddressSpace->References) == 2);
        assert(DMATranslatedDomainConnect(entry->Domain) == OS_EOK);
        parameters = (DMATranslatedAttachmentParameters_t) {
            device, sharedReset && index < 2 ? 500 : 500 + index, __MIXED_IOVA_LAST
        };
        assert(DMAManagerPrepareTranslatedAttachment(fixture->Manager, entry->Domain,
            &parameters, &registration, &attachment) == OS_EOK);
        assert(DMAManagerPublishAttachment(&registration) == OS_EOK);
        entry->Attachment = attachment.Value;
    }
    // Finish reset-group membership before any driver opens a binding.
    for (index = 0; index < count; index++) {
        __MixedDomain_t* entry = &fixture->Domains[index];

        entry->Binding = __BindAttachment(fixture->Manager, &(OSDmaBindParameters_t) {
            .Attachment = entry->Attachment, .Principal = driver->GlobalHandleID, .RequestId = 1
        });
    }
    g_current = driver;
    for (index = 0; index < count; index++) {
        __MixedDomain_t* entry = &fixture->Domains[index];
        OSDmaBoundOpenParameters_t parameters = { entry->Binding.Generation, __MIXED_IOVA_LAST };
        SHMRecord_t* record;

        assert(ScDmaOpenBound(entry->Binding.Handle, &parameters, &entry->ContextHandle) == OS_EOK);
        record = LookupHandle(entry->ContextHandle, HandleTypeSHMAccess);
        assert(record != NULL);
        entry->Context = record->Object;
        assert(entry->Context->AddressSpace == entry->Domain->AddressSpace);
    }
}

static void
__CloseMixedClients(
    _InOut_ __MixedFixture_t* fixture)
{
    unsigned int index;

    g_current = fixture->Driver;
    for (index = 0; index < fixture->Count; index++) {
        __MixedDomain_t* entry = &fixture->Domains[index];

        assert(ScResourceRelease(entry->ContextHandle) == OS_EOK);
        assert(DestroyHandle(entry->Binding.Handle) == OS_EOK);
    }
    __Drain();
    g_current = fixture->Service;
    __AckMixedEvents(fixture->Manager);
    __RemoveAllAttachments(fixture->Manager);
}

static void
__FinishMixedFixture(
    _InOut_ __MixedFixture_t* fixture)
{
    unsigned int index;

    __CloseMixedClients(fixture);
    for (index = 0; index < fixture->Count; index++) {
        assert(DMATranslatedDomainDestroy(&fixture->Domains[index].Domain) == OS_EOK);
    }
    assert(DestroyHandle(fixture->ManagerHandle) == OS_EOK);
    DMAManagerRelease(&fixture->Manager);
    __Drain();
    __MixedFinish();
}

// A second space without a manager registry entry must still be unable to use
// an existing SID. This tests the native reservation independently of the
// manager's own duplicate-domain checks.
static void
__CheckMixedSID(
    _In_ __MixedDomain_t* entry,
    _In_ oserr_t         expected)
{
    DMAIOVAConfig_t config = { { 0x10000, __MIXED_IOVA_LAST }, __MIXED_PAGE_SIZE, NULL, 0 };
    DMAIOMMUUnit_t* unit = g_mixedUnits[entry->Backend];
    struct DMAAddressSpace* space = NULL;
    void* connection = NULL;

    assert(DMAAddressSpaceCreateTranslated(unit, &config, &space) == OS_EOK);
    MutexLock(&unit->Lock);
    assert(unit->Ops.PrepareHardwareIDs(space->Translated.BackendSpace,
        &entry->SID, 1, &connection) == expected);
    if (expected == OS_EOK) unit->Ops.DestroyHardwareIDs(space->Translated.BackendSpace, connection);
    else assert(connection == NULL);
    MutexUnlock(&unit->Lock);
    assert(DMAAddressSpaceDestroy(&space) == OS_EOK);
}

static void
__HoldMixedWalks(
    _In_ unsigned int backend,
    _In_ bool         hold)
{
    if (backend == __MixedV3) g_smmuv3Model.HeldWalks = hold ? 1 : 0;
    else g_smmu500Model.HeldWalks = hold ? 1 : 0;
}

static struct OSDmaMappingResult
__MapMixed(
    _In_ __MixedDomain_t*  entry,
    _In_ uuid_t           source,
    _In_ size_t           offset,
    _In_ enum DMADirection direction)
{
    struct OSDmaMapParameters parameters = { .Offset = offset, .Length = __MIXED_PAGE_SIZE,
        .Direction = direction };
    struct OSDmaMappingResult result;

    assert(ScDmaMapShm(entry->ContextHandle, source, &parameters, &result) == OS_EOK);
    assert(result.SegmentCount == 1 && result.InlineSegment.Length == __MIXED_PAGE_SIZE);
    return result;
}

static oserr_t
__MixedAccess(
    _In_  const __MixedDomain_t* entry,
    _In_  uint64_t               address,
    _In_  bool                   write,
    _Out_ uint64_t*              physicalOut)
{
    if (entry->Backend == __MixedV3) {
        return SMMUv3ModelAccess(entry->SID, address, write, physicalOut);
    }
    return SMMU500ModelAccess(entry->SID, address, write, physicalOut);
}

static void
__TestSharedBuffer(
    _In_ MSContextSecurity_t* service,
    _In_ MSContextSecurity_t* driver,
    _In_ enum DMADirection    direction)
{
    __MixedFixture_t fixture;
    SHMHandle_t buffer;
    struct OSDmaMappingResult mappings[2];
    uint64_t physical[2];
    unsigned int index;

    __PrepareMixedFixture(&fixture, service, driver, 2, false, false);
    assert(SHMCreateDeviceBuffer(__MIXED_PAGE_SIZE, __MIXED_PAGE_SIZE, 0, &buffer) == OS_EOK);
    for (index = 0; index < 2; index++) {
        mappings[index] = __MapMixed(&fixture.Domains[index], buffer.ID, 0, direction);
        assert(__MixedAccess(&fixture.Domains[index], mappings[index].InlineSegment.Address,
            direction != DMAToDevice, &physical[index]) == OS_EOK);
        if (direction == DMABidirectional) {
            uint64_t readPhysical;

            assert(__MixedAccess(&fixture.Domains[index], mappings[index].InlineSegment.Address,
                false, &readPhysical) == OS_EOK);
            assert(readPhysical == physical[index]);
        }
    }
    assert(mappings[0].InlineSegment.Address != mappings[1].InlineSegment.Address);
    assert(physical[0] == physical[1]);
    assert(SMMUTestPhysical(physical[0], __MIXED_PAGE_SIZE) == buffer.Buffer);
    for (index = 0; index < 2; index++) {
        if (direction != DMABidirectional) {
            uint64_t untouched = UINT64_MAX;

            assert(__MixedAccess(&fixture.Domains[index], mappings[index].InlineSegment.Address,
                direction == DMAToDevice, &untouched) == OS_EDEVFAULT);
            assert(untouched == UINT64_MAX);
        }
        assert(ScResourceRelease(mappings[index].Handle) == OS_EOK);
    }
    assert(SHMDetach(&buffer) == OS_EOK);
    __Drain();
    __FinishMixedFixture(&fixture);
}

static void
__TestEqualAddresses(
    _In_ MSContextSecurity_t* service,
    _In_ MSContextSecurity_t* driver)
{
    __MixedFixture_t fixture;
    SHMHandle_t buffer;
    struct OSDmaMappingResult mappings[2];
    uint64_t physical[2];
    unsigned int index;

    __PrepareMixedFixture(&fixture, service, driver, 2, false, true);
    assert(SHMCreateDeviceBuffer(2 * __MIXED_PAGE_SIZE, __MIXED_PAGE_SIZE, 0, &buffer) == OS_EOK);
    for (index = 0; index < 2; index++) {
        memset((uint8_t*)buffer.Buffer + index * __MIXED_PAGE_SIZE, 0x31 + index, __MIXED_PAGE_SIZE);
        mappings[index] = __MapMixed(&fixture.Domains[index], buffer.ID, index * __MIXED_PAGE_SIZE, DMABidirectional);
        assert(__MixedAccess(&fixture.Domains[index], mappings[index].InlineSegment.Address,
            false, &physical[index]) == OS_EOK);
        assert(*(uint8_t*)SMMUTestPhysical(physical[index], 1) == 0x31 + index);
        __CheckMixedSID(&fixture.Domains[index], OS_EEXISTS);
        {
            uuid_t device = 2200 + index;
            DMATranslatedDomainConfig_t config = __MixedConfig(800 + index,
                &fixture.Domains[index].SID, &device, 0x10000);
            DMATranslatedDomain_t* duplicate = NULL;

            g_current = service;
            // Native reservation runs before manager registry publication.
            assert(DMATranslatedDomainCreate(fixture.Manager, g_mixedUnits[index],
                &config, &duplicate) == OS_EEXISTS);
            assert(duplicate == NULL);
            g_current = driver;
        }
    }
    assert(mappings[0].InlineSegment.Address == mappings[1].InlineSegment.Address);
    assert(physical[0] + __MIXED_PAGE_SIZE == physical[1]);
    *(uint8_t*)SMMUTestPhysical(physical[0], 1) = 0x55;
    assert(*((uint8_t*)buffer.Buffer + __MIXED_PAGE_SIZE) == 0x32);
    for (index = 0; index < 2; index++) assert(ScResourceRelease(mappings[index].Handle) == OS_EOK);
    assert(SHMDetach(&buffer) == OS_EOK);
    __Drain();
    __FinishMixedFixture(&fixture);
}

static void
__TestDelayedMapping(
    _In_ MSContextSecurity_t* service,
    _In_ MSContextSecurity_t* driver,
    _In_ unsigned int        backend)
{
    __MixedFixture_t fixture;
    SHMHandle_t buffer;
    struct OSDmaMappingResult mappings[2];
    SHMDeviceMapping_t* mapping;
    DMAIOVARequest_t request = { .Length = __MIXED_PAGE_SIZE, .Limit = __MIXED_IOVA_LAST };
    DMAIOVAAllocation_t* interval = NULL;
    OSDmaStopTicket_t ticket;
    uint64_t physical;
    uint64_t after;
    unsigned int peer = 1 - backend;

    __PrepareMixedFixture(&fixture, service, driver, 2, false, false);
    assert(SHMCreateDeviceBuffer(__MIXED_PAGE_SIZE, __MIXED_PAGE_SIZE, 0, &buffer) == OS_EOK);
    mappings[backend] = __MapMixed(&fixture.Domains[backend], buffer.ID, 0, DMAToDevice);
    mappings[peer] = __MapMixed(&fixture.Domains[peer], buffer.ID, 0, DMAToDevice);
    mapping = ((SHMRecord_t*)LookupHandle(mappings[backend].Handle, HandleTypeSHMAccess))->Object;
    assert(__MixedAccess(&fixture.Domains[backend], mappings[backend].InlineSegment.Address, false, &physical) == OS_EOK);
    __HoldMixedWalks(backend, true);
    assert(ScResourceRelease(mappings[backend].Handle) == OS_ETIMEOUT);
    assert(mapping->AddressMapping != NULL && mapping->Access.Buffer != NULL);
    assert(DMAIOVAAllocate(fixture.Domains[backend].Domain->AddressSpace->Translated.Allocator, &request, &interval) == OS_EOK);
    assert(DMAIOVAAllocationRange(interval)->First != mappings[backend].InlineSegment.Address);
    assert(DMAIOVAAllocationRelease(&interval) == OS_EOK);
    // Closing the source's CPU view and the independent mapping must not free
    // pages that the delayed unit can still reach through its cached entry.
    assert(SHMDetach(&buffer) == OS_EOK);
    assert(ScResourceRelease(mappings[peer].Handle) == OS_EOK);
    __Drain();
    assert(__MixedAccess(&fixture.Domains[backend], mappings[backend].InlineSegment.Address, false, &after) == OS_EOK);
    assert(after == physical && __FindMixedMemory(physical, __MIXED_PAGE_SIZE) != NULL);
    g_current = service;
    assert(DMAManagerPrepareStop(fixture.Manager, fixture.Domains[backend].Attachment, &ticket) == OS_EOK);
    // Physical stop is simulated here: no new modeled device access is issued
    // after confirmation. Old table walks still hold the invalidation open.
    assert(DMAManagerCompleteStop(fixture.Manager, &ticket) == OS_ETIMEOUT);
    assert(mapping->AddressMapping != NULL);
    __HoldMixedWalks(backend, false);
    assert(DMAManagerCompleteStop(fixture.Manager, &ticket) == OS_EOK);
    assert(mapping->State == SHMDeviceMappingStopped && mapping->AddressMapping == NULL);
    assert(__MixedAccess(&fixture.Domains[backend], mappings[backend].InlineSegment.Address, false, &after) == OS_EDEVFAULT);
    assert(DMAIOVAAllocate(fixture.Domains[backend].Domain->AddressSpace->Translated.Allocator, &request, &interval) == OS_EOK);
    assert(DMAIOVAAllocationRange(interval)->First == mappings[backend].InlineSegment.Address);
    assert(DMAIOVAAllocationRelease(&interval) == OS_EOK);
    g_current = driver;
    assert(ScResourceRelease(mappings[backend].Handle) == OS_EOK);
    __Drain();
    assert(__FindMixedMemory(physical, __MIXED_PAGE_SIZE) == NULL);
    __FinishMixedFixture(&fixture);
}

// A 512-byte restricted grant inside a pool buffer, mapped through one real
// backend's register model. The 512 bytes are not whole granules, so the
// kernel copies them through one private 4 KiB bounce granule. The model's
// translation covers that whole granule, read-only for DMAToDevice, and the
// published segment stays 512 bytes. While a removal is held back by an old
// table walk, the bounce unit is not given back to the pool. The pool release
// wrapper also checks that no cached translation still points into it.
static void
__TestMixedBounce(
    _In_ MSContextSecurity_t* service,
    _In_ MSContextSecurity_t* driver,
    _In_ unsigned int        backend)
{
    __MixedFixture_t fixture;
    __MixedDomain_t* entry;
    SHMHandle_t buffer;
    SHMReference_t reference;
    SHMHandle_t view;
    struct OSDmaMapParameters parameters = { .Offset = 0, .Length = 512, .Direction = DMAToDevice };
    struct SHMAccessBeginParameters begin = { .Kind = DMAAccessTransfer, .Length = 512 };
    struct OSDmaMappingResult result;
    SHMDeviceMapping_t* mapping;
    const uint8_t* bounce;
    uint64_t unit;
    uint64_t physical;
    uint8_t* bytes;

    __PrepareMixedFixture(&fixture, service, driver, 2, false, false);
    entry = &fixture.Domains[backend];
    assert(SHMCreateDeviceBuffer(2 * __MIXED_PAGE_SIZE, __MIXED_PAGE_SIZE, 0, &buffer) == OS_EOK);
    bytes = buffer.Buffer;
    for (size_t i = 0; i < 2 * __MIXED_PAGE_SIZE; i++) {
        bytes[i] = (uint8_t)(i * 5 + 1);
    }
    assert(SHMResolve(buffer.ID, &reference) == OS_EOK);
    assert(SHMViewCreate(&reference, 100, 512, GrantTokenScopeRead, driver, &view) == OS_EOK);
    assert(ReleaseGlobalHandle(reference.GlobalHandleID) == OS_EINCOMPLETE);
    assert(ScDmaMapShm(entry->ContextHandle, view.ID, &parameters, &result) == OS_EOK);
    assert(result.SegmentCount == 1 && result.InlineSegment.Length == 512);
    mapping = ((SHMRecord_t*)LookupHandle(result.Handle, HandleTypeSHMAccess))->Object;
    assert(mapping->Stream.Bounce.Translated && mapping->Stream.Bounce.UnitCount == 1);
    unit = mapping->Stream.Bounce.Units[0].PhysicalBase;
    assert(__FindMixedMemory(unit, __MIXED_PAGE_SIZE) != NULL);

    // The whole granule is installed for reads, and nothing past it.
    assert(__MixedAccess(entry, result.InlineSegment.Address, false, &physical) == OS_EOK && physical == unit);
    assert(__MixedAccess(entry, result.InlineSegment.Address + __MIXED_PAGE_SIZE - 1, false, &physical) == OS_EOK);
    assert(physical == unit + __MIXED_PAGE_SIZE - 1);
    assert(__MixedAccess(entry, result.InlineSegment.Address, true, &physical) == OS_EDEVFAULT);
    assert(__MixedAccess(entry, result.InlineSegment.Address + __MIXED_PAGE_SIZE, false, &physical) == OS_EDEVFAULT);
    assert(ScShmAccessBegin(NULL, result.Handle, &begin) == OS_EOK);
    bounce = SMMUTestPhysical(unit, __MIXED_PAGE_SIZE);
    for (size_t i = 0; i < __MIXED_PAGE_SIZE; i++) {
        assert(bounce[i] == (i < 512 ? bytes[100 + i] : 0));
    }
    assert(ScShmAccessEnd(result.Handle, DMAAccessTransfer, 512) == OS_EOK);

    // A held table walk delays the removal. The unit stays allocated.
    __HoldMixedWalks(backend, true);
    assert(ScResourceRelease(result.Handle) == OS_ETIMEOUT);
    assert(mapping->AddressMapping != NULL && mapping->Stream.Bounce.Units[0].Owner != NULL);
    assert(__FindMixedMemory(unit, __MIXED_PAGE_SIZE) != NULL);
    __HoldMixedWalks(backend, false);
    assert(ScResourceRelease(result.Handle) == OS_EOK);
    __Drain();
    assert(__FindMixedMemory(unit, __MIXED_PAGE_SIZE) == NULL);
    assert(DestroyHandle(view.ID) == OS_EOK);
    assert(SHMDetach(&buffer) == OS_EOK);
    __Drain();
    __FinishMixedFixture(&fixture);
}

static void
__TestDelayedDisconnect(
    _In_ MSContextSecurity_t* service,
    _In_ MSContextSecurity_t* driver,
    _In_ unsigned int        backend)
{
    __MixedFixture_t fixture;
    DMATranslatedDomain_t* domain;
    void* connection;
    struct DMAAddressSpace* space;
    unsigned int peer = 1 - backend;

    __PrepareMixedFixture(&fixture, service, driver, 2, false, false);
    __CloseMixedClients(&fixture);
    domain = fixture.Domains[backend].Domain;
    connection = domain->Connection;
    space = domain->AddressSpace;
    __HoldMixedWalks(backend, true);
    assert(DMATranslatedDomainDestroy(&fixture.Domains[backend].Domain) == OS_ETIMEOUT);
    assert(domain->Connection == connection && domain->ConnectionSpace == space);
    assert(domain->ConnectionState == DMAConnectionDisconnecting);
    assert(atomic_load(&space->References) == 2);
    __CheckMixedSID(&fixture.Domains[backend], OS_EEXISTS);
    assert(DMATranslatedDomainDestroy(&fixture.Domains[peer].Domain) == OS_EOK);
    __CheckMixedSID(&fixture.Domains[peer], OS_EOK);
    // The healthy unit can return its entire control arena while old walks
    // still pin the other unit's disconnect and hardware IDs.
    if (peer == __MixedV3) {
        assert(SMMUv3UnitDestroy(&g_mixedV3) == OS_EOK && g_mixedV3 == NULL);
    } else {
        assert(SMMU500UnitDestroy(&g_mixed500) == OS_EOK && g_mixed500 == NULL);
    }
    g_mixedUnits[peer] = NULL;
    __HoldMixedWalks(backend, false);
    assert(DMATranslatedDomainDestroy(&fixture.Domains[backend].Domain) == OS_EOK);
    __CheckMixedSID(&fixture.Domains[backend], OS_EOK);
    assert(DestroyHandle(fixture.ManagerHandle) == OS_EOK);
    DMAManagerRelease(&fixture.Manager);
    __Drain();
    __MixedFinish();
}

// Cached hardware state of both register models. Reading and acknowledging a
// fault must not change it, so the fault cases compare a copy taken before
// the fault with the state after Poll.
typedef struct __MixedCaches {
    SMMUv3ModelRoute_t        V3Routes[SMMUV3_MODEL_CACHE_ENTRIES];
    SMMUv3ModelTranslation_t  V3Translations[SMMUV3_MODEL_CACHE_ENTRIES];
    SMMU500ModelRoute_t       MMU500Routes[SMMU500_MODEL_CACHE_ENTRIES];
    SMMU500ModelTranslation_t MMU500Translations[SMMU500_MODEL_CACHE_ENTRIES];
} __MixedCaches_t;

static void
__SaveMixedCaches(
    _Out_ __MixedCaches_t* caches)
{
    memcpy(caches->V3Routes, g_smmuv3Model.Routes, sizeof(caches->V3Routes));
    memcpy(caches->V3Translations, g_smmuv3Model.Translations, sizeof(caches->V3Translations));
    memcpy(caches->MMU500Routes, g_smmu500Model.Routes, sizeof(caches->MMU500Routes));
    memcpy(caches->MMU500Translations, g_smmu500Model.Translations, sizeof(caches->MMU500Translations));
}

// Check before another modeled access can refill the caches from the still
// valid tables. Neither Poll nor a unit failure may change Present, SID,
// VMID, IOVA or descriptor.
static void
__CheckMixedCaches(
    _In_ const __MixedCaches_t* caches)
{
    assert(memcmp(caches->V3Routes, g_smmuv3Model.Routes, sizeof(caches->V3Routes)) == 0);
    assert(memcmp(caches->V3Translations, g_smmuv3Model.Translations, sizeof(caches->V3Translations)) == 0);
    assert(memcmp(caches->MMU500Routes, g_smmu500Model.Routes, sizeof(caches->MMU500Routes)) == 0);
    assert(memcmp(caches->MMU500Translations, g_smmu500Model.Translations, sizeof(caches->MMU500Translations)) == 0);
}

// Maps the first page of buffer into every domain of the fixture, readable
// by the device, and records the physical address each translation reaches.
static void
__MapMixedFirstPage(
    _In_  __MixedFixture_t*          fixture,
    _In_  uuid_t                     buffer,
    _Out_ struct OSDmaMappingResult* mappings,
    _Out_ uint64_t*                  physical)
{
    unsigned int index;

    for (index = 0; index < fixture->Count; index++) {
        mappings[index] = __MapMixed(&fixture->Domains[index], buffer, 0, DMAToDevice);
        assert(__MixedAccess(&fixture->Domains[index], mappings[index].InlineSegment.Address,
            false, &physical[index]) == OS_EOK);
    }
}

// Polls the unit of backend through its native entry. Poll takes and
// releases the unit mutex itself.
static oserr_t
__PollMixedUnit(
    _In_  unsigned int     backend,
    _Out_ DMAIOMMUFault_t* faults,
    _In_  uint32_t         capacity,
    _Out_ uint32_t*        countOut)
{
    if (backend == __MixedV3) {
        return SMMUv3UnitPoll(g_mixedV3, faults, capacity, countOut);
    }
    return SMMU500UnitPoll(g_mixed500, faults, capacity, countOut);
}

static bool
__MixedCompletionUnreliable(
    _In_ unsigned int backend)
{
    if (backend == __MixedV3) {
        return g_mixedV3->Base.CompletionUnreliable;
    }
    return g_mixed500->Base.CompletionUnreliable;
}

// Polls exactly one device fault record. The unit stays healthy, and Poll
// has released the unit mutex, so the caller may pass the record on to
// DMAManagerReportFault, which takes manager and group locks.
static DMAIOMMUFault_t
__PollMixedDeviceFault(
    _In_ unsigned int backend)
{
    DMAIOMMUFault_t faults[2];
    uint32_t        count = 77;

    assert(__PollMixedUnit(backend, faults, 2, &count) == OS_EOK && count == 1);
    assert(!g_mixedUnits[backend]->Lock.held);
    assert(DMAIOMMUUnitCheck(g_mixedUnits[backend]) == OS_EOK);
    assert(!__MixedCompletionUnreliable(backend));
    return faults[0];
}

// Records a translation fault for the stream of entry at address, the way
// each unit reports a device access to an address with no mapping. SMMUv3
// writes event F_TRANSLATION (0x10) to its event queue. The MMU-500 latches
// TF in the fault status of the context bank that serves the domain.
static void
__InjectMixedTranslationFault(
    _In_ const __MixedDomain_t* entry,
    _In_ uint64_t               address)
{
    SMMU500Space_t* space;

    if (entry->Backend == __MixedV3) {
        SMMUv3ModelEvent(entry->SID, 0x10, address);
        return;
    }
    space = entry->Domain->AddressSpace->Translated.BackendSpace;
    SMMU500ModelContextFault(space->Bank, SMMU500_FSR_TF, entry->SID, address, false);
}

// Records a fault for a Stream ID that no domain holds. On SMMUv3 it is a
// translation fault, so DMAManagerReportFault searches the domains and finds
// none. On the MMU-500, a Stream ID that matches no stream slot raises USF,
// which Poll returns as a NoRoute record.
static void
__InjectMixedUnknownStream(
    _In_ unsigned int backend,
    _In_ uint32_t     sid,
    _In_ uint64_t     address)
{
    if (backend == __MixedV3) {
        SMMUv3ModelEvent(sid, 0x10, address);
        return;
    }
    SMMU500ModelGlobalFault(SMMU500_GFSR_USF, sid, address, false);
}

// Checks that only the attachment of the faulting domain has an event. It
// carries only DMA_ATTACHMENT_DEVICE_FAULT, the current binding generation
// and stop round 0, and the faulting domain counted one fault. Every other
// attachment has no event and its domain counted nothing. This includes the
// reset peer on the other unit, which shares a recovery group with the
// faulting device.
static void
__CheckMixedFaultEvents(
    _In_ __MixedFixture_t* fixture,
    _In_ unsigned int      faulting)
{
    unsigned int index;

    for (index = 0; index < fixture->Count; index++) {
        __MixedDomain_t* entry = &fixture->Domains[index];
        DMAAttachment_t* attachment = __FindTestAttachment(fixture->Manager, entry->Attachment);

        if (index != faulting) {
            assert(!attachment->Event.Queued && entry->Domain->FaultCount == 0);
            continue;
        }
        assert(attachment->Event.Queued);
        assert(attachment->Event.Value.Reasons == DMA_ATTACHMENT_DEVICE_FAULT);
        assert(attachment->Event.Value.Generation == attachment->Binding.Generation);
        assert(attachment->Event.Value.StopEpoch == 0);
        assert(entry->Domain->FaultCount == 1);
    }
}

// A device fault stops nothing. Both units stay healthy, every domain stays
// Ready, every recovery group stays Live, every binding still accepts work
// and every installed mapping still translates to the same page.
static void
__CheckMixedNothingStopped(
    _In_ __MixedFixture_t*                fixture,
    _In_ const struct OSDmaMappingResult* mappings,
    _In_ const uint64_t*                  physical)
{
    unsigned int index;
    uint64_t     after;

    for (index = 0; index < __MixedBackendCount; index++) {
        assert(DMAIOMMUUnitCheck(g_mixedUnits[index]) == OS_EOK);
        assert(!__MixedCompletionUnreliable(index));
    }
    for (index = 0; index < fixture->Count; index++) {
        __MixedDomain_t* entry = &fixture->Domains[index];

        assert(entry->Domain->State == DMATranslatedDomainReady);
        assert(entry->Context->Binding->Group->Access.State == DMARecoveryLive);
        assert(entry->Context->Binding->State == DMABindingLive);
        assert(DMABindingCheckOperation(entry->Context->Binding) == OS_EOK);
        assert(__MixedAccess(entry, mappings[index].InlineSegment.Address, false, &after) == OS_EOK);
        assert(after == physical[index]);
    }
}

// A fault for a Stream ID that no domain holds returns OS_ENOENT and changes
// nothing. The event and count of the first fault are still the only ones.
static void
__CheckMixedUnknownStream(
    _In_ __MixedFixture_t* fixture,
    _In_ unsigned int      backend)
{
    DMAIOMMUFault_t fault;

    __InjectMixedUnknownStream(backend, __MIXED_UNKNOWN_SID, 0x1f0000);
    fault = __PollMixedDeviceFault(backend);
    assert(fault.HardwareID == __MIXED_UNKNOWN_SID);
    assert(fault.Kind == (backend == __MixedV3 ? DMAIOMMUFaultNoMapping : DMAIOMMUFaultNoRoute));
    assert(DMAManagerReportFault(fixture->Manager, g_mixedUnits[backend], &fault) == OS_ENOENT);
    __CheckMixedFaultEvents(fixture, backend);
}

// Fills the SMMUv3 event queue past its end, so the unit drops one event and
// reports an overflow. Poll returns one ReportsLost record first. With a
// capacity of 1 that record fills the call. DMAManagerReportFault logs it at
// ERROR and returns OS_EOK without touching any domain. The queued events
// belong to a Stream ID that no domain holds. They are read and reported
// until the queue is empty, and each one returns OS_ENOENT.
static void
__CheckMixedReportsLost(
    _In_ __MixedFixture_t* fixture)
{
    DMAIOMMUUnit_t* unit = g_mixedUnits[__MixedV3];
    uint32_t        queueSize = 1U << g_mixedV3->EventBits;
    DMAIOMMUFault_t faults[8];
    uint32_t        count = 77;
    uint32_t        index;

    for (index = 0; index <= queueSize; index++) {
        SMMUv3ModelEvent(__MIXED_UNKNOWN_SID, 0x10, 0x1f0000);
    }
    assert(g_smmuv3Model.DroppedEvents == 1);
    assert(__PollMixedUnit(__MixedV3, faults, 1, &count) == OS_EOK && count == 1);
    assert(faults[0].Kind == DMAIOMMUFaultReportsLost && faults[0].HardwareID == 0);
    g_boundErrorHistory[0] = '\0';
    assert(DMAManagerReportFault(fixture->Manager, unit, &faults[0]) == OS_EOK);
    assert(strstr(g_boundErrorHistory, "dropped an unknown number of fault reports") != NULL);

    do {
        assert(__PollMixedUnit(__MixedV3, faults, 8, &count) == OS_EOK);
        for (index = 0; index < count; index++) {
            assert(faults[index].Kind == DMAIOMMUFaultNoMapping);
            assert(faults[index].HardwareID == __MIXED_UNKNOWN_SID);
            assert(DMAManagerReportFault(fixture->Manager, unit, &faults[index]) == OS_ENOENT);
        }
    } while (count != 0);
    assert(DMAIOMMUUnitCheck(unit) == OS_EOK);
    __CheckMixedFaultEvents(fixture, __MixedV3);
}

// New work on the faulting domain still runs through its unit. A new mapping
// translates, and removing it invalidates the unit's cached translation, so
// the next access faults. Both steps need the unit to complete its commands.
static void
__CheckMixedMapAfterFault(
    _In_ __MixedDomain_t* entry,
    _In_ SHMHandle_t*     buffer)
{
    struct OSDmaMappingResult result;
    uint64_t                  physical;

    result = __MapMixed(entry, buffer->ID, __MIXED_PAGE_SIZE, DMAToDevice);
    assert(__MixedAccess(entry, result.InlineSegment.Address, false, &physical) == OS_EOK);
    assert(SMMUTestPhysical(physical, __MIXED_PAGE_SIZE) == (uint8_t*)buffer->Buffer + __MIXED_PAGE_SIZE);
    assert(ScResourceRelease(result.Handle) == OS_EOK);
    __Drain();
    assert(__MixedAccess(entry, result.InlineSegment.Address, false, &physical) == OS_EDEVFAULT);
}

// A device fault on one domain of a connected stream is reported and stops
// nothing (F1 of iommu-fault-containment.md). Domain backend faults. Its
// reset peer is the domain on the other unit that shares its recovery group.
// The record goes from Poll to DMAManagerReportFault the way a real caller
// passes it: after Poll has returned, with no lock held. The unit stays
// healthy, so the fixture is torn down completely at the end. That shows the
// cleanup after a device fault finishes.
static void
__TestMixedDeviceFault(
    _In_ MSContextSecurity_t* service,
    _In_ MSContextSecurity_t* driver,
    _In_ unsigned int        backend)
{
    __MixedFixture_t          fixture;
    __MixedDomain_t*          entry;
    __MixedCaches_t           caches;
    SHMHandle_t               buffer;
    struct OSDmaMappingResult mappings[__MIXED_DOMAINS];
    uint64_t                  physical[__MIXED_DOMAINS];
    DMAIOMMUFault_t           fault;
    uint64_t                  address;
    unsigned int              index;

    __PrepareMixedFixture(&fixture, service, driver, 4, true, false);
    entry = &fixture.Domains[backend];
    assert(SHMCreateDeviceBuffer(2 * __MIXED_PAGE_SIZE, __MIXED_PAGE_SIZE, 0, &buffer) == OS_EOK);
    __MapMixedFirstPage(&fixture, buffer.ID, mappings, physical);
    address = mappings[backend].InlineSegment.Address;

    __SaveMixedCaches(&caches);
    __InjectMixedTranslationFault(entry, address);
    fault = __PollMixedDeviceFault(backend);
    __CheckMixedCaches(&caches);
    assert(fault.Kind == DMAIOMMUFaultNoMapping && fault.HardwareID == entry->SID);
    assert(fault.DeviceAddress == address && (fault.Flags & DMA_IOMMU_FAULT_ADDRESS) != 0);

    assert(DMAManagerReportFault(fixture.Manager, g_mixedUnits[backend], &fault) == OS_EOK);
    __CheckMixedFaultEvents(&fixture, backend);
    __CheckMixedNothingStopped(&fixture, mappings, physical);
    __CheckMixedUnknownStream(&fixture, backend);
    if (backend == __MixedV3) {
        __CheckMixedReportsLost(&fixture);
    }
    __CheckMixedMapAfterFault(entry, &buffer);
    __CheckMixedNothingStopped(&fixture, mappings, physical);

    for (index = 0; index < fixture.Count; index++) {
        assert(ScResourceRelease(mappings[index].Handle) == OS_EOK);
    }
    assert(SHMDetach(&buffer) == OS_EOK);
    __Drain();
    __FinishMixedFixture(&fixture);
}

// How the unit-failure case fails its unit.
enum __MixedUnitFailure {
    // The unit reports the failure itself: GERROR on SMMUv3, an external
    // fault in the context bank status on the MMU-500. Completion can no
    // longer be trusted, so the native disconnect is refused as well.
    __MixedHardwareFailure,
    // DMATranslatedDomainFail fails the unit in the generic layer only. The
    // hardware still completes its commands, so the native disconnect works.
    __MixedGenericFailure
};

// Makes the unit of entry report a failure. Poll returns OS_ECANCELLED with
// no records. SMMUv3 sets GERROR.CMDQ_ERR (bit 0), a command queue error. The
// MMU-500 latches EF, an external abort, in the fault status of the domain's
// context bank, and Poll clears that status after logging it.
static void
__InjectMixedUnitFailure(
    _In_ __MixedDomain_t* entry)
{
    SMMU500Space_t* space;
    DMAIOMMUFault_t faults[2];
    uint32_t        count = 77;

    if (entry->Backend == __MixedV3) {
        g_smmuv3Model.Registers[SMMUV3_GERROR / 4] = 1;
        assert(__PollMixedUnit(__MixedV3, faults, 2, &count) == OS_ECANCELLED && count == 0);
        return;
    }
    space = entry->Domain->AddressSpace->Translated.BackendSpace;
    SMMU500ModelContextFault(space->Bank, SMMU500_FSR_EF, entry->SID, 0, false);
    assert(__PollMixedUnit(__Mixed500, faults, 2, &count) == OS_ECANCELLED && count == 0);
    assert(g_smmu500Model.Registers[(SMMU500ModelBank(space->Bank) + SMMU500_CB_FSR) / 4] == 0);
}

// Fails the unit of entry and blocks the recovery group of every domain on
// it. DMARecoveryBlockFailedUnits and DMATranslatedDomainFail take manager
// and group locks, which must never be taken while the unit mutex is held.
// Poll has released that mutex by the time it returns.
static void
__FailMixedUnit(
    _In_ __MixedDomain_t*        entry,
    _In_ enum __MixedUnitFailure failure)
{
    if (failure == __MixedHardwareFailure) {
        __InjectMixedUnitFailure(entry);
        assert(__MixedCompletionUnreliable(entry->Backend));
        assert(!g_mixedUnits[entry->Backend]->Lock.held);
        // No production code reacts to a failed Poll yet (4B). Block the
        // groups the way DMATranslatedDomainFail does after it fails a unit.
        assert(DMARecoveryBlockFailedUnits(entry->Domain->Manager) == OS_EOK);
        return;
    }
    assert(!g_mixedUnits[entry->Backend]->Lock.held);
    assert(DMATranslatedDomainFail(entry->Domain, OS_EDEVFAULT) == OS_EOK);
    assert(!__MixedCompletionUnreliable(entry->Backend));
}

// Failed units are terminal at the generic boundary. Run in a child so the
// test can check pinned records without resetting health or clearing caches
// merely to satisfy the parent fixture's leak checks.
static void
__TestMixedUnitFailure(
    _In_ MSContextSecurity_t*    service,
    _In_ MSContextSecurity_t*    driver,
    _In_ unsigned int            backend,
    _In_ enum __MixedUnitFailure failure)
{
    __MixedFixture_t fixture;
    __MixedCaches_t caches;
    SHMHandle_t buffer;
    struct OSDmaMappingResult mappings[__MIXED_DOMAINS];
    SHMDeviceMapping_t* deviceMappings[__MIXED_DOMAINS];
    struct OSDmaMappingResult independent;
    OSDmaStopTicket_t ticket;
    uint64_t physical[__MIXED_DOMAINS];
    uint64_t after;
    unsigned int index;
    unsigned int healthy = 3 - backend;
    bool unreliable = failure == __MixedHardwareFailure;
    DMAIOMMUUnit_t* unit;

    __PrepareMixedFixture(&fixture, service, driver, 4, true, false);
    assert(SHMCreateDeviceBuffer(2 * __MIXED_PAGE_SIZE, __MIXED_PAGE_SIZE, 0, &buffer) == OS_EOK);
    __MapMixedFirstPage(&fixture, buffer.ID, mappings, physical);
    for (index = 0; index < 4; index++) {
        deviceMappings[index] = ((SHMRecord_t*)LookupHandle(mappings[index].Handle, HandleTypeSHMAccess))->Object;
    }
    __SaveMixedCaches(&caches);
    __FailMixedUnit(&fixture.Domains[backend], failure);
    __CheckMixedCaches(&caches);
    for (index = 0; index < 4; index++) {
        __MixedDomain_t* entry = &fixture.Domains[index];
        bool blocked = index != healthy;

        assert(entry->Context->Binding->Group->Access.State == (blocked ? DMARecoveryBlocked : DMARecoveryLive));
        assert(__FindTestAttachment(fixture.Manager, entry->Attachment)->Event.Queued == blocked);
        assert(DMABindingCheckOperation(entry->Context->Binding) == (blocked ? OS_ECANCELLED : OS_EOK));
        // Acknowledging a diagnostic and blocking software admission do not
        // invalidate hardware. Cached routes and translations still work.
        assert(__MixedAccess(entry, mappings[index].InlineSegment.Address, false, &after) == OS_EOK);
        assert(after == physical[index]);
    }
    independent = __MapMixed(&fixture.Domains[healthy], buffer.ID, __MIXED_PAGE_SIZE, DMAToDevice);
    assert(ScResourceRelease(independent.Handle) == OS_EOK);
    g_current = service;
    assert(DMAManagerPrepareStop(fixture.Manager, fixture.Domains[backend].Attachment, &ticket) == OS_EOK);
    // Simulate physical stop for the shared reset group. Its healthy backend
    // cleans up even though the failed backend makes the overall pass fail.
    assert(DMAManagerCompleteStop(fixture.Manager, &ticket) == OS_ECANCELLED);
    assert(deviceMappings[1 - backend]->State == SHMDeviceMappingStopped);
    assert(deviceMappings[1 - backend]->AddressMapping == NULL);
    assert(deviceMappings[backend]->AddressMapping != NULL);
    assert(DMAManagerCompleteStop(fixture.Manager, &ticket) == OS_ECANCELLED);

    // The native backend distinguishes client faults from lost completion.
    // The generic gate currently rejects both, so probe this narrower native
    // contract directly, under its mutex, without freeing generic records.
    unit = g_mixedUnits[backend];
    MutexLock(&unit->Lock);
    assert(unit->Ops.DisconnectHardwareIDs(fixture.Domains[backend].Domain->AddressSpace->Translated.BackendSpace,
        fixture.Domains[backend].Domain->Connection, unit->Config.CompletionTimeoutNs) ==
        (unreliable ? OS_ECANCELLED : OS_EOK));
    MutexUnlock(&unit->Lock);
    assert(__MixedAccess(&fixture.Domains[backend], mappings[backend].InlineSegment.Address, false, &after) ==
        (unreliable ? OS_EOK : OS_EDEVFAULT));
    assert(deviceMappings[backend]->Access.Buffer != NULL);
    assert(__FindMixedMemory(physical[backend], __MIXED_PAGE_SIZE) != NULL);
    // Neither ordinary diagnostics nor a second cleanup pass restores health.
    assert(DMAIOMMUUnitCheck(unit) == OS_ECANCELLED);
}

static void
__TestMixedManagerLoss(
    _In_ MSContextSecurity_t* service,
    _In_ MSContextSecurity_t* driver,
    _In_ unsigned int        backend,
    _In_ bool                confirmed)
{
    __MixedFixture_t fixture;
    SHMHandle_t buffer;
    struct OSDmaMappingResult mappings[2];
    SHMDeviceMapping_t* mapping;
    OSDmaStopTicket_t ticket;
    DMAManager_t* replacement = NULL;
    uuid_t unused = UUID_INVALID;
    uint64_t physical;
    uint64_t after;
    unsigned int index;

    __PrepareMixedFixture(&fixture, service, driver, 2, true, false);
    assert(SHMCreateDeviceBuffer(__MIXED_PAGE_SIZE, __MIXED_PAGE_SIZE, 0, &buffer) == OS_EOK);
    for (index = 0; index < 2; index++) mappings[index] = __MapMixed(&fixture.Domains[index], buffer.ID, 0, DMAToDevice);
    mapping = ((SHMRecord_t*)LookupHandle(mappings[backend].Handle, HandleTypeSHMAccess))->Object;
    assert(__MixedAccess(&fixture.Domains[backend], mappings[backend].InlineSegment.Address, false, &physical) == OS_EOK);
    g_current = service;
    assert(DMAManagerPrepareStop(fixture.Manager, fixture.Domains[backend].Attachment, &ticket) == OS_EOK);
    if (confirmed) {
        __HoldMixedWalks(backend, true);
        // A simulated physical stop preceded this call. Completion still waits
        // for old hardware walks, leaving a real retryable SHM mapping.
        assert(DMAManagerCompleteStop(fixture.Manager, &ticket) == OS_ETIMEOUT);
    }
    assert(DestroyHandle(fixture.ManagerHandle) == OS_EOK);
    assert(fixture.Manager->State == DMAManagerClosed);
    assert(DMAManagerPrepareCreate(&replacement, &unused) == OS_EBUSY && replacement == NULL);
    assert(DMAManagerCompleteStop(fixture.Manager, &ticket) == OS_ECANCELLED);
    for (index = 0; index < 2; index++) {
        DMARecoveryGroup_t* group = fixture.Domains[index].Context->Binding->Group;

        assert(group->Access.ManagerClosed);
        assert(group->Access.State == (confirmed ? DMARecoveryStopConfirmed : DMARecoveryBlocked));
        __CheckMixedSID(&fixture.Domains[index], OS_EEXISTS);
    }
    // Manager loss prevents new driver cleanup admission, even if a previous
    // pass recorded stop. Do not fabricate a manager or reset this gate.
    g_current = driver;
    assert(ScResourceRelease(mappings[backend].Handle) == OS_ECANCELLED);
    assert(SHMDetach(&buffer) == OS_EOK);
    __Drain();
    assert(mapping->AddressMapping != NULL && mapping->Access.Buffer != NULL);
    assert(__MixedAccess(&fixture.Domains[backend], mappings[backend].InlineSegment.Address, false, &after) == OS_EOK);
    assert(after == physical && __FindMixedMemory(physical, __MIXED_PAGE_SIZE) != NULL);
    assert(DMATranslatedDomainDestroy(&fixture.Domains[backend].Domain) == OS_EBUSY);
}

// The fault worker cases (slice 4B.4). The production worker reaches the
// units through the real shared boot unit list (DMAIOMMUBootUnitsPoll).
// __AddWorkerUnits adds the SMMUv3 unit of the fixture as index 0 and the
// MMU-500 unit as index 1 and starts both, so the list polls them through
// their native entries and those records come from the real backends. Every
// other index has no unit. The runner wraps DMAIOMMUBootUnitsPoll, so the
// test sees every poll the worker makes. A case can queue prepared answers
// for an index. The wrap returns them before the list is asked, for the
// cases that the register models cannot produce: many full buffers in a row,
// records written together with a failure, a fault kind that
// DMAManagerReportFault refuses, and statuses the worker does not expect.
#define __WORKER_ANSWERS 8U
#define __WORKER_LINES   16U

// One prepared answer of the poll wrap.
typedef struct __WorkerAnswer {
    oserr_t         Status;
    uint32_t        Count;
    DMAIOMMUFault_t Faults[DMA_IOMMU_FAULT_BATCH];
} __WorkerAnswer_t;

static unsigned int     g_workerPolls[DMA_IOMMU_MAX_UNITS];
static __WorkerAnswer_t g_workerAnswers[DMA_IOMMU_MAX_UNITS][__WORKER_ANSWERS];
static unsigned int     g_workerAnswerCount[DMA_IOMMU_MAX_UNITS];
static unsigned int     g_workerAnswerNext[DMA_IOMMU_MAX_UNITS];

oserr_t __real_DMAIOMMUBootUnitsPoll(uint32_t, struct DMAIOMMUUnit**, struct DMAIOMMUFault*, uint32_t, uint32_t*);

oserr_t
__wrap_DMAIOMMUBootUnitsPoll(
    _In_  uint32_t              index,
    _Out_ struct DMAIOMMUUnit** unitOut,
    _Out_ struct DMAIOMMUFault* faults,
    _In_  uint32_t              capacity,
    _Out_ uint32_t*             countOut)
{
    __WorkerAnswer_t* answer;
    unsigned int      backend;

    assert(index < DMA_IOMMU_MAX_UNITS);
    assert(unitOut != NULL && faults != NULL && countOut != NULL);
    assert(capacity == DMA_IOMMU_FAULT_BATCH);
    // The worker polls with no unit lock held.
    for (backend = 0; backend < __MixedBackendCount; backend++) {
        assert(g_mixedUnits[backend] == NULL || !g_mixedUnits[backend]->Lock.held);
    }
    g_workerPolls[index]++;

    if (g_workerAnswerNext[index] < g_workerAnswerCount[index]) {
        answer = &g_workerAnswers[index][g_workerAnswerNext[index]++];
        memcpy(faults, answer->Faults,
            (answer->Count < capacity ? answer->Count : capacity) * sizeof(*faults));
        *countOut = answer->Count;
        *unitOut = index < __MixedBackendCount ? g_mixedUnits[index] : NULL;
        return answer->Status;
    }

    return __real_DMAIOMMUBootUnitsPoll(index, unitOut, faults, capacity, countOut);
}

// The boot unit list calls of the two fixture units. The unit of the list is
// a pointer into g_workerBackends, which names the backend. A case that has
// not prepared a fixture has no backend unit, and its poll finds no unit.
static unsigned int g_workerBackends[__MixedBackendCount] = { __MixedV3, __Mixed500 };

static oserr_t
__StartWorkerUnit(
    _In_ void* unit)
{
    assert(unit == &g_workerBackends[__MixedV3] || unit == &g_workerBackends[__Mixed500]);
    return OS_EOK;
}

static oserr_t
__PollWorkerUnit(
    _In_  void*                 unit,
    _Out_ struct DMAIOMMUFault* faults,
    _In_  uint32_t              capacity,
    _Out_ uint32_t*             countOut)
{
    unsigned int backend = *(unsigned int*)unit;

    if (g_mixedUnits[backend] == NULL) {
        *countOut = 0;
        return OS_ENOENT;
    }
    return __PollMixedUnit(backend, faults, capacity, countOut);
}

static struct DMAIOMMUUnit*
__GetWorkerBackend(
    _In_ void* unit)
{
    return g_mixedUnits[*(unsigned int*)unit];
}

static const DMAIOMMUBootUnitOps_t g_workerOps = {
    .Start      = __StartWorkerUnit,
    .Poll       = __PollWorkerUnit,
    .GetBackend = __GetWorkerBackend
};

// Queues one prepared answer for index with count records of kind for
// hardwareID.
static void
__PrepareWorkerAnswer(
    _In_ uint32_t               index,
    _In_ oserr_t                status,
    _In_ uint32_t               count,
    _In_ enum DMAIOMMUFaultKind kind,
    _In_ uint32_t               hardwareID)
{
    __WorkerAnswer_t* answer;
    uint32_t          record;

    assert(g_workerAnswerCount[index] < __WORKER_ANSWERS);
    answer = &g_workerAnswers[index][g_workerAnswerCount[index]++];
    answer->Status = status;
    answer->Count = count;
    for (record = 0; record < DMA_IOMMU_FAULT_BATCH; record++) {
        answer->Faults[record] = (DMAIOMMUFault_t) { .Kind = kind, .HardwareID = hardwareID, .Code = 0x77 };
    }
}

// Every record the worker passes on goes through here. The count per kind
// shows which records reached DMAManagerReportFault.
oserr_t __real_DMAManagerReportFault(DMAManager_t*, DMAIOMMUUnit_t*, const DMAIOMMUFault_t*);
static unsigned int g_reportCalls;
static unsigned int g_reportKinds[DMAIOMMUFaultReportsLost + 1];

oserr_t
__wrap_DMAManagerReportFault(
    _In_ DMAManager_t*          manager,
    _In_ DMAIOMMUUnit_t*        unit,
    _In_ const DMAIOMMUFault_t* fault)
{
    g_reportCalls++;
    if ((unsigned int)fault->Kind <= DMAIOMMUFaultReportsLost) {
        g_reportKinds[fault->Kind]++;
    }
    return __real_DMAManagerReportFault(manager, unit, fault);
}

// The warnings of the worker. The runner routes WARNING to this function
// only in iommu-faults.c.
static char         g_workerWarnings[__WORKER_LINES][256];
static unsigned int g_workerWarningCount;

void
TestDmaWarning(
    _In_ const char* format,
    ...)
{
    va_list arguments;

    assert(g_workerWarningCount < __WORKER_LINES);
    va_start(arguments, format);
    vsnprintf(g_workerWarnings[g_workerWarningCount++], sizeof(g_workerWarnings[0]), format, arguments);
    va_end(arguments);
}

// Counts the error lines since the history was last cleared that contain text.
static unsigned int
__CountErrors(
    _In_ const char* text)
{
    const char*  line = g_boundErrorHistory;
    unsigned int count = 0;

    while ((line = strstr(line, text)) != NULL) {
        count++;
        line += strlen(text);
    }
    return count;
}

// Counts the error lines of the worker itself.
static unsigned int
__CountWorkerErrors(void)
{
    return __CountErrors("__PollUnit:") + __CountErrors("__HandleUnitFailure:") +
        __CountErrors("__ReportRecord:") + __CountErrors("__FaultWorker:") +
        __CountErrors("DMAIOMMUFaultWorkerStart:");
}

// Checks that warning number line of the worker starts with prefix and
// contains the unit index and the count.
static void
__CheckWorkerWarning(
    _In_ unsigned int line,
    _In_ const char*  prefix,
    _In_ unsigned int index,
    _In_ uint64_t     count,
    _In_ const char*  countText)
{
    char unit[64];
    char counted[64];

    assert(line < g_workerWarningCount);
    snprintf(unit, sizeof(unit), "IOMMU unit %u (", index);
    snprintf(counted, sizeof(counted), ", %llu %s)", (unsigned long long)count, countText);
    assert(strncmp(g_workerWarnings[line], prefix, strlen(prefix)) == 0);
    assert(strstr(g_workerWarnings[line], unit) != NULL);
    assert(strstr(g_workerWarnings[line], counted) != NULL);
}

static void
__ResetWorkerTest(void)
{
    memset(g_workerPolls, 0, sizeof(g_workerPolls));
    memset(g_workerAnswers, 0, sizeof(g_workerAnswers));
    memset(g_workerAnswerCount, 0, sizeof(g_workerAnswerCount));
    memset(g_workerAnswerNext, 0, sizeof(g_workerAnswerNext));
    memset(g_reportKinds, 0, sizeof(g_reportKinds));
    g_reportCalls = 0;
    g_workerWarningCount = 0;
    g_boundErrorHistory[0] = '\0';
}

// Runs one worker round the way the iommu-faults thread does: a kernel
// thread without a security context, with no lock held.
static void
__WorkerRound(void)
{
    MSContextSecurity_t* current = g_current;
    unsigned int         backend;

    g_current = NULL;
    DMAIOMMUFaultWorkerRound();
    g_current = current;
    for (backend = 0; backend < __MixedBackendCount; backend++) {
        assert(g_mixedUnits[backend] == NULL || !g_mixedUnits[backend]->Lock.held);
    }
}

// Checks how often each index was polled. first and second are the counts
// of index 0 and 1, rest the count of every index without a unit.
static void
__CheckWorkerPolls(
    _In_ unsigned int first,
    _In_ unsigned int second,
    _In_ unsigned int rest)
{
    unsigned int index;

    assert(g_workerPolls[0] == first && g_workerPolls[1] == second);
    for (index = __MixedBackendCount; index < DMA_IOMMU_MAX_UNITS; index++) {
        assert(g_workerPolls[index] == rest);
    }
}

// Reads the handle references of the manager, to check that a round gives
// back the reference it takes.
static int
__ManagerReferences(
    _In_ uuid_t handle)
{
    struct ResourceHandle* record = __LookupGlobalSafe(handle);

    assert(record != NULL);
    return record->References;
}

// A device fault on a connected domain reaches DMAManagerReportFault through
// the worker, with real backend records. The domain counts it, only its
// attachment gets DMA_ATTACHMENT_DEVICE_FAULT and nothing is stopped. Every
// index is polled once per round, an index without a unit logs nothing, and
// the round gives back its manager reference.
static void
__TestWorkerDeviceFault(
    _In_ MSContextSecurity_t* service,
    _In_ MSContextSecurity_t* driver,
    _In_ unsigned int         backend)
{
    __MixedFixture_t          fixture;
    __MixedDomain_t*          entry;
    SHMHandle_t               buffer;
    struct OSDmaMappingResult mappings[__MIXED_DOMAINS];
    uint64_t                  physical[__MIXED_DOMAINS];
    unsigned int              index;
    int                       references;

    __PrepareMixedFixture(&fixture, service, driver, 4, true, false);
    entry = &fixture.Domains[backend];
    assert(SHMCreateDeviceBuffer(2 * __MIXED_PAGE_SIZE, __MIXED_PAGE_SIZE, 0, &buffer) == OS_EOK);
    __MapMixedFirstPage(&fixture, buffer.ID, mappings, physical);
    references = __ManagerReferences(fixture.ManagerHandle);

    __ResetWorkerTest();
    __InjectMixedTranslationFault(entry, mappings[backend].InlineSegment.Address);
    __WorkerRound();
    assert(g_reportCalls == 1 && g_reportKinds[DMAIOMMUFaultNoMapping] == 1);
    __CheckMixedFaultEvents(&fixture, backend);
    __CheckMixedNothingStopped(&fixture, mappings, physical);
    __CheckWorkerPolls(1, 1, 1);
    assert(g_workerWarningCount == 0 && __CountWorkerErrors() == 0);
    assert(__ManagerReferences(fixture.ManagerHandle) == references);

    // Nothing new: every index is polled again and nothing is reported.
    __WorkerRound();
    __CheckWorkerPolls(2, 2, 2);
    assert(g_reportCalls == 1 && g_workerWarningCount == 0 && __CountWorkerErrors() == 0);
    assert(__ManagerReferences(fixture.ManagerHandle) == references);

    for (index = 0; index < fixture.Count; index++) {
        assert(ScResourceRelease(mappings[index].Handle) == OS_EOK);
    }
    assert(SHMDetach(&buffer) == OS_EOK);
    __Drain();
    __FinishMixedFixture(&fixture);
}

// Records for a Stream ID that is connected to no address space, with real
// records from both backends: C_BAD_STREAMID on SMMUv3 and USF on the
// MMU-500. The worker never passes them on, even with a manager. It counts
// them for each unit and logs only at the counts 1, 2, 4 and 8. The SMMUv3
// unit gets one record in each of nine rounds, the MMU-500 one in rounds 3
// and 5, so a shared counter would log other lines.
static void
__TestWorkerNoRoute(
    _In_ MSContextSecurity_t* service,
    _In_ MSContextSecurity_t* driver,
    _In_ unsigned int         unused)
{
    __MixedFixture_t fixture;
    unsigned int     round;
    unsigned int     index;

    (void)unused;
    __PrepareMixedFixture(&fixture, service, driver, 2, false, false);
    __ResetWorkerTest();
    for (round = 1; round <= 9; round++) {
        SMMUv3ModelEvent(__MIXED_UNKNOWN_SID, SMMUV3_EVENT_C_BAD_STREAMID, 0);
        if (round == 3 || round == 5) {
            SMMU500ModelGlobalFault(SMMU500_GFSR_USF, __MIXED_UNKNOWN_SID, 0x1f0000, false);
        }
        __WorkerRound();
    }
    __CheckWorkerPolls(9, 9, 9);
    assert(g_reportCalls == 0 && __CountWorkerErrors() == 0);
    assert(g_workerWarningCount == 6);
    __CheckWorkerWarning(0, "__CountNoRoute:", __MixedV3, 1, "such records so far");
    __CheckWorkerWarning(1, "__CountNoRoute:", __MixedV3, 2, "such records so far");
    __CheckWorkerWarning(2, "__CountNoRoute:", __Mixed500, 1, "such records so far");
    __CheckWorkerWarning(3, "__CountNoRoute:", __MixedV3, 4, "such records so far");
    __CheckWorkerWarning(4, "__CountNoRoute:", __Mixed500, 2, "such records so far");
    __CheckWorkerWarning(5, "__CountNoRoute:", __MixedV3, 8, "such records so far");
    for (index = 0; index < 6; index++) {
        assert(strstr(g_workerWarnings[index], "hardware ID 99,") != NULL);
    }
    for (index = 0; index < fixture.Count; index++) {
        assert(!__FindTestAttachment(fixture.Manager, fixture.Domains[index].Attachment)->Event.Queued);
        assert(fixture.Domains[index].Domain->FaultCount == 0);
    }
    __FinishMixedFixture(&fixture);
}

// Before deviced creates its manager, device faults are counted in a second
// counter, logged at the counts 1, 2 and 4 and dropped. A NoRoute record
// still goes to the NoRoute counter. Once the manager is live, the next
// record reaches DMAManagerReportFault. After the manager closed, records are
// dropped again.
static void
__TestWorkerBeforeManager(
    _In_ MSContextSecurity_t* service,
    _In_ MSContextSecurity_t* driver,
    _In_ unsigned int         unused)
{
    DMAManager_t* manager;
    uuid_t        handle;
    unsigned int  round;
    int           references;

    (void)driver;
    (void)unused;
    __MixedStart();
    __ResetWorkerTest();
    for (round = 1; round <= 4; round++) {
        SMMUv3ModelEvent(7, SMMUV3_EVENT_F_TRANSLATION, 0x10000);
        if (round == 2) {
            SMMU500ModelGlobalFault(SMMU500_GFSR_USF, __MIXED_UNKNOWN_SID, 0x1f0000, false);
        }
        __WorkerRound();
    }
    assert(g_reportCalls == 0 && __CountWorkerErrors() == 0);
    assert(g_workerWarningCount == 4);
    __CheckWorkerWarning(0, "__DropRecord:", __MixedV3, 1, "dropped so far");
    __CheckWorkerWarning(1, "__DropRecord:", __MixedV3, 2, "dropped so far");
    __CheckWorkerWarning(2, "__CountNoRoute:", __Mixed500, 1, "such records so far");
    __CheckWorkerWarning(3, "__DropRecord:", __MixedV3, 4, "dropped so far");
    assert(strstr(g_workerWarnings[0], "hardware ID 7 ") != NULL);

    // The manager is live. The record is reported, finds no domain and is
    // not dropped.
    g_current = service;
    manager = __CreateManager(&handle);
    references = __ManagerReferences(handle);
    SMMUv3ModelEvent(7, SMMUV3_EVENT_F_TRANSLATION, 0x10000);
    __WorkerRound();
    assert(g_reportCalls == 1 && g_reportKinds[DMAIOMMUFaultNoMapping] == 1);
    assert(g_workerWarningCount == 4 && __CountWorkerErrors() == 0);
    assert(__ManagerReferences(handle) == references);

    // A closed manager gets no reports.
    assert(DestroyHandle(handle) == OS_EOK);
    DMAManagerRelease(&manager);
    __Drain();
    SMMUv3ModelEvent(7, SMMUV3_EVENT_F_TRANSLATION, 0x10000);
    __WorkerRound();
    assert(g_reportCalls == 1 && g_workerWarningCount == 4);
    __CheckWorkerPolls(6, 6, 6);
    __MixedFinish();
}

// A call that fills the buffer makes the worker poll the same unit again in
// the same round until a call returns fewer records. SMMUv3 queues real
// records: 32 give three calls (16, 16 and 0), 17 give two. An overflow of
// the queue yields the lost-reports record, which DMAManagerReportFault logs
// as an error. Prepared answers on the MMU-500 index show that the repeats
// have no limit, and that a refused record is logged by the worker.
static void
__TestWorkerFullBuffer(
    _In_ MSContextSecurity_t* service,
    _In_ MSContextSecurity_t* driver,
    _In_ unsigned int         unused)
{
    __MixedFixture_t fixture;
    uint32_t         queueSize;
    uint32_t         index;

    (void)unused;
    __PrepareMixedFixture(&fixture, service, driver, 2, false, false);
    queueSize = 1U << g_mixedV3->EventBits;
    assert(queueSize > 2 * DMA_IOMMU_FAULT_BATCH);
    __ResetWorkerTest();

    for (index = 0; index < 2 * DMA_IOMMU_FAULT_BATCH; index++) {
        SMMUv3ModelEvent(__MIXED_UNKNOWN_SID, SMMUV3_EVENT_F_TRANSLATION, 0x1f0000);
    }
    __WorkerRound();
    __CheckWorkerPolls(3, 1, 1);
    assert(g_reportCalls == 2 * DMA_IOMMU_FAULT_BATCH);

    for (index = 0; index < DMA_IOMMU_FAULT_BATCH + 1; index++) {
        SMMUv3ModelEvent(__MIXED_UNKNOWN_SID, SMMUV3_EVENT_F_TRANSLATION, 0x1f0000);
    }
    __WorkerRound();
    __CheckWorkerPolls(5, 2, 2);
    assert(g_reportCalls == 3 * DMA_IOMMU_FAULT_BATCH + 1);

    // One more event than the queue holds. The first call carries the
    // lost-reports record and 15 events. The rest come 16 at a time.
    g_reportCalls = 0;
    for (index = 0; index <= queueSize; index++) {
        SMMUv3ModelEvent(__MIXED_UNKNOWN_SID, SMMUV3_EVENT_F_TRANSLATION, 0x1f0000);
    }
    assert(g_smmuv3Model.DroppedEvents == 1);
    __WorkerRound();
    __CheckWorkerPolls(5 + 2 + (queueSize - (DMA_IOMMU_FAULT_BATCH - 1)) / DMA_IOMMU_FAULT_BATCH, 3, 3);
    assert(g_reportCalls == queueSize + 1 && g_reportKinds[DMAIOMMUFaultReportsLost] == 1);
    assert(__CountErrors("dropped an unknown number of fault reports") == 1);

    // Six full answers in a row and then a short one: seven calls in one round.
    g_reportCalls = 0;
    for (index = 0; index < 6; index++) {
        __PrepareWorkerAnswer(__Mixed500, OS_EOK, DMA_IOMMU_FAULT_BATCH, DMAIOMMUFaultNoMapping,
            __MIXED_UNKNOWN_SID);
    }
    __PrepareWorkerAnswer(__Mixed500, OS_EOK, 3, DMAIOMMUFaultNoMapping, __MIXED_UNKNOWN_SID);
    memset(g_workerPolls, 0, sizeof(g_workerPolls));
    __WorkerRound();
    __CheckWorkerPolls(1, 7, 1);
    assert(g_reportCalls == 6 * DMA_IOMMU_FAULT_BATCH + 3);

    // A record that DMAManagerReportFault refuses is logged by the worker.
    // Records it finds no domain for (OS_ENOENT) are not.
    g_boundErrorHistory[0] = '\0';
    __PrepareWorkerAnswer(__Mixed500, OS_EOK, 1, (enum DMAIOMMUFaultKind)77, __MIXED_UNKNOWN_SID);
    __WorkerRound();
    assert(__CountErrors("__ReportRecord: reporting a fault of kind 77 for hardware ID 99 on IOMMU unit 1") == 1);
    assert(__CountWorkerErrors() == 1 && g_workerWarningCount == 0);
    __FinishMixedFixture(&fixture);
}

// Checks the recovery groups after the unit of backend failed: every domain
// on that unit and its reset peer on the other unit are blocked and have a
// stop event queued. The domain on the other unit with its own reset group
// stays live.
static void
__CheckWorkerBlocked(
    _In_ __MixedFixture_t* fixture,
    _In_ unsigned int      backend)
{
    unsigned int healthy = 3 - backend;
    unsigned int index;

    for (index = 0; index < fixture->Count; index++) {
        __MixedDomain_t* entry = &fixture->Domains[index];
        bool             blocked = index != healthy;

        assert(entry->Context->Binding->Group->Access.State == (blocked ? DMARecoveryBlocked : DMARecoveryLive));
        assert(__FindTestAttachment(fixture->Manager, entry->Attachment)->Event.Queued == blocked);
        assert(DMABindingCheckOperation(entry->Context->Binding) == (blocked ? OS_ECANCELLED : OS_EOK));
    }
}

// The unit of backend reports a failure itself, as in __InjectMixedUnitFailure
// but without polling by hand. The worker logs it once, blocks the groups and
// never polls that unit again. The other unit and the empty indexes are still
// polled. Failed units are terminal, so this runs in a child.
static void
__TestWorkerUnitFailure(
    _In_ MSContextSecurity_t* service,
    _In_ MSContextSecurity_t* driver,
    _In_ unsigned int         backend)
{
    __MixedFixture_t          fixture;
    __MixedDomain_t*          entry;
    SHMHandle_t               buffer;
    struct OSDmaMappingResult mappings[__MIXED_DOMAINS];
    uint64_t                  physical[__MIXED_DOMAINS];
    SMMU500Space_t*           space;
    char                      line[96];

    __PrepareMixedFixture(&fixture, service, driver, 4, true, false);
    entry = &fixture.Domains[backend];
    assert(SHMCreateDeviceBuffer(2 * __MIXED_PAGE_SIZE, __MIXED_PAGE_SIZE, 0, &buffer) == OS_EOK);
    __MapMixedFirstPage(&fixture, buffer.ID, mappings, physical);
    if (backend == __MixedV3) {
        g_smmuv3Model.Registers[SMMUV3_GERROR / 4] = 1;
    } else {
        space = entry->Domain->AddressSpace->Translated.BackendSpace;
        SMMU500ModelContextFault(space->Bank, SMMU500_FSR_EF, entry->SID, 0, false);
    }

    __ResetWorkerTest();
    __WorkerRound();
    snprintf(line, sizeof(line), "__HandleUnitFailure: IOMMU unit %u (", backend);
    assert(__CountErrors(line) == 1 && __CountWorkerErrors() == 1);
    assert(__MixedCompletionUnreliable(backend));
    assert(DMAIOMMUUnitCheck(g_mixedUnits[backend]) == OS_ECANCELLED);
    __CheckWorkerBlocked(&fixture, backend);

    __WorkerRound();
    __WorkerRound();
    __CheckWorkerPolls(backend == __MixedV3 ? 1 : 3, backend == __Mixed500 ? 1 : 3, 3);
    assert(__CountErrors(line) == 1 && __CountWorkerErrors() == 1);
    assert(DMAIOMMUUnitCheck(g_mixedUnits[1 - backend]) == OS_EOK);
}

// Records that come with the failure are reported before the groups are
// blocked. The backend has already failed the unit in the generic layer, as
// a real Poll does, and the prepared answer carries one device fault of the
// SMMUv3 domain. The domain counts the fault, and then its group is blocked.
static void
__TestWorkerFailureRecords(
    _In_ MSContextSecurity_t* service,
    _In_ MSContextSecurity_t* driver,
    _In_ unsigned int         unused)
{
    __MixedFixture_t fixture;

    (void)unused;
    __PrepareMixedFixture(&fixture, service, driver, 4, true, false);
    DMAIOMMUUnitFail(g_mixedUnits[__MixedV3], OS_EDEVFAULT);
    __ResetWorkerTest();
    __PrepareWorkerAnswer(__MixedV3, OS_ECANCELLED, 1, DMAIOMMUFaultNoMapping, fixture.Domains[0].SID);
    __WorkerRound();
    assert(g_reportCalls == 1 && fixture.Domains[0].Domain->FaultCount == 1);
    assert(__CountErrors("__HandleUnitFailure: IOMMU unit 0 (") == 1 && __CountWorkerErrors() == 1);
    __CheckWorkerBlocked(&fixture, __MixedV3);
    __WorkerRound();
    __CheckWorkerPolls(1, 2, 2);
}

// A unit that fails before deviced has created its manager is logged once
// and never polled again. There is no group to block.
static void
__TestWorkerFailureWithoutManager(
    _In_ MSContextSecurity_t* service,
    _In_ MSContextSecurity_t* driver,
    _In_ unsigned int         unused)
{
    (void)service;
    (void)driver;
    (void)unused;
    __MixedStart();
    g_smmuv3Model.Registers[SMMUV3_GERROR / 4] = 1;
    __ResetWorkerTest();
    __WorkerRound();
    __WorkerRound();
    assert(__CountErrors("__HandleUnitFailure: IOMMU unit 0 (") == 1 && __CountWorkerErrors() == 1);
    assert(DMAIOMMUUnitCheck(g_mixedUnits[__MixedV3]) == OS_ECANCELLED);
    __CheckWorkerPolls(1, 2, 2);
}

// A status that the hook does not describe, or more records than the buffer
// holds, is logged once, and only that unit stops being polled. Index 1 is
// the MMU-500 unit, index 3 and 4 have no unit.
static void
__TestWorkerUnexpectedStatus(
    _In_ MSContextSecurity_t* service,
    _In_ MSContextSecurity_t* driver,
    _In_ unsigned int         unused)
{
    unsigned int index;

    (void)service;
    (void)driver;
    (void)unused;
    __MixedStart();
    __ResetWorkerTest();
    __PrepareWorkerAnswer(__Mixed500, OS_ETIMEOUT, 0, DMAIOMMUFaultNoMapping, 0);
    __PrepareWorkerAnswer(3, OS_EBUSY, 0, DMAIOMMUFaultNoMapping, 0);
    __PrepareWorkerAnswer(4, OS_EOK, DMA_IOMMU_FAULT_BATCH + 1, DMAIOMMUFaultNoMapping, 0);
    __WorkerRound();
    __WorkerRound();
    __WorkerRound();
    assert(__CountErrors("__PollUnit: polling IOMMU unit 1 returned") == 1);
    assert(__CountErrors("__PollUnit: polling IOMMU unit 3 returned") == 1);
    assert(__CountErrors("__PollUnit: polling IOMMU unit 4 returned") == 1);
    assert(__CountWorkerErrors() == 3 && g_reportCalls == 0 && g_workerWarningCount == 0);
    assert(g_workerPolls[0] == 3 && g_workerPolls[1] == 1 && g_workerPolls[3] == 1 && g_workerPolls[4] == 1);
    for (index = 5; index < DMA_IOMMU_MAX_UNITS; index++) {
        assert(g_workerPolls[index] == 3);
    }
    assert(g_workerPolls[2] == 3);
    assert(DMAIOMMUUnitCheck(g_mixedUnits[__Mixed500]) == OS_EOK);
}

// ThreadCreate, SchedulerSleep and the wall clock for the worker thread. The
// fake thread is not run at once. The case runs the captured entry, and the
// fourth sleep jumps back out of its endless loop. The iommu-start thread of
// the boot unit list is captured apart, see __AddWorkerUnits.
static unsigned int  g_threadCalls;
static oserr_t       g_threadResult;
static void          (*g_threadEntry)(void*);
static void          (*g_startThreadEntry)(void*);
static unsigned int  g_sleepCalls;
static const oserr_t g_sleepResults[3] = { OS_EINTERRUPTED, OS_EOK, OS_EINVALPARAMS };
static jmp_buf       g_sleepExit;

oserr_t
ThreadCreate(
    _In_  const char*  name,
    _In_  void         (*entry)(void*),
    _In_  void*        arguments,
    _In_  unsigned int flags,
    _In_  uuid_t       memorySpaceHandle,
    _In_  size_t       kernelMaxStackSize,
    _In_  size_t       userMaxStackSize,
    _Out_ uuid_t*      handle)
{
    assert(entry != NULL && arguments == NULL && handle != NULL);
    assert(flags == THREADING_KERNELMODE && memorySpaceHandle == UUID_INVALID);
    assert(kernelMaxStackSize == 0 && userMaxStackSize == 0);
    if (strcmp(name, "iommu-start") == 0) {
        assert(g_startThreadEntry == NULL);
        g_startThreadEntry = entry;
        *handle = 41;
        return OS_EOK;
    }
    assert(strcmp(name, "iommu-faults") == 0);
    g_threadCalls++;
    if (g_threadResult != OS_EOK) {
        return g_threadResult;
    }
    g_threadEntry = entry;
    *handle = 42;
    return OS_EOK;
}

void
SystemTimerGetWallClockTime(
    _In_ OSTimestamp_t* time)
{
    time->Seconds = 10;
    time->Nanoseconds = 950000000;
}

oserr_t
SchedulerSleep(
    _In_ OSTimestamp_t* deadline)
{
    // The deadline is the poll period after the wall-clock time.
    assert(deadline->Seconds == 11 && deadline->Nanoseconds == 50000000);
    if (g_sleepCalls == sizeof(g_sleepResults) / sizeof(g_sleepResults[0])) {
        longjmp(g_sleepExit, 1);
    }
    return g_sleepResults[g_sleepCalls++];
}

// The worker thread is created once, as iommu-faults. A failed create can be
// tried again. The thread runs a round after every sleep, also when it was
// woken early, and logs a failed sleep.
static void
__TestWorkerThread(
    _In_ MSContextSecurity_t* service,
    _In_ MSContextSecurity_t* driver,
    _In_ unsigned int         unused)
{
    (void)service;
    (void)driver;
    (void)unused;
    __ResetWorkerTest();
    g_threadResult = OS_EOOM;
    assert(DMAIOMMUFaultWorkerStart() == OS_EOOM && g_threadCalls == 1);
    assert(__CountErrors("DMAIOMMUFaultWorkerStart: creating the iommu-faults thread failed") == 1);
    g_threadResult = OS_EOK;
    assert(DMAIOMMUFaultWorkerStart() == OS_EOK && g_threadCalls == 2 && g_threadEntry != NULL);
    assert(DMAIOMMUFaultWorkerStart() == OS_EBUSY && g_threadCalls == 2);
    assert(__CountErrors("DMAIOMMUFaultWorkerStart: the IOMMU fault worker is already running") == 1);

    if (setjmp(g_sleepExit) == 0) {
        g_threadEntry(NULL);
        assert(!"the worker thread returned");
    }
    assert(g_sleepCalls == 3);
    __CheckWorkerPolls(3, 3, 3);
    assert(__CountErrors("__FaultWorker: sleeping between two rounds failed") == 1);
    assert(__CountWorkerErrors() == 3);
}

// The shared start state of the boot unit list. Unit start is never waited
// for in this test, so both calls only have to succeed.
oserr_t
DMAIOMMUStartBegin(void)
{
    return OS_EOK;
}

oserr_t
DMAIOMMUStartFinish(void)
{
    return OS_EOK;
}

// Adds the two fixture units to the boot unit list and starts them, once for
// the whole process. The start thread ends by starting the fault worker. Its
// thread is refused here, so every worker case begins with no worker, as
// __TestWorkerThread needs.
static void
__AddWorkerUnits(void)
{
    uint32_t index;

    for (unsigned int backend = 0; backend < __MixedBackendCount; backend++) {
        assert(DMAIOMMUBootUnitsAdd(&g_workerOps, &g_workerBackends[backend], &index) == OS_EOK);
        assert(index == backend);
    }
    DMAIOMMUBootUnitsStart();
    assert(g_startThreadEntry != NULL);
    g_threadResult = OS_EOOM;
    g_startThreadEntry(NULL);
    assert(g_threadCalls == 1);
    assert(__CountErrors("__StartUnits: starting the IOMMU fault worker failed") == 1);
    g_threadCalls = 0;
    g_threadResult = OS_EOK;
    g_threadEntry = NULL;
}

typedef void (*__WorkerCase_t)(MSContextSecurity_t*, MSContextSecurity_t*, unsigned int);

// Each worker case runs in its own child. The worker keeps its unit states
// and counters for the life of the process, and a failed unit stays failed.
static bool
__RunWorkerCase(
    _In_ unsigned int         number,
    _In_ __WorkerCase_t       testCase,
    _In_ MSContextSecurity_t* service,
    _In_ MSContextSecurity_t* driver,
    _In_ unsigned int         backend)
{
    int   status;
    pid_t child = fork();

    assert(child >= 0);
    if (child == 0) {
        testCase(service, driver, backend);
        _exit(0);
    }
    assert(waitpid(child, &status, 0) == child);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "Mixed SMMU child %u failed (wait status %d)\n", number, status);
        return false;
    }
    return true;
}

// Runs every fault worker case. Returns false when one failed.
static bool
__TestFaultWorker(
    _In_ MSContextSecurity_t* service,
    _In_ MSContextSecurity_t* driver)
{
    unsigned int backend;

    __AddWorkerUnits();
    for (backend = 0; backend < __MixedBackendCount; backend++) {
        if (!__RunWorkerCase(100 + backend, __TestWorkerDeviceFault, service, driver, backend) ||
            !__RunWorkerCase(102 + backend, __TestWorkerUnitFailure, service, driver, backend)) {
            return false;
        }
    }
    return __RunWorkerCase(104, __TestWorkerNoRoute, service, driver, 0) &&
        __RunWorkerCase(105, __TestWorkerBeforeManager, service, driver, 0) &&
        __RunWorkerCase(106, __TestWorkerFullBuffer, service, driver, 0) &&
        __RunWorkerCase(107, __TestWorkerFailureRecords, service, driver, 0) &&
        __RunWorkerCase(108, __TestWorkerFailureWithoutManager, service, driver, 0) &&
        __RunWorkerCase(109, __TestWorkerUnexpectedStatus, service, driver, 0) &&
        __RunWorkerCase(110, __TestWorkerThread, service, driver, 0);
}

int
main(void)
{
    MSContextSecurity_t service;
    MSContextSecurity_t driver;

    assert(InitializeHandles() == OS_EOK);
    assert(HandleSetsInitialize() == OS_EOK);
    __NewGroup(&service);
    __NewGroup(&driver);
    __TestSharedBuffer(&service, &driver, DMAToDevice);
    __TestSharedBuffer(&service, &driver, DMAFromDevice);
    __TestSharedBuffer(&service, &driver, DMABidirectional);
    __TestEqualAddresses(&service, &driver);
    for (unsigned int backend = 0; backend < __MixedBackendCount; backend++) {
        __TestDelayedMapping(&service, &driver, backend);
        __TestDelayedDisconnect(&service, &driver, backend);
        __TestMixedBounce(&service, &driver, backend);
        __TestMixedDeviceFault(&service, &driver, backend);
    }
    for (unsigned int scenario = 0; scenario < 8; scenario++) {
        int status;
        pid_t child = fork();

        assert(child >= 0);
        if (child == 0) {
            if (scenario < 4) {
                __TestMixedUnitFailure(&service, &driver, scenario % 2,
                    scenario >= 2 ? __MixedHardwareFailure : __MixedGenericFailure);
            }
            else __TestMixedManagerLoss(&service, &driver, scenario % 2, scenario >= 6);
            _exit(0);
        }
        assert(waitpid(child, &status, 0) == child);
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            // Keep the child's actual status. A parent assertion would turn
            // sanitizer crashes into apparent mutation-test successes.
            fprintf(stderr, "Mixed SMMU child %u failed (wait status %d)\n", scenario, status);
            return EXIT_FAILURE;
        }
    }
    if (!__TestFaultWorker(&service, &driver)) {
        return EXIT_FAILURE;
    }
    g_current = NULL;
    DestroyHandleGrantsTable(service.HandleTable);
    DestroyHandleGrantsTable(driver.HandleTable);
    ReleaseGlobalHandle(service.GlobalHandleID);
    ReleaseGlobalHandle(driver.GlobalHandleID);
    __Drain();
    assert(g_handles.element_count == 0 && g_allocations == 0);
    puts("Mixed SMMU: buffers, permissions, reservations, delayed cleanup, faults, manager loss and fault worker passed");
    return 0;
}
