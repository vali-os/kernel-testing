/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "v3d_double.h"
#include "transport.h"
#include "test_protocol.h"
#include <graphics/v3d_protocol.h>
#include <ctt_graphics_service_client.h>
#include <ctt_graphics_v3d_service_client.h>
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/**
 * Bytes of the largest submit_cl any service accepts, as the generated client
 * encodes it: the Gracht header (12), the session reference (20), the
 * version (4), the context reference (16), the request ID (8), four list
 * positions of 24 bytes, two tile ranges of 32 bytes, GRAPHICS_MAX_JOB_ACCESSES
 * accesses of 20 bytes with their count (4), GRAPHICS_MAX_JOB_DEPENDENCIES
 * dependencies of 16 bytes over the two lists with a count for each (8), and
 * the flags (4).
 */
#define __LARGEST_SUBMISSION_BYTES \
    (GRACHT_MESSAGE_HEADER_SIZE + 20U + 4U + 16U + 8U + 4U * 24U + 2U * 32U + \
     4U + GRAPHICS_MAX_JOB_ACCESSES * 20U + 8U + GRAPHICS_MAX_JOB_DEPENDENCIES * 16U + 4U)

// Both ends of a graphics connection on Vali use Gracht's default message
// size. The Mesa transport (librt/mesa/src/broadcom/vali/v3d_vali_transport.c)
// and the module server (librt/libcrt/module.c) leave max_message_size at
// GRACHT_DEFAULT_MESSAGE_SIZE. A client cannot encode a request larger than
// that, header included. The server reads a request into a buffer of
// max_message_size + 512 bytes, less its struct gracht_message.
#define __VALI_MESSAGE_BYTES GRACHT_DEFAULT_MESSAGE_SIZE

static gracht_conn_t g_accepted;

static void
__Connected(
    _In_    gracht_conn_t endpoint)
{
    g_accepted = endpoint;
}

/** One client connection, its accepted endpoint and its session. */
struct __Peer {
    gracht_client_t*              Client;
    gracht_conn_t                 Endpoint;
    struct ctt_graphicssessionref Session;
};

/** The largest legal command list: every list at the most any service allows. */
struct __LargestJob {
    struct ctt_graphicsv3daccess      Accesses[GRAPHICS_MAX_JOB_ACCESSES];
    struct ctt_graphicsobjectref      Dependencies[GRAPHICS_MAX_JOB_DEPENDENCIES];
    struct ctt_graphicsv3dcommandlist Commands;
};

static void
__Exchange(
    _In_    gracht_server_t*               server,
    _In_    struct __Peer*                 peer,
    _InOut_ struct gracht_message_context* call)
{
    assert(gracht_server_handle_event(server, peer->Endpoint, 0) == 0);
    assert(gracht_client_await(peer->Client, call, GRACHT_AWAIT_ALL) == 0);
}

static void
__Connect(
    _In_    gracht_server_t* server,
    _In_    int              listener,
    _In_    const char*      name,
    _In_    int              maxMessageBytes,
    _Out_   struct __Peer*   peer)
{
    struct gracht_message_context call = { 0 };
    oserr_t                       status;

    peer->Client = GraphicsHostConnectSized(name, maxMessageBytes);
    assert(gracht_server_handle_event(server, listener, 0) == 0);
    peer->Endpoint = g_accepted;
    assert(ctt_graphics_open(peer->Client, &call, 1, GRAPHICS_COMMON_VERSION, 0) == 0);
    __Exchange(server, peer, &call);
    assert(ctt_graphics_open_result(peer->Client, &call, &status, &peer->Session,
        &(struct sys_grant_token) { 0 }) == 0);
    assert(status == OS_EOK);
}

static void
__BuildLargestJob(
    _Out_   struct __LargestJob* job)
{
    struct ctt_graphicsobjectref mapping = { .Slot = 1, .Generation = 1, .Type = GraphicsObjectMapping };
    uint32_t                     i;

    memset(job, 0, sizeof(*job));
    for (i = 0; i < GRAPHICS_MAX_JOB_ACCESSES; i++) {
        job->Accesses[i].Mapping = mapping;
        job->Accesses[i].Mode = GraphicsAccessWrite;
    }
    for (i = 0; i < GRAPHICS_MAX_JOB_DEPENDENCIES; i++) {
        job->Dependencies[i] = mapping;
    }
    job->Commands.Accesses = job->Accesses;
    job->Commands.Accesses_count = GRAPHICS_MAX_JOB_ACCESSES;
    job->Commands.BinningDependencies = job->Dependencies;
    job->Commands.BinningDependencies_count = GRAPHICS_MAX_JOB_DEPENDENCIES;
    job->Commands.RenderingDependencies = job->Dependencies;
    job->Commands.RenderingStart.Mapping = mapping;
    job->Commands.RenderingEnd.Mapping = mapping;
    job->Commands.RenderingEnd.Offset = 64;
}

