/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Client views of buffers: export, attach, map, retries, references, revoke on
 * every release path, failed revoke and export, and the feature bit. The
 * service uses the native SHM adapter over the host kernel model.
 */
#include "job_fixture.h"
#include "view_client.h"
#include "../../librt/libddk/graphics/private.h"
#include <ddk/graphics/cpu_access.h>
#include <ddk/graphics/shm_storage.h>
#include <ddk/graphics/client_view.h>
#include <os/memory.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define TEST_BUFFER_SIZE 100U

/** How a test lets go of a buffer that has a view. */
enum __DropKind {
    __DropRelease,
    __DropSessionClose,
    __DropDisconnect,
    __DropServiceDestroy
};

static struct GraphicsService*
__CreateService(
    _Out_   struct GraphicsTestBackend* backend)
{
    struct GraphicsService* service;

    GraphicsShmHostReset();
    memset(backend, 0, sizeof(*backend));
    backend->Storage = GraphicsShmStorageOperations();
    assert(GraphicsTestCreate(backend, 71, &service) == OS_EOK);
    return service;
}

/** Destroy the core and check that the service let go of everything. */
static void
__Destroy(
    _In_    struct GraphicsService*           service,
    _In_    const struct GraphicsTestBackend* backend)
{
    GraphicsTestDestroy(service, backend);
    assert(g_graphicsShmHost.LiveBuffers == 0 && g_graphicsShmHost.LiveExports == 0);
}

static struct GraphicsObjectRef
__CreateBuffer(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    uint64_t                         creationId)
{
    struct GraphicsObjectRef buffer;

    assert(GraphicsBufferCreate(service, &client->Caller, &client->Session,
        creationId, TEST_BUFFER_SIZE, &buffer) == OS_EOK);
    return buffer;
}

static oserr_t
__Export(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsObjectRef*  buffer,
    _In_    enum GraphicsClientViewAccess    access,
    _Out_   struct GraphicsClientView*       viewOut)
{
    return GraphicsBufferExportClientView(service, &client->Caller, &client->Session,
        buffer, access, viewOut);
}

static bool
__SameToken(
    _In_    const GrantToken_t* left,
    _In_    const GrantToken_t* right)
{
    // Compare field by field, the structure has padding.
    return left->ControlHandleID == right->ControlHandleID && left->Version == right->Version &&
        left->ExportGlobalHandleID == right->ExportGlobalHandleID &&
        left->Options.ResourceType == right->Options.ResourceType &&
        left->Options.TargetType == right->Options.TargetType &&
        left->Options.TargetGlobalHandleID == right->Options.TargetGlobalHandleID &&
        left->Options.Scope == right->Options.Scope &&
        left->Options.Data.Words[0] == right->Options.Data.Words[0] &&
        left->Options.Data.Words[1] == right->Options.Data.Words[1] &&
        left->Options.Flags == right->Options.Flags &&
        memcmp(left->Secret, right->Secret, sizeof(left->Secret)) == 0;
}

/**
 * Run a copy job of TEST_BUFFER_SIZE bytes and wait for it to finish. The
 * submit starts the job, and the first progress call runs it.
 */
static void
__Copy(
    _In_    struct GraphicsService*          service,
    _In_    struct GraphicsTestBackend*      backend,
    _In_    const struct GraphicsTestClient* client,
    _In_    uint64_t                         requestId,
    _In_    const struct GraphicsObjectRef*  source,
    _In_    const struct GraphicsObjectRef*  destination)
{
    struct GraphicsTestJob   job;
    struct GraphicsObjectRef completion;

    GraphicsTestJobInit(&job, requestId, &client->Contexts[0]);
    GraphicsTestJobAccess(&job, source, GraphicsAccessRead);
    GraphicsTestJobAccess(&job, destination, GraphicsAccessWrite);
    assert(GraphicsTestSubmitJob(service, client, &job, TEST_BUFFER_SIZE, 0, &completion) == OS_EOK);
    assert(GraphicsTestAdvance(backend, service, 1) == OS_EOK);
    GraphicsTestExpectCompletion(service, client, &completion, OS_EOK, OS_EOK);
}

