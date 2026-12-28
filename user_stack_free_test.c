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
 * Freeing memory of a process, and a stack from MEMORY_STACK in particular.
 *
 * ScMemoryAllocate puts a guard page below such a stack. The page is part of
 * the allocation record and of the heap range, but it has no page table entry,
 * and the caller only gets the top of the stack. The real system calls, memory
 * space code and page fault handler run here against a fake page table, heap and
 * page allocator. The fake page table stops a clear at a page without an entry,
 * as the AArch64 one does. The test checks:
 *   - freeing all usable pages, in one or more steps, frees the record and the
 *     whole heap range, and clears the usable pages only,
 *   - a range that includes the guard page is refused and changes nothing,
 *   - a fault in the guard page is a stack overflow until the stack is gone,
 *   - memory that is not a stack is freed as before,
 *   - a range is refused when a part of it is not user memory, or lies behind
 *     the end of its allocation, and nothing is changed then,
 *   - a clone, a fixed mapping and a lookup only take user memory,
 *   - results reach the caller through the copy function, and a mapping whose
 *     address cannot be reported is removed again,
 *   - only an allocation that commits its pages asks the kernel heap for a list
 *     of physical pages,
 *   - a range of any size is cleared with a list of bounded size, and a frame is
 *     freed only after the CPUs have dropped its translation,
 *   - a user copy takes a range over several mappings, with and without an
 *     allocation record, and refuses it when one of its pages was freed.
 */

#include <arch/mmu.h>
#include <arch/utils.h>
#include <capabilities.h>
#include <debug.h>
#include <handles/global.h>
#include <heap.h>
#include <machine.h>
#include <memoryspace.h>
#include <mutex.h>
#include <os/memory_space.h>
#include <shm/shm.h>
#include <shm/view.h>
#include <threading.h>
#include <utils/dynamic_memory_pool.h>
#include <utils/static_memory_pool.h>
#include "../kernel/memory/space/private.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

oserr_t ScMemoryAllocate(void*, size_t, unsigned int, void**);
oserr_t ScMemoryFree(uintptr_t, size_t);
oserr_t ScMemoryQueryAllocation(void*, OSMemoryDescriptor_t*);
oserr_t ScMemoryQueryAttributes(void*, size_t, unsigned int*);
oserr_t ScGetThreadMemorySpaceHandle(uuid_t, uuid_t*);
oserr_t ScMapThreadMemoryRegion(uuid_t, uintptr_t, void**, void**);

#define PAGE            4096UL
#define PAGE_LIMIT      0x10000
#define HEAP_LIMIT      64
#define FRAME_BASE      0x80000000UL
#define HEAP_BASE       0x500000000000UL
#define HEAP_SIZE       (PAGE_LIMIT * PAGE)
#define CODE_BASE       0x400000000000UL
#define CODE_SIZE       (16 * PAGE)
#define THREAD_BASE     0x600000000000UL
#define THREAD_SIZE     (16 * PAGE)
#define KERNEL_ADDRESS  0xffff800000000000UL
#define PROCESS_CONTEXT 7
#define PROCESS_THREAD  8
#define PROCESS_SPACE   9
#define STACK_PAGES     40 // More than one word of the page bitmap
#define STACK_SIZE      (STACK_PAGES * PAGE)
#define STACK_FLAGS     (MEMORY_STACK | MEMORY_READ | MEMORY_WRITE)

// The page list of this many pages has a size that nothing else here asks for.
#define LIST_PAGES      300
#define LIST_BYTES      (LIST_PAGES * sizeof(uintptr_t))

// The number of pages that the kernel clears in one step (__CLEAR_BATCH_PAGES).
#define BATCH_PAGES     4096

// The most pages of one attribute lookup (__ATTRIBUTES_PER_PART), and a range
// that needs several lookups. The limit ends a loop that never finishes.
#define PART_PAGES      64
#define QUERY_PAGES     200
#define LOOKUP_LIMIT    64

enum __PageState {
    __PageFree,
    __PageReserved,
    __PageCommitted
};

// One entry of the fake page table. The index is the page number in the heap.
struct __Page {
    enum __PageState State;
    paddr_t          Frame;
    unsigned int     Flags;
};

enum __FrameState {
    __FrameFree,
    __FrameAllocated,
    __FrameZeroed,
    __FrameMapped,
    __FrameCleared, // The entry is gone, but a CPU can still use the translation.
    __FrameSynced
};

// One page frame, and the page it was mapped at when its entry was cleared.
struct __Frame {
    enum __FrameState State;
    vaddr_t           Address;
};

enum __RangeState {
    __RangeUnused,
    __RangeAllocated,
    __RangeFreed
};

// One range that the fake heap has handed out.
struct __HeapRange {
    enum __RangeState State;
    vaddr_t           Address;
    size_t            Length;
};

static struct __Page      g_pages[PAGE_LIMIT];
static struct __Frame     g_frames[PAGE_LIMIT];
static struct __HeapRange g_heapRanges[HEAP_LIMIT];
static vaddr_t            g_nextHeapAddress;
static bool               g_heapEmpty;
static bool               g_failMapping;
static bool               g_failZeroing;
static int                g_installLimit; // Page table entries that can still be made, or -1.
static bool               g_failPageList;
static paddr_t            g_nextFrame;
static int                g_framesInUse;
static int                g_pagesCleared;
static int                g_clearCalls;
static int                g_syncCalls;
static size_t             g_syncedLength;
static size_t             g_largestObject;
static int                g_liveObjects;
static int                g_pageLists;
static MemorySpace_t      g_space;
static struct MSContext   g_context;
static SystemMachine_t    g_machine;
static Mutex_t*           g_heldLocks[4];
static int                g_lookups;
static vaddr_t            g_lookupEnd;

// Stands for kernel memory that a caller passes as the address of a result.
static uint8_t g_kernelOutput[64];

// The number of copies to user memory that succeed. Negative means all of them.
static int g_copiesLeft;

// Set while attributes are looked up. The parts have a bounded size then, and each
// part is written with one copy. g_partCopies counts them, and g_firstPart is the
// number of bytes in the first one.
static bool   g_checkParts;
static int    g_partCopies;
static size_t g_firstPart;

// The last access to user memory by the real copy functions.
static uintptr_t g_accessAddress;
static size_t    g_accessLength;
static int       g_accessCalls;
static int       g_lockCalls;

void*
kmalloc(
    _In_ size_t size)
{
    if (size == LIST_BYTES) {
        g_pageLists++;
        if (g_failPageList) {
            return NULL;
        }
    }
    if (size > g_largestObject) {
        g_largestObject = size;
    }
    g_liveObjects++;
    return malloc(size);
}

void
kfree(
    _In_ void* object)
{
    if (object != NULL) {
        g_liveObjects--;
    }
    free(object);
}

static int
__LockIndex(
    _In_ const Mutex_t* mutex)
{
    for (int i = 0; i < (int)SIZEOF_ARRAY(g_heldLocks); i++) {
        if (g_heldLocks[i] == mutex) {
            return i;
        }
    }
    return -1;
}

void
MutexLock(
    _In_ Mutex_t* mutex)
{
    int free = __LockIndex(NULL);

    // A second lock by the same thread would wait forever.
    assert(__LockIndex(mutex) == -1);
    assert(free != -1);
    g_lockCalls++;
    g_heldLocks[free] = mutex;
}

oserr_t
MutexTryLock(
    _In_ Mutex_t* mutex)
{
    // Nobody else takes a lock in this test.
    MutexLock(mutex);
    return OS_EOK;
}

void
MutexUnlock(
    _In_ Mutex_t* mutex)
{
    int index = __LockIndex(mutex);

    assert(index != -1);
    g_heldLocks[index] = NULL;
}

// The real copies only take pages that the page table maps for the user, and the
// variables of this test are not in the fake one. So the linker sends the copies
// here. Every variable counts as user memory except g_kernelOutput.
static bool
__IsKernelOutput(
    _In_ const void* address)
{
    return (uintptr_t)address >= (uintptr_t)&g_kernelOutput[0] &&
        (uintptr_t)address < (uintptr_t)&g_kernelOutput[0] + sizeof(g_kernelOutput);
}

oserr_t
__wrap_MemorySpaceCopyToUser(
    _Out_ void*       userBuffer,
    _In_  const void* kernelBuffer,
    _In_  size_t      length)
{
    // A copy takes the lock of the context, so the caller must not hold it.
    for (size_t i = 0; i < SIZEOF_ARRAY(g_heldLocks); i++) {
        assert(g_heldLocks[i] == NULL);
    }
    if (g_checkParts) {
        g_firstPart = g_partCopies == 0 ? length : g_firstPart;
        g_partCopies++;
    }
    if (userBuffer == NULL || __IsKernelOutput(userBuffer) || g_copiesLeft == 0) {
        return OS_EINVALPARAMS;
    }
    if (g_copiesLeft > 0) {
        g_copiesLeft--;
    }
    memcpy(userBuffer, kernelBuffer, length);
    return OS_EOK;
}

// The allocation list is not shared between threads here.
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

void*
LookupGlobalHandle(
    _In_ uuid_t       handle,
    _In_ HandleType_t type)
{
    assert(handle == PROCESS_CONTEXT && type == HandleTypeMSContext);
    return &g_context;
}

oserr_t
AcquireGlobalHandle(
    _In_  uuid_t       handleId,
    _In_  HandleType_t handleType,
    _Out_ void**       resourceOut)
{
    if (handleId == PROCESS_THREAD) {
        assert(handleType == HandleTypeThread);
        *resourceOut = &g_space;
        return OS_EOK;
    }
    *resourceOut = LookupGlobalHandle(handleId, handleType);
    return OS_EOK;
}

oserr_t
CapabilityVerify(
    _In_ Capabilities_t capabilities)
{
    assert(capabilities == CAPABILITY_MEMORYSPACE_MANAGEMENT);
    return OS_EOK;
}

