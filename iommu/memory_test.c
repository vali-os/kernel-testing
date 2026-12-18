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
 * IOMMU Table Memory Tests
 * Checks arena lifetime, block bookkeeping and the size limits with the real
 * kernel allocators.
 */

#include <dma/iommu/memory.h>
#include <assert.h>
#include <log.h>
#include <machine.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define __PAGE  4096U
#define __POOL  (4U * 1024U * 1024U)

// A 2 MiB arena of 512 pages. Two of them fit in __POOL.
#define __ARENA (2U * 1024U * 1024U)

struct __Mapping {
    paddr_t Physical;
    void*   Address;
    size_t  Length;
};

static SystemMachine_t  g_machine;
static struct __Mapping g_mappings[4];
static void*            g_poolStorage;
static size_t           g_poolPages;
static size_t           g_heapCount;
static size_t           g_pageSize = __PAGE;
static bool             g_failHeap;
static bool             g_failMap;
static bool             g_partialMap;
static bool             g_failUnmap;
static bool             g_failRelease;
static unsigned int     g_maps;
static unsigned int     g_unmaps;
static unsigned int     g_releases;

SystemMachine_t* GetMachine(void) { return &g_machine; }
MemorySpace_t* GetDomainMemorySpace(void) { return &g_machine.SystemSpace; }
size_t GetMemorySpacePageSize(void) { return g_pageSize; }

void SpinlockConstruct(Spinlock_t* lock) { memset(lock, 0, sizeof(*lock)); }
void SpinlockAcquireIrq(Spinlock_t* lock) { assert(atomic_exchange(&lock->Current, 1) == 0); }
void SpinlockReleaseIrq(Spinlock_t* lock) { assert(atomic_exchange(&lock->Current, 0) == 1); }

void* kmalloc(size_t size)
{
    void* result;

    if (g_failHeap) return NULL;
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
    unsigned int expected = MAPPING_COMMIT | MAPPING_PERSISTENT;

    assert(space == &g_machine.SystemSpace);
    if (!g_machine.PhysicalMemory.DeviceMemory.Cached) expected |= MAPPING_NOCACHE;
    assert(options->Flags == expected);
    assert(options->PlacementFlags == (MAPPING_PHYSICAL_CONTIGUOUS | MAPPING_VIRTUAL_GLOBAL));
    assert(options->Length != 0 && options->Length % __PAGE == 0);
    assert(options->Pages == NULL && options->SHMTag == 0 && options->SHMView == NULL);
    g_maps++;
    if (g_failMap && !g_partialMap) return OS_EOOM;
    for (size_t i = 0; i < 4; i++) {
        if (g_mappings[i].Address == NULL) {
            g_mappings[i].Address = aligned_alloc(__PAGE, options->Length);
            assert(g_mappings[i].Address != NULL);
            g_mappings[i].Physical = options->PhysicalStart;
            g_mappings[i].Length = options->Length;
            memset(g_mappings[i].Address, 0xa5, options->Length);
            *output = (vaddr_t)g_mappings[i].Address;
            return g_failMap ? OS_EUNKNOWN : OS_EOK;
        }
    }
    assert(!"unexpected test mapping exhaustion");
    return OS_EOOM;
}

oserr_t
MemorySpaceUnmap(MemorySpace_t* space, vaddr_t address, size_t length)
{
    assert(space == &g_machine.SystemSpace);
    g_unmaps++;
    for (size_t i = 0; i < 4; i++) {
        if ((vaddr_t)g_mappings[i].Address == address) {
            assert(address != 0 && g_mappings[i].Length == length);
            if (g_failUnmap) return OS_ETIMEOUT;
            free(g_mappings[i].Address);
            memset(&g_mappings[i], 0, sizeof(g_mappings[i]));
            return OS_EOK;
        }
    }
    assert(!"unmap repeated or supplied an unknown address");
    return OS_ENOENT;
}

