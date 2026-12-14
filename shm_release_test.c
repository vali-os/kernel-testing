// Exercise the real local registry and SHM destructor, including callbacks
// that grow the registry while the final owner is reserved for release.
#include "../librt/libos/handles.c"
#include <stdlib.h>
static void __TestShmFree(void* memory);
static void* __TestShmMalloc(size_t size);
#define free __TestShmFree
#define malloc __TestShmMalloc
#include "../librt/libos/shm.c"
#undef free
#undef malloc
#include "../librt/libds/hashtable.c"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

const OSHandleOps_t g_osFileOps = { 0 };
const OSHandleOps_t g_eventOps = { 0 };
const OSHandleOps_t g_hqueueOps = { 0 };
const OSHandleOps_t g_socketOps = { 0 };
static int g_locked;
static int g_detaches;
static int g_drops;
static int g_warnings;
static int g_failDetach;
static int g_reenter;
static OSHandle_t* g_owner;
static OSHandle_t g_extra[128];
static bool g_failShmMalloc;
static bool g_failTokenAttach;

static void*
__TestShmMalloc(
    _In_ size_t size)
{
    return g_failShmMalloc ? NULL : malloc(size);
}

static void
__TestShmFree(
    _In_ void* memory)
{
    struct __LocalHandle key = { .OSHandle = {
        .ID = 42, .Type = OSHANDLE_SHM, .Payload = memory
    } };

    CHECK(!g_locked);
    // The payload address cannot become reusable while its old key remains.
    CHECK(hashtable_get(&g_osHandles, &key) == NULL);
    free(memory);
}

int*
__errno(
    void)
{
    static int error;
    return &error;
}

void*
dsalloc(
    size_t length)
{
    return malloc(length);
}

void
dsfree(
    void* memory)
{
    free(memory);
}

void
spinlock_init(
    spinlock_t* lock)
{
    (void)lock;
}

void
spinlock_acquire(
    spinlock_t* lock)
{
    (void)lock;
    CHECK(!g_locked);
    g_locked = 1;
}

void
spinlock_release(
    spinlock_t* lock)
{
    (void)lock;
    CHECK(g_locked);
    g_locked = 0;
}

// The numbers of the system calls this fixture answers, taken from the
// generated wrappers in <internal/_syscalls.h>, so the dispatch follows
// syscalls.table. While the constants are defined, syscallN gives only its
// number.
#define syscall1(number, ...) (number)
#define syscall2(number, ...) (number)
#define syscall3(number, ...) (number)
enum __TestSyscall {
    __SC_SHM_ATTACH_TOKEN = Syscall_SHMAttachToken(0, 0),
    __SC_SHM_ATTACH       = Syscall_SHMAttach(0, 0),
    __SC_DEBUG            = Syscall_Debug(0, 0, 0),
    __SC_HANDLE_DESTROY   = Syscall_HandleDestroy(0),
    __SC_SHM_DETACH       = Syscall_SHMDetach(0)
};
#undef syscall1
#undef syscall2
#undef syscall3

