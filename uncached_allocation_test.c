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
 *
 * Uncached storage (SHMCreateStorage with SHMCpuCacheUncached), checked with
 * the CPU data cache contents model (cache_model.inc).
 *
 * The real SHM code, the memory space code and the memory system calls run
 * against a fake page table, a fake physical page allocator and a fake handle
 * table. Each mapped page gets a model view: the virtual address the kernel
 * returns is a host window, cacheable or non-cacheable as the mapping flags
 * ask. So the writes of the test reach the model as writes through those
 * mappings. The kernel zeroes pages before it maps them (ArchMmuZeroFrame).
 * The fake ArchDataCache* functions apply cache maintenance to the model.
 *
 * The main scenario is page reuse. A previous owner writes pages through an
 * ordinary (cached) mapping and frees them. Its writes are still dirty lines in
 * the cache, because the free does no cache work. Uncached storage is then
 * created on the same pages. The test shows, for the worst case and for fixed
 * pseudo-random fill and eviction schedules:
 *   - no cache line of the pages is present when creation returns,
 *   - the creator's view reads zeros and stays zero after evictions, RAM holds
 *     zeros, and the previous owner's bytes never appear,
 *   - a write through the creator's view goes to RAM and survives any schedule,
 *   - every other mapping (attach and map, a view, a clone) is uncached,
 *   - no cache line of the pages is present after the last reference is gone,
 *   - the lazy commit path refuses the buffer,
 *   - failed creations leave no page allocated and no cache line present,
 *   - ScMemoryAllocate refuses MEMORY_UNCHACHEABLE.
 * A control run skips the cache work and shows that the previous owner's bytes
 * then appear, so the test can see a missing handover at all.
 */

#include <arch/cache.h>
#include <arch/mmu.h>
#include <ds/streambuffer.h>
#include <futex.h>
#include <handles/global.h>
#include <handles/handle.h>
#include <heap.h>
#include <machine.h>
#include <memoryspace.h>
#include <mutex.h>
#include <os/types/memory.h>
#include <shm/shm.h>
#include <shm/view.h>
#include <utils/dynamic_memory_pool.h>
#include <utils/static_memory_pool.h>
#include "../kernel/memory/space/private.h"
#include "../kernel/memory/shm/private.h"
#include <assert.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef CACHE_MODEL_SOURCE
#define CACHE_MODEL_SOURCE "cache_model.inc"
#endif
#include CACHE_MODEL_SOURCE

oserr_t ScMemoryAllocate(void*, size_t, unsigned int, void**);
oserr_t ScMemoryFree(uintptr_t, size_t);

#define PAGE             CACHE_MODEL_PAGE_SIZE
#define PHYSICAL_BASE    0x80000000UL
#define PHYSICAL_PAGES   4
#define VIRTUAL_PAGES    16
#define HANDLE_LIMIT     8
#define FIRST_HANDLE     0x100
#define CONTEXT_HANDLE   7
#define BUFFER_PAGES     3
#define BUFFER_SIZE      (BUFFER_PAGES * PAGE)
#define CACHE_CALL_LIMIT 8

// None of these is zero, so the model sees the zeroing writes (see the limits
// in cache_model.inc). Each differs from the others, so a byte tells who
// wrote it.
#define RAM_START        0xee
#define PREVIOUS_BYTES   0x5a
#define CREATOR_BYTES    0x71
#define CLIENT_BYTES     0x3c
#define CLONE_BYTES      0x96

// Physical page n of the fake allocator.
#define PHYSICAL_PAGE(n) (PHYSICAL_BASE + ((uintptr_t)(n) * PAGE))

// Whether the fake cache helpers change the model. The control run skips the
// work to show what a missing handover does.
enum __CacheWork {
    __CacheWorkDone,
    __CacheWorkSkipped
};

// Whether the fake process heap hands out virtual pages. Exhausted makes
// every process mapping fail, to reach the failure path after the pages of a
// new buffer were allocated.
enum __VirtualSupply {
    __VirtualAvailable,
    __VirtualExhausted
};

// Reserved: the heap handed out the virtual page, the page table has no
// entry. Uncommitted: the page table has an entry with attributes but no
// physical page, as SHMMap leaves an attached buffer until a fault commits it.
// Mapped: the entry has a physical page and the page has a model view.
enum __SlotState {
    __SlotFree,
    __SlotReserved,
    __SlotUncommitted,
    __SlotMapped
};

enum __HandleState {
    __HandleUnused,
    __HandleLive
};

/**
 * @brief One virtual page of the fake page table. Slot i stands for the
 * virtual page at g_windows[i], the host memory used as that address.
 * RunLength is set on the first slot of a heap allocation: the number of
 * slots the allocation covers.
 */
struct __VirtualSlot {
    enum __SlotState State;
    paddr_t          Physical;
    unsigned int     Flags;
    int              RunLength;
};

/**
 * @brief One entry of the fake handle table. References counts every
 * reference, from a process or from the kernel. The destructor runs when it
 * reaches zero.
 */
struct __Handle {
    enum __HandleState State;
    uuid_t             ID;
    HandleType_t       Type;
    void*              Resource;
    HandleDestructorFn Destructor;
    int                References;
};

/**
 * @brief One recorded ArchDataCacheCleanInvalidate call.
 */
struct __CacheCall {
    uintptr_t Physical;
    size_t    Length;
};

// Seeds of the pseudo-random fill and eviction schedules.
static const uint32_t g_seeds[] = { 0x1, 0x2a, 0x1234, 0xc0ffee };

static _Alignas(4096) uint8_t g_windows[VIRTUAL_PAGES][PAGE];
static struct __VirtualSlot   g_slots[VIRTUAL_PAGES];
static paddr_t                g_freePages[PHYSICAL_PAGES];
static int                    g_freePageCount;
static int                    g_failMappingAt = -1; // The page whose mapping fails, or -1.
static struct __Handle        g_handles[HANDLE_LIMIT];
static uuid_t                 g_nextHandle;
static struct __CacheCall     g_cacheCalls[CACHE_CALL_LIMIT];
static int                    g_cacheCallCount;
static enum __CacheWork       g_cacheWork;
static enum __VirtualSupply   g_virtualSupply;
static int                    g_linesAtFree;
static MemorySpace_t          g_space;
static struct MSContext       g_context;
static SystemMachine_t        g_machine;

static int
__SlotOf(
    _In_ vaddr_t address)
{
    uintptr_t first = (uintptr_t)&g_windows[0][0];

    assert(address >= first && address < first + sizeof(g_windows));
    assert(((address - first) % PAGE) == 0);
    return (int)((address - first) / PAGE);
}

void*
kmalloc(
    _In_ size_t size)
{
    return malloc(size);
}

void
kfree(
    _In_ void* object)
{
    free(object);
}

void
MutexConstruct(
    _In_ Mutex_t*     mutex,
    _In_ unsigned int flags)
{
    (void)flags;
    memset(mutex, 0, sizeof(*mutex));
}