oserr_t __real_SystemMemoryReleaseAllocation(struct SystemMemoryAllocation* allocation);
oserr_t
__wrap_SystemMemoryReleaseAllocation(struct SystemMemoryAllocation* allocation)
{
    if (allocation->Owner != NULL) {
        // CPU unmap must finish before physical memory is returned or reused.
        for (size_t i = 0; i < 4; i++) {
            assert(g_mappings[i].Address == NULL || g_mappings[i].Physical != allocation->PhysicalBase);
        }
        g_releases++;
        if (g_failRelease) return OS_EBUSY;
    }
    return __real_SystemMemoryReleaseAllocation(allocation);
}

static void
__Begin(paddr_t base, size_t length, bool cached)
{
    size_t bytes = MemoryStackCalculateSize(length / __PAGE);

    memset(&g_machine, 0, sizeof(g_machine));
    memset(g_mappings, 0, sizeof(g_mappings));
    g_heapCount = 0;
    g_pageSize = __PAGE;
    g_failHeap = g_failMap = g_partialMap = g_failUnmap = g_failRelease = false;
    g_maps = g_unmaps = g_releases = 0;
    g_poolPages = length / __PAGE;
    g_poolStorage = malloc(bytes);
    assert(g_poolStorage != NULL);
    SystemMemoryConstruct(&g_machine.PhysicalMemory, base, length, __PAGE, 0);
    assert(SystemMemoryInitializeDeviceRegion(&g_machine.PhysicalMemory,
        base, length, cached, g_poolStorage, bytes) == OS_EOK);
}

static void
__Finish(void)
{
    assert(MemoryStackFreeBlockCount(&g_machine.PhysicalMemory.DeviceMemory.Stack) == g_poolPages);
    assert(g_heapCount == 0);
    for (size_t i = 0; i < 4; i++) assert(g_mappings[i].Address == NULL);
    free(g_poolStorage);
}

static void
__CheckZero(const void* data, size_t length)
{
    const unsigned char* bytes = data;

    for (size_t i = 0; i < length; i++) assert(bytes[i] == 0);
}

static void
__RejectBlock(DMAIOMMUMemory_t* memory, DMAIOMMUMemoryBlock_t block)
{
    DMAIOMMUMemoryBlock_t saved = block;
    size_t freePages = MemoryStackFreeBlockCount(&memory->FreePages);
    size_t count = memory->BlockCount;

    assert(DMAIOMMUMemoryFree(memory, &block) == OS_EINVALPARAMS);
    assert(memcmp(&saved, &block, sizeof(block)) == 0);
    assert(MemoryStackFreeBlockCount(&memory->FreePages) == freePages && memory->BlockCount == count);
    assert(memory->State == DMAIOMMUMemoryReady);
}

