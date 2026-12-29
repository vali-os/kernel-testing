/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "v3d_double.h"
#include "transport.h"
#include "test_protocol.h"
#include <ddk/graphics/protocol_v3d.h>
#include <graphics/v3d_protocol.h>
#include <ddk/graphics/wait.h>
#include <ctt_graphics_service_client.h>
#include <ctt_graphics_v3d_service_client.h>
#include <aio.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static gracht_conn_t g_accepted;
// Counts servers, so each one listens on a name of its own.
static uint32_t g_servers;

/** One client connection, its accepted endpoint and its session. */
struct __Peer {
    gracht_client_t*              Client;
    gracht_conn_t                 Endpoint;
    struct ctt_graphicssessionref Session;
};

/** A server with a V3D core and, unless left out, its extension. */
struct __Server {
    struct GraphicsV3dDouble Device;
    struct GraphicsService*  Service;
    struct GraphicsV3d*      Extension;
    gracht_server_t*         Server;
    int                      Listener;
    char                     Name[80];
};

// Room in each list of a wire job. Far more than any service allows, so a
// list that is too long would also overrun the service's own copy of it.
#define __WIRE_LIST_ENTRIES 96U

/** A wire command list together with the arrays it points to. Do not copy it. */
struct __WireJob {
    struct ctt_graphicsv3daccess      Accesses[__WIRE_LIST_ENTRIES];
    struct ctt_graphicsobjectref      BinningDependencies[__WIRE_LIST_ENTRIES];
    struct ctt_graphicsobjectref      RenderingDependencies[__WIRE_LIST_ENTRIES];
    struct ctt_graphicsv3dcommandlist Commands;
};

static void
__Connected(
    _In_    gracht_conn_t endpoint)
{
    g_accepted = endpoint;
}

static void
__Exchange(
    _In_    struct __Server*               server,
    _In_    struct __Peer*                 peer,
    _InOut_ struct gracht_message_context* call)
{
    assert(gracht_server_handle_event(server->Server, peer->Endpoint, 0) == 0);
    assert(gracht_client_await(peer->Client, call, GRACHT_AWAIT_ALL) == 0);
}

/**
 * @brief Start a server for a double of the given GPU.
 * @param attachExtension Create the extension and attach it to the protocol.
 */
static void
__StartServer(
    _Out_   struct __Server*          server,
    _In_    enum GraphicsV3dDoubleGpu gpu,
    _In_    bool                      attachExtension)
{
    struct GraphicsV3dHardware hardware;

    memset(server, 0, sizeof(*server));
    server->Device.Gpu = gpu;
    server->Device.JobTicks = 3;
    GraphicsV3dDoubleCreateService(&server->Device, 51, &server->Service);
    snprintf(server->Name, sizeof(server->Name), "vali-graphics-v3d-%ld-%u", (long)getpid(), g_servers++);
    server->Server = GraphicsHostListen(server->Name, __Connected, NULL, &server->Listener);
    hardware = GraphicsV3dDoubleHardware(&server->Device);
    assert(GraphicsV3dCreate(&hardware, &server->Extension) == OS_EOK);

    // The extension needs an attached common protocol first.
    assert(GraphicsV3dProtocolAttach(server->Server, server->Extension) == OS_ENOENT);
    assert(GraphicsProtocolAttach(server->Server, server->Service, GraphicsHostAuthenticate) == OS_EOK);
    assert(GraphicsTestProtocolAttach(server->Server, &server->Device.Test, server->Service) == OS_EOK);
    if (attachExtension) {
        assert(GraphicsV3dProtocolAttach(server->Server, server->Extension) == OS_EOK);
        assert(GraphicsV3dProtocolAttach(server->Server, server->Extension) == OS_EBUSY);
    }
}

static void
__StopServer(
    _InOut_ struct __Server* server)
{
    GraphicsTestProtocolDetach(server->Server);
    assert(GraphicsProtocolDetach(server->Server) == OS_EOK);
    gracht_server_request_shutdown(server->Server);
    (void)gracht_server_handle_event(server->Server, server->Listener, 0);
    GraphicsTestDestroy(server->Service, &server->Device.Test);
    GraphicsV3dDestroy(server->Extension);
}