static void
__ExportMapAndCopy(void)
{
    struct GraphicsTestBackend backend;
    struct GraphicsService*    service = __CreateService(&backend);
    struct GraphicsTestClient  client;
    struct GraphicsObjectRef   source;
    struct GraphicsObjectRef   destination;
    struct GraphicsClientView  sourceInfo;
    struct GraphicsClientView  destinationInfo;
    struct GraphicsTestView    sourceView;
    struct GraphicsTestView    destinationView;
    struct GraphicsCpuView     serviceView;

    GraphicsTestOpenClient(service, 42, &client);
    source = __CreateBuffer(service, &client, 1);
    destination = __CreateBuffer(service, &client, 2);

    // The token covers the whole page of storage and is bound to the caller.
    assert(__Export(service, &client, &source, GraphicsClientViewReadWrite, &sourceInfo) == OS_EOK);
    assert(sourceInfo.Size == TEST_BUFFER_SIZE);
    assert(sourceInfo.Token.Options.ResourceType == GrantTokenResourceTypeSHM);
    assert(sourceInfo.Token.Options.TargetType == GrantTokenTargetTypeSpecific);
    assert(sourceInfo.Token.Options.TargetGlobalHandleID == 42);
    assert(sourceInfo.Token.Options.Scope == (GrantTokenScopeRead | GrantTokenScopeWrite));
    assert(sourceInfo.Token.Options.Data.SHM.Offset == 0);
    assert(sourceInfo.Token.Options.Data.SHM.Length == MemoryPageSize());

    // Write through the client's own mapping, inside its own CPU access.
    GraphicsTestViewSetup(&sourceView, 42, &sourceInfo.Token, SHM_ACCESS_READ | SHM_ACCESS_WRITE);
    assert(GraphicsTestViewBegin(&sourceView, SHMCpuAccessWrite) == OS_EOK);
    GraphicsTestViewExpect(&sourceView, sourceView.Length, 0);
    memset(sourceView.Bytes, 0x5a, TEST_BUFFER_SIZE);
    GraphicsTestViewEnd(&sourceView);

    // The job reads the bytes the client wrote.
    __Copy(service, &backend, &client, 1, &source, &destination);

    // Read the result back through a second, read-only view.
    assert(__Export(service, &client, &destination, GraphicsClientViewRead, &destinationInfo) == OS_EOK);
    assert(destinationInfo.Token.Options.Scope == GrantTokenScopeRead);
    GraphicsTestViewSetup(&destinationView, 42, &destinationInfo.Token, SHM_ACCESS_READ);
    assert(GraphicsTestViewBegin(&destinationView, SHMCpuAccessRead) == OS_EOK);
    GraphicsTestViewExpect(&destinationView, TEST_BUFFER_SIZE, 0x5a);
    assert(destinationView.Bytes[TEST_BUFFER_SIZE] == 0);

    // The client has its own mapping, at its own address. A reader on each
    // side may run together.
    assert(GraphicsBufferBeginCpu(service, &client.Caller, &client.Session, &destination,
        0, TEST_BUFFER_SIZE, GraphicsCpuRead, &serviceView) == OS_EOK);
    assert(serviceView.Address != (void*)destinationView.Bytes);
    assert(((uint8_t*)serviceView.Address)[0] == 0x5a);
    assert(GraphicsBufferEndCpu(service, &client.Caller, &client.Session,
        &serviceView.Access, OS_EOK) == OS_EOK);
    GraphicsTestViewEnd(&destinationView);

    GraphicsTestViewRelease(&sourceView);
    GraphicsTestViewRelease(&destinationView);
    __Destroy(service, &backend);
}

