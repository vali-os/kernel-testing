/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The session handle of the graphics service (stage 4 of
 * docs/display-session-end-design.md): the token in the reply of open, the
 * token of a repeated open, a closed handle that ends its session as a
 * disconnect does, an ID that names no session, an ID for a session that is
 * closing, the revoke of close, and a failed Create, revoke or encoding.
 * The requests go through the generated codecs and a real socket
 * connection. The handles and the kernel behind them are the model of
 * handle_host.h. The test plays the module's cleanup job: it gives each ID
 * the model queued to GraphicsProtocolSessionHandleClosed.
 * v3d_module_session_test.c runs the job itself.
 */
#include "backend.h"
#include "handle_host.h"
#include "test_protocol.h"
#include "transport.h"
#include "wait_fixture.h"
#include "../../modules/graphics/common/protocol_private.h"
#include <ctt_graphics_service_client.h>
#include <ctt_graphics_test_service_client.h>
#include <os/convert/grants.h>
#include <aio.h>
#include <assert.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define TEST_SIZE     64U
#define TEST_FEATURES (GRAPHICS_FEATURE_BUFFERS | GRAPHICS_FEATURE_MAPPINGS)

// Lines logged so far (testing/fence_test_logging.c).
extern atomic_uint g_fenceLogCalls;

/** The service under test and its server. */
struct __Fixture {
    struct GraphicsTestBackend Backend;
    struct GraphicsService*    Service;
    gracht_server_t*           Server;
    int                        Listener;
    char                       Name[80];
};

/**
 * One client.
 * Token: The token of the last reply of open.
 * Handle: The reference the client imported, or UUID_INVALID.
 * ResourceId: The resource behind it.
 */
struct __Peer {
    gracht_client_t*              Client;
    gracht_conn_t                 Endpoint;
    struct ctt_graphicssessionref Session;
    struct sys_grant_token        Token;
    uuid_t                        Handle;
    uuid_t                        ResourceId;
    struct ctt_graphicsobjectref  Context;
    struct ctt_graphicsobjectref  Buffer;
};

static gracht_conn_t g_accepted;

static void
__Connected(
    _In_    gracht_conn_t endpoint)
{
    g_accepted = endpoint;
}

static uuid_t
__ClientGroup(void)
{
    return (uuid_t)getpid();
}

static void
__Start(
    _Out_   struct __Fixture* fixture)
{
    static uint32_t starts;

    memset(fixture, 0, sizeof(*fixture));
    snprintf(fixture->Name, sizeof(fixture->Name), "vali-graphics-handles-%ld-%u", (long)getpid(), starts++);
    assert(GraphicsTestCreate(&fixture->Backend, 401, &fixture->Service) == OS_EOK);
    fixture->Server = GraphicsHostListen(fixture->Name, __Connected, NULL, &fixture->Listener);
    assert(GraphicsProtocolSessionHandleClosed(fixture->Server, 1) == OS_ENOENT);
    assert(GraphicsProtocolAttach(fixture->Server, fixture->Service, GraphicsHostAuthenticate) == OS_EOK);
    assert(GraphicsTestProtocolAttach(fixture->Server, &fixture->Backend, fixture->Service) == OS_EOK);
}

/** Stops the service. The model then checks that every token was revoked once. */
static void
__Stop(
    _InOut_ struct __Fixture* fixture)
{
    GraphicsTestProtocolDetach(fixture->Server);
    assert(GraphicsProtocolDetach(fixture->Server) == OS_EOK);
    gracht_server_request_shutdown(fixture->Server);
    (void)gracht_server_handle_event(fixture->Server, fixture->Listener, 0);
    GraphicsTestDestroy(fixture->Service, &fixture->Backend);
    GraphicsHandleHostReset();
}

static void
__Connect(
    _In_    struct __Fixture* fixture,
    _Out_   struct __Peer*    peer)
{
    memset(peer, 0, sizeof(*peer));
    peer->Client = GraphicsHostConnect(fixture->Name);
    assert(gracht_server_handle_event(fixture->Server, fixture->Listener, 0) == 0);
    peer->Endpoint = g_accepted;
}

