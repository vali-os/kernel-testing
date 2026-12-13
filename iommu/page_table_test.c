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
 * IOMMU Page Table Builder Tests
 * Checks the shared page table builder against the real table memory pool
 * with two formats: the Arm stage 2 format (3 and 4 levels) and a format made
 * for this test (3, 5 and 6 levels) whose entry bits differ from Arm's. A fake
 * unit counts barriers and failures, and a Flush hook copies flushed bytes
 * into a shadow of the pool, which stands for what a non-coherent IOMMU sees.
 */

#include "../../kernel/memory/dma/iommu/page-table.h"
#include "../../kernel/arch/aarch64/smmu/stage2-format.h"
#include <assert.h>
#include <limits.h>
#include <log.h>
#include <machine.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define __PAGE 4096U
#define __POOL (4U * 1024U * 1024U)
#define __ARENA (2U * 1024U * 1024U)
#define __LIMIT_64 0xFFFFFFFFFFFFFFFFULL
#define __LIMIT_57 0x1FFFFFFFFFFFFFFULL
#define __LIMIT_52 0xFFFFFFFFFFFFFULL
#define __LIMIT_48 0xFFFFFFFFFFFFULL
#define __LIMIT_39 0x7FFFFFFFFFULL
#define __LIMIT_36 0xFFFFFFFFFULL
#define __LIMIT_30 0x3FFFFFFFULL

// The Arm runs place the pool below 4 GiB. The runs of the test format place
// it above 48 bits, where the Arm address mask would lose the top bits.
#define __ARM_POOL_BASE  0x40000000ULL
#define __TEST_POOL_BASE 0x0001000040000000ULL

// Entry bits of the test format. Every bit sits where Arm has something else:
// a table entry is marked by bit 63 (Arm: bits [1:0] = 3) and carries the
// depth of its table plus 1 in bits [62:59] (Arm has no such field). A leaf
// is marked by bit 0, reads by bit 1 (Arm: 6) and writes by bit 2 (Arm: 7).
// A device register page is marked by bit 3 (Arm: part of the memory type).
// The address is held in bits [51:12] (Arm: [47:12]).
#define __TEST_TABLE       (1ULL << 63)
#define __TEST_DEPTH_SHIFT 59
#define __TEST_DEPTH_MASK  (15ULL << __TEST_DEPTH_SHIFT)
#define __TEST_VALID       (1ULL << 0)
#define __TEST_READ        (1ULL << 1)
#define __TEST_WRITE       (1ULL << 2)
#define __TEST_DEVICE      (1ULL << 3)
#define __TEST_ADDRESS     0x000FFFFFFFFFF000ULL

// The Arm page descriptor bits every leaf carries (page type 3, normal
// write-back memory 0x3C, outer shareable 0x200, access flag 0x400 and
// execute never bit 54), and the read (bit 6) and write (bit 7) permissions.
#define __ARM_LEAF  0x004000000000063FULL
#define __ARM_READ  0x40ULL
#define __ARM_WRITE 0x80ULL

// The Arm bits of a device register leaf: the same as __ARM_LEAF, but with
// Device-nGnRE memory (0x4) in place of write-back memory.
#define __ARM_DEVICE_LEAF 0x0040000000000607ULL

struct __Mapping {
    paddr_t Physical;
    void*   Address;
    size_t  Length;
};

// Same layout as the page record in page-table.c. The flush check reads the
// table's Pages list through it, and __CheckFlushed checks every record.
struct __PageRecord {
    element_t             Link;
    DMAIOMMUMemoryBlock_t Block;
};

static SystemMachine_t  g_machine;
static struct __Mapping g_mapping;
static void*            g_poolStorage;
static size_t           g_poolPages;
static size_t           g_heapCount;
static size_t           g_heapBaseline;
static size_t           g_heapCalls;
static unsigned int     g_heapBudget;
static bool             g_limitHeap;

static DMAIOMMUMemory_t          g_memory;
static DMAIOMMUPageTableConfig_t g_unit;
static DMAIOMMUPageTable_t       g_table;
static unsigned int              g_barriers;
static unsigned int              g_failures;
static oserr_t                   g_lastFailure;

// The format of the current run, whether its entries use the Arm bits, and
// whether the unit has a Flush hook.
static const DMAIOMMUPageTableFormat_t* g_format;
static bool                             g_armBits;
static bool                             g_useFlush;
static uint64_t                         g_poolBase;

// What the flush hook and the test format callbacks saw.
static uint8_t*     g_shadow;
static unsigned int g_pageFlushes;
static unsigned int g_entryFlushes;
static unsigned int g_encodeTableLevels[DMA_IOMMU_PAGE_TABLE_MAX_LEVELS];
static unsigned int g_isTableLevels[DMA_IOMMU_PAGE_TABLE_MAX_LEVELS];
static unsigned int g_encodeLeafCalls;
static unsigned int g_getAddressCalls;
static enum DMADirection g_lastLeafDirection;
static enum DMAIOMMUPageKind g_lastLeafKind;

SystemMachine_t* GetMachine(void) { return &g_machine; }
MemorySpace_t* GetDomainMemorySpace(void) { return &g_machine.SystemSpace; }
size_t GetMemorySpacePageSize(void) { return __PAGE; }

void SpinlockConstruct(Spinlock_t* lock) { memset(lock, 0, sizeof(*lock)); }
void SpinlockAcquireIrq(Spinlock_t* lock) { assert(atomic_exchange(&lock->Current, 1) == 0); }
void SpinlockReleaseIrq(Spinlock_t* lock) { assert(atomic_exchange(&lock->Current, 0) == 1); }

void* kmalloc(size_t size)
{
    void* result;

    g_heapCalls++;
    if (g_limitHeap) {
        if (g_heapBudget == 0) return NULL;
        g_heapBudget--;
    }
    result = malloc(size);
    assert(result != NULL);
    g_heapCount++;
    return result;
}

void kfree(void* pointer)
{
    if (pointer != NULL) {
        assert(g_heapCount != 0);
        g_heapCount--;
        free(pointer);
    }
}

void LogAppendMessage(enum OSSysLogLevel level, const char* format, ...)
{
    (void)level;
    (void)format;
}

oserr_t
MemorySpaceMap(MemorySpace_t* space, struct MemorySpaceMapOptions* options, vaddr_t* output)
{
    assert(space == &g_machine.SystemSpace && g_mapping.Address == NULL);
    g_mapping.Address = aligned_alloc(__PAGE, options->Length);
    assert(g_mapping.Address != NULL);
    g_mapping.Physical = options->PhysicalStart;
    g_mapping.Length = options->Length;
    memset(g_mapping.Address, 0xa5, options->Length);
    *output = (vaddr_t)g_mapping.Address;
    return OS_EOK;
}

