/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Host model of the kernel boundary below the real libos SHM, access session
 * and grant wrappers. It models storage, attachments, grant tokens and CPU
 * access sessions as the kernel sources describe them:
 * - Storage is a Linux memfd. Each attachment maps it on its own, so a token
 *   attachment gets its own address, and a read-only mapping is read-only.
 * - Handles live in the grant table of one security group. Another group
 *   cannot use them, just as a kernel lookup in its grant table fails.
 * - A token is bound to one group, carries a scope and can be revoked. The
 *   token part lives in shm_host_tokens.c.
 * - Handles of the session handle service live in their own model
 *   (handle_host.h). The grant calls and OSHandleRelease go to the model that
 *   made the object.
 * - CPU sessions on the same storage exclude each other: readers together,
 *   a writer alone. Sessions of the service and of a client count the same.
 *   Device uses of the host DMA model (dma_host.c) take part in the same
 *   rule, for the whole storage.
 * It does not model page tables, caches, waiting begins or a second
 * process. See README.md for the full list.
 */
#define _GNU_SOURCE
#include "shm_host_private.h"
#include "handle_host_os.h"
#include <os/handle.h>
#include <os/memory.h>
#include <internal/_syscalls.h>
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

// The numbers of the system calls this fixture answers, taken from the
// generated wrappers in <internal/_syscalls.h>, so the dispatch follows
// syscalls.table. While the constants are defined, syscallN gives only its
// number.
#define syscall1(number, ...) (number)
#define syscall2(number, ...) (number)
#define syscall3(number, ...) (number)
#define syscall4(number, ...) (number)
enum __TestSyscall {
    __SC_SHM_CREATE         = Syscall_SHMCreate(0, 0),
    __SC_SHM_ATTACH_TOKEN   = Syscall_SHMAttachToken(0, 0),
    __SC_SHM_MAP            = Syscall_SHMMap(0, 0, 0, 0),
    __SC_SHM_DETACH         = Syscall_SHMDetach(0),
    __SC_GRANT_TOKEN_CREATE = Syscall_GrantTokenCreate(0, 0, 0),
    __SC_GRANT_TOKEN_REVOKE = Syscall_GrantTokenRevoke(0),
    __SC_SHM_ACCESS_CREATE  = Syscall_ShmAccessCreate(0, 0, 0, 0),
    __SC_SHM_ACCESS_BEGIN   = Syscall_ShmAccessBegin(0, 0, 0),
    __SC_SHM_ACCESS_END     = Syscall_ShmAccessEnd(0, 0, 0),
    __SC_RESOURCE_RELEASE   = Syscall_ResourceRelease(0)
};
#undef syscall1
#undef syscall2
#undef syscall3
#undef syscall4

enum __HostAccessState {
    __HostAccessIdle,
    __HostAccessReading,
    __HostAccessWriting
};

/**
 * One CPU access session. It stays tied to its attachment until Close.
 * First, Length: Session range in storage coordinates.
 */
struct __HostAccess {
    uuid_t                            ID;
    uuid_t                            Group;
    struct GraphicsShmHostAttachment* Attachment;
    size_t                            First;
    size_t                            Length;
    enum __HostAccessState            State;
};

static struct GraphicsShmHostStorage    g_storage[SHM_HOST_CAPACITY];
static struct GraphicsShmHostAttachment g_attachments[SHM_HOST_CAPACITY];
static struct __HostAccess              g_accesses[SHM_HOST_CAPACITY];
static uuid_t                           g_nextID = 1;
struct GraphicsShmHostState             g_graphicsShmHost = { .CurrentGroup = GRAPHICS_SHM_HOST_SERVICE_GROUP };
extern const OSHandleOps_t              g_shmOps;

/**
 * @brief The page size of the platform. libos asks the kernel for it. This
 *        model uses the page size of the Linux host, as memfd mappings need it.
 */
size_t
MemoryPageSize(void)
{
    return (size_t)sysconf(_SC_PAGESIZE);
}

uuid_t
GraphicsShmHostNextID(void)
{
    return g_nextID++;
}

