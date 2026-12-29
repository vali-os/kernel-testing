/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * export_buffer_view and import_buffer through the generated codecs, with the
 * native SHM adapter over the host kernel model. The test process is both the server and the
 * client. Its client calls run as its own security group, which is its PID,
 * the principal that the host transport reports.
 */
#include "backend.h"
#include "transport.h"
#include "test_protocol.h"
#include "view_client.h"
#include <ctt_graphics_service_client.h>
#include <ctt_graphics_test_service_client.h>
#include <ddk/graphics/shm_storage.h>
#include <os/convert/grants.h>
#include <os/grants.h>
#include <os/memory.h>
#include <aio.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define TEST_BUFFER_SIZE 100U

static gracht_conn_t g_accepted;

/**
 * Test-only wrapper around the SHM adapter's client view callbacks. While
 * g_breakTokens is set, Export hands the core a token whose version the wire
 * conversion refuses. Revoke uses only the control handle ID, so it still
 * works on such a token.
 */
static bool                         g_breakTokens;
static struct GraphicsStorageOps    g_storage;
static struct GraphicsClientViewOps g_clientViews;

static oserr_t
__ExportBreakable(
    _In_    void*                         device,
    _InOut_ void*                         storage,
    _In_    enum GraphicsClientViewAccess access,
    _In_    uint64_t                      receiver,
    _Out_   GrantToken_t*                 tokenOut)
{
    oserr_t status;

    status = GraphicsShmStorageOperations()->ClientViews->Export(device, storage, access, receiver, tokenOut);
    if (status != OS_EOK) {
        return status;
    }
    if (g_breakTokens) {
        tokenOut->Version = 0;
    }
    return OS_EOK;
}

/** The SHM storage table, with Export replaced by the wrapper above. */
static const struct GraphicsStorageOps*
__BreakableStorage(void)
{
    g_storage = *GraphicsShmStorageOperations();
    g_clientViews = *g_storage.ClientViews;
    g_clientViews.Export = __ExportBreakable;
    g_storage.ClientViews = &g_clientViews;
    return &g_storage;
}

/** Both sides of one real socket connection, driven by the test's executor. */
struct __Peer {
    gracht_server_t*              Server;
    gracht_client_t*              Client;
    gracht_conn_t                 Endpoint;
    struct gracht_message_context Call;
};

static void
__Connected(
    _In_    gracht_conn_t endpoint)
{
    g_accepted = endpoint;
}

static struct __Peer
__Connect(
    _In_    const char*      name,
    _In_    gracht_server_t* server,
    _In_    int              listener)
{
    struct __Peer peer = { .Server = server };

    peer.Client = GraphicsHostConnect(name);
    assert(gracht_server_handle_event(server, listener, 0) == 0);
    peer.Endpoint = g_accepted;
    return peer;
}

static void
__Exchange(
    _InOut_ struct __Peer* peer)
{
    assert(gracht_server_handle_event(peer->Server, peer->Endpoint, 0) == 0);
    assert(gracht_client_await(peer->Client, &peer->Call, GRACHT_AWAIT_ALL) == 0);
}

static void
__Disconnect(
    _InOut_ struct __Peer* peer)
{
    gracht_aio_event_t events[8];
    bool disconnected = false;
    int count;
    int i;

    gracht_client_shutdown(peer->Client);
    while (!disconnected) {
        count = epoll_wait(gracht_server_get_aio_handle(peer->Server), events, 8, 1000);
        assert(count > 0);
        for (i = 0; i < count; i++) {
            if (events[i].data.fd == peer->Endpoint &&
                (events[i].events & GRACHT_AIO_EVENT_DISCONNECT)) {
                disconnected = true;
            }
            assert(gracht_server_handle_event(peer->Server, events[i].data.fd, events[i].events) == 0);
        }
    }
}

static struct ctt_graphicssessionref
__Open(
    _InOut_ struct __Peer* peer,
    _In_    uint64_t       features)
{
    struct ctt_graphicssessionref session;
    oserr_t status;

    assert(ctt_graphics_open(peer->Client, &peer->Call, 1, GRAPHICS_COMMON_VERSION, features) == 0);
    __Exchange(peer);
    assert(ctt_graphics_open_result(peer->Client, &peer->Call, &status, &session,
        &(struct sys_grant_token) { 0 }) == 0);
    assert(status == OS_EOK);
    return session;
}

