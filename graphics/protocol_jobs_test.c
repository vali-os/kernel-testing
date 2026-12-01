/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "protocol_jobs_test.h"
#include <ctt_graphics_test_service_client.h>
#include <assert.h>
#include <string.h>
#include <sys/socket.h>

/** One route whose events are driven directly, with no timing assumptions. */
struct __Route {
    gracht_server_t* Server;
    gracht_client_t* Client;
    gracht_conn_t Endpoint;
    struct gracht_message_context Call;
};

/** The arguments of one copy request. */
struct __Copy {
    uint64_t RequestId;
    struct ctt_graphicstestaccess Accesses[GRAPHICS_MAX_JOB_ACCESSES];
    uint32_t AccessCount;
    struct ctt_graphicsobjectref Dependencies[GRAPHICS_MAX_JOB_DEPENDENCIES];
    uint32_t DependencyCount;
    uint64_t Length;
    uint32_t DelayTicks;
};

static void
__Exchange(
    _InOut_ struct __Route* route)
{
    assert(gracht_server_handle_event(route->Server, route->Endpoint, 0) == 0);
    assert(gracht_client_await(route->Client, &route->Call, GRACHT_AWAIT_ALL) == 0);
}

static void
__AddAccess(
    _InOut_ struct __Copy*                      copy,
    _In_    const struct ctt_graphicsobjectref* object,
    _In_    uint32_t                            mode)
{
    copy->Accesses[copy->AccessCount].Object = *object;
    copy->Accesses[copy->AccessCount].Mode = mode;
    copy->AccessCount++;
}

static oserr_t
__SendCopy(
    _InOut_ struct __Route*                      route,
    _In_    const struct ctt_graphicssessionref* session,
    _In_    const struct ctt_graphicsobjectref*  context,
    _In_    const struct __Copy*                 copy,
    _Out_   struct ctt_graphicsobjectref*        completionOut)
{
    oserr_t status;

    assert(ctt_graphics_test_copy(route->Client, &route->Call, session, copy->RequestId, context,
        copy->Accesses, copy->AccessCount, copy->Dependencies, copy->DependencyCount,
        0, 0, copy->Length, copy->DelayTicks) == 0);
    __Exchange(route);
    assert(ctt_graphics_test_copy_result(route->Client, &route->Call, &status, completionOut) == 0);
    return status;
}

static struct ctt_graphicsobjectref
__CreateBuffer(
    _InOut_ struct __Route*                      route,
    _In_    const struct ctt_graphicssessionref* session,
    _In_    uint64_t                             creationId,
    _In_    uint8_t                              value)
{
    struct ctt_graphicsobjectref buffer;
    uint8_t bytes[64];
    oserr_t status;

    assert(ctt_graphics_create_buffer(route->Client, &route->Call, session, creationId, sizeof(bytes)) == 0);
    __Exchange(route);
    assert(ctt_graphics_create_buffer_result(route->Client, &route->Call, &status, &buffer) == 0);
    assert(status == OS_EOK);
    memset(bytes, value, sizeof(bytes));
    assert(ctt_graphics_test_write(route->Client, &route->Call, session, &buffer, 0, bytes, sizeof(bytes)) == 0);
    __Exchange(route);
    assert(ctt_graphics_test_write_result(route->Client, &route->Call, &status) == 0 && status == OS_EOK);
    return buffer;
}

static oserr_t
__Poll(
    _InOut_ struct __Route*                      route,
    _In_    const struct ctt_graphicssessionref* session,
    _In_    const struct ctt_graphicsobjectref*  completion,
    _Out_   oserr_t*                             resultOut)
{
    oserr_t status;

    assert(ctt_graphics_poll_completion(route->Client, &route->Call, session, completion) == 0);
    __Exchange(route);
    assert(ctt_graphics_poll_completion_result(route->Client, &route->Call, &status, resultOut) == 0);
    return status;
}

static void
__Advance(
    _InOut_ struct __Route*                      route,
    _In_    const struct ctt_graphicssessionref* session,
    _In_    uint32_t                             ticks)
{
    oserr_t status;

    assert(ctt_graphics_test_advance(route->Client, &route->Call, session, ticks) == 0);
    __Exchange(route);
    assert(ctt_graphics_test_advance_result(route->Client, &route->Call, &status) == 0 && status == OS_EOK);
}