static void
__ReadOnlyClientView(void)
{
    struct GraphicsTestBackend backend;
    struct GraphicsService*    service = __CreateService(&backend);
    struct GraphicsTestClient  client;
    struct GraphicsObjectRef   buffer;
    struct GraphicsClientView  info;
    struct GraphicsTestView    view;

    GraphicsTestOpenClient(service, 42, &client);
    buffer = __CreateBuffer(service, &client, 1);
    assert(__Export(service, &client, &buffer, GraphicsClientViewRead, &info) == OS_EOK);
    assert(GraphicsTestViewAttach(&view, 42, &info.Token) == OS_EOK);

    // The kernel refuses a writable mapping and a write session.
    assert(GraphicsTestViewMap(&view, SHM_ACCESS_READ | SHM_ACCESS_WRITE) == OS_EPERMISSIONS);
    assert(view.Bytes == NULL);
    assert(GraphicsTestViewMap(&view, SHM_ACCESS_READ) == OS_EOK);
    assert(GraphicsTestViewOpen(&view) == OS_EOK);
    assert(GraphicsTestViewBegin(&view, SHMCpuAccessWrite) == OS_EPERMISSIONS);
    assert(g_graphicsShmHost.ActiveSessions == 0);
    assert(GraphicsTestViewBegin(&view, SHMCpuAccessRead) == OS_EOK);
    GraphicsTestViewExpect(&view, TEST_BUFFER_SIZE, 0);
    GraphicsTestViewEnd(&view);

    GraphicsTestViewRelease(&view);
    __Destroy(service, &backend);
}

static void
__ExportRetries(void)
{
    struct GraphicsTestBackend backend;
    struct GraphicsService*    service = __CreateService(&backend);
    struct GraphicsTestClient  client;
    struct GraphicsObjectRef   buffer;
    struct GraphicsClientView  first;
    struct GraphicsClientView  retry;
    struct GraphicsClientView  changed;
    struct GraphicsTestView    views[2];

    GraphicsTestOpenClient(service, 42, &client);
    buffer = __CreateBuffer(service, &client, 1);
    assert(__Export(service, &client, &buffer, GraphicsClientViewReadWrite, &first) == OS_EOK);
    assert(g_graphicsShmHost.ExportCalls == 1 && g_graphicsShmHost.LiveExports == 1);

    // A lost reply is recovered with the same token and no new export.
    memset(&retry, 0, sizeof(retry));
    assert(__Export(service, &client, &buffer, GraphicsClientViewReadWrite, &retry) == OS_EOK);
    assert(__SameToken(&retry.Token, &first.Token) && retry.Size == first.Size);
    assert(g_graphicsShmHost.ExportCalls == 1 && g_graphicsShmHost.LiveExports == 1);

    // Another access is a changed retry. It creates nothing and fills nothing.
    memset(&changed, 0x6b, sizeof(changed));
    assert(__Export(service, &client, &buffer, GraphicsClientViewRead, &changed) == OS_EPROTOCOL);
    assert(changed.Size == UINT64_C(0x6b6b6b6b6b6b6b6b));
    assert(g_graphicsShmHost.ExportCalls == 1 && g_graphicsShmHost.LiveExports == 1);

    // The token is reusable, so the client can attach it more than once.
    GraphicsTestViewSetup(&views[0], 42, &first.Token, SHM_ACCESS_READ);
    GraphicsTestViewSetup(&views[1], 42, &retry.Token, SHM_ACCESS_READ);
    assert(g_graphicsShmHost.LiveTokenAttachments == 2);
    GraphicsTestViewRelease(&views[0]);
    GraphicsTestViewRelease(&views[1]);
    __Destroy(service, &backend);
}

static void
__WrongCaller(void)
{
    struct GraphicsTestBackend backend;
    struct GraphicsService*    service = __CreateService(&backend);
    struct GraphicsTestClient  client;
    struct GraphicsTestClient  other;
    struct GraphicsObjectRef   buffer;
    struct GraphicsClientView  info;
    struct GraphicsClientView  unused;
    struct GraphicsTestView    view;

    GraphicsTestOpenClient(service, 42, &client);
    GraphicsTestOpenClient(service, 43, &other);
    buffer = __CreateBuffer(service, &client, 1);
    assert(__Export(service, &client, &buffer, GraphicsClientViewReadWrite, &info) == OS_EOK);

    // Neither another client nor the service itself can attach the token.
    assert(GraphicsTestViewAttach(&view, 43, &info.Token) == OS_EPERMISSIONS);
    assert(GraphicsTestViewAttach(&view, GRAPHICS_SHM_HOST_SERVICE_GROUP, &info.Token) == OS_EPERMISSIONS);
    assert(g_graphicsShmHost.LiveTokenAttachments == 0);

    // Another client cannot export through the session of the first one.
    assert(GraphicsBufferExportClientView(service, &other.Caller, &client.Session, &buffer,
        GraphicsClientViewReadWrite, &unused) == OS_EPERMISSIONS);
    assert(g_graphicsShmHost.ExportCalls == 1);
    __Destroy(service, &backend);
}

