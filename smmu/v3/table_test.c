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
 * Exact permissions, shared page paths, delayed walks and generic DMA lifetimes.
 */
#include "model.h"
#include "../../../kernel/memory/dma/space/private.h"
#include <string.h>

static void __Mappings(enum DMADirection direction)
{
    SMMUv3Unit_t* unit;
    SMMUv3Space_t* space = NULL;
    void* connection = NULL;
    SMMUv3Mapping_t* first = NULL;
    SMMUv3Mapping_t* second = NULL;
    uint32_t sid = 65;
    SHMSG_t extent = { .Address = 0x12345000, .Length = 4096 };
    DMAIOMMUMappingConfig_t a = { .DeviceAddress = 0x3000, .Length = 4096,
        .Direction = direction, .Extents = &extent, .ExtentCount = 1 };
    DMAIOMMUMappingConfig_t b = a;
    uint64_t physical;
    uint32_t producers;
    int tables;

    b.DeviceAddress = 0x4000;
    SMMUv3ModelBegin(false);
    unit = SMMUv3ModelStart();
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(SMMUv3SpaceCreate(unit, (void**)&space) == OS_EOK);
    assert(SMMUv3HardwareIDsPrepare(space, &sid, 1, &connection) == OS_EOK);
    assert(SMMUv3HardwareIDsConnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(SMMUv3MappingPrepare(space, &a, (void**)&first) == OS_EOK);
    assert(SMMUv3MappingPrepare(space, &b, (void**)&second) == OS_EOK);
    g_noHeap = true;
    // Install in reverse preparation order. Both must resolve shared paths now.
    assert(SMMUv3MappingInstall(space, second, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    tables = space->Table.Pages.count;
    assert(SMMUv3MappingInstall(space, first, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(space->Table.Pages.count == tables && tables == 3);
    assert(SMMUv3ModelAccess(sid, a.DeviceAddress + 17, false, &physical) ==
           (direction == DMAFromDevice ? OS_EDEVFAULT : OS_EOK));
    assert(SMMUv3ModelAccess(sid, a.DeviceAddress + 17, true, &physical) ==
           (direction == DMAToDevice ? OS_EDEVFAULT : OS_EOK));
    assert(physical == extent.Address + 17);
    // SYNC must wait for an older table walk even after clearing the leaf and
    // consuming its invalidation. The model keeps that cached translation live.
    g_smmuv3Model.HeldWalks = 1;
    g_smmuv3Model.TimeStep = 10000000;
    assert(SMMUv3MappingRemove(space, first, DMA_IOMMU_WAIT_MAX_NS) == OS_ETIMEOUT);
    assert(first->Base.Phase == DMAIOMMUTableMappingInvalidate && first->Base.Table.InstalledBytes == 0);
    assert(SMMUv3ModelAccess(sid, a.DeviceAddress, direction == DMAFromDevice, &physical) == OS_EOK);
    producers = g_smmuv3Model.ProducerWrites;
    g_smmuv3Model.HeldWalks = 0;
    g_smmuv3Model.TimeStep = 1000;
    assert(SMMUv3MappingRemove(space, first, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(g_smmuv3Model.ProducerWrites == producers);
    assert(SMMUv3ModelAccess(sid, a.DeviceAddress, false, &physical) == OS_EDEVFAULT);
    SMMUv3MappingDestroy(space, first);
    assert(space->Table.Pages.count == tables);
    assert(SMMUv3ModelAccess(sid, b.DeviceAddress, direction == DMAFromDevice, &physical) == OS_EOK);
    assert(SMMUv3MappingRemove(space, second, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    SMMUv3MappingDestroy(space, second);
    assert(SMMUv3HardwareIDsDisconnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    SMMUv3HardwareIDsDestroy(space, connection);
    SMMUv3SpaceDestroy(unit, space);
    g_noHeap = false;
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    assert(SMMUv3UnitDestroy(&unit) == OS_EOK);
    SMMUv3ModelEnd();
}

static void __PreparationAndPartialInstall(void)
{
    SMMUv3Unit_t* unit;
    SMMUv3Space_t* space = NULL;
    SMMUv3Mapping_t* mapping = NULL;
    SHMSG_t extent = { .Address = 0xFFFFFFF000ULL, .Length = 3 * 4096 };
    DMAIOMMUMappingConfig_t config = { .DeviceAddress = (1ULL << 39) - 4096,
        .Length = 3 * 4096, .Direction = DMABidirectional, .Extents = &extent, .ExtentCount = 1 };
    size_t freePages;
    int i;

    SMMUv3ModelBegin(true);
    unit = SMMUv3ModelStart();
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(SMMUv3SpaceCreate(unit, (void**)&space) == OS_EOK);
    freePages = MemoryStackFreeBlockCount(&unit->Base.Memory.FreePages);
    for (i = 0; i < 7; i++) {
        g_failHeapAfter = i;
        assert(SMMUv3MappingPrepare(space, &config, (void**)&mapping) == OS_EOOM);
        assert(mapping == NULL && space->Table.MappingCount == 0);
        assert(MemoryStackFreeBlockCount(&unit->Base.Memory.FreePages) == freePages);
    }
    g_failHeapAfter = -1;
    extent.Length--;
    assert(SMMUv3MappingPrepare(space, &config, (void**)&mapping) == OS_EINVALPARAMS);
    extent.Length++;
    assert(SMMUv3MappingPrepare(space, &config, (void**)&mapping) == OS_EOK);
    assert(mapping->Base.Table.SparePages.count == 6);
    g_smmuv3Model.TimeStep = 40000000;
    assert(SMMUv3MappingInstall(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_ETIMEOUT);
    assert(mapping->Base.Table.InstalledBytes != 0 && mapping->Base.Table.InstalledBytes < config.Length);
    g_smmuv3Model.TimeStep = 1000;
    g_noHeap = true;
    assert(SMMUv3MappingRemove(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    SMMUv3MappingDestroy(space, mapping);
    SMMUv3SpaceDestroy(unit, space);
    g_noHeap = false;
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    assert(SMMUv3UnitDestroy(&unit) == OS_EOK);
    SMMUv3ModelEnd();
}

static void __VMIDCapacity(void)
{
    SMMUv3Unit_t* unit;
    SMMUv3Space_t* spaces[256] = {0};
    unsigned int i;

    SMMUv3ModelBegin(false);
    unit = SMMUv3ModelStart();
    DMAIOMMUUnitLock(unit->Base.Backend);
    for (i = 0; i < 255; i++) {
        assert(SMMUv3SpaceCreate(unit, (void**)&spaces[i]) == OS_EOK);
        assert(spaces[i]->VMID == i + 1);
    }
    assert(SMMUv3SpaceCreate(unit, (void**)&spaces[255]) == OS_ENOTSUPPORTED);
    for (i = 0; i < 255; i++) SMMUv3SpaceDestroy(unit, spaces[i]);
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    assert(SMMUv3UnitDestroy(&unit) == OS_EOK);
    SMMUv3ModelEnd();
}

static void __GenericDMA(void)
{
    SMMUv3Unit_t* unit;
    struct DMAAddressSpace* space = NULL;
    struct DMAAddressMapping* mapping = NULL;
    DMAIOVAConfig_t addresses = { .Granularity = 4096, .Bounds = {0x1000, 0xFFFFF} };
    struct DMAMapRequirements requirements = { .AddressAlignment = 4096 };
    SHMSG_t extent = { .Address = 0x200000, .Length = 8192 };
    void* connection = NULL;
    uint32_t sid = 7;
    uint64_t physical;
    uint64_t iova;
    uint32_t count;
    const struct DMASegment* segments;

    SMMUv3ModelBegin(false);
    unit = SMMUv3ModelStart();
    assert(DMAAddressSpaceCreateTranslated(unit->Base.Backend, &addresses, &space) == OS_EOK);
    assert(SMMUv3UnitDestroy(&unit) == OS_EBUSY);
    assert(DMAIOMMUUnitBaseIsReady(&unit->Base));
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(SMMUv3HardwareIDsPrepare(space->Translated.BackendSpace, &sid, 1, &connection) == OS_EOK);
    assert(SMMUv3HardwareIDsConnect(space->Translated.BackendSpace, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    assert(DMAAddressMappingPrepare(space, &extent, 1, UINT64_MAX, DMABidirectional,
                                    &requirements, &mapping) == OS_EOK);
    assert(DMAAddressMappingInstall(mapping) == OS_EOK);
    segments = DMAAddressMappingSegments(mapping, &count);
    assert(count == 1 && segments != NULL);
    iova = segments[0].Address;
    assert(iova != extent.Address);
    assert(SMMUv3ModelAccess(sid, iova, false, &physical) == OS_EOK && physical == extent.Address);
    g_smmuv3Model.HoldSync = true;
    g_smmuv3Model.TimeStep = 10000000;
    assert(DMAAddressMappingRelease(&mapping) == OS_ETIMEOUT && mapping != NULL);
    g_smmuv3Model.HoldSync = false;
    g_smmuv3Model.TimeStep = 1000;
    assert(DMAAddressMappingRelease(&mapping) == OS_EOK && mapping == NULL);
    assert(SMMUv3ModelAccess(sid, iova, true, &physical) == OS_EDEVFAULT);
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(SMMUv3HardwareIDsDisconnect(space->Translated.BackendSpace, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    SMMUv3HardwareIDsDestroy(space->Translated.BackendSpace, connection);
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    assert(DMAAddressSpaceDestroy(&space) == OS_EOK && space == NULL);
    assert(SMMUv3UnitDestroy(&unit) == OS_EOK);
    SMMUv3ModelEnd();
}


// The stage 2 fields of the stream table entry of sid, read from the L2 page.
// Checks S2T0SZ, S2SL0 and S2PS, and that S2TTB is the root of the space,
// aligned to the root size of 4 KiB per joined page.
static void __CheckStreamEntry(SMMUv3Unit_t* unit, SMMUv3Space_t* space, uint32_t sid, uint32_t width,
                               uint32_t sl0, uint32_t ps, uint32_t rootPages)
{
    const uint64_t* entry = (const uint64_t*)SMMUv3ModelRecord(unit, sid >> 6)->Block.VirtualAddress + (sid % 64) * 8;
    uint32_t control = (uint32_t)(entry[2] >> 32) & 0x7FFFFU;

    assert((control & 63U) == 64U - width && ((control >> 6) & 3U) == sl0);
    assert(((control >> 14) & 3U) == 0 && ((control >> 16) & 7U) == ps);
    assert((entry[2] & (1ULL << 51)) != 0 && entry[3] == space->Table.Root.PhysicalAddress);
    assert(space->Table.Root.Length == rootPages * 4096U);
    assert(space->Table.Root.PhysicalAddress % (rootPages * 4096U) == 0);
}

// Every output size the unit can report. 40 and 42 bits must start the walk
// at level 1 with a root of 2 and 8 joined pages (S2SL0 1), as the
// architecture refuses a level 0 start there, and the model unit refuses it
// with C_BAD_STE. 44 bits and more start at level 0 (S2SL0 2). 52 bits run at
// 48. The last page below the limit is mapped and read: for 40 and 42 bits it
// is above 512 GiB, where the root index needs the extra bits.
static void __AddressGeometry(void)
{
    const uint32_t widths[] = {32, 36, 40, 42, 44, 48, 48};
    const uint32_t levels[] = {3, 3, 3, 3, 4, 4, 4};
    const uint32_t rootPageShifts[] = {0, 0, 1, 3, 0, 0, 0};
    const uint32_t sl0s[] = {1, 1, 1, 1, 2, 2, 2};
    SMMUv3Unit_t* unit;
    SMMUv3Space_t* space;
    SMMUv3Mapping_t* mapping;
    void* connection;
    uint32_t sid = 7;
    uint32_t encoding;
    SHMSG_t extent;
    DMAIOMMUMappingConfig_t config;
    uint64_t physical;
    uint64_t limit;

    for (encoding = 0; encoding < 7; encoding++) {
        SMMUv3ModelBegin(false);
        g_smmuv3Model.Registers[0x14 / 4] = 16 | encoding;
        if (encoding == 6) g_smmuv3Model.Registers[0] |= 1U << 18;
        // Also exercise a single-slot stream root and the minimum SID width.
        g_smmuv3Model.Registers[1] = (g_smmuv3Model.Registers[1] & ~63U) | 6U;
        unit = SMMUv3ModelStart();
        limit = (1ULL << widths[encoding]) - 1;
        assert(unit->Stage2.AddressLimit == limit && unit->AddressBits == widths[encoding]);
        assert(unit->Stage2.Format->Levels == levels[encoding]);
        assert(unit->Stage2.Format->RootPageShift == rootPageShifts[encoding]);
        assert(unit->VMIDCount == (encoding == 6 ? 65536U : 256U));
        space = NULL;
        mapping = NULL;
        connection = NULL;
        extent = (SHMSG_t){ .Address = limit & ~4095ULL, .Length = 4096 };
        config = (DMAIOMMUMappingConfig_t){ .DeviceAddress = limit & ~4095ULL,
            .Length = 4096, .Direction = DMABidirectional, .Extents = &extent, .ExtentCount = 1 };
        DMAIOMMUUnitLock(unit->Base.Backend);
        assert(SMMUv3SpaceCreate(unit, (void**)&space) == OS_EOK);
        assert(SMMUv3MappingPrepare(space, &config, (void**)&mapping) == OS_EOK);
        assert(SMMUv3MappingInstall(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
        assert(SMMUv3HardwareIDsPrepare(space, &sid, 1, &connection) == OS_EOK);
        assert(SMMUv3HardwareIDsConnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
        __CheckStreamEntry(unit, space, sid, widths[encoding], sl0s[encoding], encoding > 5 ? 5U : encoding,
                           1U << rootPageShifts[encoding]);
        assert(SMMUv3ModelAccess(sid, limit, true, &physical) == OS_EOK && physical == limit);
        assert(SMMUv3ModelAccess(sid, limit + 1, false, &physical) == OS_EDEVFAULT);
        assert(g_smmuv3Model.BadEntries == 0);
        assert(SMMUv3HardwareIDsDisconnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
        SMMUv3HardwareIDsDestroy(space, connection);
        assert(SMMUv3MappingRemove(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
        SMMUv3MappingDestroy(space, mapping);
        mapping = NULL;
        config.DeviceAddress = limit + 1;
        assert(SMMUv3MappingPrepare(space, &config, (void**)&mapping) == OS_EINVALPARAMS && mapping == NULL);
        config.DeviceAddress = 0;
        extent.Address = limit + 1;
        assert(SMMUv3MappingPrepare(space, &config, (void**)&mapping) == OS_EINVALPARAMS && mapping == NULL);
        SMMUv3SpaceDestroy(unit, space);
        DMAIOMMUUnitUnlock(unit->Base.Backend);
        assert(SMMUv3UnitDestroy(&unit) == OS_EOK);
        SMMUv3ModelEnd();
    }
}

// The descriptor the model cached for the page of address, after an access
// through it.
static uint64_t __CachedDescriptor(uint64_t address)
{
    unsigned int index;

    for (index = 0; index < SMMUV3_MODEL_CACHE_ENTRIES; index++) {
        if (g_smmuv3Model.Translations[index].Present && g_smmuv3Model.Translations[index].Address == (address & ~4095ULL)) {
            return g_smmuv3Model.Translations[index].Descriptor;
        }
    }
    assert(!"no cached translation");
    return 0;
}

// An interrupt doorbell page next to a RAM buffer in one space, through the
// generic mapping calls. The doorbell leaf is write-only Device-nGnRE memory
// (memory type 1), and the RAM leaf keeps write-back memory (memory type 15).
static void __DoorbellMapping(void)
{
    SMMUv3Unit_t* unit;
    struct DMAAddressSpace* space = NULL;
    struct DMAAddressMapping* doorbell = NULL;
    struct DMAAddressMapping* buffer = NULL;
    DMAIOVAConfig_t addresses = { .Granularity = 4096, .Bounds = {0x1000, 0xFFFFF} };
    SHMSG_t extent = { .Address = 0x200000, .Length = 4096 };
    void* connection = NULL;
    uint32_t sid = 7;
    uint64_t physical;
    uint64_t doorbellAddress;
    uint64_t bufferAddress;
    uint32_t count;

    SMMUv3ModelBegin(false);
    unit = SMMUv3ModelStart();
    assert(DMAAddressSpaceCreateTranslated(unit->Base.Backend, &addresses, &space) == OS_EOK);
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(SMMUv3HardwareIDsPrepare(space->Translated.BackendSpace, &sid, 1, &connection) == OS_EOK);
    assert(SMMUv3HardwareIDsConnect(space->Translated.BackendSpace, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    assert(DMAAddressMappingPrepareRegisterPage(space, 0x8090000, UINT64_MAX, DMAFromDevice, &doorbell) == OS_EOK);
    assert(DMAAddressMappingInstall(doorbell) == OS_EOK);
    assert(DMAAddressMappingPrepare(space, &extent, 1, UINT64_MAX, DMABidirectional, NULL, &buffer) == OS_EOK);
    assert(DMAAddressMappingInstall(buffer) == OS_EOK);
    doorbellAddress = DMAAddressMappingSegments(doorbell, &count)[0].Address;
    assert(count == 1 && doorbellAddress == 0x1000);
    bufferAddress = DMAAddressMappingSegments(buffer, &count)[0].Address;
    assert(count == 1 && bufferAddress == 0x2000);

    assert(SMMUv3ModelAccess(sid, doorbellAddress + 0x40, true, &physical) == OS_EOK && physical == 0x8090040);
    assert(SMMUv3ModelAccess(sid, doorbellAddress + 0x40, false, &physical) == OS_EDEVFAULT);
    assert(__CachedDescriptor(doorbellAddress) == 0x0040000008090687ULL);
    assert(SMMUv3ModelAccess(sid, bufferAddress, false, &physical) == OS_EOK && physical == extent.Address);
    assert(__CachedDescriptor(bufferAddress) == 0x00400000002006ffULL);

    assert(DMAAddressMappingRelease(&doorbell) == OS_EOK && doorbell == NULL);
    assert(SMMUv3ModelAccess(sid, doorbellAddress + 0x40, true, &physical) == OS_EDEVFAULT);
    assert(DMAAddressMappingRelease(&buffer) == OS_EOK && buffer == NULL);
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(SMMUv3HardwareIDsDisconnect(space->Translated.BackendSpace, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    SMMUv3HardwareIDsDestroy(space->Translated.BackendSpace, connection);
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    assert(DMAAddressSpaceDestroy(&space) == OS_EOK && space == NULL);
    assert(SMMUv3UnitDestroy(&unit) == OS_EOK);
    SMMUv3ModelEnd();
}

// A fixed mapping puts physical memory at the same device address, for memory
// that firmware keeps in use (F4 of docs/iommu-patch-5e.md). It goes through the
// generic mapping calls and lies below the addresses that buffers get. The leaf
// is readable and writable RAM.
static void __FixedMapping(void)
{
    SMMUv3Unit_t* unit;
    struct DMAAddressSpace* space = NULL;
    struct DMAAddressMapping* fixed = NULL;
    struct DMAAddressMapping* buffer = NULL;
    DMAIOVAConfig_t addresses = { .Granularity = 4096, .Bounds = {0x100000, 0x1FFFFF} };
    SHMSG_t extent = { .Address = 0x200000, .Length = 4096 };
    void* connection = NULL;
    uint32_t sid = 7;
    uint64_t physical;
    uint32_t count;

    SMMUv3ModelBegin(false);
    unit = SMMUv3ModelStart();
    assert(DMAAddressSpaceCreateTranslated(unit->Base.Backend, &addresses, &space) == OS_EOK);
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(SMMUv3HardwareIDsPrepare(space->Translated.BackendSpace, &sid, 1, &connection) == OS_EOK);
    assert(SMMUv3HardwareIDsConnect(space->Translated.BackendSpace, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    assert(DMAAddressMappingPrepareFixed(space, 0x80000, 2 * 4096, DMAIOMMUPageRam, &fixed) == OS_EOK);
    assert(DMAAddressMappingInstall(fixed) == OS_EOK);
    assert(DMAAddressMappingPrepare(space, &extent, 1, UINT64_MAX, DMABidirectional, NULL, &buffer) == OS_EOK);
    assert(DMAAddressMappingInstall(buffer) == OS_EOK);
    assert(DMAAddressMappingSegments(fixed, &count)[0].Address == 0x80000 && count == 1);
    assert(DMAAddressMappingSegments(buffer, &count)[0].Address == 0x100000 && count == 1);

    assert(SMMUv3ModelAccess(sid, 0x80010, false, &physical) == OS_EOK && physical == 0x80010);
    assert(SMMUv3ModelAccess(sid, 0x81FF8, true, &physical) == OS_EOK && physical == 0x81FF8);
    assert(__CachedDescriptor(0x80000) == 0x00400000000806ffULL);
    assert(SMMUv3ModelAccess(sid, 0x7FFF8, false, &physical) == OS_EDEVFAULT);
    assert(SMMUv3ModelAccess(sid, 0x82000, false, &physical) == OS_EDEVFAULT);
    assert(SMMUv3ModelAccess(sid, 0x100000, false, &physical) == OS_EOK && physical == extent.Address);

    assert(DMAAddressMappingRelease(&fixed) == OS_EOK && fixed == NULL);
    assert(SMMUv3ModelAccess(sid, 0x80010, false, &physical) == OS_EDEVFAULT);
    assert(DMAAddressMappingRelease(&buffer) == OS_EOK && buffer == NULL);
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(SMMUv3HardwareIDsDisconnect(space->Translated.BackendSpace, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    SMMUv3HardwareIDsDestroy(space->Translated.BackendSpace, connection);
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    assert(DMAAddressSpaceDestroy(&space) == OS_EOK && space == NULL);
    assert(SMMUv3UnitDestroy(&unit) == OS_EOK);
    SMMUv3ModelEnd();
}

// A global error raised before the first leaf stops install at the fault check
// of that leaf (the Check call of the shared mapping steps). No leaf is
// written and the mapping stays in Installing. The unit fails, so the scenario
// runs in a child process that keeps the pinned memory.
static void __GlobalErrorStopsInstall(void)
{
    SMMUv3Unit_t* unit;
    SMMUv3Space_t* space = NULL;
    SMMUv3Mapping_t* mapping = NULL;
    SHMSG_t extent = { .Address = 0x12345000, .Length = 4096 };
    DMAIOMMUMappingConfig_t config = { .DeviceAddress = 0x3000, .Length = 4096,
        .Direction = DMABidirectional, .Extents = &extent, .ExtentCount = 1 };

    SMMUv3ModelBegin(false);
    unit = SMMUv3ModelStart();
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(SMMUv3SpaceCreate(unit, (void**)&space) == OS_EOK);
    assert(SMMUv3MappingPrepare(space, &config, (void**)&mapping) == OS_EOK);
    g_smmuv3Model.Registers[0x60 / 4] = 1;
    assert(SMMUv3MappingInstall(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_ECANCELLED);
    assert(mapping->Base.Phase == DMAIOMMUTableMappingInstalling);
    assert(mapping->Base.Table.InstalledBytes == 0);
    assert(DMAIOMMUUnitBaseIsUnreliable(&unit->Base));
    DMAIOMMUUnitUnlock(unit->Base.Backend);
}

// Install times out after its invalidation batch was submitted, and the model
// holds the CMD_SYNC back. While it stays held, remove must wait for that batch
// (IsWaiting reports it) and stop in WaitInstall with every leaf still written.
static void __HeldInstallInvalidation(void)
{
    SMMUv3Unit_t* unit;
    SMMUv3Space_t* space = NULL;
    SMMUv3Mapping_t* mapping = NULL;
    SHMSG_t extent = { .Address = 0x12345000, .Length = 2 * 4096 };
    DMAIOMMUMappingConfig_t config = { .DeviceAddress = 0x3000, .Length = 2 * 4096,
        .Direction = DMABidirectional, .Extents = &extent, .ExtentCount = 1 };

    SMMUv3ModelBegin(false);
    unit = SMMUv3ModelStart();
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(SMMUv3SpaceCreate(unit, (void**)&space) == OS_EOK);
    assert(SMMUv3MappingPrepare(space, &config, (void**)&mapping) == OS_EOK);
    g_smmuv3Model.HoldSync = true;
    assert(SMMUv3MappingInstall(space, mapping, 1000000) == OS_ETIMEOUT);
    assert(mapping->Batch.State == SMMUv3BatchSubmitted);
    assert(mapping->Base.Table.InstalledBytes == config.Length);
    assert(SMMUv3MappingRemove(space, mapping, 1000000) == OS_ETIMEOUT);
    assert(mapping->Base.Phase == DMAIOMMUTableMappingWaitInstall);
    assert(mapping->Base.Table.InstalledBytes == config.Length);
    g_smmuv3Model.HoldSync = false;
    assert(SMMUv3MappingRemove(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(mapping->Base.Table.InstalledBytes == 0);
    SMMUv3MappingDestroy(space, mapping);
    SMMUv3SpaceDestroy(unit, space);
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    assert(SMMUv3UnitDestroy(&unit) == OS_EOK);
    SMMUv3ModelEnd();
}

void SMMUv3TableTests(void)
{
    __Mappings(DMAToDevice);
    __Mappings(DMAFromDevice);
    __Mappings(DMABidirectional);
    __PreparationAndPartialInstall();
    __VMIDCapacity();
    __AddressGeometry();
    __GenericDMA();
    __DoorbellMapping();
    __FixedMapping();
    SMMUv3ModelPinned(__GlobalErrorStopsInstall);
    __HeldInstallInvalidation();
}
