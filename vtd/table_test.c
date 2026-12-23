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
 * VT-d backend tests: the second-level table format, domain IDs, and
 * mappings checked through the model's translate call before and after each
 * step. Expected entry values are written out as numbers, not taken from the
 * backend's registers.h.
 */

#include "model.h"
#include <string.h>

// A time step that uses up the 100 ms budget in ten timer reads.
#define __SLOW_STEP 10000000ULL

// Requester of the mapping tests, 00:03.0.
#define __REQUESTER VTD_MODEL_REQUESTER(0, 3, 0)

static void
__Lock(VTDUnit_t* unit)
{
    DMAIOMMUUnitLock(VTDUnitGetBackend(unit));
}

static void
__Unlock(VTDUnit_t* unit)
{
    DMAIOMMUUnitUnlock(VTDUnitGetBackend(unit));
}

// The format of a 3 or 4 level unit: table entries, leaves for each
// direction and both page kinds, and the page table configuration.
static void
__FormatEncodings(unsigned int options)
{
    const enum DMAIOMMUPageKind      kinds[] = { DMAIOMMUPageRam, DMAIOMMUPageDeviceRegister };
    const DMAIOMMUPageTableFormat_t* format;
    VTDUnit_t*                       unit;
    uint32_t                         levels = (options & VTD_MODEL_39BIT) != 0 ? 3U : 4U;

    unit = VTDModelStartWith(options);
    format = unit->Tables.Format;
    assert(format->Levels == levels && unit->TableLevels == levels);
    assert(unit->Tables.AddressLimit == (levels == 3U ? 0x7FFFFFFFFFULL : 0xFFFFFFFFFFFFULL));
    assert(unit->Tables.AddressLimit == unit->AddressLimit && unit->Tables.PhysicalLimit == unit->PhysicalLimit);
    assert(unit->Tables.Memory == &unit->Base.Memory && unit->Tables.Context == &unit->Base);
    assert(unit->Tables.Barrier != NULL && unit->Tables.Fail != NULL);
    assert((unit->Tables.Flush == NULL) == ((options & VTD_MODEL_COHERENT) != 0));

    // A table entry allows reads and writes at every level above the leaf.
    for (unsigned int level = 0; level + 1U < levels; level++) {
        assert(format->EncodeTable(0x12345000ULL, level) == 0x12345003ULL);
        assert(format->IsTable(0x12345003ULL, level));
    }
    assert(!format->IsTable(0x12345001ULL, 0) && !format->IsTable(0x12345002ULL, 0));
    assert(!format->IsTable(0x12345083ULL, 0) && !format->IsTable(0, 0));
    assert(format->GetAddress(0x000FFFFFFFFFF003ULL) == 0x000FFFFFFFFFF000ULL);
    assert(format->GetAddress(0x0010000012345003ULL) == 0x12345000ULL);

    // Leaves: read only, write only, or both. The page kind changes nothing.
    for (size_t i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
        assert(format->EncodeLeaf(0xABC000ULL, DMAToDevice, kinds[i]) == 0xABC001ULL);
        assert(format->EncodeLeaf(0xABC000ULL, DMAFromDevice, kinds[i]) == 0xABC002ULL);
        assert(format->EncodeLeaf(0xABC000ULL, DMABidirectional, kinds[i]) == 0xABC003ULL);
        assert(format->EncodeLeaf(0xFFFFFFFFF000ULL, DMABidirectional, kinds[i]) == 0xFFFFFFFFF003ULL);
    }
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// Domain IDs on a unit with 16 of them: ID 0 is never given out, the 16th
// space is refused, and a freed ID is used again.
static void
__DomainIDs(void)
{
    VTDDescription_t description;
    VTDSpace_t*      spaces[15] = { 0 };
    VTDSpace_t*      space = NULL;
    VTDUnit_t*       unit = NULL;

    VTDModelBegin(false);
    VTDModelSet64(0x08, VTDModelGet64(0x08) & ~7ULL);
    description = VTDModelDescription();
    assert(VTDUnitCreate(&description, &unit) == OS_EOK);
    assert(unit->DomainCount == 16 && unit->DomainIDs[0] == 1ULL);

    // A unit that is not started takes no space.
    __Lock(unit);
    assert(VTDSpaceCreate(unit, (void**)&space) == OS_EBUSY && space == NULL);
    __Unlock(unit);
    assert(VTDUnitStart(unit) == OS_EOK);

    __Lock(unit);
    for (uint32_t i = 0; i < 15; i++) {
        spaces[i] = VTDModelSpace(unit);
        assert(spaces[i]->DomainID == i + 1U);
    }
    assert(VTDSpaceCreate(unit, (void**)&space) == OS_ENOTSUPPORTED && space == NULL);
    assert(unit->DomainIDs[0] == 0xFFFFULL);

    VTDSpaceDestroy(unit, spaces[4]);
    assert(unit->DomainIDs[0] == 0xFFDFULL);
    spaces[4] = VTDModelSpace(unit);
    assert(spaces[4]->DomainID == 5);

    for (uint32_t i = 0; i < 15; i++) {
        VTDSpaceDestroy(unit, spaces[i]);
    }
    assert(unit->DomainIDs[0] == 1ULL && VTDModelPoolPagesInUse(unit) == 3U);
    __Unlock(unit);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// Checks one access of a page that the mapping of the test maps to
// physicalPage with the permissions of direction.
static void
__ExpectMapped(uint64_t deviceAddress, uint64_t physicalPage, enum DMADirection direction)
{
    uint64_t physical;

    assert(VTDModelTranslate(__REQUESTER, deviceAddress, VTDModelRead, &physical) ==
           (direction == DMAFromDevice ? VTD_MODEL_READ_REFUSED : VTD_MODEL_TRANSLATED));
    if (direction != DMAFromDevice) {
        assert(physical == physicalPage + (deviceAddress & 0xFFFU));
    }
    assert(VTDModelTranslate(__REQUESTER, deviceAddress, VTDModelWrite, &physical) ==
           (direction == DMAToDevice ? VTD_MODEL_WRITE_REFUSED : VTD_MODEL_TRANSLATED));
    if (direction != DMAToDevice) {
        assert(physical == physicalPage + (deviceAddress & 0xFFFU));
    }
}

static void
__ExpectUnmapped(uint64_t deviceAddress)
{
    uint64_t physical;

    assert(VTDModelTranslate(__REQUESTER, deviceAddress, VTDModelRead, &physical) == VTD_MODEL_READ_REFUSED);
    assert(VTDModelTranslate(__REQUESTER, deviceAddress, VTDModelWrite, &physical) == VTD_MODEL_WRITE_REFUSED);
}

// A two page mapping in one direction, checked through the model before
// install, after install and after remove. The accesses before install and
// after install fill the model's IOTLB, so install and remove must each
// invalidate the domain or the model gives an old answer. The space of the
// mapping gets domain 2, behind an empty space, so an invalidation of the
// wrong domain shows. A full teardown leaves the three pages of the unit and
// the context table of bus 0.
static void
__Mappings(enum DMADirection direction, unsigned int options)
{
    const uint32_t   requester = __REQUESTER;
    VTDConnection_t* connection;
    VTDMapping_t*    mapping;
    VTDSpace_t*      empty;
    VTDSpace_t*      space;
    VTDUnit_t*       unit;
    uint32_t         invalidations;

    unit = VTDModelStartWith(options);
    __Lock(unit);
    empty = VTDModelSpace(unit);
    space = VTDModelSpace(unit);
    assert(space->DomainID == 2);
    connection = VTDModelConnect(space, &requester, 1);

    __ExpectUnmapped(0x3010);
    __ExpectUnmapped(0x4010);

    invalidations = g_vtdModel.Caches.IOTLBDomain;
    mapping = VTDModelMap(space, 0x3000, 0x12345000, 2U * 4096U, direction);
    assert(g_vtdModel.Caches.IOTLBDomain == invalidations + 1U);
    assert(g_vtdModel.Caches.LastIOTLB == (0xE2ULL | ((uint64_t)space->DomainID << 16)));
    __ExpectMapped(0x3010, 0x12345000, direction);
    __ExpectMapped(0x4FF8, 0x12346000, direction);
    __ExpectUnmapped(0x5000);

    VTDModelUnmap(space, mapping);
    assert(g_vtdModel.Caches.IOTLBDomain == invalidations + 2U);
    __ExpectUnmapped(0x3010);
    __ExpectUnmapped(0x4FF8);

    VTDModelDisconnect(space, connection);
    VTDSpaceDestroy(unit, space);
    VTDSpaceDestroy(unit, empty);
    assert(VTDModelPoolPagesInUse(unit) == 4U);
    assert((g_cacheFlushes == 0) == ((options & VTD_MODEL_COHERENT) != 0));
    __Unlock(unit);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// A mapping whose device address equals its physical address, as the domain call
// makes for memory that firmware keeps in use (F4 of docs/iommu-patch-5e.md).
// One lies below 1 MiB and one crosses a 2 MiB border, so it needs two leaf
// tables. A buffer next to it keeps its own address.
static void
__OneToOneMappings(unsigned int options)
{
    const uint32_t   requester = __REQUESTER;
    VTDConnection_t* connection;
    VTDMapping_t*    low;
    VTDMapping_t*    crossing;
    VTDMapping_t*    buffer;
    VTDSpace_t*      space;
    VTDUnit_t*       unit;

    unit = VTDModelStartWith(options);
    __Lock(unit);
    space = VTDModelSpace(unit);
    connection = VTDModelConnect(space, &requester, 1);

    low = VTDModelMap(space, 0xE0000, 0xE0000, 4U * 4096U, DMABidirectional);
    crossing = VTDModelMap(space, 0x7BFFF000, 0x7BFFF000, 2U * 4096U, DMABidirectional);
    buffer = VTDModelMap(space, 0x7C001000, 0x12345000, 4096, DMABidirectional);
    __ExpectUnmapped(0xDFFF8);
    __ExpectMapped(0xE0010, 0xE0000, DMABidirectional);
    __ExpectMapped(0xE3FF8, 0xE3000, DMABidirectional);
    __ExpectUnmapped(0xE4000);
    __ExpectUnmapped(0x7BFFEFF8);
    __ExpectMapped(0x7BFFF010, 0x7BFFF000, DMABidirectional);
    __ExpectMapped(0x7C000FF8, 0x7C000000, DMABidirectional);
    __ExpectMapped(0x7C001010, 0x12345000, DMABidirectional);

    VTDModelUnmap(space, crossing);
    __ExpectUnmapped(0x7BFFF010);
    __ExpectUnmapped(0x7C000FF8);
    __ExpectMapped(0xE0010, 0xE0000, DMABidirectional);
    __ExpectMapped(0x7C001010, 0x12345000, DMABidirectional);

    VTDModelUnmap(space, buffer);
    VTDModelUnmap(space, low);
    VTDModelDisconnect(space, connection);
    VTDSpaceDestroy(unit, space);
    __Unlock(unit);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// The highest page below the address limit can be mapped, and an address
// above the width of the context entry gets reason 4. The context entry
// carries the width of the unit's tables.
static void
__AddressWidths(unsigned int options)
{
    const uint32_t   requester = __REQUESTER;
    uint64_t         limit = (options & VTD_MODEL_39BIT) != 0 ? 0x7FFFFFFFFFULL : 0xFFFFFFFFFFFFULL;
    uint64_t         width = (options & VTD_MODEL_39BIT) != 0 ? 1U : 2U;
    SHMSG_t          extent = { .Address = 0x7000000, .Length = 4096 };
    DMAIOMMUMappingConfig_t config = { .DeviceAddress = limit + 1U, .Length = 4096,
        .Direction = DMABidirectional, .Extents = &extent, .ExtentCount = 1 };
    VTDConnection_t* connection;
    VTDMapping_t*    mapping;
    VTDMapping_t*    refused = NULL;
    VTDSpace_t*      space;
    VTDUnit_t*       unit;
    const uint64_t*  entry;
    uint64_t         physical;

    unit = VTDModelStartWith(options);
    __Lock(unit);
    space = VTDModelSpace(unit);
    connection = VTDModelConnect(space, &requester, 1);
    entry = VTDTestTableView(unit->ContextTables[0].Block.PhysicalAddress + (requester & 0xFFU) * 16U, 16);
    assert(entry[1] == (width | ((uint64_t)space->DomainID << 8)));

    mapping = VTDModelMap(space, limit & ~0xFFFULL, 0x7000000, 4096, DMABidirectional);
    assert(VTDModelTranslate(requester, limit - 7U, VTDModelWrite, &physical) == VTD_MODEL_TRANSLATED);
    assert(physical == 0x7000FF8ULL);
    assert(VTDModelTranslate(requester, limit + 1U, VTDModelRead, &physical) == VTD_MODEL_ADDRESS_TOO_HIGH);
    assert(VTDMappingPrepare(space, &config, (void**)&refused) == OS_EINVALPARAMS && refused == NULL);

    VTDModelUnmap(space, mapping);
    VTDModelDisconnect(space, connection);
    VTDSpaceDestroy(unit, space);
    __Unlock(unit);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// A unit in caching mode keeps "not present" answers. Without caching mode
// the model caches nothing for an access that is refused.
static void
__CachingModeMisses(unsigned int options)
{
    const uint32_t   requester = __REQUESTER;
    VTDConnection_t* connection;
    VTDMapping_t*    mapping;
    VTDSpace_t*      space;
    VTDUnit_t*       unit;
    uint64_t         physical;
    uint32_t         hits;

    unit = VTDModelStartWith(options);
    __Lock(unit);
    space = VTDModelSpace(unit);
    connection = VTDModelConnect(space, &requester, 1);

    assert(VTDModelTranslate(requester, 0x3000, VTDModelRead, &physical) == VTD_MODEL_READ_REFUSED);
    hits = g_vtdModel.Caches.TranslationHits;
    assert(VTDModelTranslate(requester, 0x3000, VTDModelRead, &physical) == VTD_MODEL_READ_REFUSED);
    assert(g_vtdModel.Caches.TranslationHits == hits + ((options & VTD_MODEL_CACHING_MODE) != 0 ? 1U : 0U));

    // Install drops the cached miss with its invalidation of the domain.
    mapping = VTDModelMap(space, 0x3000, 0x12345000, 4096, DMAToDevice);
    assert(VTDModelTranslate(requester, 0x3000, VTDModelRead, &physical) == VTD_MODEL_TRANSLATED);

    VTDModelUnmap(space, mapping);
    VTDModelDisconnect(space, connection);
    VTDSpaceDestroy(unit, space);
    __Unlock(unit);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// Every step of install and remove that waits can stop on a timeout, and the
// next remove goes on where it stopped:
// 1. The wait of the install invalidation is held. Install stops with the
//    batch submitted, and remove waits for that batch before it clears a
//    leaf.
// 2. The unit reads nothing while remove runs. Remove stops after the leaves
//    are cleared, and the unit still answers from its IOTLB until the
//    invalidation runs. The retry does not submit the batch again.
// 3. The budget runs out while leaves are written. Remove clears the part
//    that was written.
static void
__InstallAndRemoveTimeouts(void)
{
    const uint32_t          requester = __REQUESTER;
    SHMSG_t                 extent = { .Address = 0x12345000, .Length = 2U * 4096U };
    DMAIOMMUMappingConfig_t config = { .DeviceAddress = 0x3000, .Length = 2U * 4096U,
        .Direction = DMABidirectional, .Extents = &extent, .ExtentCount = 1 };
    VTDConnection_t*        connection;
    VTDMapping_t*           mapping = NULL;
    VTDSpace_t*             space;
    VTDUnit_t*              unit;
    uint64_t                physical;
    uint32_t                tailWrites;

    unit = VTDModelStartWith(0);
    __Lock(unit);
    space = VTDModelSpace(unit);
    connection = VTDModelConnect(space, &requester, 1);

    // Case 1.
    assert(VTDMappingPrepare(space, &config, (void**)&mapping) == OS_EOK);
    g_vtdModel.Queue.HoldWaits = true;
    g_vtdModel.TimeStep = __SLOW_STEP;
    assert(VTDMappingInstall(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_ETIMEOUT);
    assert(mapping->Base.Phase == DMAIOMMUTableMappingInstalling);
    assert(mapping->Batch.State == VTDBatchSubmitted && mapping->Base.Table.InstalledBytes == config.Length);
    assert(VTDMappingRemove(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_ETIMEOUT);
    assert(mapping->Base.Phase == DMAIOMMUTableMappingWaitInstall);
    assert(mapping->Base.Table.InstalledBytes == config.Length);
    g_vtdModel.Queue.HoldWaits = false;
    g_vtdModel.TimeStep = 1000;
    assert(VTDMappingRemove(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(VTDModelTranslate(requester, 0x3000, VTDModelRead, &physical) == VTD_MODEL_READ_REFUSED);
    VTDMappingDestroy(space, mapping);
    mapping = NULL;

    // Case 2, with the translation cached before the remove.
    extent.Address = 0x22345000;
    assert(VTDMappingPrepare(space, &config, (void**)&mapping) == OS_EOK);
    assert(VTDMappingInstall(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(VTDModelTranslate(requester, 0x3000, VTDModelRead, &physical) == VTD_MODEL_TRANSLATED);
    g_vtdModel.Queue.HoldEntries = true;
    g_vtdModel.TimeStep = __SLOW_STEP;
    assert(VTDMappingRemove(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_ETIMEOUT);
    assert(mapping->Base.Phase == DMAIOMMUTableMappingInvalidate && mapping->Base.Table.InstalledBytes == 0);
    assert(VTDModelTranslate(requester, 0x3000, VTDModelRead, &physical) == VTD_MODEL_TRANSLATED);
    assert(physical == 0x22345000ULL);
    tailWrites = g_vtdModel.TailWrites;
    g_vtdModel.Queue.HoldEntries = false;
    g_vtdModel.TimeStep = 1000;
    assert(VTDMappingRemove(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(g_vtdModel.TailWrites == tailWrites);
    assert(VTDModelTranslate(requester, 0x3000, VTDModelRead, &physical) == VTD_MODEL_READ_REFUSED);
    VTDMappingDestroy(space, mapping);
    mapping = NULL;

    // Case 3, three pages with a clock that runs out between leaves.
    config.Length = 3U * 4096U;
    extent.Length = config.Length;
    assert(VTDMappingPrepare(space, &config, (void**)&mapping) == OS_EOK);
    g_vtdModel.TimeStep = 40000000ULL;
    assert(VTDMappingInstall(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_ETIMEOUT);
    assert(mapping->Base.Table.InstalledBytes != 0 && mapping->Base.Table.InstalledBytes < config.Length);
    g_vtdModel.TimeStep = 1000;
    assert(VTDMappingRemove(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(mapping->Base.Table.InstalledBytes == 0);
    assert(VTDModelTranslate(requester, 0x3000, VTDModelWrite, &physical) == VTD_MODEL_WRITE_REFUSED);
    VTDMappingDestroy(space, mapping);

    VTDModelDisconnect(space, connection);
    VTDSpaceDestroy(unit, space);
    __Unlock(unit);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// A failed allocation of the mapping record and a mapping the page table
// builder refuses leave nothing behind.
static void
__PrepareFailures(void)
{
    SHMSG_t                 extent = { .Address = 0x12345000, .Length = 4096 };
    DMAIOMMUMappingConfig_t config = { .DeviceAddress = 0x3000, .Length = 4096,
        .Direction = DMABidirectional, .Extents = &extent, .ExtentCount = 1 };
    VTDMapping_t*           mapping = NULL;
    VTDSpace_t*             space;
    VTDUnit_t*              unit;
    size_t                  heap;
    size_t                  pages;

    unit = VTDModelStartWith(0);
    __Lock(unit);
    space = VTDModelSpace(unit);
    heap = g_heapCount;
    pages = VTDModelPoolPagesInUse(unit);

    g_failHeapAfter = 0;
    assert(VTDMappingPrepare(space, &config, (void**)&mapping) == OS_EOOM && mapping == NULL);
    g_failHeapAfter = -1;

    extent.Length = 2048;
    assert(VTDMappingPrepare(space, &config, (void**)&mapping) == OS_EINVALPARAMS && mapping == NULL);
    assert(g_heapCount == heap && VTDModelPoolPagesInUse(unit) == pages && space->Table.MappingCount == 0);

    VTDSpaceDestroy(unit, space);
    __Unlock(unit);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// A queue error found before the first leaf stops install at the Check call
// of the shared steps. No leaf is written and the unit fails, so its memory
// stays pinned.
static void
__PinnedQueueErrorStopsInstall(void)
{
    SHMSG_t                 extent = { .Address = 0x12345000, .Length = 4096 };
    DMAIOMMUMappingConfig_t config = { .DeviceAddress = 0x3000, .Length = 4096,
        .Direction = DMABidirectional, .Extents = &extent, .ExtentCount = 1 };
    VTDMapping_t*           mapping = NULL;
    VTDSpace_t*             space;
    VTDUnit_t*              unit;

    unit = VTDModelStartWith(0);
    __Lock(unit);
    space = VTDModelSpace(unit);
    assert(VTDMappingPrepare(space, &config, (void**)&mapping) == OS_EOK);
    g_vtdModel.Registers[VTD_FAULT_STATUS / 4] |= VTD_FAULT_STATUS_QUEUE_ERROR;
    assert(VTDMappingInstall(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_ECANCELLED);
    assert(mapping->Base.Phase == DMAIOMMUTableMappingInstalling && mapping->Base.Table.InstalledBytes == 0);
    assert(DMAIOMMUUnitBaseIsUnreliable(&unit->Base) && strstr(g_firstError, "queue error") != NULL);
    __Unlock(unit);
}

// A space that still holds a mapping is not freed, and the unit fails.
static void
__PinnedSpaceWithMapping(void)
{
    SHMSG_t                 extent = { .Address = 0x12345000, .Length = 4096 };
    DMAIOMMUMappingConfig_t config = { .DeviceAddress = 0x3000, .Length = 4096,
        .Direction = DMABidirectional, .Extents = &extent, .ExtentCount = 1 };
    VTDMapping_t*           mapping = NULL;
    VTDSpace_t*             space;
    VTDUnit_t*              unit;

    unit = VTDModelStartWith(0);
    __Lock(unit);
    space = VTDModelSpace(unit);
    assert(VTDMappingPrepare(space, &config, (void**)&mapping) == OS_EOK);
    VTDSpaceDestroy(unit, space);
    assert(DMAIOMMUUnitBaseIsUnreliable(&unit->Base) && strstr(g_firstError, "still in use") != NULL);
    assert(unit->DomainIDs[0] == 3ULL);
    __Unlock(unit);
}

void
VTDTableTests(void)
{
    const enum DMADirection directions[] = { DMAToDevice, DMAFromDevice, DMABidirectional };
    const unsigned int      options[] = {
        0, VTD_MODEL_COHERENT, VTD_MODEL_CACHING_MODE, VTD_MODEL_39BIT,
        VTD_MODEL_COHERENT | VTD_MODEL_CACHING_MODE | VTD_MODEL_39BIT
    };

    for (size_t i = 0; i < sizeof(options) / sizeof(options[0]); i++) {
        __FormatEncodings(options[i]);
        __AddressWidths(options[i]);
        __CachingModeMisses(options[i]);
        __OneToOneMappings(options[i]);
        for (size_t j = 0; j < sizeof(directions) / sizeof(directions[0]); j++) {
            __Mappings(directions[j], options[i]);
        }
    }
    __DomainIDs();
    __InstallAndRemoveTimeouts();
    __PrepareFailures();
    VTDModelPinned(__PinnedQueueErrorStopsInstall);
    VTDModelPinned(__PinnedSpaceWithMapping);
}