static void
__Disconnect(
    _In_    struct __Fixture* fixture,
    _InOut_ struct __Peer*    peer)
{
    gracht_aio_event_t events[8];
    bool               disconnected = false;
    int                count;
    int                i;

    gracht_client_shutdown(peer->Client);
    while (!disconnected) {
        count = epoll_wait(gracht_server_get_aio_handle(fixture->Server), events, 8, 1000);
        assert(count > 0);
        for (i = 0; i < count; i++) {
            if (events[i].data.fd == peer->Endpoint && (events[i].events & GRACHT_AIO_EVENT_DISCONNECT)) {
                disconnected = true;
            }
            assert(gracht_server_handle_event(fixture->Server, events[i].data.fd, events[i].events) == 0);
        }
    }
}

static void
__Exchange(
    _In_    struct __Fixture*              fixture,
    _InOut_ struct __Peer*                 peer,
    _InOut_ struct gracht_message_context* call)
{
    assert(gracht_server_handle_event(fixture->Server, peer->Endpoint, 0) == 0);
    assert(gracht_client_await(peer->Client, call, GRACHT_AWAIT_ALL) == 0);
}

/** open. The outputs of an error answer must be zero. */
static oserr_t
__Open(
    _In_    struct __Fixture* fixture,
    _InOut_ struct __Peer*    peer,
    _In_    uuid_t            deviceId,
    _In_    uint32_t          version,
    _In_    uint64_t          features)
{
    static const struct sys_grant_token noToken = { 0 };
    struct gracht_message_context       call = { 0 };
    oserr_t                             status;

    assert(ctt_graphics_open(peer->Client, &call, deviceId, version, features) == 0);
    __Exchange(fixture, peer, &call);
    assert(ctt_graphics_open_result(peer->Client, &call, &status, &peer->Session, &peer->Token) == 0);
    if (status != OS_EOK) {
        assert(peer->Session.Slot == 0 && peer->Session.Generation == 0);
        assert(memcmp(&peer->Token, &noToken, sizeof(noToken)) == 0);
    }
    return status;
}

static oserr_t
__OpenUsual(
    _In_    struct __Fixture* fixture,
    _InOut_ struct __Peer*    peer)
{
    return __Open(fixture, peer, 1, GRAPHICS_COMMON_VERSION, TEST_FEATURES);
}

static oserr_t
__Close(
    _In_    struct __Fixture* fixture,
    _InOut_ struct __Peer*    peer)
{
    struct gracht_message_context call = { 0 };
    oserr_t                       status;

    assert(ctt_graphics_close(peer->Client, &call, &peer->Session) == 0);
    __Exchange(fixture, peer, &call);
    assert(ctt_graphics_close_result(peer->Client, &call, &status) == 0);
    return status;
}

static oserr_t
__Query(
    _In_    struct __Fixture*           fixture,
    _InOut_ struct __Peer*              peer,
    _Out_   struct ctt_graphicssessioninfo* infoOut)
{
    struct gracht_message_context call = { 0 };
    oserr_t                       status;

    assert(ctt_graphics_query_session(peer->Client, &call, &peer->Session) == 0);
    __Exchange(fixture, peer, &call);
    assert(ctt_graphics_query_session_result(peer->Client, &call, &status, infoOut) == 0);
    return status;
}

/** What the client does with the token of open. */
static oserr_t
__Import(
    _InOut_ struct __Peer* peer)
{
    GrantToken_t token;
    uuid_t       reference;
    oserr_t      status;

    assert(__FromSysGrantToken(&peer->Token, &token) == OS_EOK);
    status = GraphicsHandleHostImport(__ClientGroup(), &token, &reference);
    if (status == OS_EOK) {
        peer->Handle = reference;
    }
    return status;
}

/** Opens a session and imports its handle. */
static void
__OpenAndImport(
    _In_    struct __Fixture* fixture,
    _InOut_ struct __Peer*    peer)
{
    assert(__OpenUsual(fixture, peer) == OS_EOK);
    peer->ResourceId = GraphicsHandleHostLast()->ID;
    assert(__Import(peer) == OS_EOK);
    assert(peer->Handle != peer->ResourceId);
}

