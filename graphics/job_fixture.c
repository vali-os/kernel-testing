/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "job_fixture.h"
#include "../../modules/graphics/common/private.h"
#include <assert.h>
#include <string.h>

// More fences than any test core has. GraphicsTestFreeFences holds them all
// at once while it counts.
#define GRAPHICS_TEST_MAX_FENCES 256U

void
GraphicsTestOpenClient(
    _In_    struct GraphicsService*    service,
    _In_    uint64_t                   identity,
    _Out_   struct GraphicsTestClient* clientOut)
{
    uint64_t features = GraphicsServiceFeatures(service);
    uint32_t i;

    memset(clientOut, 0, sizeof(*clientOut));
    clientOut->Caller.Principal = identity;
    clientOut->Caller.Endpoint = identity * 10;
    assert(GraphicsSessionOpen(service, &clientOut->Caller, 1, GRAPHICS_COMMON_VERSION, features,
        &clientOut->Session, &(GrantToken_t) { 0 }) == OS_EOK);
    for (i = 0; i < 2; i++) {
        assert(GraphicsContextCreate(service, &clientOut->Caller, &clientOut->Session,
            i + 1, 0, &clientOut->Contexts[i]) == OS_EOK);
    }
}

struct GraphicsObjectRef
GraphicsTestCreateBuffer(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    uint64_t                         creationId,
    _In_    uint64_t                         size,
    _In_    uint8_t                          value)
{
    struct GraphicsObjectRef buffer;
    uint8_t                  bytes[GRAPHICS_TEST_MAX_COPY];

    assert(size <= sizeof(bytes));
    assert(GraphicsBufferCreate(service, &client->Caller, &client->Session,
        creationId, size, &buffer) == OS_EOK);
    memset(bytes, value, (size_t)size);
    assert(GraphicsBufferWrite(service, &client->Caller, &client->Session,
        &buffer, 0, bytes, (size_t)size) == OS_EOK);
    return buffer;
}

struct GraphicsObjectRef
GraphicsTestMapBuffer(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    uint64_t                         creationId,
    _In_    const struct GraphicsObjectRef*  buffer)
{
    struct GraphicsObjectRef   mapping;
    struct GraphicsMappingInfo info;

    assert(GraphicsMappingCreate(service, &client->Caller, &client->Session,
        creationId, buffer, &mapping, &info) == OS_EOK);
    return mapping;
}

void
GraphicsTestJobInit(
    _Out_   struct GraphicsTestJob*         job,
    _In_    uint64_t                        requestId,
    _In_    const struct GraphicsObjectRef* context)
{
    memset(job, 0, sizeof(*job));
    job->Request.RequestId = requestId;
    job->Request.Context = *context;
    job->Request.Accesses = job->Accesses;
    job->Request.Dependencies = job->Dependencies;
}

void
GraphicsTestJobAccess(
    _InOut_ struct GraphicsTestJob*         job,
    _In_    const struct GraphicsObjectRef* object,
    _In_    enum GraphicsAccessMode         mode)
{
    assert(job->Request.AccessCount < GRAPHICS_TEST_JOB_ENTRIES);
    job->Accesses[job->Request.AccessCount].Object = *object;
    job->Accesses[job->Request.AccessCount].Mode = mode;
    job->Request.AccessCount++;
}

void
GraphicsTestJobDepend(
    _InOut_ struct GraphicsTestJob*         job,
    _In_    const struct GraphicsObjectRef* completion)
{
    assert(job->Request.DependencyCount < GRAPHICS_TEST_JOB_ENTRIES);
    job->Dependencies[job->Request.DependencyCount] = *completion;
    job->Request.DependencyCount++;
}

oserr_t
GraphicsTestSubmitJob(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsTestJob*    job,
    _In_    uint64_t                         length,
    _In_    uint32_t                         delay,
    _Out_   struct GraphicsObjectRef*        completionOut)
{
    struct GraphicsTestCopy copy = { .DelayTicks = delay, .Length = length };

    return GraphicsTestSubmitCopy(service, &client->Caller, &client->Session,
        &job->Request, &copy, completionOut);
}