bool
GraphicsShmHostRangeInside(
    _In_    size_t limit,
    _In_    size_t offset,
    _In_    size_t length)
{
    return length != 0 && offset <= limit && length <= limit - offset;
}

static struct GraphicsShmHostStorage*
__NewStorage(
    _In_    size_t       capacity,
    _In_    unsigned int flags)
{
    struct GraphicsShmHostStorage* storage;
    uint32_t                       i;

    for (i = 0; i < SHM_HOST_CAPACITY; i++) {
        storage = &g_storage[i];
        if (storage->References != 0) {
            continue;
        }
        // A new memfd reads as zero, like SHM_CLEAN storage.
        storage->Descriptor = memfd_create("graphics-shm-host", MFD_CLOEXEC);
        assert(storage->Descriptor >= 0);
        assert(ftruncate(storage->Descriptor, (off_t)capacity) == 0);
        storage->Capacity = capacity;
        storage->Flags = flags;
        storage->References = 1;
        g_graphicsShmHost.LiveStorage++;
        return storage;
    }
    assert(0 && "the SHM model is out of storage entries");
    return NULL;
}

void
GraphicsShmHostDropStorage(
    _InOut_ struct GraphicsShmHostStorage* storage)
{
    assert(storage->References != 0);
    storage->References--;
    if (storage->References == 0) {
        assert(close(storage->Descriptor) == 0);
        memset(storage, 0, sizeof(*storage));
        g_graphicsShmHost.LiveStorage--;
    }
}

void*
GraphicsShmHostMapStorage(
    _In_    struct GraphicsShmHostStorage* storage,
    _In_    size_t                         offset,
    _In_    size_t                         length,
    _In_    bool                           writable)
{
    int   protection = PROT_READ | (writable ? PROT_WRITE : 0);
    void* mapping;

    mapping = mmap(NULL, length, protection, MAP_SHARED, storage->Descriptor, (off_t)offset);
    assert(mapping != MAP_FAILED);
    return mapping;
}

void
GraphicsShmHostUnmap(
    _InOut_ struct GraphicsShmHostAttachment* attachment)
{
    if (attachment->Mapping != NULL) {
        assert(munmap(attachment->Mapping, attachment->MappedLength) == 0);
        attachment->Mapping = NULL;
        attachment->MappedLength = 0;
    }
}

struct GraphicsShmHostAttachment*
GraphicsShmHostNewAttachment(
    _In_    enum GraphicsShmHostAttachmentKind kind,
    _In_    struct GraphicsShmHostStorage*     storage)
{
    struct GraphicsShmHostAttachment* attachment;
    uint32_t                          i;

    for (i = 0; i < SHM_HOST_CAPACITY; i++) {
        attachment = &g_attachments[i];
        if (attachment->Kind != GraphicsShmHostAttachmentFree) {
            continue;
        }
        memset(attachment, 0, sizeof(*attachment));
        attachment->ID = GraphicsShmHostNextID();
        attachment->Kind = kind;
        attachment->Group = g_graphicsShmHost.CurrentGroup;
        attachment->Storage = storage;
        return attachment;
    }
    assert(0 && "the SHM model is out of attachment entries");
    return NULL;
}

oserr_t
GraphicsShmHostFindAttachment(
    _In_    uuid_t                             id,
    _Out_   struct GraphicsShmHostAttachment** attachmentOut)
{
    uint32_t i;

    for (i = 0; i < SHM_HOST_CAPACITY; i++) {
        if (g_attachments[i].Kind == GraphicsShmHostAttachmentFree || g_attachments[i].ID != id) {
            continue;
        }
        if (g_attachments[i].Group != g_graphicsShmHost.CurrentGroup) {
            return OS_ENOENT;
        }
        *attachmentOut = &g_attachments[i];
        return OS_EOK;
    }
    assert(0 && "invalid SHM attachment");
    return OS_ENOENT;
}

/**
 * @brief Find an access session of the current group.
 * @return OS_EOK, or OS_ENOENT for a session of another group.
 */