oserr_t
MemorySpaceUnmap(MemorySpace_t* space, vaddr_t address, size_t length)
{
    assert(space == &g_machine.SystemSpace);
    assert((vaddr_t)g_mapping.Address == address && g_mapping.Length == length);
    free(g_mapping.Address);
    memset(&g_mapping, 0, sizeof(g_mapping));
    return OS_EOK;
}

oserr_t __real_SystemMemoryReleaseAllocation(struct SystemMemoryAllocation* allocation);
oserr_t
__wrap_SystemMemoryReleaseAllocation(struct SystemMemoryAllocation* allocation)
{
    return __real_SystemMemoryReleaseAllocation(allocation);
}

// The test format. Each callback checks its arguments and counts its calls,
// so the test sees which level the builder passed.
static uint64_t
__TestEncodeTable(uint64_t tableAddress, unsigned int level)
{
    assert((tableAddress & (__PAGE - 1)) == 0 && (tableAddress & ~__TEST_ADDRESS) == 0);
    assert(level + 1 < g_format->Levels);
    g_encodeTableLevels[level]++;
    return __TEST_TABLE | ((uint64_t)(level + 1) << __TEST_DEPTH_SHIFT) | tableAddress;
}

static uint64_t
__TestEncodeLeaf(uint64_t pageAddress, enum DMADirection direction, enum DMAIOMMUPageKind kind)
{
    uint64_t entry = pageAddress | __TEST_VALID;

    assert((pageAddress & (__PAGE - 1)) == 0);
    g_encodeLeafCalls++;
    g_lastLeafDirection = direction;
    g_lastLeafKind = kind;
    if (direction != DMAFromDevice) entry |= __TEST_READ;
    if (direction != DMAToDevice) entry |= __TEST_WRITE;
    if (kind == DMAIOMMUPageDeviceRegister) entry |= __TEST_DEVICE;
    return entry;
}

static bool
__TestIsTable(uint64_t entry, unsigned int level)
{
    assert(level + 1 < g_format->Levels);
    g_isTableLevels[level]++;
    return (entry & __TEST_TABLE) != 0 &&
           ((entry & __TEST_DEPTH_MASK) >> __TEST_DEPTH_SHIFT) == level + 1;
}

static uint64_t
__TestGetAddress(uint64_t entry)
{
    assert((entry & __TEST_TABLE) != 0);
    g_getAddressCalls++;
    return entry & __TEST_ADDRESS;
}

static const DMAIOMMUPageTableFormat_t g_test3 = { 3, __TestEncodeTable, __TestEncodeLeaf, __TestIsTable, __TestGetAddress };
static const DMAIOMMUPageTableFormat_t g_test5 = { 5, __TestEncodeTable, __TestEncodeLeaf, __TestIsTable, __TestGetAddress };
static const DMAIOMMUPageTableFormat_t g_test6 = { 6, __TestEncodeTable, __TestEncodeLeaf, __TestIsTable, __TestGetAddress };

// Compares one table page in memory with the shadow (what the IOMMU sees).
static void
__CheckPageFlushed(const DMAIOMMUMemoryBlock_t* block)
{
    uint64_t offset = block->PhysicalAddress - g_memory.Allocation.PhysicalBase;

    assert(block->Length == __PAGE && block->PhysicalAddress >= g_memory.Allocation.PhysicalBase);
    assert(offset <= g_memory.Allocation.Length - __PAGE);
    assert(block->VirtualAddress == (void*)(g_memory.Mapping + offset));
    assert(memcmp(block->VirtualAddress, g_shadow + offset, __PAGE) == 0);
}

// The flush contract: at every barrier and when a call returns, every byte of
// the root and of each linked table page has been passed to Flush.
static void
__CheckFlushed(void)
{
    element_t* element;

    if (!g_useFlush || g_table.Root.VirtualAddress == NULL) {
        return;
    }
    __CheckPageFlushed(&g_table.Root);
    for (element = g_table.Pages.head; element != NULL; element = element->next) {
        __CheckPageFlushed(&((struct __PageRecord*)element->value)->Block);
    }
}

static void __Barrier(void)
{
    g_barriers++;
    __CheckFlushed();
}

static void
__Fail(void* context, oserr_t status)
{
    assert(context == &g_unit);
    g_failures++;
    g_lastFailure = status;
}

// Copies the flushed bytes into the shadow. The builder flushes whole pages
// and single entries, always inside the pool.
static void
__Flush(void* context, const void* entries, size_t length)
{
    uintptr_t start = (uintptr_t)entries;
    uintptr_t base = (uintptr_t)g_memory.Mapping;

    assert(context == &g_unit && g_useFlush);
    assert(start >= base && length <= g_memory.Allocation.Length);
    assert(start - base <= g_memory.Allocation.Length - length);
    if (length == __PAGE) {
        assert(start % __PAGE == 0);
        g_pageFlushes++;
    } else {
        assert(length == sizeof(uint64_t) && start % sizeof(uint64_t) == 0);
        g_entryFlushes++;
    }
    memcpy(g_shadow + (start - base), entries, length);
}

// A poll that lets the walk continue for budget pages and then times out.
static oserr_t
__PollBudget(void* context)
{
    unsigned int* budget = context;

    if (*budget == 0) {
        return OS_ETIMEOUT;
    }
    (*budget)--;
    return OS_EOK;
}

static oserr_t
__PollStatus(void* context)
{
    return *(oserr_t*)context;
}

static void
__ResetCounters(void)
{
    g_barriers = 0;
    g_failures = 0;
    g_lastFailure = OS_EOK;
    g_pageFlushes = 0;
    g_entryFlushes = 0;
    g_encodeLeafCalls = 0;
    g_getAddressCalls = 0;
    memset(g_encodeTableLevels, 0, sizeof(g_encodeTableLevels));
    memset(g_isTableLevels, 0, sizeof(g_isTableLevels));
}

// Selects the format for the following tests.
static void
__UseFormat(const DMAIOMMUPageTableFormat_t* format, bool armBits, bool useFlush)
{
    g_format = format;
    g_armBits = armBits;
    g_useFlush = useFlush;
    g_poolBase = armBits ? __ARM_POOL_BASE : __TEST_POOL_BASE;
}

static oserr_t
__Create(DMAIOMMUPageTable_t* table)
{
    oserr_t status = DMAIOMMUPageTableCreate(table, &g_unit);

    __CheckFlushed();
    return status;
}

static oserr_t
__Write(DMAIOMMUPageTableMapping_t* mapping, DMAIOMMUPageTablePoll_t poll, void* context)
{
    oserr_t status = DMAIOMMUPageTableWriteLeaves(&g_table, mapping, poll, context);

    __CheckFlushed();
    return status;
}

static oserr_t
__Clear(DMAIOMMUPageTableMapping_t* mapping, DMAIOMMUPageTablePoll_t poll, void* context)
{
    oserr_t status = DMAIOMMUPageTableClearLeaves(&g_table, mapping, poll, context);

    __CheckFlushed();
    return status;
}