void
MutexDestruct(
    _In_ Mutex_t* mutex)
{
    (void)mutex;
}

void
MutexLock(
    _In_ Mutex_t* mutex)
{
    (void)mutex;
}

void
MutexUnlock(
    _In_ Mutex_t* mutex)
{
    (void)mutex;
}

// The allocation list of the context is not shared between threads here.
void
spinlock_init(
    _In_ spinlock_t* lock)
{
    (void)lock;
}

void
spinlock_acquire(
    _In_ spinlock_t* lock)
{
    (void)lock;
}

void
spinlock_release(
    _In_ spinlock_t* lock)
{
    (void)lock;
}

static struct __Handle*
__FindHandle(
    _In_ uuid_t id)
{
    for (int i = 0; i < HANDLE_LIMIT; i++) {
        if (g_handles[i].State == __HandleLive && g_handles[i].ID == id) {
            return &g_handles[i];
        }
    }
    return NULL;
}

static int
__LiveHandles(void)
{
    int count = 0;

    for (int i = 0; i < HANDLE_LIMIT; i++) {
        if (g_handles[i].State == __HandleLive) {
            count++;
        }
    }
    return count;
}

// Drops one reference and runs the destructor on the last one. The real table
// defers the destructor to the janitor. Running it at once keeps the test
// deterministic, and nothing in the paths under test depends on the delay.
static oserr_t
__DropReference(
    _In_ uuid_t id)
{
    struct __Handle* handle = __FindHandle(id);

    assert(handle != NULL && handle->References > 0);
    handle->References--;
    if (handle->References != 0) {
        return OS_EINCOMPLETE;
    }
    handle->State = __HandleUnused;
    if (handle->Destructor != NULL) {
        handle->Destructor(handle->Resource);
    }
    return OS_EOK;
}

uuid_t
CreateHandle(
    _In_ HandleType_t       handleType,
    _In_ HandleDestructorFn grantCleanup,
    _In_ HandleDestructorFn globalCleanup,
    _In_ void*              resource)
{
    assert(grantCleanup == NULL);
    for (int i = 0; i < HANDLE_LIMIT; i++) {
        if (g_handles[i].State == __HandleUnused) {
            g_handles[i] = (struct __Handle) {
                .State = __HandleLive,
                .ID = g_nextHandle++,
                .Type = handleType,
                .Resource = resource,
                .Destructor = globalCleanup,
                .References = 1
            };
            return g_handles[i].ID;
        }
    }
    return UUID_INVALID;
}

uuid_t
CreateHandleInContext(
    _In_ HandleType_t         handleType,
    _In_ HandleDestructorFn   grantCleanup,
    _In_ HandleDestructorFn   globalCleanup,
    _In_ void*                resource,
    _In_ MSContextSecurity_t* securityContext)
{
    (void)securityContext;
    return CreateHandle(handleType, grantCleanup, globalCleanup, resource);
}

MSContextSecurity_t*
MemorySpaceGetSecurityContext(void)
{
    return NULL;
}

oserr_t
DestroyHandle(
    _In_ uuid_t handleId)
{
    return __DropReference(handleId);
}

static oserr_t
__AddReference(
    _In_  uuid_t       handleId,
    _In_  HandleType_t handleType,
    _Out_ void**       resourceOut)
{
    struct __Handle* handle = __FindHandle(handleId);

    if (handle == NULL) {
        return OS_ENOENT;
    }
    // SHMResolve tries the buffer type first and expects OS_EUNKNOWN for a
    // handle of another type.
    if (handle->Type != handleType) {
        return OS_EUNKNOWN;
    }
    handle->References++;
    if (resourceOut != NULL) {
        *resourceOut = handle->Resource;
    }
    return OS_EOK;
}

oserr_t
AcquireHandle(
    _In_  uuid_t       handleId,
    _In_  HandleType_t handleType,
    _Out_ void**       resourceOut)
{
    return __AddReference(handleId, handleType, resourceOut);
}

oserr_t
AcquireHandleReference(
    _In_  uuid_t       handleId,
    _In_  HandleType_t handleType,
    _Out_ void**       resourceOut)
{
    return __AddReference(handleId, handleType, resourceOut);
}

// The one context of the test lives for the whole test, so its references
// are not counted. A clone takes it to give back its source reference.
oserr_t
AcquireGlobalHandle(
    _In_  uuid_t       handleId,
    _In_  HandleType_t handleType,
    _Out_ void**       resourceOut)
{
    if (handleId == CONTEXT_HANDLE) {
        assert(handleType == HandleTypeMSContext);
        if (resourceOut != NULL) {
            *resourceOut = &g_context;
        }
        return OS_EOK;
    }
    return __AddReference(handleId, handleType, resourceOut);
}

oserr_t
ReleaseGlobalHandle(
    _In_ uuid_t handleId)
{
    oserr_t status;

    if (handleId == CONTEXT_HANDLE) {
        return OS_EINCOMPLETE;
    }
    status = __DropReference(handleId);

    return status == OS_EINCOMPLETE ? OS_EOK : status;
}

void*
LookupGlobalHandle(
    _In_ uuid_t       handle,
    _In_ HandleType_t type)
{
    struct __Handle* entry;

    if (handle == CONTEXT_HANDLE) {
        assert(type == HandleTypeMSContext);
        return &g_context;
    }
    entry = __FindHandle(handle);
    if (entry == NULL || entry->Type != type) {
        return NULL;
    }
    return entry->Resource;
}

void*
LookupHandle(
    _In_ uuid_t       handle,
    _In_ HandleType_t type)
{
    return LookupGlobalHandle(handle, type);
}

// Only SHM_PRIVATE buffers ask, and uncached storage is never private.
oserr_t
AreMemorySpacesRelated(
    _In_ MemorySpace_t* space1,
    _In_ MemorySpace_t* space2)
{
    (void)space1;
    (void)space2;
    assert(!"uncached storage is not SHM_PRIVATE");
    return OS_EPERMISSIONS;
}

void
MSContextAddAllocation(
    _In_ struct MSContext*    context,
    _In_ struct MSAllocation* allocation)
{
    MutexLock(&context->SyncObject);
    list_append(&context->Allocations, &allocation->Header);
    MutexUnlock(&context->SyncObject);
}

size_t
GetMemorySpacePageSize(void)
{
    return PAGE;
}

MemorySpace_t*
GetCurrentMemorySpace(void)
{
    return &g_space;
}

SystemMachine_t*
GetMachine(void)
{
    return &g_machine;
}

// The process heap hands out runs of windows, so the virtual addresses the
// kernel writes through are host memory the model watches.
uintptr_t
DynamicMemoryPoolAllocate(
    _In_ DynamicMemoryPool_t* pool,
    _In_ size_t               size)
{
    int count = (int)(size / PAGE);
    int run;

    (void)pool;
    assert(size != 0 && (size % PAGE) == 0);
    if (g_virtualSupply == __VirtualExhausted) {
        return 0;
    }
    for (int first = 0; first + count <= VIRTUAL_PAGES; first++) {
        for (run = 0; run < count; run++) {
            if (g_slots[first + run].State != __SlotFree) {
                break;
            }
        }
        if (run != count) {
            continue;
        }
        for (run = 0; run < count; run++) {
            g_slots[first + run].State = __SlotReserved;
        }
        g_slots[first].RunLength = count;
        return (uintptr_t)g_windows[first];
    }
    return 0;
}