/** Gives every queued ID to the service, each with the expected answer. */
static uint32_t
__Deliver(
    _In_    struct __Fixture* fixture,
    _In_    oserr_t           expected)
{
    uint32_t count = 0;
    uuid_t   resourceId;

    while (GraphicsHandleHostRead(&resourceId, 1) != 0) {
        assert(GraphicsProtocolSessionHandleClosed(fixture->Server, resourceId) == expected);
        count++;
    }
    return count;
}

/** The end of the client's process, for its session handle. */
static void
__EndClient(
    _In_    struct __Fixture* fixture,
    _InOut_ struct __Peer*    peer,
    _In_    oserr_t           expected)
{
    assert(GraphicsHandleHostClose(__ClientGroup(), peer->Handle) == OS_EOK);
    peer->Handle = UUID_INVALID;
    assert(__Deliver(fixture, expected) == 1);
}

/** Creates a context, a buffer and its mapping. */
static void
__Populate(
    _In_    struct __Fixture* fixture,
    _InOut_ struct __Peer*    peer)
{
    struct gracht_message_context  call = { 0 };
    struct ctt_graphicsobjectref   mapping;
    struct ctt_graphicsmappinginfo info;
    oserr_t                        status;

    assert(ctt_graphics_create_context(peer->Client, &call, &peer->Session, 1, 0) == 0);
    __Exchange(fixture, peer, &call);
    assert(ctt_graphics_create_context_result(peer->Client, &call, &status, &peer->Context) == 0);
    assert(status == OS_EOK);
    assert(ctt_graphics_create_buffer(peer->Client, &call, &peer->Session, 1, TEST_SIZE) == 0);
    __Exchange(fixture, peer, &call);
    assert(ctt_graphics_create_buffer_result(peer->Client, &call, &status, &peer->Buffer) == 0);
    assert(status == OS_EOK);
    assert(ctt_graphics_create_mapping(peer->Client, &call, &peer->Session, 1, &peer->Buffer) == 0);
    __Exchange(fixture, peer, &call);
    assert(ctt_graphics_create_mapping_result(peer->Client, &call, &status, &mapping, &info) == 0);
    assert(status == OS_EOK);
}

/** Sends a job of delay ticks on the client's buffer. */
static struct ctt_graphicsobjectref
__Fill(
    _In_    struct __Fixture* fixture,
    _InOut_ struct __Peer*    peer,
    _In_    uint64_t          requestId,
    _In_    uint32_t          delay)
{
    struct gracht_message_context call = { 0 };
    struct ctt_graphicsobjectref  none = { 0 };
    struct ctt_graphicsobjectref  completion;
    oserr_t                       status;

    assert(ctt_graphics_test_fill(peer->Client, &call, &peer->Session, requestId, &peer->Context,
        &peer->Buffer, 0, TEST_SIZE, 0x5a, delay, &none) == 0);
    __Exchange(fixture, peer, &call);
    assert(ctt_graphics_test_fill_result(peer->Client, &call, &status, &completion) == 0);
    assert(status == OS_EOK);
    return completion;
}

static bool
__NothingArrived(
    _In_    const struct __Peer* peer)
{
    struct pollfd descriptor = { .fd = gracht_client_iod(peer->Client), .events = POLLIN };

    return poll(&descriptor, 1, 0) == 0;
}

/** A service without the handle calls is not created. */
static void
__CallsAreRequired(void)
{
    struct GraphicsDeviceInfo       info = {
        .DeviceId = 1, .DeviceGeneration = 1, .Backend = GraphicsBackendTest, .MaxSessions = 1,
        .MaxContextsPerSession = 1
    };
    struct GraphicsBackend          backend = { .Contexts = &g_graphicsTestContexts };
    struct GraphicsSessionHandleOps handles = *GraphicsHandleHostOps();
    struct GraphicsService*         service = NULL;

    assert(GraphicsServiceCreate(&info, &backend, NULL, &service) == OS_EINVALPARAMS);
    handles.Create = NULL;
    assert(GraphicsServiceCreate(&info, &backend, &handles, &service) == OS_EINVALPARAMS);
    handles = *GraphicsHandleHostOps();
    handles.Revoke = NULL;
    assert(GraphicsServiceCreate(&info, &backend, &handles, &service) == OS_EINVALPARAMS);
    assert(service == NULL);
    handles = *GraphicsHandleHostOps();
    assert(GraphicsServiceCreate(&info, &backend, &handles, &service) == OS_EOK);
    assert(GraphicsServiceDestroy(service) == OS_EOK);
}