static void
__ReferenceChecks(void)
{
    struct GraphicsTestBackend backend;
    struct GraphicsService*    service = __CreateService(&backend);
    struct GraphicsTestClient  client;
    struct GraphicsTestClient  other;
    struct GraphicsObjectRef   buffer;
    struct GraphicsObjectRef   released;
    struct GraphicsObjectRef   outside = { .Slot = 99, .Generation = 1, .Type = GraphicsObjectBuffer };
    struct GraphicsObjectRef   completion;
    struct GraphicsTestJob     job;
    struct GraphicsClientView  info;

    GraphicsTestOpenClient(service, 42, &client);
    GraphicsTestOpenClient(service, 43, &other);
    buffer = __CreateBuffer(service, &client, 1);
    released = __CreateBuffer(service, &client, 2);
    assert(GraphicsBufferRelease(service, &client.Caller, &client.Session, &released) == OS_EOK);

    assert(__Export(service, &client, &released, GraphicsClientViewRead, &info) == OS_ENOENT);
    assert(__Export(service, &other, &buffer, GraphicsClientViewRead, &info) == OS_ENOENT);
    assert(__Export(service, &client, &client.Contexts[0], GraphicsClientViewRead, &info) == OS_ENOENT);
    assert(__Export(service, &client, &outside, GraphicsClientViewRead, &info) == OS_ENOENT);
    assert(__Export(service, &client, &buffer, (enum GraphicsClientViewAccess)0, &info) == OS_EINVALPARAMS);
    assert(__Export(service, &client, &buffer, (enum GraphicsClientViewAccess)3, &info) == OS_EINVALPARAMS);
    assert(g_graphicsShmHost.ExportCalls == 0);

    // A closing session exports nothing. A job that does not finish keeps the
    // session closing.
    backend.Execution.Hang = true;
    GraphicsTestJobInit(&job, 1, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffer, GraphicsAccessWrite);
    assert(GraphicsTestSubmitFillJob(service, &client, &job, 16, 1, 0, &completion) == OS_EOK);
    assert(GraphicsServiceDisconnect(service, client.Caller.Endpoint) == OS_EBUSY);
    assert(__Export(service, &client, &buffer, GraphicsClientViewRead, &info) == OS_EBUSY);
    assert(g_graphicsShmHost.ExportCalls == 0);
    // The submit started the job. While it hangs, progress keeps the session
    // closing. The first progress call after the hang ends finishes the job
    // and the session close with it.
    assert(backend.Execution.StartCalls == 1);
    assert(GraphicsTestAdvance(&backend, service, 1) == OS_EBUSY);
    backend.Execution.Hang = false;
    assert(GraphicsTestAdvance(&backend, service, 1) == OS_EOK);
    __Destroy(service, &backend);
}

/**
 * Drop a buffer with a view in one of the ways the service supports. Each one
 * revokes the token: a later attach fails, while the client's mapping stays.
 */
