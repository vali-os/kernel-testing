/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "wait_fixture.h"
#include "../../modules/graphics/common/private.h"
#include <assert.h>

// More progress calls than any test job needs to end.
#define GRAPHICS_TEST_MAX_RUN 64U

struct GraphicsObjectRef
GraphicsTestFill(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    uint64_t                         requestId,
    _In_    const struct GraphicsObjectRef*  buffer,
    _In_    uint64_t                         size,
    _In_    uint8_t                          value,
    _In_    uint32_t                         delay)
{
    struct GraphicsTestJob   job;
    struct GraphicsObjectRef completion;

    GraphicsTestJobInit(&job, requestId, &client->Contexts[0]);
    GraphicsTestJobAccess(&job, buffer, GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitFillJob(service, client, &job, size, value, delay, &completion) == OS_EOK);
    return completion;
}

uint32_t
GraphicsTestWaitPending(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsObjectRef*  completion,
    _In_    uint64_t                         deadline)
{
    uint32_t waitIndex = UINT32_MAX;
    oserr_t  result = OS_EUNKNOWN;

    assert(GraphicsCompletionWait(service, &client->Caller, &client->Session,
        completion, deadline, &waitIndex, &result) == OS_EINPROGRESS);
    assert(result == OS_EUNKNOWN && waitIndex < GraphicsWaitCapacity(service));
    return waitIndex;
}

uint32_t
GraphicsTestBufferWaitPending(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsObjectRef*  buffer,
    _In_    uint64_t                         deadline)
{
    uint32_t waitIndex = UINT32_MAX;

    assert(GraphicsBufferWait(service, &client->Caller, &client->Session,
        buffer, deadline, &waitIndex) == OS_EINPROGRESS);
    assert(waitIndex < GraphicsWaitCapacity(service));
    return waitIndex;
}

void
GraphicsTestExpectPending(
    _In_    struct GraphicsService* service,
    _In_    uint32_t                waitIndex)
{
    struct GraphicsWaitAnswer answer = { 0 };

    assert(GraphicsWaitTake(service, waitIndex, &answer) == OS_EINPROGRESS);
    assert(answer.Status == OS_EOK && answer.Target == 0);
}

void
GraphicsTestExpectAnswer(
    _In_    struct GraphicsService* service,
    _In_    uint32_t                waitIndex,
    _In_    enum GraphicsWaitTarget target,
    _In_    enum GraphicsWaitReply  reply,
    _In_    oserr_t                 status,
    _In_    oserr_t                 result)
{
    struct GraphicsWaitAnswer answer = { 0 };

    assert(GraphicsWaitTake(service, waitIndex, &answer) == OS_EOK);
    assert(answer.Target == target && answer.Reply == reply);
    assert(answer.Status == status && answer.Result == result);
    assert(GraphicsWaitTake(service, waitIndex, &answer) == OS_ENOENT);
}

uint32_t
GraphicsTestUsedWaits(
    _In_    struct GraphicsService* service)
{
    uint32_t used = 0;
    uint32_t i;

    for (i = 0; i < GraphicsWaitCapacity(service); i++) {
        if (service->Resources.Waits[i].State != GraphicsWaitFree) {
            used++;
        }
    }
    return used;
}

void
GraphicsTestRunUntilEnded(
    _InOut_ struct GraphicsTestBackend*      backend,
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsObjectRef*  completion)
{
    oserr_t  result;
    uint32_t i;

    for (i = 0; i < GRAPHICS_TEST_MAX_RUN; i++) {
        if (GraphicsCompletionPoll(service, &client->Caller, &client->Session,
            completion, &result) == OS_EOK) {
            return;
        }
        assert(GraphicsTestAdvance(backend, service, 1) == OS_EOK);
    }
    assert(0 && "the job did not end");
}

uint32_t
GraphicsTestPendingWaitIndex(
    _In_    struct GraphicsService* service)
{
    uint32_t i;

    for (i = 0; i < GraphicsWaitCapacity(service); i++) {
        if (service->Resources.Waits[i].State == GraphicsWaitPending) {
            return i;
        }
    }
    assert(0 && "no pending wait");
    return UINT32_MAX;
}

struct GraphicsJobSlot*
GraphicsTestJobEntry(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsObjectRef*  completion)
{
    struct GraphicsSessionSlot* session;
    struct GraphicsJobSlot*     job;

    assert(GraphicsFindSession(service, &client->Caller, &client->Session, &session) == OS_EOK);
    assert(GraphicsFindCompletion(service, session, completion, &job) == OS_EOK);
    return job;
}

struct GraphicsBufferSlot*
GraphicsTestBufferEntry(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsObjectRef*  buffer)
{
    struct GraphicsSessionSlot* session;
    struct GraphicsBufferSlot*  entry;

    assert(GraphicsFindSession(service, &client->Caller, &client->Session, &session) == OS_EOK);
    assert(GraphicsFindBuffer(service, session, buffer, &entry) == OS_EOK);
    return entry;
}