static struct ctt_graphicsobjectref
__CreateBuffer(
    _InOut_ struct __Peer*                       peer,
    _In_    const struct ctt_graphicssessionref* session,
    _In_    uint64_t                             creationId)
{
    struct ctt_graphicsobjectref buffer;
    oserr_t status;

    assert(ctt_graphics_create_buffer(peer->Client, &peer->Call, session, creationId, TEST_BUFFER_SIZE) == 0);
    __Exchange(peer);
    assert(ctt_graphics_create_buffer_result(peer->Client, &peer->Call, &status, &buffer) == 0);
    assert(status == OS_EOK);
    return buffer;
}

static oserr_t
__Export(
    _InOut_ struct __Peer*                       peer,
    _In_    const struct ctt_graphicssessionref* session,
    _In_    const struct ctt_graphicsobjectref*  buffer,
    _In_    enum ctt_graphicsviewaccess          access,
    _Out_   struct sys_grant_token*              tokenOut,
    _Out_   uint64_t*                            sizeOut)
{
    oserr_t status;

    assert(ctt_graphics_export_buffer_view(peer->Client, &peer->Call, session, buffer, access) == 0);
    __Exchange(peer);
    assert(ctt_graphics_export_buffer_view_result(peer->Client, &peer->Call,
        &status, tokenOut, sizeOut) == 0);
    return status;
}

static bool
__SameToken(
    _In_    const struct sys_grant_token* left,
    _In_    const struct sys_grant_token* right)
{
    return left->version == right->version && left->export_id == right->export_id &&
        left->resource_type == right->resource_type && left->data0 == right->data0 &&
        left->data1 == right->data1 && left->target_id == right->target_id &&
        left->scope == right->scope && left->target_type == right->target_type &&
        left->flags == right->flags && left->secret0 == right->secret0 &&
        left->secret1 == right->secret1 && left->secret2 == right->secret2 &&
        left->secret3 == right->secret3;
}

/** Error replies must carry an all-zero token and size. */
static bool
__EmptyReply(
    _In_    const struct sys_grant_token* token,
    _In_    uint64_t                      size)
{
    struct sys_grant_token empty = { 0 };

    return __SameToken(token, &empty) && size == 0;
}

/** A frame header for export_buffer_view with every argument missing. */
static void
__TruncatedExport(
    _InOut_ struct __Peer* peer)
{
    unsigned char bytes[GRACHT_MESSAGE_HEADER_SIZE] = {
        0xff, 0xff, 0xff, 0xff,
        GRACHT_MESSAGE_HEADER_SIZE, 0, 0, 0,
        SERVICE_CTT_GRAPHICS_ID & 0xff, SERVICE_CTT_GRAPHICS_ID >> 8,
        SERVICE_CTT_GRAPHICS_EXPORT_BUFFER_VIEW_ID,
        MESSAGE_FLAG_SYNC
    };
    uint32_t calls = g_graphicsShmHost.ExportCalls;

    // The generated decoder must stop the request before the core runs.
    assert(send(gracht_client_iod(peer->Client), bytes, sizeof(bytes), 0) == sizeof(bytes));
    assert(gracht_server_handle_event(peer->Server, peer->Endpoint, 0) == 0);
    assert(g_graphicsShmHost.ExportCalls == calls);
}

static oserr_t
__TestRead(
    _InOut_ struct __Peer*                       peer,
    _In_    const struct ctt_graphicssessionref* session,
    _In_    const struct ctt_graphicsobjectref*  buffer,
    _Out_   uint8_t*                             bytesOut)
{
    // In: room in bytesOut. Out: number of bytes received.
    uint32_t count = TEST_BUFFER_SIZE;
    oserr_t status;

    assert(ctt_graphics_test_read(peer->Client, &peer->Call, session, buffer, 0, TEST_BUFFER_SIZE) == 0);
    __Exchange(peer);
    assert(ctt_graphics_test_read_result(peer->Client, &peer->Call, &status, bytesOut, &count) == 0);
    assert(count == (status == OS_EOK ? TEST_BUFFER_SIZE : 0));
    return status;
}

/**
 * A token that the wire conversion refuses must not reach the client. The
 * reply is an error with an empty token and a zero size.
 */
static void
__UnconvertibleToken(
    _InOut_ struct __Peer*                       peer,
    _In_    const struct ctt_graphicssessionref* session)
{
    struct ctt_graphicsobjectref buffer = __CreateBuffer(peer, session, 2);
    struct sys_grant_token reply;
    uint64_t replySize;
    oserr_t status;

    g_breakTokens = true;
    assert(__Export(peer, session, &buffer, CTT_GRAPHICSVIEWACCESS_READ, &reply, &replySize) == OS_EINVALPARAMS);
    assert(__EmptyReply(&reply, replySize));
    g_breakTokens = false;
    assert(g_graphicsShmHost.LiveExports == 2);

    // Release still revokes the token, which the core did record.
    assert(ctt_graphics_release_buffer(peer->Client, &peer->Call, session, &buffer) == 0);
    __Exchange(peer);
    assert(ctt_graphics_release_buffer_result(peer->Client, &peer->Call, &status) == 0);
    assert(status == OS_EOK && g_graphicsShmHost.LiveExports == 1);
}