static oserr_t
__FindAccess(
    _In_    uuid_t                id,
    _Out_   struct __HostAccess** accessOut)
{
    uint32_t i;

    for (i = 0; i < SHM_HOST_CAPACITY; i++) {
        if (g_accesses[i].ID != id) {
            continue;
        }
        if (g_accesses[i].Group != g_graphicsShmHost.CurrentGroup) {
            return OS_ENOENT;
        }
        *accessOut = &g_accesses[i];
        return OS_EOK;
    }
    assert(0 && "invalid SHM access session");
    return OS_ENOENT;
}

void
GraphicsShmHostCreate(
    _In_    size_t                       size,
    _In_    enum GraphicsShmHostCpuCache cpuCache,
    _In_    const void*                  creator,
    _Out_   SHMHandle_t*                 result)
{
    struct GraphicsShmHostStorage*    storage;
    struct GraphicsShmHostAttachment* attachment;

    storage = __NewStorage(size, SHM_COMMIT | SHM_CLEAN);
    storage->CpuCache = cpuCache;
    storage->Creator = creator;
    attachment = GraphicsShmHostNewAttachment(GraphicsShmHostAttachmentCreator, storage);
    attachment->Length = size;
    attachment->Scope = GrantTokenScopeRead | GrantTokenScopeWrite;
    attachment->Mapping = GraphicsShmHostMapStorage(storage, 0, size, true);
    attachment->MappedLength = size;
    *result = (SHMHandle_t) {
        .ID = attachment->ID, .Capacity = size,
        .Buffer = attachment->Mapping, .Length = size
    };
    g_graphicsShmHost.LiveBuffers++;
}

static oserr_t
__Create(
    _In_    const SHM_t* parameters,
    _Out_   SHMHandle_t* result)
{
    size_t pageSize = MemoryPageSize();

    g_graphicsShmHost.CreateCalls++;
    // The adapter must create storage that only a token can share: not private
    // and without a global name. It asks for whole pages itself.
    assert(parameters->Flags == (SHM_COMMIT | SHM_CLEAN));
    assert(parameters->Key == NULL);
    assert(parameters->Access == (SHM_ACCESS_READ | SHM_ACCESS_WRITE));
    assert(parameters->Size != 0 && parameters->Size % pageSize == 0);
    if (g_graphicsShmHost.FailCreate) {
        return OS_EOOM;
    }
    GraphicsShmHostCreate(parameters->Size, GraphicsShmHostCpuCacheCached, NULL, result);
    return OS_EOK;
}

struct GraphicsShmHostStorage*
GraphicsShmHostStorageAt(
    _In_    const void* address)
{
    const uint8_t* byte = address;
    uint32_t       i;

    for (i = 0; i < SHM_HOST_CAPACITY; i++) {
        const struct GraphicsShmHostAttachment* attachment = &g_attachments[i];
        const uint8_t*                          start = attachment->Mapping;

        if (attachment->Kind == GraphicsShmHostAttachmentFree || start == NULL) {
            continue;
        }
        if (byte >= start && byte < start + attachment->MappedLength) {
            return attachment->Storage;
        }
    }
    return NULL;
}

/** True when this attachment still has an open access session. */
static bool
__HasSessions(
    _In_    const struct GraphicsShmHostAttachment* attachment)
{
    uint32_t i;

    for (i = 0; i < SHM_HOST_CAPACITY; i++) {
        if (g_accesses[i].ID != 0 && g_accesses[i].Attachment == attachment) {
            return true;
        }
    }
    return false;
}

static oserr_t
__Release(
    _InOut_ SHMHandle_t* handle)
{
    struct GraphicsShmHostAttachment* attachment;
    oserr_t                           status;

    g_graphicsShmHost.ReleaseCalls++;
    status = GraphicsShmHostFindAttachment(handle->ID, &attachment);
    if (status != OS_EOK) {
        return status;
    }
    // The kernel would keep storage alive for an open session. Every user in
    // these tests closes its sessions first, so the model requires it.
    assert(!__HasSessions(attachment));
    GraphicsShmHostUnmap(attachment);
    handle->Buffer = NULL;
    handle->Length = 0;
    if (attachment->Kind == GraphicsShmHostAttachmentCreator) {
        if (attachment->Storage->DeviceMappings != 0) {
            g_graphicsShmHost.ReleasesWhileMapped++;
        }
        // Model an unmap succeeding before detach fails. Only a retry with the
        // same payload is valid after this. Its mapping is gone.
        attachment->Unmapped = true;
        if (g_graphicsShmHost.FailReleaseAfterUnmap) {
            return OS_EUNKNOWN;
        }
        g_graphicsShmHost.LiveBuffers--;
    } else {
        g_graphicsShmHost.LiveTokenAttachments--;
    }
    GraphicsShmHostDropStorage(attachment->Storage);
    memset(attachment, 0, sizeof(*attachment));
    return OS_EOK;
}