static void
__Connect(
    _In_    struct __Server* server,
    _Out_   struct __Peer*   peer)
{
    struct gracht_message_context call = { 0 };
    oserr_t                       status;

    peer->Client = GraphicsHostConnect(server->Name);
    assert(gracht_server_handle_event(server->Server, server->Listener, 0) == 0);
    peer->Endpoint = g_accepted;
    assert(ctt_graphics_open(peer->Client, &call, 1, GRAPHICS_COMMON_VERSION, 0) == 0);
    __Exchange(server, peer, &call);
    assert(ctt_graphics_open_result(peer->Client, &call, &status, &peer->Session,
        &(struct sys_grant_token) { 0 }) == 0);
    assert(status == OS_EOK);
}

static void
__Disconnect(
    _In_    struct __Server* server,
    _InOut_ struct __Peer*   peer)
{
    gracht_aio_event_t events[8];
    bool               disconnected = false;
    int                count;
    int                i;

    gracht_client_shutdown(peer->Client);
    // Reading an empty stream alone does not deliver Gracht's hangup event.
    // Observe the epoll flags, as the server loop of a module does.
    while (!disconnected) {
        count = epoll_wait(gracht_server_get_aio_handle(server->Server), events, 8, 1000);
        assert(count > 0);
        for (i = 0; i < count; i++) {
            if (events[i].data.fd == peer->Endpoint &&
                (events[i].events & GRACHT_AIO_EVENT_DISCONNECT)) {
                disconnected = true;
            }
            assert(gracht_server_handle_event(server->Server, events[i].data.fd, events[i].events) == 0);
        }
    }
}

static void
__ExpectDevice(
    _In_    struct __Server* server,
    _In_    struct __Peer*   peer,
    _In_    uint32_t         extensionVersion)
{
    struct gracht_message_context call = { 0 };
    struct ctt_graphicsdeviceinfo device;
    oserr_t                       status;

    assert(ctt_graphics_get_device(peer->Client, &call, 0) == 0);
    __Exchange(server, peer, &call);
    assert(ctt_graphics_get_device_result(peer->Client, &call, &status, &device) == 0);
    assert(status == OS_EOK && device.Backend == CTT_GRAPHICSBACKEND_V3D);
    assert(device.ExtensionVersion == extensionVersion);
}

static oserr_t
__Describe(
    _In_    struct __Server*                     server,
    _In_    struct __Peer*                       peer,
    _In_    const struct ctt_graphicssessionref* session,
    _In_    uint32_t                             version,
    _Out_   struct ctt_graphicsv3dinfo*          infoOut)
{
    struct gracht_message_context call = { 0 };
    oserr_t                       status;

    assert(ctt_graphics_v3d_describe_gpu(peer->Client, &call, session, version) == 0);
    __Exchange(server, peer, &call);
    assert(ctt_graphics_v3d_describe_gpu_result(peer->Client, &call, &status, infoOut) == 0);
    return status;
}

static void
__ExpectEmptyInfo(
    _In_    const struct ctt_graphicsv3dinfo* info)
{
    struct ctt_graphicsv3dinfo empty = { 0 };

    assert(memcmp(info, &empty, sizeof(empty)) == 0);
}

static oserr_t
__Submit(
    _In_    struct __Server*                     server,
    _In_    struct __Peer*                       peer,
    _In_    const struct ctt_graphicssessionref* session,
    _In_    uint32_t                             version,
    _In_    const struct ctt_graphicsobjectref*  context,
    _In_    uint64_t                             requestId,
    _In_    const struct __WireJob*              job,
    _Out_   struct ctt_graphicsobjectref*        completionOut)
{
    struct gracht_message_context call = { 0 };
    oserr_t                       status;

    assert(ctt_graphics_v3d_submit_cl(peer->Client, &call, session, version, context,
        requestId, &job->Commands) == 0);
    __Exchange(server, peer, &call);
    assert(ctt_graphics_v3d_submit_cl_result(peer->Client, &call, &status, completionOut) == 0);
    return status;
}