// Start a fresh pool, arena and table. The limits differ per test, so a mix-up
// between the device address limit and the physical limit is visible.
static void
__BeginPool(size_t arena, uint64_t addressLimit, uint64_t physicalLimit)
{
    size_t bytes = MemoryStackCalculateSize(__POOL / __PAGE);

    memset(&g_machine, 0, sizeof(g_machine));
    memset(&g_mapping, 0, sizeof(g_mapping));
    memset(&g_memory, 0, sizeof(g_memory));
    memset(&g_table, 0, sizeof(g_table));
    g_heapCount = 0;
    g_limitHeap = false;
    __ResetCounters();
    g_poolPages = __POOL / __PAGE;
    g_poolStorage = malloc(bytes);
    assert(g_poolStorage != NULL);
    SystemMemoryConstruct(&g_machine.PhysicalMemory, g_poolBase, __POOL, __PAGE, 0);
    assert(SystemMemoryInitializeDeviceRegion(&g_machine.PhysicalMemory,
        g_poolBase, __POOL, false, g_poolStorage, bytes) == OS_EOK);
    assert(DMAIOMMUMemoryInitialize(&g_memory, arena, __LIMIT_52) == OS_EOK);
    assert(g_memory.Allocation.PhysicalBase >= g_poolBase);

    // The IOMMU has not seen anything yet. Unflushed table bytes then differ.
    g_shadow = malloc(g_memory.Allocation.Length);
    assert(g_shadow != NULL);
    memset(g_shadow, 0x5a, g_memory.Allocation.Length);

    memset(&g_unit, 0, sizeof(g_unit));
    g_unit.Context = &g_unit;
    g_unit.UnitAddress = 0x9000000;
    g_unit.Format = g_format;
    g_unit.Memory = &g_memory;
    g_unit.AddressLimit = addressLimit;
    g_unit.PhysicalLimit = physicalLimit;
    g_unit.Barrier = __Barrier;
    g_unit.Fail = __Fail;
    g_unit.Flush = g_useFlush ? __Flush : NULL;
    assert(__Create(&g_table) == OS_EOK);
    assert(g_memory.BlockCount == 1 && g_table.MappingCount == 0 && g_table.Pages.count == 0);
    assert(g_failures == 0 && g_barriers == 0);
    assert(g_pageFlushes == (g_useFlush ? 1U : 0U) && g_entryFlushes == 0);
    g_heapBaseline = g_heapCount;
}

static void
__Begin(uint64_t addressLimit, uint64_t physicalLimit)
{
    __BeginPool(__ARENA, addressLimit, physicalLimit);
}

// Everything the test took from the arena, the heap and the pool must be back.
static void
__End(void)
{
    assert(DMAIOMMUPageTableDestroy(&g_table) == OS_EOK);
    assert(g_memory.BlockCount == 0 && g_failures == 0);
    assert(DMAIOMMUMemoryDestroy(&g_memory) == OS_EOK);
    assert(MemoryStackFreeBlockCount(&g_machine.PhysicalMemory.DeviceMemory.Stack) == g_poolPages);
    assert(g_heapCount == 0 && g_mapping.Address == NULL);
    free(g_poolStorage);
    free(g_shadow);
    g_shadow = NULL;
}

// The highest device address the current format translates.
static uint64_t
__FormatLimit(void)
{
    switch (g_format->Levels) {
        case 3: return __LIMIT_39;
        case 4: return __LIMIT_48;
        case 5: return __LIMIT_57;
        default: return __LIMIT_64;
    }
}

static DMAIOMMUMappingConfig_t
__Config(uint64_t address, uint64_t length, const SHMSG_t* extents, int count)
{
    DMAIOMMUMappingConfig_t config = { .DeviceAddress = address, .Length = length,
        .Direction = DMABidirectional, .Extents = extents, .ExtentCount = count };

    return config;
}

// Expected table entry for a table page at depth, written by hand per format.
static uint64_t
__TableEntry(uint64_t physical, unsigned int depth)
{
    if (g_armBits) {
        return physical | 3ULL;
    }
    return __TEST_TABLE | ((uint64_t)(depth + 1) << __TEST_DEPTH_SHIFT) | physical;
}

// Expected leaf entry for a page, written by hand per format and direction.
static uint64_t
__LeafEntry(uint64_t physical, enum DMADirection direction)
{
    switch (direction) {
        case DMAToDevice:
            return physical | (g_armBits ? (__ARM_LEAF | __ARM_READ) : (__TEST_VALID | __TEST_READ));
        case DMAFromDevice:
            return physical | (g_armBits ? (__ARM_LEAF | __ARM_WRITE) : (__TEST_VALID | __TEST_WRITE));
        default:
            return physical | (g_armBits ? (__ARM_LEAF | __ARM_READ | __ARM_WRITE) :
                                           (__TEST_VALID | __TEST_READ | __TEST_WRITE));
    }
}

// Follows a table entry found at depth without using the format callbacks.
static volatile uint64_t*
__NextTable(uint64_t entry, unsigned int depth)
{
    uint64_t physical;

    if (g_armBits) {
        assert((entry & 3) == 3);
        physical = entry & 0x0000FFFFFFFFF000ULL;
    } else {
        assert((entry & __TEST_TABLE) != 0);
        assert(((entry & __TEST_DEPTH_MASK) >> __TEST_DEPTH_SHIFT) == depth + 1);
        physical = entry & __TEST_ADDRESS;
    }
    assert(entry == __TableEntry(physical, depth));
    assert(physical >= g_memory.Allocation.PhysicalBase);
    assert(physical - g_memory.Allocation.PhysicalBase <= g_memory.Allocation.Length - __PAGE);
    return (volatile uint64_t*)(g_memory.Mapping + (physical - g_memory.Allocation.PhysicalBase));
}

// The index bits of each depth, written out per level count. They are not
// computed, so a wrong shift in the builder cannot hide in the test.
static const unsigned int*
__Shifts(void)
{
    static const unsigned int levels3[] = { 30, 21, 12 };
    static const unsigned int levels4[] = { 39, 30, 21, 12 };
    static const unsigned int levels5[] = { 48, 39, 30, 21, 12 };
    static const unsigned int levels6[] = { 57, 48, 39, 30, 21, 12 };

    switch (g_format->Levels) {
        case 3: return levels3;
        case 4: return levels4;
        case 5: return levels5;
        default: return levels6;
    }
}

// Read the leaf for a device address by walking the tables in the arena.
static uint64_t
__ReadLeaf(uint64_t deviceAddress)
{
    const unsigned int* shifts = __Shifts();
    volatile uint64_t*  table = g_table.Root.VirtualAddress;
    unsigned int        depth;

    for (depth = 0; depth + 1 < g_format->Levels; depth++) {
        table = __NextTable(table[(deviceAddress >> shifts[depth]) & 511], depth);
    }
    return table[(deviceAddress >> 12) & 511];
}

