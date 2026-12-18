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
 * Stream ID width cases: the selected width, the stream table it sizes, wide
 * Stream IDs, rollback of requests that touch many Level-1 slots, and the
 * sparse array of slot records (records exist only where Prepare made them,
 * and teardown walks every existing leaf).
 */
#include "model.h"
#include <string.h>

// ID registers read from the SMMUv3 at 0x15480000 on a Snapdragon X2 Elite
// laptop (SMMUv3.1). IDR1 reports 20 SID bits, no substreams and 2^19 queue
// entries. IDR0 has stage 1 and 2, two-level tables, coherent walks and stall
// model 0. IDR5 has 40-bit output addresses and 4 KiB pages.
#define __X2_IDR0 0x080E723BU
#define __X2_IDR1 0x0E739814U
#define __X2_IDR5 0x00600012U
#define __X2_AIDR 1U

// The NVMe drive of that machine: PCI segment 5, bus 1, device 0, function 0.
#define __X2_NVME_SID 0x50100U

static uint64_t* __Root(SMMUv3Unit_t* unit)
{
    return unit->StreamRoot.VirtualAddress;
}

static void __UseMachineRegisters(void)
{
    g_smmuv3Model.Registers[0] = __X2_IDR0;
    g_smmuv3Model.Registers[1] = __X2_IDR1;
    g_smmuv3Model.Registers[0x14 / 4] = __X2_IDR5;
    g_smmuv3Model.Registers[0x1C / 4] = __X2_AIDR;
}

// Check the width, STRTAB_BASE_CFG and the root size for one started unit.
static void __CheckGeometry(SMMUv3Unit_t* unit, uint32_t sidBits)
{
    uint32_t slots = 1U << (sidBits - 6U);
    size_t rootBytes = (size_t)slots * 8U < 4096U ? 4096U : (size_t)slots * 8U;

    assert(unit->SIDBits == sidBits && unit->StreamTableCount == slots);
    assert(g_smmuv3Model.Registers[0x88 / 4] == ((1U << 16) | (6U << 6) | sidBits));
    assert(unit->StreamRoot.Length == rootBytes);
    assert(unit->StreamRoot.PhysicalAddress % rootBytes == 0);
    assert((g_smmuv3Model.StreamBase & ~(1ULL << 62)) == unit->StreamRoot.PhysicalAddress);
}