static void
__RevokeOnDrop(
    _In_    enum __DropKind kind)
{
    struct GraphicsTestBackend backend;
    struct GraphicsService*    service = __CreateService(&backend);
    struct GraphicsTestClient  client;
    struct GraphicsObjectRef   buffer;
    struct GraphicsClientView  info;
    struct GraphicsTestView    view;
    struct GraphicsTestView    late;

    GraphicsTestOpenClient(service, 42, &client);
    buffer = __CreateBuffer(service, &client, 1);
    assert(__Export(service, &client, &buffer, GraphicsClientViewReadWrite, &info) == OS_EOK);
    GraphicsTestViewSetup(&view, 42, &info.Token, SHM_ACCESS_READ | SHM_ACCESS_WRITE);
    assert(GraphicsTestViewBegin(&view, SHMCpuAccessWrite) == OS_EOK);
    memset(view.Bytes, 0x33, TEST_BUFFER_SIZE);
    GraphicsTestViewEnd(&view);

    switch (kind) {
        case __DropRelease:
            assert(GraphicsBufferRelease(service, &client.Caller, &client.Session, &buffer) == OS_EOK);
            break;
        case __DropSessionClose:
            assert(GraphicsSessionClose(service, &client.Caller, &client.Session) == OS_EOK);
            break;
        case __DropDisconnect:
            assert(GraphicsServiceDisconnect(service, client.Caller.Endpoint) == OS_EOK);
            break;
        case __DropServiceDestroy:
            GraphicsTestDestroy(service, &backend);
            service = NULL;
            break;
    }
    assert(g_graphicsShmHost.RevokeCalls == 1 && g_graphicsShmHost.LiveExports == 0);
    // The service let go of its storage. The client's attachment keeps the pages.
    assert(g_graphicsShmHost.LiveBuffers == 0 && g_graphicsShmHost.LiveStorage == 1);

    assert(GraphicsTestViewAttach(&late, 42, &info.Token) == OS_EINVALPARAMS);
    assert(GraphicsTestViewBegin(&view, SHMCpuAccessRead) == OS_EOK);
    GraphicsTestViewExpect(&view, TEST_BUFFER_SIZE, 0x33);
    GraphicsTestViewEnd(&view);
    GraphicsTestViewRelease(&view);
    assert(g_graphicsShmHost.LiveStorage == 0);
    if (service != NULL) {
        __Destroy(service, &backend);
    }
}

static void
__ExportWhileStopping(void)
{
    struct GraphicsTestBackend backend;
    struct GraphicsService*    service = __CreateService(&backend);
    struct GraphicsTestClient  client;
    struct GraphicsObjectRef   buffer;
    struct GraphicsClientView  info;

    // A stopping service exports nothing. Service destroy also marks every
    // session closing, so this case sets only the private flag to reach the
    // stopping check with an active session, as the mapping tests do.
    GraphicsTestOpenClient(service, 42, &client);
    buffer = __CreateBuffer(service, &client, 1);
    service->Stopping = true;
    memset(&info, 0x6b, sizeof(info));
    assert(__Export(service, &client, &buffer, GraphicsClientViewRead, &info) == OS_EBUSY);
    assert(info.Size == UINT64_C(0x6b6b6b6b6b6b6b6b));
    assert(g_graphicsShmHost.ExportCalls == 0 && g_graphicsShmHost.LiveExports == 0);
    __Destroy(service, &backend);
}