static void
__Reserve(DMAIOMMUPageTableMapping_t* mapping, const DMAIOMMUMappingConfig_t* config)
{
    memset(mapping, 0, sizeof(*mapping));
    assert(DMAIOMMUPageTableMappingReserve(&g_table, config, mapping) == OS_EOK);
}

static void
__Release(DMAIOMMUPageTableMapping_t* mapping)
{
    assert(DMAIOMMUPageTableMappingRelease(&g_table, mapping) == OS_EOK);
    assert(!DMAIOMMUPageTableMappingHoldsPages(mapping));
}

static void
__RejectMapping(const DMAIOMMUMappingConfig_t* config)
{
    DMAIOMMUPageTableMapping_t mapping;

    memset(&mapping, 0, sizeof(mapping));
    assert(DMAIOMMUPageTableMappingReserve(&g_table, config, &mapping) == OS_EINVALPARAMS);
    assert(!DMAIOMMUPageTableMappingHoldsPages(&mapping));
    assert(g_table.MappingCount == 0 && g_memory.BlockCount == 1 && g_failures == 0);
}

static void
__TestValidation(void)
{
    SHMSG_t                    good = { .Address = 0x100000, .Length = __PAGE };
    SHMSG_t                    extent;
    SHMSG_t                    pair[2];
    DMAIOMMUMappingConfig_t    config;
    DMAIOMMUPageTableMapping_t mapping;

    // The device limit is 48 bits and the physical limit is 36 bits.
    __Begin(__LIMIT_48, __LIMIT_36);
    __RejectMapping(NULL);
    config = __Config(0x2000, __PAGE, NULL, 1);
    __RejectMapping(&config);
    config = __Config(0x2000, __PAGE, &good, 0);
    __RejectMapping(&config);
    config = __Config(0x2000, __PAGE, &good, -1);
    __RejectMapping(&config);
    config = __Config(0x2000, 0, &good, 1);
    __RejectMapping(&config);
    config = __Config(0x2001, __PAGE, &good, 1);
    __RejectMapping(&config);
    config = __Config(0x2000, __PAGE + 1, &good, 1);
    __RejectMapping(&config);

    // Device range limits, including the last byte and wrap around.
    config = __Config(__LIMIT_48 + 1, __PAGE, &good, 1);
    __RejectMapping(&config);
    extent.Address = 0x100000;
    extent.Length = 2 * __PAGE;
    config = __Config(__LIMIT_48 + 1 - __PAGE, 2 * __PAGE, &extent, 1);
    __RejectMapping(&config);
    config = __Config(UINT64_MAX - __PAGE + 1, __PAGE, &good, 1);
    __RejectMapping(&config);

    config = __Config(0x2000, __PAGE, &good, 1);
    config.Direction = (enum DMADirection)99;
    __RejectMapping(&config);
    config = __Config(0x2000, __PAGE, &good, 1);
    config.Kind = (enum DMAIOMMUPageKind)99;
    __RejectMapping(&config);

    // Extents are checked against the physical limit, not the device limit.
    extent = good;
    extent.Address = 0x100001;
    config = __Config(0x2000, __PAGE, &extent, 1);
    __RejectMapping(&config);
    extent = good;
    extent.Length = 0;
    __RejectMapping(&config);
    extent.Address = 0x100000;
    extent.Length = __PAGE + 1;
    __RejectMapping(&config);
    extent.Address = __LIMIT_36 + 1;
    extent.Length = __PAGE;
    __RejectMapping(&config);
    extent.Address = __LIMIT_36 + 1 - __PAGE;
    extent.Length = 2 * __PAGE;
    config = __Config(0x2000, 2 * __PAGE, &extent, 1);
    __RejectMapping(&config);
    extent.Address = UINT64_MAX - __PAGE + 1;
    extent.Length = __PAGE;
    config = __Config(0x2000, __PAGE, &extent, 1);
    __RejectMapping(&config);

    // The extents must cover the device range exactly.
    pair[0] = good;
    pair[1] = good;
    config = __Config(0x2000, __PAGE, pair, 2);
    __RejectMapping(&config);
    config = __Config(0x2000, 2 * __PAGE, pair, 1);
    __RejectMapping(&config);
    config = __Config(0x2000, 3 * __PAGE, pair, 2);
    __RejectMapping(&config);

    // The last device page and the last physical page are both accepted.
    extent.Address = __LIMIT_36 + 1 - __PAGE;
    extent.Length = __PAGE;
    config = __Config(__LIMIT_48 + 1 - __PAGE, __PAGE, &extent, 1);
    __Reserve(&mapping, &config);
    assert(mapping.SparePages.count == 3 && g_memory.BlockCount == 4 && g_table.MappingCount == 1);
    __Release(&mapping);
    assert(g_table.MappingCount == 0 && g_memory.BlockCount == 1);
    __End();
}

// One leaf at an address whose index differs at every depth. The indices are
// written by hand: the address is 8 << 12 plus 7 << 21, 6 << 30, 5 << 39,
// 4 << 48 and 2 << 57 as far as the level count reaches. Every table on the
// way must hold exactly one entry, at the expected index, and the format
// callbacks must see the depth of each table.
static void
__TestGeometry(const unsigned int* indices, uint64_t address)
{
    SHMSG_t                    extent = { .Address = 0x80000000, .Length = __PAGE };
    DMAIOMMUMappingConfig_t    config = __Config(address, __PAGE, &extent, 1);
    DMAIOMMUPageTableMapping_t mapping;
    volatile uint64_t*         table;
    unsigned int               unlimited = UINT_MAX;
    unsigned int               levels = g_format->Levels;
    unsigned int               depth;
    unsigned int               index;
    unsigned int               used;

    __Begin(__FormatLimit(), __LIMIT_48);
    __Reserve(&mapping, &config);
    assert((unsigned int)mapping.SparePages.count == levels - 1);
    assert(__Write(&mapping, __PollBudget, &unlimited) == OS_EOK);
    assert((unsigned int)g_table.Pages.count == levels - 1 && g_barriers == levels - 1);

    table = g_table.Root.VirtualAddress;
    for (depth = 0; depth < levels; depth++) {
        for (index = 0, used = 0; index < 512; index++) {
            if (table[index] != 0) {
                assert(index == indices[depth]);
                used++;
            }
        }
        assert(used == 1);
        if (depth + 1 < levels) {
            table = __NextTable(table[indices[depth]], depth);
        }
    }
    assert(table[indices[levels - 1]] == __LeafEntry(0x80000000, DMABidirectional));
    if (!g_armBits) {
        for (depth = 0; depth + 1 < levels; depth++) {
            assert(g_encodeTableLevels[depth] == 1 && g_isTableLevels[depth] == 1);
        }
        assert(g_getAddressCalls == levels - 1 && g_encodeLeafCalls == 1);
    }
    assert(__Clear(&mapping, __PollBudget, &unlimited) == OS_EOK);
    __Release(&mapping);
    __End();
}