/**
 * Send the largest job. The service decodes all of it and refuses it for its
 * own small limits, which proves the whole request arrived.
 */
static void
__SendLargestJob(
    _In_    gracht_server_t*         server,
    _In_    struct __Peer*           peer,
    _In_    const struct __LargestJob* job)
{
    struct gracht_message_context call = { 0 };
    struct ctt_graphicsobjectref  context = { 0 };
    struct ctt_graphicsobjectref  completion;
    oserr_t                       status;

    assert(ctt_graphics_v3d_submit_cl(peer->Client, &call, &peer->Session, GRAPHICS_V3D_VERSION,
        &context, 1, &job->Commands) == 0);
    __Exchange(server, peer, &call);
    assert(ctt_graphics_v3d_submit_cl_result(peer->Client, &call, &status, &completion) == 0);
    assert(status == OS_EINVALPARAMS);
}

int
main(void)
{
    struct GraphicsV3dDouble   device = { .Gpu = GraphicsV3dDoubleV42 };
    struct GraphicsService*    service;
    struct GraphicsV3d*        extension;
    struct GraphicsV3dHardware hardware;
    struct __LargestJob        job;
    struct __Peer              vali;
    struct __Peer              exact;
    struct gracht_message_context call = { 0 };
    struct ctt_graphicsobjectref  context = { 0 };
    gracht_client_t*           tooSmall;
    gracht_server_t*           server;
    char                       name[80];
    int                        listener;

    // The numbers this test guards.
    printf("largest legal submit_cl: %u bytes, Vali message limit: %u bytes\n",
        (uint32_t)__LARGEST_SUBMISSION_BYTES, (uint32_t)__VALI_MESSAGE_BYTES);
    assert(__LARGEST_SUBMISSION_BYTES <= __VALI_MESSAGE_BYTES);
    assert(sizeof(struct gracht_message) <= 512);

    snprintf(name, sizeof(name), "vali-graphics-v3d-size-%ld", (long)getpid());
    GraphicsV3dDoubleCreateService(&device, 61, &service);
    hardware = GraphicsV3dDoubleHardware(&device);
    assert(GraphicsV3dCreate(&hardware, &extension) == OS_EOK);
    server = GraphicsHostListen(name, __Connected, NULL, &listener);
    assert(GraphicsProtocolAttach(server, service, GraphicsHostAuthenticate) == OS_EOK);
    assert(GraphicsV3dProtocolAttach(server, extension) == OS_EOK);
    __BuildLargestJob(&job);

    // A client with Vali's message size can send the largest job.
    __Connect(server, listener, name, __VALI_MESSAGE_BYTES, &vali);
    __SendLargestJob(server, &vali, &job);

    // The formula above is the real encoded size: a client limited to it can
    // still send the job, and one limited to a byte less cannot encode it.
    __Connect(server, listener, name, __LARGEST_SUBMISSION_BYTES, &exact);
    __SendLargestJob(server, &exact, &job);
    tooSmall = GraphicsHostConnectSized(name, __LARGEST_SUBMISSION_BYTES - 1);
    assert(gracht_server_handle_event(server, listener, 0) == 0);
    errno = 0;
    assert(ctt_graphics_v3d_submit_cl(tooSmall, &call, &vali.Session, GRAPHICS_V3D_VERSION,
        &context, 1, &job.Commands) != 0);
    assert(errno == EMSGSIZE);
    assert(device.Test.Execution.PrepareCalls == 0);

    gracht_client_shutdown(tooSmall);
    gracht_client_shutdown(exact.Client);
    gracht_client_shutdown(vali.Client);
    assert(GraphicsV3dProtocolDetach(server) == OS_EOK);
    assert(GraphicsProtocolDetach(server) == OS_EOK);
    gracht_server_request_shutdown(server);
    (void)gracht_server_handle_event(server, listener, 0);
    assert(GraphicsServiceDestroy(service) == OS_EOK);
    GraphicsV3dDestroy(extension);
    puts("graphics v3d extension message size: the largest legal submission fits a Vali message");
    return 0;
}