static void
__ExpectBytes(
    _InOut_ struct __Route*                      route,
    _In_    const struct ctt_graphicssessionref* session,
    _In_    const struct ctt_graphicsobjectref*  buffer,
    _In_    uint8_t                              value)
{
    uint8_t bytes[64];
    uint32_t count = sizeof(bytes);
    uint32_t i;
    oserr_t status;

    assert(ctt_graphics_test_read(route->Client, &route->Call, session, buffer, 0, sizeof(bytes)) == 0);
    __Exchange(route);
    assert(ctt_graphics_test_read_result(route->Client, &route->Call, &status, bytes, &count) == 0);
    assert(status == OS_EOK && count == sizeof(bytes));
    for (i = 0; i < count; i++) {
        assert(bytes[i] == value);
    }
}

/** A copy frame header with every argument missing. */
static void
__TruncatedCopy(
    _InOut_ struct __Route*                   route,
    _In_    const struct GraphicsTestBackend* backend)
{
    unsigned char bytes[GRACHT_MESSAGE_HEADER_SIZE] = {
        0xff, 0xff, 0xff, 0xff,
        GRACHT_MESSAGE_HEADER_SIZE, 0, 0, 0,
        SERVICE_CTT_GRAPHICS_TEST_ID & 0xff, SERVICE_CTT_GRAPHICS_TEST_ID >> 8,
        SERVICE_CTT_GRAPHICS_TEST_COPY_ID,
        MESSAGE_FLAG_SYNC
    };
    uint32_t calls = backend->Execution.PrepareCalls;

    // The generated decoder must stop the request before admission.
    assert(send(gracht_client_iod(route->Client), bytes, sizeof(bytes), 0) == sizeof(bytes));
    assert(gracht_server_handle_event(route->Server, route->Endpoint, 0) == 0);
    assert(backend->Execution.PrepareCalls == calls);
}

static void
__CheckLimits(
    _InOut_ struct __Route*                      route,
    _In_    const struct ctt_graphicssessionref* session,
    _In_    const struct ctt_graphicssessionref* otherSession)
{
    struct ctt_graphicsjoblimits limits;
    oserr_t status;

    assert(ctt_graphics_get_job_limits(route->Client, &route->Call, session) == 0);
    __Exchange(route);
    assert(ctt_graphics_get_job_limits_result(route->Client, &route->Call, &status, &limits) == 0);
    assert(status == OS_EOK && limits.MaxAccesses == 4 && limits.MaxDependencies == 2);
    assert(ctt_graphics_get_job_limits(route->Client, &route->Call, otherSession) == 0);
    __Exchange(route);
    assert(ctt_graphics_get_job_limits_result(route->Client, &route->Call, &status, &limits) == 0);
    assert(status == OS_EPERMISSIONS && limits.MaxAccesses == 0 && limits.MaxDependencies == 0);
}

static void
__RejectedCopies(
    _InOut_ struct __Route*                      route,
    _In_    const struct ctt_graphicssessionref* session,
    _In_    const struct ctt_graphicsobjectref*  context,
    _In_    const struct ctt_graphicssessionref* otherSession,
    _In_    const struct ctt_graphicsobjectref*  source,
    _In_    const struct ctt_graphicsobjectref*  target,
    _In_    const struct GraphicsTestBackend*    backend)
{
    struct ctt_graphicsobjectref completion;
    struct __Copy copy = { .RequestId = 2, .Length = 64 };
    uint32_t jobs = backend->Execution.LiveJobs;
    uint32_t i;

    // No accesses, too many accesses and an unknown mode.
    assert(__SendCopy(route, session, context, &copy, &completion) == OS_EINVALPARAMS);
    __AddAccess(&copy, source, 1);
    for (i = 0; i < 4; i++) {
        __AddAccess(&copy, target, 2);
    }
    assert(__SendCopy(route, session, context, &copy, &completion) == OS_EINVALPARAMS);
    copy.AccessCount = 2;
    copy.Accesses[1].Mode = 9;
    assert(__SendCopy(route, session, context, &copy, &completion) == OS_EINVALPARAMS);

    // A source that is not read, a range that does not fit, and a caller that
    // does not own the session.
    copy.Accesses[1].Mode = 3;
    copy.Accesses[0].Mode = 2;
    assert(__SendCopy(route, session, context, &copy, &completion) == OS_EINVALPARAMS);
    copy.Accesses[0].Mode = 1;
    copy.Length = 128;
    assert(__SendCopy(route, session, context, &copy, &completion) == OS_EINVALPARAMS);
    copy.Length = 64;
    assert(__SendCopy(route, otherSession, context, &copy, &completion) == OS_EPERMISSIONS);
    assert(completion.Slot == 0 && completion.Generation == 0);
    assert(backend->Execution.LiveJobs == jobs);
    __TruncatedCopy(route, backend);
}