static void
__TestBlocks(bool cached)
{
    DMAIOMMUMemory_t memory = {0};
    DMAIOMMUMemory_t other = {0};
    DMAIOMMUMemoryBlock_t first;
    DMAIOMMUMemoryBlock_t second;
    DMAIOMMUMemoryBlock_t foreign;
    DMAIOMMUMemoryBlock_t invalid;
    paddr_t reused;

    __Begin(0x80001000, __POOL, cached);
    assert(DMAIOMMUMemoryInitialize(&memory, __ARENA, UINT64_MAX) == OS_EOK);
    assert(memory.State == DMAIOMMUMemoryReady && memory.PageCount == 512);
    assert(memory.FreePages.data_size == MemoryStackCalculateSize(512));
    __CheckZero((void*)memory.Mapping, memory.Allocation.Length);
    assert(DMAIOMMUMemoryInitialize(&memory, __PAGE, UINT64_MAX) == OS_EBUSY);
    assert(DMAIOMMUMemoryInitialize(&other, __PAGE, UINT64_MAX) == OS_EOK);
    assert(DMAIOMMUMemoryAllocate(&other, 1, 0, &foreign) == OS_EOK);
    __RejectBlock(&memory, foreign);
    assert(DMAIOMMUMemoryFree(&other, &foreign) == OS_EOK);
    assert(DMAIOMMUMemoryDestroy(&other) == OS_EOK);

    // All future Allocate/Free calls must work without heap allocation.
    g_failHeap = true;
    assert(DMAIOMMUMemoryAllocate(&memory, 1, 0, &first) == OS_EOK);
    assert(first.Length == __PAGE && first.PhysicalAddress == memory.Allocation.PhysicalBase);
    assert(first.VirtualAddress == (void*)memory.Mapping);
    assert(DMAIOMMUMemoryAllocate(&memory, __PAGE + 1, 65536, &second) == OS_EOK);
    assert(second.Length == 2 * __PAGE && second.PhysicalAddress % 65536 == 0);
    assert(second.VirtualAddress == (void*)(memory.Mapping + second.PhysicalAddress - memory.Allocation.PhysicalBase));
    assert(DMAIOMMUMemoryDestroy(&memory) == OS_EBUSY && memory.State == DMAIOMMUMemoryReady);
    assert(g_unmaps == 1);
    invalid = second;
    invalid.Length = __PAGE;
    __RejectBlock(&memory, invalid);
    invalid = second;
    invalid.PhysicalAddress += __PAGE;
    invalid.VirtualAddress = (char*)invalid.VirtualAddress + __PAGE;
    invalid.Length = __PAGE;
    __RejectBlock(&memory, invalid);
    invalid = first;
    invalid.VirtualAddress = (char*)invalid.VirtualAddress + 8;
    __RejectBlock(&memory, invalid);
    invalid = first;
    invalid.PhysicalAddress++;
    __RejectBlock(&memory, invalid);
    invalid = first;
    invalid.Length = 0;
    __RejectBlock(&memory, invalid);
    invalid = first;
    invalid.Length = __PAGE + 1;
    __RejectBlock(&memory, invalid);
    invalid = first;
    invalid.PhysicalAddress = memory.Allocation.PhysicalBase - __PAGE;
    __RejectBlock(&memory, invalid);
    invalid = first;
    invalid.Length = memory.Allocation.Length + __PAGE;
    __RejectBlock(&memory, invalid);

    memset(first.VirtualAddress, 0x5a, first.Length);
    invalid = first;
    reused = first.PhysicalAddress;
    assert(DMAIOMMUMemoryFree(&memory, &first) == OS_EOK);
    __CheckZero(&first, sizeof(first));
    __RejectBlock(&memory, invalid);
    __RejectBlock(&memory, first);
    assert(DMAIOMMUMemoryAllocate(&memory, __PAGE, 1, &first) == OS_EOK);
    assert(first.PhysicalAddress == reused);
    __CheckZero(first.VirtualAddress, first.Length);
    assert(DMAIOMMUMemoryFree(&memory, &first) == OS_EOK);
    assert(DMAIOMMUMemoryFree(&memory, &second) == OS_EOK);
    assert(DMAIOMMUMemoryDestroy(&memory) == OS_EOK);
    __CheckZero(&memory, sizeof(memory));
    assert(DMAIOMMUMemoryDestroy(&memory) == OS_EOK);
    __Finish();
}