/** The identity of either GPU reaches the client unchanged, with the features. */
static void
__DescribeThroughWire(
    _In_    enum GraphicsV3dDoubleGpu gpu)
{
    const struct GraphicsV3dIdentity* identity = GraphicsV3dDoubleIdentity(gpu);
    struct __Server                   server;
    struct __Peer                     peer;
    struct __Peer                     other;
    struct ctt_graphicsv3dinfo        info;

    __StartServer(&server, gpu, true);
    __Connect(&server, &peer);
    __Connect(&server, &other);
    __ExpectDevice(&server, &peer, GRAPHICS_V3D_VERSION);

    assert(__Describe(&server, &peer, &peer.Session, 1, &info) == OS_EOK);
    assert(info.UifConfig == identity->UifConfig);
    assert(info.HubIdent1 == identity->HubIdent1 && info.HubIdent2 == identity->HubIdent2);
    assert(info.HubIdent3 == identity->HubIdent3);
    assert(info.Core0Ident0 == identity->Core0Ident0 && info.Core0Ident1 == identity->Core0Ident1);
    assert(info.Core0Ident2 == identity->Core0Ident2);
    assert(info.Features == (GRAPHICS_V3D_FEATURE_COMMAND_LISTS | GRAPHICS_V3D_FEATURE_SESSION_JOBS));

    // Another version, and a session of another client, get an empty answer.
    // The session is checked before the version.
    assert(__Describe(&server, &peer, &peer.Session, 2, &info) == OS_ENOTSUPPORTED);
    __ExpectEmptyInfo(&info);
    assert(__Describe(&server, &peer, &peer.Session, 0, &info) == OS_ENOTSUPPORTED);
    __ExpectEmptyInfo(&info);
    assert(__Describe(&server, &peer, &other.Session, 2, &info) == OS_EPERMISSIONS);
    __ExpectEmptyInfo(&info);
    __Disconnect(&server, &peer);
    __Disconnect(&server, &other);
    __StopServer(&server);
}

static struct ctt_graphicsobjectref
__CreateContext(
    _In_    struct __Server* server,
    _In_    struct __Peer*   peer)
{
    struct gracht_message_context call = { 0 };
    struct ctt_graphicsobjectref  context;
    oserr_t                       status;

    assert(ctt_graphics_create_context(peer->Client, &call, &peer->Session, 1, 0) == 0);
    __Exchange(server, peer, &call);
    assert(ctt_graphics_create_context_result(peer->Client, &call, &status, &context) == 0);
    assert(status == OS_EOK);
    return context;
}

/** Create a buffer and map it. Returns the mapping and its GPU address. */
static struct ctt_graphicsobjectref
__CreateMapping(
    _In_    struct __Server* server,
    _In_    struct __Peer*   peer,
    _In_    uint64_t         creationId,
    _Out_   uint64_t*        addressOut)
{
    struct gracht_message_context  call = { 0 };
    struct ctt_graphicsobjectref   buffer;
    struct ctt_graphicsobjectref   mapping;
    struct ctt_graphicsmappinginfo info;
    oserr_t                        status;

    assert(ctt_graphics_create_buffer(peer->Client, &call, &peer->Session, creationId, 1024) == 0);
    __Exchange(server, peer, &call);
    assert(ctt_graphics_create_buffer_result(peer->Client, &call, &status, &buffer) == 0);
    assert(status == OS_EOK);
    assert(ctt_graphics_create_mapping(peer->Client, &call, &peer->Session, creationId, &buffer) == 0);
    __Exchange(server, peer, &call);
    assert(ctt_graphics_create_mapping_result(peer->Client, &call, &status, &mapping, &info) == 0);
    assert(status == OS_EOK);
    *addressOut = info.Address;
    return mapping;
}

static void
__SetPosition(
    _Out_   struct ctt_graphicsv3dposition*     position,
    _In_    const struct ctt_graphicsobjectref* mapping,
    _In_    uint64_t                            offset)
{
    position->Mapping = *mapping;
    position->Offset = offset;
}

static void
__SetRange(
    _Out_   struct ctt_graphicsmappingrange*    range,
    _In_    const struct ctt_graphicsobjectref* mapping,
    _In_    uint64_t                            offset,
    _In_    uint64_t                            length)
{
    range->Mapping = *mapping;
    range->Offset = offset;
    range->Length = length;
}

/**
 * The job of a typical frame: a binning list at offset 0 and a rendering list
 * at offset 512 of the first mapping, tile memory in the second and third,
 * and the fourth as a render target.
 */