static oserr_t
__Open(
    _In_    uuid_t  bufferID,
    _In_    size_t  offset,
    _In_    size_t  length,
    _Out_   uuid_t* result)
{
    struct GraphicsShmHostAttachment* attachment;
    uint32_t                          i;
    oserr_t                           status;

    g_graphicsShmHost.OpenCalls++;
    status = GraphicsShmHostFindAttachment(bufferID, &attachment);
    if (status != OS_EOK) {
        return status;
    }
    assert(!attachment->Unmapped);
    if (!GraphicsShmHostRangeInside(attachment->Length, offset, length)) {
        return OS_EINVALPARAMS;
    }
    if (g_graphicsShmHost.FailOpen) {
        return OS_EOOM;
    }
    for (i = 0; i < SHM_HOST_CAPACITY; i++) {
        if (g_accesses[i].ID == 0) {
            g_accesses[i] = (struct __HostAccess) {
                .ID = GraphicsShmHostNextID(),
                .Group = g_graphicsShmHost.CurrentGroup,
                .Attachment = attachment,
                .First = attachment->Offset + offset,
                .Length = length,
                .State = __HostAccessIdle
            };
            *result = g_accesses[i].ID;
            g_graphicsShmHost.LiveSessions++;
            return OS_EOK;
        }
    }
    return OS_EOOM;
}

/** True when two active sessions on the same storage may not run together. */
static bool
__Conflicts(
    _In_    const struct __HostAccess* access,
    _In_    const struct __HostAccess* other,
    _In_    bool                       write)
{
    if (other == access || other->ID == 0 || other->State == __HostAccessIdle) {
        return false;
    }
    if (other->Attachment->Storage != access->Attachment->Storage) {
        return false;
    }
    // Both ranges are nonempty, so they overlap when each starts before the
    // other one ends. The kernel rounds ranges out to cache lines, which these
    // whole-buffer sessions already cover.
    if (other->First >= access->First + access->Length ||
        access->First >= other->First + other->Length) {
        return false;
    }
    return write || other->State == __HostAccessWriting;
}

static oserr_t
__Begin(
    _In_    uuid_t                                 id,
    _In_    const struct SHMAccessBeginParameters* parameters)
{
    struct __HostAccess* access;
    unsigned int         scope;
    uint32_t             i;
    oserr_t              status;

    g_graphicsShmHost.BeginCalls++;
    status = __FindAccess(id, &access);
    if (status != OS_EOK) {
        return status;
    }
    // Waiting begins would block this single-threaded executor. Every user in
    // the harness asks for nonblocking access.
    assert(parameters->Kind == SHMAccessCpu && parameters->Mode == SHMWaitNonBlocking);
    assert(parameters->Offset == 0 && parameters->Length == 0);
    assert(!access->Attachment->Unmapped);
    if (g_graphicsShmHost.FailBegin) {
        return OS_EBUSY;
    }
    scope = parameters->Write ? (GrantTokenScopeRead | GrantTokenScopeWrite) : GrantTokenScopeRead;
    if ((access->Attachment->Scope & scope) != scope) {
        return OS_EPERMISSIONS;
    }
    if (access->State != __HostAccessIdle) {
        return OS_EBUSY;
    }
    for (i = 0; i < SHM_HOST_CAPACITY; i++) {
        if (__Conflicts(access, &g_accesses[i], parameters->Write)) {
            return OS_EBUSY;
        }
    }
    // An active device use of the storage keeps the CPU out the same way:
    // a device that may write keeps out every session, and a reading device
    // keeps out writers.
    if (access->Attachment->Storage->DeviceWriteUses != 0 ||
        (parameters->Write && access->Attachment->Storage->DeviceReadUses != 0)) {
        return OS_EBUSY;
    }
    access->State = parameters->Write ? __HostAccessWriting : __HostAccessReading;
    g_graphicsShmHost.ActiveSessions++;
    if (parameters->Write) {
        g_graphicsShmHost.WriteBegins++;
    } else {
        g_graphicsShmHost.ReadBegins++;
    }
    return OS_EOK;
}