/** Export, retry and the rejected requests. Returns the native token. */
static GrantToken_t
__ExportChecks(
    _InOut_ struct __Peer*                       first,
    _InOut_ struct __Peer*                       second,
    _In_    const struct ctt_graphicssessionref* session,
    _In_    const struct ctt_graphicsobjectref*  buffer)
{
    struct ctt_graphicsobjectref wrongType = *buffer;
    struct sys_grant_token token;
    struct sys_grant_token reply;
    GrantToken_t native;
    uint64_t size;
    uint64_t replySize;
    uint32_t exports;

    assert(__Export(first, session, buffer, CTT_GRAPHICSVIEWACCESS_READ_WRITE, &token, &size) == OS_EOK);
    assert(__FromSysGrantToken(&token, &native) == OS_EOK);
    assert(size == TEST_BUFFER_SIZE && native.Options.Data.SHM.Length == MemoryPageSize());
    assert(native.Options.TargetType == GrantTokenTargetTypeSpecific);
    assert(native.Options.TargetGlobalHandleID == (uuid_t)getpid());
    assert(native.Options.Scope == (GrantTokenScopeRead | GrantTokenScopeWrite));

    // A lost reply is recovered with the same token, without a new export.
    exports = g_graphicsShmHost.ExportCalls;
    assert(__Export(first, session, buffer, CTT_GRAPHICSVIEWACCESS_READ_WRITE, &reply, &replySize) == OS_EOK);
    assert(__SameToken(&reply, &token) && replySize == size);

    // Rejected requests reply with an empty token and export nothing.
    assert(__Export(first, session, buffer, CTT_GRAPHICSVIEWACCESS_READ, &reply, &replySize) == OS_EPROTOCOL);
    assert(__EmptyReply(&reply, replySize));
    assert(__Export(first, session, buffer, (enum ctt_graphicsviewaccess)7, &reply, &replySize) == OS_EINVALPARAMS);
    assert(__EmptyReply(&reply, replySize));
    assert(__Export(second, session, buffer, CTT_GRAPHICSVIEWACCESS_READ, &reply, &replySize) == OS_EPERMISSIONS);
    assert(__EmptyReply(&reply, replySize));
    wrongType.Type = CTT_GRAPHICSOBJECTTYPE_CONTEXT;
    assert(__Export(first, session, &wrongType, CTT_GRAPHICSVIEWACCESS_READ, &reply, &replySize) == OS_ENOENT);
    assert(__EmptyReply(&reply, replySize));
    __TruncatedExport(first);
    assert(g_graphicsShmHost.ExportCalls == exports);
    return native;
}

// Security group of the exporter in the import case, as the display module
// would run.
#define TEST_EXPORTER_GROUP 0x4400U

/** Send open_progress and take its reply. */
static oserr_t
__OpenProgress(
    _InOut_ struct __Peer*                       peer,
    _In_    const struct ctt_graphicssessionref* session,
    _In_    const struct sys_grant_token*        imageToken,
    _Out_   struct sys_grant_token*              recordOut,
    _Out_   uint64_t*                            generationOut)
{
    oserr_t status;

    assert(ctt_graphics_open_progress(peer->Client, &peer->Call, session, imageToken) == 0);
    __Exchange(peer);
    assert(ctt_graphics_open_progress_result(peer->Client, &peer->Call, &status, recordOut, generationOut) == 0);
    return status;
}

/**
 * open_progress through the codecs, from the second peer for the first
 * peer's import: a token that the wire conversion refuses gets an empty
 * reply, a good one a read-only record token and the importer's session
 * generation, and a repeat the same token. The reader's close revokes it.
 */