static void
__TestFragmentation(void)
{
    DMAIOMMUMemory_t memory = {0};
    DMAIOMMUMemoryBlock_t blocks[512];
    DMAIOMMUMemoryBlock_t whole;
    DMAIOMMUMemoryBlock_t sentinel = {1, (void*)2, 3};
    DMAIOMMUMemoryBlock_t output = sentinel;

    __Begin(0, __POOL, false);
    assert(DMAIOMMUMemoryInitialize(&memory, __ARENA, UINT64_MAX) == OS_EOK);
    g_failHeap = true;
    for (size_t i = 0; i < 512; i++) {
        assert(DMAIOMMUMemoryAllocate(&memory, __PAGE, 0, &blocks[i]) == OS_EOK);
        assert(blocks[i].PhysicalAddress == memory.Allocation.PhysicalBase + i * __PAGE);
        memset(blocks[i].VirtualAddress, 0x5a, __PAGE);
    }
    assert(DMAIOMMUMemoryAllocate(&memory, __PAGE, 0, &output) == OS_EOOM);
    assert(memcmp(&sentinel, &output, sizeof(output)) == 0);
    // A block larger than the arena is refused before the free list is searched.
    assert(DMAIOMMUMemoryAllocate(&memory, __ARENA + 1, 0, &output) == OS_EINVALPARAMS);
    assert(memcmp(&sentinel, &output, sizeof(output)) == 0);
    // Combining two neighboring allocations must not bypass the exact-block check.
    whole = blocks[0];
    whole.Length = 2 * __PAGE;
    __RejectBlock(&memory, whole);
    for (size_t i = 0; i < 512; i += 2) assert(DMAIOMMUMemoryFree(&memory, &blocks[i]) == OS_EOK);
    assert(memory.FreePages.index == 256);
    assert(DMAIOMMUMemoryAllocate(&memory, 2 * __PAGE, 0, &output) == OS_EOOM);
    assert(memcmp(&sentinel, &output, sizeof(output)) == 0);
    for (size_t i = 1; i < 512; i += 2) assert(DMAIOMMUMemoryFree(&memory, &blocks[i]) == OS_EOK);
    assert(DMAIOMMUMemoryAllocate(&memory, __ARENA, 0, &whole) == OS_EOK);
    __CheckZero(whole.VirtualAddress, whole.Length);
    assert(DMAIOMMUMemoryFree(&memory, &whole) == OS_EOK);
    assert(DMAIOMMUMemoryDestroy(&memory) == OS_EOK);
    __Finish();
}

