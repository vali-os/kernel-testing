/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Waits on the jobs of a session by request ID (GraphicsJobsWait, wire
 * operation wait_jobs). The ordering-only test job lets each case decide
 * which jobs are still pending without touching bytes. One case changes a
 * private completion generation to make the libos finish step fail, as the
 * finish retry tests do, and says so where it does it.
 */
#include "wait_fixture.h"
#include "../../modules/graphics/common/private.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

/** One test core with one client, a mapped buffer and a plain buffer. */
struct __Fixture {
    struct GraphicsTestBackend Backend;
    struct GraphicsService*    Service;
    struct GraphicsTestClient  Client;
    struct GraphicsObjectRef   Buffer;
    struct GraphicsObjectRef   Mapping;
};

static void
__CreateFixture(
    _Out_   struct __Fixture* fixture,
    _In_    uint64_t          generation)
{
    struct GraphicsObjectRef mapped;

    memset(fixture, 0, sizeof(*fixture));
    assert(GraphicsTestCreate(&fixture->Backend, generation, &fixture->Service) == OS_EOK);
    GraphicsTestOpenClient(fixture->Service, 1, &fixture->Client);
    fixture->Buffer = GraphicsTestCreateBuffer(fixture->Service, &fixture->Client, 1, 64, 0x11);
    mapped = GraphicsTestCreateBuffer(fixture->Service, &fixture->Client, 2, 64, 0x12);
    fixture->Mapping = GraphicsTestMapBuffer(fixture->Service, &fixture->Client, 1, &mapped);
}

/** Submit an ordering-only list job that reads the plain buffer. */
static struct GraphicsObjectRef
__ListJob(
    _InOut_ struct __Fixture* fixture,
    _In_    uint64_t          requestId,
    _In_    uint32_t          context,
    _In_    uint32_t          delay)
{
    struct GraphicsTestJob   job;
    struct GraphicsObjectRef completion;

    GraphicsTestJobInit(&job, requestId, &fixture->Client.Contexts[context]);
    GraphicsTestJobAccess(&job, &fixture->Buffer, GraphicsAccessRead);
    assert(GraphicsTestSubmitOrderJob(fixture->Service, &fixture->Client, &job, delay, &completion) == OS_EOK);
    return completion;
}

/** Submit an ordering-only session job. */
static struct GraphicsObjectRef
__SessionJob(
    _InOut_ struct __Fixture* fixture,
    _In_    uint64_t          requestId,
    _In_    uint32_t          delay)
{
    struct GraphicsTestJob   job;
    struct GraphicsObjectRef completion;

    GraphicsTestJobInit(&job, requestId, &fixture->Client.Contexts[0]);
    job.Request.Form = GraphicsJobFormSession;
    GraphicsTestJobAccess(&job, &fixture->Mapping, GraphicsAccessWrite);
    assert(GraphicsTestSubmitOrderJob(fixture->Service, &fixture->Client, &job, delay, &completion) == OS_EOK);
    return completion;
}

static oserr_t
__Wait(
    _InOut_ struct __Fixture* fixture,
    _In_    uint64_t          requestId,
    _In_    uint64_t          deadline,
    _Out_   uint32_t*         waitIndexOut)
{
    *waitIndexOut = UINT32_MAX;
    return GraphicsJobsWait(fixture->Service, &fixture->Client.Caller, &fixture->Client.Session,
        requestId, deadline, waitIndexOut);
}

/** A wait that must be registered. Returns its index. */
static uint32_t
__WaitPending(
    _InOut_ struct __Fixture* fixture,
    _In_    uint64_t          requestId,
    _In_    uint64_t          deadline)
{
    uint32_t waitIndex;

    assert(__Wait(fixture, requestId, deadline, &waitIndex) == OS_EINPROGRESS);
    assert(waitIndex < GraphicsWaitCapacity(fixture->Service));
    return waitIndex;
}

static void
__ExpectAnswer(
    _InOut_ struct __Fixture* fixture,
    _In_    uint32_t          waitIndex,
    _In_    oserr_t           status)
{
    GraphicsTestExpectAnswer(fixture->Service, waitIndex, GraphicsWaitOnJobs, GraphicsWaitReplySend,
        status, OS_EOK);
}

static void
__RunUntilEnded(
    _InOut_ struct __Fixture*               fixture,
    _In_    const struct GraphicsObjectRef* completion)
{
    GraphicsTestRunUntilEnded(&fixture->Backend, fixture->Service, &fixture->Client, completion);
}