static void
__FailedRevokeRetried(void)
{
    struct GraphicsTestBackend  backend;
    struct GraphicsService*     service = __CreateService(&backend);
    struct GraphicsTestClient   client;
    struct GraphicsObjectRef    buffers[2];
    struct GraphicsClientView   infos[2];
    struct GraphicsTestView     view;
    struct GraphicsSessionSlot* session;
    struct GraphicsBufferSlot*  slot;
    uint8_t                     cleared[sizeof(slot->ClientView)] = { 0 };

    GraphicsTestOpenClient(service, 42, &client);
    buffers[0] = __CreateBuffer(service, &client, 1);
    buffers[1] = __CreateBuffer(service, &client, 2);
    assert(__Export(service, &client, &buffers[0], GraphicsClientViewReadWrite, &infos[0]) == OS_EOK);
    assert(__Export(service, &client, &buffers[1], GraphicsClientViewRead, &infos[1]) == OS_EOK);

    // Release still succeeds. The token and the storage stay.
    g_graphicsShmHost.FailRevoke = true;
    assert(GraphicsBufferRelease(service, &client.Caller, &client.Session, &buffers[0]) == OS_EOK);
    assert(g_graphicsShmHost.RevokeCalls == 1 && g_graphicsShmHost.LiveExports == 2);
    assert(g_graphicsShmHost.LiveBuffers == 2 && g_graphicsShmHost.ReleaseCalls == 0);
    assert(GraphicsServiceCollect(service) == OS_EUNKNOWN);
    assert(g_graphicsShmHost.RevokeCalls == 2 && g_graphicsShmHost.LiveBuffers == 2);

    // Until the revoke succeeds the token still works. That is why the storage
    // must not be destroyed yet.
    GraphicsTestViewSetup(&view, 42, &infos[0].Token, SHM_ACCESS_READ);
    GraphicsTestViewRelease(&view);

    g_graphicsShmHost.FailRevoke = false;
    assert(GraphicsServiceCollect(service) == OS_EOK);
    assert(g_graphicsShmHost.RevokeCalls == 3 && g_graphicsShmHost.LiveExports == 1);
    assert(g_graphicsShmHost.LiveBuffers == 1);
    assert(GraphicsTestViewAttach(&view, 42, &infos[0].Token) == OS_EINVALPARAMS);

    // The revoke cleared the whole record, so the token secret is gone. The
    // record is private, so this check reads the slot directly.
    assert(GraphicsFindSession(service, &client.Caller, &client.Session, &session) == OS_EOK);
    slot = &session->Resources.Buffers[buffers[0].Slot - 1];
    assert(memcmp(&slot->ClientView, cleared, sizeof(cleared)) == 0);

    // Session close takes the same path and is finished by collection.
    g_graphicsShmHost.FailRevoke = true;
    assert(GraphicsSessionClose(service, &client.Caller, &client.Session) == OS_EUNKNOWN);
    assert(g_graphicsShmHost.LiveExports == 1 && g_graphicsShmHost.LiveBuffers == 1);
    g_graphicsShmHost.FailRevoke = false;
    assert(GraphicsServiceCollect(service) == OS_EOK);
    assert(g_graphicsShmHost.LiveExports == 0 && g_graphicsShmHost.LiveBuffers == 0);
    assert(GraphicsTestViewAttach(&view, 42, &infos[1].Token) == OS_EINVALPARAMS);
    __Destroy(service, &backend);
}

static void
__FailedExportLeavesNoTrace(void)
{
    struct GraphicsTestBackend backend;
    struct GraphicsService*    service = __CreateService(&backend);
    struct GraphicsTestClient  client;
    struct GraphicsCaller      wide = { UINT64_C(0x100000000), 430 };
    struct GraphicsSessionRef  wideSession;
    struct GraphicsObjectRef   buffer;
    struct GraphicsClientView  info;
    GrantToken_t               token;
    void*                      storage;
    uint32_t                   fences;

    GraphicsTestOpenClient(service, 42, &client);
    buffer = __CreateBuffer(service, &client, 1);
    fences = GraphicsTestFreeFences(service);

    g_graphicsShmHost.FailExport = true;
    memset(&info, 0x6b, sizeof(info));
    assert(__Export(service, &client, &buffer, GraphicsClientViewReadWrite, &info) == OS_EOOM);
    assert(info.Size == UINT64_C(0x6b6b6b6b6b6b6b6b));
    assert(g_graphicsShmHost.ExportCalls == 1 && g_graphicsShmHost.LiveExports == 0);
    assert(GraphicsTestFreeFences(service) == fences);
    assert(GraphicsTestPendingUses(service, &client, &buffer) == 0);

    // No record was kept, so another access is not a changed retry.
    g_graphicsShmHost.FailExport = false;
    assert(__Export(service, &client, &buffer, GraphicsClientViewRead, &info) == OS_EOK);
    assert(info.Token.Options.Scope == GrantTokenScopeRead);
    assert(g_graphicsShmHost.ExportCalls == 2 && g_graphicsShmHost.LiveExports == 1);

    // A principal wider than a security group ID cannot be a token receiver.
    // It gets no session, as its session handle needs a token. The adapter
    // refuses it as well, before it reaches the kernel.
    assert(GraphicsSessionOpen(service, &wide, 1, GRAPHICS_COMMON_VERSION, 0, &wideSession, &token) ==
           OS_EPERMISSIONS);
    assert(GraphicsShmStorageOperations()->Create(&backend, 64, &storage) == OS_EOK);
    assert(GraphicsShmStorageOperations()->ClientViews->Export(&backend, storage, GraphicsClientViewRead,
        wide.Principal, &token) == OS_EPERMISSIONS);
    assert(GraphicsShmStorageOperations()->Destroy(&backend, storage) == OS_EOK);
    assert(g_graphicsShmHost.ExportCalls == 2 && g_graphicsShmHost.LiveExports == 1);
    assert(g_graphicsShmHost.RevokeCalls == 0);
    __Destroy(service, &backend);
}

