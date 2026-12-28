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
 * The code sync of a program loader's mapping (MAPPING_XHWSYNC).
 *
 * The loader gets two mappings of new frames from ScCreateMemorySpaceMapping:
 * one in the new process and a writable copy in its own memory space. It writes
 * the code through the copy and then frees it. The real system calls and memory
 * space code run here against a fake page table, page allocator and lock. The
 * fakes write the calls that matter to a log, so the test can check:
 *   - only the copy of an executable mapping carries the flag,
 *   - freeing the copy syncs its range once, before its entries are cleared,
 *   - freeing a part of it syncs that part,
 *   - a refused free, and the free of any other mapping, syncs nothing.
 */

#include <arch/mmu.h>
#include <arch/utils.h>
#include <capabilities.h>
#include <handles/global.h>
#include <handles/handle.h>
#include <heap.h>
#include <machine.h>
#include <memoryspace.h>
#include <mutex.h>
#include <os/memory_space.h>
#include <shm/view.h>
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
oserr_t ScCreateMemorySpaceMapping(uuid_t, struct MemoryMappingParameters*, void**);

#define PAGE           4096UL
#define PAGE_LIMIT     64
#define EVENT_LIMIT    16
#define FRAME_BASE     0x80000000UL
#define HEAP_BASE      0x500000000000UL
#define HEAP_SIZE      0x100000000UL
#define CODE_BASE      0x400000000000UL
#define LOADER_CONTEXT 7
#define TARGET_CONTEXT 8
#define TARGET_SPACE   9
#define CODE_PAGES     3
#define CODE_SIZE      (CODE_PAGES * PAGE)
#define CODE_REGION    (16 * PAGE)
#define KERNEL_ADDRESS 0xffff800000000000UL

// One entry of the fake page table. Space is NULL while the entry is free.
struct __Page {
    MemorySpace_t* Space;
    vaddr_t        Address;
    paddr_t        Frame;
    unsigned int   Flags;
};

enum __EventKind {
    __EventSync,
    __EventClear
};

struct __Event {
    enum __EventKind Kind;
    MemorySpace_t*   Space;
    vaddr_t          Address;
    size_t           Length;
};

static struct __Page    g_pages[PAGE_LIMIT];
static struct __Event   g_events[EVENT_LIMIT];
static int              g_eventCount;
static paddr_t          g_nextFrame;
static int              g_framesInUse;
static vaddr_t          g_nextHeapAddress;
static bool             g_heapEmpty;
static MemorySpace_t    g_loaderSpace;
static MemorySpace_t    g_targetSpace;
static struct MSContext g_loaderContext;
static struct MSContext g_targetContext;
static SystemMachine_t  g_machine;
static Mutex_t*         g_heldLocks[4];

// Stands for kernel memory that a caller passes as the address of a result.
static uint8_t g_kernelOutput[64];

// The number of copies to user memory that succeed. Negative means all of them.
static int g_copiesLeft;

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
    g_heldLocks[free] = mutex;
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
    if (userBuffer == NULL || __IsKernelOutput(userBuffer) || g_copiesLeft == 0) {
        return OS_EINVALPARAMS;
    }
    if (g_copiesLeft > 0) {
        g_copiesLeft--;
    }
    memcpy(userBuffer, kernelBuffer, length);
    return OS_EOK;
}

oserr_t
__wrap_MemorySpaceCopyFromUser(
    _Out_ void*       kernelBuffer,
    _In_  const void* userBuffer,
    _In_  size_t      length)
{
    if (userBuffer == NULL || __IsKernelOutput(userBuffer)) {
        return OS_EINVALPARAMS;
    }
    memcpy(kernelBuffer, userBuffer, length);
    return OS_EOK;
}

// The allocation lists are not shared between threads here.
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
    assert(type == HandleTypeMSContext);
    assert(handle == LOADER_CONTEXT || handle == TARGET_CONTEXT);
    return handle == LOADER_CONTEXT ? &g_loaderContext : &g_targetContext;
}

void*
LookupHandle(
    _In_ uuid_t       handle,
    _In_ HandleType_t type)
{
    if (handle != TARGET_SPACE || type != HandleTypeMemorySpace) {
        return NULL;
    }
    return &g_targetSpace;
}