/**
 * Every open makes one handle with a token that only the caller's group can
 * import, once. A repeated open makes none and returns the same token. A
 * refused open makes none and returns none.
 */
static void
__OpenGivesHandle(void)
{
    struct __Fixture                   fixture;
    struct __Peer                      first;
    struct __Peer                      second;
    struct __Peer                      third;
    struct ctt_graphicssessionref      session;
    struct ctt_graphicssessioninfo     info;
    struct sys_grant_token             wire;
    struct sys_grant_token             secondWire;
    struct GraphicsHandleHostResource* resource;
    GrantToken_t                       token;
    uuid_t                             reference;

    __Start(&fixture);
    __Connect(&fixture, &first);
    __Connect(&fixture, &second);
    __Connect(&fixture, &third);

    // Refused opens. Version 1 has another reply layout.
    assert(__Open(&fixture, &first, 2, GRAPHICS_COMMON_VERSION, 0) == OS_ENOENT);
    assert(__Open(&fixture, &first, 1, 1, 0) == OS_ENOTSUPPORTED);
    assert(__Open(&fixture, &first, 1, GRAPHICS_COMMON_VERSION + 1U, 0) == OS_ENOTSUPPORTED);
    assert(__Open(&fixture, &first, 1, GRAPHICS_COMMON_VERSION, UINT64_C(1) << 40) == OS_ENOTSUPPORTED);
    assert(g_graphicsHandleHost.Creates == 0);

    // The reply carries the token the module made, for the caller's group.
    assert(__OpenUsual(&fixture, &first) == OS_EOK);
    assert(g_graphicsHandleHost.Creates == 1);
    resource = GraphicsHandleHostLast();
    assert(__FromSysGrantToken(&first.Token, &token) == OS_EOK);
    assert(token.ExportGlobalHandleID == resource->Value.ExportGlobalHandleID);
    assert(token.Options.ResourceType == GrantTokenResourceTypeProvider);
    assert(token.Options.TargetType == GrantTokenTargetTypeSpecific);
    assert(token.Options.TargetGlobalHandleID == __ClientGroup());
    assert(token.Options.Flags == GrantTokenFlagsSingleUse);

    // A repeat before the import: the same session and token.
    session = first.Session;
    wire = first.Token;
    assert(__OpenUsual(&fixture, &first) == OS_EOK);
    assert(first.Session.Slot == session.Slot && first.Session.Generation == session.Generation);
    assert(memcmp(&first.Token, &wire, sizeof(wire)) == 0);

    // Another group cannot import it. The client can, once. A repeat after
    // the import returns the token as well, whose second import fails and
    // leaves the handle as it is.
    assert(GraphicsHandleHostImport(__ClientGroup() + 1U, &token, &reference) == OS_EPERMISSIONS);
    assert(__Import(&first) == OS_EOK);
    first.ResourceId = resource->ID;
    assert(__OpenUsual(&fixture, &first) == OS_EOK);
    assert(memcmp(&first.Token, &wire, sizeof(wire)) == 0);
    assert(__Import(&first) == OS_ECANCELLED);
    assert(g_graphicsHandleHost.Creates == 1 && g_graphicsHandleHost.LiveReferences == 1);
    assert(__Query(&fixture, &first, &info) == OS_EOK);

    // Another session gets another handle. A full table makes none.
    assert(__OpenUsual(&fixture, &second) == OS_EOK);
    assert(g_graphicsHandleHost.Creates == 2 && second.Token.export_id != wire.export_id);
    assert(second.Token.export_id == GraphicsHandleHostLast()->Value.ExportGlobalHandleID);

    // With two sessions open, a repeat gives each caller its own session and
    // token, also the one that is not in the first slot.
    session = second.Session;
    secondWire = second.Token;
    assert(session.Slot == 2);
    assert(__OpenUsual(&fixture, &second) == OS_EOK);
    assert(second.Session.Slot == session.Slot && second.Session.Generation == session.Generation);
    assert(memcmp(&second.Token, &secondWire, sizeof(secondWire)) == 0);
    assert(__OpenUsual(&fixture, &first) == OS_EOK);
    assert(first.Session.Slot == 1 && memcmp(&first.Token, &wire, sizeof(wire)) == 0);
    assert(g_graphicsHandleHost.Creates == 2);
    assert(__OpenUsual(&fixture, &third) == OS_EBUSY);
    assert(g_graphicsHandleHost.Creates == 2);

    // The client closes its session first, then its handle. The ID names no
    // session any more, which is no error.
    assert(__Close(&fixture, &first) == OS_EOK);
    __EndClient(&fixture, &first, OS_ENOENT);
    assert(__Close(&fixture, &second) == OS_EOK);
    assert(__Deliver(&fixture, OS_ENOENT) == 1);
    __Disconnect(&fixture, &first);
    __Disconnect(&fixture, &second);
    __Disconnect(&fixture, &third);
    __Stop(&fixture);
}

