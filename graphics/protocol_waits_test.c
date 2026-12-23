/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * wait_completion, wait_buffer and wait_jobs through the generated codecs and a real
 * socket connection. The test process is the server and both clients. It
 * drives the server's executor itself, so it can check that a late reply has
 * not arrived yet, and then that it reaches the right client and request.
 * On Vali the send of a reply can let other jobs run, when the client's ring is
 * full. The send stand-in below runs such a job's work.
 */
#include "backend.h"
#include "transport.h"
#include "test_protocol.h"
#include "wait_fixture.h"
#include "../../modules/graphics/common/protocol_private.h"
#include <ctt_graphics_service_client.h>
#include <ctt_graphics_test_service_client.h>
#include <aio.h>
#include <assert.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define TEST_SIZE 64U

// An encoded wait request: header, session reference, object reference, deadline.
#define TEST_WAIT_REQUEST_BYTES (GRACHT_MESSAGE_HEADER_SIZE + 20U + 16U + 8U)
// Bytes added after a valid wait request, so it is larger than any wait request.
#define TEST_EXTRA_BYTES 300U
// A reply with a status and a result.
#define TEST_WAIT_REPLY_BYTES (GRACHT_MESSAGE_HEADER_SIZE + 8U)

static gracht_conn_t g_accepted;

// While set, the test's authentication adapter refuses every request.
static bool g_refuseCallers;

/**
 * When the other job runs. Gracht writes the reply and then sends it.
 * Before: Gracht still reads the whole request after the other job ran.
 * After: The reply is on its way. A client that goes away needs this one, as
 *        Gracht loses the buffer of a reply to a socket that is closed already.
 */
enum __SendMoment {
    __BeforeReply,
    __AfterReply
};

// Runs once, in the next send of a reply, and is cleared before it runs. It
// stands for another job that runs while the send waits.
static void              (*g_duringSend)(void* context);
static void*             g_duringSendContext;
static enum __SendMoment g_sendMoment;

int __real_gracht_server_respond(struct gracht_message* message, gracht_buffer_t* buffer);
int __wrap_gracht_server_respond(struct gracht_message* message, gracht_buffer_t* buffer);

int
__wrap_gracht_server_respond(
    _In_ struct gracht_message* message,
    _In_ gracht_buffer_t*       buffer)
{
    void (*action)(void* context) = g_duringSend;
    int  status;

    g_duringSend = NULL;
    if (action != NULL && g_sendMoment == __BeforeReply) {
        action(g_duringSendContext);
    }
    status = __real_gracht_server_respond(message, buffer);
    if (action != NULL && g_sendMoment == __AfterReply) {
        action(g_duringSendContext);
    }
    return status;
}

/** The host adapter, with a switch that makes authentication fail. */
static oserr_t
__Authenticate(
    _In_    const struct gracht_message* message,
    _Out_   struct GraphicsCaller*       callerOut)
{
    if (g_refuseCallers) {
        return OS_EPERMISSIONS;
    }
    return GraphicsHostAuthenticate(message, callerOut);
}

/**
 * @brief Advance the device through the module's progress entry point until
 *        every job has ended. Progress reports OS_EBUSY while a closing
 *        session drains, so that is accepted on the way.
 */
static void
__Settle(
    _In_    uint32_t ticks)
{
    oserr_t status;

    status = GraphicsTestProtocolAdvance(ticks);
    assert(status == OS_EOK || status == OS_EBUSY);
    assert(GraphicsTestProtocolAdvance(1) == OS_EOK);
}

/** Both sides of one real socket connection, and the client's session. */
struct __Peer {
    gracht_server_t*              Server;
    gracht_client_t*              Client;
    gracht_conn_t                 Endpoint;
    struct ctt_graphicssessionref Session;
    struct ctt_graphicsobjectref  Context;
    struct ctt_graphicsobjectref  Buffer;
};

static void
__Connected(
    _In_    gracht_conn_t endpoint)
{
    g_accepted = endpoint;
}

/** Let the server read and handle one request from a peer. */
static void
__Receive(
    _InOut_ struct __Peer* peer)
{
    assert(gracht_server_handle_event(peer->Server, peer->Endpoint, 0) == 0);
}

static void
__Exchange(
    _InOut_ struct __Peer*                 peer,
    _InOut_ struct gracht_message_context* call)
{
    __Receive(peer);
    assert(gracht_client_await(peer->Client, call, GRACHT_AWAIT_ALL) == 0);
}