/**
 * Nothing at or below the ID pending: answered at once, also while a later
 * job is pending. The last such job ending answers a registered wait, while
 * a later job, in another context, still runs. That is the point of the wait.
 */
static void
__AnsweredWhenCoveredJobsEnd(void)
{
    struct __Fixture         fixture;
    struct GraphicsObjectRef first;
    struct GraphicsObjectRef second;
    struct GraphicsObjectRef third;
    uint32_t                 waitIndex;
    oserr_t                  result;

    __CreateFixture(&fixture, 601);
    first = __ListJob(&fixture, 1, 0, 1);
    __RunUntilEnded(&fixture, &first);
    second = __ListJob(&fixture, 2, 0, 2);
    third = __ListJob(&fixture, 3, 1, 9);
    assert(__Wait(&fixture, 1, GRAPHICS_WAIT_NO_DEADLINE, &waitIndex) == OS_EOK);
    assert(waitIndex == UINT32_MAX);
    assert(GraphicsTestUsedWaits(fixture.Service) == 0);

    waitIndex = __WaitPending(&fixture, 2, GRAPHICS_WAIT_NO_DEADLINE);
    __RunUntilEnded(&fixture, &second);
    __ExpectAnswer(&fixture, waitIndex, OS_EOK);
    assert(GraphicsCompletionPoll(fixture.Service, &fixture.Client.Caller, &fixture.Client.Session,
        &third, &result) == OS_EINPROGRESS);

    waitIndex = __WaitPending(&fixture, 3, GRAPHICS_WAIT_NO_DEADLINE);
    __RunUntilEnded(&fixture, &third);
    __ExpectAnswer(&fixture, waitIndex, OS_EOK);
    GraphicsTestDestroy(fixture.Service, &fixture.Backend);
}

/**
 * A failed job has ended, and no result is reported. Session jobs count
 * like list jobs. A released completion changes nothing.
 */
static void
__FailedSessionAndReleased(void)
{
    struct __Fixture         fixture;
    struct GraphicsObjectRef failed;
    struct GraphicsObjectRef session;
    struct GraphicsObjectRef list;
    uint32_t                 waitIndex;

    __CreateFixture(&fixture, 602);
    fixture.Backend.Execution.Result = OS_EDEVFAULT;
    failed = __ListJob(&fixture, 1, 0, 2);
    fixture.Backend.Execution.Result = OS_EOK;
    waitIndex = __WaitPending(&fixture, 1, GRAPHICS_WAIT_NO_DEADLINE);
    __RunUntilEnded(&fixture, &failed);
    __ExpectAnswer(&fixture, waitIndex, OS_EOK);

    session = __SessionJob(&fixture, 2, 3);
    assert(GraphicsCompletionRelease(fixture.Service, &fixture.Client.Caller, &fixture.Client.Session,
        &session) == OS_EOK);
    waitIndex = __WaitPending(&fixture, 2, GRAPHICS_WAIT_NO_DEADLINE);
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 2) == OS_EOK);
    GraphicsTestExpectPending(fixture.Service, waitIndex);
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 2) == OS_EOK);
    __ExpectAnswer(&fixture, waitIndex, OS_EOK);

    // A list job accepted after a session job is covered once both ended.
    session = __SessionJob(&fixture, 3, 2);
    list = __ListJob(&fixture, 4, 1, 1);
    waitIndex = __WaitPending(&fixture, 4, GRAPHICS_WAIT_NO_DEADLINE);
    __RunUntilEnded(&fixture, &session);
    GraphicsTestExpectPending(fixture.Service, waitIndex);
    __RunUntilEnded(&fixture, &list);
    __ExpectAnswer(&fixture, waitIndex, OS_EOK);
    GraphicsTestDestroy(fixture.Service, &fixture.Backend);
}