void
DynamicMemoryPoolFree(
    _In_ DynamicMemoryPool_t* pool,
    _In_ uintptr_t            address)
{
    int first = __SlotOf(address);
    int count = g_slots[first].RunLength;

    (void)pool;
    assert(count > 0);
    for (int i = first; i < first + count; i++) {
        assert(g_slots[i].State == __SlotReserved);
        g_slots[i].State = __SlotFree;
    }
    g_slots[first].RunLength = 0;
}

int
DynamicMemoryPoolContains(
    _In_ DynamicMemoryPool_t* pool,
    _In_ uintptr_t            address)
{
    uintptr_t first = (uintptr_t)&g_windows[0][0];

    return pool == &g_context.Heap && address >= first && address < first + sizeof(g_windows);
}

// The real range check is covered by user_copy_test. Here the process heap is
// the only userspace memory.
bool
MemorySpaceIsUserRange(
    _In_ uintptr_t address,
    _In_ size_t    length)
{
    uintptr_t first = (uintptr_t)&g_windows[0][0];

    return address >= first && length <= sizeof(g_windows) && address - first <= sizeof(g_windows) - length;
}

// The test passes addresses of its own variables for the results.
oserr_t
MemorySpaceCopyToUser(
    _Out_ void*       userBuffer,
    _In_  const void* kernelBuffer,
    _In_  size_t      length)
{
    memcpy(userBuffer, kernelBuffer, length);
    return OS_EOK;
}

// Global kernel memory is never handed out. Only the lazy commit path asks
// for it, and that path must refuse uncached storage before it gets here.
// Returning 0 makes the mapping fail with an error the test can see.
uintptr_t
StaticMemoryPoolAllocate(
    _In_ StaticMemoryPool_t* pool,
    _In_ size_t              size)
{
    (void)pool;
    (void)size;
    return 0;
}

void
StaticMemoryPoolFree(
    _In_ StaticMemoryPool_t* pool,
    _In_ uintptr_t           address)
{
    (void)pool;
    (void)address;
    assert(!"global memory is not used in this test");
}

int
StaticMemoryPoolContains(
    _In_ StaticMemoryPool_t* pool,
    _In_ uintptr_t           address)
{
    (void)pool;
    (void)address;
    return 0;
}

// The allocator is a stack. An allocation takes pages from the top. A free
// puts them back in reverse order, so the next allocation of the same size
// gets the same pages in the same order, as the previous owner had them. The
// free does no cache work, as in the kernel. On failure no page is taken and
// the array is left zeroed, as SystemMemoryAllocate leaves it.
oserr_t
AllocatePhysicalMemory(
    _In_  size_t     pageMask,
    _In_  int        pageCount,
    _Out_ uintptr_t* pages)
{
    (void)pageMask;
    if (pageCount > g_freePageCount) {
        memset(pages, 0, (size_t)pageCount * sizeof(*pages));
        return OS_EOOM;
    }
    for (int i = 0; i < pageCount; i++) {
        pages[i] = g_freePages[--g_freePageCount];
    }
    return OS_EOK;
}

// g_linesAtFree counts the cache lines still present on pages when they are
// freed. Another CPU can take a freed page at once, so cache work that must
// happen before the free cannot be moved after it.
void
FreePhysicalMemory(
    _In_ int              pageCount,
    _In_ const uintptr_t* pages)
{
    for (int i = pageCount - 1; i >= 0; i--) {
        if (pages[i] == 0) {
            continue;
        }
        g_linesAtFree += CacheModelCountPresentLines(pages[i], PAGE);
        for (int j = 0; j < g_freePageCount; j++) {
            assert(g_freePages[j] != pages[i]);
        }
        assert(g_freePageCount < PHYSICAL_PAGES);
        g_freePages[g_freePageCount++] = pages[i];
    }
}

// SHMCreate can name a buffer and can make an IPC buffer. This test does neither.
oserr_t
RegisterHandlePath(
    _In_ uuid_t      handleId,
    _In_ const char* path)
{
    (void)handleId;
    (void)path;
    assert(!"no buffer of this test has a name");
    return OS_ENOTSUPPORTED;
}

void
streambuffer_construct(
    _In_ streambuffer_t* stream,
    _In_ size_t          capacity,
    _In_ unsigned int    options)
{
    (void)stream;
    (void)capacity;
    (void)options;
    assert(!"this test creates no IPC buffer");
}

// The end of an IPC buffer wakes waiting senders. This test creates no IPC buffer.
oserr_t
FutexWake(
    _In_ _Atomic(int)* futex,
    _In_ int           count,
    _In_ int           flags)
{
    (void)futex;
    (void)count;
    (void)flags;
    assert(!"uncached storage has no waiting senders");
    return OS_ENOENT;
}

oserr_t
SystemMemoryReleaseAllocation(
    _InOut_ struct SystemMemoryAllocation* allocation)
{
    (void)allocation;
    assert(!"uncached storage never uses the device pool");
    return OS_ENOTSUPPORTED;
}

void
MSSync(
    _In_ MemorySpace_t* memorySpace,
    _In_ uintptr_t      address,
    _In_ size_t         size)
{
    (void)memorySpace;
    (void)address;
    (void)size;
}

void
ArchMmuSyncCode(
    _In_ MemorySpace_t* memorySpace,
    _In_ vaddr_t        address,
    _In_ size_t         length)
{
    (void)memorySpace;
    (void)address;
    (void)length;
    assert(!"no mapping of this test is written by a program loader");
}

size_t
ArchDataCacheLineSize(void)
{
    return CACHE_MODEL_LINE_SIZE;
}

void
ArchDataCacheClean(
    _In_ uintptr_t physical,
    _In_ size_t    length)
{
    (void)physical;
    (void)length;
    assert(!"uncached storage never only cleans");
}

void
ArchDataCacheInvalidate(
    _In_ uintptr_t physical,
    _In_ size_t    length)
{
    (void)physical;
    (void)length;
    assert(!"uncached storage never only invalidates");
}

void
ArchDataCacheCleanInvalidate(
    _In_ uintptr_t physical,
    _In_ size_t    length)
{
    assert(g_cacheCallCount < CACHE_CALL_LIMIT);
    g_cacheCalls[g_cacheCallCount++] = (struct __CacheCall) { physical, length };
    if (g_cacheWork == __CacheWorkDone) {
        CacheModelCleanInvalidate(physical, length);
    }
}