SCTYPE
_syscall(
    SCTYPE function,
    SCTYPE arg0,
    SCTYPE arg1,
    SCTYPE arg2,
    SCTYPE arg3,
    SCTYPE arg4)
{
    SHMHandle_t* payload = (void*)(uintptr_t)arg0;
    OSHandle_t found;
    unsigned int i;

    (void)arg1;
    (void)arg2;
    (void)arg3;
    (void)arg4;
    CHECK(!g_locked);
    if (function == __SC_SHM_ATTACH_TOKEN) {
        if (g_failTokenAttach) {
            return OS_EPERMISSIONS;
        }
        *(SHMHandle_t*)(uintptr_t)arg1 = (SHMHandle_t) { .ID = 42, .Capacity = 4096 };
        return OS_EOK;
    }
    if (function == __SC_SHM_ATTACH) {
        CHECK(arg0 == 42);
        ((SHMHandle_t*)(uintptr_t)arg1)->ID = 42;
        return OS_EOK;
    }
    if (function == __SC_DEBUG) {
        g_warnings++;
        return OS_EOK;
    }
    if (function == __SC_HANDLE_DESTROY) {
        g_drops++;
        return OS_EINCOMPLETE;
    }
    CHECK(function == __SC_SHM_DETACH);
    g_detaches++;
    if (g_reenter) {
        g_reenter = 0;
        CHECK(SHMRelease(g_owner) == OS_EBUSY);
        CHECK(OSHandlesAcquire(g_owner) == OS_EBUSY);
        CHECK(OSHandlesFind(g_owner->ID, &found) == OS_EBUSY);
        for (i = 0; i < 128; i++) {
            CHECK(OSHandleWrap(100 + i, OSHANDLE_NULL, NULL, false, &g_extra[i]) == OS_EOK);
        }
    }
    // Simulate successful unmap followed by a failed reference drop. The real
    // kernel stages are covered separately by shm_memory_ownership_test.
    if (g_failDetach) {
        CHECK(payload->Buffer != NULL);
        payload->Buffer = NULL;
        g_failDetach = 0;
        return OS_EUNKNOWN;
    }
    CHECK(payload->Buffer == NULL);
    payload->ID = UUID_INVALID;
    return OS_EOK;
}

static void
__MakeOwner(
    OSHandle_t* owner)
{
    CHECK(SHMAttach(42, owner) == OS_EOK);
}

