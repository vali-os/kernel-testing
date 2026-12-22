/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Waits that end early: release of the completion or buffer, session close,
 * client disconnect and service stop. Each case also checks that the jobs go
 * on, that a wait never keeps a session or the service alive, and that wait
 * entries, fences and jobs are all back where they were afterwards. Also new
 * waits in a stopping service, the generation check on reused entries, and a
 * job held in Finishing.
 */
#include "wait_fixture.h"
#include "../../modules/graphics/common/private.h"
#include <assert.h>
#include <stdio.h>

#define TEST_SIZE 64U

/**
 * @brief Advance until the test backend holds no job. Aborts after many ticks.
 * Progress reports OS_EBUSY while a closing session or a stopping service
 * still drains, so that is accepted here.
 */
static void
__Drain(
    _InOut_ struct GraphicsTestBackend* backend,
    _In_    struct GraphicsService*     service)
{
    oserr_t  status;
    uint32_t i;

    for (i = 0; i < 128 && backend->Execution.LiveJobs != 0; i++) {
        status = GraphicsTestAdvance(backend, service, 1);
        assert(status == OS_EOK || status == OS_EBUSY);
    }
    assert(backend->Execution.LiveJobs == 0);
    assert(GraphicsTestAdvance(backend, service, 1) == OS_EOK);
}