/**
 * A closed handle ends its session as a disconnect does: no more work is
 * accepted, the pending waits end without a reply and their requests are
 * freed, the jobs drain, and then every object is gone and the token is
 * revoked. Other sessions stay as they are.
 */
static void
__ClosedHandleEndsSession(void)
{
    struct __Fixture                   fixture;
    struct __Peer                      dead;
    struct __Peer                      other;
    struct gracht_message_context      waits[2] = { 0 };
    struct ctt_graphicsobjectref       completion;
    struct ctt_graphicssessioninfo     info;
    struct GraphicsHandleHostResource* resource;
    uint32_t                           i;

    __Start(&fixture);
    __Connect(&fixture, &dead);
    __Connect(&fixture, &other);
    __OpenAndImport(&fixture, &dead);
    __OpenAndImport(&fixture, &other);
    __Populate(&fixture, &dead);
    __Populate(&fixture, &other);
    resource = GraphicsHandleHostFind(dead.ResourceId);

    completion = __Fill(&fixture, &dead, 1, 5);
    assert(ctt_graphics_wait_completion(dead.Client, &waits[0], &dead.Session, &completion,
        GRAPHICS_WAIT_NO_DEADLINE) == 0);
    assert(gracht_server_handle_event(fixture.Server, dead.Endpoint, 0) == 0);
    assert(ctt_graphics_wait_buffer(dead.Client, &waits[1], &dead.Session, &dead.Buffer,
        GRAPHICS_WAIT_NO_DEADLINE) == 0);
    assert(gracht_server_handle_event(fixture.Server, dead.Endpoint, 0) == 0);
    assert(GraphicsWaitRepliesHeld() == 2 && GraphicsTestUsedWaits(fixture.Service) == 2);

    // The job still runs, so the session closes, and its token stays until
    // it has closed.
    __EndClient(&fixture, &dead, OS_EBUSY);
    assert(__NothingArrived(&dead));
    assert(GraphicsWaitRepliesHeld() == 0 && GraphicsTestUsedWaits(fixture.Service) == 0);
    assert(resource->RevokeCalls == 0);
    assert(__Query(&fixture, &dead, &info) == OS_EOK && info.Closing == 1);
    assert(__OpenUsual(&fixture, &dead) == OS_EBUSY);
    assert(fixture.Backend.Memory.LiveBuffers == 2 && fixture.Backend.Execution.LiveJobs == 1);

    // Progress ends it without its client, as it does for a disconnect.
    for (i = 0; i < 16 && resource->RevokeCalls == 0; i++) {
        (void)GraphicsTestProtocolAdvance(1);
    }
    assert(resource->RevokeCalls == 1 && resource->Token == GraphicsHandleHostTokenGone);
    assert(fixture.Backend.Memory.LiveBuffers == 1 && fixture.Backend.Gpu.LiveMappings == 1);
    assert(fixture.Backend.LiveContexts == 1 && fixture.Backend.Execution.LiveJobs == 0);
    assert(__NothingArrived(&dead));

    // The other session was not touched.
    assert(__Query(&fixture, &other, &info) == OS_EOK && info.Closing == 0 && info.ContextCount == 1);

    // The same connection opens a new session in the same slot. The old ID
    // must not reach it.
    __OpenAndImport(&fixture, &dead);
    assert(GraphicsProtocolSessionHandleClosed(fixture.Server, resource->ID) == OS_ENOENT);
    assert(__Query(&fixture, &dead, &info) == OS_EOK && info.Closing == 0);

    // A session without jobs ends at once.
    __Populate(&fixture, &dead);
    __EndClient(&fixture, &dead, OS_EOK);
    assert(__Query(&fixture, &dead, &info) == OS_ENOENT);
    assert(fixture.Backend.Memory.LiveBuffers == 1 && fixture.Backend.LiveContexts == 1);

    // IDs of no session change nothing and log nothing.
    i = atomic_load(&g_fenceLogCalls);
    assert(GraphicsProtocolSessionHandleClosed(fixture.Server, UUID_INVALID) == OS_ENOENT);
    assert(GraphicsProtocolSessionHandleClosed(fixture.Server, 1) == OS_ENOENT);
    assert(GraphicsProtocolSessionHandleClosed(NULL, other.ResourceId) == OS_ENOENT);
    assert(atomic_load(&g_fenceLogCalls) == i);
    assert(__Query(&fixture, &other, &info) == OS_EOK && info.Closing == 0);

    assert(__Close(&fixture, &other) == OS_EOK);
    __EndClient(&fixture, &other, OS_ENOENT);
    __Disconnect(&fixture, &dead);
    __Disconnect(&fixture, &other);
    __Stop(&fixture);
}

