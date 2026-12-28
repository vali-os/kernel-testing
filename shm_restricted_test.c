// Real grants, restricted SHM and VM operations with a deterministic page table.
#define TEST_HANDLE_SETS
#define main __GrantBaseline
#define MemorySpaceCopyFromUser __GrantCopyFromUser
#define MemorySpaceCopyToUser __GrantCopyToUser
#include "handle_grants_test.c"
#undef MemorySpaceCopyFromUser
#undef MemorySpaceCopyToUser
#undef main

oserr_t MemorySpaceCopyFromUser(void*, const void*, size_t);
oserr_t MemorySpaceCopyToUser(void*, const void*, size_t);
#undef __MODULE
#ifndef MEMORY_SPACE_MAP_SOURCE
#define MEMORY_SPACE_MAP_SOURCE "../kernel/memory/space/map.c"
#endif
#include MEMORY_SPACE_MAP_SOURCE
#include "../kernel/memory/space/mapping.c"
// Context lookups by MSCloneSourceRelease are recorded, so a test can check
// that a dying context never tries to acquire itself.
oserr_t __TrackedAcquireGlobalHandle(uuid_t, HandleType_t, void**);
#define AcquireGlobalHandle __TrackedAcquireGlobalHandle
#ifndef MEMORY_SPACE_ALLOCATIONS_SOURCE
#define MEMORY_SPACE_ALLOCATIONS_SOURCE "../kernel/memory/space/allocations.c"
#endif
#include MEMORY_SPACE_ALLOCATIONS_SOURCE
#undef AcquireGlobalHandle
#ifndef MEMORY_SPACE_UNMAP_SOURCE
#define MEMORY_SPACE_UNMAP_SOURCE "../kernel/memory/space/unmap.c"
#endif
#include MEMORY_SPACE_UNMAP_SOURCE
#define GetCurrentMemorySpace __ProductionGetCurrentMemorySpace
#include "../kernel/memory/space/utils.c"
#undef GetCurrentMemorySpace
#define MemorySpaceGetSecurityContext __ProductionSecurityContext
#ifndef MEMORY_SPACE_CONTEXT_SOURCE
#define MEMORY_SPACE_CONTEXT_SOURCE "../kernel/memory/space/context.c"
#endif
#include MEMORY_SPACE_CONTEXT_SOURCE
#undef MemorySpaceGetSecurityContext
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#include "../kernel/memory/shm/backing.c"
#include "../kernel/memory/shm/ipc.c"
#include "../kernel/memory/shm/mapping.c"
#include "../kernel/memory/shm/shm.c"
#undef __MODULE
#define THREAD_GET(id) ((Thread_t*)LookupHandle(id, HandleTypeThread))
#include "../kernel/api/memory.c"
#undef __MODULE
#ifndef HANDLE_SET_SOURCE
#define HANDLE_SET_SOURCE "../kernel/handles/set.c"
#endif
#include HANDLE_SET_SOURCE

#define PAGE_SIZE 4096
#define VM_BASE 0x10000000

oserr_t
FutexWait(
    OSAsyncContext_t* async,
    _Atomic(int)* value,
    int expected,
    int flags,
    _Atomic(int)* other,
    int count,
    int operation,
    OSTimestamp_t* deadline)
{
    return OS_ETIMEOUT;
}

// The handle set tries a wait record before a forked wait. These tests model
// the forked wait, so the record path always declines.
oserr_t
FutexWaitAsync(
    _In_ OSAsyncContext_t* async,
    _In_ _Atomic(int)*     value,
    _In_ int               expected,
    _In_ int               flags)
{
    (void)async;
    (void)value;
    (void)expected;
    (void)flags;
    return OS_ENOTSUPPORTED;
}

// No test creates an asynchronous queue, so MarkHandle never signals one.
oserr_t
AsyncQueueSignal(
    _In_ uuid_t handle)
{
    (void)handle;
    abort();
}

oserr_t
FutexWake(
    _Atomic(int)* value,
    int count,
    int flags)
{
    return OS_EOK;
}

static void
__TestSHMNotificationRouting(
    _In_ MSContextSecurity_t* sender,
    _In_ MSContextSecurity_t* receiver,
    _In_ uuid_t              backing,
    _In_ uuid_t              first,
    _In_ uuid_t              second,
    _In_ GrantToken_t*       token)
{
    struct ioset_event watch = {.events = IOSETIN, .data.handle = 11};
    struct ioset_event events[3];
    SHMHandle_t       closing;
    uuid_t            queue;
    int               count;

    g_currentContext = receiver;
    queue = CreateHandleSet(0);
    assert(ControlHandleSet(queue, IOSET_ADD, first, &watch) == OS_EOK);
    watch.data.handle = 22;
    assert(ControlHandleSet(queue, IOSET_ADD, second, &watch) == OS_EOK);

    // A plain buffer poster and two independently imported views share the
    // backing ID, while their subscriptions keep separate reference IDs.
    g_currentContext = sender;
    assert(MarkHandle(backing, IOSETIN) == OS_EOK);
    g_currentContext = receiver;
    assert(WaitForHandleSet(queue, NULL, events, 3, 0, NULL, &count) == OS_EOK);
    assert(count == 2 && events[0].data.handle == 11 && events[1].data.handle == 22);
    assert(ControlHandleSet(queue, IOSET_DEL, first, NULL) == OS_EOK);
    assert(MarkHandle(first, IOSETIN) == OS_EOK);
    assert(WaitForHandleSet(queue, NULL, events, 3, 0, NULL, &count) == OS_EOK);
    assert(count == 1 && events[0].data.handle == 22);

    assert(SHMAttachToken(token, NULL, &closing) == OS_EOK);
    watch.data.handle = 33;
    assert(ControlHandleSet(queue, IOSET_ADD, closing.ID, &watch) == OS_EOK);
    assert(MarkHandle(first, IOSETIN) == OS_EOK);
    assert(DestroyHandle(closing.ID) == OS_EOK);
    assert(WaitForHandleSet(queue, NULL, events, 3, 0, NULL, &count) == OS_EOK);
    assert(count == 1 && events[0].data.handle == 22);
    assert(WaitForHandleSet(queue, NULL, events, 3, 0, NULL, &count) == OS_ETIMEOUT);
    assert(DestroyHandle(queue) == OS_EOK);
    __DrainJanitor();
    assert(g_handleSets.element_count == 0);
}

/** Simulated page-table entry; clean-page tests use host memory for physical pages. */
struct __TestPage {
    vaddr_t      Address;
    paddr_t      Physical;
    unsigned int Flags;
};
static struct __TestPage g_pages[128];
static MemorySpace_t    g_space;
static SystemMachine_t  g_machine;
static vaddr_t          g_nextAddress = VM_BASE;
static unsigned int    g_backingDeletes;
static unsigned int    g_pageChanges;
static bool            g_failMap;
static bool            g_failUnmap;
static vaddr_t         g_failUnmapAddress;
static bool            g_failCopyIn;
static size_t          g_copyOutLimit = SIZE_MAX;
static Mutex_t*        g_heldLocks[16];
static size_t          g_lockCount;
static bool            g_testCleanPages;
static unsigned int    g_cleanPageCount;
static unsigned int    g_cleanPageFrees;
static _Alignas(PAGE_SIZE) unsigned char g_cleanPages[4][PAGE_SIZE];

static void __TestSingleUseAttachment(uuid_t source);
static void __TestDestinationAttachment(uuid_t source, MSContextSecurity_t* destination);
static bool g_allowDestinationImport;