bool
GraphicsShmHostCpuConflicts(
    _In_    const struct GraphicsShmHostStorage* storage,
    _In_    bool                                 deviceWrites)
{
    uint32_t i;

    for (i = 0; i < SHM_HOST_CAPACITY; i++) {
        const struct __HostAccess* access = &g_accesses[i];

        if (access->ID == 0 || access->State == __HostAccessIdle || access->Attachment->Storage != storage) {
            continue;
        }
        if (deviceWrites || access->State == __HostAccessWriting) {
            return true;
        }
    }
    return false;
}

static oserr_t
__End(
    _In_    uuid_t id)
{
    struct __HostAccess* access;
    oserr_t              status;

    status = __FindAccess(id, &access);
    if (status != OS_EOK) {
        return status;
    }
    assert(access->State != __HostAccessIdle);
    g_graphicsShmHost.EndCalls++;
    if (g_graphicsShmHost.FailEnd) {
        return OS_EDEVFAULT;
    }
    access->State = __HostAccessIdle;
    g_graphicsShmHost.ActiveSessions--;
    return OS_EOK;
}

static oserr_t
__Close(
    _In_    uuid_t id)
{
    struct __HostAccess* access;
    oserr_t              status;

    status = __FindAccess(id, &access);
    if (status != OS_EOK) {
        return status;
    }
    assert(access->State == __HostAccessIdle);
    g_graphicsShmHost.CloseCalls++;
    if (g_graphicsShmHost.FailClose) {
        return OS_EBUSY;
    }
    memset(access, 0, sizeof(*access));
    g_graphicsShmHost.LiveSessions--;
    return OS_EOK;
}

/** GrantTokenCreate for the two kinds of resource the kernel can export. */
static oserr_t
__CreateToken(
    _In_    uuid_t                     handleID,
    _In_    const GrantTokenOptions_t* options,
    _Out_   GrantToken_t*              tokenOut)
{
    if (options->ResourceType == GrantTokenResourceTypeProvider) {
        return GraphicsHandleHostCreateToken(g_graphicsShmHost.CurrentGroup, handleID, options, tokenOut);
    }
    return GraphicsShmHostExportToken(handleID, options, tokenOut);
}

/** GrantTokenRevoke for a token of either model. */
static oserr_t
__RevokeToken(
    _In_    uuid_t controlID)
{
    if (GraphicsHandleHostIsToken(controlID)) {
        return GraphicsHandleHostRevoke(g_graphicsShmHost.CurrentGroup, controlID);
    }
    return GraphicsShmHostRevokeToken(controlID);
}