// Zeroes a page before it is mapped, through the kernel's cached alias as on AArch64. The
// lines of an uncached page are written back and dropped. The control run leaves the cache
// work out, so it writes past the cache.
oserr_t
ArchMmuZeroFrame(
    _In_ paddr_t      frame,
    _In_ unsigned int flags)
{
    if (!(flags & MAPPING_NOCACHE)) {
        CacheModelWriteValue(frame, CacheModelAccessCacheable, 0, PAGE);
    } else if (g_cacheWork == __CacheWorkDone) {
        CacheModelWriteValue(frame, CacheModelAccessCacheable, 0, PAGE);
        CacheModelCleanInvalidate(frame, PAGE);
    } else {
        CacheModelWriteValue(frame, CacheModelAccessNonCacheable, 0, PAGE);
    }
    return OS_EOK;
}

// Maps each page and starts its model view.
oserr_t
ArchMmuSetVirtualPages(
    _In_  MemorySpace_t* memorySpace,
    _In_  vaddr_t        startAddress,
    _In_  const paddr_t* physicalAddressValues,
    _In_  int            pageCount,
    _In_  unsigned int   attributes,
    _Out_ int*           pagesUpdatedOut)
{
    enum CacheModelAccess access;
    int                   slot;

    (void)memorySpace;
    *pagesUpdatedOut = 0;
    assert(attributes & MAPPING_COMMIT);
    access = (attributes & MAPPING_NOCACHE) ? CacheModelAccessNonCacheable : CacheModelAccessCacheable;
    for (int i = 0; i < pageCount; i++) {
        if (i == g_failMappingAt) {
            return OS_EINCOMPLETE;
        }
        slot = __SlotOf(startAddress + (vaddr_t)i * PAGE);
        assert(g_slots[slot].State == __SlotReserved);
        assert(physicalAddressValues[i] != 0);
        g_slots[slot].State = __SlotMapped;
        g_slots[slot].Physical = physicalAddressValues[i];
        g_slots[slot].Flags = attributes;
        CacheModelMapView(g_windows[slot], physicalAddressValues[i], access);
        (*pagesUpdatedOut)++;
    }
    return OS_EOK;
}

// Persistent pages belong to someone else (here the SHM buffer), so they are
// not reported as freed, as the real page tables do.
oserr_t
ArchMmuClearVirtualPages(
    _In_  MemorySpace_t* memorySpace,
    _In_  vaddr_t        startAddress,
    _In_  int            pageCount,
    _In_  paddr_t*       freedAddresses,
    _Out_ int*           freedAddressesCountOut,
    _Out_ int*           pagesClearedOut)
{
    int slot;

    (void)memorySpace;
    *freedAddressesCountOut = 0;
    *pagesClearedOut = 0;
    for (int i = 0; i < pageCount; i++) {
        slot = __SlotOf(startAddress + (vaddr_t)i * PAGE);
        if (g_slots[slot].State == __SlotUncommitted) {
            g_slots[slot].State = __SlotReserved;
            g_slots[slot].Flags = 0;
            (*pagesClearedOut)++;
            continue;
        }
        if (g_slots[slot].State != __SlotMapped) {
            return OS_ENOENT;
        }
        // Writes made through the mapping up to now take effect, then the
        // view ends with the mapping.
        CacheModelUnmapView(g_windows[slot]);
        if (freedAddresses != NULL && !(g_slots[slot].Flags & MAPPING_PERSISTENT)) {
            freedAddresses[(*freedAddressesCountOut)++] = g_slots[slot].Physical;
        }
        g_slots[slot].State = __SlotReserved;
        g_slots[slot].Physical = 0;
        g_slots[slot].Flags = 0;
        (*pagesClearedOut)++;
    }
    return OS_EOK;
}

oserr_t
ArchMmuVirtualToPhysical(
    _In_  MemorySpace_t* memorySpace,
    _In_  vaddr_t        startAddress,
    _In_  int            pageCount,
    _Out_ paddr_t*       physicalAddressValues,
    _Out_ int*           pagesRetrievedOut)
{
    int slot;

    (void)memorySpace;
    for (int i = 0; i < pageCount; i++) {
        slot = __SlotOf((startAddress & ~(vaddr_t)(PAGE - 1)) + (vaddr_t)i * PAGE);
        physicalAddressValues[i] = g_slots[slot].State == __SlotMapped ? g_slots[slot].Physical : 0;
    }
    // The MMU contract keeps the byte offset in the first result.
    if (pageCount != 0 && physicalAddressValues[0] != 0) {
        physicalAddressValues[0] += startAddress % PAGE;
    }
    *pagesRetrievedOut = pageCount;
    return OS_EOK;
}

oserr_t
ArchMmuGetPageAttributes(
    _In_  MemorySpace_t* memorySpace,
    _In_  vaddr_t        startAddress,
    _In_  int            pageCount,
    _Out_ unsigned int*  attributeValues,
    _Out_ int*           pagesRetrievedOut)
{
    (void)memorySpace;
    for (int i = 0; i < pageCount; i++) {
        attributeValues[i] = g_slots[__SlotOf(startAddress + (vaddr_t)i * PAGE)].Flags;
    }
    *pagesRetrievedOut = pageCount;
    return OS_EOK;
}

// SHMMap of an attached buffer only reserves the range with its attributes.
// The pages are committed when the process touches them.
oserr_t
ArchMmuReserveVirtualPages(
    _In_  MemorySpace_t* memorySpace,
    _In_  vaddr_t        startAddress,
    _In_  int            pageCount,
    _In_  unsigned int   attributes,
    _Out_ int*           pagesReservedOut)
{
    int slot;

    (void)memorySpace;
    *pagesReservedOut = 0;
    assert(!(attributes & MAPPING_COMMIT));
    for (int i = 0; i < pageCount; i++) {
        slot = __SlotOf(startAddress + (vaddr_t)i * PAGE);
        assert(g_slots[slot].State == __SlotReserved);
        g_slots[slot].State = __SlotUncommitted;
        g_slots[slot].Flags = attributes;
        (*pagesReservedOut)++;
    }
    return OS_EOK;
}

// A fault commits reserved pages with the attributes of the reservation.
oserr_t
ArchMmuCommitVirtualPage(
    _In_  MemorySpace_t* memorySpace,
    _In_  vaddr_t        startAddress,
    _In_  const paddr_t* physicalAddressValues,
    _In_  int            pageCount,
    _Out_ int*           pagesComittedOut)
{
    enum CacheModelAccess access;
    int                   slot;

    (void)memorySpace;
    *pagesComittedOut = 0;
    for (int i = 0; i < pageCount; i++) {
        slot = __SlotOf(startAddress + (vaddr_t)i * PAGE);
        assert(g_slots[slot].State == __SlotUncommitted);
        assert(physicalAddressValues[i] != 0);
        access = (g_slots[slot].Flags & MAPPING_NOCACHE) ? CacheModelAccessNonCacheable : CacheModelAccessCacheable;
        g_slots[slot].State = __SlotMapped;
        g_slots[slot].Physical = physicalAddressValues[i];
        g_slots[slot].Flags |= MAPPING_COMMIT;
        CacheModelMapView(g_windows[slot], physicalAddressValues[i], access);
        (*pagesComittedOut)++;
    }
    return OS_EOK;
}