static void
__BuildJob(
    _In_    const struct ctt_graphicsobjectref* mappings,
    _Out_   struct __WireJob*                   job)
{
    uint32_t i;

    memset(job, 0, sizeof(*job));
    for (i = 0; i < 4; i++) {
        job->Accesses[i].Mapping = mappings[i];
        job->Accesses[i].Mode = i == 0 ? GraphicsAccessRead : GraphicsAccessWrite;
    }
    job->Commands.Accesses = job->Accesses;
    job->Commands.Accesses_count = 4;
    job->Commands.BinningDependencies = job->BinningDependencies;
    job->Commands.RenderingDependencies = job->RenderingDependencies;
    __SetPosition(&job->Commands.BinningStart, &mappings[0], 0);
    __SetPosition(&job->Commands.BinningEnd, &mappings[0], 256);
    __SetPosition(&job->Commands.RenderingStart, &mappings[0], 512);
    __SetPosition(&job->Commands.RenderingEnd, &mappings[0], 768);
    __SetRange(&job->Commands.TileAllocation, &mappings[1], 0, 1024);
    __SetRange(&job->Commands.TileState, &mappings[2], 0, 512);
}

/** A submit frame header with every argument missing. */
static void
__TruncatedSubmit(
    _In_    struct __Server* server,
    _In_    struct __Peer*   peer)
{
    unsigned char bytes[GRACHT_MESSAGE_HEADER_SIZE] = {
        0xff, 0xff, 0xff, 0xff,
        GRACHT_MESSAGE_HEADER_SIZE, 0, 0, 0,
        SERVICE_CTT_GRAPHICS_V3D_ID & 0xff, SERVICE_CTT_GRAPHICS_V3D_ID >> 8,
        SERVICE_CTT_GRAPHICS_V3D_SUBMIT_CL_ID,
        MESSAGE_FLAG_SYNC
    };
    uint32_t prepares = server->Device.Test.Execution.PrepareCalls;

    // The generated decoder must stop the request before the extension.
    assert(send(gracht_client_iod(peer->Client), bytes, sizeof(bytes), 0) == sizeof(bytes));
    assert(gracht_server_handle_event(server->Server, peer->Endpoint, 0) == 0);
    assert(server->Device.Test.Execution.PrepareCalls == prepares);
}

/** Requests the service refuses, each with an empty reply and nothing prepared. */
static void
__RefusedSubmissions(
    _In_    struct __Server*                    server,
    _In_    struct __Peer*                      peer,
    _In_    struct __Peer*                      other,
    _In_    const struct ctt_graphicsobjectref* context,
    _In_    const struct ctt_graphicsobjectref* mappings)
{
    struct __WireJob             job;
    struct ctt_graphicsobjectref completion;
    uint32_t                     prepares = server->Device.Test.Execution.PrepareCalls;
    uint32_t                     i;

    // Another version, and another client's session, which is checked first.
    __BuildJob(mappings, &job);
    assert(__Submit(server, peer, &peer->Session, 2, context, 2, &job, &completion) == OS_ENOTSUPPORTED);
    assert(completion.Slot == 0 && completion.Generation == 0);
    assert(__Submit(server, other, &peer->Session, 2, context, 2, &job, &completion) == OS_EPERMISSIONS);
    assert(completion.Slot == 0 && completion.Generation == 0);

    // Tile memory named for reading, the session flag on a job with an
    // access list, and a list longer than any service allows.
    job.Accesses[1].Mode = GraphicsAccessRead;
    assert(__Submit(server, peer, &peer->Session, 1, context, 2, &job, &completion) == OS_EINVALPARAMS);
    assert(completion.Slot == 0 && completion.Generation == 0);
    __BuildJob(mappings, &job);
    job.Commands.Flags = 1;
    assert(__Submit(server, peer, &peer->Session, 1, context, 2, &job, &completion) == OS_EINVALPARAMS);
    __BuildJob(mappings, &job);
    for (i = 0; i < __WIRE_LIST_ENTRIES; i++) {
        job.Accesses[i] = job.Accesses[i % 4];
        job.BinningDependencies[i] = mappings[0];
        job.RenderingDependencies[i] = mappings[0];
    }
    job.Commands.BinningDependencies_count = GRAPHICS_MAX_JOB_DEPENDENCIES + 1;
    assert(__Submit(server, peer, &peer->Session, 1, context, 2, &job, &completion) == OS_EINVALPARAMS);
    job.Commands.BinningDependencies_count = __WIRE_LIST_ENTRIES;
    assert(__Submit(server, peer, &peer->Session, 1, context, 2, &job, &completion) == OS_EINVALPARAMS);
    job.Commands.BinningDependencies_count = 0;
    job.Commands.RenderingDependencies_count = __WIRE_LIST_ENTRIES;
    assert(__Submit(server, peer, &peer->Session, 1, context, 2, &job, &completion) == OS_EINVALPARAMS);
    job.Commands.RenderingDependencies_count = 0;
    job.Commands.Accesses_count = __WIRE_LIST_ENTRIES;
    assert(__Submit(server, peer, &peer->Session, 1, context, 2, &job, &completion) == OS_EINVALPARAMS);
    __TruncatedSubmit(server, peer);
    assert(server->Device.Test.Execution.PrepareCalls == prepares);
}

