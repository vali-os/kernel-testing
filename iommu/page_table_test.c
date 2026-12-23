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
 * with two formats: the Arm stage 2 format (3 and 4 levels, and 3 levels with
 * a root of 2 or 8 joined pages) and a format made for this test (3, 5 and
 * 6 levels, and roots of 4 and 16 pages) whose entry bits differ from Arm's. A fake
 * unit counts barriers and failures, and a Flush hook copies flushed bytes
 * into a shadow of the pool, which stands for what a non-coherent IOMMU sees.
 */

#include <dma/iommu/page-table.h>
#include <arm64/stage2-format.h>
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
#define __LIMIT_32 0xFFFFFFFFULL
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

// 32-bit 2-level format bits: valid at bit 28, write at bit 29, size code in
// bits 31:30, PPN in bits 24:0 (25 bits -> 37-bit physical limit).
#define __TEST32_VALID      (1ULL << 28)
#define __TEST32_WRITE      (1ULL << 29)
#define __TEST32_SIZE_SHIFT 30U
#define __TEST32_SIZE_MASK  (3ULL << __TEST32_SIZE_SHIFT)
#define __TEST32_PPN_MASK   0x01FFFFFFULL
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

static const DMAIOMMUPageTableFormat_t g_test3 = {
    .Levels = 3, .EncodeTable = __TestEncodeTable, .EncodeLeaf = __TestEncodeLeaf,
    .IsTable = __TestIsTable, .GetAddress = __TestGetAddress };
static const DMAIOMMUPageTableFormat_t g_test5 = {
    .Levels = 5, .EncodeTable = __TestEncodeTable, .EncodeLeaf = __TestEncodeLeaf,
    .IsTable = __TestIsTable, .GetAddress = __TestGetAddress };
static const DMAIOMMUPageTableFormat_t g_test6 = {
    .Levels = 6, .EncodeTable = __TestEncodeTable, .EncodeLeaf = __TestEncodeLeaf,
    .IsTable = __TestIsTable, .GetAddress = __TestGetAddress };

// Test formats with a joined root: 3 levels with the largest root of 16 pages
// (43 bits), and 5 levels with a root of 4 pages (59 bits).
static const DMAIOMMUPageTableFormat_t g_test3Root16 = {
    .Levels = 3, .EncodeTable = __TestEncodeTable, .EncodeLeaf = __TestEncodeLeaf,
    .IsTable = __TestIsTable, .GetAddress = __TestGetAddress, .RootPageShift = 4 };
static const DMAIOMMUPageTableFormat_t g_test5Root4 = {
    .Levels = 5, .EncodeTable = __TestEncodeTable, .EncodeLeaf = __TestEncodeLeaf,
    .IsTable = __TestIsTable, .GetAddress = __TestGetAddress, .RootPageShift = 2 };

// 32-bit, 2-level, 10-bit format callbacks.
static uint64_t
__Test32EncodeTable(uint64_t tableAddress, unsigned int level)
{
    assert((tableAddress & (__PAGE - 1)) == 0 && ((tableAddress >> 12) & ~__TEST32_PPN_MASK) == 0);
    assert(level == 0);
    g_encodeTableLevels[level]++;
    return __TEST32_VALID | ((tableAddress >> 12) & __TEST32_PPN_MASK);
}

static uint64_t
__Test32EncodeLeafSized(uint64_t pageAddress, uint64_t pageSize,
                        enum DMADirection direction, enum DMAIOMMUPageKind kind)
{
    uint64_t sizeCode = 0;
    uint64_t entry;

    (void)kind;
    assert((pageAddress & (__PAGE - 1)) == 0 && ((pageAddress >> 12) & ~__TEST32_PPN_MASK) == 0);
    g_encodeLeafCalls++;
    g_lastLeafDirection = direction;
    g_lastLeafKind = kind;
    if (pageSize == 1048576ULL) {
        sizeCode = 2ULL;
    } else if (pageSize == 65536ULL) {
        sizeCode = 1ULL;
    } else {
        assert(pageSize == __PAGE);
    }
    entry = __TEST32_VALID | (sizeCode << __TEST32_SIZE_SHIFT) | ((pageAddress >> 12) & __TEST32_PPN_MASK);
    if (direction != DMAToDevice) {
        entry |= __TEST32_WRITE;
    }
    return entry;
}

static uint64_t
__Test32EncodeLeaf(uint64_t pageAddress, enum DMADirection direction, enum DMAIOMMUPageKind kind)
{
    return __Test32EncodeLeafSized(pageAddress, __PAGE, direction, kind);
}

static bool
__Test32IsTable(uint64_t entry, unsigned int level)
{
    assert(level == 0);
    g_isTableLevels[level]++;
    return (entry & __TEST32_VALID) != 0 && (entry & __TEST32_SIZE_MASK) != (3ULL << __TEST32_SIZE_SHIFT);
}

static uint64_t
__Test32GetAddress(uint64_t entry)
{
    assert((entry & __TEST32_VALID) != 0);
    g_getAddressCalls++;
    return (entry & __TEST32_PPN_MASK) << 12;
}

static uint64_t
__Test32OverflowEncodeLeaf(uint64_t pageAddress, enum DMADirection direction, enum DMAIOMMUPageKind kind)
{
    (void)pageAddress;
    (void)direction;
    (void)kind;
    return (1ULL << 32) | __TEST32_VALID;
}

static const DMAIOMMUPageTableFormat_t g_test32 = {
    .Levels = 2,
    .EncodeTable = __Test32EncodeTable,
    .EncodeLeaf = __Test32EncodeLeaf,
    .IsTable = __Test32IsTable,
    .GetAddress = __Test32GetAddress,
    .EntrySize = 4,
    .LevelBits = 10
};

static const DMAIOMMUPageTableFormat_t g_test32Sized = {
    .Levels = 2,
    .EncodeTable = __Test32EncodeTable,
    .EncodeLeaf = __Test32EncodeLeaf,
    .IsTable = __Test32IsTable,
    .GetAddress = __Test32GetAddress,
    .EntrySize = 4,
    .LevelBits = 10,
    .LeafSizeCount = 2,
    .LeafSizes = { 1048576ULL, 65536ULL },
    .EncodeLeafSized = __Test32EncodeLeafSized
};

// The size of the root of the current format: 4 KiB per joined page.
static size_t
__RootBytes(void)
{
    return (size_t)__PAGE << g_format->RootPageShift;
}