static void
__TestLimits(void)
{
    DMAIOMMUMemory_t memory = {0};
    DMAIOMMUMemory_t second = {0};
    DMAIOMMUMemory_t third = {0};
    DMAIOMMUMemoryBlock_t output = {1, (void*)2, 3};
    DMAIOMMUMemoryBlock_t saved = output;

    __Begin(0x1000, __POOL, false);
    assert(DMAIOMMUMemoryInitialize(NULL, __PAGE, UINT64_MAX) == OS_EINVALPARAMS);
    assert(DMAIOMMUMemoryInitialize(&memory, 0, UINT64_MAX) == OS_EINVALPARAMS);
    assert(DMAIOMMUMemoryInitialize(&memory, DMA_IOMMU_MEMORY_MAX_SIZE + 1, UINT64_MAX) == OS_EINVALPARAMS);
    assert(DMAIOMMUMemoryInitialize(&memory, SIZE_MAX, UINT64_MAX) == OS_EINVALPARAMS);
    assert(DMAIOMMUMemoryAllocate(&memory, 1, 0, &output) == OS_EBUSY);
    assert(DMAIOMMUMemoryFree(&memory, &output) == OS_EBUSY);
    g_pageSize = 65536;
    assert(DMAIOMMUMemoryInitialize(&memory, __PAGE, UINT64_MAX) == OS_ENOTSUPPORTED);
    g_pageSize = __PAGE;
    g_machine.PhysicalMemory.BlockSize = 65536;
    assert(DMAIOMMUMemoryInitialize(&memory, __PAGE, UINT64_MAX) == OS_ENOTSUPPORTED);
    g_machine.PhysicalMemory.BlockSize = __PAGE;
    __CheckZero(&memory, sizeof(memory));
    assert(DMAIOMMUMemoryInitialize(&memory, 8 * __PAGE - 1, UINT64_MAX) == OS_EOK);
    assert(memory.Allocation.Length == 8 * __PAGE);
    assert(DMAIOMMUMemoryAllocate(&memory, 0, 0, &output) == OS_EINVALPARAMS);
    assert(DMAIOMMUMemoryAllocate(&memory, SIZE_MAX, 0, &output) == OS_EINVALPARAMS);
    assert(DMAIOMMUMemoryAllocate(&memory, 8 * __PAGE + 1, 0, &output) == OS_EINVALPARAMS);
    assert(DMAIOMMUMemoryAllocate(&memory, 1, 3, &output) == OS_EINVALPARAMS);
    assert(DMAIOMMUMemoryAllocate(NULL, 1, 0, &output) == OS_EINVALPARAMS);
    assert(DMAIOMMUMemoryAllocate(&memory, 1, 0, NULL) == OS_EINVALPARAMS);
    assert(DMAIOMMUMemoryFree(NULL, &output) == OS_EINVALPARAMS);
    assert(DMAIOMMUMemoryFree(&memory, NULL) == OS_EINVALPARAMS);
    assert(DMAIOMMUMemoryDestroy(NULL) == OS_EINVALPARAMS);
    assert(DMAIOMMUMemoryAllocate(&memory, 1, (size_t)1 << 63, &output) == OS_EOOM);
    assert(memcmp(&saved, &output, sizeof(output)) == 0);
    assert(DMAIOMMUMemoryAllocate(&memory, 1, 16384, &output) == OS_EOK);
    assert(output.PhysicalAddress == 0x4000);
    assert(MemoryStackFreeBlockCount(&memory.FreePages) == 7);
    assert(DMAIOMMUMemoryFree(&memory, &output) == OS_EOK);
    assert(DMAIOMMUMemoryDestroy(&memory) == OS_EOK);

    // The full pool fits two arenas. Exhaustion must leave no published arena.
    assert(DMAIOMMUMemoryInitialize(&memory, __ARENA, UINT64_MAX) == OS_EOK);
    assert(DMAIOMMUMemoryInitialize(&second, __ARENA, UINT64_MAX) == OS_EOK);
    assert(DMAIOMMUMemoryInitialize(&third, __PAGE, UINT64_MAX) == OS_EOOM);
    assert(third.State == DMAIOMMUMemoryPreparing && third.Mapping == 0);
    assert(DMAIOMMUMemoryAllocate(&third, __PAGE, 0, &output) == OS_EBUSY);
    assert(DMAIOMMUMemoryDestroy(&third) == OS_EOK);
    assert(DMAIOMMUMemoryDestroy(&second) == OS_EOK);
    assert(DMAIOMMUMemoryDestroy(&memory) == OS_EOK);
    __Finish();
}

// The largest arena the bookkeeping supports. A block that covers every page
// must not be mistaken for the marker of an interior page.
static void
__TestLargestArena(void)
{
    DMAIOMMUMemory_t memory = {0};
    DMAIOMMUMemoryBlock_t whole;

    assert(DMA_IOMMU_MEMORY_MAX_PAGES == 65534U);
    assert(DMA_IOMMU_MEMORY_MAX_SIZE == (size_t)65534U * __PAGE);
    __Begin(0, DMA_IOMMU_MEMORY_MAX_SIZE, false);
    assert(DMAIOMMUMemoryInitialize(&memory, DMA_IOMMU_MEMORY_MAX_SIZE, UINT64_MAX) == OS_EOK);
    assert(memory.PageCount == DMA_IOMMU_MEMORY_MAX_PAGES);
    assert(DMAIOMMUMemoryAllocate(&memory, DMA_IOMMU_MEMORY_MAX_SIZE, 0, &whole) == OS_EOK);
    assert(whole.Length == DMA_IOMMU_MEMORY_MAX_SIZE);
    assert(memory.BlockPages[0] == DMA_IOMMU_MEMORY_MAX_PAGES);
    assert(memory.BlockPages[1] == UINT16_MAX && memory.BlockPages[DMA_IOMMU_MEMORY_MAX_PAGES - 1] == UINT16_MAX);
    assert(DMAIOMMUMemoryFree(&memory, &whole) == OS_EOK);
    assert(DMAIOMMUMemoryDestroy(&memory) == OS_EOK);
    __Finish();
}