// Linked in with MemorySpaceMap, but no mapping of this test is contiguous.
oserr_t
ArchMmuSetContiguousVirtualPages(
    _In_  MemorySpace_t* memorySpace,
    _In_  vaddr_t        startAddress,
    _In_  paddr_t        physicalStart,
    _In_  int            pageCount,
    _In_  unsigned int   attributes,
    _Out_ int*           pagesUpdatedOut)
{
    (void)memorySpace;
    (void)startAddress;
    (void)physicalStart;
    (void)pageCount;
    (void)attributes;
    *pagesUpdatedOut = 0;
    assert(!"contiguous mappings are not used in this test");
    return OS_ENOTSUPPORTED;
}

// Only reached when clearing an SHM view fails, which never happens here.
oserr_t
GetMemorySpaceAttributes(
    _In_ MemorySpace_t* memorySpace,
    _In_ vaddr_t        address,
    _In_ size_t         length,
    _In_ unsigned int*  attributesArray)
{
    (void)memorySpace;
    (void)address;
    (void)length;
    (void)attributesArray;
    assert(!"clearing a view never fails in this test");
    return OS_ENOTSUPPORTED;
}

static void
__ResetFixture(void)
{
    // The first allocation gets pages 0, 1 and 3: two runs, so the handover
    // and the release must cover a run of two pages and a single page.
    static const int freeOrder[PHYSICAL_PAGES] = { 2, 3, 1, 0 };

    CacheModelReset();
    memset(g_slots, 0, sizeof(g_slots));
    memset(g_handles, 0, sizeof(g_handles));
    memset(&g_context, 0, sizeof(g_context));
    memset(&g_space, 0, sizeof(g_space));
    list_construct(&g_context.Allocations);
    g_space.GroupGlobalHandleID = CONTEXT_HANDLE;
    g_context.Security.GlobalHandleID = CONTEXT_HANDLE;
    g_space.Flags = MEMORY_SPACE_APPLICATION;
    g_nextHandle = FIRST_HANDLE;
    g_freePageCount = 0;
    for (int i = 0; i < PHYSICAL_PAGES; i++) {
        CacheModelAddPage(PHYSICAL_PAGE(i), RAM_START);
        g_freePages[g_freePageCount++] = PHYSICAL_PAGE(freeOrder[i]);
    }
    g_cacheCallCount = 0;
    g_cacheWork = __CacheWorkDone;
    g_virtualSupply = __VirtualAvailable;
    g_linesAtFree = 0;
}

static size_t
__CountBytes(
    _In_ const uint8_t* bytes,
    _In_ size_t         length,
    _In_ uint8_t        value)
{
    size_t count = 0;

    for (size_t i = 0; i < length; i++) {
        if (bytes[i] == value) {
            count++;
        }
    }
    return count;
}

static struct SHMBuffer*
__Buffer(
    _In_ uuid_t id)
{
    struct SHMBuffer* buffer = LookupGlobalHandle(id, HandleTypeSHM);

    assert(buffer != NULL);
    return buffer;
}

// Counts the present lines of all pages of the buffer.
static int
__PresentLines(
    _In_ const struct SHMBuffer* buffer)
{
    int count = 0;

    for (int i = 0; i < buffer->PageCount; i++) {
        count += CacheModelCountPresentLines(buffer->Pages[i], PAGE);
    }
    return count;
}

// Counts the bytes of the buffer's pages that RAM holds as value.
static size_t
__RamBytes(
    _In_ const struct SHMBuffer* buffer,
    _In_ uint8_t                 value)
{
    size_t count = 0;

    for (int i = 0; i < buffer->PageCount; i++) {
        count += CacheModelCountReads(buffer->Pages[i], CacheModelAccessDevice, value, PAGE);
    }
    return count;
}

// Every page of a mapping must be uncached.
static void
__ExpectUncachedMapping(
    _In_ const void* mapping,
    _In_ size_t      length)
{
    int first = __SlotOf((vaddr_t)mapping);

    for (int i = first; i < first + (int)(length / PAGE); i++) {
        assert(g_slots[i].State == __SlotMapped);
        assert(g_slots[i].Flags & MAPPING_NOCACHE);
    }
}

/**
 * @brief The previous owner: an ordinary cached allocation of the buffer's
 * size, written and freed. Its bytes stay behind as dirty lines.
 */
static void
__WriteAsPreviousOwner(void)
{
    void*   previous = NULL;
    oserr_t status;

    status = ScMemoryAllocate(NULL, BUFFER_SIZE, MEMORY_READ | MEMORY_WRITE | MEMORY_COMMIT, &previous);
    assert(status == OS_EOK);
    assert(g_slots[__SlotOf((vaddr_t)previous)].Physical == PHYSICAL_PAGE(0));
    assert(!(g_slots[__SlotOf((vaddr_t)previous)].Flags & MAPPING_NOCACHE));
    memset(previous, PREVIOUS_BYTES, BUFFER_SIZE);
    status = ScMemoryFree((uintptr_t)previous, BUFFER_SIZE);
    assert(status == OS_EOK);
    assert(g_freePageCount == PHYSICAL_PAGES);

    // RAM never saw the previous owner's bytes. They are all dirty lines.
    for (int i = 0; i < PHYSICAL_PAGES; i++) {
        if (i == 2) {
            continue;
        }
        assert(CacheModelCountDirtyLines(PHYSICAL_PAGE(i), PAGE) == CACHE_MODEL_LINES_PER_PAGE);
        assert(CacheModelCountReads(PHYSICAL_PAGE(i), CacheModelAccessDevice, RAM_START, PAGE) == PAGE);
    }
}

/**
 * @brief Creates uncached storage on the pages the previous owner just freed.
 * Checks the state right after creation: the pages, the handover calls, an
 * uncached creator mapping, no line present, zeros in RAM and in the view.
 */
static void
__CreateReusedStorage(
    _Out_ SHMHandle_t* handle)
{
    struct SHMBuffer* buffer;
    oserr_t           status;

    __WriteAsPreviousOwner();
    status = SHMCreateStorage(BUFFER_SIZE, SHMCpuCacheUncached, handle);
    assert(status == OS_EOK);
    assert(handle->Buffer != NULL && handle->Length == BUFFER_SIZE);

    buffer = __Buffer(handle->ID);
    assert(buffer->CpuCache == SHMCpuCacheUncached && SHMBufferUncached(buffer));
    assert(buffer->Flags == (SHM_COMMIT | SHM_CLEAN));
    assert(buffer->Pages[0] == PHYSICAL_PAGE(0));
    assert(buffer->Pages[1] == PHYSICAL_PAGE(1));
    assert(buffer->Pages[2] == PHYSICAL_PAGE(3));

    // One clean and invalidate per run of physically adjacent pages.
    assert(g_cacheCallCount == 2);
    assert(g_cacheCalls[0].Physical == PHYSICAL_PAGE(0) && g_cacheCalls[0].Length == 2 * PAGE);
    assert(g_cacheCalls[1].Physical == PHYSICAL_PAGE(3) && g_cacheCalls[1].Length == PAGE);
    g_cacheCallCount = 0;

    __ExpectUncachedMapping(handle->Buffer, BUFFER_SIZE);
    if (g_cacheWork == __CacheWorkDone) {
        assert(__PresentLines(buffer) == 0);
    }

    // RAM and the view hold zeros. A missing handover cannot be seen yet: the
    // previous owner's dirty lines only show once they are evicted.
    CacheModelSync();
    assert(__RamBytes(buffer, 0) == BUFFER_SIZE);
    assert(__CountBytes(handle->Buffer, BUFFER_SIZE, 0) == BUFFER_SIZE);
}

