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
 * The addresses that a caller passes to the shared memory system calls.
 *
 * A caller passes an address and a length as arguments, or writes them into its
 * SHM handle. The kernel unmaps, commits or maps that range, so all of it must
 * be user memory. The real system calls and SHM mapping code run here, with the
 * real check of a user range. The memory space below them is a set of stubs that
 * write each call to a log. An array of this program stands for the user heap,
 * and any other address for kernel memory. The test checks:
 *   - a range that is not user memory is refused before any call is made,
 *   - a valid range reaches the memory space unchanged,
 *   - a commit only uses pages that the buffer has, whatever base address the
 *     handle names,
 *   - the same for a new mapping and for an update of one, whatever the offset,
 *   - results are written through the copy function only.
 */

#include <debug.h>
#include <handles/global.h>
#include <handles/handle.h>
#include <machine.h>
#include <memoryspace.h>
#include <mutex.h>
#include <shm/shm.h>
#include <shm/view.h>
#include "../kernel/memory/shm/private.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

oserr_t ScSHMCreate(SHM_t*, SHMHandle_t*);
oserr_t ScSHMMap(SHMHandle_t*, size_t, size_t, unsigned int);
oserr_t ScSHMCommit(SHMHandle_t*, void*, size_t);
oserr_t ScSHMUnmap(SHMHandle_t*, void*, size_t);
oserr_t ScSHMDetach(SHMHandle_t*);
oserr_t ScSHMMetrics(uuid_t, int*, SHMSG_t*);

#define PAGE         4096UL
#define HEAP_PAGES   16
#define HEAP_SIZE    (HEAP_PAGES * PAGE)
#define BUFFER_ID    12
#define BUFFER_PAGES 4
#define CALL_LIMIT   8
#define GUARD_PAGES  4 // Values behind the page array that must not change

enum __CallKind {
    __CallMap,
    __CallUnmap,
    __CallCommit,
    __CallEnsurePages,
    __CallViewMap,
    __CallViewCommit,
    __CallViewCleanup,
    __CallCreate,
    __CallDestroyHandle
};

struct __Call {
    enum __CallKind Kind;
    vaddr_t         Address;
    size_t          Length;
};

static uint8_t           g_kernel[2 * PAGE] __attribute__((aligned(PAGE)));

// The user heap, and the kernel page in front of it.
static struct {
    uint8_t Kernel[PAGE];
    uint8_t Heap[HEAP_SIZE];
} g_memory __attribute__((aligned(PAGE)));

static struct __Call     g_calls[CALL_LIMIT];
static int               g_callCount;
static bool              g_useView;
static int               g_references;
static struct SHMBuffer* g_buffer;
static paddr_t           g_committedPage;
static unsigned int  g_mapFlags;
static const paddr_t* g_mapPages;
static MemorySpace_t     g_space;
static SystemMachine_t   g_machine;

// User memory that the test uses for the arguments. It is the first heap page.
static SHMHandle_t* const g_handle = (SHMHandle_t*)&g_memory.Heap[0];
static SHM_t* const       g_request = (SHM_t*)&g_memory.Heap[256];
static int* const         g_count = (int*)&g_memory.Heap[512];
static SHMSG_t* const     g_segments = (SHMSG_t*)&g_memory.Heap[1024];

static uintptr_t
__Heap(
    _In_ size_t page)
{
    return (uintptr_t)&g_memory.Heap[page * PAGE];
}

static void
__AddCall(
    _In_ enum __CallKind kind,
    _In_ vaddr_t         address,
    _In_ size_t          length)
{
    assert(g_callCount < CALL_LIMIT);
    g_calls[g_callCount++] = (struct __Call) { kind, address, length };
}