static void
__TestPhysicalLimit(paddr_t base, uint64_t limit, oserr_t expected)
{
    DMAIOMMUMemory_t memory = {0};

    __Begin(base, 2 * __PAGE, false);
    assert(DMAIOMMUMemoryInitialize(&memory, 2 * __PAGE, limit) == expected);
    assert(g_maps == (expected == OS_EOK ? 1U : 0U));
    assert(memory.Allocation.Owner != NULL);
    assert(DMAIOMMUMemoryDestroy(&memory) == OS_EOK);
    __Finish();
}

static void
__TestPrepareFailures(void)
{
    DMAIOMMUMemory_t memory = {0};

    __Begin(0, __POOL, false);
    g_failHeap = true;
    assert(DMAIOMMUMemoryInitialize(&memory, __PAGE, UINT64_MAX) == OS_EOOM);
    assert(memory.State == DMAIOMMUMemoryPreparing && memory.Allocation.Owner == NULL);
    assert(DMAIOMMUMemoryDestroy(&memory) == OS_EOK);
    g_failHeap = false;
    g_failMap = true;
    assert(DMAIOMMUMemoryInitialize(&memory, __PAGE, UINT64_MAX) == OS_EOOM);
    assert(memory.State == DMAIOMMUMemoryPreparing && memory.Mapping == 0);
    g_failRelease = true;
    assert(DMAIOMMUMemoryDestroy(&memory) == OS_EBUSY);
    assert(memory.State == DMAIOMMUMemoryClosing && memory.Allocation.Owner != NULL);
    g_failRelease = false;
    assert(DMAIOMMUMemoryDestroy(&memory) == OS_EOK);
    // Even a mapping API error with a recorded partial view must be cleaned
    // before physical release. This checks the record's conservative lifetime.
    g_partialMap = true;
    assert(DMAIOMMUMemoryInitialize(&memory, __PAGE, UINT64_MAX) == OS_EUNKNOWN);
    assert(memory.Mapping != 0 && memory.State == DMAIOMMUMemoryPreparing);
    assert(DMAIOMMUMemoryDestroy(&memory) == OS_EOK);
    __Finish();
}

static void
__TestDestroyRetries(void)
{
    DMAIOMMUMemory_t memory = {0};
    DMAIOMMUMemoryBlock_t output = {1, (void*)2, 3};
    DMAIOMMUMemoryBlock_t saved = output;
    vaddr_t mapping;

    __Begin(0, __POOL, false);
    assert(DMAIOMMUMemoryInitialize(&memory, __PAGE, UINT64_MAX) == OS_EOK);
    mapping = memory.Mapping;
    g_failUnmap = true;
    assert(DMAIOMMUMemoryDestroy(&memory) == OS_ETIMEOUT);
    assert(memory.State == DMAIOMMUMemoryClosing && memory.Mapping == mapping);
    assert(memory.Allocation.Owner != NULL && g_releases == 0 && g_heapCount == 1);
    assert(DMAIOMMUMemoryAllocate(&memory, 1, 0, &output) == OS_EBUSY);
    assert(memcmp(&saved, &output, sizeof(output)) == 0);
    g_failUnmap = false;
    g_failRelease = true;
    assert(DMAIOMMUMemoryDestroy(&memory) == OS_EBUSY);
    assert(memory.Mapping == 0 && memory.Allocation.Owner != NULL && g_unmaps == 2);
    assert(g_releases == 1 && g_heapCount == 1);
    g_failRelease = false;
    assert(DMAIOMMUMemoryDestroy(&memory) == OS_EOK);
    assert(g_unmaps == 2 && g_releases == 2);
    __CheckZero(&memory, sizeof(memory));
    __Finish();
}