static void
__CompletionReleaseEndsWaits(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService*    service;
    struct GraphicsTestClient  client;
    struct GraphicsObjectRef   buffers[2];
    struct GraphicsObjectRef   released;
    struct GraphicsObjectRef   kept;
    uint32_t                   freeFences;
    uint32_t                   firstWait;
    uint32_t                   secondWait;
    uint32_t                   keptWait;
    uint32_t                   completed;

    assert(GraphicsTestCreate(&backend, 201, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 1, &client);
    buffers[0] = GraphicsTestCreateBuffer(service, &client, 1, TEST_SIZE, 0x10);
    buffers[1] = GraphicsTestCreateBuffer(service, &client, 2, TEST_SIZE, 0x11);
    freeFences = GraphicsTestFreeFences(service);
    released = GraphicsTestFill(service, &client, 1, &buffers[0], TEST_SIZE, 0x12, 10);
    kept = GraphicsTestFill(service, &client, 2, &buffers[1], TEST_SIZE, 0x13, 10);
    firstWait = GraphicsTestWaitPending(service, &client, &released, GRAPHICS_WAIT_NO_DEADLINE);
    secondWait = GraphicsTestWaitPending(service, &client, &released, 100);
    keptWait = GraphicsTestWaitPending(service, &client, &kept, GRAPHICS_WAIT_NO_DEADLINE);
    completed = backend.Execution.CompletedJobs;

    // Release ends both waits on that completion at once, with the answer a new
    // wait on the released reference gets. The other wait and the job go on.
    assert(GraphicsCompletionRelease(service, &client.Caller, &client.Session, &released) == OS_EOK);
    GraphicsTestExpectAnswer(service, firstWait, GraphicsWaitOnCompletion,
        GraphicsWaitReplySend, OS_ENOENT, OS_EOK);
    GraphicsTestExpectAnswer(service, secondWait, GraphicsWaitOnCompletion,
        GraphicsWaitReplySend, OS_ENOENT, OS_EOK);
    GraphicsTestExpectPending(service, keptWait);
    assert(backend.Execution.LiveJobs == 2 && backend.Execution.CompletedJobs == completed);
    assert(GraphicsTestPendingUses(service, &client, &buffers[0]) == 1);

    GraphicsTestRunUntilEnded(&backend, service, &client, &kept);
    GraphicsTestExpectAnswer(service, keptWait, GraphicsWaitOnCompletion,
        GraphicsWaitReplySend, OS_EOK, OS_EOK);
    __Drain(&backend, service);
    GraphicsTestExpectBytes(service, &client, &buffers[0], TEST_SIZE, 0x12);

    // Nothing is left behind: no wait entry, and every fence is free again once
    // the last public completion is released.
    assert(GraphicsCompletionRelease(service, &client.Caller, &client.Session, &kept) == OS_EOK);
    assert(GraphicsTestUsedWaits(service) == 0);
    assert(GraphicsTestFreeFences(service) == freeFences);
    GraphicsTestDestroy(service, &backend);
}

static void
__BufferReleaseEndsWaits(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService*    service;
    struct GraphicsTestClient  client;
    struct GraphicsObjectRef   buffer;
    struct GraphicsObjectRef   completion;
    uint32_t                   bufferWait;
    uint32_t                   completionWait;
    uint32_t                   waitIndex = UINT32_MAX;

    assert(GraphicsTestCreate(&backend, 202, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 1, &client);
    buffer = GraphicsTestCreateBuffer(service, &client, 1, TEST_SIZE, 0x20);
    completion = GraphicsTestFill(service, &client, 1, &buffer, TEST_SIZE, 0x21, 10);
    bufferWait = GraphicsTestBufferWaitPending(service, &client, &buffer, GRAPHICS_WAIT_NO_DEADLINE);
    completionWait = GraphicsTestWaitPending(service, &client, &completion, GRAPHICS_WAIT_NO_DEADLINE);

    // Release of the buffer takes the place of release of the completion.
    assert(GraphicsBufferRelease(service, &client.Caller, &client.Session, &buffer) == OS_EOK);
    GraphicsTestExpectAnswer(service, bufferWait, GraphicsWaitOnBuffer,
        GraphicsWaitReplySend, OS_ENOENT, OS_EOK);
    assert(GraphicsBufferWait(service, &client.Caller, &client.Session, &buffer,
        GRAPHICS_WAIT_NO_DEADLINE, &waitIndex) == OS_ENOENT);

    // The job keeps the storage and runs to its end. The completion wait asks
    // about the job, which goes on, so it is answered normally.
    GraphicsTestExpectPending(service, completionWait);
    assert(backend.Memory.LiveBuffers == 1);
    GraphicsTestRunUntilEnded(&backend, service, &client, &completion);
    GraphicsTestExpectAnswer(service, completionWait, GraphicsWaitOnCompletion,
        GraphicsWaitReplySend, OS_EOK, OS_EOK);
    assert(backend.Memory.LiveBuffers == 0 && GraphicsTestUsedWaits(service) == 0);
    GraphicsTestDestroy(service, &backend);
}

static void
__SessionCloseEndsWaits(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService*    service;
    struct GraphicsTestClient  client;
    struct GraphicsTestClient  other;
    struct GraphicsObjectRef   buffer;
    struct GraphicsObjectRef   otherBuffer;
    struct GraphicsObjectRef   completion;
    struct GraphicsObjectRef   otherCompletion;
    struct GraphicsSessionInfo info;
    uint32_t                   allFences;
    uint32_t                   completionWait;
    uint32_t                   bufferWait;
    uint32_t                   otherWait;

    assert(GraphicsTestCreate(&backend, 203, &service) == OS_EOK);
    allFences = GraphicsTestFreeFences(service);
    GraphicsTestOpenClient(service, 1, &client);
    GraphicsTestOpenClient(service, 2, &other);
    buffer = GraphicsTestCreateBuffer(service, &client, 1, TEST_SIZE, 0x30);
    otherBuffer = GraphicsTestCreateBuffer(service, &other, 1, TEST_SIZE, 0x31);
    completion = GraphicsTestFill(service, &client, 1, &buffer, TEST_SIZE, 0x32, 10);
    otherCompletion = GraphicsTestFill(service, &other, 1, &otherBuffer, TEST_SIZE, 0x33, 10);
    completionWait = GraphicsTestWaitPending(service, &client, &completion, GRAPHICS_WAIT_NO_DEADLINE);
    bufferWait = GraphicsTestBufferWaitPending(service, &client, &buffer, GRAPHICS_WAIT_NO_DEADLINE);
    otherWait = GraphicsTestWaitPending(service, &other, &otherCompletion, GRAPHICS_WAIT_NO_DEADLINE);

    // Close drops every public reference, so the waits end with OS_ENOENT at
    // once, while close itself waits for the job to drain.
    assert(GraphicsSessionClose(service, &client.Caller, &client.Session) == OS_EBUSY);
    GraphicsTestExpectAnswer(service, completionWait, GraphicsWaitOnCompletion,
        GraphicsWaitReplySend, OS_ENOENT, OS_EOK);
    GraphicsTestExpectAnswer(service, bufferWait, GraphicsWaitOnBuffer,
        GraphicsWaitReplySend, OS_ENOENT, OS_EOK);
    GraphicsTestExpectPending(service, otherWait);

    // The other session's wait finishes, and its answer is not taken yet. That
    // finished entry does not keep the other session open either.
    __Drain(&backend, service);
    assert(GraphicsSessionQuery(service, &client.Caller, &client.Session, &info) == OS_ENOENT);
    assert(GraphicsTestUsedWaits(service) == 1);
    assert(GraphicsSessionClose(service, &other.Caller, &other.Session) == OS_EOK);
    GraphicsTestExpectAnswer(service, otherWait, GraphicsWaitOnCompletion,
        GraphicsWaitReplySend, OS_EOK, OS_EOK);
    assert(GraphicsTestUsedWaits(service) == 0);
    assert(GraphicsTestFreeFences(service) == allFences);
    assert(backend.Memory.LiveBuffers == 0);
    GraphicsTestDestroy(service, &backend);
}

static void
__DisconnectEndsWaits(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService*    service;
    struct GraphicsTestClient  client;
    struct GraphicsTestClient  other;
    struct GraphicsObjectRef   buffers[2];
    struct GraphicsObjectRef   otherBuffer;
    struct GraphicsObjectRef   ended;
    struct GraphicsObjectRef   pending;
    struct GraphicsObjectRef   otherCompletion;
    uint32_t                   allFences;
    uint32_t                   finishedWait;
    uint32_t                   pendingWait;
    uint32_t                   bufferWait;
    uint32_t                   otherWait;

    assert(GraphicsTestCreate(&backend, 204, &service) == OS_EOK);
    allFences = GraphicsTestFreeFences(service);
    GraphicsTestOpenClient(service, 1, &client);
    GraphicsTestOpenClient(service, 2, &other);
    buffers[0] = GraphicsTestCreateBuffer(service, &client, 1, TEST_SIZE, 0x40);
    buffers[1] = GraphicsTestCreateBuffer(service, &client, 2, TEST_SIZE, 0x41);
    otherBuffer = GraphicsTestCreateBuffer(service, &other, 1, TEST_SIZE, 0x42);
    ended = GraphicsTestFill(service, &client, 1, &buffers[0], TEST_SIZE, 0x43, 0);
    pending = GraphicsTestFill(service, &client, 2, &buffers[1], TEST_SIZE, 0x44, 20);
    otherCompletion = GraphicsTestFill(service, &other, 1, &otherBuffer, TEST_SIZE, 0x45, 20);
    finishedWait = GraphicsTestWaitPending(service, &client, &ended, GRAPHICS_WAIT_NO_DEADLINE);
    GraphicsTestRunUntilEnded(&backend, service, &client, &ended);
    pendingWait = GraphicsTestWaitPending(service, &client, &pending, GRAPHICS_WAIT_NO_DEADLINE);
    bufferWait = GraphicsTestBufferWaitPending(service, &client, &buffers[1], GRAPHICS_WAIT_NO_DEADLINE);
    otherWait = GraphicsTestWaitPending(service, &other, &otherCompletion, GRAPHICS_WAIT_NO_DEADLINE);

    // No reply can reach a disconnected client. Its pending waits end with
    // OS_ENOTCONNECTED and no reply. A wait that had finished but was not
    // handed over keeps its answer but loses its reply too. Every entry must
    // still be taken, so the protocol layer frees its kept request.
    assert(GraphicsServiceDisconnect(service, client.Caller.Endpoint) == OS_EBUSY);
    GraphicsTestExpectAnswer(service, finishedWait, GraphicsWaitOnCompletion,
        GraphicsWaitReplyNone, OS_EOK, OS_EOK);
    GraphicsTestExpectAnswer(service, pendingWait, GraphicsWaitOnCompletion,
        GraphicsWaitReplyNone, OS_ENOTCONNECTED, OS_EOK);
    GraphicsTestExpectAnswer(service, bufferWait, GraphicsWaitOnBuffer,
        GraphicsWaitReplyNone, OS_ENOTCONNECTED, OS_EOK);
    GraphicsTestExpectPending(service, otherWait);

    // The disconnected session's job drains without its client. The other
    // session's wait is answered normally.
    __Drain(&backend, service);
    GraphicsTestExpectAnswer(service, otherWait, GraphicsWaitOnCompletion,
        GraphicsWaitReplySend, OS_EOK, OS_EOK);
    assert(GraphicsSessionClose(service, &other.Caller, &other.Session) == OS_EOK);
    assert(GraphicsTestUsedWaits(service) == 0);
    assert(GraphicsTestFreeFences(service) == allFences);
    GraphicsTestDestroy(service, &backend);
}

static void
__StopEndsWaits(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService*    service;
    struct GraphicsTestClient  client;
    struct GraphicsObjectRef   buffers[2];
    struct GraphicsObjectRef   ended;
    struct GraphicsObjectRef   pending;
    uint32_t                   finishedWait;
    uint32_t                   pendingWait;
    uint32_t                   bufferWait;

    assert(GraphicsTestCreate(&backend, 205, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 1, &client);
    buffers[0] = GraphicsTestCreateBuffer(service, &client, 1, TEST_SIZE, 0x50);
    buffers[1] = GraphicsTestCreateBuffer(service, &client, 2, TEST_SIZE, 0x51);
    ended = GraphicsTestFill(service, &client, 1, &buffers[0], TEST_SIZE, 0x52, 0);
    pending = GraphicsTestFill(service, &client, 2, &buffers[1], TEST_SIZE, 0x53, 20);
    finishedWait = GraphicsTestWaitPending(service, &client, &ended, GRAPHICS_WAIT_NO_DEADLINE);
    GraphicsTestRunUntilEnded(&backend, service, &client, &ended);
    pendingWait = GraphicsTestWaitPending(service, &client, &pending, GRAPHICS_WAIT_NO_DEADLINE);

    // Stopping ends pending waits with OS_ECANCELLED. A finished wait keeps its
    // answer. The job goes on and still completes.
    GraphicsServiceEndWaits(service);
    GraphicsTestExpectAnswer(service, pendingWait, GraphicsWaitOnCompletion,
        GraphicsWaitReplySend, OS_ECANCELLED, OS_EOK);
    GraphicsTestExpectAnswer(service, finishedWait, GraphicsWaitOnCompletion,
        GraphicsWaitReplySend, OS_EOK, OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &pending, OS_EINPROGRESS, OS_EOK);

    // Destroy ends waits itself. It is busy only because of the running job.
    // One ended wait is taken. The other one is never taken, and destroy still
    // succeeds once the job has drained.
    (void)GraphicsTestWaitPending(service, &client, &pending, GRAPHICS_WAIT_NO_DEADLINE);
    bufferWait = GraphicsTestBufferWaitPending(service, &client, &buffers[1], GRAPHICS_WAIT_NO_DEADLINE);
    assert(GraphicsServiceDestroy(service) == OS_EBUSY);
    GraphicsTestExpectAnswer(service, bufferWait, GraphicsWaitOnBuffer,
        GraphicsWaitReplySend, OS_ECANCELLED, OS_EOK);
    __Drain(&backend, service);
    assert(GraphicsTestUsedWaits(service) == 1);
    GraphicsTestDestroy(service, &backend);
}

static void
__StoppingServiceAnswersAtOnce(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService*    service;
    struct GraphicsTestClient  client;
    struct GraphicsObjectRef   buffer;
    struct GraphicsObjectRef   completion;
    struct GraphicsObjectRef   stale;
    uint32_t                   pendingWait;
    uint32_t                   waitIndex = UINT32_MAX;
    oserr_t                    result = OS_EUNKNOWN;

    assert(GraphicsTestCreate(&backend, 208, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 1, &client);
    buffer = GraphicsTestCreateBuffer(service, &client, 1, TEST_SIZE, 0x60);
    completion = GraphicsTestFill(service, &client, 1, &buffer, TEST_SIZE, 0x61, 20);
    pendingWait = GraphicsTestWaitPending(service, &client, &completion, GRAPHICS_WAIT_NO_DEADLINE);

    // Destroy is busy while the job drains. The service is stopping now, so a
    // new wait of either kind is answered OS_ECANCELLED at once. That comes
    // before the reference is looked at, so a stale one gets it too.
    assert(GraphicsServiceDestroy(service) == OS_EBUSY);
    assert(GraphicsTestUsedWaits(service) == 1);
    assert(GraphicsCompletionWait(service, &client.Caller, &client.Session, &completion,
        GRAPHICS_WAIT_NO_DEADLINE, &waitIndex, &result) == OS_ECANCELLED);
    assert(GraphicsBufferWait(service, &client.Caller, &client.Session, &buffer,
        GRAPHICS_WAIT_NO_DEADLINE, &waitIndex) == OS_ECANCELLED);
    stale = completion;
    stale.Generation++;
    assert(GraphicsCompletionWait(service, &client.Caller, &client.Session, &stale,
        GRAPHICS_WAIT_NO_DEADLINE, &waitIndex, &result) == OS_ECANCELLED);
    assert(waitIndex == UINT32_MAX && result == OS_EUNKNOWN);
    assert(GraphicsTestUsedWaits(service) == 1);
    GraphicsTestExpectAnswer(service, pendingWait, GraphicsWaitOnCompletion,
        GraphicsWaitReplySend, OS_ECANCELLED, OS_EOK);
    __Drain(&backend, service);
    GraphicsTestDestroy(service, &backend);
}

static void
__ChangedGenerationEndsWaits(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService*    service;
    struct GraphicsTestClient  client;
    struct GraphicsObjectRef   buffer;
    struct GraphicsObjectRef   completion;
    struct GraphicsJobSlot*    job;
    struct GraphicsBufferSlot* entry;
    uint32_t                   completionWait;
    uint32_t                   bufferWait;

    assert(GraphicsTestCreate(&backend, 209, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 1, &client);
    buffer = GraphicsTestCreateBuffer(service, &client, 1, TEST_SIZE, 0x70);
    completion = GraphicsTestFill(service, &client, 1, &buffer, TEST_SIZE, 0x71, 20);
    completionWait = GraphicsTestWaitPending(service, &client, &completion, GRAPHICS_WAIT_NO_DEADLINE);
    bufferWait = GraphicsTestBufferWaitPending(service, &client, &buffer, GRAPHICS_WAIT_NO_DEADLINE);

    // No public call can reuse an entry while a wait on it is pending, because
    // every release checks waits at once. So this case changes the private
    // generations directly, as if an entry had been reused. The waits must
    // then see a reference that no longer resolves.
    job = GraphicsTestJobEntry(service, &client, &completion);
    entry = GraphicsTestBufferEntry(service, &client, &buffer);
    job->Generation++;
    assert(GraphicsTestAdvance(&backend, service, 1) == OS_EOK);
    GraphicsTestExpectAnswer(service, completionWait, GraphicsWaitOnCompletion,
        GraphicsWaitReplySend, OS_ENOENT, OS_EOK);
    GraphicsTestExpectPending(service, bufferWait);
    entry->Generation++;
    assert(GraphicsTestAdvance(&backend, service, 1) == OS_EOK);
    GraphicsTestExpectAnswer(service, bufferWait, GraphicsWaitOnBuffer,
        GraphicsWaitReplySend, OS_ENOENT, OS_EOK);

    // Put the generations back, so the references resolve again for cleanup.
    job->Generation--;
    entry->Generation--;
    GraphicsTestRunUntilEnded(&backend, service, &client, &completion);
    GraphicsTestDestroy(service, &backend);
}

static void
__FinishingJobIsPending(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService*    service;
    struct GraphicsTestClient  client;
    struct GraphicsObjectRef   buffer;
    struct GraphicsObjectRef   completion;
    struct GraphicsJobSlot*    job;
    uint32_t                   generation;
    uint32_t                   waitIndex;

    assert(GraphicsTestCreate(&backend, 210, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 1, &client);
    buffer = GraphicsTestCreateBuffer(service, &client, 1, TEST_SIZE, 0x80);
    completion = GraphicsTestFill(service, &client, 1, &buffer, TEST_SIZE, 0x81, 2);
    assert(GraphicsTestAdvance(&backend, service, 1) == OS_EOK);
    job = GraphicsTestJobEntry(service, &client, &completion);

    // Make the libos finish step fail once, as job_lifetime_test.c does: the
    // job's own completion reference gets another generation. The job then
    // stays Finishing, and both poll and a wait report it as pending.
    generation = job->Access.Completion.Generation;
    job->Access.Completion.Generation = generation + 1000;
    assert(GraphicsTestAdvance(&backend, service, 3) == OS_ENOENT);
    assert(job->State == GraphicsJobFinishing);
    GraphicsTestExpectCompletion(service, &client, &completion, OS_EINPROGRESS, OS_EOK);
    waitIndex = GraphicsTestWaitPending(service, &client, &completion, GRAPHICS_WAIT_NO_DEADLINE);

    // The retry succeeds, and the same progress call answers the wait.
    job->Access.Completion.Generation = generation;
    assert(GraphicsTestAdvance(&backend, service, 1) == OS_EOK);
    GraphicsTestExpectAnswer(service, waitIndex, GraphicsWaitOnCompletion,
        GraphicsWaitReplySend, OS_EOK, OS_EOK);

    // A completion is pending until common cleanup is done, also when its
    // fence has already ended. A job put back into Finishing by hand shows
    // that the state is checked as well as the fence.
    job->State = GraphicsJobFinishing;
    GraphicsTestExpectCompletion(service, &client, &completion, OS_EINPROGRESS, OS_EOK);
    waitIndex = GraphicsTestWaitPending(service, &client, &completion, GRAPHICS_WAIT_NO_DEADLINE);
    job->State = GraphicsJobComplete;
    assert(GraphicsTestAdvance(&backend, service, 1) == OS_EOK);
    GraphicsTestExpectAnswer(service, waitIndex, GraphicsWaitOnCompletion,
        GraphicsWaitReplySend, OS_EOK, OS_EOK);
    GraphicsTestDestroy(service, &backend);
}

static oserr_t
__CreateContext(
    _In_    void*    device,
    _In_    uint32_t flags,
    _Out_   void**   contextOut)
{
    (void)flags;
    *contextOut = device;
    return OS_EOK;
}

static oserr_t
__DestroyContext(
    _In_    void* device,
    _InOut_ void* context)
{
    (void)device;
    (void)context;
    return OS_EOK;
}

static void
__ContextOnlyService(void)
{
    static const struct GraphicsContextOps contexts = {
        .Create = __CreateContext,
        .Destroy = __DestroyContext
    };
    struct GraphicsDeviceInfo info = {
        .DeviceId = 1,
        .DeviceGeneration = 206,
        .Backend = GraphicsBackendTest,
        .MaxSessions = 1,
        .MaxContextsPerSession = 1
    };
    struct GraphicsBackend    operations = { .Contexts = &contexts };
    struct GraphicsService*   service;
    struct GraphicsCaller     caller = { .Principal = 1, .Endpoint = 10 };
    struct GraphicsSessionRef session;
    struct GraphicsObjectRef  reference = { .Slot = 1, .Generation = 1, .Type = GraphicsObjectCompletion };
    struct GraphicsWaitAnswer answer;
    uint32_t                  waitIndex = UINT32_MAX;
    oserr_t                   result;

    // A service without buffers has no wait table. Waits find nothing, and
    // progress, disconnect and destroy have no waits to look at.
    assert(GraphicsServiceCreate(&info, &operations, GraphicsHandleHostOps(), &service) == OS_EOK);
    assert(GraphicsSessionOpen(service, &caller, 1, GRAPHICS_COMMON_VERSION, 0, &session,
        &(GrantToken_t) { 0 }) == OS_EOK);
    assert(GraphicsWaitCapacity(service) == 0);
    assert(GraphicsCompletionWait(service, &caller, &session, &reference,
        GRAPHICS_WAIT_NO_DEADLINE, &waitIndex, &result) == OS_ENOENT);
    reference.Type = GraphicsObjectBuffer;
    assert(GraphicsBufferWait(service, &caller, &session, &reference,
        GRAPHICS_WAIT_NO_DEADLINE, &waitIndex) == OS_ENOENT);
    assert(GraphicsWaitTake(service, 0, &answer) == OS_ENOENT);
    assert(GraphicsServiceProgress(service, 1) == OS_EOK);
    GraphicsServiceEndWaits(service);
    assert(GraphicsServiceDisconnect(service, caller.Endpoint) == OS_EOK);
    assert(GraphicsServiceDestroy(service) == OS_EOK);
}

int
main(void)
{
    __CompletionReleaseEndsWaits();
    __BufferReleaseEndsWaits();
    __SessionCloseEndsWaits();
    __DisconnectEndsWaits();
    __StopEndsWaits();
    __StoppingServiceAnswersAtOnce();
    __ChangedGenerationEndsWaits();
    __FinishingJobIsPending();
    __ContextOnlyService();
    puts("graphics wait lifetimes: release, close, disconnect and stop passed");
    return 0;
}