SystemMachine_t*
GetMachine(void)
{
    return &g_machine;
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

// The linker sends the copies of the kernel here. The checks of the pages are
// covered by user_copy_test, so only the range is checked.
oserr_t
__wrap_MemorySpaceCopyToUser(
    _Out_ void*       userBuffer,
    _In_  const void* kernelBuffer,
    _In_  size_t      length)
{
    if (!MemorySpaceIsUserRange((uintptr_t)userBuffer, length)) {
        return OS_EINVALPARAMS;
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
    if (!MemorySpaceIsUserRange((uintptr_t)userBuffer, length)) {
        return OS_EINVALPARAMS;
    }
    memcpy(kernelBuffer, userBuffer, length);
    return OS_EOK;
}

oserr_t
MemorySpaceMap(
    _In_  MemorySpace_t*                memorySpace,
    _In_  struct MemorySpaceMapOptions* options,
    _Out_ vaddr_t*                      mappingOut)
{
    assert(memorySpace == &g_space);
    __AddCall(__CallMap, options->VirtualStart, options->Length);
    g_mapFlags = options->Flags;
    g_mapPages = options->Pages;
    *mappingOut = options->VirtualStart != 0 ? options->VirtualStart : __Heap(8);
    return OS_EOK;
}

oserr_t
MemorySpaceUnmap(
    _In_ MemorySpace_t* memorySpace,
    _In_ vaddr_t        address,
    _In_ size_t         length)
{
    assert(memorySpace == &g_space);
    __AddCall(__CallUnmap, address, length);
    return OS_EOK;
}

oserr_t
MemorySpaceCommit(
    _In_ MemorySpace_t* memorySpace,
    _In_ vaddr_t        address,
    _In_ uintptr_t*     physicalAddressValues,
    _In_ size_t         size,
    _In_ size_t         pageMask,
    _In_ unsigned int   placementFlags)
{
    (void)pageMask;
    assert(physicalAddressValues >= &g_buffer->Pages[0]);
    assert(DIVUP(size, PAGE) <= (size_t)(&g_buffer->Pages[BUFFER_PAGES] - physicalAddressValues));
    g_committedPage = physicalAddressValues[0];
    assert(memorySpace == &g_space && placementFlags == MAPPING_PHYSICAL_FIXED);
    __AddCall(__CallCommit, address, size);
    return OS_EOK;
}

oserr_t
SHMEnsurePhysicalPages(
    _In_ struct SHMBuffer* buffer,
    _In_ int               pageStart,
    _In_ int               pageCount)
{
    assert(buffer == g_buffer && pageStart >= 0 && pageCount > 0);
    assert(pageStart < BUFFER_PAGES && pageCount <= BUFFER_PAGES - pageStart);
    __AddCall(__CallEnsurePages, (vaddr_t)pageStart, (size_t)pageCount);
    return OS_EOK;
}

oserr_t
SHMResolve(
    _In_  uuid_t          handle,
    _Out_ SHMReference_t* reference)
{
    if (handle != BUFFER_ID) {
        return OS_ENOENT;
    }

    g_references++;

    // The view is only passed on, never looked into.
    *reference = (SHMReference_t) {
        .GlobalHandleID = BUFFER_ID,
        .Buffer = g_buffer,
        .View = g_useView ? (SHMView_t*)g_buffer : NULL,
        .Length = g_buffer->Length
    };
    return OS_EOK;
}

oserr_t
SHMViewMap(
    _In_    uuid_t       viewID,
    _In_    SHMView_t*   view,
    _InOut_ SHMHandle_t* handle,
    _In_    size_t       offset,
    _In_    size_t       length,
    _In_    unsigned int access)
{
    (void)view;
    (void)offset;
    (void)access;
    assert(viewID == BUFFER_ID);
    __AddCall(__CallViewMap, (vaddr_t)handle->Buffer, handle->Length);
    handle->Buffer = (void*)__Heap(8);
    handle->Length = length;
    return OS_EOK;
}

oserr_t
SHMViewCommit(
    _In_ SHMView_t* view,
    _In_ vaddr_t    address,
    _In_ size_t     length)
{
    (void)view;
    __AddCall(__CallViewCommit, address, length);
    return OS_EOK;
}

oserr_t
SHMViewCleanup(
    _In_ uuid_t viewID)
{
    __AddCall(__CallViewCleanup, viewID, 0);
    return OS_EOK;
}

oserr_t
SHMCreate(
    _In_  SHM_t*       shm,
    _Out_ SHMHandle_t* handle)
{
    // Both must be kernel copies, so the caller cannot change them meanwhile.
    assert(!MemorySpaceIsUserRange((uintptr_t)shm, sizeof(SHM_t)));
    assert(!MemorySpaceIsUserRange((uintptr_t)handle, sizeof(SHMHandle_t)));
    __AddCall(__CallCreate, 0, shm->Size);
    *handle = (SHMHandle_t) {
        .ID = BUFFER_ID, .Capacity = shm->Size, .Length = shm->Size, .Buffer = (void*)__Heap(4)
    };
    return OS_EOK;
}

oserr_t
DestroyHandle(
    _In_ uuid_t handleId)
{
    __AddCall(__CallDestroyHandle, handleId, 0);
    return OS_EOK;
}

oserr_t
ReleaseGlobalHandle(
    _In_ uuid_t handleId)
{
    assert(handleId == BUFFER_ID && g_references > 0);
    g_references--;
    return OS_EINCOMPLETE;
}

bool
SHMBufferUncached(
    _In_ const struct SHMBuffer* buffer)
{
    assert(buffer == g_buffer);
    return false;
}

oserr_t
AreMemorySpacesRelated(
    _In_ MemorySpace_t* space1,
    _In_ MemorySpace_t* space2)
{
    return space1 == space2 ? OS_EOK : OS_EUNKNOWN;
}

void
MutexLock(
    _In_ Mutex_t* mutex)
{
    assert(mutex == &g_buffer->Mutex);
}

void
MutexUnlock(
    _In_ Mutex_t* mutex)
{
    assert(mutex == &g_buffer->Mutex);
}

// One range that is not user memory, or only in part.
struct __Range {
    uintptr_t Address;
    size_t    Length;
};

#define RANGE_COUNT 6

static void
__GetInvalidRanges(
    _Out_ struct __Range* ranges)
{
    ranges[0] = (struct __Range) { (uintptr_t)&g_kernel[0], PAGE };
    ranges[1] = (struct __Range) { 0xffffffffffff0000UL, PAGE };
    ranges[2] = (struct __Range) { __Heap(HEAP_PAGES - 1), 2 * PAGE };
    ranges[3] = (struct __Range) { __Heap(HEAP_PAGES - 1) + 1, PAGE };
    ranges[4] = (struct __Range) { __Heap(0) - PAGE, 2 * PAGE };
    ranges[5] = (struct __Range) { __Heap(2), SIZE_MAX };
}

static void
__Reset(
    _In_ bool useView)
{
    memset(g_memory.Kernel, 0xa5, sizeof(g_memory.Kernel));
    memset(g_memory.Heap, 0, sizeof(g_memory.Heap));
    memset(g_kernel, 0xa5, sizeof(g_kernel));
    g_callCount = 0;
    g_useView = useView;
}

// Writes the handle of a buffer that the caller claims to have mapped.
static void
__SetHandle(
    _In_ uintptr_t address,
    _In_ size_t    length)
{
    *g_handle = (SHMHandle_t) {
        .ID = BUFFER_ID, .Capacity = BUFFER_PAGES * PAGE, .Length = length, .Buffer = (void*)address
    };
}

static void
__ExpectCall(
    _In_ int             index,
    _In_ enum __CallKind kind,
    _In_ vaddr_t         address,
    _In_ size_t          length)
{
    assert(index < g_callCount);
    assert(g_calls[index].Kind == kind);
    assert(g_calls[index].Address == address && g_calls[index].Length == length);
}

static void
__ExpectKernelUntouched(void)
{
    for (size_t i = 0; i < sizeof(g_kernel); i++) {
        assert(g_kernel[i] == 0xa5);
    }
    for (size_t i = 0; i < sizeof(g_memory.Kernel); i++) {
        assert(g_memory.Kernel[i] == 0xa5);
    }
}

// The range comes from the arguments. Both kinds of handle are checked.
static void
__TestArguments(void)
{
    struct __Range ranges[RANGE_COUNT];
    SHMHandle_t    before;
    oserr_t        status;

    __GetInvalidRanges(ranges);
    for (int view = 0; view < 2; view++) {
        __Reset(view != 0);
        __SetHandle(__Heap(4), 2 * PAGE);
        before = *g_handle;
        for (int i = 0; i < RANGE_COUNT; i++) {
            status = ScSHMUnmap(g_handle, (void*)ranges[i].Address, ranges[i].Length);
            assert(status == OS_EINVALPARAMS && g_callCount == 0);
            status = ScSHMCommit(g_handle, (void*)ranges[i].Address, ranges[i].Length);
            assert(status == OS_EINVALPARAMS && g_callCount == 0);
            assert(memcmp(g_handle, &before, sizeof(before)) == 0);
        }

        status = ScSHMCommit(g_handle, (void*)(__Heap(5)), PAGE);
        assert(status == OS_EOK);
        if (view) {
            __ExpectCall(0, __CallViewCommit, __Heap(5), PAGE);
        } else {
            __ExpectCall(0, __CallEnsurePages, 1, 1);
            __ExpectCall(1, __CallCommit, __Heap(5), PAGE);
        }

        g_callCount = 0;
        status = ScSHMUnmap(g_handle, (void*)__Heap(4), 2 * PAGE);
        assert(status == OS_EOK && g_callCount == 1 && g_handle->Buffer == NULL);
        __ExpectCall(0, __CallUnmap, __Heap(4), 2 * PAGE);
    }
    puts("syscall ranges: unmap and commit only take user memory");
}

// The range comes from the handle, which the caller can write.
static void
__TestHandleRanges(void)
{
    struct __Range ranges[RANGE_COUNT];
    SHMHandle_t    before;
    oserr_t        status;

    __GetInvalidRanges(ranges);
    for (int view = 0; view < 2; view++) {
        __Reset(view != 0);
        for (int i = 0; i < RANGE_COUNT; i++) {
            __SetHandle(ranges[i].Address, ranges[i].Length);
            before = *g_handle;
            status = ScSHMDetach(g_handle);
            assert(status == OS_EINVALPARAMS && g_callCount == 0);
            status = ScSHMMap(g_handle, PAGE, PAGE, SHM_ACCESS_READ);
            assert(status == OS_EINVALPARAMS && g_callCount == 0);
            assert(memcmp(g_handle, &before, sizeof(before)) == 0);
        }

        // A new mapping replaces the old one.
        __SetHandle(__Heap(4), 2 * PAGE);
        status = ScSHMMap(g_handle, PAGE, PAGE, SHM_ACCESS_READ);
        assert(status == OS_EOK && g_handle->Buffer == (void*)__Heap(8) && g_handle->Length == PAGE);
        if (view) {
            __ExpectCall(0, __CallViewMap, __Heap(4), 2 * PAGE);
        } else {
            __ExpectCall(0, __CallMap, 0, PAGE);
            __ExpectCall(1, __CallUnmap, __Heap(4), 2 * PAGE);
        }

        // A handle without a mapping has no range, whatever its length says.
        __SetHandle(0, PAGE);
        status = ScSHMMap(g_handle, 0, PAGE, SHM_ACCESS_READ);
        assert(status == OS_EOK && g_handle->Buffer == (void*)__Heap(8));

        g_callCount = 0;
        status = ScSHMDetach(g_handle);
        assert(status == OS_EOK && g_callCount == 3 && g_handle->ID == UUID_INVALID);
        __ExpectCall(0, __CallViewCleanup, BUFFER_ID, 0);
        __ExpectCall(1, __CallUnmap, __Heap(8), PAGE);
        __ExpectCall(2, __CallDestroyHandle, BUFFER_ID, 0);
    }
    puts("syscall ranges: the mapping in a handle must be user memory");
}

// Mapping the same offset again uses the address in the handle as a fixed one.
static void
__TestFixedAddress(void)
{
    oserr_t status;

    __Reset(false);
    __SetHandle(__Heap(HEAP_PAGES - 1), PAGE);
    status = ScSHMMap(g_handle, 0, 2 * PAGE, SHM_ACCESS_READ | SHM_ACCESS_COMMIT);
    assert(status == OS_EINVALPARAMS && g_callCount == 0);

    // The length is cut to the size of the buffer first.
    __SetHandle(__Heap(HEAP_PAGES - BUFFER_PAGES), PAGE);
    status = ScSHMMap(g_handle, 0, SIZE_MAX, SHM_ACCESS_READ | SHM_ACCESS_COMMIT);
    assert(status == OS_EOK && g_callCount == 2);
    __ExpectCall(0, __CallEnsurePages, 0, BUFFER_PAGES);
    __ExpectCall(1, __CallMap, __Heap(HEAP_PAGES - BUFFER_PAGES), BUFFER_PAGES * PAGE);
    puts("syscall ranges: a mapping at the address in a handle stays in user memory");
}

// A mapping with SHM_ACCESS_COMMIT gets its pages at once. A page that is attached
// when it is touched is counted from the first page of the buffer, so a mapping that
// starts at a later page would get another one.
static void
__TestCommittedMapping(void)
{
    const unsigned int access = SHM_ACCESS_READ | SHM_ACCESS_WRITE;
    oserr_t            status;

    __Reset(false);
    __SetHandle(0, 0);
    status = ScSHMMap(g_handle, PAGE, PAGE, access | SHM_ACCESS_COMMIT);
    assert(status == OS_EOK && g_callCount == 2);
    __ExpectCall(0, __CallEnsurePages, 1, 1);
    __ExpectCall(1, __CallMap, 0, PAGE);
    assert((g_mapFlags & MAPPING_COMMIT) && g_mapPages == &g_buffer->Pages[1]);

    // A range that starts inside a page can touch one page more. It needs memory too,
    // as a page without any would be mapped at physical address zero.
    __Reset(false);
    __SetHandle(0, 0);
    status = ScSHMMap(g_handle, PAGE + 9, PAGE, access | SHM_ACCESS_COMMIT);
    assert(status == OS_EOK && g_callCount == 2);
    __ExpectCall(0, __CallEnsurePages, 1, 2);
    __ExpectCall(1, __CallMap, 0, PAGE + 9);
    assert((g_mapFlags & MAPPING_COMMIT) && g_mapPages == &g_buffer->Pages[1]);

    // Without the access flag no page gets memory, so none may be attached.
    __Reset(false);
    __SetHandle(0, 0);
    status = ScSHMMap(g_handle, PAGE, PAGE, access);
    assert(status == OS_EOK && g_callCount == 1 && !(g_mapFlags & MAPPING_COMMIT));
    puts("syscall ranges: a committed mapping gets the pages of its own range");
}

// The caller picks the base address too, so it can ask for any page index.
static void
__TestCommitIndex(void)
{
    // Offsets are from the fifth heap page. A base of 0 is that page itself.
    static const struct {
        intptr_t Base;
        intptr_t Address;
        size_t   Length;
    } ranges[] = {
        { 0, -(intptr_t)PAGE, PAGE },                   // Below the base
        { 5, 5, PAGE },                                 // The page of a base inside a page
        { 0, BUFFER_PAGES * PAGE, PAGE },               // One page behind the buffer
        { 0, BUFFER_PAGES * PAGE + 7, 4 * PAGE },
        { 0, 10 * PAGE, PAGE },                         // Far behind the buffer
        { -(intptr_t)(BUFFER_PAGES * PAGE), 0, PAGE },  // Not the base of the mapping
        { -(intptr_t)(PAGE << 32), 0, PAGE },           // An index that an int cuts to 0
        { -(intptr_t)(PAGE << 31), 0, PAGE },           // An index that an int makes negative
        { 0, 0, 0 }
    };
    const size_t      size = sizeof(struct SHMBuffer) + (BUFFER_PAGES + GUARD_PAGES) * sizeof(paddr_t);
    const uintptr_t   mapping = __Heap(4);
    struct SHMBuffer* before = malloc(size);
    oserr_t           status;

    assert(before != NULL);
    __Reset(false);
    memcpy(before, g_buffer, size);
    for (size_t i = 0; i < SIZEOF_ARRAY(ranges); i++) {
        __SetHandle(mapping + (uintptr_t)ranges[i].Base, BUFFER_PAGES * PAGE);
        status = ScSHMCommit(g_handle, (void*)(mapping + (uintptr_t)ranges[i].Address), ranges[i].Length);
        assert(status == OS_EINVALPARAMS && g_callCount == 0);
        assert(memcmp(g_buffer, before, size) == 0);
        assert(g_references == 0);
    }

    // Every page of the buffer can be committed, by any address inside it.
    __SetHandle(mapping, BUFFER_PAGES * PAGE);
    for (size_t i = 0; i < BUFFER_PAGES; i++) {
        g_callCount = 0;
        status = ScSHMCommit(g_handle, (void*)(mapping + i * PAGE + 9), PAGE);
        assert(status == OS_EOK && g_callCount == 2);
        __ExpectCall(0, __CallEnsurePages, i, 1);
        __ExpectCall(1, __CallCommit, mapping + i * PAGE, PAGE);
        assert(g_committedPage == g_buffer->Pages[i]);
    }

    // A range that starts inside the buffer is cut at its end.
    g_callCount = 0;
    status = ScSHMCommit(g_handle, (void*)(mapping + 2 * PAGE), 9 * PAGE);
    assert(status == OS_EOK && g_callCount == 2);
    __ExpectCall(0, __CallEnsurePages, 2, 2);
    __ExpectCall(1, __CallCommit, mapping + 2 * PAGE, 2 * PAGE);

    // The last page of this buffer is not full. It gets its page all the same.
    g_buffer->Length = (BUFFER_PAGES - 1) * PAGE + 100;
    g_callCount = 0;
    status = ScSHMCommit(g_handle, (void*)(mapping + (BUFFER_PAGES - 1) * PAGE), PAGE);
    assert(status == OS_EOK && g_callCount == 2);
    __ExpectCall(0, __CallEnsurePages, BUFFER_PAGES - 1, 1);
    __ExpectCall(1, __CallCommit, mapping + (BUFFER_PAGES - 1) * PAGE, 100);

    // The page behind it is not part of the buffer.
    g_callCount = 0;
    status = ScSHMCommit(g_handle, (void*)(mapping + BUFFER_PAGES * PAGE), PAGE);
    assert(status == OS_EINVALPARAMS && g_callCount == 0);
    g_buffer->Length = BUFFER_PAGES * PAGE;
    assert(memcmp(g_buffer, before, size) == 0 && g_references == 0);
    free(before);
    puts("syscall ranges: a commit only uses the pages of the buffer");
}

// The last page of the buffer is full, or only its first 100 bytes are used. A
// call with the offset that the handle holds updates the mapping.
static void
__TestMapOffset(void)
{
    const size_t      size = sizeof(struct SHMBuffer) + (BUFFER_PAGES + GUARD_PAGES) * sizeof(paddr_t);
    const size_t      lengths[] = { BUFFER_PAGES * PAGE, (BUFFER_PAGES - 1) * PAGE + 100 };
    const uintptr_t   mapping = __Heap(4);
    struct SHMBuffer* before = malloc(size);
    SHMHandle_t       handle;
    oserr_t           status;

    assert(before != NULL);
    for (size_t i = 0; i < 8; i++) {
        const size_t length = lengths[i & 1];
        const bool   update = (i & 2) != 0;
        const bool   commit = (i & 4) != 0;
        unsigned int access = SHM_ACCESS_READ | (commit ? SHM_ACCESS_COMMIT : 0);
        const struct {
            size_t Offset;
            size_t Length;
        } refused[] = {
            { length, PAGE },
            { length, 1 },
            { length + 1, 3 * PAGE },
            { length + PAGE - 1, PAGE },
            { BUFFER_PAGES * PAGE - 1 + (length == BUFFER_PAGES * PAGE ? 1 : 0), 2 * PAGE },
            { BUFFER_PAGES * PAGE, PAGE },
            { (BUFFER_PAGES + 1) * PAGE, PAGE },
            { 100 * PAGE, PAGE },
            { PAGE << 32, PAGE },            // A page index that an int cuts to 0
            { SIZE_MAX, PAGE },
            { SIZE_MAX - PAGE + 1, PAGE },   // The end of the range wraps to 0
            { SIZE_MAX - PAGE + 1, 3 * PAGE },
            { length, SIZE_MAX - length + 2 }
        }, accepted[] = {
            { 0, PAGE },
            { 0, length },
            { (BUFFER_PAGES - 1) * PAGE, 100 },
            { length - 1, 1 },
            { PAGE, 5 * PAGE },
            { 2 * PAGE, SIZE_MAX }
        };

        __Reset(false);
        g_buffer->Length = length;
        memcpy(before, g_buffer, size);
        for (size_t j = 0; j < SIZEOF_ARRAY(refused); j++) {
            __SetHandle(mapping, PAGE);
            g_handle->Offset = update ? refused[j].Offset : 0;
            handle = *g_handle;
            status = ScSHMMap(g_handle, refused[j].Offset, refused[j].Length, access);
            assert(status == OS_EINVALPARAMS && g_callCount == 0 && g_references == 0);
            assert(memcmp(g_handle, &handle, sizeof(handle)) == 0);
            assert(memcmp(g_buffer, before, size) == 0);

            // The same without an old mapping.
            __SetHandle(0, 0);
            handle = *g_handle;
            status = ScSHMMap(g_handle, refused[j].Offset, refused[j].Length, access);
            assert(status == OS_EINVALPARAMS && g_callCount == 0 && g_references == 0);
            assert(memcmp(g_handle, &handle, sizeof(handle)) == 0);
        }

        for (size_t j = 0; j < SIZEOF_ARRAY(accepted); j++) {
            const size_t offset = accepted[j].Offset;
            const size_t left = length - offset;
            const size_t mapped = accepted[j].Length < left ? accepted[j].Length : left;
            int          call = 0;

            g_callCount = 0;
            __SetHandle(update ? mapping : 0, update ? PAGE : 0);
            g_handle->Offset = update ? offset : 0;
            status = ScSHMMap(g_handle, offset, accepted[j].Length, access);
            assert(status == OS_EOK && g_references == 0);
            if (commit) {
                __ExpectCall(call++, __CallEnsurePages, offset / PAGE, DIVUP(mapped, PAGE));
            }
            __ExpectCall(call++, __CallMap, update ? mapping : 0, mapped + (update ? 0 : offset % PAGE));
            assert(g_callCount == call && g_handle->Offset == offset);
            assert(memcmp(g_buffer, before, size) == 0);
        }
    }
    g_buffer->Length = BUFFER_PAGES * PAGE;
    free(before);
    puts("syscall ranges: a mapping only uses the pages of the buffer");
}

static void
__TestCreate(void)
{
    oserr_t status;

    __Reset(false);
    *g_request = (SHM_t) { .Flags = SHM_COMMIT, .Access = SHM_ACCESS_READ, .Size = 2 * PAGE };
    status = ScSHMCreate(g_request, g_handle);
    assert(status == OS_EOK && g_callCount == 1);
    __ExpectCall(0, __CallCreate, 0, 2 * PAGE);
    assert(g_handle->ID == BUFFER_ID && g_handle->Buffer == (void*)__Heap(4));

    g_callCount = 0;
    status = ScSHMCreate((SHM_t*)&g_kernel[0], g_handle);
    assert(status == OS_EINVALPARAMS && g_callCount == 0);

    // A buffer that the caller never learns about is released again.
    status = ScSHMCreate(g_request, (SHMHandle_t*)&g_kernel[0]);
    assert(status == OS_EINVALPARAMS && g_callCount == 4);
    __ExpectCall(1, __CallViewCleanup, BUFFER_ID, 0);
    __ExpectCall(2, __CallUnmap, __Heap(4), 2 * PAGE);
    __ExpectCall(3, __CallDestroyHandle, BUFFER_ID, 0);
    __ExpectKernelUntouched();
    puts("syscall ranges: a new buffer is reported through the copy function");
}

// Pages 0 and 1 of the buffer are next to each other in RAM.
static void
__TestMetrics(void)
{
    oserr_t status;

    __Reset(false);
    status = ScSHMMetrics(BUFFER_ID, g_count, NULL);
    assert(status == OS_EOK && *g_count == 3);
    status = ScSHMMetrics(BUFFER_ID, g_count, g_segments);
    assert(status == OS_EOK && *g_count == 3);
    assert(g_segments[0].Address == g_buffer->Pages[0] && g_segments[0].Length == 2 * PAGE);
    assert(g_segments[1].Address == g_buffer->Pages[2] && g_segments[1].Length == PAGE);
    assert(g_segments[2].Address == g_buffer->Pages[3] && g_segments[2].Length == PAGE);

    // The list may end at the end of user memory, but not behind it.
    status = ScSHMMetrics(BUFFER_ID, g_count, (SHMSG_t*)__Heap(HEAP_PAGES) - 3);
    assert(status == OS_EOK);
    status = ScSHMMetrics(BUFFER_ID, g_count, (SHMSG_t*)__Heap(HEAP_PAGES) - 2);
    assert(status == OS_EINVALPARAMS);
    status = ScSHMMetrics(BUFFER_ID, g_count, (SHMSG_t*)&g_kernel[0]);
    assert(status == OS_EINVALPARAMS);

    // This list starts in front of user memory and ends inside it.
    status = ScSHMMetrics(BUFFER_ID, g_count, (SHMSG_t*)__Heap(0) - 1);
    assert(status == OS_EINVALPARAMS);
    status = ScSHMMetrics(BUFFER_ID, (int*)&g_kernel[0], NULL);
    assert(status == OS_EINVALPARAMS);
    status = ScSHMMetrics(BUFFER_ID, (int*)&g_kernel[0], g_segments);
    assert(status == OS_EINVALPARAMS);
    for (int count = -1; count < 1; count++) {
        *g_count = count;
        status = ScSHMMetrics(BUFFER_ID, g_count, g_segments);
        assert(status == OS_EINVALPARAMS && *g_count == count);
    }

    *g_count = 7;
    status = ScSHMMetrics(BUFFER_ID + 1, g_count, g_segments);
    assert(status == OS_ENOENT && *g_count == 7);
    __ExpectKernelUntouched();
    puts("syscall ranges: the segments of a buffer only go to user memory");
}

int
main(void)
{
    static const paddr_t pages[BUFFER_PAGES] = { 0x80000000, 0x80001000, 0x90000000, 0xa0000000 };

    g_machine.MemoryGranularity = PAGE;
    g_machine.MemoryMap.UserHeap = (SystemMemoryRange_t) { .Start = __Heap(0), .Length = HEAP_SIZE };
    g_buffer = calloc(1, sizeof(struct SHMBuffer) + sizeof(pages) + GUARD_PAGES * sizeof(paddr_t));
    assert(g_buffer != NULL);
    g_buffer->ID = BUFFER_ID;
    g_buffer->Owner = &g_space;
    g_buffer->Length = BUFFER_PAGES * PAGE;
    g_buffer->PageCount = BUFFER_PAGES;
    memcpy(&g_buffer->Pages[0], pages, sizeof(pages));
    memset(&g_buffer->Pages[BUFFER_PAGES], 0xa5, GUARD_PAGES * sizeof(paddr_t));

    __TestArguments();
    __TestHandleRanges();
    __TestFixedAddress();
    __TestCommittedMapping();
    __TestCommitIndex();
    __TestMapOffset();
    __TestCreate();
    __TestMetrics();
    free(g_buffer);
    return 0;
}