static void
__WithoutClientViewCallbacks(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService*    service;
    struct GraphicsTestClient  client;
    struct GraphicsSessionRef  session;
    struct GraphicsObjectRef   buffer;
    struct GraphicsClientView  info;

    // The host allocation storage cannot share memory and has no view table.
    assert(GraphicsTestCreate(&backend, 71, &service) == OS_EOK);
    assert(GraphicsServiceFeatures(service) == (GRAPHICS_FEATURE_BUFFERS | GRAPHICS_FEATURE_MAPPINGS));
    GraphicsTestOpenClient(service, 42, &client);
    assert(GraphicsSessionOpen(service, &(struct GraphicsCaller) { 43, 430 }, 1, GRAPHICS_COMMON_VERSION,
        GRAPHICS_FEATURE_CLIENT_VIEWS, &session, &(GrantToken_t) { 0 }) == OS_ENOTSUPPORTED);
    buffer = GraphicsTestCreateBuffer(service, &client, 1, 64, 0x17);

    memset(&info, 0x6b, sizeof(info));
    assert(__Export(service, &client, &buffer, GraphicsClientViewRead, &info) == OS_ENOTSUPPORTED);
    assert(info.Size == UINT64_C(0x6b6b6b6b6b6b6b6b));

    // Buffers keep working exactly as before.
    GraphicsTestExpectBytes(service, &client, &buffer, 64, 0x17);
    assert(GraphicsBufferRelease(service, &client.Caller, &client.Session, &buffer) == OS_EOK);
    GraphicsTestDestroy(service, &backend);
}

static void
__FeatureBits(void)
{
    struct GraphicsTestBackend backend;
    struct GraphicsService*    service;
    struct GraphicsTestClient  client;

    // Bit 2. Bits 0 and 1 keep their meaning.
    assert(GRAPHICS_FEATURE_BUFFERS == UINT64_C(1) && GRAPHICS_FEATURE_MAPPINGS == UINT64_C(2));
    assert(GRAPHICS_FEATURE_CLIENT_VIEWS == UINT64_C(4));

    // The SHM storage also imports tokens (bit 5, graphics-import checks it),
    // and with client views that gives progress records (bit 4,
    // graphics-progress-record checks it).
    service = __CreateService(&backend);
    assert(GraphicsServiceFeatures(service) ==
        (GRAPHICS_FEATURE_BUFFERS | GRAPHICS_FEATURE_MAPPINGS | GRAPHICS_FEATURE_CLIENT_VIEWS |
         GRAPHICS_FEATURE_IMPORT | GRAPHICS_FEATURE_PROGRESS));
    // The fixture opens its session with every feature bit the service reports.
    GraphicsTestOpenClient(service, 42, &client);
    __Destroy(service, &backend);

    GraphicsShmHostReset();
    memset(&backend, 0, sizeof(backend));
    backend.Storage = GraphicsShmStorageOperations();
    backend.Gpu.Disabled = true;
    assert(GraphicsTestCreate(&backend, 72, &service) == OS_EOK);
    assert(GraphicsServiceFeatures(service) ==
        (GRAPHICS_FEATURE_BUFFERS | GRAPHICS_FEATURE_CLIENT_VIEWS | GRAPHICS_FEATURE_IMPORT |
         GRAPHICS_FEATURE_PROGRESS));
    __Destroy(service, &backend);
}