static void
__TestAllGeometry(void)
{
    static const unsigned int indices3[] = { 6, 7, 8 };
    static const unsigned int indices4[] = { 5, 6, 7, 8 };
    static const unsigned int indices5[] = { 4, 5, 6, 7, 8 };
    static const unsigned int indices6[] = { 2, 4, 5, 6, 7, 8 };

    switch (g_format->Levels) {
        case 3: __TestGeometry(indices3, 0x180E08000ULL); break;
        case 4: __TestGeometry(indices4, 0x28180E08000ULL); break;
        case 5: __TestGeometry(indices5, 0x4028180E08000ULL); break;
        default: __TestGeometry(indices6, 0x404028180E08000ULL); break;
    }
}

// Writes and clears three pages that cross a 2 MiB boundary. That needs one
// table at each depth above the last two, and two leaf tables.
static void
__TestWalk(enum DMADirection direction)
{
    SHMSG_t                    extents[2] = { { .Address = 0x80000000, .Length = __PAGE },
                                              { .Address = 0x90000000, .Length = 2 * __PAGE } };
    DMAIOMMUMappingConfig_t    config = __Config(0x1FF000, 3 * __PAGE, extents, 2);
    DMAIOMMUPageTableMapping_t mapping;
    unsigned int               unlimited = UINT_MAX;
    unsigned int               levels = g_format->Levels;
    unsigned int               depth;

    config.Direction = direction;
    __Begin(__FormatLimit(), __LIMIT_48);
    __Reserve(&mapping, &config);
    assert((unsigned int)mapping.SparePages.count == levels && mapping.InstalledBytes == 0 && g_table.MappingCount == 1);
    assert(g_memory.BlockCount == 1 + levels);
    g_limitHeap = true;
    g_heapBudget = 0;
    assert(__Write(&mapping, __PollBudget, &unlimited) == OS_EOK);
    assert(mapping.InstalledBytes == 3 * __PAGE && mapping.SparePages.count == 0);
    assert((unsigned int)g_table.Pages.count == levels && g_barriers == levels);
    assert(__ReadLeaf(0x1FF000) == __LeafEntry(0x80000000ULL, direction));
    assert(__ReadLeaf(0x200000) == __LeafEntry(0x90000000ULL, direction));
    assert(__ReadLeaf(0x201000) == __LeafEntry(0x90001000ULL, direction));
    assert(__Clear(&mapping, __PollBudget, &unlimited) == OS_EOK);
    assert(mapping.InstalledBytes == 0 && (unsigned int)g_table.Pages.count == levels && g_barriers == levels);
    assert(__ReadLeaf(0x1FF000) == 0 && __ReadLeaf(0x200000) == 0 && __ReadLeaf(0x201000) == 0);

    // The test format saw every call with the depth of its table: one link
    // per depth, two leaf tables, and each write and clear walks every depth.
    if (!g_armBits) {
        for (depth = 0; depth + 2 < levels; depth++) {
            assert(g_encodeTableLevels[depth] == 1);
        }
        assert(g_encodeTableLevels[levels - 2] == 2);
        for (depth = 0; depth + 1 < levels; depth++) {
            assert(g_isTableLevels[depth] == 6);
        }
        assert(g_getAddressCalls == 6 * (levels - 1));
        assert(g_encodeLeafCalls == 3 && g_lastLeafDirection == direction && g_lastLeafKind == DMAIOMMUPageRam);
    }

    // Each linked page and the root are flushed whole. Each link, each leaf
    // write and each leaf clear flushes one entry.
    if (g_useFlush) {
        assert(g_pageFlushes == 1 + levels && g_entryFlushes == levels + 3 + 3);
    }
    __Release(&mapping);
    g_limitHeap = false;
    __End();
}

// One device register page that the device only writes, such as an
// interrupt doorbell. The builder passes the kind to the format, which marks
// the leaf as device memory. Nothing else about the walk changes.
static void
__TestDeviceRegisterLeaf(void)
{
    SHMSG_t                    extent = { .Address = 0x8090000, .Length = __PAGE };
    DMAIOMMUMappingConfig_t    config = __Config(0x100000, __PAGE, &extent, 1);
    DMAIOMMUPageTableMapping_t mapping;
    unsigned int               unlimited = UINT_MAX;

    config.Direction = DMAFromDevice;
    config.Kind = DMAIOMMUPageDeviceRegister;
    __Begin(__FormatLimit(), __LIMIT_48);
    __Reserve(&mapping, &config);
    assert(__Write(&mapping, __PollBudget, &unlimited) == OS_EOK);
    if (g_armBits) {
        assert(__ReadLeaf(0x100000) == (0x8090000ULL | __ARM_DEVICE_LEAF | __ARM_WRITE));
    } else {
        assert(__ReadLeaf(0x100000) == (0x8090000ULL | __TEST_VALID | __TEST_WRITE | __TEST_DEVICE));
        assert(g_encodeLeafCalls == 1 && g_lastLeafKind == DMAIOMMUPageDeviceRegister);
    }
    assert(__Clear(&mapping, __PollBudget, &unlimited) == OS_EOK);
    assert(__ReadLeaf(0x100000) == 0);
    __Release(&mapping);
    __End();
}