/**
 * @brief Drops the creator's mapping and reference, the last one. Before
 * that every line of the pages is filled, as speculation may do while the
 * buffer is alive. After it no line may be present and the pages are free.
 */
static void
__ReleaseStorage(
    _InOut_ SHMHandle_t* handle)
{
    paddr_t pages[BUFFER_PAGES];
    oserr_t status;

    memcpy(pages, __Buffer(handle->ID)->Pages, sizeof(pages));
    CacheModelFillAll();
    g_linesAtFree = 0;
    status = SHMDetach(handle);
    assert(status == OS_EOK);
    // The cache work comes before the pages go back to the allocator.
    assert(g_linesAtFree == 0);
    assert(__LiveHandles() == 0);
    assert(g_freePageCount == PHYSICAL_PAGES);

    assert(g_cacheCallCount == 2);
    g_cacheCallCount = 0;
    for (int i = 0; i < BUFFER_PAGES; i++) {
        assert(CacheModelCountPresentLines(pages[i], PAGE) == 0);
    }
}

// MEMORY_UNCHACHEABLE is refused for ordinary memory, for a plain allocation
// and for a clone, and nothing is allocated.
static void
__TestUncacheableFlagRefused(void)
{
    void*   memory = NULL;
    void*   clone = NULL;
    oserr_t status;

    __ResetFixture();
    status = ScMemoryAllocate(
        NULL,
        PAGE,
        MEMORY_READ | MEMORY_WRITE | MEMORY_COMMIT | MEMORY_CLEAN | MEMORY_UNCHACHEABLE,
        &memory
    );
    assert(status == OS_ENOTSUPPORTED && memory == NULL);
    assert(g_freePageCount == PHYSICAL_PAGES);

    status = ScMemoryAllocate(NULL, PAGE, MEMORY_READ | MEMORY_WRITE | MEMORY_COMMIT, &memory);
    assert(status == OS_EOK);
    status = ScMemoryAllocate(memory, PAGE, MEMORY_CLONE | MEMORY_READ | MEMORY_UNCHACHEABLE, &clone);
    assert(status == OS_ENOTSUPPORTED && clone == NULL);
    status = ScMemoryFree((uintptr_t)memory, PAGE);
    assert(status == OS_EOK);
    assert(g_freePageCount == PHYSICAL_PAGES);
    puts("uncached storage: ScMemoryAllocate refuses MEMORY_UNCHACHEABLE");
}

// The reuse scenario under the worst case and the seeded schedules.
static void
__TestReuseHandover(void)
{
    SHMHandle_t handle;

    __ResetFixture();
    __CreateReusedStorage(&handle);
    CacheModelFillAll();
    CacheModelEvictAll();
    assert(__RamBytes(__Buffer(handle.ID), 0) == BUFFER_SIZE);
    assert(__CountBytes(handle.Buffer, BUFFER_SIZE, 0) == BUFFER_SIZE);
    __ReleaseStorage(&handle);

    for (size_t i = 0; i < sizeof(g_seeds) / sizeof(g_seeds[0]); i++) {
        __ResetFixture();
        __CreateReusedStorage(&handle);
        CacheModelRandomEvents(g_seeds[i], 4 * BUFFER_PAGES * CACHE_MODEL_LINES_PER_PAGE);
        assert(__CountBytes(handle.Buffer, BUFFER_SIZE, PREVIOUS_BYTES) == 0);
        assert(__CountBytes(handle.Buffer, BUFFER_SIZE, 0) == BUFFER_SIZE);
        CacheModelEvictAll();
        assert(__RamBytes(__Buffer(handle.ID), 0) == BUFFER_SIZE);
        assert(__CountBytes(handle.Buffer, BUFFER_SIZE, 0) == BUFFER_SIZE);
        __ReleaseStorage(&handle);
    }
    puts("uncached storage: reused pages stay zero under the worst case and seeded schedules");
}

// Control: the same creation with the cache work skipped. The previous
// owner's dirty lines survive the uncached zeroing, and evicting them writes
// the previous owner's bytes over the zeros. This shows that the model and
// the scenario can see a missing handover.
static void
__TestReuseWithoutCacheWork(void)
{
    SHMHandle_t handle;
    oserr_t     status;

    __ResetFixture();
    g_cacheWork = __CacheWorkSkipped;
    __CreateReusedStorage(&handle);
    assert(__PresentLines(__Buffer(handle.ID)) == BUFFER_PAGES * CACHE_MODEL_LINES_PER_PAGE);
    CacheModelEvictAll();
    assert(__CountBytes(handle.Buffer, BUFFER_SIZE, PREVIOUS_BYTES) == BUFFER_SIZE);
    status = SHMDetach(&handle);
    assert(status == OS_EOK && g_freePageCount == PHYSICAL_PAGES);
    puts("uncached storage: without cache work the previous owner's bytes appear (control)");
}

// A write through the creator's view goes to RAM at once and no schedule can
// change it.
static void
__TestCreatorWrites(void)
{
    SHMHandle_t handle;

    for (size_t i = 0; i < sizeof(g_seeds) / sizeof(g_seeds[0]); i++) {
        __ResetFixture();
        __CreateReusedStorage(&handle);
        memset(handle.Buffer, CREATOR_BYTES, BUFFER_SIZE);
        CacheModelSync();
        assert(__RamBytes(__Buffer(handle.ID), CREATOR_BYTES) == BUFFER_SIZE);
        assert(__PresentLines(__Buffer(handle.ID)) == 0);
        CacheModelRandomEvents(g_seeds[i], 4 * BUFFER_PAGES * CACHE_MODEL_LINES_PER_PAGE);
        CacheModelEvictAll();
        assert(__RamBytes(__Buffer(handle.ID), CREATOR_BYTES) == BUFFER_SIZE);
        assert(__CountBytes(handle.Buffer, BUFFER_SIZE, CREATOR_BYTES) == BUFFER_SIZE);
        __ReleaseStorage(&handle);
    }
    puts("uncached storage: writes through the creator's view reach RAM");
}