static void
__IncompleteClientViewTable(void)
{
    struct GraphicsTestBackend   backend = { 0 };
    struct GraphicsStorageOps    storage = *GraphicsShmStorageOperations();
    struct GraphicsClientViewOps views = { .Export = storage.ClientViews->Export, .Revoke = NULL };
    struct GraphicsService*      service = NULL;

    // A token that can be exported must also be revoked.
    storage.ClientViews = &views;
    backend.Storage = &storage;
    assert(GraphicsTestCreate(&backend, 71, &service) == OS_EINVALPARAMS);
    assert(service == NULL);
}

/**
 * Bit 3 comes from what the storage states. The plain SHM table states that
 * views need CPU access calls, so its services report no bit 3. A copy that
 * states the opposite gets the bit, and a client may require it. Without
 * client view callbacks there is no bit 3 either. A value outside the enum
 * is refused at creation.
 */
static void
__ViewsAnyTimeBit(void)
{
    struct GraphicsTestBackend backend;
    struct GraphicsStorageOps  storage = *GraphicsShmStorageOperations();
    struct GraphicsService*    service = NULL;
    struct GraphicsSessionRef  session;

    assert(GRAPHICS_FEATURE_CLIENT_VIEWS_ANY_TIME == UINT64_C(8));
    assert(GraphicsShmStorageOperations()->ClientViewAccessCalls == GraphicsClientViewAccessCallsNeeded);

    storage.ClientViewAccessCalls = GraphicsClientViewAccessCallsNotNeeded;
    GraphicsShmHostReset();
    memset(&backend, 0, sizeof(backend));
    backend.Storage = &storage;
    assert(GraphicsTestCreate(&backend, 73, &service) == OS_EOK);
    assert(GraphicsServiceFeatures(service) == (GRAPHICS_FEATURE_BUFFERS | GRAPHICS_FEATURE_MAPPINGS |
        GRAPHICS_FEATURE_CLIENT_VIEWS | GRAPHICS_FEATURE_CLIENT_VIEWS_ANY_TIME | GRAPHICS_FEATURE_IMPORT |
        GRAPHICS_FEATURE_PROGRESS));
    assert(GraphicsSessionOpen(service, &(struct GraphicsCaller) { 43, 430 }, 1, GRAPHICS_COMMON_VERSION,
        GRAPHICS_FEATURE_CLIENT_VIEWS | GRAPHICS_FEATURE_CLIENT_VIEWS_ANY_TIME, &session,
        &(GrantToken_t) { 0 }) == OS_EOK);
    __Destroy(service, &backend);

    // The bit describes views, so it needs them.
    storage.ClientViews = NULL;
    GraphicsShmHostReset();
    memset(&backend, 0, sizeof(backend));
    backend.Storage = &storage;
    assert(GraphicsTestCreate(&backend, 74, &service) == OS_EOK);
    assert(GraphicsServiceFeatures(service) ==
        (GRAPHICS_FEATURE_BUFFERS | GRAPHICS_FEATURE_MAPPINGS | GRAPHICS_FEATURE_IMPORT));
    __Destroy(service, &backend);

    service = NULL;
    storage = *GraphicsShmStorageOperations();
    storage.ClientViewAccessCalls = (enum GraphicsClientViewAccessCalls)7;
    memset(&backend, 0, sizeof(backend));
    backend.Storage = &storage;
    assert(GraphicsTestCreate(&backend, 75, &service) == OS_EINVALPARAMS);
    assert(service == NULL);
}

int
main(void)
{
    __ExportMapAndCopy();
    __ReadOnlyClientView();
    __ExportRetries();
    __WrongCaller();
    __ReferenceChecks();
    __RevokeOnDrop(__DropRelease);
    __RevokeOnDrop(__DropSessionClose);
    __RevokeOnDrop(__DropDisconnect);
    __RevokeOnDrop(__DropServiceDestroy);
    __ExportWhileStopping();
    __FailedRevokeRetried();
    __FailedExportLeavesNoTrace();
    __WithoutClientViewCallbacks();
    __FeatureBits();
    __IncompleteClientViewTable();
    __ViewsAnyTimeBit();
    puts("graphics client views: export, attach, map, retries, references, revoke, failures and feature bit 3 "
         "passed");
    return 0;
}