static void
__TestSharedPaths(void)
{
    SHMSG_t                    extent = { .Address = 0x80000000, .Length = __PAGE };
    SHMSG_t                    pair[2] = { { .Address = 0x90000000, .Length = __PAGE },
                                           { .Address = 0x91000000, .Length = __PAGE } };
    DMAIOMMUMappingConfig_t    first = __Config(0x1000, __PAGE, &extent, 1);
    DMAIOMMUMappingConfig_t    second = __Config(0x2000, __PAGE, &extent, 1);
    DMAIOMMUMappingConfig_t    overlap = __Config(0x0, 2 * __PAGE, pair, 2);
    DMAIOMMUPageTableMapping_t a;
    DMAIOMMUPageTableMapping_t b;
    DMAIOMMUPageTableMapping_t c;
    unsigned int               unlimited = UINT_MAX;
    unsigned int               path = g_format->Levels - 1;

    __Begin(__FormatLimit(), __LIMIT_48);
    __Reserve(&a, &first);
    __Reserve(&b, &second);
    __Reserve(&c, &overlap);
    assert(g_table.MappingCount == 3 && g_memory.BlockCount == 1 + 3 * path);
    assert(__Write(&a, __PollBudget, &unlimited) == OS_EOK);
    assert((unsigned int)g_table.Pages.count == path && g_barriers == path);

    // The second mapping finds every table in place and keeps its spare pages
    // until it is released.
    assert(__Write(&b, __PollBudget, &unlimited) == OS_EOK);
    assert((unsigned int)g_table.Pages.count == path && g_barriers == path && (unsigned int)b.SparePages.count == path);
    assert(__Clear(&b, __PollBudget, &unlimited) == OS_EOK);
    __Release(&b);
    assert(g_memory.BlockCount == 1 + 2 * path && g_table.MappingCount == 2);

    // The overlapping mapping writes its first page and stops at the second.
    // Clearing it removes only its own page.
    assert(__Write(&c, __PollBudget, &unlimited) == OS_EEXISTS);
    assert(c.InstalledBytes == __PAGE && g_failures == 0);
    assert(__ReadLeaf(0x0) == __LeafEntry(0x90000000ULL, DMABidirectional));
    assert(__Clear(&c, __PollBudget, &unlimited) == OS_EOK);
    assert(c.InstalledBytes == 0 && __ReadLeaf(0x0) == 0);
    assert(__ReadLeaf(0x1000) == __LeafEntry(0x80000000ULL, DMABidirectional));
    __Release(&c);
    assert(__Clear(&a, __PollBudget, &unlimited) == OS_EOK);
    __Release(&a);
    __End();
}

static void
__TestPoll(void)
{
    SHMSG_t                    extent = { .Address = 0x80000000, .Length = 8 * __PAGE };
    DMAIOMMUMappingConfig_t    config = __Config(0x10000, 8 * __PAGE, &extent, 1);
    DMAIOMMUPageTableMapping_t mapping;
    unsigned int               budget = 5;
    unsigned int               unlimited = UINT_MAX;
    oserr_t                    stop = OS_EDEVFAULT;

    __Begin(__FormatLimit(), __LIMIT_48);
    __Reserve(&mapping, &config);

    // A poll status is returned unchanged and stops the walk before a page.
    assert(__Write(&mapping, __PollStatus, &stop) == OS_EDEVFAULT);
    assert(mapping.InstalledBytes == 0 && g_table.Pages.count == 0);
    assert(__Write(&mapping, __PollBudget, &budget) == OS_ETIMEOUT);
    assert(mapping.InstalledBytes == 5 * __PAGE);

    // Clearing continues where the previous call stopped.
    budget = 2;
    assert(__Clear(&mapping, __PollBudget, &budget) == OS_ETIMEOUT);
    assert(mapping.InstalledBytes == 3 * __PAGE);
    assert(__ReadLeaf(0x10000 + 3 * __PAGE) == 0 && __ReadLeaf(0x10000 + 2 * __PAGE) != 0);
    assert(__Clear(&mapping, __PollStatus, &stop) == OS_EDEVFAULT);
    assert(mapping.InstalledBytes == 3 * __PAGE);
    assert(__Clear(&mapping, __PollBudget, &unlimited) == OS_EOK);
    assert(mapping.InstalledBytes == 0 && __ReadLeaf(0x10000) == 0);
    __Release(&mapping);
    __End();
}

// Damage one root entry. Clearing must fail the unit once and keep the leaf.
static void
__CorruptEntry(DMAIOMMUPageTableMapping_t* mapping, uint64_t entry, unsigned int expectedFailures)
{
    volatile uint64_t* root = g_table.Root.VirtualAddress;
    unsigned int       unlimited = UINT_MAX;
    uint64_t           saved = root[0];

    root[0] = entry;
    assert(DMAIOMMUPageTableClearLeaves(&g_table, mapping, __PollBudget, &unlimited) == OS_EUNKNOWN);
    assert(g_failures == expectedFailures && g_lastFailure == OS_EUNKNOWN);
    assert(mapping->InstalledBytes == __PAGE);
    root[0] = saved;
}

static void
__TestCorruptTables(void)
{
    SHMSG_t                    extent = { .Address = 0x80000000, .Length = __PAGE };
    DMAIOMMUMappingConfig_t    config = __Config(0x1000, __PAGE, &extent, 1);
    DMAIOMMUPageTableMapping_t mapping;
    unsigned int               unlimited = UINT_MAX;
    uint64_t                   table;
    uint64_t                   below;
    uint64_t                   above;
    unsigned int               failures = 0;

    __Begin(__FormatLimit(), __LIMIT_48);
    __Reserve(&mapping, &config);
    assert(__Write(&mapping, __PollBudget, &unlimited) == OS_EOK);
    table = ((volatile uint64_t*)g_table.Root.VirtualAddress)[0];
    below = g_memory.Allocation.PhysicalBase - __PAGE;
    above = g_memory.Allocation.PhysicalBase + g_memory.Allocation.Length;

    // An empty entry, an entry of the wrong type, and table links that point
    // below and above the pool.
    __CorruptEntry(&mapping, 0, ++failures);
    if (g_armBits) {
        __CorruptEntry(&mapping, (table & ~3ULL) | 1ULL, ++failures);
    } else {
        __CorruptEntry(&mapping, table & ~__TEST_TABLE, ++failures);
        __CorruptEntry(&mapping, (table & ~__TEST_DEPTH_MASK) | (2ULL << __TEST_DEPTH_SHIFT), ++failures);
    }
    __CorruptEntry(&mapping, __TableEntry(below, 0), ++failures);
    __CorruptEntry(&mapping, __TableEntry(above, 0), ++failures);
    g_failures = 0;
    assert(__Clear(&mapping, __PollBudget, &unlimited) == OS_EOK);
    __Release(&mapping);
    __End();
}

// Reserves a mapping that is too large for the pool. It must be refused
// before any page record is allocated.
static void
__RejectTooLarge(const DMAIOMMUMappingConfig_t* config)
{
    DMAIOMMUPageTableMapping_t mapping;
    size_t                     heapCalls = g_heapCalls;

    memset(&mapping, 0, sizeof(mapping));
    assert(DMAIOMMUPageTableMappingReserve(&g_table, config, &mapping) == OS_EOOM);
    assert(g_heapCalls == heapCalls);
    assert(!DMAIOMMUPageTableMappingHoldsPages(&mapping) && g_memory.BlockCount == 1);
    assert(g_table.MappingCount == 0 && g_failures == 0);
}