// Other mappings of the buffer follow its policy: a mapping after an attach,
// and a mapping of a restricted view, as a grant token gives one.
static void
__TestSecondMappings(void)
{
    SHMHandle_t    handle;
    SHMHandle_t    attached = { 0 };
    SHMHandle_t    view = { 0 };
    SHMReference_t source;
    oserr_t        status;

    __ResetFixture();
    __CreateReusedStorage(&handle);

    status = SHMAttach(handle.ID, &attached);
    assert(status == OS_EOK);
    status = SHMMap(&attached, 0, BUFFER_SIZE, SHM_ACCESS_READ | SHM_ACCESS_WRITE);
    assert(status == OS_EOK);

    // The mapping is only reserved. Commit each page as its first access does.
    for (int i = 0; i < BUFFER_PAGES; i++) {
        status = SHMCommitFault(attached.ID, (vaddr_t)attached.Buffer, (vaddr_t)attached.Buffer + (vaddr_t)i * PAGE);
        assert(status == OS_EOK);
    }
    __ExpectUncachedMapping(attached.Buffer, BUFFER_SIZE);
    memset(attached.Buffer, CLIENT_BYTES, BUFFER_SIZE);
    CacheModelSync();
    assert(__PresentLines(__Buffer(handle.ID)) == 0);
    assert(__CountBytes(handle.Buffer, BUFFER_SIZE, CLIENT_BYTES) == BUFFER_SIZE);

    status = SHMResolve(handle.ID, &source);
    assert(status == OS_EOK);
    status = SHMViewCreate(&source, 0, BUFFER_SIZE, GrantTokenScopeRead | GrantTokenScopeWrite, NULL, &view);
    assert(status == OS_EOK);
    status = ReleaseGlobalHandle(source.GlobalHandleID);
    assert(status == OS_EOK);
    status = SHMMap(&view, 0, BUFFER_SIZE, SHM_ACCESS_READ | SHM_ACCESS_WRITE);
    assert(status == OS_EOK);
    __ExpectUncachedMapping(view.Buffer, BUFFER_SIZE);
    memset(view.Buffer, CREATOR_BYTES, BUFFER_SIZE);
    CacheModelSync();
    assert(__PresentLines(__Buffer(handle.ID)) == 0);
    assert(__CountBytes(attached.Buffer, BUFFER_SIZE, CREATOR_BYTES) == BUFFER_SIZE);

    status = SHMDetach(&view);
    assert(status == OS_EOK);
    status = SHMDetach(&attached);
    assert(status == OS_EOK);
    assert(__LiveHandles() == 1);
    __ReleaseStorage(&handle);
    puts("uncached storage: attached and view mappings are uncached");
}

// A clone of the creator's mapping takes the uncached memory type of its
// source, although the caller asks for an ordinary mapping. A clone of
// cached pages stays cached.
static void
__TestClone(void)
{
    SHMHandle_t handle;
    void*       clone = NULL;
    void*       memory = NULL;
    oserr_t     status;

    __ResetFixture();
    __CreateReusedStorage(&handle);
    status = ScMemoryAllocate(handle.Buffer, BUFFER_SIZE, MEMORY_CLONE | MEMORY_READ | MEMORY_WRITE, &clone);
    assert(status == OS_EOK);
    __ExpectUncachedMapping(clone, BUFFER_SIZE);

    // A cached clone would keep this write as dirty lines, and evicting them
    // after the creator's write would bring the clone's bytes back.
    memset(clone, CLONE_BYTES, BUFFER_SIZE);
    CacheModelSync();
    assert(__RamBytes(__Buffer(handle.ID), CLONE_BYTES) == BUFFER_SIZE);
    memset(handle.Buffer, CREATOR_BYTES, BUFFER_SIZE);
    CacheModelSync();
    CacheModelEvictAll();
    assert(__RamBytes(__Buffer(handle.ID), CREATOR_BYTES) == BUFFER_SIZE);

    status = ScMemoryFree((uintptr_t)clone, BUFFER_SIZE);
    assert(status == OS_EOK);
    __ReleaseStorage(&handle);

    // The caller's flags still apply to a clone of cached pages.
    status = ScMemoryAllocate(NULL, PAGE, MEMORY_READ | MEMORY_WRITE | MEMORY_COMMIT, &memory);
    assert(status == OS_EOK);
    status = ScMemoryAllocate(memory, PAGE, MEMORY_CLONE | MEMORY_READ | MEMORY_WRITE, &clone);
    assert(status == OS_EOK);
    assert(!(g_slots[__SlotOf((vaddr_t)clone)].Flags & MAPPING_NOCACHE));
    status = ScMemoryFree((uintptr_t)clone, PAGE);
    assert(status == OS_EOK);
    status = ScMemoryFree((uintptr_t)memory, PAGE);
    assert(status == OS_EOK);
    puts("uncached storage: a clone of the creator's mapping is uncached");
}

static int
__FreeSlots(void)
{
    int count = 0;

    for (int i = 0; i < VIRTUAL_PAGES; i++) {
        if (g_slots[i].State == __SlotFree) {
            count++;
        }
    }
    return count;
}

// A clone over pages with different memory types cannot have one set of
// flags, so it is refused. Here the last page of the creator's uncached
// mapping is followed by an ordinary cached page.
static void
__TestCloneMixedTypes(void)
{
    SHMHandle_t          handle;
    struct MSAllocation* allocation;
    void*                memory = NULL;
    void*                clone = NULL;
    uint8_t*             last;
    int                  freeSlots;
    oserr_t              status;

    __ResetFixture();
    __CreateReusedStorage(&handle);
    last = (uint8_t*)handle.Buffer + (BUFFER_PAGES - 1) * PAGE;
    status = ScMemoryAllocate(NULL, PAGE, MEMORY_READ | MEMORY_WRITE | MEMORY_COMMIT, &memory);
    assert(status == OS_EOK && memory == last + PAGE);
    assert(!(g_slots[__SlotOf((vaddr_t)memory)].Flags & MAPPING_NOCACHE));

    freeSlots = __FreeSlots();
    status = ScMemoryAllocate(last, 2 * PAGE, MEMORY_CLONE | MEMORY_READ | MEMORY_WRITE, &clone);
    assert(status == OS_ENOTSUPPORTED && clone == NULL);
    assert(__FreeSlots() == freeSlots);

    // The refused clone gave back the reference it took on its source.
    allocation = MSAllocationLookup(&g_context, (vaddr_t)handle.Buffer);
    assert(allocation != NULL && allocation->References == 1);

    status = ScMemoryFree((uintptr_t)memory, PAGE);
    assert(status == OS_EOK);
    __ReleaseStorage(&handle);
    puts("uncached storage: a clone over mixed memory types is refused");
}