void
GraphicsTestProtocolJobs(
    _In_    gracht_server_t*                     server,
    _In_    gracht_client_t*                     client,
    _In_    gracht_conn_t                        endpoint,
    _In_    const struct ctt_graphicssessionref* session,
    _In_    const struct ctt_graphicsobjectref*  context,
    _In_    const struct ctt_graphicssessionref* otherSession,
    _InOut_ struct GraphicsTestBackend*          backend)
{
    struct __Route route = { .Server = server, .Client = client, .Endpoint = endpoint };
    struct ctt_graphicsobjectref buffers[3];
    struct ctt_graphicsobjectref mapping;
    struct ctt_graphicsobjectref first;
    struct ctt_graphicsobjectref second;
    struct ctt_graphicsobjectref retry;
    struct ctt_graphicsmappinginfo info;
    struct __Copy copy = { .RequestId = 2, .Length = 64, .DelayTicks = 2 };
    uint32_t prepares;
    oserr_t status;
    oserr_t result;

    __CheckLimits(&route, session, otherSession);
    buffers[0] = __CreateBuffer(&route, session, 4, 0x5a);
    buffers[1] = __CreateBuffer(&route, session, 5, 0x5b);
    buffers[2] = __CreateBuffer(&route, session, 6, 0x5c);
    assert(ctt_graphics_create_mapping(client, &route.Call, session, 3, &buffers[2]) == 0);
    __Exchange(&route);
    assert(ctt_graphics_create_mapping_result(client, &route.Call, &status, &mapping, &info) == 0);
    assert(status == OS_EOK);
    __RejectedCopies(&route, session, context, otherSession, &buffers[0], &buffers[1], backend);

    // Copy buffer 0 into buffer 1. An identical retry returns the same
    // completion, and a changed one is rejected with an empty reply.
    __AddAccess(&copy, &buffers[0], 1);
    __AddAccess(&copy, &buffers[1], 3);
    assert(__SendCopy(&route, session, context, &copy, &first) == OS_EOK);
    prepares = backend->Execution.PrepareCalls;
    assert(__SendCopy(&route, session, context, &copy, &retry) == OS_EOK);
    assert(retry.Generation == first.Generation && backend->Execution.PrepareCalls == prepares);
    copy.Accesses[1].Mode = 2;
    assert(__SendCopy(&route, session, context, &copy, &retry) == OS_EPROTOCOL);
    assert(retry.Slot == 0 && retry.Generation == 0);

    // Copy buffer 1 into the mapping of buffer 2, after the first copy, with
    // the same buffer named again through its own reference.
    memset(&copy, 0, sizeof(copy));
    copy.RequestId = 3;
    copy.Length = 64;
    __AddAccess(&copy, &buffers[1], 1);
    __AddAccess(&copy, &mapping, 3);
    __AddAccess(&copy, &buffers[2], 1);
    copy.Dependencies[0] = first;
    copy.DependencyCount = 1;
    assert(__SendCopy(&route, session, context, &copy, &second) == OS_EOK);

    __Advance(&route, session, 6);
    assert(__Poll(&route, session, &first, &result) == OS_EOK && result == OS_EOK);
    assert(__Poll(&route, session, &second, &result) == OS_EOK && result == OS_EOK);
    __ExpectBytes(&route, session, &buffers[1], 0x5a);
    __ExpectBytes(&route, session, &buffers[2], 0x5a);
}