oserr_t
GraphicsTestSubmitFillJob(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsTestJob*    job,
    _In_    uint64_t                         length,
    _In_    uint8_t                          value,
    _In_    uint32_t                         delay,
    _Out_   struct GraphicsObjectRef*        completionOut)
{
    struct GraphicsTestFill fill = { .Value = value, .DelayTicks = delay, .Length = length };

    return GraphicsTestSubmit(service, &client->Caller, &client->Session,
        &job->Request, &fill, completionOut);
}

oserr_t
GraphicsTestSubmitOrderJob(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsTestJob*    job,
    _In_    uint32_t                         delay,
    _Out_   struct GraphicsObjectRef*        completionOut)
{
    struct GraphicsTestOrder order = { .DelayTicks = delay };

    return GraphicsTestSubmitOrder(service, &client->Caller, &client->Session,
        &job->Request, &order, completionOut);
}

void
GraphicsTestExpectCompletion(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsObjectRef*  completion,
    _In_    oserr_t                          expectedStatus,
    _In_    oserr_t                          expectedResult)
{
    oserr_t result = OS_EUNKNOWN;

    assert(GraphicsCompletionPoll(service, &client->Caller, &client->Session,
        completion, &result) == expectedStatus);
    assert(result == (expectedStatus == OS_EOK ? expectedResult : OS_EUNKNOWN));
}

void
GraphicsTestExpectBytes(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsObjectRef*  buffer,
    _In_    uint64_t                         length,
    _In_    uint8_t                          value)
{
    uint8_t  bytes[GRAPHICS_TEST_MAX_COPY];
    uint64_t i;

    assert(length <= sizeof(bytes));
    memset(bytes, (uint8_t)~value, sizeof(bytes));
    assert(GraphicsBufferRead(service, &client->Caller, &client->Session,
        buffer, 0, bytes, (size_t)length) == OS_EOK);
    for (i = 0; i < length; i++) {
        assert(bytes[i] == value);
    }
}

uint32_t
GraphicsTestPendingUses(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsObjectRef*  buffer)
{
    struct GraphicsBufferInfo info;

    assert(GraphicsBufferQuery(service, &client->Caller, &client->Session,
        buffer, &info) == OS_EOK);
    return info.PendingUses;
}

uint32_t
GraphicsTestContextJobs(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsObjectRef*  context)
{
    struct GraphicsSessionSlot* session;
    struct GraphicsContextSlot* slot;

    // The job counts are private. Rollback tests must see that a rejected job
    // left them unchanged.
    assert(GraphicsFindSession(service, &client->Caller, &client->Session, &session) == OS_EOK);
    assert(GraphicsFindContext(service, session, context, &slot) == OS_EOK);
    return slot->PendingJobs;
}

uint32_t
GraphicsTestMappingJobs(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsObjectRef*  mapping)
{
    struct GraphicsSessionSlot* session;
    struct GraphicsMappingSlot* slot;

    assert(GraphicsFindSession(service, &client->Caller, &client->Session, &session) == OS_EOK);
    assert(GraphicsFindMapping(service, session, mapping, &slot) == OS_EOK);
    return slot->PendingJobs;
}

uint32_t
GraphicsTestFreeFences(
    _In_    struct GraphicsService* service)
{
    OSFenceReference_t fences[GRAPHICS_TEST_MAX_FENCES];
    uint32_t           count = 0;
    uint32_t           i;

    // Only this helper looks at private state. A leaked fence cannot be seen
    // through the public calls until the pool runs out.
    memset(fences, 0, sizeof(fences));
    while (count < GRAPHICS_TEST_MAX_FENCES &&
        OSFencePoolTryTake(&service->Resources.Pool, &fences[count]) == OS_EOK) {
        count++;
    }
    assert(count < GRAPHICS_TEST_MAX_FENCES);
    for (i = 0; i < count; i++) {
        assert(OSFencePoolRelease(&service->Resources.Pool, &fences[i]) == OS_EOK);
    }
    return count;
}

void
GraphicsTestDestroy(
    _In_    struct GraphicsService*           service,
    _In_    const struct GraphicsTestBackend* backend)
{
    assert(GraphicsServiceDestroy(service) == OS_EOK);
    assert(backend->LiveContexts == 0);
    assert(backend->Memory.LiveBuffers == 0);
    assert(backend->Execution.LiveJobs == 0);
    assert(backend->Gpu.LiveMappings == 0);
}