/**
 * A full submission through the generated codecs: the GPU addresses reach the
 * double, a lost reply is recovered by a retry, a changed retry is refused,
 * a wait on the completion ends when the job does, and a session job without
 * accesses reaches the double with the same addresses.
 */
static void
__SubmitThroughWire(void)
{
    struct __Server               server;
    struct __Peer                 peer;
    struct __Peer                 other;
    struct ctt_graphicsobjectref  context;
    struct ctt_graphicsobjectref  mappings[4];
    struct ctt_graphicsobjectref  completion;
    struct ctt_graphicsobjectref  retry;
    struct gracht_message_context call = { 0 };
    struct __WireJob              job;
    const struct GraphicsV3dHardwareJob* prepared = &server.Device.Prepared;
    uint64_t                      addresses[4];
    uint32_t                      prepares;
    uint32_t                      i;
    oserr_t                       status;
    oserr_t                       result;

    __StartServer(&server, GraphicsV3dDoubleV42, true);
    __Connect(&server, &peer);
    __Connect(&server, &other);
    context = __CreateContext(&server, &peer);
    for (i = 0; i < 4; i++) {
        mappings[i] = __CreateMapping(&server, &peer, i + 1, &addresses[i]);
    }
    __RefusedSubmissions(&server, &peer, &other, &context, mappings);

    __BuildJob(mappings, &job);
    assert(__Submit(&server, &peer, &peer.Session, 1, &context, 2, &job, &completion) == OS_EOK);
    assert(prepared->Binning.Start == addresses[0] && prepared->Binning.End == addresses[0] + 256);
    assert(prepared->Rendering.Start == addresses[0] + 512 && prepared->Rendering.End == addresses[0] + 768);
    assert(prepared->TileAllocation.Address == addresses[1] && prepared->TileAllocation.Length == 1024);
    assert(prepared->TileState.Address == addresses[2] && prepared->TileState.Length == 512);

    // The reply above counts as lost. The same request returns the same
    // completion and prepares nothing. A changed one is refused.
    prepares = server.Device.Test.Execution.PrepareCalls;
    assert(__Submit(&server, &peer, &peer.Session, 1, &context, 2, &job, &retry) == OS_EOK);
    assert(retry.Slot == completion.Slot && retry.Generation == completion.Generation);
    assert(server.Device.Test.Execution.PrepareCalls == prepares);
    job.Commands.RenderingStart.Offset = 520;
    assert(__Submit(&server, &peer, &peer.Session, 1, &context, 2, &job, &retry) == OS_EPROTOCOL);
    assert(retry.Slot == 0 && retry.Generation == 0);

    // A binning list that branched into the render target ends there. The
    // wire carries the end's own mapping to the hardware.
    __BuildJob(mappings, &job);
    __SetPosition(&job.Commands.BinningEnd, &mappings[3], 64);
    assert(__Submit(&server, &peer, &peer.Session, 1, &context, 3, &job, &retry) == OS_EOK);
    assert(prepared->Binning.Start == addresses[0] && prepared->Binning.End == addresses[3] + 64);

    // A wait with no deadline is answered once the job has ended. Both jobs
    // take 3 ticks, and the second one runs after the first.
    assert(ctt_graphics_wait_completion(peer.Client, &call, &peer.Session, &completion,
        GRAPHICS_WAIT_NO_DEADLINE) == 0);
    assert(gracht_server_handle_event(server.Server, peer.Endpoint, 0) == 0);
    assert(GraphicsTestProtocolAdvance(10) == OS_EOK);
    assert(gracht_client_await(peer.Client, &call, GRACHT_AWAIT_ALL) == 0);
    assert(ctt_graphics_wait_completion_result(peer.Client, &call, &status, &result) == 0);
    assert(status == OS_EOK && result == OS_EOK);
    assert(server.Device.Test.Execution.CompletedJobs == 2);

    // A session job: Flags bit 0 and no accesses. The hardware gets the same
    // GPU addresses, and the job ends like any other.
    __BuildJob(mappings, &job);
    job.Commands.Accesses_count = 0;
    job.Commands.Flags = GRAPHICS_V3D_FLAG_SESSION_JOB;
    assert(__Submit(&server, &peer, &peer.Session, 1, &context, 4, &job, &completion) == OS_EOK);
    assert(prepared->Binning.Start == addresses[0] && prepared->Binning.End == addresses[0] + 256);
    assert(prepared->TileState.Address == addresses[2] && prepared->TileState.Length == 512);
    assert(server.Device.Test.Execution.PreparedCount == 3);
    assert(ctt_graphics_wait_completion(peer.Client, &call, &peer.Session, &completion,
        GRAPHICS_WAIT_NO_DEADLINE) == 0);
    assert(gracht_server_handle_event(server.Server, peer.Endpoint, 0) == 0);
    assert(GraphicsTestProtocolAdvance(10) == OS_EOK);
    assert(gracht_client_await(peer.Client, &call, GRACHT_AWAIT_ALL) == 0);
    assert(ctt_graphics_wait_completion_result(peer.Client, &call, &status, &result) == 0);
    assert(status == OS_EOK && result == OS_EOK);
    assert(server.Device.Test.Execution.CompletedJobs == 3);
    __Disconnect(&server, &peer);
    __Disconnect(&server, &other);
    __StopServer(&server);
}