/**
 * The ID of a session that is closing already: it stays closing while its
 * job runs, and the client's end changes nothing else. The answer is about
 * that session, also when another one cannot be collected.
 */
static void
__ClosingSession(void)
{
    struct __Fixture                   fixture;
    struct __Peer                      busy;
    struct __Peer                      idle;
    struct GraphicsHandleHostResource* resource;
    uint32_t                           i;

    __Start(&fixture);
    __Connect(&fixture, &busy);
    __Connect(&fixture, &idle);
    __OpenAndImport(&fixture, &busy);
    __OpenAndImport(&fixture, &idle);
    __Populate(&fixture, &busy);
    resource = GraphicsHandleHostFind(busy.ResourceId);
    (void)__Fill(&fixture, &busy, 1, 5);
    assert(__Close(&fixture, &busy) == OS_EBUSY);
    __EndClient(&fixture, &busy, OS_EBUSY);
    assert(resource->RevokeCalls == 0);

    // The busy session keeps collect from succeeding, but this one is gone.
    __EndClient(&fixture, &idle, OS_EOK);
    for (i = 0; i < 16 && resource->RevokeCalls == 0; i++) {
        (void)GraphicsTestProtocolAdvance(1);
    }
    assert(resource->RevokeCalls == 1 && fixture.Backend.Memory.LiveBuffers == 0);
    assert(GraphicsProtocolSessionHandleClosed(fixture.Server, busy.ResourceId) == OS_ENOENT);
    __Disconnect(&fixture, &busy);
    __Disconnect(&fixture, &idle);
    __Stop(&fixture);
}

/**
 * close revokes the token once. A token that was never imported cannot be
 * imported after that, and its resource is reported and names no session. An
 * imported handle stays with the client. A disconnect and the end of the
 * service revoke as well.
 */