// Compares one table block in memory with the shadow (what the IOMMU sees).
// The root is __RootBytes() long and every other table is one page.
static void
__CheckBlockFlushed(const DMAIOMMUMemoryBlock_t* block, size_t length)
{
    uint64_t offset = block->PhysicalAddress - g_memory.Allocation.PhysicalBase;

    assert(block->Length == length && block->PhysicalAddress >= g_memory.Allocation.PhysicalBase);
    assert(offset <= g_memory.Allocation.Length - length);
    assert(block->VirtualAddress == (void*)(g_memory.Mapping + offset));
    assert(memcmp(block->VirtualAddress, g_shadow + offset, length) == 0);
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
    __CheckBlockFlushed(&g_table.Root, __RootBytes());
    for (element = g_table.Pages.head; element != NULL; element = element->next) {
        __CheckBlockFlushed(&((struct __PageRecord*)element->value)->Block, __PAGE);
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

// Copies the flushed bytes into the shadow. The builder flushes whole pages,
// the whole root in one call, and single entries, always inside the pool.
static void
__Flush(void* context, const void* entries, size_t length)
{
    uintptr_t start = (uintptr_t)entries;
    uintptr_t base = (uintptr_t)g_memory.Mapping;

    size_t    entryBytes = g_format->EntrySize == 0 ? sizeof(uint64_t) : g_format->EntrySize;

    assert(context == &g_unit && g_useFlush);
    assert(start >= base && length <= g_memory.Allocation.Length);
    assert(start - base <= g_memory.Allocation.Length - length);
    if (length == __PAGE || length == __RootBytes()) {
        assert(start % __PAGE == 0);
        g_pageFlushes++;
    } else {
        assert(length == entryBytes && start % entryBytes == 0);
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

// The highest device address the current format translates. A joined root
// adds one address bit per doubling of the root (40 bits for a 3-level walk
// with a root of 2 pages). The runs with a joined root stay below 64 bits.
static uint64_t
__FormatLimit(void)
{
    uint64_t limit;

    switch (g_format->Levels) {
        case 3: limit = __LIMIT_39; break;
        case 4: limit = __LIMIT_48; break;
        case 5: limit = __LIMIT_57; break;
        default: return __LIMIT_64;
    }
    return (limit << g_format->RootPageShift) | ((1ULL << g_format->RootPageShift) - 1);
}

// The number of root entries of the current format: 512 per joined page.
static unsigned int
__RootEntries(void)
{
    return 512U << g_format->RootPageShift;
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
        table = __NextTable(table[(deviceAddress >> shifts[depth]) & (depth == 0 ? __RootEntries() - 1 : 511)],
                            depth);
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
        for (index = 0, used = 0; index < (depth == 0 ? __RootEntries() : 512); index++) {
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

    // The second mapping finds every table in place, so its write gives all of
    // its spare pages back. The third mapping still holds its own.
    assert(__Write(&b, __PollBudget, &unlimited) == OS_EOK);
    assert((unsigned int)g_table.Pages.count == path && g_barriers == path && b.SparePages.count == 0);
    assert(g_memory.BlockCount == 1 + 2 * path);
    assert(__Clear(&b, __PollBudget, &unlimited) == OS_EOK);
    __Release(&b);
    assert(g_memory.BlockCount == 1 + 2 * path && g_table.MappingCount == 2);

    // The overlapping mapping writes its first page and stops at the second. It
    // is not fully written, so it keeps its spare pages. Clearing it removes
    // only its own page.
    assert(__Write(&c, __PollBudget, &unlimited) == OS_EEXISTS);
    assert(c.InstalledBytes == __PAGE && g_failures == 0);
    assert((unsigned int)c.SparePages.count == path && g_memory.BlockCount == 1 + 2 * path);
    assert(__ReadLeaf(0x0) == __LeafEntry(0x90000000ULL, DMABidirectional));
    assert(__Clear(&c, __PollBudget, &unlimited) == OS_EOK);
    assert(c.InstalledBytes == 0 && __ReadLeaf(0x0) == 0);
    assert(__ReadLeaf(0x1000) == __LeafEntry(0x80000000ULL, DMABidirectional));
    __Release(&c);
    assert(__Clear(&a, __PollBudget, &unlimited) == OS_EOK);
    __Release(&a);
    __End();
}

// Returns how many pages of the table memory pool are in use.
static size_t
__PoolPagesUsed(void)
{
    return g_memory.PageCount - MemoryStackFreeBlockCount(&g_memory.FreePages);
}

// Returns how many pages the root and the linked tables take.
static size_t
__TablePagesLinked(void)
{
    return __RootBytes() / __PAGE + (size_t)g_table.Pages.count;
}

// Small mappings that share one leaf table. After each full write the pool
// holds only the root and the linked tables, and the heap only their records.
// Clearing the mappings and writing them again takes nothing from the pool or
// the heap.
static void
__TestSparesReturned(void)
{
    SHMSG_t                    extents[16];
    DMAIOMMUMappingConfig_t    configs[16];
    DMAIOMMUPageTableMapping_t mappings[16];
    unsigned int               unlimited = UINT_MAX;
    unsigned int               path = g_format->Levels - 1;
    size_t                     heapCalls;
    int                        round;
    int                        i;

    __Begin(__FormatLimit(), __LIMIT_48);
    for (i = 0; i < 16; i++) {
        extents[i].Address = 0x80000000ULL + (uint64_t)i * 0x10000ULL;
        extents[i].Length = __PAGE;
        configs[i] = __Config(0x100000ULL + (uint64_t)i * __PAGE, __PAGE, &extents[i], 1);
        __Reserve(&mappings[i], &configs[i]);
        assert((unsigned int)mappings[i].SparePages.count == path);
        assert(__PoolPagesUsed() == __TablePagesLinked() + path);
        assert(__Write(&mappings[i], __PollBudget, &unlimited) == OS_EOK);
        assert(!DMAIOMMUPageTableMappingHoldsPages(&mappings[i]) && mappings[i].SparePages.count == 0);
        assert((unsigned int)g_table.Pages.count == path && __PoolPagesUsed() == __TablePagesLinked());
        assert(g_memory.BlockCount == 1 + path && g_heapCount == g_heapBaseline + path);
        assert(g_table.MappingCount == (uint32_t)i + 1);
    }

    // The first round clears and writes every mapping again. The second round
    // clears and releases them.
    heapCalls = g_heapCalls;
    for (round = 0; round < 2; round++) {
        for (i = 0; i < 16; i++) {
            assert(__Clear(&mappings[i], __PollBudget, &unlimited) == OS_EOK);
            assert(mappings[i].InstalledBytes == 0 && __ReadLeaf(configs[i].DeviceAddress) == 0);
            assert(__PoolPagesUsed() == __TablePagesLinked());
        }
        for (i = 0; i < 16; i++) {
            if (round == 0) {
                assert(__Write(&mappings[i], __PollBudget, &unlimited) == OS_EOK);
                assert(__ReadLeaf(configs[i].DeviceAddress) == __LeafEntry(extents[i].Address, DMABidirectional));
            } else {
                __Release(&mappings[i]);
            }
        }
        assert((unsigned int)g_table.Pages.count == path && __PoolPagesUsed() == __TablePagesLinked());
    }
    assert(g_heapCalls == heapCalls && g_table.MappingCount == 0 && g_failures == 0);
    __End();
}

// A write that stops early keeps the spare pages it has not used. That holds
// for a poll that stops the write and for a damaged table. The mapping can
// then be cleared and written again, or released.
static void
__TestStoppedWriteKeepsSpares(void)
{
    SHMSG_t                    extent = { .Address = 0x80000000, .Length = __PAGE };
    SHMSG_t                    three = { .Address = 0x90000000, .Length = 3 * __PAGE };
    DMAIOMMUMappingConfig_t    first = __Config(0x1000, __PAGE, &extent, 1);
    DMAIOMMUMappingConfig_t    crossing = __Config(0x1FF000, 3 * __PAGE, &three, 1);
    DMAIOMMUPageTableMapping_t a;
    DMAIOMMUPageTableMapping_t b;
    volatile uint64_t*         root;
    unsigned int               unlimited = UINT_MAX;
    unsigned int               budget;
    unsigned int               levels = g_format->Levels;
    uint64_t                   saved;

    __Begin(__FormatLimit(), __LIMIT_48);
    __Reserve(&a, &first);
    assert(__Write(&a, __PollBudget, &unlimited) == OS_EOK);

    // The crossing mapping reserves one page per level. The first mapping
    // already linked every table but the second leaf table, so the crossing
    // mapping uses one page when it writes its second leaf.
    __Reserve(&b, &crossing);
    assert((unsigned int)b.SparePages.count == levels);
    budget = 1;
    assert(__Write(&b, __PollBudget, &budget) == OS_ETIMEOUT);
    assert(b.InstalledBytes == __PAGE && (unsigned int)b.SparePages.count == levels);
    assert(__PoolPagesUsed() == __TablePagesLinked() + levels);
    assert(__Clear(&b, __PollBudget, &unlimited) == OS_EOK);
    assert((unsigned int)b.SparePages.count == levels);

    budget = 2;
    assert(__Write(&b, __PollBudget, &budget) == OS_ETIMEOUT);
    assert(b.InstalledBytes == 2 * __PAGE && (unsigned int)b.SparePages.count == levels - 1);
    assert(__PoolPagesUsed() == __TablePagesLinked() + levels - 1);
    assert(__Clear(&b, __PollBudget, &unlimited) == OS_EOK);
    assert((unsigned int)b.SparePages.count == levels - 1);

    // A damaged table stops the write before the first leaf.
    root = g_table.Root.VirtualAddress;
    saved = root[0];
    root[0] = __TableEntry(g_memory.Allocation.PhysicalBase - __PAGE, 0);
    assert(DMAIOMMUPageTableWriteLeaves(&g_table, &b, __PollBudget, &unlimited) == OS_EUNKNOWN);
    root[0] = saved;
    assert(g_failures == 1 && b.InstalledBytes == 0 && (unsigned int)b.SparePages.count == levels - 1);
    g_failures = 0;

    // A full write gives the rest back.
    assert(__Write(&b, __PollBudget, &unlimited) == OS_EOK);
    assert(b.InstalledBytes == 3 * __PAGE && b.SparePages.count == 0);
    assert(__PoolPagesUsed() == __TablePagesLinked());
    assert(__Clear(&b, __PollBudget, &unlimited) == OS_EOK);
    __Release(&b);

    // Releasing a mapping whose write stopped returns the pages it kept.
    __Reserve(&b, &crossing);
    budget = 2;
    assert(__Write(&b, __PollBudget, &budget) == OS_ETIMEOUT);
    assert((unsigned int)b.SparePages.count == levels);
    assert(__Clear(&b, __PollBudget, &unlimited) == OS_EOK);
    __Release(&b);
    assert(__PoolPagesUsed() == __TablePagesLinked());

    assert(__Clear(&a, __PollBudget, &unlimited) == OS_EOK);
    __Release(&a);
    __End();
}

// The pool refuses the spare pages after the last leaf is written. The write
// reports the error of the pool, the unit is marked failed, and the mapping
// keeps the pages. The leaves can still be cleared, and the release reports
// the same error for as long as the pool refuses the pages.
static void
__TestSparesNotReturned(void)
{
    SHMSG_t                    extent = { .Address = 0x80000000, .Length = __PAGE };
    DMAIOMMUMappingConfig_t    first = __Config(0x1000, __PAGE, &extent, 1);
    DMAIOMMUMappingConfig_t    second = __Config(0x2000, __PAGE, &extent, 1);
    DMAIOMMUPageTableMapping_t a;
    DMAIOMMUPageTableMapping_t b;
    unsigned int               unlimited = UINT_MAX;
    unsigned int               path = g_format->Levels - 1;

    __Begin(__FormatLimit(), __LIMIT_48);
    __Reserve(&a, &first);
    __Reserve(&b, &second);
    g_memory.State = DMAIOMMUMemoryFailed;

    // The first mapping uses all of its pages, so it has none to return.
    assert(__Write(&a, __PollBudget, &unlimited) == OS_EOK);
    assert(g_failures == 0 && a.SparePages.count == 0);

    assert(__Write(&b, __PollBudget, &unlimited) == OS_ECANCELLED);
    assert(g_failures == 1 && g_lastFailure == OS_ECANCELLED);
    assert(b.InstalledBytes == __PAGE && (unsigned int)b.SparePages.count == path);
    assert(DMAIOMMUPageTableMappingHoldsPages(&b) && g_table.MappingCount == 2);
    assert(__Clear(&b, __PollBudget, &unlimited) == OS_EOK);
    assert(b.InstalledBytes == 0 && __ReadLeaf(0x2000) == 0 && g_failures == 1);
    assert(DMAIOMMUPageTableMappingRelease(&g_table, &b) == OS_ECANCELLED);
    assert(g_failures == 2 && (unsigned int)b.SparePages.count == path && g_table.MappingCount == 2);

    g_memory.State = DMAIOMMUMemoryReady;
    g_failures = 0;
    __Release(&b);
    assert(__Clear(&a, __PollBudget, &unlimited) == OS_EOK);
    __Release(&a);
    __End();
}

// A network adapter maps 256 packet slots of 2 KiB, each through one page, and
// a disk behind the same unit then maps one page. All of them must fit in a
// pool of 512 pages. With 4 levels the slots alone reserve 768 pages over
// time, so this fails when installed mappings keep their spare pages.
static void
__TestManySmallMappings(void)
{
    static DMAIOMMUMappingConfig_t    configs[257];
    static DMAIOMMUPageTableMapping_t mappings[257];
    SHMSG_t                           extent = { .Address = 0x80000000, .Length = __PAGE };
    unsigned int                      unlimited = UINT_MAX;
    unsigned int                      path = g_format->Levels - 1;
    int                               i;

    __Begin(__FormatLimit(), __LIMIT_48);
    assert(g_memory.PageCount == 512);
    for (i = 0; i < 257; i++) {
        // The disk buffer is 2 MiB above the slots and needs its own leaf table.
        configs[i] = __Config(i < 256 ? 0xC000000ULL + (uint64_t)i * __PAGE : 0xC200000ULL,
                              __PAGE, &extent, 1);
        __Reserve(&mappings[i], &configs[i]);
        assert(__Write(&mappings[i], __PollBudget, &unlimited) == OS_EOK);
    }
    assert((unsigned int)g_table.Pages.count == path + 1 && g_table.MappingCount == 257);
    assert(__PoolPagesUsed() == __TablePagesLinked() && g_failures == 0);
    for (i = 0; i < 257; i++) {
        assert(__Clear(&mappings[i], __PollBudget, &unlimited) == OS_EOK);
        __Release(&mappings[i]);
    }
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

    // 1 level covers 21 bits (with 9-bit tables), so with a 21-bit limit only
    // the minimum level count can refuse it. 2 levels with 9-bit tables cover
    // 30 bits; with 4-byte 10-bit entries they cover 32 bits.
    format.Levels = 1;
    g_unit.AddressLimit = (1ULL << 21) - 1ULL;
    __RejectFormat(&format);
    g_unit.AddressLimit = __LIMIT_30;
    format.Levels = 2;
    __AcceptFormat(&format);
    g_unit.AddressLimit = __LIMIT_39;
    format.Levels = 7;
    __RejectFormat(&format);
    format.Levels = 3;
    __AcceptFormat(&format);
    format.Levels = 6;
    __AcceptFormat(&format);

    format = g_test3;
    format.EntrySize = 2;
    __RejectFormat(&format);
    format.EntrySize = 4;
    format.LevelBits = 9;
    __RejectFormat(&format);
    format.EntrySize = 8;
    format.LevelBits = 10;
    __RejectFormat(&format);
    format = g_test3;
    format.LevelBits = 8;
    __RejectFormat(&format);
    format.LevelBits = 11;
    __RejectFormat(&format);

    format = g_test32;
    format.LeafSizeCount = 3;
    __RejectFormat(&format);
    format = g_test32Sized;
    format.EncodeLeafSized = NULL;
    __RejectFormat(&format);
    format = g_test32Sized;
    format.LeafSizes[0] = 4096ULL;
    format.LeafSizeCount = 1;
    __RejectFormat(&format);
    format = g_test32Sized;
    format.LeafSizes[0] = 98304ULL;
    format.LeafSizeCount = 1;
    __RejectFormat(&format);
    format = g_test32Sized;
    format.LeafSizes[0] = 8ULL * 1024ULL * 1024ULL;
    format.LeafSizeCount = 1;
    __RejectFormat(&format);
    format = g_test32Sized;
    format.LeafSizes[0] = 65536ULL;
    format.LeafSizes[1] = 1048576ULL;
    __RejectFormat(&format);
    format = g_test32Sized;
    format.LeafSizes[1] = 1048576ULL;
    __RejectFormat(&format);
    format = g_test32Sized;
    format.LeafSizeCount = 1;
    format.LeafSizes[0] = 4194304ULL;
    g_unit.AddressLimit = __LIMIT_32;
    __AcceptFormat(&format);
    g_unit.AddressLimit = __LIMIT_39;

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
    const DMAIOMMUPageTableFormat_t* arm4 = ArmSMMUStage2FormatGet(48, 48);
    const DMAIOMMUPageTableFormat_t* arm40 = ArmSMMUStage2FormatGet(40, 40);
    const DMAIOMMUPageTableFormat_t* arm42 = ArmSMMUStage2FormatGet(42, 42);
    DMAIOMMUPageTableFormat_t        format4 = g_test3;
    DMAIOMMUPageTableFormat_t        root32 = g_test3;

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

    // A joined root adds RootPageShift bits: 12 + 9 * 3 + 1 = 40 bits for
    // a root of 2 pages, 42 bits for 8 pages and 43 bits for 16 pages. With
    // 5 levels and a root of 4 pages the walk covers 59 bits.
    __CheckAddressLimit(arm40, 0xFFFFFFFFFFULL, true);
    __CheckAddressLimit(arm40, 0xFFFFFFFFFFULL + 1, false);
    __CheckAddressLimit(arm42, 0x3FFFFFFFFFFULL, true);
    __CheckAddressLimit(arm42, 0x3FFFFFFFFFFULL + 1, false);
    __CheckAddressLimit(&g_test3Root16, 0x7FFFFFFFFFFULL, true);
    __CheckAddressLimit(&g_test3Root16, 0x7FFFFFFFFFFULL + 1, false);
    __CheckAddressLimit(&g_test5Root4, 0x7FFFFFFFFFFFFFFULL, true);
    __CheckAddressLimit(&g_test5Root4, 0x7FFFFFFFFFFFFFFULL + 1, false);
    __CheckAddressLimit(&g_test32, __LIMIT_32, true);
    __CheckAddressLimit(&g_test32, __LIMIT_32 + 1ULL, false);
    {
        DMAIOMMUPageTableFormat_t format2Level9 = g_test3;
        format2Level9.Levels = 2;
        __CheckAddressLimit(&format2Level9, __LIMIT_30, true);
        __CheckAddressLimit(&format2Level9, __LIMIT_30 + 1, false);
    }

    // A root of 32 pages is more than any hardware joins, whatever the limit.
    root32.RootPageShift = 5;
    __CheckAddressLimit(&root32, __LIMIT_30, false);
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

// Reads one leaf and expects status and entry. The read must change nothing:
// no table memory, no barrier, no flush, no failure, no allocation.
static void
__ExpectReadLeaf(uint64_t deviceAddress, oserr_t expectedStatus, uint64_t expectedEntry)
{
    size_t       heapCalls = g_heapCalls;
    size_t       blocks = g_memory.BlockCount;
    unsigned int barriers = g_barriers;
    unsigned int pageFlushes = g_pageFlushes;
    unsigned int entryFlushes = g_entryFlushes;
    unsigned int failures = g_failures;
    uint8_t*     before;
    uint64_t     entry = 0x5A5A5A5A5A5A5A5AULL;

    before = malloc(g_memory.Allocation.Length);
    assert(before != NULL);
    memcpy(before, (const void*)g_memory.Mapping, g_memory.Allocation.Length);
    assert(DMAIOMMUPageTableReadLeaf(&g_table, deviceAddress, &entry) == expectedStatus);
    assert(entry == expectedEntry);
    assert(memcmp(before, (const void*)g_memory.Mapping, g_memory.Allocation.Length) == 0);
    assert(g_heapCalls == heapCalls && g_memory.BlockCount == blocks && g_barriers == barriers);
    assert(g_pageFlushes == pageFlushes && g_entryFlushes == entryFlushes && g_failures == failures);
    free(before);
}

// An address whose table index differs at every depth, the one of
// __TestAllGeometry.
static uint64_t
__SpreadAddress(void)
{
    switch (g_format->Levels) {
        case 3: return 0x180E08000ULL;
        case 4: return 0x28180E08000ULL;
        case 5: return 0x4028180E08000ULL;
        default: return 0x404028180E08000ULL;
    }
}

// DMAIOMMUPageTableReadLeaf with installed leaves of each direction, one at
// an address whose index differs at every depth, an empty leaf, a table
// missing at the root and one level further down, the highest address and one
// above the limit, and a damaged path. The test format sees the depth of each
// table the read decodes.
static void
__TestReadLeaf(void)
{
    SHMSG_t                    extents[4] = { { .Address = 0x80000000, .Length = __PAGE },
                                              { .Address = 0x90000000, .Length = __PAGE },
                                              { .Address = 0xA0000000, .Length = __PAGE },
                                              { .Address = 0xB0000000, .Length = __PAGE } };
    DMAIOMMUMappingConfig_t    configs[4] = { __Config(0x1000, __PAGE, &extents[0], 1),
                                              __Config(0x2000, __PAGE, &extents[1], 1),
                                              __Config(0x3000, __PAGE, &extents[2], 1),
                                              __Config(__SpreadAddress(), __PAGE, &extents[3], 1) };
    const enum DMADirection    directions[4] = { DMAToDevice, DMAFromDevice, DMABidirectional, DMAToDevice };
    DMAIOMMUPageTableMapping_t mappings[4];
    unsigned int               unlimited = UINT_MAX;
    unsigned int               levels = g_format->Levels;
    unsigned int               depth;
    volatile uint64_t*         root;
    uint64_t                   saved;
    uint64_t                   below;

    __Begin(__FormatLimit(), __LIMIT_48);

    // An empty table has no leaf anywhere, up to the highest address.
    __ExpectReadLeaf(0x1000, OS_EOK, DMA_IOMMU_PAGE_TABLE_EMPTY);
    __ExpectReadLeaf(__FormatLimit(), OS_EOK, DMA_IOMMU_PAGE_TABLE_EMPTY);

    for (int i = 0; i < 4; i++) {
        configs[i].Direction = directions[i];
        __Reserve(&mappings[i], &configs[i]);
        assert(__Write(&mappings[i], __PollBudget, &unlimited) == OS_EOK);
    }

    // The leaves, each at an address inside its page.
    memset(g_isTableLevels, 0, sizeof(g_isTableLevels));
    __ExpectReadLeaf(0x1000, OS_EOK, __LeafEntry(0x80000000, DMAToDevice));
    if (!g_armBits) {
        for (depth = 0; depth + 1 < levels; depth++) {
            assert(g_isTableLevels[depth] == 1);
        }
    }
    __ExpectReadLeaf(0x2ABC, OS_EOK, __LeafEntry(0x90000000, DMAFromDevice));
    __ExpectReadLeaf(0x3FFF, OS_EOK, __LeafEntry(0xA0000000, DMABidirectional));
    __ExpectReadLeaf(__SpreadAddress() + 0x10, OS_EOK, __LeafEntry(0xB0000000, DMAToDevice));

    // An empty leaf in a leaf table that exists, a table missing one level
    // above the leaf table (another 2 MiB range), and one missing at the root.
    __ExpectReadLeaf(0x4000, OS_EOK, DMA_IOMMU_PAGE_TABLE_EMPTY);
    __ExpectReadLeaf(0x200000, OS_EOK, DMA_IOMMU_PAGE_TABLE_EMPTY);
    __ExpectReadLeaf(1ULL << __Shifts()[0], OS_EOK, DMA_IOMMU_PAGE_TABLE_EMPTY);

    // An address above the limit is refused, also when it would wrap onto a
    // mapped entry. The limit is lowered to 39 bits for the formats that
    // reach further.
    g_unit.AddressLimit = __LIMIT_39;
    __ExpectReadLeaf(__LIMIT_39 + 1 + 0x1000, OS_EINVALPARAMS, DMA_IOMMU_PAGE_TABLE_EMPTY);
    __ExpectReadLeaf(UINT64_MAX, OS_EINVALPARAMS, DMA_IOMMU_PAGE_TABLE_EMPTY);
    g_unit.AddressLimit = __FormatLimit();

    // A damaged root entry: of the wrong type, and links below the pool. The
    // read reports it and leaves the unit healthy.
    root = g_table.Root.VirtualAddress;
    saved = root[0];
    below = g_memory.Allocation.PhysicalBase - __PAGE;
    root[0] = g_armBits ? ((saved & ~3ULL) | 1ULL) : (saved & ~__TEST_TABLE);
    __ExpectReadLeaf(0x1000, OS_EUNKNOWN, DMA_IOMMU_PAGE_TABLE_EMPTY);
    root[0] = __TableEntry(below, 0);
    __ExpectReadLeaf(0x1000, OS_EUNKNOWN, DMA_IOMMU_PAGE_TABLE_EMPTY);
    root[0] = saved;

    // Cleared leaves read as empty, and the tables stay.
    for (int i = 0; i < 4; i++) {
        assert(__Clear(&mappings[i], __PollBudget, &unlimited) == OS_EOK);
        __Release(&mappings[i]);
    }
    __ExpectReadLeaf(0x1000, OS_EOK, DMA_IOMMU_PAGE_TABLE_EMPTY);
    __ExpectReadLeaf(0x3000, OS_EOK, DMA_IOMMU_PAGE_TABLE_EMPTY);
    __End();
}

// Counts the non-empty entries of the whole root.
static unsigned int
__RootEntriesUsed(void)
{
    volatile uint64_t* root = g_table.Root.VirtualAddress;
    unsigned int       used = 0;
    unsigned int       index;

    for (index = 0; index < __RootEntries(); index++) {
        if (root[index] != 0) {
            used++;
        }
    }
    return used;
}

// A root of several pages. The root is one block of 4 KiB per page, aligned
// to its size. A mapping of the last page below the first root page's reach
// and the first page above it (512 GiB for a 3-level walk) links root entries
// 511 and 512, which sit in different root pages, and reserves 4 pages in the
// worst case: 2 at depth 1 and 2 below them for 3 levels (one table more per
// depth for more levels). The last device page uses the last root entry.
static void
__TestJoinedRoot(void)
{
    const unsigned int*        shifts = __Shifts();
    uint64_t                   boundary = 512ULL << shifts[0];
    SHMSG_t                    extents[2] = { { .Address = 0x80000000, .Length = 2 * __PAGE },
                                              { .Address = 0x90000000, .Length = __PAGE } };
    DMAIOMMUMappingConfig_t    crossing = __Config(boundary - __PAGE, 2 * __PAGE, &extents[0], 1);
    DMAIOMMUMappingConfig_t    top = __Config(__FormatLimit() + 1 - __PAGE, __PAGE, &extents[1], 1);
    DMAIOMMUPageTableMapping_t mappings[2];
    volatile uint64_t*         root;
    unsigned int               unlimited = UINT_MAX;
    unsigned int               levels = g_format->Levels;

    assert(g_format->RootPageShift != 0);
    __Begin(__FormatLimit(), __LIMIT_48);
    root = g_table.Root.VirtualAddress;
    assert(g_table.Root.Length == __RootBytes() && g_table.Root.PhysicalAddress % __RootBytes() == 0);
    assert(g_memory.BlockCount == 1);
    assert(g_memory.BlockPages[(g_table.Root.PhysicalAddress - g_memory.Allocation.PhysicalBase) / __PAGE] ==
           (1U << g_format->RootPageShift));

    __Reserve(&mappings[0], &crossing);
    assert((unsigned int)mappings[0].SparePages.count == 2 * (levels - 1));
    assert(__Write(&mappings[0], __PollBudget, &unlimited) == OS_EOK);
    assert(root[511] != 0 && root[512] != 0 && __RootEntriesUsed() == 2);
    assert(__ReadLeaf(boundary - __PAGE) == __LeafEntry(0x80000000ULL, DMABidirectional));
    assert(__ReadLeaf(boundary) == __LeafEntry(0x80001000ULL, DMABidirectional));
    __ExpectReadLeaf(boundary + 0x10, OS_EOK, __LeafEntry(0x80001000ULL, DMABidirectional));
    __ExpectReadLeaf(boundary + __PAGE, OS_EOK, DMA_IOMMU_PAGE_TABLE_EMPTY);

    // Entry 0 of the first root page stays empty: the page at the boundary
    // did not wrap onto it.
    assert(root[0] == 0);
    __ExpectReadLeaf(0, OS_EOK, DMA_IOMMU_PAGE_TABLE_EMPTY);

    __Reserve(&mappings[1], &top);
    assert(__Write(&mappings[1], __PollBudget, &unlimited) == OS_EOK);
    assert(root[__RootEntries() - 1] != 0 && __RootEntriesUsed() == 3);
    __ExpectReadLeaf(__FormatLimit(), OS_EOK, __LeafEntry(0x90000000ULL, DMABidirectional));

    assert(__Clear(&mappings[1], __PollBudget, &unlimited) == OS_EOK);
    __Release(&mappings[1]);
    assert(__Clear(&mappings[0], __PollBudget, &unlimited) == OS_EOK);
    __Release(&mappings[0]);
    __ExpectReadLeaf(boundary, OS_EOK, DMA_IOMMU_PAGE_TABLE_EMPTY);
    __End();
}

// The root must be aligned to its own size even when the next free page of
// the pool is not. One page is taken after the first root, so the pages that
// follow it start at an address that is not a multiple of the root size.
static void
__TestJoinedRootAlignment(void)
{
    DMAIOMMUMemoryBlock_t block;
    DMAIOMMUPageTable_t   other;
    size_t                rootBytes = __RootBytes();

    __Begin(__FormatLimit(), __LIMIT_48);
    assert(DMAIOMMUMemoryAllocate(&g_memory, __PAGE, 0, &block) == OS_EOK);
    assert((block.PhysicalAddress + __PAGE) % rootBytes != 0);
    memset(&other, 0, sizeof(other));
    assert(DMAIOMMUPageTableCreate(&other, &g_unit) == OS_EOK);
    assert(other.Root.Length == rootBytes && other.Root.PhysicalAddress % rootBytes == 0);
    assert(g_memory.BlockCount == 3 && g_failures == 0);
    assert(DMAIOMMUPageTableDestroy(&other) == OS_EOK);
    assert(DMAIOMMUMemoryFree(&g_memory, &block) == OS_EOK);
    assert(g_memory.BlockCount == 1);
    __End();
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
    __TestSparesReturned();
    __TestStoppedWriteKeepsSpares();
    __TestSparesNotReturned();
    __TestManySmallMappings();
    __TestPoll();
    __TestCorruptTables();
    __TestFlushChangesNothing();
    __TestReadLeaf();
    if (format->RootPageShift != 0) {
        __TestJoinedRoot();
        __TestJoinedRootAlignment();
    }
    printf("IOMMU page tables: %s format with %u levels and a root of %u pages%s passed\n",
           name, format->Levels, 1U << format->RootPageShift, useFlush ? " and a flush hook" : "");
}

static uint32_t
__Read32Leaf(uint64_t deviceAddress)
{
    volatile uint32_t* root = g_table.Root.VirtualAddress;
    uint32_t           l1 = root[(deviceAddress >> 22) & 1023U];
    volatile uint32_t* leafTable;
    uint64_t           physical;

    assert((l1 & __TEST32_VALID) != 0);
    physical = (uint64_t)(l1 & __TEST32_PPN_MASK) << 12;
    assert(physical >= g_memory.Allocation.PhysicalBase);
    assert(physical - g_memory.Allocation.PhysicalBase <= g_memory.Allocation.Length - __PAGE);
    leafTable = (volatile uint32_t*)(g_memory.Mapping + (physical - g_memory.Allocation.PhysicalBase));
    return leafTable[(deviceAddress >> 12) & 1023U];
}

// Exercises 2-level, 10-bit, 4-byte page tables up to the 4 GiB boundary,
// verifying flush widths, adjacent 32-bit slot preservation, leaf reads,
// corruption handling and overflow protection.
static void
__Test32BitFormat(void)
{
    SHMSG_t                    extents[2] = {
        { .Address = 0x80000000ULL, .Length = __PAGE },
        { .Address = 0x81000000ULL, .Length = __PAGE }
    };
    SHMSG_t                    cross[1] = { { .Address = 0x90000000ULL, .Length = 2 * __PAGE } };
    SHMSG_t                    top[1] = { { .Address = 0xA0000000ULL, .Length = __PAGE } };
    DMAIOMMUMappingConfig_t    sparse = __Config(0x0ULL, __PAGE, &extents[0], 1);
    DMAIOMMUMappingConfig_t    third = __Config(0x2000ULL, __PAGE, &extents[1], 1);
    DMAIOMMUMappingConfig_t    boundary = __Config(0x3FF000ULL, 2 * __PAGE, cross, 1);
    DMAIOMMUMappingConfig_t    last = __Config(__LIMIT_32 + 1ULL - __PAGE, __PAGE, top, 1);
    DMAIOMMUPageTableMapping_t mappings[4];
    volatile uint32_t*         root;
    volatile uint32_t*         l2;
    uint64_t                   entry;
    unsigned int               unlimited = UINT_MAX;
    uint32_t                   saved;

    __UseFormat(&g_test32, false, true);
    g_poolBase = __ARM_POOL_BASE;
    __Begin(__LIMIT_32, (1ULL << 37) - 1ULL);

    __Reserve(&mappings[0], &sparse);
    __Reserve(&mappings[1], &third);
    __Reserve(&mappings[2], &boundary);
    __Reserve(&mappings[3], &last);
    assert(mappings[0].SparePages.count == 1 && mappings[2].SparePages.count == 2);

    third.Direction = DMAToDevice;
    assert(__Write(&mappings[0], __PollBudget, &unlimited) == OS_EOK);
    assert(__Write(&mappings[1], __PollBudget, &unlimited) == OS_EOK);
    assert(g_pageFlushes == 2 && g_entryFlushes == 3);

    // Adjacent 32-bit leaf slots must stay zero when index 0 and 2 are written.
    root = g_table.Root.VirtualAddress;
    assert((root[0] & __TEST32_VALID) != 0);
    l2 = (volatile uint32_t*)(g_memory.Mapping + (((uint64_t)(root[0] & __TEST32_PPN_MASK) << 12) -
                                                   g_memory.Allocation.PhysicalBase));
    assert(l2[0] == (__TEST32_VALID | __TEST32_WRITE | (0x80000000ULL >> 12)));
    assert(l2[1] == 0);
    assert(l2[2] == (__TEST32_VALID | (0x81000000ULL >> 12)));
    assert(l2[3] == 0);

    // Crossing the 4 MiB L2 boundary allocates L1[0] and L1[1], and top hits L1[1023], L2[1023].
    assert(__Write(&mappings[2], __PollBudget, &unlimited) == OS_EOK);
    assert(__Write(&mappings[3], __PollBudget, &unlimited) == OS_EOK);
    assert(root[0] != 0 && root[1] != 0 && root[1023] != 0);
    assert(__Read32Leaf(0x3FF000ULL) == (__TEST32_VALID | __TEST32_WRITE | (0x90000000ULL >> 12)));
    assert(__Read32Leaf(0x400000ULL) == (__TEST32_VALID | __TEST32_WRITE | (0x90001000ULL >> 12)));
    assert(__Read32Leaf(0xFFFFF000ULL) == (__TEST32_VALID | __TEST32_WRITE | (0xA0000000ULL >> 12)));

    assert(DMAIOMMUPageTableReadLeaf(&g_table, 0x1000ULL, &entry) == OS_EOK && entry == 0);
    assert(DMAIOMMUPageTableReadLeaf(&g_table, 0xFFFFF123ULL, &entry) == OS_EOK &&
           entry == (__TEST32_VALID | __TEST32_WRITE | (0xA0000000ULL >> 12)));
    assert(DMAIOMMUPageTableReadLeaf(&g_table, __LIMIT_32 + 1ULL, &entry) == OS_EINVALPARAMS && entry == 0);

    // Damaged 32-bit L1 entry returns OS_EUNKNOWN from ReadLeaf without failing the unit.
    saved = root[1023];
    root[1023] = (saved & ~(uint32_t)__TEST32_PPN_MASK) | 1U;
    assert(DMAIOMMUPageTableReadLeaf(&g_table, 0xFFFFF000ULL, &entry) == OS_EUNKNOWN && entry == 0);
    assert(g_failures == 0);
    root[1023] = saved;
    memcpy(g_shadow, g_table.Root.VirtualAddress, __PAGE);

    for (int i = 3; i >= 0; i--) {
        assert(__Clear(&mappings[i], __PollBudget, &unlimited) == OS_EOK);
        __Release(&mappings[i]);
    }
    assert(__Read32Leaf(0x0ULL) == 0 && __Read32Leaf(0xFFFFF000ULL) == 0);

    // Reject an EncodeLeaf value whose upper 32 bits are non-zero on a 4-byte table.
    {
        DMAIOMMUPageTableFormat_t badFormat = g_test32;
        DMAIOMMUPageTable_t        badTable = { 0 };
        DMAIOMMUMappingConfig_t    badConfig = __Config(0x0ULL, __PAGE, &extents[0], 1);
        DMAIOMMUPageTableMapping_t badMapping;

        badFormat.EncodeLeaf = __Test32OverflowEncodeLeaf;
        g_unit.Format = &badFormat;
        assert(DMAIOMMUPageTableCreate(&badTable, &g_unit) == OS_EOK);
        memset(&badMapping, 0, sizeof(badMapping));
        assert(DMAIOMMUPageTableMappingReserve(&badTable, &badConfig, &badMapping) == OS_EOK);
        assert(DMAIOMMUPageTableWriteLeaves(&badTable, &badMapping, __PollBudget, &unlimited) == OS_EUNKNOWN);
        assert(g_failures == 1 && g_lastFailure == OS_EUNKNOWN && badMapping.InstalledBytes == 0);
        g_failures = 0;
        assert(DMAIOMMUPageTableMappingRelease(&badTable, &badMapping) == OS_EOK);
        assert(DMAIOMMUPageTableDestroy(&badTable) == OS_EOK);
        g_unit.Format = &g_test32;
    }

    __End();
    puts("IOMMU page tables: 32-bit 2-level 10-bit format passed");
}

// Exercises large-page size-code hints (64 KiB and 1 MiB) across aligned runs,
// mixed tails, alignment mismatches, multi-extent boundaries and partial clears.
static void
__TestLargeLeafHints(void)
{
    SHMSG_t                    oneMeg = { .Address = 0x80000000ULL, .Length = 1048576ULL };
    SHMSG_t                    sixtyFourK = { .Address = 0x80010000ULL, .Length = 65536ULL };
    SHMSG_t                    mixed = { .Address = 0x800FC000ULL, .Length = 0x120000ULL };
    SHMSG_t                    misalignedPhys = { .Address = 0x80001000ULL, .Length = 1048576ULL };
    SHMSG_t                    subMegAligned64K = { .Address = 0x80020000ULL, .Length = 1048576ULL };
    SHMSG_t                    splitExtents[2] = {
        { .Address = 0x80000000ULL, .Length = 32768ULL },
        { .Address = 0x80008000ULL, .Length = 32768ULL }
    };
    SHMSG_t                    partialRun = { .Address = 0x80040000ULL, .Length = 65536ULL };
    DMAIOMMUMappingConfig_t    configs[6];
    DMAIOMMUPageTableMapping_t mappings[6];
    unsigned int               unlimited = UINT_MAX;
    unsigned int               budget = 4;

    __UseFormat(&g_test32Sized, false, true);
    g_poolBase = __ARM_POOL_BASE;
    __Begin(__LIMIT_32, (1ULL << 37) - 1ULL);

    // 0: pure 1 MiB aligned run -> every leaf gets size code 2.
    configs[0] = __Config(0x100000ULL, oneMeg.Length, &oneMeg, 1);
    // 1: pure 64 KiB aligned run -> every leaf gets size code 1.
    configs[1] = __Config(0x210000ULL, sixtyFourK.Length, &sixtyFourK, 1);
    // 2: single contiguous extent covering 4K prefix + 1 MiB + 64 KiB + 4K tail.
    configs[2] = __Config(0x4FC000ULL, mixed.Length, &mixed, 1);
    // 3: physical base off by 4 KiB from device 1 MiB alignment -> stays 4 KiB.
    configs[3] = __Config(0x700000ULL, misalignedPhys.Length, &misalignedPhys, 1);
    // 4: device and phys share 64 KiB alignment, differ in 1 MiB slot -> gets 64 KiB.
    configs[4] = __Config(0x810000ULL, subMegAligned64K.Length, &subMegAligned64K, 1);
    // 5: two adjacent 32 KiB extents -> not one extent, stays 4 KiB.
    configs[5] = __Config(0xA00000ULL, 65536ULL, splitExtents, 2);

    for (int i = 0; i < 6; i++) {
        __Reserve(&mappings[i], &configs[i]);
        assert(__Write(&mappings[i], __PollBudget, &unlimited) == OS_EOK);
    }

    for (uint64_t off = 0; off < 1048576ULL; off += __PAGE) {
        assert(((__Read32Leaf(0x100000ULL + off) & __TEST32_SIZE_MASK) >> __TEST32_SIZE_SHIFT) == 2U);
    }
    for (uint64_t off = 0; off < 65536ULL; off += __PAGE) {
        assert(((__Read32Leaf(0x210000ULL + off) & __TEST32_SIZE_MASK) >> __TEST32_SIZE_SHIFT) == 1U);
    }
    for (uint64_t addr = 0x4FC000ULL; addr < 0x500000ULL; addr += __PAGE) {
        assert(((__Read32Leaf(addr) & __TEST32_SIZE_MASK) >> __TEST32_SIZE_SHIFT) == 0U);
    }
    for (uint64_t addr = 0x500000ULL; addr < 0x600000ULL; addr += __PAGE) {
        assert(((__Read32Leaf(addr) & __TEST32_SIZE_MASK) >> __TEST32_SIZE_SHIFT) == 2U);
    }
    for (uint64_t addr = 0x600000ULL; addr < 0x610000ULL; addr += __PAGE) {
        assert(((__Read32Leaf(addr) & __TEST32_SIZE_MASK) >> __TEST32_SIZE_SHIFT) == 1U);
    }
    for (uint64_t addr = 0x610000ULL; addr < 0x61C000ULL; addr += __PAGE) {
        assert(((__Read32Leaf(addr) & __TEST32_SIZE_MASK) >> __TEST32_SIZE_SHIFT) == 0U);
    }
    for (uint64_t off = 0; off < 1048576ULL; off += __PAGE) {
        assert(((__Read32Leaf(0x700000ULL + off) & __TEST32_SIZE_MASK) >> __TEST32_SIZE_SHIFT) == 0U);
        assert(((__Read32Leaf(0x810000ULL + off) & __TEST32_SIZE_MASK) >> __TEST32_SIZE_SHIFT) == 1U);
    }
    for (uint64_t off = 0; off < 65536ULL; off += __PAGE) {
        assert(((__Read32Leaf(0xA00000ULL + off) & __TEST32_SIZE_MASK) >> __TEST32_SIZE_SHIFT) == 0U);
    }

    for (int i = 5; i >= 0; i--) {
        assert(__Clear(&mappings[i], __PollBudget, &unlimited) == OS_EOK);
        __Release(&mappings[i]);
    }

    // Partial install interrupting mid-64 KiB run still clears cleanly back to 0.
    {
        DMAIOMMUMappingConfig_t    partialConfig = __Config(0xB40000ULL, partialRun.Length, &partialRun, 1);
        DMAIOMMUPageTableMapping_t partial;

        __Reserve(&partial, &partialConfig);
        assert(__Write(&partial, __PollBudget, &budget) == OS_ETIMEOUT);
        assert(partial.InstalledBytes == 4 * __PAGE);
        assert(((__Read32Leaf(0xB40000ULL) & __TEST32_SIZE_MASK) >> __TEST32_SIZE_SHIFT) == 1U);
        assert(__Clear(&partial, __PollBudget, &unlimited) == OS_EOK);
        assert(partial.InstalledBytes == 0 && __Read32Leaf(0xB40000ULL) == 0);
        __Release(&partial);
    }

    __End();
    puts("IOMMU page tables: large-page size-code hints passed");
}

int main(void)
{
    const DMAIOMMUPageTableFormat_t* arm3 = ArmSMMUStage2FormatGet(39, 39);
    const DMAIOMMUPageTableFormat_t* arm4 = ArmSMMUStage2FormatGet(48, 48);
    const DMAIOMMUPageTableFormat_t* arm40 = ArmSMMUStage2FormatGet(40, 40);
    const DMAIOMMUPageTableFormat_t* arm42 = ArmSMMUStage2FormatGet(42, 42);

    assert(arm3->Levels == 3 && arm4->Levels == 4);
    assert(arm3->RootPageShift == 0 && arm4->RootPageShift == 0);
    assert(arm40->Levels == 3 && arm40->RootPageShift == 1);
    assert(arm42->Levels == 3 && arm42->RootPageShift == 3);
    __RunFormat("Arm", arm3, true, false);
    __RunFormat("Arm", arm4, true, false);
    __RunFormat("Arm", arm4, true, true);
    __RunFormat("Arm", arm40, true, false);
    __RunFormat("Arm", arm40, true, true);
    __RunFormat("Arm", arm42, true, true);
    __RunFormat("test", &g_test3, false, true);
    __RunFormat("test", &g_test3, false, false);
    __RunFormat("test", &g_test5, false, true);
    __RunFormat("test", &g_test6, false, true);
    __RunFormat("test", &g_test3Root16, false, true);
    __RunFormat("test", &g_test5Root4, false, false);

    // These tests check rules that do not depend on the format.
    __UseFormat(arm4, true, false);
    __TestValidation();
    __TestReservationLimits();
    __UseFormat(arm3, true, false);
    __TestFailedArena();
    __UseFormat(&g_test3, false, false);
    __TestFormatValidation();
    __TestAddressLimitFitsLevels();
    __Test32BitFormat();
    __TestLargeLeafHints();
    puts("IOMMU page tables: geometry, validation, leaves, shared paths, spare pages, polling, corruption, flushes, leaf reads and failures passed");
    return 0;
}