/**
 * A service of the V3D kind without the extension answers as before: version
 * 0, and OS_ENOTSUPPORTED after the session check. The extension can be
 * attached and detached, but only on a core of the V3D kind.
 */
static void
__WithoutExtension(void)
{
    struct __Server              server;
    struct __Peer                peer;
    struct __Peer                other;
    struct __WireJob             job;
    struct ctt_graphicsobjectref context;
    struct ctt_graphicsobjectref completion;
    struct ctt_graphicsv3dinfo   info;
    struct GraphicsTestBackend   testBackend = { 0 };
    struct GraphicsService*      testService;

    __StartServer(&server, GraphicsV3dDoubleV71, false);
    __Connect(&server, &peer);
    __Connect(&server, &other);
    context = __CreateContext(&server, &peer);
    memset(&job, 0, sizeof(job));
    __ExpectDevice(&server, &peer, 0);
    assert(__Describe(&server, &peer, &peer.Session, 1, &info) == OS_ENOTSUPPORTED);
    __ExpectEmptyInfo(&info);
    assert(__Describe(&server, &peer, &other.Session, 1, &info) == OS_EPERMISSIONS);
    assert(__Submit(&server, &peer, &peer.Session, 1, &context, 1, &job, &completion) == OS_ENOTSUPPORTED);
    assert(completion.Slot == 0 && completion.Generation == 0);
    assert(GraphicsV3dProtocolDetach(server.Server) == OS_ENOENT);

    // Attached, the same service answers with the extension.
    assert(GraphicsV3dProtocolAttach(server.Server, server.Extension) == OS_EOK);
    __ExpectDevice(&server, &peer, GRAPHICS_V3D_VERSION);
    assert(__Describe(&server, &peer, &peer.Session, 1, &info) == OS_EOK);
    assert(info.Core0Ident0 == GraphicsV3dDoubleIdentity(GraphicsV3dDoubleV71)->Core0Ident0);

    // Detached again, it answers as before.
    assert(GraphicsV3dProtocolDetach(server.Server) == OS_EOK);
    __ExpectDevice(&server, &peer, 0);
    assert(__Describe(&server, &peer, &peer.Session, 1, &info) == OS_ENOTSUPPORTED);
    assert(server.Device.Test.Execution.PrepareCalls == 0);
    __Disconnect(&server, &peer);
    __Disconnect(&server, &other);
    __StopServer(&server);

    // A core of the test kind cannot take the V3D extension.
    __StartServer(&server, GraphicsV3dDoubleV71, false);
    GraphicsTestProtocolDetach(server.Server);
    assert(GraphicsProtocolDetach(server.Server) == OS_EOK);
    assert(GraphicsTestCreate(&testBackend, 52, &testService) == OS_EOK);
    assert(GraphicsProtocolAttach(server.Server, testService, GraphicsHostAuthenticate) == OS_EOK);
    assert(GraphicsV3dProtocolAttach(server.Server, server.Extension) == OS_EINVALPARAMS);
    assert(GraphicsProtocolDetach(server.Server) == OS_EOK);
    assert(GraphicsServiceDestroy(testService) == OS_EOK);
    assert(GraphicsProtocolAttach(server.Server, server.Service, GraphicsHostAuthenticate) == OS_EOK);
    assert(GraphicsTestProtocolAttach(server.Server, &server.Device.Test, server.Service) == OS_EOK);
    __StopServer(&server);
}