// A clone of device registers keeps both flags of the device memory type.
static void
__TestCloneDeviceType(void)
{
    paddr_t page = PHYSICAL_PAGE(2);
    vaddr_t source;
    void*   clone = NULL;
    oserr_t status;

    __ResetFixture();
    status = MemorySpaceMap(
        &g_space,
        &(struct MemorySpaceMapOptions) {
            .Pages = &page,
            .Length = PAGE,
            .Mask = __MASK,
            .Flags = MAPPING_USERSPACE | MAPPING_PERSISTENT | MAPPING_COMMIT | MAPPING_NOCACHE | MAPPING_DEVICE,
            .PlacementFlags = MAPPING_PHYSICAL_FIXED | MAPPING_VIRTUAL_PROCESS
        },
        &source
    );
    assert(status == OS_EOK);
    status = ScMemoryAllocate((void*)source, PAGE, MEMORY_CLONE | MEMORY_READ | MEMORY_WRITE, &clone);
    assert(status == OS_EOK);
    assert((g_slots[__SlotOf((vaddr_t)clone)].Flags & (MAPPING_NOCACHE | MAPPING_DEVICE)) ==
           (MAPPING_NOCACHE | MAPPING_DEVICE));
    status = ScMemoryFree((uintptr_t)clone, PAGE);
    assert(status == OS_EOK);
    status = MemorySpaceUnmap(&g_space, source, PAGE);
    assert(status == OS_EOK);
    puts("uncached storage: a clone of device memory keeps the device type");
}

// The lazy commit path zeroes through a cached kernel mapping, so it must
// refuse an uncached buffer before it takes a page.
static void
__TestLazyCommitRefused(void)
{
    SHMHandle_t       handle;
    struct SHMBuffer* buffer;
    paddr_t           page;
    oserr_t           status;

    __ResetFixture();
    __CreateReusedStorage(&handle);
    buffer = __Buffer(handle.ID);

    // Creation commits every page. Take one away to reach the path.
    page = buffer->Pages[1];
    buffer->Pages[1] = 0;
    status = SHMEnsurePhysicalPages(buffer, 1, 1);
    assert(status == OS_ENOTSUPPORTED);
    assert(buffer->Pages[1] == 0 && buffer->PageMapping == 0);
    assert(g_freePageCount == PHYSICAL_PAGES - BUFFER_PAGES);
    buffer->Pages[1] = page;
    __ReleaseStorage(&handle);
    puts("uncached storage: lazy commit is refused");
}

// Failed creations leave no page allocated, no handle and no cache line.
static void
__TestCreationFailures(void)
{
    SHMHandle_t handle = { 0 };
    oserr_t     status;

    __ResetFixture();
    status = SHMCreateStorage(0, SHMCpuCacheUncached, &handle);
    assert(status == OS_EINVALPARAMS);
    status = SHMCreateStorage(PAGE, SHMCpuCacheUncached, NULL);
    assert(status == OS_EINVALPARAMS);
    status = SHMCreateStorage(PAGE, (enum SHMCpuCachePolicy)7, &handle);
    assert(status == OS_EINVALPARAMS);
    status = SHMCreateStorage(SIZE_MAX, SHMCpuCacheUncached, &handle);
    assert(status == OS_EINVALPARAMS);
    assert(__LiveHandles() == 0 && g_cacheCallCount == 0);

    // More pages than the allocator has.
    status = SHMCreateStorage((PHYSICAL_PAGES + 1) * PAGE, SHMCpuCacheUncached, &handle);
    assert(status == OS_EOOM);
    assert(__LiveHandles() == 0 && g_cacheCallCount == 0);
    assert(g_freePageCount == PHYSICAL_PAGES);

    // The pages were allocated and handed over, then the mapping fails. The
    // release cleans and invalidates them again before they are freed.
    __WriteAsPreviousOwner();
    g_virtualSupply = __VirtualExhausted;
    g_linesAtFree = 0;
    status = SHMCreateStorage(BUFFER_SIZE, SHMCpuCacheUncached, &handle);
    assert(status == OS_EOOM);
    g_virtualSupply = __VirtualAvailable;
    assert(__LiveHandles() == 0 && g_linesAtFree == 0);
    assert(g_freePageCount == PHYSICAL_PAGES);
    assert(g_cacheCallCount == 4);
    for (int i = 0; i < PHYSICAL_PAGES; i++) {
        assert(CacheModelCountPresentLines(PHYSICAL_PAGE(i), PAGE) == 0);
    }
    puts("uncached storage: failed creations leave nothing behind");
}

// The cached policy is ordinary SHM: a cached creator mapping, zeroed, and no
// cache work at creation or release.
static void
__TestCachedPolicy(void)
{
    SHMHandle_t       handle;
    struct SHMBuffer* buffer;
    int               slot;
    oserr_t           status;

    __ResetFixture();
    status = SHMCreateStorage(BUFFER_SIZE, SHMCpuCacheCached, &handle);
    assert(status == OS_EOK);
    buffer = __Buffer(handle.ID);
    assert(buffer->CpuCache == SHMCpuCacheCached && !SHMBufferUncached(buffer));
    slot = __SlotOf((vaddr_t)handle.Buffer);
    for (int i = slot; i < slot + BUFFER_PAGES; i++) {
        assert(!(g_slots[i].Flags & MAPPING_NOCACHE));
    }
    assert(__CountBytes(handle.Buffer, BUFFER_SIZE, 0) == BUFFER_SIZE);
    status = SHMDetach(&handle);
    assert(status == OS_EOK);
    assert(__LiveHandles() == 0 && g_freePageCount == PHYSICAL_PAGES);
    assert(g_cacheCallCount == 0);
    puts("uncached storage: the cached policy creates ordinary SHM with no cache work");
}

/**
 * @brief Creates ordinary committed SHM whose mapping fails after some pages.
 * The memory space takes the pages, and it takes them into the list of the
 * buffer. So both could give them back, and each page must go back once. The
 * allocator checks that.
 */
static void
__TestCommittedCreationFails(void)
{
    static const unsigned int flags[] = { SHM_COMMIT, SHM_COMMIT | SHM_CLEAN };
    SHMHandle_t               handle;
    oserr_t                   status;

    for (size_t i = 0; i < SIZEOF_ARRAY(flags); i++) {
        for (int installed = 0; installed < BUFFER_PAGES; installed++) {
            __ResetFixture();
            memset(&handle, 0, sizeof(handle));
            g_failMappingAt = installed;
            status = SHMCreate(
                &(SHM_t) {
                    .Flags = flags[i],
                    .Access = SHM_ACCESS_READ | SHM_ACCESS_WRITE,
                    .Size = BUFFER_SIZE
                },
                &handle
            );
            g_failMappingAt = -1;
            assert(status == OS_EINCOMPLETE);
            assert(__LiveHandles() == 0 && g_freePageCount == PHYSICAL_PAGES);
        }
    }
    puts("committed SHM: a failed creation gives every page back once");
}

int
main(void)
{
    __TestUncacheableFlagRefused();
    __TestReuseHandover();
    __TestReuseWithoutCacheWork();
    __TestCreatorWrites();
    __TestSecondMappings();
    __TestClone();
    __TestCloneMixedTypes();
    __TestCloneDeviceType();
    __TestLazyCommitRefused();
    __TestCreationFailures();
    __TestCommittedCreationFails();
    __TestCachedPolicy();
    puts("uncached storage: checked with the cache contents model");
    return 0;
}
