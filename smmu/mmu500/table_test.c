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
    SMMU500Unit_t* unit;
    SMMU500Space_t* space = NULL;
    void* connection = NULL;
    SMMU500Mapping_t* first = NULL;
    SMMU500Mapping_t* second = NULL;
    uint32_t sid = 65;
    SHMSG_t extent = { .Address = 0x12345000, .Length = 4096 };
    DMAIOMMUMappingConfig_t a = { .DeviceAddress = 0x3000, .Length = 4096,
        .Direction = direction, .Extents = &extent, .ExtentCount = 1 };
    DMAIOMMUMappingConfig_t b = a;
    uint64_t physical;
    uint32_t producers;
    int tables;

    b.DeviceAddress = 0x4000;
    SMMU500ModelBegin(false);
    unit = SMMU500ModelStart();
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(SMMU500SpaceCreate(unit, (void**)&space) == OS_EOK);
    assert(SMMU500HardwareIDsPrepare(space, &sid, 1, &connection) == OS_EOK);
    assert(SMMU500HardwareIDsConnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(SMMU500MappingPrepare(space, &a, (void**)&first) == OS_EOK);
    assert(SMMU500MappingPrepare(space, &b, (void**)&second) == OS_EOK);
    g_noHeap = true;
    // Install in reverse preparation order. Both must resolve shared paths now.
    assert(SMMU500MappingInstall(space, second, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    tables = space->Table.Pages.count;
    assert(SMMU500MappingInstall(space, first, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(space->Table.Pages.count == tables && tables == 3);
    assert(SMMU500ModelAccess(sid, a.DeviceAddress + 17, false, &physical) ==
           (direction == DMAFromDevice ? OS_EDEVFAULT : OS_EOK));
    assert(SMMU500ModelAccess(sid, a.DeviceAddress + 17, true, &physical) ==
           (direction == DMAToDevice ? OS_EDEVFAULT : OS_EOK));
    assert(physical == extent.Address + 17);
    // SYNC must wait for an older table walk even after clearing the leaf and
    // consuming its invalidation. The model keeps that cached translation live.
    g_smmu500Model.HeldWalks = 1;
    g_smmu500Model.TimeStep = 10000000;
    assert(SMMU500MappingRemove(space, first, DMA_IOMMU_WAIT_MAX_NS) == OS_ETIMEOUT);
    assert(first->Base.Phase == DMAIOMMUTableMappingInvalidate && first->Base.Table.InstalledBytes == 0);
    assert(SMMU500ModelAccess(sid, a.DeviceAddress, direction == DMAFromDevice, &physical) == OS_EOK);
    producers = g_smmu500Model.SyncWrites;
    g_smmu500Model.HeldWalks = 0;
    g_smmu500Model.TimeStep = 1000;
    assert(SMMU500MappingRemove(space, first, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(g_smmu500Model.SyncWrites == producers);
    assert(SMMU500ModelAccess(sid, a.DeviceAddress, false, &physical) == OS_EDEVFAULT);
    SMMU500MappingDestroy(space, first);
    assert(space->Table.Pages.count == tables);
    assert(SMMU500ModelAccess(sid, b.DeviceAddress, direction == DMAFromDevice, &physical) == OS_EOK);
    assert(SMMU500MappingRemove(space, second, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    SMMU500MappingDestroy(space, second);
    assert(SMMU500HardwareIDsDisconnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    SMMU500HardwareIDsDestroy(space, connection);
    SMMU500SpaceDestroy(unit, space);
    g_noHeap = false;
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    assert(SMMU500UnitDestroy(&unit) == OS_EOK);
    SMMU500ModelEnd();
}

static void __PreparationAndPartialInstall(void)
{
    SMMU500Unit_t* unit;
    SMMU500Space_t* space = NULL;
    SMMU500Mapping_t* mapping = NULL;
    SHMSG_t extent = { .Address = 0xFFFFFFF000ULL, .Length = 3 * 4096 };
    DMAIOMMUMappingConfig_t config = { .DeviceAddress = (1ULL << 39) - 4096,
        .Length = 3 * 4096, .Direction = DMABidirectional, .Extents = &extent, .ExtentCount = 1 };
    size_t freePages;
    int i;

    SMMU500ModelBegin(true);
    unit = SMMU500ModelStart();
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(SMMU500SpaceCreate(unit, (void**)&space) == OS_EOK);
    freePages = MemoryStackFreeBlockCount(&unit->Base.Memory.FreePages);
    for (i = 0; i < 7; i++) {
        g_failHeapAfter = i;
        assert(SMMU500MappingPrepare(space, &config, (void**)&mapping) == OS_EOOM);
        assert(mapping == NULL && space->Table.MappingCount == 0);
        assert(MemoryStackFreeBlockCount(&unit->Base.Memory.FreePages) == freePages);
    }
    g_failHeapAfter = -1;
    extent.Length--;
    assert(SMMU500MappingPrepare(space, &config, (void**)&mapping) == OS_EINVALPARAMS);
    extent.Length++;
    assert(SMMU500MappingPrepare(space, &config, (void**)&mapping) == OS_EOK);
    assert(mapping->Base.Table.SparePages.count == 6);
    g_smmu500Model.TimeStep = 40000000;
    assert(SMMU500MappingInstall(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_ETIMEOUT);
    assert(mapping->Base.Table.InstalledBytes != 0 && mapping->Base.Table.InstalledBytes < config.Length);
    g_smmu500Model.TimeStep = 1000;
    g_noHeap = true;
    assert(SMMU500MappingRemove(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    SMMU500MappingDestroy(space, mapping);
    SMMU500SpaceDestroy(unit, space);
    g_noHeap = false;
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    assert(SMMU500UnitDestroy(&unit) == OS_EOK);
    SMMU500ModelEnd();
}

static void __BankCapacity(void)
{
    SMMU500Unit_t* unit;
    SMMU500Space_t* spaces[5] = {0};
    unsigned int i;

    SMMU500ModelBegin(false);
    unit = SMMU500ModelStart();
    DMAIOMMUUnitLock(unit->Base.Backend);
    for (i = 0; i < 4; i++) {
        assert(SMMU500SpaceCreate(unit, (void**)&spaces[i]) == OS_EOK);
        assert(spaces[i]->Bank == i);
    }
    assert(SMMU500SpaceCreate(unit, (void**)&spaces[4]) == OS_ENOTSUPPORTED);
    for (i = 0; i < 4; i++) SMMU500SpaceDestroy(unit, spaces[i]);
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    assert(SMMU500UnitDestroy(&unit) == OS_EOK);
    SMMU500ModelEnd();
}

static void __GenericDMA(void)
{
    SMMU500Unit_t* unit;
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

    SMMU500ModelBegin(false);
    unit = SMMU500ModelStart();
    assert(DMAAddressSpaceCreateTranslated(unit->Base.Backend, &addresses, &space) == OS_EOK);
    assert(SMMU500UnitDestroy(&unit) == OS_EBUSY);
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(SMMU500HardwareIDsPrepare(space->Translated.BackendSpace, &sid, 1, &connection) == OS_EOK);
    assert(SMMU500HardwareIDsConnect(space->Translated.BackendSpace, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    assert(DMAAddressMappingPrepare(space, &extent, 1, UINT64_MAX, DMABidirectional,
                                    &requirements, &mapping) == OS_EOK);
    assert(DMAAddressMappingInstall(mapping) == OS_EOK);
    segments = DMAAddressMappingSegments(mapping, &count);
    assert(count == 1 && segments != NULL);
    iova = segments[0].Address;
    assert(iova != extent.Address);
    assert(SMMU500ModelAccess(sid, iova, false, &physical) == OS_EOK && physical == extent.Address);
    g_smmu500Model.HoldSync = true;
    g_smmu500Model.TimeStep = 10000000;
    assert(DMAAddressMappingRelease(&mapping) == OS_ETIMEOUT && mapping != NULL);
    g_smmu500Model.HoldSync = false;
    g_smmu500Model.TimeStep = 1000;
    assert(DMAAddressMappingRelease(&mapping) == OS_EOK && mapping == NULL);
    assert(SMMU500ModelAccess(sid, iova, true, &physical) == OS_EDEVFAULT);
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(SMMU500HardwareIDsDisconnect(space->Translated.BackendSpace, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    SMMU500HardwareIDsDestroy(space->Translated.BackendSpace, connection);
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    assert(DMAAddressSpaceDestroy(&space) == OS_EOK && space == NULL);
    assert(SMMU500UnitDestroy(&unit) == OS_EOK);
    SMMU500ModelEnd();
}


// The stage 2 fields of the context bank of space: T0SZ, SL0 and PASize in
// CB_TCR, and CB_TTBR0 at the root of the space, aligned to the root size of
// 4 KiB per joined page.
static void __CheckContext(SMMU500Space_t* space, uint32_t width, uint32_t sl0, uint32_t outputEncoding,
                           uint32_t rootPages)
{
    uint32_t bank = SMMU500ModelBank(space->Bank);
    uint32_t control = g_smmu500Model.Registers[(bank + 0x30) / 4];
    uint64_t root = g_smmu500Model.Registers[(bank + 0x20) / 4] |
                    ((uint64_t)g_smmu500Model.Registers[(bank + 0x24) / 4] << 32);

    assert((control & 63U) == 64U - width && ((control >> 6) & 3U) == sl0);
    assert(((control >> 14) & 3U) == 0 && ((control >> 16) & 7U) == outputEncoding);
    assert(root == space->Table.Root.PhysicalAddress && space->Table.Root.Length == rootPages * 4096U);
    assert(root % (rootPages * 4096U) == 0);
}

// Every size the unit can report, with the same input and output size. 40
// and 42 bits must start the walk at level 1 with a root of 2 and 8 joined
// pages (SL0 1), as the architecture refuses a level 0 start there, and the
// model unit refuses it. 44 bits and more start at level 0 (SL0 2). The last
// page below the limit is mapped and read: for 40 and 42 bits it is above
// 512 GiB, where the root index needs the extra bits.
static void __AddressGeometry(void)
{
    const uint32_t widths[] = {32, 36, 40, 42, 44, 48};
    const uint32_t levels[] = {3, 3, 3, 3, 4, 4};
    const uint32_t rootPageShifts[] = {0, 0, 1, 3, 0, 0};
    const uint32_t sl0s[] = {1, 1, 1, 1, 2, 2};
    SMMU500Unit_t* unit;
    SMMU500Space_t* space;
    SMMU500Mapping_t* mapping;
    void* connection;
    uint32_t sid = 7;
    uint32_t encoding;
    SHMSG_t extent;
    DMAIOMMUMappingConfig_t config;
    uint64_t physical;
    uint64_t limit;

    for (encoding = 0; encoding < 6; encoding++) {
        SMMU500ModelBegin(false);
        g_smmu500Model.Registers[0x28 / 4] = 0x1000 | encoding | (encoding << 4);
        if (encoding & 1) g_smmu500Model.Registers[0x24 / 4] |= 1U << 31;
        unit = SMMU500ModelStart();
        limit = (1ULL << widths[encoding]) - 1;
        assert(unit->Stage2.AddressLimit == limit && unit->InputBits == widths[encoding]);
        assert(unit->Stage2.Format->Levels == levels[encoding]);
        assert(unit->Stage2.Format->RootPageShift == rootPageShifts[encoding]);
        space = NULL;
        mapping = NULL;
        connection = NULL;
        extent = (SHMSG_t){ .Address = limit & ~4095ULL, .Length = 4096 };
        config = (DMAIOMMUMappingConfig_t){ .DeviceAddress = limit & ~4095ULL,
            .Length = 4096, .Direction = DMABidirectional, .Extents = &extent, .ExtentCount = 1 };
        DMAIOMMUUnitLock(unit->Base.Backend);
        assert(SMMU500SpaceCreate(unit, (void**)&space) == OS_EOK);
        assert(SMMU500MappingPrepare(space, &config, (void**)&mapping) == OS_EOK);
        assert(SMMU500MappingInstall(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
        assert(SMMU500HardwareIDsPrepare(space, &sid, 1, &connection) == OS_EOK);
        assert(SMMU500HardwareIDsConnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
        __CheckContext(space, widths[encoding], sl0s[encoding], encoding, 1U << rootPageShifts[encoding]);
        assert(SMMU500ModelAccess(sid, limit, true, &physical) == OS_EOK && physical == limit);
        assert(SMMU500ModelAccess(sid, limit + 1, false, &physical) == OS_EDEVFAULT);
        assert(g_smmu500Model.BadContexts == 0);
        assert(SMMU500HardwareIDsDisconnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
        SMMU500HardwareIDsDestroy(space, connection);
        assert(SMMU500MappingRemove(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
        SMMU500MappingDestroy(space, mapping);
        mapping = NULL;
        config.DeviceAddress = limit + 1;
        assert(SMMU500MappingPrepare(space, &config, (void**)&mapping) == OS_EINVALPARAMS && mapping == NULL);
        config.DeviceAddress = 0;
        extent.Address = limit + 1;
        assert(SMMU500MappingPrepare(space, &config, (void**)&mapping) == OS_EINVALPARAMS && mapping == NULL);
        SMMU500SpaceDestroy(unit, space);
        DMAIOMMUUnitUnlock(unit->Base.Backend);
        assert(SMMU500UnitDestroy(&unit) == OS_EOK);
        SMMU500ModelEnd();
    }
}

// Wider input than output addresses, where the output size has no level 0
// start: 48 input and 40 output bits, and 44 input and 42 output bits. The
// device addresses are lowered to the output size, and the walk uses the
// joined root. The page above 512 GiB translates.
static void __WideInputJoinedRoot(void)
{
    const struct { uint32_t Encodings; uint32_t Width; uint32_t Output; uint32_t RootPages; } cases[] = {
        { 0x25, 40, 2, 2 }, { 0x34, 42, 3, 8 }
    };
    SMMU500Unit_t* unit;
    SMMU500Space_t* space;
    SMMU500Mapping_t* mapping;
    void* connection;
    uint32_t sid = 7;
    SHMSG_t extent = { .Address = 0x12345000, .Length = 4096 };
    DMAIOMMUMappingConfig_t config;
    uint64_t physical;
    uint64_t limit;
    unsigned int i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        SMMU500ModelBegin(false);
        g_smmu500Model.Registers[0x28 / 4] = 0x1000 | cases[i].Encodings;
        unit = SMMU500ModelStart();
        limit = (1ULL << cases[i].Width) - 1;
        assert(unit->InputBits == cases[i].Width && unit->Stage2.AddressLimit == limit);
        assert(unit->Stage2.PhysicalLimit == limit && unit->Stage2.Format->Levels == 3);
        space = NULL;
        mapping = NULL;
        connection = NULL;
        config = (DMAIOMMUMappingConfig_t){ .DeviceAddress = limit & ~4095ULL, .Length = 4096,
            .Direction = DMABidirectional, .Extents = &extent, .ExtentCount = 1 };
        DMAIOMMUUnitLock(unit->Base.Backend);
        assert(SMMU500SpaceCreate(unit, (void**)&space) == OS_EOK);
        assert(SMMU500MappingPrepare(space, &config, (void**)&mapping) == OS_EOK);
        assert(SMMU500MappingInstall(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
        assert(SMMU500HardwareIDsPrepare(space, &sid, 1, &connection) == OS_EOK);
        assert(SMMU500HardwareIDsConnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
        __CheckContext(space, cases[i].Width, 1, cases[i].Output, cases[i].RootPages);
        assert(SMMU500ModelAccess(sid, limit, false, &physical) == OS_EOK && physical == 0x12345FFFULL);
        assert(g_smmu500Model.BadContexts == 0);
        assert(SMMU500HardwareIDsDisconnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
        SMMU500HardwareIDsDestroy(space, connection);
        assert(SMMU500MappingRemove(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
        SMMU500MappingDestroy(space, mapping);
        SMMU500SpaceDestroy(unit, space);
        DMAIOMMUUnitUnlock(unit->Base.Backend);
        assert(SMMU500UnitDestroy(&unit) == OS_EOK);
        SMMU500ModelEnd();
    }
}

static void __DistinctLimitsAndPendingInstall(void)
{
    SMMU500Unit_t* unit;
    SMMU500Space_t* space = NULL;
    SMMU500Mapping_t* mapping = NULL;
    SHMSG_t extent = {.Address = 0xFFFFF000, .Length = 4096};
    DMAIOMMUMappingConfig_t config = {.DeviceAddress = 0xFFFFFFFFF000ULL,
        .Length = 4096, .Direction = DMABidirectional, .Extents = &extent, .ExtentCount = 1};
    uint32_t writes;

    SMMU500ModelBegin(true);
    g_smmu500Model.Registers[0x28 / 4] = 0x1005; // 48-bit IOVA and 32-bit physical output.
    unit = SMMU500ModelStart();
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(SMMU500SpaceCreate(unit, (void**)&space) == OS_EOK);
    extent.Address += 4096;
    assert(SMMU500MappingPrepare(space, &config, (void**)&mapping) == OS_EINVALPARAMS);
    extent.Address -= 4096;
    assert(SMMU500MappingPrepare(space, &config, (void**)&mapping) == OS_EOK);
    g_smmu500Model.HoldSync = true;
    g_smmu500Model.TimeStep = 10000000;
    assert(SMMU500MappingInstall(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_ETIMEOUT);
    assert(mapping->Base.Table.InstalledBytes == 4096 && mapping->Sync.Ticket != 0);
    writes = g_smmu500Model.SyncWrites;
    assert(SMMU500MappingRemove(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_ETIMEOUT);
    assert(mapping->Base.Table.InstalledBytes == 4096 && g_smmu500Model.SyncWrites == writes);
    g_smmu500Model.HoldSync = false;
    g_smmu500Model.TimeStep = 1000;
    assert(SMMU500MappingRemove(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(g_smmu500Model.SyncWrites == writes + 1);
    SMMU500MappingDestroy(space, mapping);
    SMMU500SpaceDestroy(unit, space);
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    assert(SMMU500UnitDestroy(&unit) == OS_EOK);
    SMMU500ModelEnd();
}

static void __PartialClear(void)
{
    SMMU500Unit_t* unit;
    SMMU500Space_t* space = NULL;
    SMMU500Mapping_t* mapping = NULL;
    SHMSG_t extent = {.Address = 0x12345000, .Length = 3 * 4096};
    DMAIOMMUMappingConfig_t config = {.DeviceAddress = 0x1000,
        .Length = 3 * 4096, .Direction = DMABidirectional, .Extents = &extent, .ExtentCount = 1};
    uint32_t writes;
    uint64_t ticket;

    SMMU500ModelBegin(true);
    unit = SMMU500ModelStart();
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(SMMU500SpaceCreate(unit, (void**)&space) == OS_EOK);
    assert(SMMU500MappingPrepare(space, &config, (void**)&mapping) == OS_EOK);
    assert(SMMU500MappingInstall(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    writes = g_smmu500Model.SyncWrites;
    ticket = mapping->Sync.Ticket;
    g_noHeap = true;
    g_smmu500Model.TimeStep = 40000000;
    assert(SMMU500MappingRemove(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_ETIMEOUT);
    assert(mapping->Base.Phase == DMAIOMMUTableMappingClearLeaves);
    assert(mapping->Base.Table.InstalledBytes > 0 && mapping->Base.Table.InstalledBytes < config.Length);
    assert(mapping->Sync.Ticket == ticket && g_smmu500Model.SyncWrites == writes);
    g_smmu500Model.TimeStep = 1000;
    assert(SMMU500MappingRemove(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(mapping->Base.Table.InstalledBytes == 0 && g_smmu500Model.SyncWrites == writes + 1);
    SMMU500MappingDestroy(space, mapping);
    SMMU500SpaceDestroy(unit, space);
    g_noHeap = false;
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    assert(SMMU500UnitDestroy(&unit) == OS_EOK);
    SMMU500ModelEnd();
}

static void __ScatterGather(void)
{
    SMMU500Unit_t* unit;
    SMMU500Space_t* space = NULL;
    SMMU500Mapping_t* mapping = NULL;
    void* connection = NULL;
    uint32_t sid = 11;
    uint64_t physical;
    SHMSG_t extents[] = {{.Address = 0x123000, .Length = 8192}, {.Address = 0x789000, .Length = 4096}};
    DMAIOMMUMappingConfig_t config = {.DeviceAddress = 0x1FF000, .Length = 12288,
        .Direction = DMABidirectional, .Extents = extents, .ExtentCount = 2};

    SMMU500ModelBegin(true);
    unit = SMMU500ModelStart();
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(SMMU500SpaceCreate(unit, (void**)&space) == OS_EOK);
    assert(SMMU500MappingPrepare(space, &config, (void**)&mapping) == OS_EOK);
    assert(SMMU500MappingInstall(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(SMMU500HardwareIDsPrepare(space, &sid, 1, &connection) == OS_EOK);
    assert(SMMU500HardwareIDsConnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(SMMU500ModelAccess(sid, 0x1FF123, false, &physical) == OS_EOK && physical == 0x123123);
    assert(SMMU500ModelAccess(sid, 0x200456, true, &physical) == OS_EOK && physical == 0x124456);
    assert(SMMU500ModelAccess(sid, 0x201789, false, &physical) == OS_EOK && physical == 0x789789);
    assert(SMMU500HardwareIDsDisconnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    SMMU500HardwareIDsDestroy(space, connection);
    assert(SMMU500MappingRemove(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    SMMU500MappingDestroy(space, mapping);
    SMMU500SpaceDestroy(unit, space);
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    assert(SMMU500UnitDestroy(&unit) == OS_EOK);
    SMMU500ModelEnd();
}

// The descriptor the model cached for the page of address, after an access
// through it.
static uint64_t __CachedDescriptor(uint64_t address)
{
    unsigned int index;

    for (index = 0; index < SMMU500_MODEL_CACHE_ENTRIES; index++) {
        if (g_smmu500Model.Translations[index].Present && g_smmu500Model.Translations[index].Address == (address & ~4095ULL)) {
            return g_smmu500Model.Translations[index].Descriptor;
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
    SMMU500Unit_t* unit;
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

    SMMU500ModelBegin(false);
    unit = SMMU500ModelStart();
    assert(DMAAddressSpaceCreateTranslated(unit->Base.Backend, &addresses, &space) == OS_EOK);
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(SMMU500HardwareIDsPrepare(space->Translated.BackendSpace, &sid, 1, &connection) == OS_EOK);
    assert(SMMU500HardwareIDsConnect(space->Translated.BackendSpace, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    assert(DMAAddressMappingPrepareRegisterPage(space, 0x8090000, UINT64_MAX, DMAFromDevice, &doorbell) == OS_EOK);
    assert(DMAAddressMappingInstall(doorbell) == OS_EOK);
    assert(DMAAddressMappingPrepare(space, &extent, 1, UINT64_MAX, DMABidirectional, NULL, &buffer) == OS_EOK);
    assert(DMAAddressMappingInstall(buffer) == OS_EOK);
    doorbellAddress = DMAAddressMappingSegments(doorbell, &count)[0].Address;
    assert(count == 1 && doorbellAddress == 0x1000);
    bufferAddress = DMAAddressMappingSegments(buffer, &count)[0].Address;
    assert(count == 1 && bufferAddress == 0x2000);

    assert(SMMU500ModelAccess(sid, doorbellAddress + 0x40, true, &physical) == OS_EOK && physical == 0x8090040);
    assert(SMMU500ModelAccess(sid, doorbellAddress + 0x40, false, &physical) == OS_EDEVFAULT);
    assert(__CachedDescriptor(doorbellAddress) == 0x0040000008090687ULL);
    assert(SMMU500ModelAccess(sid, bufferAddress, false, &physical) == OS_EOK && physical == extent.Address);
    assert(__CachedDescriptor(bufferAddress) == 0x00400000002006ffULL);

    assert(DMAAddressMappingRelease(&doorbell) == OS_EOK && doorbell == NULL);
    assert(SMMU500ModelAccess(sid, doorbellAddress + 0x40, true, &physical) == OS_EDEVFAULT);
    assert(DMAAddressMappingRelease(&buffer) == OS_EOK && buffer == NULL);
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(SMMU500HardwareIDsDisconnect(space->Translated.BackendSpace, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    SMMU500HardwareIDsDestroy(space->Translated.BackendSpace, connection);
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    assert(DMAAddressSpaceDestroy(&space) == OS_EOK && space == NULL);
    assert(SMMU500UnitDestroy(&unit) == OS_EOK);
    SMMU500ModelEnd();
}

// An earlier global TLB sync that the model holds active blocks every table
// change (the WaitReady call of the shared mapping steps). Install of a second
// mapping stops on the timeout before it writes a leaf, and remove of an
// installed mapping stops before it clears one.
static void __HeldSyncBlocksTableChanges(void)
{
    SMMU500Unit_t* unit;
    SMMU500Space_t* space = NULL;
    SMMU500Mapping_t* installed = NULL;
    SMMU500Mapping_t* held = NULL;
    SMMU500Mapping_t* blocked = NULL;
    SHMSG_t extent = {.Address = 0x12345000, .Length = 4096};
    DMAIOMMUMappingConfig_t first = {.DeviceAddress = 0x1000,
        .Length = 4096, .Direction = DMABidirectional, .Extents = &extent, .ExtentCount = 1};
    DMAIOMMUMappingConfig_t second = first;
    DMAIOMMUMappingConfig_t third = first;

    second.DeviceAddress = 0x2000;
    third.DeviceAddress = 0x3000;
    SMMU500ModelBegin(true);
    unit = SMMU500ModelStart();
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(SMMU500SpaceCreate(unit, (void**)&space) == OS_EOK);
    assert(SMMU500MappingPrepare(space, &first, (void**)&installed) == OS_EOK);
    assert(SMMU500MappingPrepare(space, &second, (void**)&held) == OS_EOK);
    assert(SMMU500MappingPrepare(space, &third, (void**)&blocked) == OS_EOK);
    assert(SMMU500MappingInstall(space, installed, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);

    // The install of held leaves its sync submitted and active.
    g_smmu500Model.HoldSync = true;
    assert(SMMU500MappingInstall(space, held, 1000000) == OS_ETIMEOUT);
    assert(held->Sync.Ticket != 0 && g_smmu500Model.PendingSync);

    assert(SMMU500MappingInstall(space, blocked, 1000000) == OS_ETIMEOUT);
    assert(blocked->Base.Phase == DMAIOMMUTableMappingInstalling);
    assert(blocked->Base.Table.InstalledBytes == 0 && blocked->Sync.Ticket == 0);

    assert(SMMU500MappingRemove(space, installed, 1000000) == OS_ETIMEOUT);
    assert(installed->Base.Phase == DMAIOMMUTableMappingInstalled);
    assert(installed->Base.Table.InstalledBytes == 4096);

    g_smmu500Model.HoldSync = false;
    assert(SMMU500MappingRemove(space, installed, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(SMMU500MappingRemove(space, held, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(SMMU500MappingRemove(space, blocked, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    SMMU500MappingDestroy(space, installed);
    SMMU500MappingDestroy(space, held);
    SMMU500MappingDestroy(space, blocked);
    SMMU500SpaceDestroy(unit, space);
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    assert(SMMU500UnitDestroy(&unit) == OS_EOK);
    SMMU500ModelEnd();
}

// A unit failure that appears after the wait for earlier syncs, at the fault
// check of the second leaf (the Check call of the shared mapping steps), stops
// install with one leaf written and the mapping in Installing. The test counts
// the GFSR reads of one wait for an idle unit to find that check. The unit
// fails, so the scenario runs in a child process that keeps the pinned memory.
static void __GlobalFaultDuringLeaves(void)
{
    SMMU500Unit_t* unit;
    SMMU500Space_t* space = NULL;
    SMMU500Mapping_t* mapping = NULL;
    SHMSG_t extent = {.Address = 0x12345000, .Length = 2 * 4096};
    DMAIOMMUMappingConfig_t config = {.DeviceAddress = 0x1000,
        .Length = 2 * 4096, .Direction = DMABidirectional, .Extents = &extent, .ExtentCount = 1};
    DMAIOMMUDeadline_t deadline;
    uint32_t waitReads;

    SMMU500ModelBegin(true);
    unit = SMMU500ModelStart();
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(SMMU500SpaceCreate(unit, (void**)&space) == OS_EOK);
    assert(SMMU500MappingPrepare(space, &config, (void**)&mapping) == OS_EOK);
    assert(DMAIOMMUDeadlineBegin(DMA_IOMMU_WAIT_MAX_NS, &deadline) == OS_EOK);
    waitReads = g_smmu500Model.GlobalStatusReads;
    assert(SMMU500SyncWait(unit, &deadline) == OS_EOK);
    waitReads = g_smmu500Model.GlobalStatusReads - waitReads;
    assert(waitReads != 0);

    // Install waits the same way, then checks once before each leaf.
    g_smmu500Model.GlobalFaultStatus = SMMU500_GFSR_EF;
    g_smmu500Model.GlobalFaultAtRead = g_smmu500Model.GlobalStatusReads + waitReads + 2;
    assert(SMMU500MappingInstall(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_ECANCELLED);
    assert(mapping->Base.Phase == DMAIOMMUTableMappingInstalling);
    assert(mapping->Base.Table.InstalledBytes == 4096);
    assert(DMAIOMMUUnitBaseIsUnreliable(&unit->Base));
    DMAIOMMUUnitUnlock(unit->Base.Backend);
}

// Once completion is unreliable, destroy keeps a removed mapping: its record
// and table pages stay with the space, and the generic unit is failed.
static void __DestroyKeepsMappingOfFailedUnit(void)
{
    SMMU500Unit_t* unit;
    SMMU500Space_t* space = NULL;
    SMMU500Mapping_t* mapping = NULL;
    SHMSG_t extent = {.Address = 0x12345000, .Length = 4096};
    DMAIOMMUMappingConfig_t config = {.DeviceAddress = 0x1000,
        .Length = 4096, .Direction = DMABidirectional, .Extents = &extent, .ExtentCount = 1};

    SMMU500ModelBegin(true);
    unit = SMMU500ModelStart();
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(SMMU500SpaceCreate(unit, (void**)&space) == OS_EOK);
    assert(SMMU500MappingPrepare(space, &config, (void**)&mapping) == OS_EOK);
    assert(SMMU500MappingInstall(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(SMMU500MappingRemove(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(mapping->Base.Phase == DMAIOMMUTableMappingRemoved);
    assert(DMAIOMMUUnitCheck(unit->Base.Backend) == OS_EOK);
    unit->Base.Completion = DMAIOMMUCompletionUnreliable;
    SMMU500MappingDestroy(space, mapping);
    assert(space->Table.MappingCount == 1);
    assert(mapping->Base.Phase == DMAIOMMUTableMappingRemoved);
    assert(DMAIOMMUUnitCheck(unit->Base.Backend) == OS_ECANCELLED);
    DMAIOMMUUnitUnlock(unit->Base.Backend);
}

void SMMU500TableTests(void)
{
    __Mappings(DMAToDevice);
    __Mappings(DMAFromDevice);
    __Mappings(DMABidirectional);
    __PreparationAndPartialInstall();
    __BankCapacity();
    __AddressGeometry();
    __WideInputJoinedRoot();
    __GenericDMA();
    __DoorbellMapping();
    __ScatterGather();
    __DistinctLimitsAndPendingInstall();
    __PartialClear();
    __HeldSyncBlocksTableChanges();
    SMMU500ModelPinned(__GlobalFaultDuringLeaves);
    SMMU500ModelPinned(__DestroyKeepsMappingOfFailedUnit);
}