static void
__CloseRevokes(void)
{
    struct __Fixture                   fixture;
    struct __Peer                      peer;
    struct __Peer                      left;
    struct GraphicsHandleHostResource* resource;

    __Start(&fixture);
    __Connect(&fixture, &peer);
    __Connect(&fixture, &left);

    // Never imported.
    assert(__OpenUsual(&fixture, &peer) == OS_EOK);
    resource = GraphicsHandleHostLast();
    assert(resource->RevokeCalls == 0 && GraphicsHandleHostPending() == 0);
    assert(__Close(&fixture, &peer) == OS_EOK);
    assert(resource->RevokeCalls == 1 && resource->Token == GraphicsHandleHostTokenGone);
    assert(resource->State == GraphicsHandleHostResourceQueued);
    assert(__Import(&peer) == OS_EINVALPARAMS);
    assert(__Deliver(&fixture, OS_ENOENT) == 1);

    // Imported: the revoke only frees the used token.
    __OpenAndImport(&fixture, &peer);
    resource = GraphicsHandleHostFind(peer.ResourceId);
    assert(__Close(&fixture, &peer) == OS_EOK);
    assert(resource->RevokeCalls == 1 && resource->State == GraphicsHandleHostResourceLive);
    assert(__Deliver(&fixture, OS_ENOENT) == 0);
    __EndClient(&fixture, &peer, OS_ENOENT);
    assert(resource->RevokeCalls == 1);

    // A disconnect.
    assert(__OpenUsual(&fixture, &peer) == OS_EOK);
    resource = GraphicsHandleHostLast();
    __Disconnect(&fixture, &peer);
    assert(resource->RevokeCalls == 1);
    assert(__Deliver(&fixture, OS_ENOENT) == 1);

    // The end of the service. __Stop checks the revoke.
    __OpenAndImport(&fixture, &left);
    GraphicsTestProtocolDetach(fixture.Server);
    assert(GraphicsProtocolDetach(fixture.Server) == OS_EOK);
    assert(GraphicsProtocolSessionHandleClosed(fixture.Server, left.ResourceId) == OS_ENOENT);
    gracht_client_shutdown(left.Client);
    gracht_server_request_shutdown(fixture.Server);
    (void)gracht_server_handle_event(fixture.Server, fixture.Listener, 0);
    GraphicsTestDestroy(fixture.Service, &fixture.Backend);
    assert(GraphicsHandleHostFind(left.ResourceId)->RevokeCalls == 1);
    assert(GraphicsHandleHostClose(__ClientGroup(), left.Handle) == OS_EOK);
    GraphicsHandleHostReset();
}

/**
 * A failing Create fails the open and leaves no session. A token that cannot
 * be encoded fails the open and closes the session again. A failing revoke is
 * logged, and the session ends all the same.
 */
static void
__Failures(void)
{
    struct __Fixture                   fixture;
    struct __Peer                      peer;
    struct ctt_graphicssessioninfo     info;
    struct GraphicsHandleHostResource* resource;
    uint32_t                           lines;

    __Start(&fixture);
    __Connect(&fixture, &peer);

    lines = atomic_load(&g_fenceLogCalls);
    g_graphicsHandleHost.FailCreate = OS_EOOM;
    assert(__OpenUsual(&fixture, &peer) == OS_EOOM);
    assert(atomic_load(&g_fenceLogCalls) == lines + 1);
    assert(__OpenUsual(&fixture, &peer) == OS_EOK);
    assert(peer.Session.Slot == 1 && peer.Session.Generation == 1);
    assert(__Close(&fixture, &peer) == OS_EOK);
    assert(__Deliver(&fixture, OS_ENOENT) == 1);

    lines = atomic_load(&g_fenceLogCalls);
    g_graphicsHandleHost.BadToken = true;
    assert(__OpenUsual(&fixture, &peer) != OS_EOK);
    assert(atomic_load(&g_fenceLogCalls) == lines + 1);
    resource = GraphicsHandleHostLast();
    assert(resource->RevokeCalls == 1 && resource->Token == GraphicsHandleHostTokenGone);
    assert(__Deliver(&fixture, OS_ENOENT) == 1);

    // The failed open left a free slot, so the next one makes a new session.
    __OpenAndImport(&fixture, &peer);
    assert(peer.Session.Slot == 1 && peer.Session.Generation == 3);
    resource = GraphicsHandleHostFind(peer.ResourceId);
    lines = atomic_load(&g_fenceLogCalls);
    g_graphicsHandleHost.FailRevoke = OS_EUNKNOWN;
    assert(__Close(&fixture, &peer) == OS_EOK);
    assert(atomic_load(&g_fenceLogCalls) == lines + 1 && resource->RevokeCalls == 1);
    assert(__Query(&fixture, &peer, &info) == OS_ENOENT);

    // The core tries a revoke only once. The model keeps the token, which the
    // kernel ends with the process, so the test ends it for the final check.
    assert(resource->Token == GraphicsHandleHostTokenUsed);
    resource->Token = GraphicsHandleHostTokenGone;
    __EndClient(&fixture, &peer, OS_ENOENT);
    __Disconnect(&fixture, &peer);
    __Stop(&fixture);
}

int
main(void)
{
    __CallsAreRequired();
    __OpenGivesHandle();
    __ClosedHandleEndsSession();
    __ClosingSession();
    __CloseRevokes();
    __Failures();
    puts("graphics session handles: open, a closed handle, unknown IDs, closing sessions, revokes and "
         "failures passed");
    return 0;
}