/** Deadline zero polls and keeps nothing. A deadline passes, and the job goes on. */
static void
__Deadlines(void)
{
    struct __Fixture         fixture;
    struct GraphicsObjectRef completion;
    uint32_t                 waitIndex;
    oserr_t                  result;

    __CreateFixture(&fixture, 603);
    completion = __ListJob(&fixture, 1, 0, 50);
    assert(__Wait(&fixture, 1, 0, &waitIndex) == OS_ETIMEOUT);
    assert(GraphicsTestUsedWaits(fixture.Service) == 0);

    fixture.Backend.Now = 1000;
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 1) == OS_EOK);
    waitIndex = __WaitPending(&fixture, 1, 1500);
    fixture.Backend.Now = 1499;
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 1) == OS_EOK);
    GraphicsTestExpectPending(fixture.Service, waitIndex);
    fixture.Backend.Now = 1500;
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 1) == OS_EOK);
    __ExpectAnswer(&fixture, waitIndex, OS_ETIMEOUT);
    assert(GraphicsCompletionPoll(fixture.Service, &fixture.Client.Caller, &fixture.Client.Session,
        &completion, &result) == OS_EINPROGRESS);
    __RunUntilEnded(&fixture, &completion);
    GraphicsTestDestroy(fixture.Service, &fixture.Backend);
}

/**
 * The request ID rules: zero and an ID above the newest accepted job are
 * refused, also the ID of a job that admission refused. Another caller is
 * refused before the ID is looked at.
 */
static void
__RequestIdRules(void)
{
    struct __Fixture          fixture;
    struct GraphicsTestJob    job;
    struct GraphicsObjectRef  completion;
    struct GraphicsObjectRef  refused;
    struct GraphicsCaller     stranger = { .Principal = 99, .Endpoint = 990 };
    uint32_t                  waitIndex;

    __CreateFixture(&fixture, 604);
    assert(__Wait(&fixture, 1, 0, &waitIndex) == OS_EINVALPARAMS);
    completion = __ListJob(&fixture, 1, 0, 3);
    assert(__Wait(&fixture, 0, 0, &waitIndex) == OS_EINVALPARAMS);
    assert(__Wait(&fixture, 2, 0, &waitIndex) == OS_EINVALPARAMS);
    fixture.Backend.Execution.FailPrepare = true;
    GraphicsTestJobInit(&job, 2, &fixture.Client.Contexts[0]);
    GraphicsTestJobAccess(&job, &fixture.Buffer, GraphicsAccessRead);
    assert(GraphicsTestSubmitOrderJob(fixture.Service, &fixture.Client, &job, 1, &refused) == OS_EOOM);
    fixture.Backend.Execution.FailPrepare = false;
    assert(__Wait(&fixture, 2, 0, &waitIndex) == OS_EINVALPARAMS);
    assert(GraphicsJobsWait(fixture.Service, &stranger, &fixture.Client.Session, 1, 0,
        &waitIndex) == OS_EPERMISSIONS);
    assert(__Wait(&fixture, 1, 0, &waitIndex) == OS_ETIMEOUT);
    assert(GraphicsTestUsedWaits(fixture.Service) == 0);
    __RunUntilEnded(&fixture, &completion);
    GraphicsTestDestroy(fixture.Service, &fixture.Backend);
}

/**
 * Session close ends a pending wait with OS_ENOENT, and a new wait in the
 * closing session gets OS_ENOENT. A stopping service ends pending waits with
 * OS_ECANCELLED and answers new ones the same at once.
 */
static void
__CloseAndStop(void)
{
    struct __Fixture         fixture;
    struct GraphicsTestClient other;
    uint32_t                 waitIndex;
    uint32_t                 otherWait;

    __CreateFixture(&fixture, 605);
    GraphicsTestOpenClient(fixture.Service, 2, &other);
    (void)__ListJob(&fixture, 1, 0, 3);
    waitIndex = __WaitPending(&fixture, 1, GRAPHICS_WAIT_NO_DEADLINE);
    assert(GraphicsSessionClose(fixture.Service, &fixture.Client.Caller, &fixture.Client.Session) == OS_EBUSY);
    __ExpectAnswer(&fixture, waitIndex, OS_ENOENT);
    assert(__Wait(&fixture, 1, GRAPHICS_WAIT_NO_DEADLINE, &waitIndex) == OS_ENOENT);

    // The closing session stays busy until its job ends on the fourth tick.
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 3) == OS_EBUSY);
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 1) == OS_EOK);

    // The second client: a pending wait, then the service stops.
    fixture.Client = other;
    fixture.Buffer = GraphicsTestCreateBuffer(fixture.Service, &other, 1, 64, 0x22);
    (void)__ListJob(&fixture, 1, 0, 3);
    otherWait = __WaitPending(&fixture, 1, GRAPHICS_WAIT_NO_DEADLINE);
    assert(GraphicsServiceDestroy(fixture.Service) == OS_EBUSY);
    __ExpectAnswer(&fixture, otherWait, OS_ECANCELLED);
    assert(__Wait(&fixture, 1, GRAPHICS_WAIT_NO_DEADLINE, &waitIndex) == OS_ECANCELLED);
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 3) == OS_EBUSY);
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 1) == OS_EOK);
    GraphicsTestDestroy(fixture.Service, &fixture.Backend);
}