static oserr_t
__FailingDescribe(
    _In_    void*                            extension,
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    uint32_t                         version,
    _Out_   struct ctt_graphicsv3dinfo*      infoOut)
{
    (void)extension;
    (void)service;
    (void)caller;
    (void)session;
    (void)version;
    memset(infoOut, 0x5a, sizeof(*infoOut));
    return OS_EDEVFAULT;
}

static oserr_t
__FailingSubmit(
    _In_    void*                                    extension,
    _In_    struct GraphicsService*                  service,
    _In_    const struct GraphicsCaller*             caller,
    _In_    const struct GraphicsSessionRef*         session,
    _In_    uint32_t                                 version,
    _In_    const struct GraphicsObjectRef*          context,
    _In_    uint64_t                                 requestId,
    _In_    const struct ctt_graphicsv3dcommandlist* commands,
    _Out_   struct GraphicsObjectRef*                completionOut)
{
    (void)extension;
    (void)service;
    (void)caller;
    (void)session;
    (void)version;
    (void)requestId;
    (void)commands;
    *completionOut = *context;
    return OS_EDEVFAULT;
}

/**
 * graphics-common sends an empty reply whenever a handler fails, whatever
 * the handler wrote. The handlers here write their outputs and then fail.
 */
static void
__FailedHandlersSendEmptyReplies(void)
{
    static const struct GraphicsV3dHandlers failing = {
        .Version = 7,
        .DescribeGpu = __FailingDescribe,
        .SubmitCommandList = __FailingSubmit
    };
    struct GraphicsV3dHandlers   incomplete = failing;
    struct __Server              server;
    struct __Peer                peer;
    struct __WireJob             job;
    struct ctt_graphicsobjectref context;
    struct ctt_graphicsobjectref completion;
    struct ctt_graphicsv3dinfo   info;

    __StartServer(&server, GraphicsV3dDoubleV42, false);
    incomplete.SubmitCommandList = NULL;
    assert(GraphicsProtocolAttachV3d(server.Server, &incomplete, NULL) == OS_EINVALPARAMS);
    incomplete = failing;
    incomplete.Version = 0;
    assert(GraphicsProtocolAttachV3d(server.Server, &incomplete, NULL) == OS_EINVALPARAMS);
    assert(GraphicsProtocolAttachV3d(server.Server, &failing, NULL) == OS_EOK);
    __Connect(&server, &peer);
    context = __CreateContext(&server, &peer);
    __ExpectDevice(&server, &peer, 7);

    assert(__Describe(&server, &peer, &peer.Session, 1, &info) == OS_EDEVFAULT);
    __ExpectEmptyInfo(&info);
    memset(&job, 0, sizeof(job));
    assert(__Submit(&server, &peer, &peer.Session, 1, &context, 1, &job, &completion) == OS_EDEVFAULT);
    assert(completion.Slot == 0 && completion.Generation == 0 && completion.Type == 0);
    __Disconnect(&server, &peer);
    __StopServer(&server);
}

int
main(void)
{
    __DescribeThroughWire(GraphicsV3dDoubleV42);
    __DescribeThroughWire(GraphicsV3dDoubleV71);
    __SubmitThroughWire();
    __WithoutExtension();
    __FailedHandlersSendEmptyReplies();
    puts("graphics v3d extension protocol: identity, submission, retries, waits and a service without the extension passed");
    return 0;
}