// Connect sids to one space with a single mapping, check that every SID
// translates and that each Level-2 page is published in slot SID >> 6, then
// disconnect and destroy everything. UnitDestroy fails if a page stays
// allocated, and SMMUv3ModelEnd checks that the whole pool came back.
static void __ConnectAndRelease(SMMUv3Unit_t* unit, const uint32_t* sids, uint32_t count)
{
    SMMUv3Space_t* space = NULL;
    SMMUv3Mapping_t* mapping = NULL;
    void* connection = NULL;
    SHMSG_t extent = { .Address = 0x400000, .Length = 4096 };
    DMAIOMMUMappingConfig_t config = { .DeviceAddress = 0x1000, .Length = 4096,
        .Direction = DMABidirectional, .Extents = &extent, .ExtentCount = 1 };
    uint64_t physical;
    uint32_t slot;
    uint32_t i;

    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(SMMUv3SpaceCreate(unit, (void**)&space) == OS_EOK);
    assert(SMMUv3MappingPrepare(space, &config, (void**)&mapping) == OS_EOK);
    assert(SMMUv3MappingInstall(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(SMMUv3HardwareIDsPrepare(space, sids, count, &connection) == OS_EOK);
    for (i = 0; i < count; i++) {
        slot = sids[i] >> 6;
        assert(SMMUv3ModelRecord(unit, slot)->Block.Length == 4096 && __Root(unit)[slot] == 0);
    }
    assert(SMMUv3HardwareIDsConnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    for (i = 0; i < count; i++) {
        slot = sids[i] >> 6;
        assert(__Root(unit)[slot] == (SMMUv3ModelRecord(unit, slot)->Block.PhysicalAddress | 7U));
        assert(SMMUv3ModelRecord(unit, slot)->ReservedIDs & (1ULL << (sids[i] % 64)));
        if (i < SMMUV3_MODEL_CACHE_ENTRIES) {
            assert(SMMUv3ModelAccess(sids[i], 0x1023, false, &physical) == OS_EOK);
            assert(physical == extent.Address + 0x23);
        }
    }
    assert(SMMUv3HardwareIDsDisconnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    if (count != 0) assert(SMMUv3ModelAccess(sids[0], 0x1000, false, &physical) == OS_EDEVFAULT);
    SMMUv3HardwareIDsDestroy(space, connection);
    for (i = 0; i < count; i++) assert(SMMUv3ModelRecord(unit, sids[i] >> 6)->ReservedIDs == 0);
    assert(SMMUv3MappingRemove(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    SMMUv3MappingDestroy(space, mapping);
    SMMUv3SpaceDestroy(unit, space);
    DMAIOMMUUnitUnlock(unit->Base.Backend);
}

// A SID one past the selected width is refused before anything is allocated
// or reserved, and the model (like hardware) also refuses it.
static void __RefuseSID(SMMUv3Unit_t* unit, uint32_t sid)
{
    SMMUv3Space_t* space = NULL;
    void* connection = NULL;
    size_t freePages;
    uint64_t physical;

    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(SMMUv3SpaceCreate(unit, (void**)&space) == OS_EOK);
    freePages = MemoryStackFreeBlockCount(&unit->Base.Memory.FreePages);
    assert(SMMUv3HardwareIDsPrepare(space, &sid, 1, &connection) == OS_ENOTSUPPORTED);
    assert(connection == NULL && space->Connection == NULL);
    assert(MemoryStackFreeBlockCount(&unit->Base.Memory.FreePages) == freePages);
    assert(DMAIOMMUUnitCheck(unit->Base.Backend) == OS_EOK);
    SMMUv3SpaceDestroy(unit, space);
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    assert(SMMUv3ModelAccess(sid, 0x1000, false, &physical) == OS_EDEVFAULT);
}

// The machine's unit keeps all 20 hardware bits. The NVMe drive and the top
// SID 0xFFFFF work, and 0x100000 is refused. Records exist only in the leaves
// of prepared slots. Ends with a failed unit, which must still release every
// published page on destroy.
static void __MachineProfile(void)
{
    const uint32_t sids[] = { __X2_NVME_SID, 0xFFFFFU, 0xFFFC0U, 0x40100U, 0 };
    SMMUv3Unit_t* unit;

    SMMUv3ModelBegin(false);
    __UseMachineRegisters();
    unit = SMMUv3ModelStart();
    __CheckGeometry(unit, 20);
    assert(unit->StreamRoot.Length == 131072 && unit->AddressBits == 40);
    assert(unit->Stage2.Format->Levels == 3 && unit->Stage2.Format->RootPageShift == 1);
    assert(unit->CommandBits == 8 && unit->EventBits == 7);
    assert(!unit->ATSSupported && unit->VMIDCount == 65536);
    for (uint32_t slot = 0; slot < unit->StreamTableCount; slot++) assert(SMMUv3ModelRecord(unit, slot) == NULL);
    __ConnectAndRelease(unit, sids, 5);
    assert(__Root(unit)[0x1404] != 0 && __Root(unit)[0x1403] == 0 && __Root(unit)[0x1405] == 0);
    assert(__Root(unit)[16383] != 0 && __Root(unit)[0x1004] != 0 && __Root(unit)[0] != 0);
    // Slot 0x1405 shares the leaf of the NVMe slot 0x1404 (slots 0x1400 to
    // 0x147F), so its record exists and is unused. Slot 0x1480 is in a leaf
    // no prepared SID uses, so it has no record.
    assert(SMMUv3ModelRecord(unit, 0x1405) != NULL && SMMUv3ModelSlotUnused(unit, 0x1405));
    assert(SMMUv3ModelRecord(unit, 0x1480) == NULL && SMMUv3ModelRecord(unit, 0x2000) == NULL);
    __RefuseSID(unit, 0x100000U);
    __RefuseSID(unit, 0xFFFFFFFFU);
    assert(SMMUv3ModelRecord(unit, 0x2000) == NULL);
    DMAIOMMUUnitFail(unit->Base.Backend, OS_EDEVFAULT);
    assert(SMMUv3UnitDestroy(&unit) == OS_EOK && unit == NULL);
    assert(g_releases == 1 && g_unmaps == 1 && g_heapCount == 0);
    SMMUv3ModelEnd();
}

// The stream table entry for the NVMe drive on the machine's unit. With
// 40-bit output addresses the architecture does not allow a stage 2 walk to
// start at level 0, and the laptop's unit logged C_BAD_STE (event 4) for SID
// 0x50100 when it got one. The entry must start at level 1 (S2SL0 1) with
// S2T0SZ 24 (40 bits), S2PS 2 (40 bits), the 4 KiB granule, and S2TTB at a
// root of 2 joined pages aligned to 8 KiB. A page above 512 GiB (root entry
// 1023, in the second root page) and a page at 0x1000 both translate, and
// the model unit records no illegal entry.
static void __MachineStage2(void)
{
    SHMSG_t extents[2] = { { .Address = 0x400000, .Length = 4096 }, { .Address = 0x500000, .Length = 4096 } };
    DMAIOMMUMappingConfig_t configs[2] = {
        { .DeviceAddress = 0x1000, .Length = 4096, .Direction = DMABidirectional, .Extents = &extents[0],
          .ExtentCount = 1 },
        { .DeviceAddress = 0xFFFFFFF000ULL, .Length = 4096, .Direction = DMABidirectional,
          .Extents = &extents[1], .ExtentCount = 1 } };
    uint32_t sid = __X2_NVME_SID;
    SMMUv3Unit_t* unit;
    SMMUv3Space_t* space = NULL;
    SMMUv3Mapping_t* mappings[2] = { NULL, NULL };
    void* connection = NULL;
    const uint64_t* entry;
    const uint64_t* root;
    uint32_t control;
    uint64_t physical;
    unsigned int i;

    SMMUv3ModelBegin(false);
    __UseMachineRegisters();
    unit = SMMUv3ModelStart();
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(SMMUv3SpaceCreate(unit, (void**)&space) == OS_EOK);
    for (i = 0; i < 2; i++) {
        assert(SMMUv3MappingPrepare(space, &configs[i], (void**)&mappings[i]) == OS_EOK);
        assert(SMMUv3MappingInstall(space, mappings[i], DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    }
    assert(SMMUv3HardwareIDsPrepare(space, &sid, 1, &connection) == OS_EOK);
    assert(SMMUv3HardwareIDsConnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);

    entry = (const uint64_t*)SMMUv3ModelRecord(unit, sid >> 6)->Block.VirtualAddress + (sid % 64) * 8;
    control = (uint32_t)(entry[2] >> 32) & 0x7FFFFU;
    assert((control & 63U) == 24U && ((control >> 6) & 3U) == 1U);
    assert(((control >> 14) & 3U) == 0 && ((control >> 16) & 7U) == 2U);
    assert(space->Table.Root.Length == 8192 && entry[3] == space->Table.Root.PhysicalAddress);
    assert(entry[3] % 8192 == 0 && (entry[3] >> 40) == 0);
    root = space->Table.Root.VirtualAddress;
    assert(root[0] != 0 && root[1023] != 0);

    assert(SMMUv3ModelAccess(sid, 0x1010, false, &physical) == OS_EOK && physical == 0x400010);
    assert(SMMUv3ModelAccess(sid, 0xFFFFFFF020ULL, true, &physical) == OS_EOK && physical == 0x500020);
    assert(SMMUv3ModelAccess(sid, 0x8000000000ULL, false, &physical) == OS_EDEVFAULT);
    assert(g_smmuv3Model.BadEntries == 0 && DMAIOMMUUnitCheck(unit->Base.Backend) == OS_EOK);

    assert(SMMUv3HardwareIDsDisconnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    SMMUv3HardwareIDsDestroy(space, connection);
    for (i = 0; i < 2; i++) {
        assert(SMMUv3MappingRemove(space, mappings[i], DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
        SMMUv3MappingDestroy(space, mappings[i]);
    }
    SMMUv3SpaceDestroy(unit, space);
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    assert(SMMUv3UnitDestroy(&unit) == OS_EOK && unit == NULL);
    SMMUv3ModelEnd();
}

// Hardware below the maximum keeps its own width. 16 bits is what QEMU
// reports, and 6 bits is the smallest width with one whole Level-2 page.
// Hardware above the maximum, up to the 32-bit limit, is lowered to 20 bits.
static void __OtherWidths(void)
{
    const struct { uint32_t Hardware; uint32_t Used; uint32_t Top; } cases[] = {
        { 16, 16, 0xFFFFU }, { 6, 6, 63U }, { 19, 19, 0x7FFFFU }, { 20, 20, 0xFFFFFU },
        { 21, 20, 0xFFFFFU }, { 32, 20, 0xFFFFFU }
    };
    SMMUv3Unit_t* unit;
    uint32_t sids[2];
    unsigned int i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        SMMUv3ModelBegin(false);
        g_smmuv3Model.Registers[1] = (g_smmuv3Model.Registers[1] & ~63U) | cases[i].Hardware;
        unit = SMMUv3ModelStart();
        __CheckGeometry(unit, cases[i].Used);
        sids[0] = cases[i].Top;
        sids[1] = 0;
        __ConnectAndRelease(unit, sids, 2);
        __RefuseSID(unit, cases[i].Top + 1U);
        assert(SMMUv3UnitDestroy(&unit) == OS_EOK && unit == NULL);
        SMMUv3ModelEnd();
    }
}

// IDR1.REL (bit 28) only describes preset bases. Without a preset flag the
// unit is accepted.
static void __RelativeFlagAlone(void)
{
    ArmSMMUDescription_t description;
    SMMUv3Unit_t* unit = NULL;

    SMMUv3ModelBegin(false);
    __UseMachineRegisters();
    g_smmuv3Model.Registers[1] |= 1U << 28;
    description = SMMUv3ModelDescription();
    assert(SMMUv3UnitCreate(&description, &unit) == OS_EOK && unit != NULL);
    assert(SMMUv3UnitDestroy(&unit) == OS_EOK && unit == NULL);
    SMMUv3ModelEnd();
}

// Take control pages until only keep pages are free. Returns the count taken.
static size_t __FillPool(SMMUv3Unit_t* unit, DMAIOMMUMemoryBlock_t* blocks, size_t capacity, size_t keep)
{
    size_t count = 0;

    while (MemoryStackFreeBlockCount(&unit->Base.Memory.FreePages) > keep) {
        assert(count < capacity);
        assert(DMAIOMMUMemoryAllocate(&unit->Base.Memory, 4096, 4096, &blocks[count]) == OS_EOK);
        count++;
    }
    return count;
}

static void __EmptyPool(SMMUv3Unit_t* unit, DMAIOMMUMemoryBlock_t* blocks, size_t count)
{
    while (count != 0) {
        count--;
        assert(DMAIOMMUMemoryFree(&unit->Base.Memory, &blocks[count]) == OS_EOK);
    }
}

// Requests of SMMUV3_MAX_HARDWARE_IDS SIDs. A request that runs out of
// control memory part way must free exactly the pages it allocated: never a
// page of an earlier connection, never a page twice.
static void __LargeRequests(void)
{
    static DMAIOMMUMemoryBlock_t blocks[512];
    static uint32_t spread[SMMUV3_MAX_HARDWARE_IDS];
    static uint32_t grouped[SMMUV3_MAX_HARDWARE_IDS];
    SMMUv3Unit_t* unit;
    SMMUv3Space_t* spaces[2] = { 0 };
    void* connections[2] = { 0 };
    uint32_t held = (0x1000U << 6) + 5U;
    uint32_t duplicate[3] = { 0x50100U, 0x7FFFFU, 0x50100U };
    uint32_t sameSlot[2] = { 0x50100U, 0x50101U };
    uint64_t heldTable;
    size_t blockCount;
    size_t freePages;
    size_t heapCount;
    uint32_t count;
    uint32_t i;

    // One SID in each of 256 slots spread over all 16384 slots, ending at the
    // last one. Two spread slots share each of the 128 record leaves. Grouped fills slots 0x1001 and 0x1002 completely, then all of
    // slot 0x1000 except the held SID, then slot 0x1003 and the first SID of
    // slot 0x1004.
    for (i = 0; i < SMMUV3_MAX_HARDWARE_IDS; i++) spread[i] = ((i * 64U + 63U) << 6) + (i % 64U);
    count = 0;
    for (i = 0; i < 64; i++) grouped[count++] = (0x1001U << 6) + i;
    for (i = 0; i < 64; i++) grouped[count++] = (0x1002U << 6) + i;
    for (i = 0; i < 64; i++) if ((0x1000U << 6) + i != held) grouped[count++] = (0x1000U << 6) + i;
    for (i = 0; count < SMMUV3_MAX_HARDWARE_IDS; i++) grouped[count++] = (0x1003U << 6) + i;

    SMMUv3ModelBegin(false);
    __UseMachineRegisters();
    unit = SMMUv3ModelStart();
    DMAIOMMUUnitLock(unit->Base.Backend);
    for (i = 0; i < 2; i++) assert(SMMUv3SpaceCreate(unit, (void**)&spaces[i]) == OS_EOK);

    // Duplicates are refused before any page is allocated, also across slots.
    freePages = MemoryStackFreeBlockCount(&unit->Base.Memory.FreePages);
    assert(SMMUv3HardwareIDsPrepare(spaces[1], duplicate, 3, &connections[1]) == OS_EINVALPARAMS);
    assert(MemoryStackFreeBlockCount(&unit->Base.Memory.FreePages) == freePages);
    assert(SMMUv3ModelRecord(unit, 0x1404) == NULL && SMMUv3ModelRecord(unit, 16383) == NULL);

    // Two SIDs in one slot share one new page.
    assert(SMMUv3HardwareIDsPrepare(spaces[1], sameSlot, 2, &connections[1]) == OS_EOK);
    assert(MemoryStackFreeBlockCount(&unit->Base.Memory.FreePages) == freePages - 1);
    assert(SMMUv3ModelRecord(unit, 0x1404)->ReservedIDs == 3);
    SMMUv3HardwareIDsDestroy(spaces[1], connections[1]);
    connections[1] = NULL;

    // An earlier connection holds slot 0x1000.
    assert(SMMUv3HardwareIDsPrepare(spaces[0], &held, 1, &connections[0]) == OS_EOK);
    heldTable = SMMUv3ModelRecord(unit, 0x1000)->Block.PhysicalAddress;

    // Room for 200 of the 256 spread pages. The 201st fails and the first 200
    // are freed again. The record leaves made by this call stay, with zeroed
    // records: 126 new leaves, as the leaves of slots 0x1000 (held) and
    // 0x1404 (the earlier same-slot request) already exist.
    blockCount = __FillPool(unit, blocks, 512, 200);
    heapCount = g_heapCount;
    assert(SMMUv3HardwareIDsPrepare(spaces[1], spread, SMMUV3_MAX_HARDWARE_IDS, &connections[1]) == OS_EOOM);
    assert(connections[1] == NULL && spaces[1]->Connection == NULL);
    assert(MemoryStackFreeBlockCount(&unit->Base.Memory.FreePages) == 200);
    assert(g_heapCount == heapCount + 126);
    for (i = 0; i < SMMUV3_MAX_HARDWARE_IDS; i++) {
        assert(SMMUv3ModelRecord(unit, spread[i] >> 6) != NULL);
        assert(SMMUv3ModelSlotUnused(unit, spread[i] >> 6));
    }
    __EmptyPool(unit, blocks, blockCount);

    // Room for two new pages. Slots 0x1001 and 0x1002 get them, the 63 SIDs
    // of slot 0x1000 need none as it already has a page, and slot 0x1003
    // fails. Only the two new pages are freed.
    blockCount = __FillPool(unit, blocks, 512, 2);
    assert(SMMUv3HardwareIDsPrepare(spaces[1], grouped, SMMUV3_MAX_HARDWARE_IDS, &connections[1]) == OS_EOOM);
    assert(MemoryStackFreeBlockCount(&unit->Base.Memory.FreePages) == 2);
    assert(SMMUv3ModelRecord(unit, 0x1000)->Block.PhysicalAddress == heldTable);
    assert(SMMUv3ModelRecord(unit, 0x1000)->ReservedIDs == (1ULL << 5));
    for (i = 0x1001; i <= 0x1004; i++) assert(SMMUv3ModelSlotUnused(unit, i));
    assert(DMAIOMMUUnitCheck(unit->Base.Backend) == OS_EOK);
    __EmptyPool(unit, blocks, blockCount);

    // With enough memory, the grouped request fits next to the held SID.
    assert(SMMUv3HardwareIDsPrepare(spaces[1], grouped, SMMUV3_MAX_HARDWARE_IDS, &connections[1]) == OS_EOK);
    assert(SMMUv3ModelRecord(unit, 0x1000)->ReservedIDs == UINT64_MAX);
    assert(SMMUv3ModelRecord(unit, 0x1001)->ReservedIDs == UINT64_MAX);
    SMMUv3HardwareIDsDestroy(spaces[1], connections[1]);
    SMMUv3HardwareIDsDestroy(spaces[0], connections[0]);
    for (i = 0; i < 2; i++) SMMUv3SpaceDestroy(unit, spaces[i]);
    DMAIOMMUUnitUnlock(unit->Base.Backend);

    // Connect all 256 spread SIDs, so 256 slots in 128 record leaves are
    // published. Destroy must find and free every one of their pages, or the
    // control memory pool refuses to close.
    __ConnectAndRelease(unit, spread, SMMUV3_MAX_HARDWARE_IDS);
    assert(__Root(unit)[63] != 0 && __Root(unit)[16383] != 0 && __Root(unit)[62] == 0);
    assert(SMMUv3UnitDestroy(&unit) == OS_EOK && unit == NULL);
    assert(g_releases == 1 && g_unmaps == 1);
    SMMUv3ModelEnd();
}

// Teardown stops at the first Level-2 page it cannot free and returns that
// error. Slot 0 is in leaf 0, and slots 128 and 129 are in leaf 1. A broken
// page record in slot 0 must leave the pages of leaf 1 alone. The failed
// unit keeps its control memory, so this runs in a pinned child.
static void __TeardownStopsAtFirstFailure(void)
{
    const uint32_t sids[] = { 0, 128U << 6, 129U << 6 };
    SMMUv3Unit_t* unit;
    size_t blocks;

    SMMUv3ModelBegin(false);
    __UseMachineRegisters();
    unit = SMMUv3ModelStart();
    __ConnectAndRelease(unit, sids, 3);
    blocks = unit->Base.Memory.BlockCount;
    SMMUv3ModelRecord(unit, 0)->Block.VirtualAddress =
        (char*)SMMUv3ModelRecord(unit, 0)->Block.VirtualAddress + 4096;
    assert(SMMUv3UnitDestroy(&unit) == OS_EINVALPARAMS && unit != NULL);
    assert(strstr(g_firstError, "__FreeControlBlock: freeing control block at") == g_firstError);
    assert(strstr(g_lastError, "__FreeStreamTable: freeing the L2 table of slot 0 at 100000 failed:") == g_lastError);
    assert(unit->Base.Memory.BlockCount == blocks && DMAIOMMUUnitBaseIsUnreliable(&unit->Base));
    assert(SMMUv3ModelRecord(unit, 128)->Block.Length == 4096);
    assert(SMMUv3ModelRecord(unit, 129)->Block.Length == 4096);
    assert(g_releases == 0 && g_unmaps == 0);
}

void SMMUv3WidthTests(void)
{
    __MachineProfile();
    __MachineStage2();
    __OtherWidths();
    __RelativeFlagAlone();
    __LargeRequests();
    SMMUv3ModelPinned(__TeardownStopsAtFirstFailure);
}