// The context lives for the whole test, so its references are not counted.
oserr_t
ReleaseGlobalHandle(
    _In_ uuid_t handleId)
{
    assert(handleId == PROCESS_CONTEXT || handleId == PROCESS_THREAD);
    return OS_EINCOMPLETE;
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

oserr_t
SHMViewValidateMapping(
    _In_ const struct SHMView* view,
    _In_ size_t                offset,
    _In_ size_t                length,
    _In_ unsigned int          flags)
{
    (void)view;
    (void)offset;
    (void)length;
    (void)flags;
    assert(!"shared memory is not used in this test");
    return OS_ENOTSUPPORTED;
}

uuid_t
SHMViewBufferID(
    _In_ const SHMView_t* view)
{
    (void)view;
    assert(!"shared memory is not used in this test");
    return UUID_INVALID;
}

oserr_t
SHMViewValidatePhysicalPages(
    _In_ const SHMView_t* view,
    _In_ size_t           offset,
    _In_ const uintptr_t* pages,
    _In_ size_t           pageCount)
{
    (void)view;
    (void)offset;
    (void)pages;
    (void)pageCount;
    assert(!"shared memory is not used in this test");
    return OS_ENOTSUPPORTED;
}

oserr_t
SHMCommitFault(
    _In_ uuid_t  shmID,
    _In_ vaddr_t mappingAddress,
    _In_ vaddr_t faultAddress)
{
    (void)shmID;
    (void)mappingAddress;
    (void)faultAddress;
    assert(!"shared memory is not used in this test");
    return OS_ENOTSUPPORTED;
}

SystemMachine_t*
GetMachine(void)
{
    return &g_machine;
}

SystemDomain_t*
GetCurrentDomain(void)
{
    return NULL;
}

uuid_t
ArchGetProcessorCoreId(void)
{
    return 0;
}

// The calling thread is only passed on, never looked into.
Thread_t*
ThreadCurrentForCore(
    _In_ uuid_t coreId)
{
    (void)coreId;
    return (Thread_t*)&g_space;
}

MemorySpace_t*
ThreadMemorySpace(
    _In_ Thread_t* thread)
{
    assert(thread == (Thread_t*)&g_space);
    return &g_space;
}

uuid_t
ThreadMemorySpaceHandle(
    _In_ Thread_t* thread)
{
    assert(thread == (Thread_t*)&g_space);
    return PROCESS_SPACE;
}

static struct __HeapRange*
__FindHeapRange(
    _In_ vaddr_t address)
{
    for (int i = 0; i < HEAP_LIMIT; i++) {
        if (g_heapRanges[i].State != __RangeUnused &&
            address >= g_heapRanges[i].Address &&
            address < g_heapRanges[i].Address + g_heapRanges[i].Length) {
            return &g_heapRanges[i];
        }
    }
    return NULL;
}

// Whole pages are handed out. Addresses are never used twice, and one page is
// left out after each range.
uintptr_t
DynamicMemoryPoolAllocate(
    _In_ DynamicMemoryPool_t* pool,
    _In_ size_t               size)
{
    vaddr_t address = g_nextHeapAddress;

    assert(pool == &g_context.Heap);
    assert(size != 0);
    size = DIVUP(size, PAGE) * PAGE;
    if (g_heapEmpty) {
        return 0;
    }

    for (int i = 0; i < HEAP_LIMIT; i++) {
        if (g_heapRanges[i].State == __RangeUnused) {
            g_heapRanges[i] = (struct __HeapRange) { __RangeAllocated, address, size };
            g_nextHeapAddress += size + PAGE;
            return address;
        }
    }
    assert(!"the fake heap has no room for another range");
    return 0;
}

// A range must be given back by its first address, and only once.
void
DynamicMemoryPoolFree(
    _In_ DynamicMemoryPool_t* pool,
    _In_ uintptr_t            address)
{
    struct __HeapRange* range = __FindHeapRange(address);

    assert(pool == &g_context.Heap);
    assert(range != NULL && range->Address == address);
    assert(range->State == __RangeAllocated);
    range->State = __RangeFreed;
}

int
DynamicMemoryPoolContains(
    _In_ DynamicMemoryPool_t* pool,
    _In_ uintptr_t            address)
{
    return pool == &g_context.Heap && __FindHeapRange(address) != NULL;
}

uintptr_t
StaticMemoryPoolAllocate(
    _In_ StaticMemoryPool_t* pool,
    _In_ size_t              size)
{
    (void)pool;
    (void)size;
    assert(!"global memory is not used in this test");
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

static struct __Frame*
__FindFrame(
    _In_ paddr_t address)
{
    assert(address >= FRAME_BASE && address % PAGE == 0);
    assert((address - FRAME_BASE) / PAGE < PAGE_LIMIT);
    return &g_frames[(address - FRAME_BASE) / PAGE];
}

oserr_t
AllocatePhysicalMemory(
    _In_  size_t     pageMask,
    _In_  int        pageCount,
    _Out_ uintptr_t* pages)
{
    (void)pageMask;
    assert(pages != NULL);
    for (int i = 0; i < pageCount; i++) {
        pages[i] = g_nextFrame;
        __FindFrame(g_nextFrame)->State = __FrameAllocated;
        g_nextFrame += PAGE;
    }
    g_framesInUse += pageCount;
    return OS_EOK;
}

// A frame can be used for something else at once, so no CPU may still have a
// translation to it. It was never mapped, or its page was synced. A second free
// of the same frame fails here too.
void
FreePhysicalMemory(
    _In_ int              pageCount,
    _In_ const uintptr_t* pages)
{
    struct __Frame* frame;

    for (int i = 0; i < pageCount; i++) {
        frame = __FindFrame(pages[i]);
        assert(frame->State == __FrameAllocated || frame->State == __FrameZeroed ||
               frame->State == __FrameSynced);
        frame->State = __FrameFree;
    }
    g_framesInUse -= pageCount;
}

void
MSSync(
    _In_ MemorySpace_t* memorySpace,
    _In_ uintptr_t      address,
    _In_ size_t         size)
{
    assert(memorySpace == &g_space);
    g_syncCalls++;
    g_syncedLength += size;
    for (int i = 0; i < PAGE_LIMIT; i++) {
        if (g_frames[i].State == __FrameCleared && g_frames[i].Address >= address &&
            g_frames[i].Address < address + size) {
            g_frames[i].State = __FrameSynced;
        }
    }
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
    assert(!"no code is written in this test");
}

// Nobody may use a frame that is zeroed now, so it has no mapping yet.
oserr_t
ArchMmuZeroFrame(
    _In_ paddr_t      frame,
    _In_ unsigned int flags)
{
    assert(flags & MAPPING_CLEAN);
    assert(__FindFrame(frame)->State == __FrameAllocated);
    if (g_failZeroing) {
        return OS_EINVALPARAMS;
    }
    __FindFrame(frame)->State = __FrameZeroed;
    return OS_EOK;
}

// Another thread can use a frame as soon as it is mapped. So the frame of a clean page must
// be zeroed by then, and nobody pays for zeroing any other one.
static void
__MapFrame(
    _In_ paddr_t      frame,
    _In_ unsigned int flags)
{
    enum __FrameState state = __FindFrame(frame)->State;

    if (flags & MAPPING_CLEAN) {
        assert(state == __FrameZeroed);
    } else {
        assert(state != __FrameZeroed);
    }
    __FindFrame(frame)->State = __FrameMapped;
}

static struct __Page*
__FindPage(
    _In_ vaddr_t address)
{
    struct __Page* page;

    assert(address >= HEAP_BASE && address % PAGE == 0);
    assert((address - HEAP_BASE) / PAGE < PAGE_LIMIT);
    page = &g_pages[(address - HEAP_BASE) / PAGE];
    return page->State != __PageFree ? page : NULL;
}

static oserr_t
__AddPage(
    _In_ enum __PageState state,
    _In_ vaddr_t          address,
    _In_ paddr_t          frame,
    _In_ unsigned int     flags)
{
    assert(frame % PAGE == 0);
    if (__FindPage(address) != NULL) {
        return OS_EEXISTS;
    }
    if (g_installLimit == 0) {
        return OS_EINCOMPLETE;
    }
    g_installLimit -= g_installLimit > 0 ? 1 : 0;
    g_pages[(address - HEAP_BASE) / PAGE] = (struct __Page) { state, frame, flags };
    if (state == __PageCommitted) {
        __MapFrame(frame, flags);
    }
    return OS_EOK;
}

oserr_t
ArchMmuReserveVirtualPages(
    _In_  MemorySpace_t* memorySpace,
    _In_  vaddr_t        startAddress,
    _In_  int            pageCount,
    _In_  unsigned int   attributes,
    _Out_ int*           pagesReservedOut)
{
    oserr_t status = OS_EOK;

    assert(memorySpace == &g_space);
    *pagesReservedOut = 0;
    for (int i = 0; i < pageCount && status == OS_EOK; i++) {
        status = __AddPage(__PageReserved, startAddress + (vaddr_t)i * PAGE, 0, attributes);
        *pagesReservedOut += status == OS_EOK ? 1 : 0;
    }
    return status;
}

oserr_t
ArchMmuSetVirtualPages(
    _In_  MemorySpace_t* memorySpace,
    _In_  vaddr_t        startAddress,
    _In_  const paddr_t* physicalAddressValues,
    _In_  int            pageCount,
    _In_  unsigned int   attributes,
    _Out_ int*           pagesUpdatedOut)
{
    oserr_t status = OS_EOK;

    assert(memorySpace == &g_space);
    *pagesUpdatedOut = 0;
    if (g_failMapping) {
        return OS_EOOM;
    }
    for (int i = 0; i < pageCount && status == OS_EOK; i++) {
        status = __AddPage(__PageCommitted, startAddress + (vaddr_t)i * PAGE,
                           physicalAddressValues[i], attributes);
        *pagesUpdatedOut += status == OS_EOK ? 1 : 0;
    }
    return status;
}

oserr_t
ArchMmuCommitVirtualPage(
    _In_  MemorySpace_t* memorySpace,
    _In_  vaddr_t        startAddress,
    _In_  const paddr_t* physicalAddresses,
    _In_  int            pageCount,
    _Out_ int*           pagesComittedOut)
{
    struct __Page* page;

    assert(memorySpace == &g_space);
    *pagesComittedOut = 0;
    for (int i = 0; i < pageCount; i++) {
        page = __FindPage(startAddress + (vaddr_t)i * PAGE);
        if (page == NULL || page->State != __PageReserved) {
            return OS_ENOENT;
        }
        page->State = __PageCommitted;
        page->Frame = physicalAddresses[i];
        page->Flags |= MAPPING_COMMIT;
        __MapFrame(page->Frame, page->Flags);
        (*pagesComittedOut)++;
    }
    return OS_EOK;
}

// Stops at the first page without an entry, as the AArch64 page tables do.
oserr_t
ArchMmuClearVirtualPages(
    _In_  MemorySpace_t* memorySpace,
    _In_  vaddr_t        startAddress,
    _In_  int            pageCount,
    _In_  paddr_t*       freedAddresses,
    _Out_ int*           freedAddressesCountOut,
    _Out_ int*           pagesClearedOut)
{
    struct __Page* page;

    assert(memorySpace == &g_space);
    *freedAddressesCountOut = 0;
    *pagesClearedOut = 0;
    g_clearCalls++;
    for (int i = 0; i < pageCount; i++) {
        page = __FindPage(startAddress + (vaddr_t)i * PAGE);
        if (page == NULL) {
            return OS_ENOENT;
        }
        if (page->State == __PageCommitted && !(page->Flags & MAPPING_PERSISTENT)) {
            // A caller that keeps the frames gives no list.
            if (freedAddresses != NULL) {
                freedAddresses[(*freedAddressesCountOut)++] = page->Frame;
            }
            *__FindFrame(page->Frame) = (struct __Frame) {
                __FrameCleared, startAddress + (vaddr_t)i * PAGE
            };
        }
        page->State = __PageFree;
        (*pagesClearedOut)++;
        g_pagesCleared++;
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
    struct __Page* page;

    assert(memorySpace == &g_space);
    *pagesRetrievedOut = 0;
    for (int i = 0; i < pageCount; i++) {
        page = __FindPage(startAddress + (vaddr_t)i * PAGE);
        if (page == NULL || page->State != __PageCommitted) {
            return OS_ENOENT;
        }
        physicalAddressValues[i] = page->Frame;
        (*pagesRetrievedOut)++;
    }
    return OS_EOK;
}

// Stops at g_lookupEnd, as x86 does at an address without a page table.
oserr_t
ArchMmuGetPageAttributes(
    _In_  MemorySpace_t* memorySpace,
    _In_  vaddr_t        startAddress,
    _In_  int            pageCount,
    _Out_ unsigned int*  attributeValues,
    _Out_ int*           pagesRetrievedOut)
{
    struct __Page* page;

    assert(memorySpace == &g_space);
    startAddress &= ~(PAGE - 1);
    g_lookups++;
    assert(!g_checkParts || (pageCount <= PART_PAGES && g_lookups <= LOOKUP_LIMIT));
    for (int i = 0; i < pageCount; i++) {
        if (g_lookupEnd != 0 && startAddress + (vaddr_t)i * PAGE >= g_lookupEnd) {
            *pagesRetrievedOut = i;
            return i == 0 ? OS_ENOENT : OS_EINCOMPLETE;
        }
        page = __FindPage(startAddress + (vaddr_t)i * PAGE);
        attributeValues[i] = page != NULL ? page->Flags : 0;
    }
    *pagesRetrievedOut = pageCount;
    return OS_EOK;
}

oserr_t
ArchMmuSetContiguousVirtualPages(
    _In_  MemorySpace_t* memorySpace,
    _In_  vaddr_t        startAddress,
    _In_  paddr_t        physicalStart,
    _In_  int            pageCount,
    _In_  unsigned int   attributes,
    _Out_ int*           pagesUpdatedOut)
{
    oserr_t status = OS_EOK;

    assert(memorySpace == &g_space && (attributes & MAPPING_COMMIT));
    *pagesUpdatedOut = 0;
    for (int i = 0; i < pageCount && status == OS_EOK; i++) {
        status = __AddPage(__PageCommitted, startAddress + (vaddr_t)i * PAGE, physicalStart + (paddr_t)i * PAGE, attributes);
        *pagesUpdatedOut += status == OS_EOK ? 1 : 0;
    }
    return status;
}

static void
__ResetFixture(void)
{
    memset(g_pages, 0, sizeof(g_pages));
    memset(g_frames, 0, sizeof(g_frames));
    memset(g_heapRanges, 0, sizeof(g_heapRanges));
    memset(g_heldLocks, 0, sizeof(g_heldLocks));
    memset(&g_context, 0, sizeof(g_context));
    list_construct(&g_context.Allocations);
    g_machine.MemoryGranularity = PAGE;

    // The length of the thread region is its last offset, as in the kernel.
    g_machine.MemoryMap.UserCode = (SystemMemoryRange_t) { .Start = CODE_BASE, .Length = CODE_SIZE };
    g_machine.MemoryMap.UserHeap = (SystemMemoryRange_t) { .Start = HEAP_BASE, .Length = HEAP_SIZE };
    g_machine.MemoryMap.ThreadLocal = (SystemMemoryRange_t) { .Start = THREAD_BASE, .Length = THREAD_SIZE - 1 };
    g_space = (MemorySpace_t) {
        .GroupGlobalHandleID = PROCESS_CONTEXT, .Flags = MEMORY_SPACE_APPLICATION
    };
    g_nextHeapAddress = HEAP_BASE;
    g_heapEmpty = false;
    g_failMapping = false;
    g_failZeroing = false;
    g_installLimit = -1;
    g_failPageList = false;
    g_nextFrame = FRAME_BASE;
    g_framesInUse = 0;
    g_pagesCleared = 0;
    g_clearCalls = 0;
    g_syncCalls = 0;
    g_syncedLength = 0;
    g_largestObject = 0;
    g_liveObjects = 0;
    g_pageLists = 0;
    g_lookups = 0;
    g_lookupEnd = 0;
    g_copiesLeft = -1;
    memset(g_kernelOutput, 0xa5, sizeof(g_kernelOutput));
}

// Counts the page table entries that are in use.
static int
__CountPages(void)
{
    int count = 0;

    for (int i = 0; i < PAGE_LIMIT; i++) {
        count += g_pages[i].State != __PageFree ? 1 : 0;
    }
    return count;
}

// Everything that was allocated must be gone, and no lock left held.
static void
__ExpectEverythingFreed(void)
{
    for (int i = 0; i < HEAP_LIMIT; i++) {
        assert(g_heapRanges[i].State != __RangeAllocated);
    }
    for (size_t i = 0; i < SIZEOF_ARRAY(g_heldLocks); i++) {
        assert(g_heldLocks[i] == NULL);
    }
    assert(list_count(&g_context.Allocations) == 0);
    assert(__CountPages() == 0 && g_framesInUse == 0 && g_liveObjects == 0);
}

// Allocates a stack and returns its top. The page below it is a guard page.
static uintptr_t
__AllocateStack(
    _In_ size_t       size,
    _In_ unsigned int extraFlags)
{
    void*     memory = NULL;
    uintptr_t top;
    uintptr_t guard;
    oserr_t   status;

    status = ScMemoryAllocate(NULL, size, STACK_FLAGS | extraFlags, &memory);
    assert(status == OS_EOK && memory != NULL);

    top = (uintptr_t)memory;
    guard = top - size - PAGE;
    assert(__FindHeapRange(guard) != NULL && __FindHeapRange(guard)->Address == guard);
    assert(__FindHeapRange(guard)->Length == size + PAGE);
    assert(__FindPage(guard) == NULL && __FindPage(top) == NULL);
    assert(__FindPage(guard + PAGE) != NULL && __FindPage(top - PAGE) != NULL);
    assert(__CountPages() == (int)(size / PAGE));
    assert(g_framesInUse == ((extraFlags & MEMORY_COMMIT) ? (int)(size / PAGE) : 0));
    return top;
}

static enum OSPageFaultCode
__Fault(
    _In_ uintptr_t address)
{
    Context_t context;

    memset(&context, 0, sizeof(context));
    return DebugPageFault(&context, address);
}

// Tells whether a page is marked as freed in the allocation record.
static bool
__IsMarkedFreed(
    _In_ uintptr_t address)
{
    struct MSAllocation* allocation = MSAllocationLookup(&g_context, address);

    assert(allocation != NULL);
    return bitmap_bits_set(&allocation->Pages, (int)((address - allocation->Address) / PAGE), 1);
}

static void
__TestWholeStack(void)
{
    static const size_t       pages[] = { STACK_PAGES, 1 };
    static const unsigned int flags[] = { 0, MEMORY_COMMIT };
    uintptr_t                 top;
    size_t                    size;
    oserr_t                   status;

    for (size_t i = 0; i < SIZEOF_ARRAY(pages); i++) {
        for (size_t j = 0; j < SIZEOF_ARRAY(flags); j++) {
            __ResetFixture();
            size = pages[i] * PAGE;
            top = __AllocateStack(size, flags[j]);
            status = ScMemoryFree(top - size, size);
            assert(status == OS_EOK);
            assert(g_pagesCleared == (int)pages[i]);
            assert(MSAllocationLookup(&g_context, top - size) == NULL);
            assert(__FindHeapRange(top - size)->State == __RangeFreed);
            __ExpectEverythingFreed();
        }
    }

    // A part of the stack was touched, and a byte length is rounded up.
    __ResetFixture();
    top = __AllocateStack(STACK_SIZE, 0);
    assert(__Fault(top - 8) == OSPAGEFAULT_RESULT_MAPPED && g_framesInUse == 1);
    status = ScMemoryFree(top - STACK_SIZE, STACK_SIZE - 100);
    assert(status == OS_EOK && g_pagesCleared == STACK_PAGES);
    __ExpectEverythingFreed();
    puts("stack free: all usable pages free the record and the whole range");
}

static void
__TestPartialFrees(void)
{
    // Page numbers inside the usable part of the stack, in the order they go.
    static const struct {
        size_t First;
        size_t Count;
    } steps[][3] = {
        { { 0, 1 }, { 1, 33 }, { 34, 6 } },
        { { 34, 6 }, { 1, 33 }, { 0, 1 } },
        { { 1, 33 }, { 0, 1 }, { 34, 6 } }
    };
    uintptr_t top;
    uintptr_t bottom;
    oserr_t   status;

    for (size_t i = 0; i < SIZEOF_ARRAY(steps); i++) {
        __ResetFixture();
        top = __AllocateStack(STACK_SIZE, (i & 1) ? MEMORY_COMMIT : 0);
        bottom = top - STACK_SIZE;
        for (size_t j = 0; j < 3; j++) {
            status = ScMemoryFree(bottom + steps[i][j].First * PAGE, steps[i][j].Count * PAGE);
            if (j == 2) {
                assert(status == OS_EOK);
                break;
            }

            // The range and the guard page stay until the last page is freed.
            assert(status == OS_EINCOMPLETE);
            assert(__FindHeapRange(bottom)->State == __RangeAllocated);
            assert(__IsMarkedFreed(bottom + steps[i][j].First * PAGE));
            assert(!__IsMarkedFreed(bottom - PAGE));
            assert(__Fault(bottom - 1) == OSPAGEFAULT_RESULT_OVERFLOW);
        }
        assert(g_pagesCleared == STACK_PAGES);
        __ExpectEverythingFreed();
    }
    puts("stack free: partial frees in any order end in one complete free");
}

static void
__TestGuardPageRefused(void)
{
    static const size_t lengths[] = { PAGE, 2 * PAGE, STACK_SIZE, STACK_SIZE + PAGE };
    uintptr_t           top;
    uintptr_t           guard;
    oserr_t             status;

    __ResetFixture();
    top = __AllocateStack(STACK_SIZE, MEMORY_COMMIT);
    guard = top - STACK_SIZE - PAGE;
    for (size_t i = 0; i < SIZEOF_ARRAY(lengths); i++) {
        // An address inside the page counts as the page.
        for (uintptr_t offset = 0; offset < PAGE; offset += PAGE / 2) {
            status = ScMemoryFree(guard + offset, lengths[i]);
            assert(status == OS_EINVALPARAMS);
            assert(__CountPages() == STACK_PAGES && g_framesInUse == STACK_PAGES);
            assert(g_pagesCleared == 0 && __FindHeapRange(guard)->State == __RangeAllocated);
            for (uintptr_t page = guard; page < top; page += PAGE) {
                assert(!__IsMarkedFreed(page));
            }
            assert(bitmap_bits_clear_count(&MSAllocationLookup(&g_context, guard)->Pages) == STACK_PAGES + 1);
        }
    }

    // The refused calls did no harm.
    status = ScMemoryFree(top - STACK_SIZE, STACK_SIZE);
    assert(status == OS_EOK);
    __ExpectEverythingFreed();
    puts("stack free: a range with the guard page is refused and changes nothing");
}

static void
__TestFaults(void)
{
    uintptr_t top;
    uintptr_t bottom;
    oserr_t   status;

    __ResetFixture();
    top = __AllocateStack(STACK_SIZE, 0);
    bottom = top - STACK_SIZE;
    assert(__Fault(bottom - 1) == OSPAGEFAULT_RESULT_OVERFLOW);
    assert(__Fault(bottom - PAGE) == OSPAGEFAULT_RESULT_OVERFLOW);
    assert(__Fault(bottom + 5) == OSPAGEFAULT_RESULT_MAPPED);
    assert(g_framesInUse == 1 && __FindPage(bottom)->State == __PageCommitted);

    // A freed page is gone for good. The guard page still guards the rest.
    status = ScMemoryFree(bottom + PAGE, PAGE);
    assert(status == OS_EINCOMPLETE);
    assert(__Fault(bottom + PAGE + 5) == OSPAGEFAULT_RESULT_FAULT);
    assert(__Fault(bottom - 1) == OSPAGEFAULT_RESULT_OVERFLOW);
    assert(__Fault(bottom + 2 * PAGE) == OSPAGEFAULT_RESULT_MAPPED);

    status = ScMemoryFree(bottom, PAGE);
    assert(status == OS_EINCOMPLETE);
    status = ScMemoryFree(bottom + 2 * PAGE, STACK_SIZE - 2 * PAGE);
    assert(status == OS_EOK);
    assert(__Fault(bottom - 1) == OSPAGEFAULT_RESULT_FAULT);
    __ExpectEverythingFreed();
    puts("stack free: the guard page reports an overflow until the stack is gone");
}

static void
__TestOtherMemory(void)
{
    static const unsigned int flags[] = { 0, MEMORY_COMMIT };
    void*                     memory;
    uintptr_t                 address;
    oserr_t                   status;

    for (size_t i = 0; i < SIZEOF_ARRAY(flags); i++) {
        __ResetFixture();
        status = ScMemoryAllocate(NULL, 4 * PAGE, MEMORY_READ | MEMORY_WRITE | flags[i], &memory);
        assert(status == OS_EOK && __FindHeapRange((uintptr_t)memory)->Length == 4 * PAGE);
        status = ScMemoryFree((uintptr_t)memory, 4 * PAGE);
        assert(status == OS_EOK && g_pagesCleared == 4);
        __ExpectEverythingFreed();

        // The first page is an ordinary page and must be freed by the caller.
        status = ScMemoryAllocate(NULL, 4 * PAGE, MEMORY_READ | MEMORY_WRITE | flags[i], &memory);
        assert(status == OS_EOK);
        address = (uintptr_t)memory;
        status = ScMemoryFree(address + PAGE, 3 * PAGE);
        assert(status == OS_EINCOMPLETE && !__IsMarkedFreed(address));
        assert(__FindPage(address) != NULL && __FindHeapRange(address)->State == __RangeAllocated);
        status = ScMemoryFree(address, PAGE);
        assert(status == OS_EOK);
        __ExpectEverythingFreed();
    }
    puts("stack free: memory that is not a stack is freed as before");
}

// A clone can be a stack too. Its guard page is in its own range.
static void
__TestClonedStack(void)
{
    uintptr_t top;
    uintptr_t bottom;
    void*     clone = NULL;
    oserr_t   status;

    __ResetFixture();
    top = __AllocateStack(STACK_SIZE, MEMORY_COMMIT);
    bottom = top - STACK_SIZE;
    status = ScMemoryAllocate((void*)bottom, STACK_SIZE, STACK_FLAGS | MEMORY_CLONE, &clone);
    assert(status == OS_EOK && __CountPages() == 2 * STACK_PAGES);

    // The clone still uses the frames of the stack.
    status = ScMemoryFree(bottom, STACK_SIZE);
    assert(status == OS_ELINKS && __CountPages() == 2 * STACK_PAGES);
    assert(!__IsMarkedFreed(bottom) && !__IsMarkedFreed(bottom - PAGE));
    status = ScMemoryFree((uintptr_t)clone, STACK_SIZE);
    assert(status == OS_EOK && g_framesInUse == STACK_PAGES);
    assert(__FindHeapRange((uintptr_t)clone)->State == __RangeFreed);

    // A clone that cannot be mapped leaves nothing behind.
    g_failMapping = true;
    status = ScMemoryAllocate((void*)bottom, STACK_SIZE, STACK_FLAGS | MEMORY_CLONE, &clone);
    assert(status == OS_EOOM && list_count(&g_context.Allocations) == 1);
    g_failMapping = false;

    status = ScMemoryFree(bottom, STACK_SIZE);
    assert(status == OS_EOK);
    __ExpectEverythingFreed();
    puts("stack free: a cloned stack is freed the same way");
}

// A mapping that fails half way is taken back. Other cores can have used its first pages by
// then, so they must forget them, as after an unmap.
static void
__TestFailedMapping(void)
{
    static const struct {
        unsigned int Flags;
        unsigned int PlacementFlags;
    } types[] = {
        { MAPPING_USERSPACE, MAPPING_VIRTUAL_PROCESS },
        { MAPPING_USERSPACE | MAPPING_COMMIT, MAPPING_VIRTUAL_PROCESS },
        { MAPPING_USERSPACE | MAPPING_COMMIT | MAPPING_CLEAN, MAPPING_VIRTUAL_PROCESS },
        { MAPPING_USERSPACE | MAPPING_COMMIT, MAPPING_VIRTUAL_PROCESS | MAPPING_PHYSICAL_FIXED },
        { MAPPING_USERSPACE | MAPPING_COMMIT | MAPPING_CLEAN, MAPPING_VIRTUAL_PROCESS | MAPPING_PHYSICAL_FIXED },
        { MAPPING_USERSPACE | MAPPING_COMMIT, MAPPING_VIRTUAL_PROCESS | MAPPING_PHYSICAL_CONTIGUOUS }
    };
    paddr_t pages[3];
    vaddr_t mapping;
    oserr_t status;
    bool    supplied;

    for (size_t i = 0; i < SIZEOF_ARRAY(types); i++) {
        for (int installed = 0; installed < 3; installed++) {
            __ResetFixture();
            g_installLimit = installed;
            supplied = (types[i].PlacementFlags & MAPPING_PHYSICAL_MASK) != 0;
            if (supplied) {
                assert(AllocatePhysicalMemory(0, 3, &pages[0]) == OS_EOK);
            }
            status = MemorySpaceMap(
                &g_space,
                &(struct MemorySpaceMapOptions) {
                    .SHMTag = UUID_INVALID,
                    .Pages = &pages[0],
                    .PhysicalStart = FRAME_BASE,
                    .Length = 3 * PAGE,
                    .Flags = types[i].Flags,
                    .PlacementFlags = types[i].PlacementFlags
                },
                &mapping
            );
            assert(status == OS_EINCOMPLETE && mapping == 0 && __CountPages() == 0);
            assert(g_pagesCleared == installed);

            // One sync for exactly the pages that were there, and none for nothing.
            assert(g_syncCalls == (installed ? 1 : 0));
            assert(g_syncedLength == (size_t)installed * PAGE);
            for (int j = 0; j < PAGE_LIMIT; j++) {
                assert(g_frames[j].State != __FrameMapped && g_frames[j].State != __FrameCleared);
            }

            // Frames that the caller supplied stay with it. All others are free again, and
            // the list names none of them any more, so nobody can free them twice.
            assert(g_framesInUse == (supplied ? 3 : 0));
            for (int j = 0; j < 3 && (types[i].Flags & MAPPING_COMMIT); j++) {
                assert(pages[j] == (supplied ? FRAME_BASE + (paddr_t)j * PAGE : 0));
            }
        }
    }
    puts("failed mapping: the pages that were installed are removed on every core");
}

// Clean pages are zeroed before anybody can use them, on all three ways to get one: with the
// mapping, by the first use, and in a stack.
static void
__TestCleanMemory(void)
{
    static const unsigned int types[] = { MEMORY_READ | MEMORY_WRITE, STACK_FLAGS };
    void*                     memory;
    uintptr_t                 first;
    oserr_t                   status;

    for (size_t i = 0; i < SIZEOF_ARRAY(types); i++) {
        for (int committed = 0; committed < 2; committed++) {
            __ResetFixture();
            status = ScMemoryAllocate(NULL, 3 * PAGE, types[i] | MEMORY_CLEAN | (committed ? MEMORY_COMMIT : 0), &memory);
            assert(status == OS_EOK && g_framesInUse == (committed ? 3 : 0));
            first = (uintptr_t)memory - (types[i] & MEMORY_STACK ? 3 * PAGE : 0);
            if (!committed) {
                assert(__Fault(first + PAGE + 7) == OSPAGEFAULT_RESULT_MAPPED && g_framesInUse == 1);
            }
            assert(__FindPage(first + PAGE)->State == __PageCommitted);
            assert(ScMemoryFree(first, 3 * PAGE) == OS_EOK);
            __ExpectEverythingFreed();
        }
    }

    // A page that cannot be zeroed is not mapped.
    __ResetFixture();
    g_failZeroing = true;
    status = ScMemoryAllocate(NULL, 3 * PAGE, types[0] | MEMORY_CLEAN | MEMORY_COMMIT, &memory);
    assert(status == OS_EINVALPARAMS && __CountPages() == 0 && g_framesInUse == 0);
    status = ScMemoryAllocate(NULL, 3 * PAGE, types[0] | MEMORY_CLEAN, &memory);
    assert(status == OS_EOK);
    first = (uintptr_t)memory;
    assert(__Fault(first) == OSPAGEFAULT_RESULT_FAULT && __FindPage(first)->State == __PageReserved);
    puts("clean memory: every page is zeroed before it is mapped");
}

static void
__TestPageList(void)
{
    static const unsigned int types[] = { MEMORY_READ | MEMORY_WRITE, STACK_FLAGS };
    void*                     memory;
    uintptr_t                 address;
    oserr_t                   status;

    for (size_t i = 0; i < SIZEOF_ARRAY(types); i++) {
        // The list is asked for before the mapping and freed when that fails.
        __ResetFixture();
        g_heapEmpty = true;
        status = ScMemoryAllocate(NULL, LIST_PAGES * PAGE, types[i] | MEMORY_COMMIT, &memory);
        assert(status == OS_EOOM && g_pageLists == 1);
        __ExpectEverythingFreed();

        // Only the record and its bitmap stay allocated.
        __ResetFixture();
        status = ScMemoryAllocate(NULL, LIST_PAGES * PAGE, types[i] | MEMORY_COMMIT, &memory);
        assert(status == OS_EOK && g_pageLists == 1 && g_liveObjects == 2);
        assert(g_framesInUse == LIST_PAGES);

        __ResetFixture();
        g_failPageList = true;
        status = ScMemoryAllocate(NULL, LIST_PAGES * PAGE, types[i] | MEMORY_COMMIT, &memory);
        assert(status == OS_EOOM && g_pageLists == 1);
        __ExpectEverythingFreed();

        // A reservation has no physical pages, so it needs no list.
        status = ScMemoryAllocate(NULL, LIST_PAGES * PAGE, types[i], &memory);
        assert(status == OS_EOK && g_pageLists == 1 && g_liveObjects == 2);
        assert(__CountPages() == LIST_PAGES && g_framesInUse == 0);
        g_failPageList = false;
        address = (uintptr_t)memory - ((types[i] & MEMORY_STACK) ? LIST_PAGES * PAGE : 0);
        status = ScMemoryFree(address, LIST_PAGES * PAGE);
        assert(status == OS_EOK);
        __ExpectEverythingFreed();
    }
    puts("stack free: only a committed allocation asks for a page list");
}

// Frees ranges of up to three batches in one call.
static void
__TestLargeRanges(void)
{
    static const int          pages[] = { 3, BATCH_PAGES, BATCH_PAGES + 1, 2 * BATCH_PAGES + 5 };
    static const unsigned int types[] = {
        MEMORY_READ | MEMORY_WRITE,
        MEMORY_READ | MEMORY_WRITE | MEMORY_COMMIT,
        STACK_FLAGS,
        STACK_FLAGS | MEMORY_COMMIT
    };
    void*     memory;
    uintptr_t address;
    size_t    length;
    int       batches;
    oserr_t   status;

    for (size_t i = 0; i < SIZEOF_ARRAY(pages); i++) {
        for (size_t j = 0; j < SIZEOF_ARRAY(types); j++) {
            __ResetFixture();
            length = (size_t)pages[i] * PAGE;
            batches = (pages[i] + BATCH_PAGES - 1) / BATCH_PAGES;
            status = ScMemoryAllocate(NULL, length, types[j], &memory);
            assert(status == OS_EOK && __CountPages() == pages[i]);
            assert(g_framesInUse == ((types[j] & MEMORY_COMMIT) ? pages[i] : 0));

            address = (uintptr_t)memory - ((types[j] & MEMORY_STACK) ? length : 0);
            g_largestObject = 0;
            status = ScMemoryFree(address, length);
            assert(status == OS_EOK && g_pagesCleared == pages[i]);
            assert(g_largestObject == (size_t)(batches > 1 ? BATCH_PAGES : pages[i]) * sizeof(paddr_t));
            assert(g_clearCalls == batches && g_syncCalls == batches && g_syncedLength == length);
            __ExpectEverythingFreed();
        }
    }
    puts("stack free: large ranges are cleared with a list of bounded size");
}

// A page without an entry stops the clear. What was cleared before it is freed.
static void
__TestClearError(void)
{
    const int hole = BATCH_PAGES + 7;
    void*     memory;
    uintptr_t address;
    oserr_t   status;

    __ResetFixture();
    status = ScMemoryAllocate(NULL, 3 * BATCH_PAGES * PAGE,
                              MEMORY_READ | MEMORY_WRITE | MEMORY_COMMIT, &memory);
    assert(status == OS_EOK);
    address = (uintptr_t)memory;
    __FindPage(address + (vaddr_t)hole * PAGE)->State = __PageFree;

    status = ScMemoryFree(address, 3 * BATCH_PAGES * PAGE);
    assert(status == OS_ENOENT && g_clearCalls == 2 && g_syncCalls == 2);
    assert(g_pagesCleared == hole && g_framesInUse == 3 * BATCH_PAGES - hole);
    for (int i = 0; i < 3 * BATCH_PAGES; i++) {
        assert((__FindPage(address + (vaddr_t)i * PAGE) != NULL) == (i > hole));
    }
    assert(g_liveObjects == 0);
    puts("stack free: an error ends the clear and leaves later batches alone");
}

// Expects a committed allocation that no free has touched. pages counts the
// usable pages, and records also the guard page of a stack.
static void
__ExpectUntouched(
    _In_ uintptr_t address,
    _In_ int       pages,
    _In_ int       records)
{
    struct MSAllocation* allocation = MSAllocationLookup(&g_context, address);

    assert(allocation != NULL && allocation->Length == (size_t)records * PAGE);
    assert(bitmap_bits_clear_count(&allocation->Pages) == records);
    assert(bitmap_bits_clear(&allocation->Pages, 0, records));
    assert(__FindHeapRange(address)->State == __RangeAllocated);
    for (int i = 0; i < pages; i++) {
        assert(__FindPage(address + (vaddr_t)i * PAGE) != NULL);
    }
    assert(g_clearCalls == 0);
}

// Allocates memory directly behind the last allocation, without the usual gap.
static uintptr_t
__AllocateBehind(
    _In_ uintptr_t end,
    _In_ size_t    size)
{
    void*   memory;
    oserr_t status;

    g_nextHeapAddress = end;
    status = ScMemoryAllocate(NULL, size, MEMORY_READ | MEMORY_WRITE | MEMORY_COMMIT, &memory);
    assert(status == OS_EOK && (uintptr_t)memory == end);
    return end;
}

static void
__TestUserRange(void)
{
    static const struct {
        uintptr_t Address;
        size_t    Length;
    } ranges[] = {
        { KERNEL_ADDRESS, PAGE },
        { PAGE, PAGE },
        { HEAP_BASE - 1, 1 },
        { HEAP_BASE - PAGE, 2 * PAGE },
        { HEAP_BASE + HEAP_SIZE, 1 },
        { HEAP_BASE + HEAP_SIZE - PAGE, PAGE + 1 },
        { CODE_BASE, HEAP_BASE - CODE_BASE + PAGE },
        { THREAD_BASE, THREAD_SIZE + 1 },
        { HEAP_BASE, SIZE_MAX },
        { HEAP_BASE, SIZE_MAX - 2 * PAGE },
        { HEAP_BASE, HEAP_SIZE + PAGE },
        { UINTPTR_MAX, 2 }
    };
    void*   memory;
    oserr_t status;

    __ResetFixture();
    status = ScMemoryAllocate(NULL, 4 * PAGE, MEMORY_READ | MEMORY_WRITE | MEMORY_COMMIT, &memory);
    assert(status == OS_EOK && (uintptr_t)memory == HEAP_BASE);
    for (size_t i = 0; i < SIZEOF_ARRAY(ranges); i++) {
        status = ScMemoryFree(ranges[i].Address, ranges[i].Length);
        assert(status == OS_EINVALPARAMS);
        __ExpectUntouched(HEAP_BASE, 4, 4);
        assert(g_framesInUse == 4);
    }

    // The last bytes of the user regions are user memory. Nothing is there.
    status = ScMemoryFree(HEAP_BASE + HEAP_SIZE - PAGE, PAGE);
    assert(status == OS_ENOENT);

    status = ScMemoryFree(HEAP_BASE, 4 * PAGE);
    assert(status == OS_EOK);
    __ExpectEverythingFreed();
    puts("stack free: a range that is not user memory is refused");
}

static void
__TestAllocationRange(void)
{
    // Each range starts inside the first allocation and ends behind it.
    static const struct {
        size_t Offset;
        size_t Length;
    } ranges[] = {
        { 0, 5 * PAGE },
        { 0, 4 * PAGE + 1 },
        { 0, 8 * PAGE },
        { 2 * PAGE, 3 * PAGE },
        { 3 * PAGE, PAGE + 1 },
        { 3 * PAGE + 100, PAGE },
        { 0, 40 * PAGE }
    };
    struct MSCloneSource source;
    void*                memory;
    uintptr_t            first;
    uintptr_t            second;
    oserr_t              status;

    __ResetFixture();
    status = ScMemoryAllocate(NULL, 4 * PAGE, MEMORY_READ | MEMORY_WRITE | MEMORY_COMMIT, &memory);
    assert(status == OS_EOK);
    first = (uintptr_t)memory;
    second = __AllocateBehind(first + 4 * PAGE, 4 * PAGE);
    for (size_t i = 0; i < SIZEOF_ARRAY(ranges); i++) {
        status = ScMemoryFree(first + ranges[i].Offset, ranges[i].Length);
        assert(status == OS_EINVALPARAMS);
        __ExpectUntouched(first, 4, 4);
        __ExpectUntouched(second, 4, 4);
        assert(g_framesInUse == 8);
    }

    // Unmap checks the round up too, so these lengths go to the record itself.
    status = MSAllocationFree(&g_context, first, SIZE_MAX, &source);
    assert(status == OS_EINVALPARAMS);
    status = MSAllocationFree(&g_context, first, SIZE_MAX - PAGE + 2, &source);
    assert(status == OS_EINVALPARAMS);
    status = MSAllocationFree(&g_context, first, SIZE_MAX - PAGE + 1, &source);
    assert(status == OS_EINVALPARAMS);
    __ExpectUntouched(first, 4, 4);

    // A range may end exactly at the end.
    status = ScMemoryFree(first + 2 * PAGE, 2 * PAGE);
    assert(status == OS_EINCOMPLETE && g_framesInUse == 6);
    status = ScMemoryFree(first, 2 * PAGE - 100);
    assert(status == OS_EOK && __CountPages() == 4);
    status = ScMemoryFree(second, 4 * PAGE);
    assert(status == OS_EOK);
    __ExpectEverythingFreed();
    puts("stack free: a range that goes past its allocation is refused");
}

static void
__TestStackRange(void)
{
    uintptr_t top;
    uintptr_t bottom;
    uintptr_t behind;
    oserr_t   status;

    __ResetFixture();
    top = __AllocateStack(STACK_SIZE, MEMORY_COMMIT);
    bottom = top - STACK_SIZE;
    behind = __AllocateBehind(top, 4 * PAGE);
    status = ScMemoryFree(top - PAGE, 2 * PAGE);
    assert(status == OS_EINVALPARAMS);
    status = ScMemoryFree(bottom, STACK_SIZE + PAGE);
    assert(status == OS_EINVALPARAMS);
    __ExpectUntouched(bottom, STACK_PAGES, STACK_PAGES + 1);
    __ExpectUntouched(behind, 4, 4);

    status = ScMemoryFree(top - PAGE, PAGE);
    assert(status == OS_EINCOMPLETE);
    status = ScMemoryFree(bottom, STACK_SIZE - PAGE);
    assert(status == OS_EOK && __CountPages() == 4);
    status = ScMemoryFree(behind, 4 * PAGE);
    assert(status == OS_EOK);
    __ExpectEverythingFreed();
    puts("stack free: a range that goes past the top of a stack is refused");
}

// A clone of bytes inside a page is freed by its address and byte length.
static void
__TestCloneInsidePage(void)
{
    void*   memory;
    void*   clone = NULL;
    oserr_t status;

    __ResetFixture();
    status = ScMemoryAllocate(NULL, 4 * PAGE, MEMORY_READ | MEMORY_WRITE | MEMORY_COMMIT, &memory);
    assert(status == OS_EOK);
    status = ScMemoryAllocate((char*)memory + 100, 2 * PAGE,
                              MEMORY_CLONE | MEMORY_READ | MEMORY_WRITE, &clone);
    assert(status == OS_EOK && (uintptr_t)clone % PAGE == 100 && __CountPages() == 7);

    // One byte more than the three pages of the clone.
    status = ScMemoryFree((uintptr_t)clone, 3 * PAGE - 99);
    assert(status == OS_EINVALPARAMS && __CountPages() == 7);
    status = ScMemoryFree((uintptr_t)clone, 2 * PAGE);
    assert(status == OS_EOK && __CountPages() == 4 && g_framesInUse == 4);
    status = ScMemoryFree((uintptr_t)memory, 4 * PAGE);
    assert(status == OS_EOK);
    __ExpectEverythingFreed();
    puts("stack free: a clone inside a page is freed by its byte range");
}

static void
__ExpectKernelUntouched(void)
{
    for (size_t i = 0; i < sizeof(g_kernelOutput); i++) {
        assert(g_kernelOutput[i] == 0xa5);
    }
}

static void
__TestMappingRange(void)
{
    // Clone sources. Only a part of the last five is outside of user memory. Two
    // of those start in front of a region and end inside it.
    static const struct {
        uintptr_t Address;
        size_t    Length;
    } sources[] = {
        { KERNEL_ADDRESS, PAGE },
        { PAGE, PAGE },
        { HEAP_BASE + HEAP_SIZE - PAGE, 2 * PAGE },
        { HEAP_BASE, HEAP_SIZE + 1 },
        { HEAP_BASE, SIZE_MAX - 2 * PAGE },
        { HEAP_BASE - PAGE, 2 * PAGE },
        { THREAD_BASE - 1, 2 }
    };
    // Fixed mappings, which start at the page of the address. The guard page of
    // a stack is the first page.
    static const struct {
        uintptr_t    Address;
        size_t       Length;
        unsigned int Flags;
    } targets[] = {
        { KERNEL_ADDRESS, PAGE, 0 },
        { KERNEL_ADDRESS, 4 * PAGE, MEMORY_STACK },
        { HEAP_BASE + HEAP_SIZE, PAGE, 0 },
        { HEAP_BASE + HEAP_SIZE - PAGE + 8, PAGE + 1, 0 },
        { HEAP_BASE - PAGE + 8, 2 * PAGE, 0 },
        { HEAP_BASE - PAGE, 4 * PAGE, MEMORY_STACK },
        { HEAP_BASE + HEAP_SIZE - PAGE, 2 * PAGE, MEMORY_STACK },
        { 0, PAGE, 0 }
    };
    void*   memory;
    oserr_t status;

    __ResetFixture();
    for (size_t i = 0; i < SIZEOF_ARRAY(sources); i++) {
        memory = &g_space;
        status = ScMemoryAllocate((void*)sources[i].Address, sources[i].Length,
                                  MEMORY_CLONE | MEMORY_READ | MEMORY_WRITE, &memory);
        assert(status == OS_EINVALPARAMS && memory == &g_space);
        __ExpectEverythingFreed();
    }
    for (size_t i = 0; i < 2 * SIZEOF_ARRAY(targets); i++) {
        memory = &g_space;
        status = ScMemoryAllocate((void*)targets[i / 2].Address, targets[i / 2].Length,
                                  MEMORY_FIXED | targets[i / 2].Flags | ((i & 1) ? MEMORY_COMMIT : 0),
                                  &memory);
        assert(status == OS_EINVALPARAMS && memory == &g_space);
        __ExpectEverythingFreed();
    }

    // The last pages of the heap region, by an address inside the first one.
    status = ScMemoryAllocate((void*)(HEAP_BASE + HEAP_SIZE - 3 * PAGE + 8), 3 * PAGE,
                              MEMORY_FIXED | MEMORY_COMMIT, &memory);
    assert(status == OS_EOK && (uintptr_t)memory == HEAP_BASE + HEAP_SIZE - 3 * PAGE);
    assert(__CountPages() == 3);
    status = ScMemoryAllocate((void*)(HEAP_BASE + 8 * PAGE), 3 * PAGE,
                              MEMORY_FIXED | MEMORY_STACK, &memory);
    assert(status == OS_EOK && (uintptr_t)memory == HEAP_BASE + 11 * PAGE);
    assert(__CountPages() == 5 && __FindPage(HEAP_BASE + 8 * PAGE) == NULL);

    // The call cannot name the address of a fixed clone.
    status = ScMemoryAllocate((void*)(HEAP_BASE + HEAP_SIZE - 3 * PAGE), PAGE,
                              MEMORY_CLONE | MEMORY_FIXED, &memory);
    assert(status == OS_EINVALPARAMS && __CountPages() == 5);
    puts("stack free: clones and fixed mappings only take user memory");
}

// The caller never learns the address, so nothing of the mapping may stay.
static void
__TestUnreportedMapping(void)
{
    static const unsigned int types[] = {
        MEMORY_READ | MEMORY_WRITE,
        STACK_FLAGS,
        MEMORY_FIXED | MEMORY_READ | MEMORY_WRITE,
        MEMORY_FIXED | STACK_FLAGS
    };
    static const size_t lengths[] = { 2 * PAGE, 5 * PAGE - 100 };
    void*               memory;
    void*               clone;
    oserr_t             status;

    for (size_t i = 0; i < 4 * SIZEOF_ARRAY(types); i++) {
        unsigned int flags = types[i / 4] | ((i & 1) ? MEMORY_COMMIT : 0);
        size_t       length = lengths[(i / 2) & 1];
        void*        hint = (flags & MEMORY_FIXED) ? (void*)(HEAP_BASE + 32 * PAGE) : NULL;

        __ResetFixture();
        g_copiesLeft = 0;
        memory = &g_space;
        status = ScMemoryAllocate(hint, length, flags, &memory);
        assert(status == OS_EINVALPARAMS && memory == &g_space);
        assert(g_pagesCleared == (int)(DIVUP(length, PAGE) - (flags == (flags | types[3]) ? 1 : 0)));
        __ExpectEverythingFreed();

        status = ScMemoryAllocate(hint, length, flags, (void**)&g_kernelOutput[0]);
        assert(status == OS_EINVALPARAMS);
        __ExpectKernelUntouched();
        __ExpectEverythingFreed();
    }

    // The source of a clone gets its reference back and can be freed.
    __ResetFixture();
    status = ScMemoryAllocate(NULL, 4 * PAGE, MEMORY_READ | MEMORY_WRITE | MEMORY_COMMIT, &memory);
    assert(status == OS_EOK);
    for (size_t i = 0; i < 2; i++) {
        g_copiesLeft = 0;
        clone = &g_space;
        status = ScMemoryAllocate((char*)memory + 100, 2 * PAGE,
                                  MEMORY_CLONE | MEMORY_READ | (i ? MEMORY_STACK : 0), &clone);
        assert(status == OS_EINVALPARAMS && clone == &g_space);
        assert(__CountPages() == 4 && g_framesInUse == 4);
        assert(list_count(&g_context.Allocations) == 1);
        assert(MSAllocationLookup(&g_context, (vaddr_t)memory)->References == 1);
    }
    status = ScMemoryFree((uintptr_t)memory, 4 * PAGE);
    assert(status == OS_EOK);
    __ExpectEverythingFreed();
    puts("stack free: a mapping whose address cannot be reported is removed");
}

static void
__TestQueryAllocation(void)
{
    OSMemoryDescriptor_t descriptor;
    OSMemoryDescriptor_t untouched;
    uintptr_t            top;
    oserr_t              status;

    __ResetFixture();
    top = __AllocateStack(STACK_SIZE, MEMORY_COMMIT);
    status = ScMemoryQueryAllocation((void*)(top - 5), &descriptor);
    assert(status == OS_EOK && descriptor.SHMTag == UUID_INVALID);
    assert(descriptor.StartAddress == top - STACK_SIZE && descriptor.AllocationSize == STACK_SIZE + PAGE);
    assert(descriptor.Attributes == (MEMORY_READ | MEMORY_WRITE | MEMORY_COMMIT));

    memset(&untouched, 0x5a, sizeof(untouched));
    descriptor = untouched;
    status = ScMemoryQueryAllocation((void*)KERNEL_ADDRESS, &descriptor);
    assert(status == OS_ENOENT && memcmp(&descriptor, &untouched, sizeof(descriptor)) == 0);
    g_copiesLeft = 0;
    status = ScMemoryQueryAllocation((void*)(top - 5), &descriptor);
    assert(status == OS_EINVALPARAMS && memcmp(&descriptor, &untouched, sizeof(descriptor)) == 0);
    g_copiesLeft = -1;
    status = ScMemoryQueryAllocation((void*)(top - 5), (OSMemoryDescriptor_t*)&g_kernelOutput[0]);
    assert(status == OS_EINVALPARAMS);
    __ExpectKernelUntouched();
    puts("stack free: an allocation is described through the copy function");
}

static void
__TestQueryAttributes(void)
{
    // The last two start in front of a region and end inside it.
    static const struct {
        uintptr_t Address;
        size_t    Length;
    } ranges[] = {
        { KERNEL_ADDRESS, PAGE },
        { HEAP_BASE + HEAP_SIZE - PAGE, 2 * PAGE },
        { HEAP_BASE, HEAP_SIZE + 1 },
        { HEAP_BASE, SIZE_MAX },
        { HEAP_BASE - PAGE, 2 * PAGE },
        { THREAD_BASE - 1, 2 }
    };
    // The array starts ten entries before the end of a page.
    static unsigned int memory[3 * PAGE / sizeof(unsigned int)] __attribute__((aligned(PAGE)));
    unsigned int*       results = &memory[PAGE / sizeof(unsigned int) - 10];
    // Two of the stops are the first page of a part, where the lookup finds nothing.
    static const int    stops[] = { 0, 9, PART_PAGES, 100, 2 * PART_PAGES, QUERY_PAGES - 1 };
    void*               pages;
    unsigned int        expected;
    oserr_t             status;

    __ResetFixture();
    status = ScMemoryAllocate(NULL, QUERY_PAGES * PAGE, MEMORY_READ | MEMORY_WRITE, &pages);
    assert(status == OS_EOK && (uintptr_t)pages == HEAP_BASE);
    for (int i = 0; i < QUERY_PAGES; i++) {
        if (i % 7 == 0 || i % 5 == 2) {
            assert(__Fault(HEAP_BASE + (vaddr_t)i * PAGE) == OSPAGEFAULT_RESULT_MAPPED);
        }
    }

    // A length inside the last page counts that page.
    memset(memory, 0x5a, sizeof(memory));
    g_checkParts = true;
    g_partCopies = 0;
    g_lookups = 0;
    status = ScMemoryQueryAttributes(pages, QUERY_PAGES * PAGE - 10, results);
    assert(status == OS_EOK);

    // The first part is a full one, although the array continues on the next page after
    // ten entries.
    assert(g_firstPart == PART_PAGES * sizeof(unsigned int));
    assert(g_partCopies == DIVUP(QUERY_PAGES, PART_PAGES) && g_lookups == g_partCopies);
    for (int i = -10; i < QUERY_PAGES + 10; i++) {
        expected = MEMORY_READ | MEMORY_WRITE | ((i % 7 == 0 || i % 5 == 2) ? MEMORY_COMMIT : 0);
        assert(results[i] == (i >= 0 && i < QUERY_PAGES ? expected : 0x5a5a5a5a));
    }
    status = ScMemoryQueryAttributes((char*)pages + 7 * PAGE + 5, 1, results);
    assert(status == OS_EOK && results[0] == (MEMORY_READ | MEMORY_WRITE | MEMORY_COMMIT));

    // A lookup that stops reports whether any page was found before.
    for (size_t i = 0; i < SIZEOF_ARRAY(stops); i++) {
        g_lookups = 0;
        g_lookupEnd = HEAP_BASE + (vaddr_t)stops[i] * PAGE;
        status = ScMemoryQueryAttributes(pages, QUERY_PAGES * PAGE, results);
        assert(status == (stops[i] == 0 ? OS_ENOENT : OS_EINCOMPLETE));
    }
    g_lookupEnd = 0;
    g_checkParts = false;

    memset(memory, 0x5a, sizeof(memory));
    g_lookups = 0;
    for (size_t i = 0; i < SIZEOF_ARRAY(ranges); i++) {
        status = ScMemoryQueryAttributes((void*)ranges[i].Address, ranges[i].Length, results);
        assert(status == OS_EINVALPARAMS && g_lookups == 0);
        assert(results[0] == 0x5a5a5a5a);
    }
    g_copiesLeft = 0;
    status = ScMemoryQueryAttributes(pages, PAGE, results);
    assert(status == OS_EINVALPARAMS && results[0] == 0x5a5a5a5a);
    g_copiesLeft = -1;
    status = ScMemoryQueryAttributes(pages, PAGE, (unsigned int*)&g_kernelOutput[0]);
    assert(status == OS_EINVALPARAMS);
    __ExpectKernelUntouched();
    puts("stack free: attributes come out complete and in order");
}

// The real copies call these two last. The addresses are made up, so nothing is copied. Each
// page is looked up as the CPU does it, and the first one without memory ends the copy.
oserr_t
ArchCopyToUser(
    _Out_ void*       destination,
    _In_  const void* source,
    _In_  size_t      length,
    _In_  bool        mayFill)
{
    uintptr_t      address = (uintptr_t)destination;
    struct __Page* page;

    // Filling a page takes locks. A copy that must not fill holds the lock of the mappings.
    (void)source;
    for (size_t i = 0; i < SIZEOF_ARRAY(g_heldLocks); i++) {
        assert(!mayFill || g_heldLocks[i] == NULL);
    }
    assert(mayFill || __LockIndex(&g_context.UserCopyLock) != -1);
    g_accessAddress = address;
    g_accessLength = length;
    g_accessCalls++;
    for (uintptr_t i = address & ~(PAGE - 1); i < address + length; i += PAGE) {
        page = __FindPage(i);
        if (page == NULL || page->State != __PageCommitted) {
            return OS_EINVALPARAMS;
        }
    }
    return OS_EOK;
}

oserr_t
ArchCopyFromUser(
    _Out_ void*       destination,
    _In_  const void* source,
    _In_  size_t      length,
    _In_  bool        mayFill)
{
    return ArchCopyToUser((void*)source, destination, length, mayFill);
}

oserr_t __real_MemorySpaceCopyToUser(void*, const void*, size_t);

static uint8_t g_largeBuffer[9 * PAGE];

// Runs the real copies on a range. The two that can sleep take no lock and look up no page.
// The one that cannot sleep tries the lock of the mappings once, and looks up each page once
// when the range is accepted.
static void
__ExpectAccess(
    _In_ uintptr_t address,
    _In_ size_t    length,
    _In_ oserr_t   expected)
{
    int     pages = (int)((address % PAGE + length - 1) / PAGE + 1);
    oserr_t status;

    for (int copy = 0; copy < 3; copy++) {
        g_accessCalls = 0;
        g_lockCalls = 0;
        g_lookups = 0;
        if (copy == 0) {
            status = __real_MemorySpaceCopyToUser((void*)address, &g_kernelOutput[0], length);
        } else if (copy == 1) {
            // A failed copy clears the buffer, so it must be as large as the range.
            status = MemorySpaceCopyFromUser(&g_largeBuffer[0], (const void*)address, length);
        } else {
            status = MemorySpaceTryCopyToUser((void*)address, &g_kernelOutput[0], length);
        }
        assert(status == expected);
        assert(g_lockCalls == (copy == 2) && __LockIndex(&g_context.UserCopyLock) == -1);
        if (copy != 2) {
            assert(g_accessCalls == 1 && g_accessAddress == address && g_accessLength == length);
            assert(g_lookups == 0);
        } else if (expected == OS_EOK) {
            assert(g_accessCalls == 1 && g_accessAddress == address && g_accessLength == length);
            assert(g_lookups == pages);
        } else {
            assert(g_accessCalls == 0 && g_lookups <= pages);
        }
    }
}

static void
__TestCopyOverMappings(void)
{
    uintptr_t first;
    uintptr_t second;
    uintptr_t third;
    uintptr_t behind;
    void*     memory;
    void*     clone;
    oserr_t   status;

    // Three allocations with a record each lie next to each other. The memory behind
    // them is a fixed mapping, which has no record.
    __ResetFixture();
    first = __AllocateBehind(HEAP_BASE, 2 * PAGE);
    second = __AllocateBehind(first + 2 * PAGE, 3 * PAGE);
    third = __AllocateBehind(second + 3 * PAGE, PAGE);
    behind = third + PAGE;
    status = ScMemoryAllocate((void*)behind, 2 * PAGE,
                              MEMORY_READ | MEMORY_WRITE | MEMORY_COMMIT | MEMORY_FIXED, &memory);
    assert(status == OS_EOK && (uintptr_t)memory == behind);
    assert(list_count(&g_context.Allocations) == 3 && MSAllocationLookup(&g_context, behind) == NULL);

    __ExpectAccess(first + 10, 100, OS_EOK);
    __ExpectAccess(second - 8, 56, OS_EOK);
    __ExpectAccess(second - 1, 3 * PAGE + 2, OS_EOK);
    __ExpectAccess(behind - 1, 2, OS_EOK);
    __ExpectAccess(first, 8 * PAGE, OS_EOK);

    // Nothing is mapped behind the last page.
    __ExpectAccess(first, 8 * PAGE + 1, OS_EINVALPARAMS);

    // A clone keeps a reference on its source. The copy does not look at that.
    g_nextHeapAddress = behind + 2 * PAGE;
    status = ScMemoryAllocate((void*)second, PAGE, MEMORY_READ | MEMORY_WRITE | MEMORY_COMMIT | MEMORY_CLONE, &clone);
    assert(status == OS_EOK);
    __ExpectAccess(second - 8, 56, OS_EOK);
    status = ScMemoryFree((uintptr_t)clone, PAGE);
    assert(status == OS_EOK);

    // The page table refuses a page that was freed, whichever mapping it was in. The
    // record of the second allocation still exists.
    status = ScMemoryFree(second + PAGE, PAGE);
    assert(status == OS_EINCOMPLETE && MSAllocationLookup(&g_context, second + PAGE) != NULL);
    __ExpectAccess(first, 4 * PAGE, OS_EINVALPARAMS);
    __ExpectAccess(second + PAGE, 1, OS_EINVALPARAMS);
    __ExpectAccess(second + 2 * PAGE, 4 * PAGE, OS_EOK);
    __ExpectAccess(first, 3 * PAGE, OS_EOK);

    // A copy that starts in memory without a record and ends in an allocation.
    status = ScMemoryFree(third, PAGE);
    assert(status == OS_EOK);
    __ExpectAccess(second + 2 * PAGE, 2 * PAGE, OS_EINVALPARAMS);
    status = ScMemoryAllocate((void*)third, PAGE,
                              MEMORY_READ | MEMORY_WRITE | MEMORY_COMMIT | MEMORY_FIXED, &memory);
    assert(status == OS_EOK && MSAllocationLookup(&g_context, third) == NULL);
    status = ScMemoryFree(behind, 2 * PAGE);
    assert(status == OS_EOK);
    __AllocateBehind(behind, 2 * PAGE);
    __ExpectAccess(third + 100, 2 * PAGE, OS_EOK);

    // The guard page of a stack is part of its allocation and has no page.
    __ResetFixture();
    first = __AllocateBehind(HEAP_BASE, PAGE);
    g_nextHeapAddress = first + PAGE;
    status = ScMemoryAllocate(NULL, 2 * PAGE, STACK_FLAGS | MEMORY_COMMIT, &memory);
    assert(status == OS_EOK && (uintptr_t)memory == first + 4 * PAGE);
    __ExpectAccess(first + PAGE - 1, 2, OS_EINVALPARAMS);
    __ExpectAccess(first, 4 * PAGE, OS_EINVALPARAMS);
    __ExpectAccess(first + 2 * PAGE, 2 * PAGE, OS_EOK);
    puts("stack free: a copy takes a range over several mappings");
}

// Asks for the stack of a thread and reads what the kernel logged meanwhile.
static oserr_t
__MapThreadStack(
    _In_  uintptr_t stackPointer,
    _Out_ void**    topOut,
    _Out_ void**    pointerOut,
    _Out_ char*     log,
    _In_  size_t    logSize)
{
    FILE*   errors = stderr;
    FILE*   file = tmpfile();
    oserr_t status;
    size_t  length;

    assert(file != NULL);
    stderr = file;
    status = ScMapThreadMemoryRegion(PROCESS_THREAD, stackPointer, topOut, pointerOut);
    stderr = errors;
    rewind(file);
    length = fread(log, 1, logSize - 1, file);
    log[length] = 0;
    fclose(file);
    return status;
}

// Expects this many pages, from the one with the stack pointer on, and no error line.
// processd reads up to the top and frees from the stack pointer to the top.
static void
__ExpectThreadStack(
    _In_ uintptr_t stackPointer,
    _In_ size_t    pages)
{
    uintptr_t      page = stackPointer & ~(PAGE - 1);
    struct __Page* clone;
    char           log[256];
    void*          top = NULL;
    void*          pointer = NULL;
    int            pageCount = __CountPages();
    int            allocations = list_count(&g_context.Allocations);
    oserr_t        status;

    status = __MapThreadStack(stackPointer, &top, &pointer, &log[0], sizeof(log));
    assert(status == OS_EOK);
    assert(log[0] == 0);
    assert((uintptr_t)pointer % PAGE == stackPointer % PAGE);
    assert((uintptr_t)top == (uintptr_t)pointer - stackPointer % PAGE + pages * PAGE);
    assert(__CountPages() == pageCount + (int)pages);
    for (size_t i = 0; i < pages; i++) {
        clone = __FindPage((uintptr_t)pointer - stackPointer % PAGE + i * PAGE);
        assert(clone != NULL && clone->Frame == __FindPage(page + i * PAGE)->Frame);
    }
    status = ScMemoryFree((uintptr_t)pointer, (uintptr_t)top - (uintptr_t)pointer);
    assert(status == OS_EOK && __CountPages() == pageCount);
    assert((int)list_count(&g_context.Allocations) == allocations);

    // The caller needs both results. The whole clone goes when one is missing.
    for (int copies = 0; copies < 2; copies++) {
        top = NULL;
        g_copiesLeft = copies;
        status = ScMapThreadMemoryRegion(PROCESS_THREAD, stackPointer, &top, &pointer);
        g_copiesLeft = -1;
        assert(status == OS_EINVALPARAMS && top == NULL && __CountPages() == pageCount);
        assert((int)list_count(&g_context.Allocations) == allocations);
    }
}

// A stack pointer without memory is an error. The log names the thread and the address.
static void
__ExpectNoThreadStack(
    _In_ uintptr_t stackPointer)
{
    char    log[256];
    char    address[32];
    void*   top = NULL;
    void*   pointer = NULL;
    int     pageCount = __CountPages();
    int     allocations = list_count(&g_context.Allocations);
    oserr_t status;

    status = __MapThreadStack(stackPointer, &top, &pointer, &log[0], sizeof(log));
    assert(status == OS_ENOENT && top == NULL && pointer == NULL);
    assert(__CountPages() == pageCount && (int)list_count(&g_context.Allocations) == allocations);
    snprintf(&address[0], sizeof(address), "0x%lx", (unsigned long)stackPointer);
    assert(strstr(log, "thread 8 ") != NULL && strstr(log, address) != NULL);
}

// A crashed program gets a stack trace from the pages of its stack that have memory.
static void
__TestCrashedStack(void)
{
    struct SHMView view;
    uintptr_t      top;
    void*          memory;
    oserr_t        status;

    // Two pages of a job stack are in use. Nothing is mapped above the top one.
    __ResetFixture();
    top = __AllocateStack(STACK_SIZE, 0);
    assert(__Fault(top - 8) == OSPAGEFAULT_RESULT_MAPPED);
    assert(__Fault(top - PAGE - 8) == OSPAGEFAULT_RESULT_MAPPED);
    __ExpectThreadStack(top - PAGE - 0x3b0, 2);
    __ExpectThreadStack(top - 2 * PAGE, 2);
    __ExpectThreadStack(top - PAGE, 1);
    __ExpectThreadStack(top - 0x3b0, 1);
    __ExpectThreadStack(top - 8, 1);

    // The page above was never used.
    assert(__Fault(top - 4 * PAGE + 8) == OSPAGEFAULT_RESULT_MAPPED);
    __ExpectThreadStack(top - 4 * PAGE + 8, 1);

    // The page above has no page table, which is an error of the lookup on x86.
    g_lookupEnd = top - 3 * PAGE;
    __ExpectThreadStack(top - 4 * PAGE + 8, 1);
    g_lookupEnd = 0;

    // The page of the stack pointer has no memory: never used, the guard page, above the
    // stack, and without a page table.
    __ExpectNoThreadStack(top - 3 * PAGE + 16);
    __ExpectNoThreadStack(top - 8 * PAGE + 16);
    __ExpectNoThreadStack(top - STACK_SIZE - 8);
    __ExpectNoThreadStack(top);
    g_lookupEnd = top - PAGE;
    __ExpectNoThreadStack(top - 0x3b0);
    g_lookupEnd = 0;

    // Another mapping lies right above the stack, first private memory and then shared
    // memory. The clone refuses a range that reaches into shared memory.
    __ResetFixture();
    top = __AllocateStack(STACK_SIZE, MEMORY_COMMIT);
    __AllocateBehind(top, 2 * PAGE);
    __ExpectThreadStack(top - 0x3b0, 1);
    MSAllocationLookup(&g_context, top)->SHM.View = &view;
    __ExpectThreadStack(top - 0x3b0, 1);
    __ExpectThreadStack(top - PAGE - 0x3b0, 2);
    MSAllocationLookup(&g_context, top)->SHM.View = NULL;

    // Memory without a record, as the first stack of a thread, next to memory with one.
    __ResetFixture();
    status = ScMemoryAllocate((void*)HEAP_BASE, 2 * PAGE,
                              MEMORY_READ | MEMORY_WRITE | MEMORY_COMMIT | MEMORY_FIXED, &memory);
    assert(status == OS_EOK && MSAllocationLookup(&g_context, HEAP_BASE) == NULL);
    __AllocateBehind(HEAP_BASE + 2 * PAGE, PAGE);
    __ExpectThreadStack(HEAP_BASE + 24, 2);
    __ExpectThreadStack(HEAP_BASE + PAGE + 24, 1);

    // The stack ends with the last user page. The page above has memory, but not for users.
    __ResetFixture();
    status = ScMemoryAllocate(NULL, 4 * PAGE, MEMORY_READ | MEMORY_WRITE | MEMORY_COMMIT, &memory);
    assert(status == OS_EOK);
    g_nextHeapAddress = HEAP_BASE + 8 * PAGE;
    g_machine.MemoryMap.UserCode.Start = (uintptr_t)memory;
    g_machine.MemoryMap.UserCode.Length = 2 * PAGE;
    g_machine.MemoryMap.UserHeap.Start = HEAP_BASE + 8 * PAGE;
    g_machine.MemoryMap.UserHeap.Length = HEAP_SIZE - 8 * PAGE;
    __ExpectThreadStack((uintptr_t)memory + 24, 2);
    __ExpectThreadStack((uintptr_t)memory + PAGE + 24, 1);
    status = ScMapThreadMemoryRegion(PROCESS_THREAD, (uintptr_t)memory + 2 * PAGE, &memory, &memory);
    assert(status == OS_EINVALPARAMS);
    puts("crashed stack: the pages of the stack with memory are handed over");
}

static void
__TestThreadRegion(void)
{
    static const uintptr_t pointers[] = {
        KERNEL_ADDRESS, HEAP_BASE + HEAP_SIZE, HEAP_BASE - 8, THREAD_BASE + THREAD_SIZE
    };
    void*   memory;
    void*   top = NULL;
    void*   pointer = NULL;
    uuid_t  handle = UUID_INVALID;
    oserr_t status;

    __ResetFixture();
    status = ScMemoryAllocate(NULL, 4 * PAGE, MEMORY_READ | MEMORY_WRITE | MEMORY_COMMIT, &memory);
    assert(status == OS_EOK);
    for (size_t i = 0; i < SIZEOF_ARRAY(pointers); i++) {
        status = ScMapThreadMemoryRegion(PROCESS_THREAD, pointers[i], &top, &pointer);
        assert(status == OS_EINVALPARAMS && top == NULL && pointer == NULL);
    }

    // The caller needs both results. The clone goes when one is missing.
    for (int copies = 0; copies < 2; copies++) {
        g_copiesLeft = copies;
        status = ScMapThreadMemoryRegion(PROCESS_THREAD, (uintptr_t)memory + PAGE + 24, &top, &pointer);
        assert(status == OS_EINVALPARAMS && top == NULL);
        assert(__CountPages() == 4 && list_count(&g_context.Allocations) == 1);
        assert(MSAllocationLookup(&g_context, (vaddr_t)memory)->References == 1);
    }
    g_copiesLeft = -1;
    status = ScMapThreadMemoryRegion(PROCESS_THREAD, (uintptr_t)memory + PAGE,
                                     (void**)&g_kernelOutput[0], (void**)&g_kernelOutput[8]);
    assert(status == OS_EINVALPARAMS && __CountPages() == 4);
    __ExpectKernelUntouched();

    status = ScMapThreadMemoryRegion(PROCESS_THREAD, (uintptr_t)memory + PAGE + 24, &top, &pointer);
    assert(status == OS_EOK && __CountPages() == 6);
    assert((uintptr_t)pointer % PAGE == 24 && (uintptr_t)top == (uintptr_t)pointer - 24 + 2 * PAGE);
    status = ScMemoryFree((uintptr_t)pointer, (uintptr_t)top - (uintptr_t)pointer);
    assert(status == OS_EOK && __CountPages() == 4);

    status = ScGetThreadMemorySpaceHandle(PROCESS_THREAD, (uuid_t*)&g_kernelOutput[0]);
    assert(status == OS_EINVALPARAMS);
    __ExpectKernelUntouched();
    g_copiesLeft = 0;
    status = ScGetThreadMemorySpaceHandle(PROCESS_THREAD, &handle);
    assert(status == OS_EINVALPARAMS && handle == UUID_INVALID);
    g_copiesLeft = -1;
    status = ScGetThreadMemorySpaceHandle(PROCESS_THREAD, &handle);
    assert(status == OS_EOK && handle == PROCESS_SPACE);
    puts("stack free: thread memory is reported through the copy function");
}

int
main(void)
{
    __TestWholeStack();
    __TestPartialFrees();
    __TestGuardPageRefused();
    __TestFaults();
    __TestOtherMemory();
    __TestClonedStack();
    __TestCleanMemory();
    __TestFailedMapping();
    __TestPageList();
    __TestLargeRanges();
    __TestClearError();
    __TestUserRange();
    __TestAllocationRange();
    __TestStackRange();
    __TestCloneInsidePage();
    __TestMappingRange();
    __TestUnreportedMapping();
    __TestQueryAllocation();
    __TestQueryAttributes();
    __TestCopyOverMappings();
    __TestCrashedStack();
    __TestThreadRegion();
    return 0;
}