oserr_t
CapabilityVerify(
    _In_ Capabilities_t capabilities)
{
    assert(capabilities == CAPABILITY_MEMORYSPACE_MANAGEMENT);
    return g_allowDestinationImport ? OS_EOK : OS_EPERMISSIONS;
}

// Service references are covered by handle_provider_test; this suite uses SHM.
oserr_t
HandleProviderImport(
    _In_  const GrantToken_t*  token,
    _In_  MSContextSecurity_t* receiver,
    _Out_ uuid_t*             reference)
{
    return OS_ENOTSUPPORTED;
}

static struct __TestPage*
__Page(
    _In_ vaddr_t address)
{
    size_t i;

    address &= ~(PAGE_SIZE - 1);
    for (i = 0; i < 128; i++) {
        if (g_pages[i].Address == address) {
            return &g_pages[i];
        }
    }
    for (i = 0; i < 128; i++) {
        if (g_pages[i].Address == 0) {
            g_pages[i].Address = address;
            return &g_pages[i];
        }
    }
    abort();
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

void
MutexConstruct(
    _In_ Mutex_t* mutex,
    _In_ unsigned int flags)
{
    memset(mutex, 0, sizeof(*mutex));
}

void
MutexDestruct(
    _In_ Mutex_t* mutex)
{
}

void
MutexLock(
    _In_ Mutex_t* mutex)
{
    size_t i;

    for (i = 0; i < g_lockCount; i++) {
        assert(g_heldLocks[i] != mutex);
    }
    assert(g_lockCount < 16);
    g_heldLocks[g_lockCount++] = mutex;
}

void
MutexUnlock(
    _In_ Mutex_t* mutex)
{
    assert(g_lockCount != 0 && g_heldLocks[g_lockCount - 1] == mutex);
    g_lockCount--;
}

uintptr_t
DynamicMemoryPoolAllocate(
    _In_ DynamicMemoryPool_t* pool,
    _In_ size_t size)
{
    vaddr_t result = g_nextAddress;

    g_nextAddress += DIVUP(size, PAGE_SIZE) * PAGE_SIZE + PAGE_SIZE;
    return result;
}

void
DynamicMemoryPoolFree(
    _In_ DynamicMemoryPool_t* pool,
    _In_ uintptr_t address)
{
}

int
DynamicMemoryPoolContains(
    _In_ DynamicMemoryPool_t* pool,
    _In_ uintptr_t address)
{
    return address >= VM_BASE;
}

void
DynamicMemoryPoolDestroy(
    _In_ DynamicMemoryPool_t* pool)
{
}

uintptr_t
StaticMemoryPoolAllocate(
    _In_ StaticMemoryPool_t* pool,
    _In_ size_t size)
{
    if (g_testCleanPages) {
        assert(size == PAGE_SIZE && g_cleanPageCount != 0);
        return (vaddr_t)g_cleanPages[g_cleanPageCount - 1];
    }
    return 0;
}

void
StaticMemoryPoolFree(
    _In_ StaticMemoryPool_t* pool,
    _In_ uintptr_t address)
{
}

int
StaticMemoryPoolContains(
    _In_ StaticMemoryPool_t* pool,
    _In_ uintptr_t address)
{
    return 0;
}

oserr_t
AllocatePhysicalMemory(
    _In_ size_t mask,
    _In_ int count,
    _Out_ uintptr_t* pages)
{
    int i;

    for (i = 0; i < count; i++) {
        if (g_testCleanPages) {
            assert(g_cleanPageCount < 3);
            pages[i] = (paddr_t)g_cleanPages[g_cleanPageCount++];
            memset((void*)pages[i], 0xa5, PAGE_SIZE);
        } else {
            pages[i] = 0xA00000 + i * PAGE_SIZE;
        }
    }
    return OS_EOK;
}

void
FreePhysicalMemory(
    _In_ int count,
    _In_ const uintptr_t* pages)
{
    if (g_testCleanPages) {
        g_cleanPageFrees += count;
        return;
    }
    // Restricted mappings must never free their backing through the page table.
    assert(count == 0);
}

void
MSSync(
    _In_ MemorySpace_t* space,
    _In_ uintptr_t address,
    _In_ size_t size)
{
}

// Only the mapping of a program loader needs this, and no test here has one.
void
ArchMmuSyncCode(
    _In_ MemorySpace_t* space,
    _In_ vaddr_t        address,
    _In_ size_t         length)
{
    abort();
}

// The physical address of a page is its host address in the tests with clean pages.
oserr_t
ArchMmuZeroFrame(
    _In_ paddr_t frame,
    _In_ unsigned int flags)
{
    (void)flags;
    assert(g_testCleanPages && frame % PAGE_SIZE == 0);
    memset((void*)frame, 0, PAGE_SIZE);
    return OS_EOK;
}

oserr_t
ArchMmuSetVirtualPages(
    _In_ MemorySpace_t* space,
    _In_ vaddr_t address,
    _In_ const paddr_t* pages,
    _In_ int count,
    _In_ unsigned int flags,
    _Out_ int* updated)
{
    int i;
    struct __TestPage* page;

    *updated = 0;
    for (i = 0; i < count; i++) {
        page = __Page(address + i * PAGE_SIZE);
        page->Physical = pages[i];
        page->Flags = flags;
        (*updated)++;
        g_pageChanges++;
        if (g_failMap) {
            return OS_EOOM;
        }
    }
    return OS_EOK;
}

oserr_t
ArchMmuReserveVirtualPages(
    _In_ MemorySpace_t* space,
    _In_ vaddr_t address,
    _In_ int count,
    _In_ unsigned int flags,
    _Out_ int* updated)
{
    *updated = 0;
    return OS_ENOTSUPPORTED;
}

oserr_t
ArchMmuSetContiguousVirtualPages(
    _In_ MemorySpace_t* space,
    _In_ vaddr_t address,
    _In_ paddr_t physical,
    _In_ int count,
    _In_ unsigned int flags,
    _Out_ int* updated)
{
    *updated = 0;
    return OS_ENOTSUPPORTED;
}

oserr_t
ArchMmuClearVirtualPages(
    _In_ MemorySpace_t* space,
    _In_ vaddr_t address,
    _In_ int count,
    _Out_ paddr_t* physical,
    _Out_ int* freed,
    _Out_ int* cleared)
{
    int i;
    struct __TestPage* page;

    *cleared = 0;
    *freed = 0;
    if (address == g_failUnmapAddress) {
        return OS_EDEVFAULT;
    }
    if (g_failUnmap) {
        return OS_EBUSY;
    }
    for (i = 0; i < count; i++) {
        page = __Page(address + i * PAGE_SIZE);
        if (page->Flags == 0) {
            return OS_ENOENT;
        }
        if (page->Physical != 0) {
            assert(page->Flags & MAPPING_PERSISTENT);
        }
        page->Physical = 0;
        page->Flags = 0;
        (*cleared)++;
    }
    return OS_EOK;
}

oserr_t
ArchMmuVirtualToPhysical(
    _In_ MemorySpace_t* space,
    _In_ vaddr_t address,
    _In_ int count,
    _Out_ paddr_t* physical,
    _Out_ int* retrieved)
{
    int i;

    for (i = 0; i < count; i++) {
        physical[i] = __Page(address + i * PAGE_SIZE)->Physical;
    }
    // The MMU contract preserves the byte offset in the first result. Later
    // results describe page starts, as the AArch64 implementation does.
    if (count != 0 && physical[0] != 0) {
        physical[0] += address % PAGE_SIZE;
    }
    *retrieved = count;
    return OS_EOK;
}

oserr_t
ArchMmuGetPageAttributes(
    _In_ MemorySpace_t* space,
    _In_ vaddr_t address,
    _In_ int count,
    _Out_ unsigned int* attributes,
    _Out_ int* retrieved)
{
    int i;

    for (i = 0; i < count; i++) {
        attributes[i] = __Page(address + i * PAGE_SIZE)->Flags;
    }
    *retrieved = count;
    return OS_EOK;
}

oserr_t
ArchMmuUpdatePageAttributes(
    _In_ MemorySpace_t* space,
    _In_ vaddr_t address,
    _In_ int count,
    _InOut_ unsigned int* attributes,
    _Out_ int* updated)
{
    unsigned int old = __Page(address)->Flags;
    int i;

    for (i = 0; i < count; i++) {
        __Page(address + i * PAGE_SIZE)->Flags = *attributes;
        g_pageChanges++;
    }
    *attributes = old;
    *updated = count;
    return OS_EOK;
}

oserr_t
ArchMmuCommitVirtualPage(
    _In_ MemorySpace_t* space,
    _In_ vaddr_t address,
    _In_ const paddr_t* physical,
    _In_ int count,
    _Out_ int* committed)
{
    int i;

    for (i = 0; i < count; i++) {
        __Page(address + i * PAGE_SIZE)->Physical = physical[i];
        __Page(address + i * PAGE_SIZE)->Flags |= MAPPING_COMMIT;
    }
    *committed = count;
    return OS_EOK;
}

static oserr_t
__CopyRestrictedUser(
    _In_ void* user,
    _In_ void* kernel,
    _In_ size_t length,
    _In_ bool toUser)
{
    if (user == NULL || (!toUser && g_failCopyIn)) {
        return OS_EINVALPARAMS;
    }
    if (toUser && g_copyOutLimit < length) {
        memcpy(user, kernel, g_copyOutLimit);
        return OS_EINVALPARAMS;
    }
    memcpy(toUser ? user : kernel, toUser ? kernel : user, length);
    return OS_EOK;
}

oserr_t
MemorySpaceCopyFromUser(
    _Out_ void*       kernelBuffer,
    _In_  const void* userBuffer,
    _In_  size_t      length)
{
    return __CopyRestrictedUser((void*)userBuffer, kernelBuffer, length, false);
}

oserr_t
MemorySpaceCopyToUser(
    _Out_ void*       userBuffer,
    _In_  const void* kernelBuffer,
    _In_  size_t      length)
{
    return __CopyRestrictedUser(userBuffer, (void*)kernelBuffer, length, true);
}

// The real range check is covered by user_copy_test. Here everything from
// VM_BASE up is userspace.
bool
MemorySpaceIsUserRange(
    _In_ uintptr_t address,
    _In_ size_t    length)
{
    return address >= VM_BASE && length != 0 && length - 1 <= UINTPTR_MAX - address;
}

oserr_t
SystemMemoryReleaseAllocation(
    _In_ struct SystemMemoryAllocation* allocation)
{
    abort();
}

static void
__DeleteBacking(
    _In_ void* resource)
{
    g_backingDeletes++;
    kfree(resource);
}

static void
__TestSparseMapping(
    _In_ struct SHMBuffer* backing,
    _In_ MSContextSecurity_t* sender,
    _In_ MSContextSecurity_t* receiver)
{
    GrantTokenOptions_t options = {
        .ResourceType = GrantTokenResourceTypeSHM,
        .Scope = GrantTokenScopeRead | GrantTokenScopeWrite,
        .Data.SHM.Offset = 2 * PAGE_SIZE,
        .Data.SHM.Length = 2 * PAGE_SIZE
    };
    GrantToken_t token;
    SHMHandle_t view;
    vaddr_t address;
    unsigned int previous;

    backing->Pages[2] = 0;
    g_currentContext = sender;
    assert(GrantTokenCreate(backing->ID, &options, &token) == OS_EOK);
    g_currentContext = receiver;
    assert(SHMAttachToken(&token, NULL, &view) == OS_EOK);
    assert(SHMMap(&view, 0, 2 * PAGE_SIZE, SHM_ACCESS_READ) == OS_EOK);
    address = (vaddr_t)view.Buffer;
    assert(!(__Page(address)->Flags & MAPPING_COMMIT));
    assert(__Page(address + PAGE_SIZE)->Flags & MAPPING_COMMIT);
    assert(MemorySpaceChangeProtection(&g_space, address, 2 * PAGE_SIZE,
                                      MAPPING_USERSPACE, &previous) == OS_EOK);
    assert(!(__Page(address)->Flags & MAPPING_COMMIT));
    assert(__Page(address + PAGE_SIZE)->Flags & MAPPING_COMMIT);
    assert(!(__Page(address + PAGE_SIZE)->Flags & MAPPING_READONLY));
    assert(DestroyHandle(view.ID) == OS_EOK);
    g_currentContext = sender;
    assert(GrantTokenRevoke(token.ControlHandleID) == OS_EOK);
    g_currentContext = receiver;
    __DrainJanitor();
    assert(SHMCommitFault(backing->ID, address, address + 100) == OS_EOK);
    assert(__Page(address)->Physical == backing->Pages[2] && backing->Pages[2] != 0);
    assert(__Page(address)->Flags & MAPPING_COMMIT);

    // A full cleanup must work even after a subrange was unmapped.
    assert(MemorySpaceUnmap(&g_space, address, PAGE_SIZE) == OS_EINCOMPLETE);
    assert(MemorySpaceChangeProtection(&g_space, address, PAGE_SIZE,
                                      MAPPING_READONLY, &previous) == OS_EINVALPARAMS);
    assert(MemorySpaceUnmap(&g_space, address, 2 * PAGE_SIZE) == OS_EOK);
    __DrainJanitor();

    // Write-only tokens are valid attachments but cannot expose CPU pages.
    options.Scope = GrantTokenScopeWrite;
    g_currentContext = sender;
    assert(GrantTokenCreate(backing->ID, &options, &token) == OS_EOK);
    g_currentContext = receiver;
    assert(SHMAttachToken(&token, NULL, &view) == OS_EOK);
    assert(SHMMap(&view, 0, PAGE_SIZE, SHM_ACCESS_READ) == OS_EPERMISSIONS);
    assert(SHMMap(&view, 0, PAGE_SIZE, SHM_ACCESS_WRITE) == OS_EPERMISSIONS);
    assert(SHMDetach(&view) == OS_EOK);
    g_currentContext = sender;
    assert(GrantTokenRevoke(token.ControlHandleID) == OS_EOK);
    g_currentContext = receiver;
    __DrainJanitor();
}

#include "shm_clean_test.inc"
#include "shm_remap_cleanup_test.inc"

static void
__TestUnalignedClone(void)
{
    const vaddr_t source = 0x200000;
    const vaddr_t destination = 0x300000;
    const size_t offsets[] = {0, 0x80, 0xa80, PAGE_SIZE - 1};
    struct MSContext* context = __MSContextGet(&g_space);
    vaddr_t clone;
    size_t length;
    size_t i;

    // Interrupt resources and the boot ramdisk can start inside an ordinary
    // process page. The clone returns the address of the first source byte.
    // Use discontiguous pages so both physical addresses must be preserved.
    // The page after them stays uncommitted.
    __Page(source)->Physical = 0x500000;
    __Page(source)->Flags = MAPPING_COMMIT | MAPPING_PERSISTENT;
    __Page(source + PAGE_SIZE)->Physical = 0x700000;
    __Page(source + PAGE_SIZE)->Flags = MAPPING_COMMIT | MAPPING_PERSISTENT;
    for (i = 0; i < sizeof(offsets) / sizeof(offsets[0]); i++) {
        // This length ends exactly at the end of the second source page.
        length = 2 * PAGE_SIZE - offsets[i];
        clone = destination;
        assert(MemorySpaceCloneMapping(
            &g_space, &g_space, source + offsets[i], &clone, length,
            MAPPING_COMMIT | MAPPING_PERSISTENT,
            MAPPING_VIRTUAL_FIXED | MAPPING_PHYSICAL_FIXED
        ) == OS_EOK);
        assert(clone == destination + offsets[i]);
        assert(__Page(clone)->Physical == 0x500000);
        assert(__Page(destination + PAGE_SIZE)->Physical == 0x700000);
        assert(!(__Page(destination)->Flags & MAPPING_READONLY));
        assert(!(__Page(destination + PAGE_SIZE)->Flags & MAPPING_READONLY));
        assert(MemorySpaceUnmap(&g_space, clone, length) == OS_EOK);
        assert(__Page(destination)->Flags == 0);
        assert(__Page(destination + PAGE_SIZE)->Flags == 0);
    }

    // One page of bytes that starts inside the first page reaches into the
    // second page. The clone must map that second page too.
    clone = destination;
    assert(MemorySpaceCloneMapping(
        &g_space, &g_space, source + 0xa80, &clone, PAGE_SIZE,
        MAPPING_COMMIT | MAPPING_PERSISTENT,
        MAPPING_VIRTUAL_FIXED | MAPPING_PHYSICAL_FIXED
    ) == OS_EOK);
    assert(clone == destination + 0xa80);
    assert(__Page(destination)->Physical == 0x500000);
    assert(__Page(destination + PAGE_SIZE)->Physical == 0x700000);
    assert(MemorySpaceUnmap(&g_space, clone, PAGE_SIZE) == OS_EOK);
    assert(__Page(destination + PAGE_SIZE)->Flags == 0);

    // Two pages of bytes from inside the first page touch the uncommitted
    // third page, so the clone is refused before anything is mapped.
    clone = destination;
    assert(MemorySpaceCloneMapping(
        &g_space, &g_space, source + 0xa80, &clone, 2 * PAGE_SIZE,
        MAPPING_COMMIT | MAPPING_PERSISTENT,
        MAPPING_VIRTUAL_FIXED | MAPPING_PHYSICAL_FIXED
    ) == OS_ENOTSUPPORTED);
    assert(__Page(destination)->Flags == 0);
    assert(MemorySpaceCloneMapping(
        &g_space, &g_space, source, &clone, 0,
        MAPPING_COMMIT | MAPPING_PERSISTENT,
        MAPPING_VIRTUAL_FIXED | MAPPING_PHYSICAL_FIXED
    ) == OS_EINVALPARAMS);

    // A process clone, like the ramdisk mapping, is freed with the returned
    // address and length. That frees the tracked allocation as well.
    assert(MemorySpaceCloneMapping(
        &g_space, &g_space, source + 0x80, &clone, PAGE_SIZE,
        MAPPING_COMMIT | MAPPING_USERSPACE | MAPPING_READONLY,
        MAPPING_VIRTUAL_PROCESS
    ) == OS_EOK);
    assert(clone % PAGE_SIZE == 0x80);
    assert(__Page(clone)->Physical == 0x500000);
    assert(__Page(clone - 0x80 + PAGE_SIZE)->Physical == 0x700000);
    assert(MSAllocationLookup(context, clone) != NULL);
    assert(MemorySpaceUnmap(&g_space, clone, PAGE_SIZE) == OS_EOK);
    assert(MSAllocationLookup(context, clone) == NULL);
    assert(__Page(clone)->Flags == 0);
    assert(__Page(clone - 0x80 + PAGE_SIZE)->Flags == 0);

    assert(MemorySpaceUnmap(&g_space, source, 2 * PAGE_SIZE) == OS_EOK);
}

// Context IDs that MSCloneSourceRelease tried to acquire, in order.
static uuid_t g_contextAcquires[16];
static int    g_contextAcquireCount;

oserr_t
__TrackedAcquireGlobalHandle(
    _In_  uuid_t       handleId,
    _In_  HandleType_t handleType,
    _Out_ void**       resourceOut)
{
    if (handleType == HandleTypeMSContext) {
        assert(g_contextAcquireCount < 16);
        g_contextAcquires[g_contextAcquireCount++] = handleId;
    }
    return AcquireGlobalHandle(handleId, handleType, resourceOut);
}

// A context with its own memory space, as a process has.
static void
__CreateCloneContext(
    _Out_ MemorySpace_t* space)
{
    struct MSContext* context = kmalloc(sizeof(*context));

    assert(context != NULL);
    memset(context, 0, sizeof(*context));
    list_construct(&context->Allocations);
    context->Security.HandleTable = CreateHandleGrantsTable();
    assert(context->Security.HandleTable != NULL);
    context->Security.GlobalHandleID = CreateGlobalHandle(HandleTypeMSContext, __MSContextDelete, context);
    assert(context->Security.GlobalHandleID != UUID_INVALID);
    *space = (MemorySpace_t) {
        .Flags = MEMORY_SPACE_APPLICATION,
        .GroupGlobalHandleID = context->Security.GlobalHandleID
    };
}

// Drops the last reference of the context and runs its destructor.
static void
__DestroyCloneContext(
    _In_ MemorySpace_t* space)
{
    assert(ReleaseGlobalHandle(space->GroupGlobalHandleID) == OS_EOK);
    __DrainJanitor();
    assert(LookupGlobalHandle(space->GroupGlobalHandleID, HandleTypeMSContext) == NULL);
}

// Maps two committed, persistent pages as a tracked process allocation.
static vaddr_t
__MapCloneSource(
    _In_ MemorySpace_t* space,
    _In_ paddr_t        physical)
{
    paddr_t pages[2] = { physical, physical + PAGE_SIZE };
    vaddr_t address;

    assert(MemorySpaceMap(
        space,
        &(struct MemorySpaceMapOptions) {
            .Pages = pages,
            .Length = 2 * PAGE_SIZE,
            .Flags = MAPPING_USERSPACE | MAPPING_COMMIT | MAPPING_PERSISTENT,
            .PlacementFlags = MAPPING_PHYSICAL_FIXED | MAPPING_VIRTUAL_PROCESS
        },
        &address
    ) == OS_EOK);
    return address;
}

static int
__SourceReferences(
    _In_ MemorySpace_t* space,
    _In_ vaddr_t        address)
{
    struct MSAllocation* allocation = MSAllocationLookup(__MSContextGet(space), address);

    assert(allocation != NULL);
    return allocation->References;
}

static vaddr_t
__Clone(
    _In_ MemorySpace_t* source,
    _In_ MemorySpace_t* destination,
    _In_ vaddr_t        address,
    _In_ size_t         length)
{
    vaddr_t clone = 0;

    assert(MemorySpaceCloneMapping(
        source, destination, address, &clone, length,
        MAPPING_COMMIT | MAPPING_USERSPACE,
        MAPPING_VIRTUAL_PROCESS
    ) == OS_EOK);
    return clone;
}

// A clone holds one reference on its source allocation. It gives it back once:
// when the clone is freed completely, when the clone fails, or when the
// clone's context is destroyed. A source context that is gone is never
// touched again.
static void
__TestCloneLifetime(void)
{
    MemorySpace_t first;
    MemorySpace_t second;
    vaddr_t       source;
    vaddr_t       clone;
    vaddr_t       kept;
    paddr_t       physical;
    unsigned int  flags;
    size_t        before = g_liveAllocations;

    __CreateCloneContext(&first);
    __CreateCloneContext(&second);

    // Same context: the clone's complete free gives the reference back, and
    // then the source can be unmapped.
    source = __MapCloneSource(&first, 0x600000);
    clone = __Clone(&first, &first, source, 2 * PAGE_SIZE);
    assert(__SourceReferences(&first, source) == 2);
    assert(MemorySpaceUnmap(&first, source, 2 * PAGE_SIZE) == OS_ELINKS);
    assert(MemorySpaceUnmap(&first, clone, 2 * PAGE_SIZE) == OS_EOK);
    assert(__SourceReferences(&first, source) == 1);

    // A partial free of the clone keeps the reference. The complete free
    // drops it.
    clone = __Clone(&first, &first, source, 2 * PAGE_SIZE);
    assert(MemorySpaceUnmap(&first, clone, PAGE_SIZE) == OS_EINCOMPLETE);
    assert(__SourceReferences(&first, source) == 2);
    assert(MemorySpaceUnmap(&first, clone + PAGE_SIZE, PAGE_SIZE) == OS_EOK);
    assert(__SourceReferences(&first, source) == 1);

    // Every failure of a clone leaves the source with the references it had.
    // A second clone stays mapped through the failures, so a reference that
    // is given back twice shows as a missing one.
    kept = __Clone(&first, &first, source, 2 * PAGE_SIZE);
    assert(__SourceReferences(&first, source) == 2);

    // An uncommitted source page: refused before anything is allocated.
    physical = __Page(source + PAGE_SIZE)->Physical;
    __Page(source + PAGE_SIZE)->Physical = 0;
    clone = 0;
    assert(MemorySpaceCloneMapping(&first, &first, source, &clone, 2 * PAGE_SIZE,
                                   MAPPING_COMMIT | MAPPING_USERSPACE, MAPPING_VIRTUAL_PROCESS) == OS_ENOTSUPPORTED);
    __Page(source + PAGE_SIZE)->Physical = physical;
    assert(__SourceReferences(&first, source) == 2);

    // Source pages with two memory types.
    flags = __Page(source + PAGE_SIZE)->Flags;
    __Page(source + PAGE_SIZE)->Flags |= MAPPING_NOCACHE;
    assert(MemorySpaceCloneMapping(&first, &first, source, &clone, 2 * PAGE_SIZE,
                                   MAPPING_COMMIT | MAPPING_USERSPACE, MAPPING_VIRTUAL_PROCESS) == OS_ENOTSUPPORTED);
    __Page(source + PAGE_SIZE)->Flags = flags;
    assert(__SourceReferences(&first, source) == 2);

    // No virtual memory for the clone.
    assert(MemorySpaceCloneMapping(&first, &first, source, &clone, 2 * PAGE_SIZE,
                                   MAPPING_COMMIT | MAPPING_PERSISTENT, MAPPING_VIRTUAL_GLOBAL) == OS_EOOM);
    assert(__SourceReferences(&first, source) == 2);

    // The pages cannot be mapped after the clone's allocation recorded the
    // source. The reference comes back with the freed record, once.
    g_failMap = true;
    assert(MemorySpaceCloneMapping(&first, &first, source, &clone, 2 * PAGE_SIZE,
                                   MAPPING_COMMIT | MAPPING_USERSPACE, MAPPING_VIRTUAL_PROCESS) == OS_EOOM);
    g_failMap = false;
    assert(__SourceReferences(&first, source) == 2);
    assert(MemorySpaceUnmap(&first, kept, 2 * PAGE_SIZE) == OS_EOK);
    assert(__SourceReferences(&first, source) == 1);

    // Cross context, the clone's context goes first: its destruction gives
    // the reference back, and the source can be unmapped.
    clone = __Clone(&first, &second, source, 2 * PAGE_SIZE);
    assert(__SourceReferences(&first, source) == 2);
    __DestroyCloneContext(&second);
    assert(__SourceReferences(&first, source) == 1);
    assert(MemorySpaceUnmap(&first, source, 2 * PAGE_SIZE) == OS_EOK);

    // Cross context, the source's context goes first: the clone is unmapped
    // later without touching the freed context or allocation.
    __CreateCloneContext(&second);
    source = __MapCloneSource(&first, 0x610000);
    clone = __Clone(&first, &second, source, 2 * PAGE_SIZE);
    __DestroyCloneContext(&first);
    g_contextAcquireCount = 0;
    assert(MemorySpaceUnmap(&second, clone, 2 * PAGE_SIZE) == OS_EOK);
    assert(g_contextAcquireCount == 1 && g_contextAcquires[0] == first.GroupGlobalHandleID);

    // A context destroyed with a clone of its own allocation needs no release
    // and never tries to acquire itself.
    source = __MapCloneSource(&second, 0x620000);
    (void)__Clone(&second, &second, source, 2 * PAGE_SIZE);
    g_contextAcquireCount = 0;
    __DestroyCloneContext(&second);
    assert(g_contextAcquireCount == 0);
    assert(g_liveAllocations == before);
}

static void
__TestRestricted(
    _In_ bool exitWithMapping)
{
    struct MSContext* context;
    struct SHMBuffer* backing;
    MSContextSecurity_t receiver = { .GlobalHandleID = 999 };
    GrantTokenOptions_t options = {
        .ResourceType = GrantTokenResourceTypeSHM,
        .Scope = GrantTokenScopeRead,
        .Data.SHM.Offset = PAGE_SIZE,
        .Data.SHM.Length = 2 * PAGE_SIZE
    };
    GrantToken_t token;
    GrantToken_t derived;
    SHMHandle_t view;
    SHMHandle_t second;
    SHMHandle_t alias;
    SHMHandle_t original;
    SHMHandle_t sentinel;
    struct SHMReference resolved;
    vaddr_t clone = 0;
    unsigned int attributes;
    unsigned int changes;
    unsigned int count;
    paddr_t wrongPage = 0xdead000;
    size_t i;
    uuid_t backingID;
    uuid_t viewID;
    int sgCount;
    SHMSG_t segments[3];
    int failure;

    g_backingDeletes = 0;
    memset(g_pages, 0, sizeof(g_pages));
    assert(InitializeHandles() == OS_EOK);
    context = kmalloc(sizeof(*context));
    memset(context, 0, sizeof(*context));
    list_construct(&context->Allocations);
    context->Security.HandleTable = CreateHandleGrantsTable();
    context->Security.GlobalHandleID = CreateGlobalHandle(HandleTypeMSContext, __MSContextDelete, context);
    g_space.GroupGlobalHandleID = context->Security.GlobalHandleID;
    g_space.Flags = MEMORY_SPACE_APPLICATION;
    g_currentContext = &context->Security;
    receiver.HandleTable = CreateHandleGrantsTable();
    __TestUnalignedClone();
    __TestCloneLifetime();

    backing = kmalloc(sizeof(*backing) + 4 * sizeof(paddr_t));
    memset(backing, 0, sizeof(*backing) + 4 * sizeof(paddr_t));
    backing->Length = 4 * PAGE_SIZE;
    backing->PageCount = 4;
    backing->Owner = &g_space;
    for (i = 0; i < 4; i++) {
        backing->Pages[i] = 0x900000 + i * PAGE_SIZE;
    }
    backingID = CreateHandle(HandleTypeSHM, NULL, __DeleteBacking, backing);
    backing->ID = backingID;
    assert(GrantTokenCreate(backingID, &options, &token) == OS_EOK);

    g_currentContext = &receiver;
    assert(SHMAttach(backingID, &view) == OS_ENOENT);
    assert(SHMAttachToken(&token, NULL, &view) == OS_EOK);
    assert(view.ID != backingID && view.Buffer == NULL && view.Capacity == 2 * PAGE_SIZE);
    assert(SHMAttachToken(&token, NULL, &second) == OS_EOK && second.ID != view.ID);
    __TestSHMNotificationRouting(&context->Security, &receiver, backingID,
                                 view.ID, second.ID, &token);
    assert(SHMResolve(view.ID, &resolved) == OS_EOK);
    assert(resolved.Buffer == backing && resolved.Offset == PAGE_SIZE);
    assert(resolved.Scope == GrantTokenScopeRead);
    ReleaseGlobalHandle(resolved.GlobalHandleID);
    assert(SHMAttach(view.ID, &alias) == OS_EOK);
    assert(alias.ID == view.ID && alias.Capacity == view.Capacity);
    assert(SHMDetach(&alias) == OS_EOK);
    assert(SHMBuildSG(view.ID, &sgCount, NULL) == OS_EOK && sgCount == 1);
    assert(SHMBuildSG(view.ID, &sgCount, segments) == OS_EOK);
    assert(segments[0].Address == 0x901000 && segments[0].Length == 2 * PAGE_SIZE);
    // Clip partial boundary pages and split discontiguous physical pages.
    assert(SHMResolve(view.ID, &resolved) == OS_EOK);
    resolved.View->Offset += 17;
    resolved.View->Length -= 30;
    backing->Pages[2] = 0xa00000;
    assert(SHMBuildSG(view.ID, &sgCount, NULL) == OS_EOK && sgCount == 2);
    assert(SHMBuildSG(view.ID, &sgCount, segments) == OS_EOK);
    assert(segments[0].Address == 0x901011 && segments[0].Length == PAGE_SIZE - 17);
    assert(segments[1].Address == 0xa00000 && segments[1].Length == PAGE_SIZE - 13);
    segments[1].Address = 0xdead;
    sgCount = 1;
    assert(SHMBuildSG(view.ID, &sgCount, segments) == OS_EOK && segments[1].Address == 0xdead);
    backing->Pages[1] = 0;
    assert(SHMBuildSG(view.ID, &sgCount, segments) == OS_EOK && segments[0].Address == 0);
    backing->Pages[1] = 0x901000;
    backing->Pages[2] = 0x902000;
    resolved.View->Offset -= 17;
    resolved.View->Length += 30;
    ReleaseGlobalHandle(resolved.GlobalHandleID);

    memset(&sentinel, 0xa5, sizeof(sentinel));
    count = __LookupGlobalSafe(backingID)->References;
    for (failure = 0; failure < 2; failure++) {
        alias = sentinel;
        g_failAllocationAfter = failure;
        assert(SHMAttachToken(&token, NULL, &alias) == OS_EOOM);
        g_failAllocationAfter = -1;
        __DrainJanitor();
        assert(memcmp(&alias, &sentinel, sizeof(alias)) == 0);
        assert(__LookupGlobalSafe(backingID)->References == count);
    }
    count = g_handles.element_count;
    for (i = 0; i < sizeof(alias); i++) {
        g_copyOutLimit = i;
        assert(ScSHMAttachToken(&token, &alias) == OS_EINVALPARAMS);
        __DrainJanitor();
        assert(g_handles.element_count == count);
    }
    g_copyOutLimit = SIZE_MAX;
    g_failCopyIn = true;
    assert(ScSHMAttachToken(&token, &alias) == OS_EINVALPARAMS);
    g_failCopyIn = false;

    __TestSingleUseAttachment(view.ID);
    __TestDestinationAttachment(view.ID, &context->Security);
    __TestCleanMapping(backing);
    __TestSparseMapping(backing, &context->Security, &receiver);
    __TestMapCleanup(view.ID, second.ID);
    __TestRemapCleanup(view.ID, second.ID);
    for (i = 0; i < sizeof(alias); i++) {
        alias = view;
        g_copyOutLimit = i;
        assert(ScSHMMap(&alias, 0, PAGE_SIZE, SHM_ACCESS_READ) == OS_EINVALPARAMS);
        __DrainJanitor();
        assert(context->Allocations.head == NULL);
    }
    g_copyOutLimit = SIZE_MAX;

    original = view;
    changes = g_pageChanges;
    assert(SHMMap(&view, 0, PAGE_SIZE, SHM_ACCESS_READ | SHM_ACCESS_WRITE) == OS_EPERMISSIONS);
    assert(SHMMap(&view, 0, PAGE_SIZE, SHM_ACCESS_EXECUTE) == OS_EPERMISSIONS);
    assert(SHMMap(&view, 2 * PAGE_SIZE, 1, SHM_ACCESS_READ) == OS_EINVALPARAMS);
    assert(memcmp(&view, &original, sizeof(view)) == 0 && changes == g_pageChanges);
    // Allocation-record failures must release the reference added for mapping.
    count = __LookupGlobalSafe(view.ID)->References;
    for (failure = 0; failure < 2; failure++) {
        g_failAllocationAfter = failure;
        assert(SHMMap(&view, 0, PAGE_SIZE, SHM_ACCESS_READ) == OS_EOOM);
        g_failAllocationAfter = -1;
        assert(__LookupGlobalSafe(view.ID)->References == count);
        assert(memcmp(&view, &original, sizeof(view)) == 0);
        assert(context->Allocations.head == NULL);
    }
    g_failMap = true;
    assert(SHMMap(&view, 0, PAGE_SIZE, SHM_ACCESS_READ) == OS_EOOM);
    g_failMap = false;
    assert(context->Allocations.head == NULL);
    assert(SHMMap(&view, 100, 500, SHM_ACCESS_READ) == OS_EOK);
    assert((vaddr_t)view.Buffer % PAGE_SIZE == 100);
    assert(__Page((vaddr_t)view.Buffer)->Physical == backing->Pages[1]);
    changes = g_pageChanges;
    assert(MemorySpaceChangeProtection(&g_space, (vaddr_t)view.Buffer, 500, MAPPING_USERSPACE, &attributes) == OS_EPERMISSIONS);
    assert(MemorySpaceCloneMapping(&g_space, &g_space, (vaddr_t)view.Buffer, &clone, 500,
                                  MAPPING_USERSPACE, MAPPING_VIRTUAL_PROCESS) == OS_EPERMISSIONS);
    assert(changes == g_pageChanges);
    assert(MemorySpaceChangeProtection(&g_space, (vaddr_t)view.Buffer, 500,
                                      MAPPING_READONLY | MAPPING_USERSPACE, &attributes) == OS_EOK);
    assert(__Page((vaddr_t)view.Buffer)->Flags & MAPPING_PERSISTENT);
    assert(__Page((vaddr_t)view.Buffer)->Flags & MAPPING_COMMIT);
    assert(MemorySpaceCloneMapping(&g_space, &g_space, (vaddr_t)view.Buffer, &clone, 500,
                                  MAPPING_READONLY | MAPPING_USERSPACE, MAPPING_VIRTUAL_PROCESS) == OS_EOK);
    assert(__Page(clone)->Physical == backing->Pages[1]);
    assert(MemorySpaceChangeProtection(&g_space, clone, 500, MAPPING_USERSPACE, &attributes) == OS_EPERMISSIONS);
    assert(MemorySpaceCommit(&g_space, clone & ~(PAGE_SIZE - 1), &wrongPage, PAGE_SIZE, 0,
                            MAPPING_PHYSICAL_FIXED) == OS_EPERMISSIONS);
    assert(SHMCommit(view.ID, view.Buffer, view.Buffer, 100) == OS_EOK);

    options.Data.SHM.Offset = PAGE_SIZE;
    options.Data.SHM.Length = PAGE_SIZE;
    options.Scope = GrantTokenScopeRead | GrantTokenScopeWrite;
    assert(GrantTokenCreate(second.ID, &options, &derived) == OS_EPERMISSIONS);
    options.Scope = GrantTokenScopeRead;
    assert(GrantTokenCreate(second.ID, &options, &derived) == OS_EOK);
    assert(SHMAttachToken(&derived, NULL, &alias) == OS_EOK);
    assert(SHMResolve(alias.ID, &resolved) == OS_EOK);
    assert(resolved.Offset == 2 * PAGE_SIZE && resolved.Length == PAGE_SIZE);
    ReleaseGlobalHandle(resolved.GlobalHandleID);
    assert(GrantTokenRevoke(derived.ControlHandleID) == OS_EOK);
    assert(SHMDetach(&alias) == OS_EOK);

    g_currentContext = &context->Security;
    assert(GrantTokenRevoke(token.ControlHandleID) == OS_EOK);
    assert(DestroyHandle(backingID) == OS_EOK);
    g_currentContext = &receiver;
    assert(SHMAttachToken(&token, NULL, &alias) != OS_EOK);
    g_failUnmap = true;
    original = view;
    assert(SHMDetach(&view) == OS_EBUSY);
    assert(memcmp(&view, &original, sizeof(view)) == 0);
    g_failUnmap = false;
    viewID = view.ID;
    assert(DestroyHandle(viewID) == OS_EOK);
    assert(SHMDetach(&second) == OS_EOK);
    __DrainJanitor();
    assert(g_backingDeletes == 0);
    assert(MemorySpaceChangeProtection(&g_space, clone, 500, MAPPING_USERSPACE, &attributes) == OS_EPERMISSIONS);
    assert(MemorySpaceUnmap(&g_space, (vaddr_t)view.Buffer - 100, PAGE_SIZE) == OS_EOK);
    __DrainJanitor();
    assert(g_backingDeletes == 0);
    if (exitWithMapping) {
        // Architecture teardown removes the page table before context cleanup.
        memset(g_pages, 0, sizeof(g_pages));
        assert(g_backingDeletes == 0 && context->Allocations.head != NULL);
    } else {
        assert(MemorySpaceUnmap(&g_space, clone - 100, PAGE_SIZE) == OS_EOK);
        __DrainJanitor();
        assert(g_backingDeletes == 1 && context->Allocations.head == NULL);
    }
    DestroyHandleGrantsTable(receiver.HandleTable);
    g_currentContext = NULL;
    ReleaseGlobalHandle(g_space.GroupGlobalHandleID);
    __DrainJanitor();
    assert(g_backingDeletes == 1);
    assert(g_liveAllocations == 0 && g_lockCount == 0);
    hashtable_destroy(&g_handles);
    hashtable_destroy(&g_handlemappings);
}

static void
__TestSingleUseAttachment(
    _In_ uuid_t source)
{
    GrantTokenOptions_t options = {
        .ResourceType = GrantTokenResourceTypeSHM,
        .Scope = GrantTokenScopeRead,
        .Data.SHM.Length = PAGE_SIZE,
        .Flags = GrantTokenFlagsSingleUse
    };
    GrantToken_t token;
    SHMHandle_t  view;
    SHMHandle_t  output;
    int          failure;
    size_t       i;
    size_t       before = g_liveAllocations;
    int          references = __LookupGlobalSafe(source)->References;

    // A failed token copy happens before the import, so the token stays usable.
    assert(GrantTokenCreate(source, &options, &token) == OS_EOK);
    g_failCopyIn = true;
    assert(ScSHMAttachToken(&token, &output) == OS_EINVALPARAMS);
    g_failCopyIn = false;
    assert(ScSHMAttachToken(&token, &view) == OS_EOK);
    assert(ScSHMAttachToken(&token, &output) == OS_ECANCELLED);
    // Mapping is a later operation. Its failure leaves the valid attachment
    // intact and cannot make the consumed token available for a second import.
    assert(SHMMap(&view, 0, PAGE_SIZE, SHM_ACCESS_WRITE) == OS_EPERMISSIONS);
    assert(ScSHMAttachToken(&token, &output) == OS_ECANCELLED);
    assert(GrantTokenRevoke(token.ControlHandleID) == OS_EOK);
    assert(SHMDetach(&view) == OS_EOK);
    __DrainJanitor();
    assert(g_liveAllocations == before);
    assert(__LookupGlobalSafe(source)->References == references);

    // A failed view creation still uses up its fresh single-use token. The
    // source reference handed out by the import must be released.
    for (failure = 0; failure < 2; failure++) {
        assert(GrantTokenCreate(source, &options, &token) == OS_EOK);
        g_failAllocationAfter = failure;
        assert(ScSHMAttachToken(&token, &output) == OS_EOOM);
        g_failAllocationAfter = -1;
        assert(ScSHMAttachToken(&token, &output) == OS_ECANCELLED);
        assert(GrantTokenRevoke(token.ControlHandleID) == OS_EOK);
        __DrainJanitor();
        assert(g_liveAllocations == before);
        assert(__LookupGlobalSafe(source)->References == references);
    }

    // Each possible partial output copy consumes its fresh single-use token.
    // The failed syscall must still release the view and its backing reference.
    for (i = 0; i < sizeof(output); i++) {
        assert(GrantTokenCreate(source, &options, &token) == OS_EOK);
        g_copyOutLimit = i;
        assert(ScSHMAttachToken(&token, &output) == OS_EINVALPARAMS);
        g_copyOutLimit = SIZE_MAX;
        assert(ScSHMAttachToken(&token, &output) == OS_ECANCELLED);
        assert(GrantTokenRevoke(token.ControlHandleID) == OS_EOK);
        __DrainJanitor();
        assert(g_liveAllocations == before);
        assert(__LookupGlobalSafe(source)->References == references);
    }
}

static void
__TestDestinationAttachment(
    _In_ uuid_t               source,
    _In_ MSContextSecurity_t* destination)
{
    MSContextSecurity_t* manager = g_currentContext;
    MemorySpace_t       space = {
        .Flags = MEMORY_SPACE_APPLICATION,
        .GroupGlobalHandleID = destination->GlobalHandleID
    };
    GrantTokenOptions_t options = {
        .ResourceType = GrantTokenResourceTypeSHM,
        .Scope = GrantTokenScopeRead,
        .TargetType = GrantTokenTargetTypeSpecific,
        .TargetGlobalHandleID = destination->GlobalHandleID,
        .Data.SHM.Length = PAGE_SIZE,
        .Flags = GrantTokenFlagsSingleUse
    };
    GrantToken_t token;
    SHMHandle_t  attachment;
    uuid_t       memorySpace;
    uuid_t       installed;
    uuid_t       output;
    size_t       managerGrants;
    size_t       destinationGrants;
    size_t       before = g_liveAllocations;
    int          failure;

    memorySpace = CreateHandle(HandleTypeMemorySpace, NULL, NULL, &space);
    assert(memorySpace != UUID_INVALID);
    destinationGrants = destination->HandleTable->Table.element_count;
    g_copyOverride = __CopyRestrictedUser;
    assert(GrantTokenCreate(source, &options, &token) == OS_EOK);
    managerGrants = manager->HandleTable->Table.element_count;
    assert(ScHandleImport(&token, memorySpace, &output) == OS_EPERMISSIONS);
    g_allowDestinationImport = true;
    g_currentContext = destination;
    assert(ScHandleImport(&token, memorySpace, &output) == OS_ENOENT);
    g_currentContext = manager;

    // Recipient matching uses the destination, even though the manager cannot
    // import this token into its own group. No manager-side view is created.
    assert(ScHandleImport(&token, UUID_INVALID, &output) == OS_EPERMISSIONS);
    assert(ScHandleImport(&token, memorySpace, &installed) == OS_EOK);
    assert(ScHandleImport(&token, memorySpace, &output) == OS_ECANCELLED);
    assert(LookupHandle(installed, HandleTypeSHMView) == NULL);
    assert(manager->HandleTable->Table.element_count == managerGrants);
    assert(destination->HandleTable->Table.element_count == destinationGrants + 1);
    assert(GrantTokenRevoke(token.ControlHandleID) == OS_EOK);

    // Adoption adds the attachment reference before dropping the installed
    // reference. Mapping remains possible after the parent revokes its token.
    g_currentContext = destination;
    assert(SHMAttach(installed, &attachment) == OS_EOK);
    assert(DestroyHandle(installed) == OS_EINCOMPLETE);
    assert(SHMMap(&attachment, 0, PAGE_SIZE, SHM_ACCESS_WRITE) == OS_EPERMISSIONS);
    assert(SHMMap(&attachment, 0, PAGE_SIZE, SHM_ACCESS_READ) == OS_EOK);
    assert(SHMDetach(&attachment) == OS_EOK);
    g_currentContext = manager;
    __DrainJanitor();

    // Both allocation failure and a partial output copy consume the token and
    // leave neither group with a new grant.
    for (failure = 0; failure < 3; failure++) {
        assert(GrantTokenCreate(source, &options, &token) == OS_EOK);
        managerGrants = manager->HandleTable->Table.element_count;
        if (failure < 2) {
            g_failAllocationAfter = failure;
            assert(ScHandleImport(&token, memorySpace, &output) == OS_EOOM);
            g_failAllocationAfter = -1;
        } else {
            g_copyOutLimit = sizeof(output) - 1;
            assert(ScHandleImport(&token, memorySpace, &output) == OS_EINVALPARAMS);
            g_copyOutLimit = SIZE_MAX;
        }
        assert(ScHandleImport(&token, memorySpace, &output) == OS_ECANCELLED);
        assert(manager->HandleTable->Table.element_count == managerGrants);
        assert(destination->HandleTable->Table.element_count == destinationGrants);
        assert(GrantTokenRevoke(token.ControlHandleID) == OS_EOK);
        __DrainJanitor();
    }
    assert(DestroyHandle(memorySpace) == OS_EOK);
    __DrainJanitor();
    g_copyOverride = NULL;
    g_allowDestinationImport = false;
    assert(g_liveAllocations == before);
}

static void
__TestMemoryProtectSyscall(void)
{
    vaddr_t      address = VM_BASE + 0x00F00000;
    unsigned int previous = 0;
    unsigned int changes;

    // A committed, uncached and persistent user page, as a driver mapping has.
    __Page(address)->Flags = MAPPING_USERSPACE | MAPPING_COMMIT | MAPPING_NOCACHE | MAPPING_PERSISTENT;
    __Page(address + PAGE_SIZE)->Flags = MAPPING_USERSPACE;

    // Callers pass MEMORY_* flags. Without MEMORY_WRITE the pages become
    // read-only, and only the protection attributes change on each page.
    assert(ScMemoryProtect((void*)address, 2 * PAGE_SIZE, MEMORY_READ | MEMORY_EXECUTABLE, &previous) == OS_EOK);
    assert(previous == (MEMORY_READ | MEMORY_WRITE | MEMORY_COMMIT | MEMORY_UNCHACHEABLE));
    assert(__Page(address)->Flags == (MAPPING_USERSPACE | MAPPING_COMMIT | MAPPING_NOCACHE |
                                      MAPPING_PERSISTENT | MAPPING_READONLY | MAPPING_EXECUTABLE));
    assert(__Page(address + PAGE_SIZE)->Flags == (MAPPING_USERSPACE | MAPPING_READONLY | MAPPING_EXECUTABLE));

    // Flags that are not about access are ignored. They cannot commit a
    // reservation or change the cache policy.
    assert(ScMemoryProtect((void*)address, 2 * PAGE_SIZE,
                           MEMORY_READ | MEMORY_WRITE | MEMORY_COMMIT | MEMORY_UNCHACHEABLE, NULL) == OS_EOK);
    assert(__Page(address)->Flags == (MAPPING_USERSPACE | MAPPING_COMMIT | MAPPING_NOCACHE | MAPPING_PERSISTENT));
    assert(__Page(address + PAGE_SIZE)->Flags == MAPPING_USERSPACE);

    // Kernel addresses are rejected before any page is looked at.
    changes = g_pageChanges;
    assert(ScMemoryProtect((void*)0x1000, PAGE_SIZE, MEMORY_READ | MEMORY_WRITE, &previous) == OS_EINVALPARAMS);
    assert(ScMemoryProtect((void*)(UINTPTR_MAX - 10), PAGE_SIZE, MEMORY_READ, &previous) == OS_EINVALPARAMS);

    // A kernel page inside the user range is rejected as well.
    __Page(address + PAGE_SIZE)->Flags = MAPPING_COMMIT;
    assert(ScMemoryProtect((void*)address, 2 * PAGE_SIZE, MEMORY_READ, &previous) == OS_EINVALPARAMS);
    assert(__Page(address)->Flags == (MAPPING_USERSPACE | MAPPING_COMMIT | MAPPING_NOCACHE | MAPPING_PERSISTENT));
    assert(changes == g_pageChanges);

    // A previous-flags pointer that cannot be written is reported.
    __Page(address + PAGE_SIZE)->Flags = MAPPING_USERSPACE;
    g_copyOutLimit = 0;
    assert(ScMemoryProtect((void*)address, PAGE_SIZE, MEMORY_READ | MEMORY_WRITE, &previous) == OS_EINVALPARAMS);
    g_copyOutLimit = SIZE_MAX;

    __Page(address)->Address = 0;
    __Page(address + PAGE_SIZE)->Address = 0;
}

int
main(void)
{
    setbuf(stdout, NULL);
    g_machine.MemoryGranularity = PAGE_SIZE;
    __GrantBaseline();
    assert(HandleSetsInitialize() == OS_EOK);
    __TestMemoryProtectSyscall();
    __TestRestricted(false);
    __TestRestricted(true);
    assert(g_handleSets.element_count == 0);
    hashtable_destroy(&g_handleSets);
    puts("Restricted SHM: clean pages, grants, ranges, aliases, protection, clones, copy faults, mapping lifetime and protect syscall passed");
    return 0;
}