int
main(
    void)
{
    SHM_t configuration = { .Size = 4096 };
    OSHandle_t owner;
    OSHandle_t alias;
    OSHandle_t found;
    void* payload;
    GrantToken_t token = { 0 };
    unsigned int i;
    int calls;

    // Creation must reject unknown kinds without a syscall or output change.
    // Kind 0x300 was the retired device kind and is now SHM_ASYNC, so the
    // unknown kinds start right after it.
    memset(&owner, 0xa5, sizeof(owner));
    memcpy(&found, &owner, sizeof(found));
    for (configuration.Flags = SHM_ASYNC + 0x100U; configuration.Flags <= SHM_KIND_MASK;
         configuration.Flags += 0x100U) {
        CHECK(SHMCreate(&configuration, &owner) == OS_ENOTSUPPORTED);
        CHECK(memcmp(&owner, &found, sizeof(owner)) == 0);
    }
    OSHandlesInitialize();
    __MakeOwner(&owner);
    alias = owner;
    CHECK(OSHandlesAcquire(&alias) == OS_EOK);
    CHECK(SHMRelease(&alias) == OS_EOK && alias.ID == UUID_INVALID && alias.Payload == NULL);
    CHECK(g_detaches == 0);
    CHECK(OSHandlesFind(owner.ID, &found) == OS_EOK && found.Payload == owner.Payload);
    CHECK(SHMRelease(&owner) == OS_EOK && owner.ID == UUID_INVALID && owner.Payload == NULL);
    CHECK(g_detaches == 1 && SHMRelease(&owner) == OS_EOK && g_detaches == 1);

    __MakeOwner(&owner);
    payload = owner.Payload;
    ((SHMHandle_t*)payload)->Buffer = (void*)0x1000;
    g_owner = &owner;
    g_failDetach = 1;
    g_reenter = 1;
    CHECK(SHMRelease(&owner) == OS_EUNKNOWN);
    CHECK(owner.ID == 42 && owner.Payload == payload);
    CHECK(((SHMHandle_t*)payload)->Buffer == NULL);
    CHECK(OSHandlesAcquire(&owner) == OS_EBUSY);
    CHECK(OSHandlesFind(owner.ID, &found) == OS_EBUSY);
    CHECK(SHMRelease(&owner) == OS_EOK && owner.Payload == NULL);
    CHECK(g_detaches == 3 && OSHandlesFind(42, &found) == OS_ENOENT);
    for (i = 0; i < 128; i++) {
        CHECK(OSHandleRelease(&g_extra[i]) == OS_EOK);
    }

    __MakeOwner(&owner);
    ((SHMHandle_t*)owner.Payload)->Buffer = (void*)0x1000;
    g_failDetach = 1;
    OSHandleDestroy(&owner);
    CHECK(owner.ID == 42 && owner.Payload != NULL && g_warnings == 1);
    CHECK(SHMRelease(&owner) == OS_EOK);
    CHECK(OSHandleWrap(43, OSHANDLE_NULL, NULL, true, &owner) == OS_EOK);
    calls = g_detaches;
    CHECK(SHMRelease(&owner) == OS_EINVALPARAMS && g_detaches == calls);
    CHECK(OSHandleRelease(&owner) == OS_EOK && owner.ID == UUID_INVALID && g_drops == 1);
    CHECK(SHMRelease(NULL) == OS_EOK && g_osHandles.element_count == 0);

    // Adoption replaces the installed startup grant with the reference taken
    // by SHMAttach. Local aliases share that attachment without more syscalls.
    calls = g_drops;
    CHECK(SHMAdopt(42, &owner) == OS_EOK && g_drops == calls + 1);
    alias = owner;
    CHECK(OSHandlesAcquire(&alias) == OS_EOK);
    CHECK(SHMRelease(&owner) == OS_EOK && alias.Payload != NULL);
    CHECK(SHMRelease(&alias) == OS_EOK && g_osHandles.element_count == 0);

    // Independent attachments to the same storage must keep separate views
    // and references. Only explicit local aliases share their attachment.
    __MakeOwner(&owner);
    __MakeOwner(&found);
    CHECK(owner.Payload != found.Payload);
    alias = owner;
    CHECK(OSHandlesAcquire(&alias) == OS_EOK);
    CHECK(OSHandlesFind(42, &g_extra[0]) == OS_EEXISTS);
    calls = g_detaches;
    CHECK(SHMRelease(&alias) == OS_EOK && g_detaches == calls);
    ((SHMHandle_t*)owner.Payload)->Buffer = (void*)0x1000;
    g_failDetach = 1;
    CHECK(SHMRelease(&owner) == OS_EUNKNOWN);
    CHECK(OSHandlesAcquire(&owner) == OS_EBUSY);
    alias = found;
    CHECK(OSHandlesAcquire(&alias) == OS_EOK);
    CHECK(SHMRelease(&found) == OS_EOK && alias.ID == 42);
    CHECK(SHMRelease(&owner) == OS_EOK);
    CHECK(OSHandlesFind(42, &found) == OS_EOK && found.Payload == alias.Payload);
    CHECK(SHMRelease(&alias) == OS_EOK && g_detaches == calls + 3);
    CHECK(g_osHandles.element_count == 0);

    memset(&owner, 0xa5, sizeof(owner));
    found = owner;
    CHECK(SHMAttachToken(NULL, &owner) == OS_EINVALPARAMS);
    g_failShmMalloc = true;
    CHECK(SHMAttachToken(&token, &owner) == OS_EOOM);
    g_failShmMalloc = false;
    CHECK(memcmp(&owner, &found, sizeof(owner)) == 0);
    g_failTokenAttach = true;
    CHECK(SHMAttachToken(&token, &owner) == OS_EPERMISSIONS);
    g_failTokenAttach = false;
    CHECK(memcmp(&owner, &found, sizeof(owner)) == 0);
    CHECK(SHMAttachToken(&token, &owner) == OS_EOK);
    CHECK(SHMBuffer(&owner) == NULL && SHMBufferCapacity(&owner) == 4096);
    CHECK(SHMRelease(&owner) == OS_EOK);
    CHECK(g_osHandles.element_count == 0);
    hashtable_destroy(&g_osHandles);
    puts("SHM release: aliases, retry, partial cleanup, reentrancy, registry growth and syscall budgets passed");
    return 0;
}