static void
__TestReservationLimits(void)
{
    SHMSG_t                    huge = { .Address = 0x100000000ULL, .Length = 0x60000000ULL };
    SHMSG_t                    extent = { .Address = 0x80000000, .Length = 2 * __PAGE };
    SHMSG_t                    pages511 = { .Address = 0x100000000ULL, .Length = 511ULL * 0x200000ULL };
    SHMSG_t                    pages510 = { .Address = 0x100000000ULL, .Length = 510ULL * 0x200000ULL };
    SHMSG_t                    pages298 = { .Address = 0x100000000ULL, .Length = 298ULL * 0x200000ULL };
    DMAIOMMUMappingConfig_t    tooLarge = __Config(0, 0x60000000ULL, &huge, 1);
    DMAIOMMUMappingConfig_t    needsFour = __Config(0x1FF000, 2 * __PAGE, &extent, 1);
    DMAIOMMUMappingConfig_t    needs513 = __Config(0, pages511.Length, &pages511, 1);
    DMAIOMMUMappingConfig_t    needs512 = __Config(0, pages510.Length, &pages510, 1);
    DMAIOMMUMappingConfig_t    needs300 = __Config(0, pages298.Length, &pages298, 1);
    DMAIOMMUPageTableMapping_t mapping;
    DMAIOMMUMemoryBlock_t      block;
    size_t                     heapCalls;

    // More table pages than the whole arena holds are rejected up front,
    // before any page record is allocated. A 2 MiB pool holds 512 pages.
    // With 4 levels, 511 leaf tables need 513 pages and 510 need 512.
    __Begin(__LIMIT_48, __LIMIT_48);
    assert(g_memory.PageCount == 512);
    __RejectTooLarge(&tooLarge);
    __RejectTooLarge(&needs513);

    // 512 pages pass the bound, then the pool (511 free pages) runs out.
    memset(&mapping, 0, sizeof(mapping));
    heapCalls = g_heapCalls;
    assert(DMAIOMMUPageTableMappingReserve(&g_table, &needs512, &mapping) == OS_EOOM);
    assert(g_heapCalls == heapCalls + 512);
    assert(!DMAIOMMUPageTableMappingHoldsPages(&mapping) && g_memory.BlockCount == 1);
    assert(g_table.MappingCount == 0 && g_failures == 0 && g_heapCount == g_heapBaseline);

    // The mapping counter cannot wrap.
    g_table.MappingCount = UINT32_MAX;
    memset(&mapping, 0, sizeof(mapping));
    assert(DMAIOMMUPageTableMappingReserve(&g_table, &needsFour, &mapping) == OS_EOVERFLOW);
    assert(!DMAIOMMUPageTableMappingHoldsPages(&mapping) && g_memory.BlockCount == 1);
    g_table.MappingCount = 0;

    // The arena runs out after three of four pages. Nothing stays reserved
    // and a plain shortage is not a unit failure.
    assert(DMAIOMMUMemoryAllocate(&g_memory, 508 * __PAGE, 0, &block) == OS_EOK);
    memset(&mapping, 0, sizeof(mapping));
    assert(DMAIOMMUPageTableMappingReserve(&g_table, &needsFour, &mapping) == OS_EOOM);
    assert(!DMAIOMMUPageTableMappingHoldsPages(&mapping) && g_memory.BlockCount == 2);
    assert(g_table.MappingCount == 0 && g_failures == 0 && g_memory.State == DMAIOMMUMemoryReady);
    assert(DMAIOMMUMemoryFree(&g_memory, &block) == OS_EOK);

    // The same shortage from the heap.
    g_limitHeap = true;
    g_heapBudget = 2;
    memset(&mapping, 0, sizeof(mapping));
    assert(DMAIOMMUPageTableMappingReserve(&g_table, &needsFour, &mapping) == OS_EOOM);
    assert(!DMAIOMMUPageTableMappingHoldsPages(&mapping) && g_memory.BlockCount == 1);
    assert(g_table.MappingCount == 0 && g_failures == 0 && g_heapCount == g_heapBaseline);
    g_limitHeap = false;
    __End();

    // The bound follows the size of the pool. A 1 MiB pool holds 256 pages,
    // so a mapping that needs 300 is refused before any allocation.
    __BeginPool(__ARENA / 2, __LIMIT_48, __LIMIT_48);
    assert(g_memory.PageCount == 256);
    __RejectTooLarge(&needs300);
    __End();
}

static void
__TestFailedArena(void)
{
    SHMSG_t                    extent = { .Address = 0x80000000, .Length = __PAGE };
    DMAIOMMUMappingConfig_t    config = __Config(0x1000, __PAGE, &extent, 1);
    DMAIOMMUPageTableMapping_t mapping;
    DMAIOMMUPageTable_t        other;

    __Begin(__FormatLimit(), __LIMIT_48);

    // A failed arena fails the table creation and the reservation once each.
    g_memory.State = DMAIOMMUMemoryFailed;
    memset(&other, 0, sizeof(other));
    assert(DMAIOMMUPageTableCreate(&other, &g_unit) == OS_ECANCELLED);
    assert(g_failures == 1 && g_lastFailure == OS_ECANCELLED);
    memset(&mapping, 0, sizeof(mapping));
    assert(DMAIOMMUPageTableMappingReserve(&g_table, &config, &mapping) == OS_ECANCELLED);
    assert(g_failures == 2 && !DMAIOMMUPageTableMappingHoldsPages(&mapping) && g_table.MappingCount == 0);
    g_memory.State = DMAIOMMUMemoryReady;
    g_failures = 0;

    // Pages that cannot be returned stay in the mapping for a later retry,
    // and the unit is failed so nobody reuses the arena.
    __Reserve(&mapping, &config);
    g_memory.State = DMAIOMMUMemoryFailed;
    assert(DMAIOMMUPageTableMappingRelease(&g_table, &mapping) == OS_ECANCELLED);
    assert(g_failures == 1 && g_lastFailure == OS_ECANCELLED);
    assert(DMAIOMMUPageTableMappingHoldsPages(&mapping) && g_table.MappingCount == 1);
    assert(DMAIOMMUPageTableDestroy(&g_table) == OS_ECANCELLED);
    assert(g_failures == 2);
    g_memory.State = DMAIOMMUMemoryReady;
    g_failures = 0;
    __Release(&mapping);

    // Releasing a mapping that was never reserved is a bookkeeping error.
    memset(&mapping, 0, sizeof(mapping));
    list_construct(&mapping.SparePages);
    assert(DMAIOMMUPageTableMappingRelease(&g_table, &mapping) == OS_EUNKNOWN);
    assert(g_failures == 1 && g_lastFailure == OS_EUNKNOWN);
    g_failures = 0;
    __End();
}

// Creates a table with a format that the builder must refuse. Nothing may be
// allocated and the unit must stay healthy.
static void
__RejectFormat(const DMAIOMMUPageTableFormat_t* format)
{
    DMAIOMMUPageTable_t other;
    size_t              blocks = g_memory.BlockCount;

    g_unit.Format = format;
    memset(&other, 0, sizeof(other));
    assert(DMAIOMMUPageTableCreate(&other, &g_unit) == OS_EINVALPARAMS);
    assert(g_memory.BlockCount == blocks && g_failures == 0 && other.Root.Length == 0);
    g_unit.Format = g_format;
}