/** Check that no reply has reached the client, without waiting for one. */
static void
__NothingArrived(
    _In_    const struct __Peer* peer)
{
    struct pollfd descriptor = { .fd = gracht_client_iod(peer->Client), .events = POLLIN };

    assert(poll(&descriptor, 1, 0) == 0);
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

/** Open a session with one context and one buffer. */
static void
__Open(
    _InOut_ struct __Peer* peer)
{
    struct gracht_message_context call = { 0 };
    oserr_t status;

    assert(ctt_graphics_open(peer->Client, &call, 1, GRAPHICS_COMMON_VERSION, GRAPHICS_FEATURE_BUFFERS) == 0);
    __Exchange(peer, &call);
    assert(ctt_graphics_open_result(peer->Client, &call, &status, &peer->Session,
        &(struct sys_grant_token) { 0 }) == 0);
    assert(status == OS_EOK);
    assert(ctt_graphics_create_context(peer->Client, &call, &peer->Session, 1, 0) == 0);
    __Exchange(peer, &call);
    assert(ctt_graphics_create_context_result(peer->Client, &call, &status, &peer->Context) == 0);
    assert(status == OS_EOK);
    assert(ctt_graphics_create_buffer(peer->Client, &call, &peer->Session, 1, TEST_SIZE) == 0);
    __Exchange(peer, &call);
    assert(ctt_graphics_create_buffer_result(peer->Client, &call, &status, &peer->Buffer) == 0);
    assert(status == OS_EOK);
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
    __Open(&peer);
    return peer;
}

/** Fill a whole buffer with a test job that needs delay device ticks. */
static struct ctt_graphicsobjectref
__Fill(
    _InOut_ struct __Peer*                      peer,
    _In_    uint64_t                            requestId,
    _In_    const struct ctt_graphicsobjectref* buffer,
    _In_    uint32_t                            delay)
{
    struct gracht_message_context call = { 0 };
    struct ctt_graphicsobjectref  none = { 0 };
    struct ctt_graphicsobjectref  completion;
    oserr_t status;

    assert(ctt_graphics_test_fill(peer->Client, &call, &peer->Session, requestId, &peer->Context,
        buffer, 0, TEST_SIZE, 0x5a, delay, &none) == 0);
    __Exchange(peer, &call);
    assert(ctt_graphics_test_fill_result(peer->Client, &call, &status, &completion) == 0);
    assert(status == OS_EOK);
    return completion;
}

static void
__ReleaseCompletion(
    _InOut_ struct __Peer*                      peer,
    _In_    const struct ctt_graphicsobjectref* completion)
{
    struct gracht_message_context call = { 0 };
    oserr_t status;

    assert(ctt_graphics_release_completion(peer->Client, &call, &peer->Session, completion) == 0);
    __Exchange(peer, &call);
    assert(ctt_graphics_release_completion_result(peer->Client, &call, &status) == 0);
    assert(status == OS_EOK);
}

/** Send a completion wait and let the server handle it. No reply is awaited. */
static void
__SendWait(
    _InOut_ struct __Peer*                      peer,
    _In_    const struct ctt_graphicsobjectref* completion,
    _In_    uint64_t                            deadline,
    _Out_   struct gracht_message_context*      call)
{
    memset(call, 0, sizeof(*call));
    assert(ctt_graphics_wait_completion(peer->Client, call, &peer->Session, completion, deadline) == 0);
    __Receive(peer);
}

/** Await the reply of a completion wait and check it. */
static void
__ExpectWait(
    _InOut_ struct __Peer*                 peer,
    _InOut_ struct gracht_message_context* call,
    _In_    oserr_t                        expectedStatus,
    _In_    oserr_t                        expectedResult)
{
    oserr_t status = OS_EUNKNOWN;
    oserr_t result = OS_EUNKNOWN;

    assert(gracht_client_await(peer->Client, call, GRACHT_AWAIT_ALL) == 0);
    assert(ctt_graphics_wait_completion_result(peer->Client, call, &status, &result) == 0);
    assert(status == expectedStatus && result == expectedResult);
}

static void
__SendBufferWait(
    _InOut_ struct __Peer*                      peer,
    _In_    const struct ctt_graphicsobjectref* buffer,
    _In_    uint64_t                            deadline,
    _Out_   struct gracht_message_context*      call)
{
    memset(call, 0, sizeof(*call));
    assert(ctt_graphics_wait_buffer(peer->Client, call, &peer->Session, buffer, deadline) == 0);
    __Receive(peer);
}

static void
__ExpectBufferWait(
    _InOut_ struct __Peer*                 peer,
    _InOut_ struct gracht_message_context* call,
    _In_    oserr_t                        expectedStatus)
{
    oserr_t status = OS_EUNKNOWN;

    assert(gracht_client_await(peer->Client, call, GRACHT_AWAIT_ALL) == 0);
    assert(ctt_graphics_wait_buffer_result(peer->Client, call, &status) == 0);
    assert(status == expectedStatus);
}

static void
__SendJobsWait(
    _InOut_ struct __Peer*                 peer,
    _In_    uint64_t                       requestId,
    _In_    uint64_t                       deadline,
    _Out_   struct gracht_message_context* call)
{
    memset(call, 0, sizeof(*call));
    assert(ctt_graphics_wait_jobs(peer->Client, call, &peer->Session, requestId, deadline) == 0);
    __Receive(peer);
}

static void
__ExpectJobsWait(
    _InOut_ struct __Peer*                 peer,
    _InOut_ struct gracht_message_context* call,
    _In_    oserr_t                        expectedStatus)
{
    oserr_t status = OS_EUNKNOWN;

    assert(gracht_client_await(peer->Client, call, GRACHT_AWAIT_ALL) == 0);
    assert(ctt_graphics_wait_jobs_result(peer->Client, call, &status) == 0);
    assert(status == expectedStatus);
}

/** Check that the client has not received the reply to one request yet. */
static void
__StillWaiting(
    _InOut_ struct __Peer*                 peer,
    _InOut_ struct gracht_message_context* call)
{
    assert(gracht_client_get_status(peer->Client, call) == GRACHT_MESSAGE_INPROGRESS);
}

/** Wait requests kept by the protocol layer, and wait entries in the core. */
static void
__ExpectKept(
    _In_    struct GraphicsService* service,
    _In_    uint32_t                count)
{
    assert(GraphicsWaitRepliesHeld() == count);
    assert(GraphicsTestUsedWaits(service) == count);
}

static void
__ImmediateAnswers(
    _InOut_ struct __Peer*              peer,
    _InOut_ struct GraphicsTestBackend* backend,
    _In_    struct GraphicsService*     service)
{
    struct gracht_message_context call;
    struct ctt_graphicsobjectref  failed;
    struct ctt_graphicsobjectref  ended;
    struct ctt_graphicsobjectref  pending;

    // A job that has ended with a failure: the wait reports OS_EOK, because the
    // job has ended, and the failure as its result.
    backend->Execution.Result = OS_EDEVFAULT;
    failed = __Fill(peer, 1, &peer->Buffer, 0);
    backend->Execution.Result = OS_EOK;
    assert(GraphicsTestProtocolAdvance(3) == OS_EOK);
    __SendWait(peer, &failed, GRAPHICS_WAIT_NO_DEADLINE, &call);
    __ExpectWait(peer, &call, OS_EOK, OS_EDEVFAULT);
    __ReleaseCompletion(peer, &failed);

    ended = __Fill(peer, 2, &peer->Buffer, 0);
    assert(GraphicsTestProtocolAdvance(3) == OS_EOK);
    pending = __Fill(peer, 3, &peer->Buffer, 50);

    // An ended job, a deadline of zero and a wrong-type reference are answered
    // in the same round trip. Result is zero for anything but an ended job.
    __SendWait(peer, &ended, GRAPHICS_WAIT_NO_DEADLINE, &call);
    __ExpectWait(peer, &call, OS_EOK, OS_EOK);
    __SendWait(peer, &pending, 0, &call);
    __ExpectWait(peer, &call, OS_ETIMEOUT, OS_EOK);
    __SendWait(peer, &peer->Buffer, GRAPHICS_WAIT_NO_DEADLINE, &call);
    __ExpectWait(peer, &call, OS_ENOENT, OS_EOK);
    __SendBufferWait(peer, &peer->Buffer, 0, &call);
    __ExpectBufferWait(peer, &call, OS_ETIMEOUT);
    __ExpectKept(service, 0);

    assert(GraphicsTestProtocolAdvance(60) == OS_EOK);
    __ReleaseCompletion(peer, &ended);
    __ReleaseCompletion(peer, &pending);
}

static void
__LateReplies(
    _InOut_ struct __Peer*              first,
    _InOut_ struct __Peer*              second,
    _InOut_ struct GraphicsTestBackend* backend,
    _In_    struct GraphicsService*     service)
{
    struct gracht_message_context longWait;
    struct gracht_message_context shortWait;
    struct gracht_message_context otherWait;
    struct gracht_message_context advance = { 0 };
    struct ctt_graphicsobjectref  firstJob;
    struct ctt_graphicsobjectref  secondJob;
    oserr_t                       status;

    // Two waits from the first client on one job, one from the second client.
    backend->Now = 10000;
    firstJob = __Fill(first, 4, &first->Buffer, 40);
    secondJob = __Fill(second, 1, &second->Buffer, 4);
    __SendWait(first, &firstJob, GRAPHICS_WAIT_NO_DEADLINE, &longWait);
    __SendWait(first, &firstJob, 11000, &shortWait);
    __SendWait(second, &secondJob, GRAPHICS_WAIT_NO_DEADLINE, &otherWait);
    __ExpectKept(service, 3);
    __NothingArrived(first);
    __NothingArrived(second);

    // Progress without device ticks moves only time. Never early: one
    // nanosecond before the deadline nothing is sent.
    assert(GraphicsProtocolProgress(first->Server, 10999) == OS_EOK);
    __NothingArrived(first);
    assert(GraphicsProtocolProgress(first->Server, 11000) == OS_EOK);
    // The timeout reply carries a zero result.
    __ExpectWait(first, &shortWait, OS_ETIMEOUT, OS_EOK);
    __StillWaiting(first, &longWait);
    __NothingArrived(second);
    __ExpectKept(service, 2);

    // The second client's job ends. Only its reply is sent.
    backend->Now = 11000;
    assert(GraphicsTestProtocolAdvance(8) == OS_EOK);
    __ExpectWait(second, &otherWait, OS_EOK, OS_EOK);
    __NothingArrived(first);

    // The second client drives the device through the test protocol. The
    // first client's long wait is answered from inside that request.
    assert(ctt_graphics_test_advance(second->Client, &advance, &second->Session, 60) == 0);
    __Exchange(second, &advance);
    assert(ctt_graphics_test_advance_result(second->Client, &advance, &status) == 0);
    assert(status == OS_EOK);
    __ExpectWait(first, &longWait, OS_EOK, OS_EOK);
    __ExpectKept(service, 0);
    __ReleaseCompletion(first, &firstJob);
    __ReleaseCompletion(second, &secondJob);
}

static void
__SeveralWaitsAndBufferWait(
    _InOut_ struct __Peer*          peer,
    _In_    struct GraphicsService* service)
{
    struct gracht_message_context calls[3];
    struct ctt_graphicsobjectref  job;

    job = __Fill(peer, 5, &peer->Buffer, 3);
    __SendWait(peer, &job, GRAPHICS_WAIT_NO_DEADLINE, &calls[0]);
    __SendBufferWait(peer, &peer->Buffer, GRAPHICS_WAIT_NO_DEADLINE, &calls[1]);
    __SendWait(peer, &job, GRAPHICS_WAIT_NO_DEADLINE, &calls[2]);
    __ExpectKept(service, 3);
    assert(GraphicsTestProtocolAdvance(10) == OS_EOK);

    // Each request gets its own reply, read here in another order.
    __ExpectWait(peer, &calls[2], OS_EOK, OS_EOK);
    __ExpectBufferWait(peer, &calls[1], OS_EOK);
    __ExpectWait(peer, &calls[0], OS_EOK, OS_EOK);
    __NothingArrived(peer);
    __ExpectKept(service, 0);
    __ReleaseCompletion(peer, &job);
}

static void
__ReleaseEndsWaits(
    _InOut_ struct __Peer*          peer,
    _In_    struct GraphicsService* service)
{
    struct gracht_message_context waitCall;
    struct gracht_message_context bufferCall;
    struct gracht_message_context call = { 0 };
    struct ctt_graphicsobjectref  buffer;
    struct ctt_graphicsobjectref  job;
    struct ctt_graphicsobjectref  bufferJob;
    oserr_t                       status;

    assert(ctt_graphics_create_buffer(peer->Client, &call, &peer->Session, 2, TEST_SIZE) == 0);
    __Exchange(peer, &call);
    assert(ctt_graphics_create_buffer_result(peer->Client, &call, &status, &buffer) == 0);
    assert(status == OS_EOK);
    job = __Fill(peer, 6, &peer->Buffer, 50);
    bufferJob = __Fill(peer, 7, &buffer, 50);
    __SendWait(peer, &job, GRAPHICS_WAIT_NO_DEADLINE, &waitCall);
    __SendBufferWait(peer, &buffer, GRAPHICS_WAIT_NO_DEADLINE, &bufferCall);
    __ExpectKept(service, 2);

    // Releasing the completion ends its wait at once with ENOENT.
    __ReleaseCompletion(peer, &job);
    __ExpectWait(peer, &waitCall, OS_ENOENT, OS_EOK);
    __StillWaiting(peer, &bufferCall);

    // Releasing the buffer does the same for the buffer wait.
    assert(ctt_graphics_release_buffer(peer->Client, &call, &peer->Session, &buffer) == 0);
    __Exchange(peer, &call);
    assert(ctt_graphics_release_buffer_result(peer->Client, &call, &status) == 0);
    assert(status == OS_EOK);
    __ExpectBufferWait(peer, &bufferCall, OS_ENOENT);
    __ExpectKept(service, 0);

    assert(GraphicsTestProtocolAdvance(120) == OS_EOK);
    __ReleaseCompletion(peer, &bufferJob);
}

static void
__FullTable(
    _InOut_ struct __Peer*          peer,
    _In_    struct GraphicsService* service)
{
    struct gracht_message_context calls[8];
    struct gracht_message_context call;
    struct ctt_graphicsobjectref  job;
    uint32_t                      i;

    job = __Fill(peer, 8, &peer->Buffer, 50);
    for (i = 0; i < 8; i++) {
        __SendWait(peer, &job, GRAPHICS_WAIT_NO_DEADLINE, &calls[i]);
    }
    __ExpectKept(service, 8);

    // The ninth wait is refused at once and nothing more is kept.
    __SendWait(peer, &job, GRAPHICS_WAIT_NO_DEADLINE, &call);
    __ExpectWait(peer, &call, OS_EBUSY, OS_EOK);
    __ExpectKept(service, 8);

    __ReleaseCompletion(peer, &job);
    for (i = 0; i < 8; i++) {
        __ExpectWait(peer, &calls[i], OS_ENOENT, OS_EOK);
    }
    __ExpectKept(service, 0);
    assert(GraphicsTestProtocolAdvance(60) == OS_EOK);
}

/** Write a little-endian value into raw request bytes. */
static void
__Put(
    _InOut_ uint8_t* bytes,
    _In_    size_t   position,
    _In_    uint64_t value,
    _In_    size_t   size)
{
    size_t i;

    for (i = 0; i < size; i++) {
        bytes[position + i] = (uint8_t)(value >> (i * 8));
    }
}

static void
__MalformedRequests(
    _InOut_ struct __Peer*          peer,
    _In_    struct GraphicsService* service)
{
    uint8_t                      request[TEST_WAIT_REQUEST_BYTES + TEST_EXTRA_BYTES] = { 0 };
    uint8_t                      reply[TEST_WAIT_REPLY_BYTES];
    uint8_t                      header[GRACHT_MESSAGE_HEADER_SIZE] = { 0 };
    struct ctt_graphicsobjectref job;
    oserr_t                      status;
    int                          descriptor = gracht_client_iod(peer->Client);

    job = __Fill(peer, 9, &peer->Buffer, 50);

    // A valid wait request followed by more bytes than any wait request has.
    // It cannot be kept, so it is refused at once with EPROTOCOL. The raw
    // reply is read straight from the socket.
    __Put(request, 0, 0x7ffffff0, 4);
    __Put(request, 4, sizeof(request), 4);
    __Put(request, 8, SERVICE_CTT_GRAPHICS_ID, 2);
    __Put(request, 10, SERVICE_CTT_GRAPHICS_WAIT_COMPLETION_ID, 1);
    __Put(request, 11, MESSAGE_FLAG_SYNC, 1);
    __Put(request, 12, peer->Session.DeviceGeneration, 8);
    __Put(request, 20, peer->Session.Slot, 4);
    __Put(request, 24, peer->Session.Generation, 8);
    __Put(request, 32, job.Slot, 4);
    __Put(request, 36, job.Generation, 8);
    __Put(request, 44, job.Type, 4);
    __Put(request, 48, GRAPHICS_WAIT_NO_DEADLINE, 8);
    assert(send(descriptor, request, sizeof(request), 0) == (ssize_t)sizeof(request));
    __Receive(peer);
    assert(recv(descriptor, reply, sizeof(reply), MSG_WAITALL) == (ssize_t)sizeof(reply));
    memcpy(&status, &reply[GRACHT_MESSAGE_HEADER_SIZE], sizeof(status));
    assert(reply[0] == 0xf0 && status == OS_EPROTOCOL);
    __ExpectKept(service, 0);

    // A header without arguments stops in generated decoding and keeps nothing.
    __Put(header, 0, 0x7ffffff1, 4);
    __Put(header, 4, sizeof(header), 4);
    __Put(header, 8, SERVICE_CTT_GRAPHICS_ID, 2);
    __Put(header, 10, SERVICE_CTT_GRAPHICS_WAIT_BUFFER_ID, 1);
    assert(send(descriptor, header, sizeof(header), 0) == (ssize_t)sizeof(header));
    __Receive(peer);
    __ExpectKept(service, 0);

    assert(GraphicsTestProtocolAdvance(60) == OS_EOK);
    __ReleaseCompletion(peer, &job);
}

/**
 * wait_jobs: answers known at once, the request ID rules, a late reply when
 * the covered job ends while a later job of the same context still waits,
 * and a request that fails authentication.
 */
static void
__JobsWaits(
    _InOut_ struct __Peer*          peer,
    _In_    struct GraphicsService* service)
{
    struct gracht_message_context call;
    struct gracht_message_context lateCall;
    struct ctt_graphicsobjectref  first;
    struct ctt_graphicsobjectref  second;

    first = __Fill(peer, 2, &peer->Buffer, 3);
    second = __Fill(peer, 3, &peer->Buffer, 50);
    __SendJobsWait(peer, 1, GRAPHICS_WAIT_NO_DEADLINE, &call);
    __ExpectJobsWait(peer, &call, OS_EOK);
    __SendJobsWait(peer, 2, 0, &call);
    __ExpectJobsWait(peer, &call, OS_ETIMEOUT);
    __SendJobsWait(peer, 0, GRAPHICS_WAIT_NO_DEADLINE, &call);
    __ExpectJobsWait(peer, &call, OS_EINVALPARAMS);
    __SendJobsWait(peer, 4, GRAPHICS_WAIT_NO_DEADLINE, &call);
    __ExpectJobsWait(peer, &call, OS_EINVALPARAMS);
    g_refuseCallers = true;
    __SendJobsWait(peer, 2, GRAPHICS_WAIT_NO_DEADLINE, &call);
    __ExpectJobsWait(peer, &call, OS_EPERMISSIONS);
    g_refuseCallers = false;
    __ExpectKept(service, 0);

    __SendJobsWait(peer, 2, GRAPHICS_WAIT_NO_DEADLINE, &lateCall);
    __ExpectKept(service, 1);
    __StillWaiting(peer, &lateCall);
    assert(GraphicsTestProtocolAdvance(5) == OS_EOK);
    __ExpectJobsWait(peer, &lateCall, OS_EOK);
    // The later job of the same context is still pending.
    __SendJobsWait(peer, 3, 0, &call);
    __ExpectJobsWait(peer, &call, OS_ETIMEOUT);
    __ExpectKept(service, 0);
    assert(GraphicsTestProtocolAdvance(60) == OS_EOK);
    __SendJobsWait(peer, 3, 0, &call);
    __ExpectJobsWait(peer, &call, OS_EOK);
    __ReleaseCompletion(peer, &first);
    __ReleaseCompletion(peer, &second);
}

static void
__DisconnectWithWaits(
    _InOut_ struct __Peer*          leaving,
    _InOut_ struct __Peer*          staying,
    _In_    struct GraphicsService* service)
{
    struct gracht_message_context leavingCalls[3];
    struct gracht_message_context stayingCall;
    struct ctt_graphicsobjectref  leavingJob;
    struct ctt_graphicsobjectref  stayingJob;

    leavingJob = __Fill(leaving, 9, &leaving->Buffer, 50);
    stayingJob = __Fill(staying, 15, &staying->Buffer, 5);
    __SendWait(leaving, &leavingJob, GRAPHICS_WAIT_NO_DEADLINE, &leavingCalls[0]);
    __SendBufferWait(leaving, &leaving->Buffer, GRAPHICS_WAIT_NO_DEADLINE, &leavingCalls[1]);
    __SendJobsWait(leaving, 9, GRAPHICS_WAIT_NO_DEADLINE, &leavingCalls[2]);
    __SendWait(staying, &stayingJob, GRAPHICS_WAIT_NO_DEADLINE, &stayingCall);
    __ExpectKept(service, 4);

    // The kept requests and the wait entries of the client that left are
    // freed without a reply. The other client's wait is not touched.
    __Disconnect(leaving);
    __ExpectKept(service, 1);
    assert(GraphicsTestProtocolAdvance(10) == OS_EBUSY);
    __ExpectWait(staying, &stayingCall, OS_EOK, OS_EOK);
    __ExpectKept(service, 0);
    __ReleaseCompletion(staying, &stayingJob);
}

static void
__CloseEndsWaits(
    _InOut_ struct __Peer*          peer,
    _In_    struct GraphicsService* service)
{
    struct gracht_message_context waitCall;
    struct gracht_message_context jobsCall;
    struct gracht_message_context call = { 0 };
    struct ctt_graphicsobjectref  job;
    oserr_t                       status;

    job = __Fill(peer, 16, &peer->Buffer, 50);
    __SendWait(peer, &job, GRAPHICS_WAIT_NO_DEADLINE, &waitCall);
    __SendJobsWait(peer, 16, GRAPHICS_WAIT_NO_DEADLINE, &jobsCall);

    // Close waits for the job to drain, but ends the wait at once.
    assert(ctt_graphics_close(peer->Client, &call, &peer->Session) == 0);
    __Exchange(peer, &call);
    assert(ctt_graphics_close_result(peer->Client, &call, &status) == 0);
    assert(status == OS_EBUSY);
    __ExpectWait(peer, &waitCall, OS_ENOENT, OS_EOK);
    __ExpectJobsWait(peer, &jobsCall, OS_ENOENT);
    __ExpectKept(service, 0);
    __Settle(60);
}

static void
__UnauthenticatedWaits(
    _InOut_ struct __Peer*          peer,
    _In_    struct GraphicsService* service)
{
    struct gracht_message_context call;
    struct ctt_graphicsobjectref  job;

    job = __Fill(peer, 10, &peer->Buffer, 50);

    // A request that fails authentication gets that error as its reply, with a
    // zero result. The core registers nothing and nothing is kept.
    g_refuseCallers = true;
    __SendWait(peer, &job, GRAPHICS_WAIT_NO_DEADLINE, &call);
    __ExpectWait(peer, &call, OS_EPERMISSIONS, OS_EOK);
    __SendBufferWait(peer, &peer->Buffer, GRAPHICS_WAIT_NO_DEADLINE, &call);
    __ExpectBufferWait(peer, &call, OS_EPERMISSIONS);
    g_refuseCallers = false;
    __ExpectKept(service, 0);
    assert(GraphicsTestProtocolAdvance(60) == OS_EOK);
    __ReleaseCompletion(peer, &job);
}

static void
__KeepRefusesHeldPlace(
    _InOut_ struct __Peer*          peer,
    _In_    struct GraphicsService* service)
{
    struct gracht_message_context call;
    struct gracht_message         other = { 0 };
    struct ctt_graphicsobjectref  job;
    uint32_t                      waitIndex;

    job = __Fill(peer, 11, &peer->Buffer, 5);
    __SendWait(peer, &job, GRAPHICS_WAIT_NO_DEADLINE, &call);
    __ExpectKept(service, 1);

    // Keeping another request in a place that is held, or past the last place,
    // is refused. The held request is not touched and the counts stay.
    waitIndex = GraphicsTestPendingWaitIndex(service);
    assert(GraphicsWaitRepliesKeep(&other, waitIndex) == OS_EUNKNOWN);
    assert(GraphicsWaitRepliesKeep(&other, GraphicsWaitCapacity(service)) == OS_EUNKNOWN);
    __ExpectKept(service, 1);

    // The held request still gets its own reply.
    assert(GraphicsTestProtocolAdvance(10) == OS_EOK);
    __ExpectWait(peer, &call, OS_EOK, OS_EOK);
    __ExpectKept(service, 0);
    __ReleaseCompletion(peer, &job);

    // Break the index rule on purpose: hold the place of the index the core
    // hands out next, while its entry is free. A wait request then cannot be
    // kept. The handler must undo the registration and reply with the error,
    // so no wait entry is lost.
    job = __Fill(peer, 14, &peer->Buffer, 5);
    assert(GraphicsWaitRepliesKeep(&other, waitIndex) == OS_EOK);
    __SendWait(peer, &job, GRAPHICS_WAIT_NO_DEADLINE, &call);
    __ExpectWait(peer, &call, OS_EUNKNOWN, OS_EOK);
    assert(GraphicsTestUsedWaits(service) == 0 && GraphicsWaitRepliesHeld() == 1);

    // The place held by hand has no wait in the core. Answering frees it.
    GraphicsWaitRepliesAnswer();
    __ExpectKept(service, 0);
    assert(GraphicsTestProtocolAdvance(10) == OS_EOK);
    __ReleaseCompletion(peer, &job);
}

/** What the other job works with during a send, and the requests it makes. */
struct __OtherJob {
    struct __Peer*                Peer;
    struct ctt_graphicsobjectref  Job;
    struct gracht_message_context Call;
};

static void
__RunDuringNextSend(
    _In_ enum __SendMoment  moment,
    _In_ void               (*action)(void* context),
    _In_ struct __OtherJob* other)
{
    g_sendMoment = moment;
    g_duringSendContext = other;
    g_duringSend = action;
}

/** Check that the send happened and the other job ran in it. */
static void
__OtherJobRan(void)
{
    assert(g_duringSend == NULL);
}

/** Read one reply that must have been sent already, so a lost one fails here. */
static void
__ExpectSentWait(
    _InOut_ struct __Peer*                 peer,
    _InOut_ struct gracht_message_context* call,
    _In_    oserr_t                        expectedStatus)
{
    struct pollfd descriptor = { .fd = gracht_client_iod(peer->Client), .events = POLLIN };

    if (gracht_client_get_status(peer->Client, call) == GRACHT_MESSAGE_INPROGRESS) {
        assert(poll(&descriptor, 1, 0) == 1);
    }
    __ExpectWait(peer, call, expectedStatus, OS_EOK);
}

static void
__NewWait(
    _In_ void* context)
{
    struct __OtherJob* other = context;

    __SendWait(other->Peer, &other->Job, GRAPHICS_WAIT_NO_DEADLINE, &other->Call);
}

static void
__AnswerAgain(
    _In_ void* context)
{
    (void)context;
    GraphicsWaitRepliesAnswer();
}

static void
__LoseClient(
    _In_ void* context)
{
    struct __OtherJob* other = context;

    __Disconnect(other->Peer);
}

static void
__DetachProtocol(
    _In_ void* context)
{
    struct __OtherJob* other = context;

    GraphicsTestProtocolDetach(other->Peer->Server);
    assert(GraphicsProtocolDetach(other->Peer->Server) == OS_EOK);
}

/** A wait registered during the send of a late reply gets the index that reply had. */
static void
__NewWaitDuringSend(
    _InOut_ struct __Peer*          peer,
    _In_    struct GraphicsService* service)
{
    struct __OtherJob             other = { .Peer = peer };
    struct gracht_message_context call;
    struct ctt_graphicsobjectref  job;
    uint32_t                      waitIndex;

    job = __Fill(peer, 1, &peer->Buffer, 5);
    other.Job = __Fill(peer, 2, &peer->Buffer, 100);
    __SendWait(peer, &job, GRAPHICS_WAIT_NO_DEADLINE, &call);
    waitIndex = GraphicsTestPendingWaitIndex(service);

    __RunDuringNextSend(__BeforeReply, __NewWait, &other);
    assert(GraphicsTestProtocolAdvance(10) == OS_EOK);
    __OtherJobRan();

    // The new request is kept at the same index, and the finished send did not
    // free it.
    __ExpectKept(service, 1);
    assert(GraphicsTestPendingWaitIndex(service) == waitIndex);
    __ExpectSentWait(peer, &call, OS_EOK);
    __NothingArrived(peer);

    assert(GraphicsTestProtocolAdvance(120) == OS_EOK);
    __ExpectSentWait(peer, &other.Call, OS_EOK);
    __ExpectKept(service, 0);
    __ReleaseCompletion(peer, &job);
    __ReleaseCompletion(peer, &other.Job);
}

/** Another job answers the finished waits during the send of the first one. */
static void
__AnswerRoundDuringSend(
    _InOut_ struct __Peer*          peer,
    _In_    struct GraphicsService* service)
{
    struct __OtherJob             other = { .Peer = peer };
    struct gracht_message_context calls[2];
    struct ctt_graphicsobjectref  job;

    job = __Fill(peer, 3, &peer->Buffer, 5);
    __SendWait(peer, &job, GRAPHICS_WAIT_NO_DEADLINE, &calls[0]);
    __SendWait(peer, &job, GRAPHICS_WAIT_NO_DEADLINE, &calls[1]);
    __ExpectKept(service, 2);

    __RunDuringNextSend(__BeforeReply, __AnswerAgain, &other);
    assert(GraphicsTestProtocolAdvance(10) == OS_EOK);
    __OtherJobRan();
    __ExpectKept(service, 0);

    // Each request has one reply and no more.
    __ExpectSentWait(peer, &calls[0], OS_EOK);
    __ExpectSentWait(peer, &calls[1], OS_EOK);
    __NothingArrived(peer);
    __ReleaseCompletion(peer, &job);
}

/** The client goes away during the send of its reply. */
static void
__DisconnectDuringSend(
    _InOut_ struct __Peer*          peer,
    _In_    struct GraphicsService* service)
{
    struct __OtherJob             other = { .Peer = peer };
    struct gracht_message_context calls[2];
    struct ctt_graphicsobjectref  job;

    job = __Fill(peer, 6, &peer->Buffer, 5);
    __SendWait(peer, &job, GRAPHICS_WAIT_NO_DEADLINE, &calls[0]);
    __SendWait(peer, &job, GRAPHICS_WAIT_NO_DEADLINE, &calls[1]);
    __ExpectKept(service, 2);

    __RunDuringNextSend(__AfterReply, __LoseClient, &other);
    __Settle(10);
    __OtherJobRan();
    __ExpectKept(service, 0);
}

/**
 * The module detaches the protocol while a request job sends a late reply, so
 * the storage of the kept requests is gone when the send returns.
 */
static void
__DetachDuringSend(
    _InOut_ struct __Peer*              peer,
    _InOut_ struct GraphicsTestBackend* backend,
    _In_    struct GraphicsService*     service)
{
    struct __OtherJob             other = { .Peer = peer };
    struct gracht_message_context calls[2];
    struct ctt_graphicsobjectref  job;
    uint64_t                      deadline = backend->Now + 1000;

    job = __Fill(peer, 4, &peer->Buffer, 50);
    __SendWait(peer, &job, deadline, &calls[0]);
    __SendWait(peer, &job, GRAPHICS_WAIT_NO_DEADLINE, &calls[1]);
    __ExpectKept(service, 2);

    // Only the first wait has ended when its reply is sent.
    __RunDuringNextSend(__BeforeReply, __DetachProtocol, &other);
    assert(GraphicsProtocolProgress(peer->Server, deadline) == OS_EOK);
    __OtherJobRan();
    __ExpectKept(service, 0);
    __ExpectSentWait(peer, &calls[0], OS_ETIMEOUT);
    __ExpectSentWait(peer, &calls[1], OS_ECANCELLED);
    __NothingArrived(peer);

    assert(GraphicsProtocolAttach(peer->Server, service, __Authenticate) == OS_EOK);
    assert(GraphicsTestProtocolAttach(peer->Server, backend, service) == OS_EOK);
    backend->Now = deadline;
    assert(GraphicsTestProtocolAdvance(60) == OS_EOK);
    __ReleaseCompletion(peer, &job);
}

/**
 * A wait request that a job handles while detach sends its replies. No later
 * call would answer it, so it is refused and registers nothing.
 */
static void
__NewWaitDuringDetach(
    _InOut_ struct __Peer*              peer,
    _InOut_ struct GraphicsTestBackend* backend,
    _In_    struct GraphicsService*     service)
{
    struct __OtherJob             other = { .Peer = peer };
    struct gracht_message_context call;

    other.Job = __Fill(peer, 5, &peer->Buffer, 50);
    __SendWait(peer, &other.Job, GRAPHICS_WAIT_NO_DEADLINE, &call);
    __RunDuringNextSend(__BeforeReply, __NewWait, &other);
    GraphicsTestProtocolDetach(peer->Server);
    assert(GraphicsProtocolDetach(peer->Server) == OS_EOK);
    __OtherJobRan();
    __ExpectKept(service, 0);
    __ExpectSentWait(peer, &call, OS_ECANCELLED);
    __ExpectSentWait(peer, &other.Call, OS_EPERMISSIONS);
    __NothingArrived(peer);

    assert(GraphicsProtocolAttach(peer->Server, service, __Authenticate) == OS_EOK);
    assert(GraphicsTestProtocolAttach(peer->Server, backend, service) == OS_EOK);
    assert(GraphicsTestProtocolAdvance(60) == OS_EOK);
    __ReleaseCompletion(peer, &other.Job);
}

int
main(void)
{
    struct GraphicsTestBackend    backend = { 0 };
    struct GraphicsService*       service;
    struct __Peer                 first;
    struct __Peer                 second;
    struct __Peer                 leaving;
    struct gracht_message_context waitCall;
    struct gracht_message_context jobsCall;
    struct gracht_message_context stoppingCall;
    struct ctt_graphicsobjectref  job;
    gracht_server_t*              server;
    oserr_t                       status;
    char                          name[80];
    int                           listener;

    snprintf(name, sizeof(name), "vali-graphics-waits-%ld", (long)getpid());
    assert(GraphicsTestCreate(&backend, 401, &service) == OS_EOK);
    server = GraphicsHostListen(name, __Connected, NULL, &listener);
    assert(GraphicsProtocolProgress(server, 0) == OS_ENOENT);
    assert(GraphicsProtocolAttach(server, service, __Authenticate) == OS_EOK);
    assert(GraphicsTestProtocolAttach(server, &backend, service) == OS_EOK);
    first = __Connect(name, server, listener);
    second = __Connect(name, server, listener);

    __ImmediateAnswers(&first, &backend, service);
    __LateReplies(&first, &second, &backend, service);
    __SeveralWaitsAndBufferWait(&first, service);
    __ReleaseEndsWaits(&first, service);
    __FullTable(&first, service);
    __MalformedRequests(&first, service);
    __UnauthenticatedWaits(&first, service);
    __KeepRefusesHeldPlace(&first, service);
    __JobsWaits(&second, service);
    __DisconnectWithWaits(&second, &first, service);
    __CloseEndsWaits(&first, service);
    leaving = __Connect(name, server, listener);
    __NewWaitDuringSend(&leaving, service);
    __AnswerRoundDuringSend(&leaving, service);
    __DetachDuringSend(&leaving, &backend, service);
    __NewWaitDuringDetach(&leaving, &backend, service);
    __DisconnectDuringSend(&leaving, service);

    // Detach answers pending waits with ECANCELLED while the job goes on.
    __Open(&first);
    job = __Fill(&first, 1, &first.Buffer, 50);
    __SendWait(&first, &job, GRAPHICS_WAIT_NO_DEADLINE, &waitCall);
    __SendJobsWait(&first, 1, GRAPHICS_WAIT_NO_DEADLINE, &jobsCall);
    __ExpectKept(service, 2);
    GraphicsTestProtocolDetach(server);
    assert(GraphicsProtocolDetach(server) == OS_EOK);
    __ExpectWait(&first, &waitCall, OS_ECANCELLED, OS_EOK);
    __ExpectJobsWait(&first, &jobsCall, OS_ECANCELLED);
    assert(GraphicsWaitRepliesHeld() == 0 && GraphicsTestUsedWaits(service) == 0);
    assert(backend.Execution.LiveJobs == 1);

    // Attach again. A destroy attempt while the protocol is attached is busy,
    // because the job drains. From then on a new wait of either kind is
    // answered ECANCELLED at once and kept nowhere.
    assert(GraphicsProtocolAttach(server, service, __Authenticate) == OS_EOK);
    assert(GraphicsTestProtocolAttach(server, &backend, service) == OS_EOK);
    assert(GraphicsServiceDestroy(service) == OS_EBUSY);
    __SendWait(&first, &job, GRAPHICS_WAIT_NO_DEADLINE, &stoppingCall);
    __ExpectWait(&first, &stoppingCall, OS_ECANCELLED, OS_EOK);
    __SendBufferWait(&first, &first.Buffer, GRAPHICS_WAIT_NO_DEADLINE, &stoppingCall);
    __ExpectBufferWait(&first, &stoppingCall, OS_ECANCELLED);
    __SendJobsWait(&first, 1, GRAPHICS_WAIT_NO_DEADLINE, &stoppingCall);
    __ExpectJobsWait(&first, &stoppingCall, OS_ECANCELLED);
    __ExpectKept(service, 0);
    GraphicsTestProtocolDetach(server);
    assert(GraphicsProtocolDetach(server) == OS_EOK);

    __Disconnect(&first);
    gracht_server_request_shutdown(server);
    (void)gracht_server_handle_event(server, listener, 0);
    assert(GraphicsServiceDestroy(service) == OS_EBUSY);
    status = GraphicsTestAdvance(&backend, service, 60);
    assert(status == OS_EOK || status == OS_EBUSY);
    GraphicsTestDestroy(service, &backend);
    puts("graphics protocol waits: late replies, early ends, bounds, malformed requests, disconnect and other jobs during a send passed");
    return 0;
}