static void
__OpenProgressOverWire(
    _InOut_ struct __Peer*                       reader,
    _In_    const struct ctt_graphicssessionref* readerSession,
    _In_    const struct ctt_graphicssessionref* importerSession,
    _In_    const struct sys_grant_token*        imageToken)
{
    struct sys_grant_token wire = *imageToken;
    struct sys_grant_token record;
    struct sys_grant_token again;
    GrantToken_t           native;
    uint64_t               generation;
    uint32_t               exports = g_graphicsShmHost.LiveExports;
    oserr_t                status;

    wire.version = 0;
    assert(__OpenProgress(reader, readerSession, &wire, &record, &generation) == OS_EINVALPARAMS);
    assert(__EmptyReply(&record, generation));

    assert(__OpenProgress(reader, readerSession, imageToken, &record, &generation) == OS_EOK);
    assert(generation == importerSession->Generation);
    assert(__FromSysGrantToken(&record, &native) == OS_EOK);
    assert(native.Options.Scope == GrantTokenScopeRead);
    assert(native.Options.TargetType == GrantTokenTargetTypeSpecific);
    assert(native.Options.TargetGlobalHandleID == (uuid_t)getpid());
    assert(g_graphicsShmHost.LiveExports == exports + 1U);
    assert(__OpenProgress(reader, readerSession, imageToken, &again, &generation) == OS_EOK);
    assert(__SameToken(&record, &again));

    assert(ctt_graphics_close(reader->Client, &reader->Call, readerSession) == 0);
    __Exchange(reader);
    assert(ctt_graphics_close_result(reader->Client, &reader->Call, &status) == 0);
    assert(status == OS_EOK && g_graphicsShmHost.LiveExports == exports);
}

/**
 * import_buffer through the codecs: the reply carries the buffer and the
 * token length, a token that the wire conversion refuses gets an empty
 * reply, and an imported buffer has no client view. The exporter runs as its
 * own group and shares one page with any receiver. The second peer asks for
 * the record of the import (__OpenProgressOverWire), which closes its
 * session.
 */
static void
__ImportOverWire(
    _InOut_ struct __Peer*                       peer,
    _In_    const struct ctt_graphicssessionref* session,
    _InOut_ struct __Peer*                       reader,
    _In_    const struct ctt_graphicssessionref* readerSession)
{
    struct ctt_graphicsobjectref buffer;
    struct sys_grant_token       wire;
    struct sys_grant_token       viewToken;
    GrantTokenOptions_t          options = { 0 };
    GrantToken_t                 token;
    OSHandle_t                   storage;
    size_t                       page = MemoryPageSize();
    SHM_t                        parameters = {
        .Key = NULL,
        .Flags = SHM_COMMIT | SHM_CLEAN,
        .Access = SHM_ACCESS_READ | SHM_ACCESS_WRITE,
        .Size = page
    };
    uint64_t                     size;
    uuid_t                       previous;
    oserr_t                      status;

    previous = GraphicsShmHostSwitchGroup(TEST_EXPORTER_GROUP);
    assert(SHMCreate(&parameters, &storage) == OS_EOK);
    options.ResourceType = GrantTokenResourceTypeSHM;
    options.TargetType = GrantTokenTargetTypeAny;
    options.Scope = GrantTokenScopeRead | GrantTokenScopeWrite;
    options.Data.SHM.Length = (uint32_t)page;
    assert(OSGrantTokenCreate(storage.ID, &options, &token) == OS_EOK);
    GraphicsShmHostSwitchGroup(previous);
    assert(__ToSysGrantToken(&token, &wire) == OS_EOK);

    // A token that the wire conversion refuses never reaches the core.
    wire.version = 0;
    assert(ctt_graphics_import_buffer(peer->Client, &peer->Call, session, 50, &wire) == 0);
    __Exchange(peer);
    assert(ctt_graphics_import_buffer_result(peer->Client, &peer->Call, &status, &buffer, &size) == 0);
    assert(status == OS_EINVALPARAMS && buffer.Slot == 0 && buffer.Generation == 0 && size == 0);
    assert(g_graphicsShmHost.LiveTokenAttachments == 0);

    wire.version = token.Version;
    assert(ctt_graphics_import_buffer(peer->Client, &peer->Call, session, 50, &wire) == 0);
    __Exchange(peer);
    assert(ctt_graphics_import_buffer_result(peer->Client, &peer->Call, &status, &buffer, &size) == 0);
    assert(status == OS_EOK && buffer.Type == CTT_GRAPHICSOBJECTTYPE_BUFFER && size == page);
    assert(g_graphicsShmHost.LiveTokenAttachments == 1);
    __OpenProgressOverWire(reader, readerSession, session, &wire);

    assert(__Export(peer, session, &buffer, CTT_GRAPHICSVIEWACCESS_READ, &viewToken, &size) == OS_ENOTSUPPORTED);
    assert(__EmptyReply(&viewToken, size));

    assert(ctt_graphics_release_buffer(peer->Client, &peer->Call, session, &buffer) == 0);
    __Exchange(peer);
    assert(ctt_graphics_release_buffer_result(peer->Client, &peer->Call, &status) == 0);
    assert(status == OS_EOK && g_graphicsShmHost.LiveTokenAttachments == 0);

    previous = GraphicsShmHostSwitchGroup(TEST_EXPORTER_GROUP);
    assert(OSGrantTokenRevoke(token.ControlHandleID) == OS_EOK);
    assert(SHMRelease(&storage) == OS_EOK);
    GraphicsShmHostSwitchGroup(previous);
}