/**
 * The waits share the session's wait table. A full table answers OS_EBUSY
 * and keeps nothing, while an answer known at once still comes. Asking the
 * same question again registers a second wait, and both are answered.
 */
static void
__FullTableAndRetries(void)
{
    struct __Fixture         fixture;
    struct GraphicsObjectRef completion;
    uint32_t                 indexes[GRAPHICS_TEST_JOB_ENTRIES];
    struct GraphicsDeviceInfo info;
    uint32_t                 capacity;
    uint32_t                 waitIndex;
    uint32_t                 i;

    __CreateFixture(&fixture, 606);
    completion = __ListJob(&fixture, 1, 0, 3);
    GraphicsServiceDescribe(fixture.Service, &info);
    capacity = info.Resources.MaxJobs;
    assert(capacity <= GRAPHICS_TEST_JOB_ENTRIES);
    for (i = 0; i < capacity; i++) {
        indexes[i] = __WaitPending(&fixture, 1, GRAPHICS_WAIT_NO_DEADLINE);
    }
    assert(__Wait(&fixture, 1, GRAPHICS_WAIT_NO_DEADLINE, &waitIndex) == OS_EBUSY);
    assert(GraphicsTestUsedWaits(fixture.Service) == capacity);
    assert(GraphicsTestContextJobs(fixture.Service, &fixture.Client, &fixture.Client.Contexts[0]) == 1);
    __RunUntilEnded(&fixture, &completion);
    for (i = 0; i < capacity; i++) {
        __ExpectAnswer(&fixture, indexes[i], OS_EOK);
    }
    assert(__Wait(&fixture, 1, GRAPHICS_WAIT_NO_DEADLINE, &waitIndex) == OS_EOK);
    assert(GraphicsTestUsedWaits(fixture.Service) == 0);
    GraphicsTestDestroy(fixture.Service, &fixture.Backend);
}

/**
 * A job held in Finishing has stopped on the hardware, but it still holds its
 * counts and its completion is not published. It is still pending, as
 * wait_buffer sees it too. The wait is answered once the retry finished it.
 */
static void
__FinishingIsPending(void)
{
    struct __Fixture         fixture;
    struct GraphicsObjectRef completion;
    struct GraphicsJobSlot*  job;
    uint32_t                 keptWait;
    uint32_t                 waitIndex;
    unsigned int             generation;

    __CreateFixture(&fixture, 607);
    completion = __ListJob(&fixture, 1, 0, 2);
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 1) == OS_EOK);

    // Make the libos finish step fail once. No public call can do that, so
    // this case changes the generation of the running job's own completion.
    job = GraphicsTestJobEntry(fixture.Service, &fixture.Client, &completion);
    generation = job->Access.Completion.Generation;
    job->Access.Completion.Generation = generation + 1000;
    keptWait = __WaitPending(&fixture, 1, GRAPHICS_WAIT_NO_DEADLINE);
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 3) == OS_ENOENT);
    assert(job->State == GraphicsJobFinishing);
    GraphicsTestExpectPending(fixture.Service, keptWait);
    assert(__Wait(&fixture, 1, 0, &waitIndex) == OS_ETIMEOUT);

    // The retry finishes the job, and the wait that was kept is answered.
    job->Access.Completion.Generation = generation;
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 1) == OS_EOK);
    assert(job->State == GraphicsJobComplete);
    __ExpectAnswer(&fixture, keptWait, OS_EOK);
    assert(__Wait(&fixture, 1, 0, &waitIndex) == OS_EOK);
    GraphicsTestDestroy(fixture.Service, &fixture.Backend);
}

int
main(void)
{
    __AnsweredWhenCoveredJobsEnd();
    __FailedSessionAndReleased();
    __Deadlines();
    __RequestIdRules();
    __CloseAndStop();
    __FullTableAndRetries();
    __FinishingIsPending();
    puts("graphics job waits: covered jobs, failed and session jobs, deadlines, ID rules, close, stop, "
        "full table, retries and a job held in Finishing passed");
    return 0;
}
