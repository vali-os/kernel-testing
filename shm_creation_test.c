// Exercise SHM creation rollback with real handles and deferred destruction.
#include "../kernel/handles/handle.c"
#include "handle_set_stubs.h"
#include <futex.h>
#include <limits.h>
#include <machine.h>
#include <mutex.h>
#include <shm/shm.h>
#include "../kernel/memory/space/private.h"
#include <ds/streambuffer.h>
#include <stdio.h>
#include <stdlib.h>

static MSContextSecurity_t g_security;
static SystemMachine_t g_machine;
static MemorySpace_t g_space;
static _Alignas(4096) unsigned char g_storage[4096];
static unsigned int g_live;
static int g_failAllocationAfter = -1;
static unsigned int g_mapCalls;
static unsigned int g_failMapAt;
static unsigned int g_unmapCalls;
static bool g_failUserUnmap;
static bool g_userMapped;
static bool g_kernelMapped;
static bool g_pagesAllocated;
static bool g_pinKernelMapping;
static unsigned int g_pageFrees;
static unsigned int g_mutexDestructions;
static uuid_t g_createdHandleID;
static unsigned int g_senderWakes;

MSContextSecurity_t*
MemorySpaceGetSecurityContext(void)
{
    return &g_security;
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

size_t
GetMemorySpacePageSize(void)
{
    return sizeof(g_storage);
}

void*
kmalloc(
    _In_ size_t size)
{
    void* memory;

    if (g_failAllocationAfter == 0) {
        return NULL;
    }
    if (g_failAllocationAfter > 0) {
        g_failAllocationAfter--;
    }
    memory = calloc(1, size);
    assert(memory != NULL);
    g_live++;
    return memory;
}

void
kfree(
    _In_ void* memory)
{
    if (memory != NULL) {
        assert(g_live != 0);
        g_live--;
        free(memory);
    }
}

void*
dsalloc(
    _In_ size_t size)
{
    return malloc(size);
}

void
dsfree(
    _In_ void* memory)
{
    free(memory);
}

void
MutexConstruct(
    _In_ Mutex_t*     mutex,
    _In_ unsigned int flags)
{
    (void)mutex;
    (void)flags;
}

void
MutexDestruct(
    _In_ Mutex_t* mutex)
{
    (void)mutex;
    g_mutexDestructions++;
}

oserr_t
MemorySpaceMap(
    _In_  MemorySpace_t*                space,
    _In_  struct MemorySpaceMapOptions* options,
    _Out_ vaddr_t*                      mappingOut)
{
    assert(space == &g_space && options->Length == sizeof(g_storage));
    g_mapCalls++;
    g_createdHandleID = options->SHMTag;
    if (g_mapCalls == g_failMapAt) {
        return OS_EOOM;
    }
    if (options->Flags & MAPPING_USERSPACE) {
        assert(!g_userMapped && !g_pagesAllocated);
        g_userMapped = true;
        if (options->Pages != NULL) {
            options->Pages[0] = 0x1000;
            g_pagesAllocated = true;
        }
    } else {
        assert(g_userMapped && g_pagesAllocated && !g_kernelMapped);
        g_kernelMapped = true;
        if (g_pinKernelMapping) {
            assert(AcquireGlobalHandle(g_createdHandleID, HandleTypeSHM, NULL) == OS_EOK);
        }
    }
    *mappingOut = (vaddr_t)g_storage;
    return OS_EOK;
}

oserr_t
MemorySpaceUnmap(
    _In_ MemorySpace_t* space,
    _In_ vaddr_t        address,
    _In_ size_t         length)
{
    assert(space == &g_space && address == (vaddr_t)g_storage && length == sizeof(g_storage));
    g_unmapCalls++;
    if (g_userMapped) {
        if (g_failUserUnmap) {
            return OS_EBUSY;
        }
        g_userMapped = false;
    } else {
        assert(g_kernelMapped);
        g_kernelMapped = false;
    }
    return OS_EOK;
}

// The only wake here is the one for senders that wait for room in an IPC ring that
// goes away. The futex is found through the mapping of the ring, so the kernel
// mapping must still be there.
oserr_t
FutexWake(
    _In_ _Atomic(int)* futex,
    _In_ int           count,
    _In_ int           flags)
{
    assert(g_kernelMapped && "the senders are woken after the ring was unmapped");
    assert(futex == &((streambuffer_t*)g_storage)->producer_wait_word);
    assert(count == INT_MAX && flags == 0);
    g_senderWakes++;
    return OS_ENOENT;
}

void
FreePhysicalMemory(
    _In_ int            count,
    _In_ const paddr_t* pages)
{
    assert(count == 1);
    assert(!g_userMapped && !g_kernelMapped);
    if (pages[0] != 0) {
        assert(pages[0] == 0x1000 && g_pagesAllocated);
        g_pagesAllocated = false;
        g_pageFrees++;
    }
}

oserr_t
GetMemorySpaceMapping(
    _In_ MemorySpace_t* space,
    _In_ vaddr_t        address,
    _In_ int            count,
    _Out_ paddr_t*      pages)
{
    (void)pages;
    assert(space == &g_space && address == (vaddr_t)g_storage && count == 1);
    return OS_ENOENT;
}

oserr_t
SystemMemoryReleaseAllocation(
    _In_ struct SystemMemoryAllocation* allocation)
{
    (void)allocation;
    assert(false);
    return OS_ENOTSUPPORTED;
}

// Only uncached storage (SHMCreateStorage) does cache work, and this test
// creates none. uncached_allocation_test.c covers it.
void
ArchDataCacheCleanInvalidate(
    _In_ uintptr_t physical,
    _In_ size_t    length)
{
    (void)physical;
    (void)length;
    assert(false);
}

static void
__DrainJanitor(void)
{
    element_t* entry;

    while ((entry = queue_pop(&g_cleanQueue)) != NULL) {
        __CleanupHandle((struct ResourceHandle*)entry);
    }
}

static void
__CheckFailedCreation(
    _In_ SHM_t* configuration,
    _In_ oserr_t expected)
{
    SHMHandle_t handle;
    SHMHandle_t saved;
    unsigned int live = g_live;
    size_t records = g_handles.element_count;

    memset(&handle, 0xa5, sizeof(handle));
    memcpy(&saved, &handle, sizeof(saved));
    assert(SHMCreate(configuration, &handle) == expected);
    assert(memcmp(&saved, &handle, sizeof(saved)) == 0);
    assert(!g_userMapped);
    __DrainJanitor();
    assert(g_live == live && g_handles.element_count == records);
    assert(!g_kernelMapped && !g_pagesAllocated);
}

static int
__GlobalReferences(
    _In_ uuid_t handleID)
{
    struct ResourceHandle* resource = __LookupGlobalSafe(handleID);

    assert(resource != NULL);
    return resource->References;
}

// Creates a buffer of the given kind that must succeed, without a path.
static void
__CreateBuffer(
    _In_  unsigned int flags,
    _Out_ SHMHandle_t* handle)
{
    SHM_t configuration = {
        .Key = NULL,
        .Flags = flags,
        .Size = sizeof(g_storage)
    };

    assert(SHMCreate(&configuration, handle) == OS_EOK);
    assert(handle->ID == g_createdHandleID && handle->Buffer == g_storage);
    assert(g_userMapped && g_pagesAllocated);
}

// Ends a buffer from __CreateBuffer the way process teardown does: the user
// mapping goes first, then the creator's grant. The janitor then removes the
// kernel mapping and frees the pages.
static void
__DestroyBuffer(
    _In_ SHMHandle_t* handle)
{
    unsigned int frees = g_pageFrees;
    unsigned int destructors = g_mutexDestructions;

    assert(MemorySpaceUnmap(&g_space, (vaddr_t)handle->Buffer, handle->Length) == OS_EOK);
    assert(DestroyHandle(handle->ID) == OS_EOK);
    __DrainJanitor();
    assert(!g_userMapped && !g_kernelMapped && !g_pagesAllocated);
    assert(g_pageFrees == frees + 1 && g_mutexDestructions == destructors + 1);
    assert(LookupGlobalHandle(handle->ID, HandleTypeSHM) == NULL);
}

// An SHM_ASYNC buffer is mapped for the creator and for the kernel, like an IPC
// buffer, but gets no stream header. Only SHMAcquireAsyncBufferReference
// accepts it, and that function accepts no other kind.
static void
__CheckAsyncBuffer(void)
{
    SHMHandle_t handle;
    SHMHandle_t other;
    unsigned char pattern[sizeof(g_storage)];
    unsigned int live = g_live;
    size_t records = g_handles.element_count;
    unsigned int unmaps;
    void* buffer;
    size_t length;
    int references;

    memset(g_storage, 0xa5, sizeof(g_storage));
    memcpy(pattern, g_storage, sizeof(pattern));
    unmaps = g_unmapCalls;
    g_mapCalls = 0;
    __CreateBuffer(SHM_ASYNC, &handle);
    assert(g_mapCalls == 2 && g_kernelMapped && g_unmapCalls == unmaps);
    assert(memcmp(pattern, g_storage, sizeof(pattern)) == 0);

    // The asynchronous queue gets the kernel mapping and the full length, and
    // holds a reference until it releases it.
    references = __GlobalReferences(handle.ID);
    buffer = NULL;
    length = 0;
    assert(SHMAcquireAsyncBufferReference(handle.ID, &buffer, NULL) == OS_EINVALPARAMS);
    assert(SHMAcquireAsyncBufferReference(handle.ID, &buffer, &length) == OS_EOK);
    assert(buffer == g_storage && length == sizeof(g_storage));
    assert(__GlobalReferences(handle.ID) == references + 1);
    assert(ReleaseGlobalHandle(handle.ID) == OS_EINCOMPLETE);

    // It can never be the destination of an IPC message. A refused lookup
    // leaves no reference behind.
    buffer = NULL;
    assert(SHMAcquireIPCBufferReference(handle.ID, &buffer) == OS_EINVALPARAMS);
    assert(SHMAcquireGlobalIPCBuffer(handle.ID, &buffer) == OS_EINVALPARAMS);
    assert(buffer == NULL && __GlobalReferences(handle.ID) == references);
    __DestroyBuffer(&handle);
    assert(g_unmapCalls == unmaps + 2);

    // An IPC buffer and a regular buffer are not asynchronous rings.
    __CreateBuffer(SHM_IPC, &other);
    references = __GlobalReferences(other.ID);
    assert(SHMAcquireAsyncBufferReference(other.ID, &buffer, &length) == OS_EINVALPARAMS);
    assert(__GlobalReferences(other.ID) == references);
    assert(SHMAcquireIPCBufferReference(other.ID, &buffer) == OS_EOK && buffer == g_storage);
    assert(ReleaseGlobalHandle(other.ID) == OS_EINCOMPLETE);
    __DestroyBuffer(&other);

    __CreateBuffer(SHM_COMMIT, &other);
    assert(!g_kernelMapped);
    references = __GlobalReferences(other.ID);
    assert(SHMAcquireAsyncBufferReference(other.ID, &buffer, &length) == OS_EINVALPARAMS);
    assert(__GlobalReferences(other.ID) == references);
    __DestroyBuffer(&other);
    assert(g_live == live && g_handles.element_count == records);
}

// The end of an IPC buffer wakes the senders that wait for room in its ring,
// once and whatever the wait word holds, as the receiver can write that word. No
// other kind of buffer has such senders.
static void
__CheckSenderWake(void)
{
    const unsigned int otherKinds[] = { SHM_ASYNC, SHM_COMMIT };
    streambuffer_t*    stream = (streambuffer_t*)g_storage;
    SHMHandle_t        handle;
    void*              buffer;

    for (int word = 0; word < 2; word++) {
        g_senderWakes = 0;
        __CreateBuffer(SHM_IPC, &handle);
        atomic_store(&stream->producer_wait_word, word);
        assert(g_senderWakes == 0);
        __DestroyBuffer(&handle);
        assert(g_senderWakes == 1);
    }

    // Nobody is woken while a send still holds a reference on the buffer.
    g_senderWakes = 0;
    __CreateBuffer(SHM_IPC, &handle);
    assert(SHMAcquireGlobalIPCBuffer(handle.ID, &buffer) == OS_EOK);
    assert(MemorySpaceUnmap(&g_space, (vaddr_t)handle.Buffer, handle.Length) == OS_EOK);
    assert(DestroyHandle(handle.ID) != OS_ENOENT);
    __DrainJanitor();
    assert(g_senderWakes == 0 && g_kernelMapped);
    assert(ReleaseGlobalHandle(handle.ID) == OS_EOK);
    __DrainJanitor();
    assert(g_senderWakes == 1 && !g_kernelMapped && !g_pagesAllocated);

    g_senderWakes = 0;
    for (size_t i = 0; i < sizeof(otherKinds) / sizeof(otherKinds[0]); i++) {
        __CreateBuffer(otherKinds[i], &handle);
        __DestroyBuffer(&handle);
    }
    assert(g_senderWakes == 0);
}

int
main(void)
{
    SHM_t configuration = {
        .Key = "/test/creation",
        .Flags = SHM_IPC,
        .Size = sizeof(g_storage)
    };
    SHMHandle_t handle;
    SHMHandle_t saved;
    uuid_t occupiedHandleID;
    uuid_t resolvedGlobalHandleID;
    unsigned int unmaps;
    unsigned int frees;
    unsigned int destructors;
    int failure;

    assert(InitializeHandles() == OS_EOK);
    g_security.HandleTable = CreateHandleGrantsTable();
    assert(g_security.HandleTable != NULL);
    // The old device kind and all unknown kinds fail before allocating or
    // mapping anything, including when ordinary creation flags are present.
    // SHM_ASYNC is a known kind and is checked in __CheckAsyncBuffer.
    for (configuration.Flags = 0x300U; configuration.Flags <= SHM_KIND_MASK;
         configuration.Flags += 0x100U) {
        if (configuration.Flags == SHM_ASYNC) {
            continue;
        }
        __CheckFailedCreation(&configuration, OS_ENOTSUPPORTED);
        configuration.Flags |= SHM_COMMIT | SHM_CLEAN;
        __CheckFailedCreation(&configuration, OS_ENOTSUPPORTED);
        configuration.Flags &= SHM_KIND_MASK;
    }
    assert(g_mapCalls == 0 && g_unmapCalls == 0 && g_mutexDestructions == 0);
    configuration.Flags = SHM_REGIONS;
    __CheckFailedCreation(&configuration, OS_EINVALPARAMS);
    configuration.Flags = SHM_REGIONS | SHM_COMMIT | SHM_IPC;
    __CheckFailedCreation(&configuration, OS_EINVALPARAMS);
    configuration.Flags = SHM_REGIONS | SHM_COMMIT | SHM_TRAP;
    __CheckFailedCreation(&configuration, OS_EINVALPARAMS);
    configuration.Flags = SHM_REGIONS | SHM_COMMIT | SHM_ASYNC;
    __CheckFailedCreation(&configuration, OS_EINVALPARAMS);
    assert(g_mapCalls == 0 && g_unmapCalls == 0 && g_mutexDestructions == 0);
    configuration.Flags = SHM_IPC;

    for (failure = 0; failure < 2; failure++) {
        g_failAllocationAfter = failure;
        __CheckFailedCreation(&configuration, OS_EOOM);
        g_failAllocationAfter = -1;
    }

    g_mapCalls = 0;
    g_failMapAt = 1;
    __CheckFailedCreation(&configuration, OS_EOOM);
    assert(LookupHandleByPath(configuration.Key, &resolvedGlobalHandleID) == OS_ENOENT);
    g_mapCalls = 0;
    g_failMapAt = 2;
    unmaps = g_unmapCalls;
    g_senderWakes = 0;
    __CheckFailedCreation(&configuration, OS_EOOM);
    assert(g_unmapCalls == unmaps + 1);
    assert(g_senderWakes == 0 && "a ring without a kernel mapping has no senders");
    g_failMapAt = 0;

    occupiedHandleID = CreateHandle(HandleTypeGeneric, NULL, NULL, NULL);
    assert(RegisterHandlePath(occupiedHandleID, configuration.Key) == OS_EOK);
    unmaps = g_unmapCalls;
    frees = g_pageFrees;
    destructors = g_mutexDestructions;
    __CheckFailedCreation(&configuration, OS_EEXISTS);
    assert(g_unmapCalls == unmaps + 2 && g_pageFrees == frees + 1);
    assert(g_mutexDestructions == destructors + 1);
    assert(LookupGlobalHandle(g_createdHandleID, HandleTypeSHM) == NULL);
    assert(LookupHandleByPath(configuration.Key, &resolvedGlobalHandleID) == OS_EOK);
    assert(resolvedGlobalHandleID == occupiedHandleID);

    // The common SHMCreate rollback also applies to non-IPC user mappings.
    configuration.Flags = SHM_COMMIT;
    __CheckFailedCreation(&configuration, OS_EEXISTS);

    // Another kernel operation may already hold a reference when setup fails.
    configuration.Flags = SHM_IPC;
    g_pinKernelMapping = true;
    destructors = g_mutexDestructions;
    assert(SHMCreate(&configuration, &handle) == OS_EEXISTS);
    g_pinKernelMapping = false;
    __DrainJanitor();
    assert(!g_userMapped && g_kernelMapped && g_pagesAllocated);
    assert(LookupHandle(g_createdHandleID, HandleTypeSHM) == NULL);
    assert(LookupGlobalHandle(g_createdHandleID, HandleTypeSHM) != NULL);
    assert(g_mutexDestructions == destructors);
    assert(ReleaseGlobalHandle(g_createdHandleID) == OS_EOK);
    __DrainJanitor();
    assert(!g_kernelMapped && !g_pagesAllocated);
    assert(g_mutexDestructions == destructors + 1);

    __CheckAsyncBuffer();
    __CheckSenderWake();

    memset(&handle, 0xa5, sizeof(handle));
    memcpy(&saved, &handle, sizeof(saved));
    frees = g_pageFrees;

    // Failed unmap keeps the creator's grant until its address space is gone.
    configuration.Flags = SHM_IPC;
    g_failUserUnmap = true;
    assert(SHMCreate(&configuration, &handle) == OS_EEXISTS);
    assert(memcmp(&saved, &handle, sizeof(saved)) == 0);
    __DrainJanitor();
    assert(g_userMapped && g_kernelMapped && g_pagesAllocated);
    assert(LookupHandle(g_createdHandleID, HandleTypeSHM) != NULL);
    assert(g_pageFrees == frees);

    // Memory-space teardown clears user mappings before destroying group grants.
    g_userMapped = false;
    g_failUserUnmap = false;
    DestroyHandleGrantsTable(g_security.HandleTable);
    __DrainJanitor();
    assert(!g_kernelMapped && !g_pagesAllocated);
    assert(g_live == 0 && g_handles.element_count == 0);
    assert(LookupHandleByPath(configuration.Key, &resolvedGlobalHandleID) == OS_ENOENT);
    hashtable_destroy(&g_handles);
    hashtable_destroy(&g_handlemappings);
    puts("SHM creation: allocation/map/path rollback, deferred cleanup, asynchronous rings, waking of waiting senders and failed-unmap preservation passed");
    return 0;
}

// This creation-only fixture has no process VM allocations.
oserr_t
MSAllocationFindSHM(
    _In_ struct MSContext* context,
    _In_ vaddr_t address,
    _In_ size_t length,
    _In_ bool allowFreedPages,
    _Out_ struct MSAllocation** allocationOut)
{
    assert(context == NULL);
    *allocationOut = NULL;
    return OS_EOK;
}

void
MutexLock(
    _In_ Mutex_t* mutex)
{
    abort();
}

void
MutexUnlock(
    _In_ Mutex_t* mutex)
{
    abort();
}