int
main(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct __Peer first;
    struct __Peer second;
    struct ctt_graphicsdeviceinfo device;
    struct ctt_graphicssessionref session;
    struct ctt_graphicssessionref secondSession;
    struct ctt_graphicsobjectref buffer;
    struct GraphicsTestView view;
    struct GraphicsTestView late;
    GrantToken_t token;
    gracht_server_t* server;
    uint8_t bytes[TEST_BUFFER_SIZE];
    uint64_t features = GRAPHICS_FEATURE_BUFFERS | GRAPHICS_FEATURE_MAPPINGS | GRAPHICS_FEATURE_CLIENT_VIEWS |
        GRAPHICS_FEATURE_IMPORT | GRAPHICS_FEATURE_PROGRESS;
    oserr_t status;
    char name[80];
    int listener;
    int i;

    GraphicsShmHostReset();
    backend.Storage = __BreakableStorage();
    snprintf(name, sizeof(name), "vali-graphics-client-views-%ld", (long)getpid());
    assert(GraphicsTestCreate(&backend, 1, &service) == OS_EOK);
    server = GraphicsHostListen(name, __Connected, NULL, &listener);
    assert(GraphicsProtocolAttach(server, service, GraphicsHostAuthenticate) == OS_EOK);
    assert(GraphicsTestProtocolAttach(server, &backend, service) == OS_EOK);
    first = __Connect(name, server, listener);
    second = __Connect(name, server, listener);

    assert(ctt_graphics_get_device(first.Client, &first.Call, 0) == 0);
    __Exchange(&first);
    assert(ctt_graphics_get_device_result(first.Client, &first.Call, &status, &device) == 0);
    assert(status == OS_EOK && device.Features == features);
    session = __Open(&first, features);
    secondSession = __Open(&second, features);
    buffer = __CreateBuffer(&first, &session, 1);
    token = __ExportChecks(&first, &second, &session, &buffer);
    __UnconvertibleToken(&first, &session);
    __ImportOverWire(&first, &session, &second, &secondSession);

    // The client writes through its own mapping. The service's own read is
    // refused while the client writes, and sees the bytes afterwards.
    GraphicsTestViewSetup(&view, (uuid_t)getpid(), &token, SHM_ACCESS_READ | SHM_ACCESS_WRITE);
    assert(GraphicsTestViewBegin(&view, SHMCpuAccessWrite) == OS_EOK);
    memset(view.Bytes, 0x5a, TEST_BUFFER_SIZE);
    assert(__TestRead(&first, &session, &buffer, bytes) == OS_EBUSY);
    GraphicsTestViewEnd(&view);
    assert(__TestRead(&first, &session, &buffer, bytes) == OS_EOK);
    for (i = 0; i < (int)TEST_BUFFER_SIZE; i++) {
        assert(bytes[i] == 0x5a);
    }

    // release_buffer revokes the token. The client's mapping stays readable.
    assert(ctt_graphics_release_buffer(first.Client, &first.Call, &session, &buffer) == 0);
    __Exchange(&first);
    assert(ctt_graphics_release_buffer_result(first.Client, &first.Call, &status) == 0);
    assert(status == OS_EOK && g_graphicsShmHost.LiveExports == 0);
    assert(GraphicsTestViewAttach(&late, (uuid_t)getpid(), &token) == OS_EINVALPARAMS);
    assert(GraphicsTestViewBegin(&view, SHMCpuAccessRead) == OS_EOK);
    GraphicsTestViewExpect(&view, TEST_BUFFER_SIZE, 0x5a);
    GraphicsTestViewEnd(&view);
    GraphicsTestViewRelease(&view);

    __Disconnect(&first);
    __Disconnect(&second);
    GraphicsTestProtocolDetach(server);
    assert(GraphicsProtocolDetach(server) == OS_EOK);
    gracht_server_request_shutdown(server);
    (void)gracht_server_handle_event(server, listener, 0);
    assert(GraphicsServiceDestroy(service) == OS_EOK);
    assert(g_graphicsShmHost.LiveBuffers == 0 && g_graphicsShmHost.LiveStorage == 0);
    puts("graphics protocol client views: export, retries, rejected requests, revoke and import passed");
    return 0;
}