// Accepts a format at the edge of the supported level counts.
static void
__AcceptFormat(const DMAIOMMUPageTableFormat_t* format)
{
    DMAIOMMUPageTable_t other;

    g_unit.Format = format;
    memset(&other, 0, sizeof(other));
    assert(DMAIOMMUPageTableCreate(&other, &g_unit) == OS_EOK);
    assert(DMAIOMMUPageTableDestroy(&other) == OS_EOK);
    g_unit.Format = g_format;
}

static void
__TestFormatValidation(void)
{
    DMAIOMMUPageTableFormat_t format = g_test3;

    __Begin(__LIMIT_39, __LIMIT_48);
    __RejectFormat(NULL);

    // 2 levels cover 30 bits. With a 30-bit address limit only the level
    // count can refuse them.
    format.Levels = 2;
    g_unit.AddressLimit = __LIMIT_30;
    __RejectFormat(&format);
    g_unit.AddressLimit = __LIMIT_39;
    format.Levels = 7;
    __RejectFormat(&format);
    format.Levels = 3;
    __AcceptFormat(&format);
    format.Levels = 6;
    __AcceptFormat(&format);
    format = g_test3;
    format.EncodeTable = NULL;
    __RejectFormat(&format);
    format = g_test3;
    format.EncodeLeaf = NULL;
    __RejectFormat(&format);
    format = g_test3;
    format.IsTable = NULL;
    __RejectFormat(&format);
    format = g_test3;
    format.GetAddress = NULL;
    __RejectFormat(&format);
    __End();
}

// Creates a table with the given format and address limit. The builder must
// accept the limit when the levels cover it and refuse it otherwise. A refusal
// allocates nothing and leaves the unit healthy.
static void
__CheckAddressLimit(const DMAIOMMUPageTableFormat_t* format, uint64_t addressLimit, bool accepted)
{
    uint64_t addressLimitBefore = g_unit.AddressLimit;

    g_unit.AddressLimit = addressLimit;
    if (accepted) {
        __AcceptFormat(format);
    } else {
        __RejectFormat(format);
    }
    g_unit.AddressLimit = addressLimitBefore;
}

// Levels levels cover 12 + 9 * Levels address bits. The largest limit they
// cover is accepted, and one above it is refused. 6 levels cover 66 bits, so
// they take every 64-bit limit.
static void
__TestAddressLimitFitsLevels(void)
{
    const DMAIOMMUPageTableFormat_t* arm4 = ArmSMMUStage2FormatGet(48);
    DMAIOMMUPageTableFormat_t        format4 = g_test3;

    format4.Levels = 4;
    __Begin(__LIMIT_39, __LIMIT_48);
    __CheckAddressLimit(&g_test3, __LIMIT_39, true);
    __CheckAddressLimit(&g_test3, __LIMIT_39 + 1, false);
    __CheckAddressLimit(&g_test3, __LIMIT_64, false);
    __CheckAddressLimit(&format4, __LIMIT_48, true);
    __CheckAddressLimit(&format4, __LIMIT_48 + 1, false);
    __CheckAddressLimit(arm4, __LIMIT_48, true);
    __CheckAddressLimit(arm4, __LIMIT_48 + 1, false);
    __CheckAddressLimit(&g_test5, __LIMIT_57, true);
    __CheckAddressLimit(&g_test5, __LIMIT_57 + 1, false);
    __CheckAddressLimit(&g_test6, __LIMIT_64, true);
    __End();
}

// Runs the same writes and clears without and with a Flush hook. Both runs
// must call Barrier the same number of times and leave the same entries.
static void
__TestFlushChangesNothing(void)
{
    SHMSG_t                    extent = { .Address = 0x80000000, .Length = 3 * __PAGE };
    DMAIOMMUMappingConfig_t    config = __Config(0x1FF000, 3 * __PAGE, &extent, 1);
    DMAIOMMUPageTableMapping_t mapping;
    unsigned int               unlimited = UINT_MAX;
    unsigned int               barriers[2];
    uint64_t                   leaves[2][3];
    int                        run;

    for (run = 0; run < 2; run++) {
        g_useFlush = run == 1;
        __Begin(__FormatLimit(), __LIMIT_48);
        __Reserve(&mapping, &config);
        assert(__Write(&mapping, __PollBudget, &unlimited) == OS_EOK);
        barriers[run] = g_barriers;
        leaves[run][0] = __ReadLeaf(0x1FF000);
        leaves[run][1] = __ReadLeaf(0x200000);
        leaves[run][2] = __ReadLeaf(0x201000);
        assert(g_pageFlushes == (g_useFlush ? 1U + g_format->Levels : 0U));
        assert(__Clear(&mapping, __PollBudget, &unlimited) == OS_EOK);
        assert(g_barriers == barriers[run]);
        __Release(&mapping);
        __End();
    }
    assert(barriers[0] == barriers[1] && barriers[0] == g_format->Levels);
    assert(memcmp(leaves[0], leaves[1], sizeof(leaves[0])) == 0);
    g_useFlush = false;
}

// Every test that does not depend on one format runs once per format.
static void
__RunFormat(const char* name, const DMAIOMMUPageTableFormat_t* format, bool armBits, bool useFlush)
{
    __UseFormat(format, armBits, useFlush);
    __TestAllGeometry();
    __TestWalk(DMABidirectional);
    __TestWalk(DMAToDevice);
    __TestWalk(DMAFromDevice);
    __TestDeviceRegisterLeaf();
    __TestSharedPaths();
    __TestPoll();
    __TestCorruptTables();
    __TestFlushChangesNothing();
    printf("IOMMU page tables: %s format with %u levels%s passed\n",
           name, format->Levels, useFlush ? " and a flush hook" : "");
}

int main(void)
{
    const DMAIOMMUPageTableFormat_t* arm3 = ArmSMMUStage2FormatGet(39);
    const DMAIOMMUPageTableFormat_t* arm4 = ArmSMMUStage2FormatGet(48);

    assert(arm3->Levels == 3 && arm4->Levels == 4);
    __RunFormat("Arm", arm3, true, false);
    __RunFormat("Arm", arm4, true, false);
    __RunFormat("Arm", arm4, true, true);
    __RunFormat("test", &g_test3, false, true);
    __RunFormat("test", &g_test3, false, false);
    __RunFormat("test", &g_test5, false, true);
    __RunFormat("test", &g_test6, false, true);

    // These tests check rules that do not depend on the format.
    __UseFormat(arm4, true, false);
    __TestValidation();
    __TestReservationLimits();
    __UseFormat(arm3, true, false);
    __TestFailedArena();
    __UseFormat(&g_test3, false, false);
    __TestFormatValidation();
    __TestAddressLimitFitsLevels();
    puts("IOMMU page tables: geometry, validation, leaves, shared paths, polling, corruption, flushes and failures passed");
    return 0;
}