static void
__TestInvariant(unsigned int point)
{
    DMAIOMMUMemory_t memory = {0};
    DMAIOMMUMemoryBlock_t block;
    DMAIOMMUMemoryBlock_t output = {1, (void*)2, 3};
    DMAIOMMUMemoryBlock_t saved = output;

    __Begin(0, __POOL, false);
    assert(DMAIOMMUMemoryInitialize(&memory, 2 * __PAGE, UINT64_MAX) == OS_EOK);
    if (point < 3) {
        assert(DMAIOMMUMemoryAllocate(&memory, 2 * __PAGE, 0, &block) == OS_EOK);
        if (point == 0) {
            // Put an allocated range back into the stack without changing the
            // allocation table. Free must detect the conflicting free range.
            assert(MemoryStackPush(&memory.FreePages, block.PhysicalAddress, 2) == OS_EOK);
        } else if (point == 1) {
            memory.BlockPages[1] = 0;
        } else {
            memory.BlockCount = 0;
        }
        assert(DMAIOMMUMemoryFree(&memory, &block) == OS_EUNKNOWN);
        assert(block.Length == 2 * __PAGE);
    } else if (point == 3) {
        assert(DMAIOMMUMemoryAllocate(&memory, 2 * __PAGE, 0, &block) == OS_EOK);
        assert(MemoryStackPush(&memory.FreePages, block.PhysicalAddress, 2) == OS_EOK);
        assert(DMAIOMMUMemoryAllocate(&memory, __PAGE, 0, &output) == OS_EUNKNOWN);
        assert(memcmp(&saved, &output, sizeof(output)) == 0);
    } else if (point == 4) {
        memory.FreePages.index = 0;
        assert(DMAIOMMUMemoryDestroy(&memory) == OS_EUNKNOWN);
    } else {
        memory.BlockPages[0] = 1;
        assert(DMAIOMMUMemoryDestroy(&memory) == OS_EUNKNOWN);
    }
    assert(memory.State == DMAIOMMUMemoryFailed);
    assert(DMAIOMMUMemoryAllocate(&memory, __PAGE, 0, &output) == OS_ECANCELLED);
    assert(DMAIOMMUMemoryFree(&memory, &output) == OS_ECANCELLED);
    assert(DMAIOMMUMemoryDestroy(&memory) == OS_ECANCELLED);
    assert(memory.Mapping != 0 && memory.Allocation.Owner != NULL);
    assert(g_heapCount == 1 && g_releases == 0 && g_unmaps == 0);
    // The child exits with pinned memory. No force-free escape is supplied.
}

int
main(void)
{
    __TestBlocks(false);
    __TestBlocks(true);
    __TestFragmentation();
    __TestLimits();
    __TestLargestArena();
    __TestPhysicalLimit(0, 8191, OS_EOK);
    __TestPhysicalLimit(0, 8190, OS_ENOTSUPPORTED);
    __TestPhysicalLimit(0x2000, 0x1fff, OS_ENOTSUPPORTED);
    __TestPhysicalLimit(0xffffffffffffe000ULL, UINT64_MAX, OS_EOK);
    __TestPhysicalLimit(0xffffffffffffe000ULL, UINT64_MAX - 1, OS_ENOTSUPPORTED);
    __TestPrepareFailures();
    __TestDestroyRetries();
    for (unsigned int point = 0; point < 6; point++) {
        int status;
        pid_t child = fork();

        if (child < 0) {
            perror("fork");
            return EXIT_FAILURE;
        }
        if (child == 0) {
            __TestInvariant(point);
            _exit(0);
        }
        if (waitpid(child, &status, 0) != child) {
            perror("waitpid");
            return EXIT_FAILURE;
        }
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            fprintf(stderr, "arena child %u failed with wait status %d\n", point, status);
            // Propagate only an actual abort. The Python runner also requires
            // assertion text from the child and rejects sanitizer diagnostics.
            // Other signals and exit codes must not become parent assertions.
            if (WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT) {
                if (raise(SIGABRT) != 0) {
                    perror("raise");
                }
            }
            return EXIT_FAILURE;
        }
    }
    puts("IOMMU table memory: blocks, fragmentation, limits, cleanup retries and pinned failures passed");
    return 0;
}