oserr_t
AcquireGlobalHandle(
    _In_  uuid_t       handleId,
    _In_  HandleType_t handleType,
    _Out_ void**       resourceOut)
{
    *resourceOut = LookupGlobalHandle(handleId, handleType);
    return OS_EOK;
}

// The contexts live for the whole test, so their references are not counted.
oserr_t
ReleaseGlobalHandle(
    _In_ uuid_t handleId)
{
    assert(handleId == LOADER_CONTEXT || handleId == TARGET_CONTEXT);
    return OS_EINCOMPLETE;
}

oserr_t
CapabilityVerify(
    _In_ Capabilities_t capabilities)
{
    assert(capabilities == CAPABILITY_MEMORYSPACE_MANAGEMENT);
    return OS_EOK;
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

size_t
GetMemorySpacePageSize(void)
{
    return PAGE;
}

MemorySpace_t*
GetCurrentMemorySpace(void)
{
    return &g_loaderSpace;
}

SystemMachine_t*
GetMachine(void)
{
    return &g_machine;
}

// Addresses are never used twice. One page is left out after each allocation,
// so a range that goes too far finds no entry.
uintptr_t
DynamicMemoryPoolAllocate(
    _In_ DynamicMemoryPool_t* pool,
    _In_ size_t               size)
{
    vaddr_t address = g_nextHeapAddress;

    assert(pool == &g_loaderContext.Heap);
    assert(size != 0 && size % PAGE == 0);
    if (g_heapEmpty) {
        return 0;
    }
    g_nextHeapAddress += size + PAGE;
    return address;
}

void
DynamicMemoryPoolFree(
    _In_ DynamicMemoryPool_t* pool,
    _In_ uintptr_t            address)
{
    assert(pool == &g_loaderContext.Heap && address >= HEAP_BASE && address < g_nextHeapAddress);
}

int
DynamicMemoryPoolContains(
    _In_ DynamicMemoryPool_t* pool,
    _In_ uintptr_t            address)
{
    return pool == &g_loaderContext.Heap && address >= HEAP_BASE && address < g_nextHeapAddress;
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

oserr_t
AllocatePhysicalMemory(
    _In_  size_t     pageMask,
    _In_  int        pageCount,
    _Out_ uintptr_t* pages)
{
    (void)pageMask;
    for (int i = 0; i < pageCount; i++) {
        pages[i] = g_nextFrame;
        g_nextFrame += PAGE;
    }
    g_framesInUse += pageCount;
    return OS_EOK;
}

void
FreePhysicalMemory(
    _In_ int              pageCount,
    _In_ const uintptr_t* pages)
{
    for (int i = 0; i < pageCount; i++) {
        assert(pages[i] >= FRAME_BASE && pages[i] < g_nextFrame);
    }
    g_framesInUse -= pageCount;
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

static struct __Page*
__FindPage(
    _In_ MemorySpace_t* space,
    _In_ vaddr_t        address)
{
    for (int i = 0; i < PAGE_LIMIT; i++) {
        if (g_pages[i].Space == space && g_pages[i].Address == (address & ~(PAGE - 1))) {
            return &g_pages[i];
        }
    }
    return NULL;
}

static void
__AddEvent(
    _In_ enum __EventKind kind,
    _In_ MemorySpace_t*   space,
    _In_ vaddr_t          address,
    _In_ size_t           length)
{
    assert(g_eventCount < EVENT_LIMIT);
    g_events[g_eventCount++] = (struct __Event) { kind, space, address, length };
}

// The real hook finds the memory through the page table, so an entry that is
// gone would be skipped without a word. Every page must still be mapped here.
// The lock must be held, as it keeps the entries the same during the call.
void
ArchMmuSyncCode(
    _In_ MemorySpace_t* memorySpace,
    _In_ vaddr_t        address,
    _In_ size_t         length)
{
    struct MSContext* context;

    assert(memorySpace == &g_loaderSpace || memorySpace == &g_targetSpace);
    context = memorySpace == &g_loaderSpace ? &g_loaderContext : &g_targetContext;
    assert(__LockIndex(&context->UserCopyLock) != -1);
    assert(length != 0);
    for (vaddr_t page = address & ~(PAGE - 1); page < address + length; page += PAGE) {
        assert(__FindPage(memorySpace, page) != NULL);
    }
    __AddEvent(__EventSync, memorySpace, address, length);
}

// No mapping of this test asks for zeroed pages.
oserr_t
ArchMmuZeroFrame(
    _In_ paddr_t      frame,
    _In_ unsigned int flags)
{
    (void)frame;
    (void)flags;
    assert(!"a page was zeroed that nobody asked for");
    return OS_ENOTSUPPORTED;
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
    struct __Page* page;

    *pagesUpdatedOut = 0;
    assert(startAddress % PAGE == 0);
    for (int i = 0; i < pageCount; i++) {
        if (__FindPage(memorySpace, startAddress + (vaddr_t)i * PAGE) != NULL) {
            return OS_EEXISTS;
        }
        page = __FindPage(NULL, 0);
        assert(page != NULL && physicalAddressValues[i] % PAGE == 0);
        *page = (struct __Page) {
            .Space = memorySpace,
            .Address = startAddress + (vaddr_t)i * PAGE,
            .Frame = physicalAddressValues[i],
            .Flags = attributes
        };
        (*pagesUpdatedOut)++;
    }
    return OS_EOK;
}

// Stops at the first missing entry, as the real page table code does.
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

    *freedAddressesCountOut = 0;
    *pagesClearedOut = 0;
    __AddEvent(__EventClear, memorySpace, startAddress, (size_t)pageCount * PAGE);
    for (int i = 0; i < pageCount; i++) {
        page = __FindPage(memorySpace, startAddress + (vaddr_t)i * PAGE);
        if (page == NULL) {
            return OS_ENOENT;
        }
        if (!(page->Flags & MAPPING_PERSISTENT)) {
            freedAddresses[(*freedAddressesCountOut)++] = page->Frame;
        }
        memset(page, 0, sizeof(*page));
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
    struct __Page* page;

    *pagesRetrievedOut = 0;
    for (int i = 0; i < pageCount; i++) {
        page = __FindPage(memorySpace, startAddress + (vaddr_t)i * PAGE);
        if (page == NULL) {
            return OS_ENOENT;
        }
        physicalAddressValues[i] = page->Frame + (i == 0 ? startAddress % PAGE : 0);
        (*pagesRetrievedOut)++;
    }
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
    struct __Page* page;

    for (int i = 0; i < pageCount; i++) {
        page = __FindPage(memorySpace, startAddress + (vaddr_t)i * PAGE);
        attributeValues[i] = page != NULL ? page->Flags : 0;
    }
    *pagesRetrievedOut = pageCount;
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
    (void)memorySpace;
    (void)startAddress;
    (void)pageCount;
    (void)attributes;
    *pagesReservedOut = 0;
    assert(!"every mapping of this test is committed");
    return OS_ENOTSUPPORTED;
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
    (void)memorySpace;
    (void)startAddress;
    (void)physicalStart;
    (void)pageCount;
    (void)attributes;
    *pagesUpdatedOut = 0;
    assert(!"contiguous mappings are not used in this test");
    return OS_ENOTSUPPORTED;
}

// Only reached when clearing shared memory fails.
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
    assert(!"shared memory is not used in this test");
    return OS_ENOTSUPPORTED;
}

static void
__ResetFixture(void)
{
    memset(g_pages, 0, sizeof(g_pages));
    memset(g_heldLocks, 0, sizeof(g_heldLocks));
    memset(&g_loaderContext, 0, sizeof(g_loaderContext));
    memset(&g_targetContext, 0, sizeof(g_targetContext));
    list_construct(&g_loaderContext.Allocations);
    list_construct(&g_targetContext.Allocations);
    g_loaderSpace = (MemorySpace_t) {
        .GroupGlobalHandleID = LOADER_CONTEXT, .Flags = MEMORY_SPACE_APPLICATION
    };
    g_targetSpace = (MemorySpace_t) {
        .GroupGlobalHandleID = TARGET_CONTEXT, .Flags = MEMORY_SPACE_APPLICATION
    };
    g_nextFrame = FRAME_BASE;
    g_framesInUse = 0;
    g_nextHeapAddress = HEAP_BASE;
    g_heapEmpty = false;
    g_eventCount = 0;
    g_copiesLeft = -1;
    g_machine.MemoryMap.UserCode = (SystemMemoryRange_t) { .Start = CODE_BASE, .Length = CODE_REGION };
    g_machine.MemoryMap.UserHeap = (SystemMemoryRange_t) { .Start = HEAP_BASE, .Length = HEAP_SIZE };
}

// Checks that no lock was left held and forgets the events so far.
static void
__EndStep(void)
{
    for (size_t i = 0; i < SIZEOF_ARRAY(g_heldLocks); i++) {
        assert(g_heldLocks[i] == NULL);
    }
    g_eventCount = 0;
}

static int
__SyncCount(void)
{
    int count = 0;

    for (int i = 0; i < g_eventCount; i++) {
        count += g_events[i].Kind == __EventSync ? 1 : 0;
    }
    return count;
}

// Creates the two mappings the loader asks for and returns the loader's copy.
static vaddr_t
__MapForLoader(
    _In_ size_t       length,
    _In_ unsigned int flags)
{
    struct MemoryMappingParameters parameters = {
        .VirtualAddress = CODE_BASE,
        .Length = length,
        .Flags = flags
    };
    void*   copy = NULL;
    oserr_t status;

    status = ScCreateMemorySpaceMapping(TARGET_SPACE, &parameters, &copy);
    assert(status == OS_EOK && copy != NULL);

    // Both map the same frames. The page tables of the copy never allow
    // execution, whatever the target allows.
    for (size_t offset = 0; offset < length; offset += PAGE) {
        struct __Page* target = __FindPage(&g_targetSpace, CODE_BASE + offset);
        struct __Page* local = __FindPage(&g_loaderSpace, (vaddr_t)copy + offset);

        assert(target != NULL && local != NULL && target->Frame == local->Frame);
        assert(!(target->Flags & MAPPING_XHWSYNC));
        assert(!(target->Flags & MAPPING_EXECUTABLE) == !(flags & MEMORY_EXECUTABLE));
        assert(!(local->Flags & (MAPPING_EXECUTABLE | MAPPING_READONLY)));
    }
    assert(__SyncCount() == 0);
    __EndStep();
    return (vaddr_t)copy;
}

static bool
__CarriesFlag(
    _In_ vaddr_t copy)
{
    struct MSAllocation* allocation = MSAllocationLookup(&g_loaderContext, copy);

    assert(allocation != NULL);
    return (allocation->Flags & MAPPING_XHWSYNC) != 0;
}

// Frees a part of the copy and expects one sync of that part, before the clear.
static void
__ExpectSyncedFree(
    _In_ vaddr_t address,
    _In_ size_t  length,
    _In_ size_t  syncedLength,
    _In_ oserr_t expected)
{
    oserr_t status;

    status = ScMemoryFree(address, length);
    assert(status == expected);
    assert(g_eventCount == 2 && __SyncCount() == 1);
    assert(g_events[0].Kind == __EventSync && g_events[1].Kind == __EventClear);
    assert(g_events[0].Space == &g_loaderSpace);
    assert(g_events[0].Address == address && g_events[0].Length == syncedLength);
    __EndStep();
}

static void
__TestExecutableTarget(void)
{
    static const unsigned int flags[] = {
        MEMORY_READ | MEMORY_EXECUTABLE,
        MEMORY_READ | MEMORY_WRITE | MEMORY_EXECUTABLE
    };
    vaddr_t copy;

    for (size_t i = 0; i < SIZEOF_ARRAY(flags); i++) {
        __ResetFixture();
        copy = __MapForLoader(CODE_SIZE, flags[i]);
        assert(__CarriesFlag(copy));
        __ExpectSyncedFree(copy, CODE_SIZE, CODE_SIZE, OS_EOK);

        // The target keeps its frames.
        assert(__FindPage(&g_targetSpace, CODE_BASE) != NULL);
        assert(__FindPage(&g_loaderSpace, copy) == NULL && g_framesInUse == CODE_PAGES);
    }

    // The loader passes the byte length of a section. The last page counts.
    __ResetFixture();
    copy = __MapForLoader(2 * PAGE + 20, MEMORY_READ | MEMORY_EXECUTABLE);
    __ExpectSyncedFree(copy, 2 * PAGE + 20, CODE_SIZE, OS_EOK);
    puts("code mapping: the loader's copy is synced once, before it is removed");
}

static void
__TestOtherTargets(void)
{
    static const unsigned int flags[] = { MEMORY_READ, MEMORY_READ | MEMORY_WRITE };
    vaddr_t                   copy;
    oserr_t                   status;

    for (size_t i = 0; i < SIZEOF_ARRAY(flags); i++) {
        __ResetFixture();
        copy = __MapForLoader(CODE_SIZE, flags[i]);
        assert(!__CarriesFlag(copy));
        status = ScMemoryFree(copy, CODE_SIZE);
        assert(status == OS_EOK && __SyncCount() == 0 && g_eventCount == 1);
        __EndStep();
    }
    puts("code mapping: the copy of a target without execute permission is not synced");
}

static void
__TestPartialRemoval(void)
{
    vaddr_t copy;
    oserr_t status;

    __ResetFixture();
    copy = __MapForLoader(CODE_SIZE, MEMORY_READ | MEMORY_EXECUTABLE);
    __ExpectSyncedFree(copy + PAGE, PAGE, PAGE, OS_EINCOMPLETE);
    __ExpectSyncedFree(copy, PAGE, PAGE, OS_EINCOMPLETE);
    __ExpectSyncedFree(copy + 2 * PAGE, PAGE, PAGE, OS_EOK);

    // A length past the end is refused. Nothing is synced or cleared, and the
    // copy can still be removed.
    __ResetFixture();
    copy = __MapForLoader(CODE_SIZE, MEMORY_READ | MEMORY_EXECUTABLE);
    status = ScMemoryFree(copy + PAGE, CODE_SIZE);
    assert(status == OS_EINVALPARAMS && g_eventCount == 0);
    for (size_t offset = 0; offset < CODE_SIZE; offset += PAGE) {
        assert(__FindPage(&g_loaderSpace, copy + offset) != NULL);
    }
    __EndStep();
    __ExpectSyncedFree(copy, CODE_SIZE, CODE_SIZE, OS_EOK);
    puts("code mapping: a partial removal syncs that part");
}

// A copy that is mapped once more can't be removed yet. Its code may still be
// written, and its entries stay.
static void
__TestRefusedRemoval(void)
{
    vaddr_t copy;
    void*   clone = NULL;
    oserr_t status;

    __ResetFixture();
    copy = __MapForLoader(CODE_SIZE, MEMORY_READ | MEMORY_EXECUTABLE);
    status = ScMemoryAllocate((void*)copy, CODE_SIZE, MEMORY_CLONE | MEMORY_READ | MEMORY_WRITE, &clone);
    assert(status == OS_EOK && !__CarriesFlag((vaddr_t)clone));
    __EndStep();

    status = ScMemoryFree(copy, CODE_SIZE);
    assert(status == OS_ELINKS && g_eventCount == 0);
    __EndStep();

    status = ScMemoryFree((uintptr_t)clone, CODE_SIZE);
    assert(status == OS_EOK && __SyncCount() == 0);
    __EndStep();
    __ExpectSyncedFree(copy, CODE_SIZE, CODE_SIZE, OS_EOK);
    puts("code mapping: a refused removal syncs nothing");
}

// The target itself, ordinary memory, executable memory of a program that
// writes its own code, and a copy that could not be made.
static void
__TestOtherMappings(void)
{
    static const unsigned int flags[] = {
        MEMORY_READ | MEMORY_WRITE | MEMORY_COMMIT,
        MEMORY_READ | MEMORY_WRITE | MEMORY_COMMIT | MEMORY_EXECUTABLE
    };
    struct MemoryMappingParameters parameters = {
        .VirtualAddress = CODE_BASE,
        .Length = CODE_SIZE,
        .Flags = MEMORY_READ | MEMORY_EXECUTABLE
    };
    void*   memory = NULL;
    oserr_t status;

    __ResetFixture();
    for (size_t i = 0; i < SIZEOF_ARRAY(flags); i++) {
        status = ScMemoryAllocate(NULL, CODE_SIZE, flags[i], &memory);
        assert(status == OS_EOK && !__CarriesFlag((vaddr_t)memory));
        status = ScMemoryFree((uintptr_t)memory, CODE_SIZE);
        assert(status == OS_EOK && __SyncCount() == 0);
        __EndStep();
    }

    (void)__MapForLoader(CODE_SIZE, MEMORY_READ | MEMORY_EXECUTABLE);
    status = MemorySpaceUnmap(&g_targetSpace, CODE_BASE, CODE_SIZE);
    assert(status == OS_EOK && __SyncCount() == 0);
    __EndStep();

    __ResetFixture();
    g_heapEmpty = true;
    status = ScCreateMemorySpaceMapping(TARGET_SPACE, &parameters, &memory);
    assert(status == OS_EOOM && __SyncCount() == 0);
    assert(__FindPage(&g_targetSpace, CODE_BASE) == NULL && g_framesInUse == 0);
    __EndStep();
    puts("code mapping: other mappings are not synced");
}

// Nothing may be mapped or allocated in either space.
static void
__ExpectNothingMapped(void)
{
    for (int i = 0; i < PAGE_LIMIT; i++) {
        assert(g_pages[i].Space == NULL);
    }
    assert(g_framesInUse == 0);
    assert(list_count(&g_loaderContext.Allocations) == 0);
    assert(list_count(&g_targetContext.Allocations) == 0);
    __EndStep();
}

// The caller picks the address in the target, so it must be user memory.
static void
__TestTargetRange(void)
{
    static const struct {
        uintptr_t Address;
        size_t    Length;
    } ranges[] = {
        { KERNEL_ADDRESS, PAGE },
        { CODE_BASE + CODE_REGION, PAGE },
        { CODE_BASE + CODE_REGION - PAGE, 2 * PAGE },
        { CODE_BASE + CODE_REGION - PAGE, PAGE + 1 },
        { CODE_BASE - PAGE + 5, 2 * PAGE }
    };
    struct MemoryMappingParameters parameters;
    void*                          copy = NULL;
    oserr_t                        status;

    __ResetFixture();
    for (size_t i = 0; i < SIZEOF_ARRAY(ranges); i++) {
        parameters = (struct MemoryMappingParameters) {
            .VirtualAddress = ranges[i].Address, .Length = ranges[i].Length, .Flags = MEMORY_READ
        };
        status = ScCreateMemorySpaceMapping(TARGET_SPACE, &parameters, &copy);
        assert(status == OS_EINVALPARAMS && copy == NULL);
        assert(parameters.VirtualAddress == ranges[i].Address);
        __ExpectNothingMapped();
    }

    status = ScCreateMemorySpaceMapping(TARGET_SPACE, (void*)&g_kernelOutput[0], &copy);
    assert(status == OS_EINVALPARAMS && copy == NULL);
    __ExpectNothingMapped();

    // The last page of the region, by an address inside it.
    parameters = (struct MemoryMappingParameters) {
        .VirtualAddress = CODE_BASE + CODE_REGION - PAGE + 5, .Length = PAGE, .Flags = MEMORY_READ
    };
    status = ScCreateMemorySpaceMapping(TARGET_SPACE, &parameters, &copy);
    assert(status == OS_EOK && copy != NULL);
    assert(parameters.VirtualAddress == CODE_BASE + CODE_REGION - PAGE);
    __EndStep();
    puts("code mapping: a target outside of user memory is refused");
}

// The loader must learn both addresses. Otherwise both mappings go again.
static void
__TestResultCopies(void)
{
    struct MemoryMappingParameters parameters = {
        .VirtualAddress = CODE_BASE, .Length = CODE_SIZE, .Flags = MEMORY_READ | MEMORY_EXECUTABLE
    };
    void*   copy = NULL;
    oserr_t status;

    for (int copies = 0; copies < 2; copies++) {
        __ResetFixture();
        g_copiesLeft = copies;
        status = ScCreateMemorySpaceMapping(TARGET_SPACE, &parameters, &copy);
        assert(status == OS_EINVALPARAMS && copy == NULL);
        g_eventCount = 0;
        __ExpectNothingMapped();
    }

    __ResetFixture();
    status = ScCreateMemorySpaceMapping(TARGET_SPACE, &parameters, (void**)&g_kernelOutput[0]);
    assert(status == OS_EINVALPARAMS);
    for (size_t i = 0; i < sizeof(g_kernelOutput); i++) {
        assert(g_kernelOutput[i] == 0);
    }
    __ExpectNothingMapped();
    puts("code mapping: mappings that cannot be reported are removed");
}

int
main(void)
{
    __TestExecutableTarget();
    __TestOtherTargets();
    __TestPartialRemoval();
    __TestRefusedRemoval();
    __TestOtherMappings();
    __TestTargetRange();
    __TestResultCopies();
    return 0;
}