SCTYPE
_syscall(
    _In_    SCTYPE function,
    _In_    SCTYPE arg0,
    _In_    SCTYPE arg1,
    _In_    SCTYPE arg2,
    _In_    SCTYPE arg3,
    _In_    SCTYPE arg4)
{
    (void)arg4;
    // These numbers are the SHM and grant entries in internal/_syscalls.h. The
    // real libos wrappers build every request; only the kernel is replaced.
    switch (function) {
        case __SC_SHM_CREATE:
            return __Create((void*)(uintptr_t)arg0, (void*)(uintptr_t)arg1);
        case __SC_SHM_ATTACH_TOKEN:
            return GraphicsShmHostAttachToken((void*)(uintptr_t)arg0, (void*)(uintptr_t)arg1);
        case __SC_SHM_MAP:
            return GraphicsShmHostMapView((void*)(uintptr_t)arg0, (size_t)arg1, (size_t)arg2, (unsigned int)arg3);
        case __SC_SHM_DETACH:
            return __Release((void*)(uintptr_t)arg0);
        case __SC_GRANT_TOKEN_CREATE:
            return __CreateToken((uuid_t)arg0, (void*)(uintptr_t)arg1, (void*)(uintptr_t)arg2);
        case __SC_GRANT_TOKEN_REVOKE:
            return __RevokeToken((uuid_t)arg0);
        case __SC_SHM_ACCESS_CREATE:
            return __Open((uuid_t)arg0, (size_t)arg1, (size_t)arg2, (void*)(uintptr_t)arg3);
        case __SC_SHM_ACCESS_BEGIN:
            assert(arg0 == 0);
            return __Begin((uuid_t)arg1, (void*)(uintptr_t)arg2);
        case __SC_SHM_ACCESS_END:
            assert(arg1 == SHMAccessCpu && arg2 == 0);
            return __End((uuid_t)arg0);
        case __SC_RESOURCE_RELEASE:
            return __Close((uuid_t)arg0);
        default:
            assert(0 && "unexpected kernel request in graphics SHM fixture");
            return OS_ENOTSUPPORTED;
    }
}

oserr_t
OSHandleWrap(
    _In_    uuid_t            id,
    _In_    enum OSHandleType type,
    _In_    void*             payload,
    _In_    bool              managed,
    _Out_   struct OSHandle*  handle)
{
    assert(managed && type == OSHANDLE_SHM);
    *handle = (OSHandle_t) { .ID = id, .Type = type, .Payload = payload };
    return OS_EOK;
}

oserr_t
OSHandleRelease(
    _InOut_ struct OSHandle* handle)
{
    oserr_t status;

    // Session handles, and the queue and registration of their service.
    if (handle->Type != OSHANDLE_SHM) {
        return GraphicsHandleHostRelease(handle);
    }

    // This fixture has exactly one local reference per attachment. Use the
    // real SHM callbacks while leaving registry aliases to the libos tests.
    status = g_shmOps.Release(handle);
    if (status == OS_EOK) {
        g_shmOps.Destroy(handle);
        memset(handle, 0, sizeof(*handle));
    }
    return status;
}

// The session-handle library destroys its queue and registration with this.
// SHMAdopt in libos shm.c calls it for an attachment, and the graphics adapter
// never adopts a buffer. Attachments are released through OSHandleRelease
// above.
void
OSHandleDestroy(
    _In_ struct OSHandle* handle)
{
    assert(handle->Type != OSHANDLE_SHM && "the graphics SHM fixture never adopts a buffer");
    assert(OSHandleRelease(handle) == OS_EOK);
}

void
usched_wait_async_until(const struct timespec* deadline)
{
    (void)deadline;
    assert(0 && "SHM CPU access must never wait on the graphics executor");
}

uuid_t
GraphicsShmHostSwitchGroup(
    _In_    uuid_t group)
{
    uuid_t previous = g_graphicsShmHost.CurrentGroup;

    assert(group != UUID_INVALID);
    g_graphicsShmHost.CurrentGroup = group;
    return previous;
}

void
GraphicsShmHostReset(void)
{
    assert(g_graphicsShmHost.LiveBuffers == 0 && g_graphicsShmHost.LiveStorage == 0);
    assert(g_graphicsShmHost.LiveExports == 0 && g_graphicsShmHost.LiveTokenAttachments == 0);
    assert(g_graphicsShmHost.LiveSessions == 0 && g_graphicsShmHost.ActiveSessions == 0);
    assert(g_graphicsShmHost.CurrentGroup == GRAPHICS_SHM_HOST_SERVICE_GROUP);
    assert(g_graphicsShmHost.ReleasesWhileMapped == 0 && g_graphicsShmHost.LiveMemory == 0);
    GraphicsHandleHostOsReset();
    GraphicsHandleHostReset();
    memset(&g_graphicsShmHost, 0, sizeof(g_graphicsShmHost));
    g_graphicsShmHost.CurrentGroup = GRAPHICS_SHM_HOST_SERVICE_GROUP;
}
