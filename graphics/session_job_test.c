/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Session jobs in the core. A session job names no buffers and counts as a
 * writer of every buffer with a live mapping when it is accepted. These cases
 * use the ordering-only test job, so they see the order of Start calls, the
 * lifetime of mappings and storage, the counts and the waits, without bytes.
 *
 * Some cases read private state: the session counters, a job entry, and the
 * session reservation binding, which one case changes to make publication
 * fail. They say so where they do it.
 */
#include "wait_fixture.h"
#include "../../librt/libddk/graphics/private.h"
#include <ddk/graphics/cpu_access.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

// More fences than any core in this test has.
#define TEST_MAX_FENCES 256U

/** One test core with one client. */
struct __Fixture {
    struct GraphicsTestBackend Backend;
    struct GraphicsService*    Service;
    struct GraphicsTestClient  Client;
};

static void
__CreateFixture(
    _Out_   struct __Fixture* fixture,
    _In_    uint64_t          generation)
{
    memset(fixture, 0, sizeof(*fixture));
    assert(GraphicsTestCreate(&fixture->Backend, generation, &fixture->Service) == OS_EOK);
    GraphicsTestOpenClient(fixture->Service, 1, &fixture->Client);
}

/** The private session slot of the client. */
static struct GraphicsSessionSlot*
__SessionSlot(
    _In_    struct __Fixture* fixture)
{
    struct GraphicsSessionSlot* session;

    assert(GraphicsFindSession(fixture->Service, &fixture->Client.Caller,
        &fixture->Client.Session, &session) == OS_EOK);
    return session;
}

/** Start a session job request that names one mapping. */
static void
__SessionJob(
    _Out_   struct GraphicsTestJob*         job,
    _In_    uint64_t                        requestId,
    _In_    const struct GraphicsObjectRef* context,
    _In_    const struct GraphicsObjectRef* mapping)
{
    GraphicsTestJobInit(job, requestId, context);
    job->Request.Form = GraphicsJobFormSession;
    GraphicsTestJobAccess(job, mapping, GraphicsAccessWrite);
}

/** Start a list job request with one access. */
static void
__ListJob(
    _Out_   struct GraphicsTestJob*         job,
    _In_    uint64_t                        requestId,
    _In_    const struct GraphicsObjectRef* context,
    _In_    const struct GraphicsObjectRef* object,
    _In_    enum GraphicsAccessMode         mode)
{
    GraphicsTestJobInit(job, requestId, context);
    GraphicsTestJobAccess(job, object, mode);
}

static struct GraphicsObjectRef
__Submit(
    _InOut_ struct __Fixture*             fixture,
    _In_    const struct GraphicsTestJob* job,
    _In_    uint32_t                      delay)
{
    struct GraphicsObjectRef completion;

    assert(GraphicsTestSubmitOrderJob(fixture->Service, &fixture->Client, job, delay, &completion) == OS_EOK);
    return completion;
}

static oserr_t
__TrySubmit(
    _InOut_ struct __Fixture*             fixture,
    _In_    const struct GraphicsTestJob* job)
{
    struct GraphicsObjectRef completion;

    return GraphicsTestSubmitOrderJob(fixture->Service, &fixture->Client, job, 1, &completion);
}

static void
__Advance(
    _InOut_ struct __Fixture* fixture,
    _In_    uint32_t          ticks)
{
    assert(GraphicsTestAdvance(&fixture->Backend, fixture->Service, ticks) == OS_EOK);
}

static void
__RunUntilEnded(
    _InOut_ struct __Fixture*               fixture,
    _In_    const struct GraphicsObjectRef* completion)
{
    GraphicsTestRunUntilEnded(&fixture->Backend, fixture->Service, &fixture->Client, completion);
}

static oserr_t
__Read(
    _InOut_ struct __Fixture*               fixture,
    _In_    const struct GraphicsObjectRef* buffer)
{
    uint8_t bytes[16];

    return GraphicsBufferRead(fixture->Service, &fixture->Client.Caller, &fixture->Client.Session,
        buffer, 0, bytes, sizeof(bytes));
}

static void
__Release(
    _InOut_ struct __Fixture*               fixture,
    _In_    const struct GraphicsObjectRef* completion)
{
    assert(GraphicsCompletionRelease(fixture->Service, &fixture->Client.Caller,
        &fixture->Client.Session, completion) == OS_EOK);
}

/**
 * A session job starts only after every earlier job of the session ended, in
 * any context, and every later job starts only after it ended. Once it has
 * ended, list jobs in two contexts run side by side again.
 */
static void
__OrderAgainstListJobs(void)
{
    struct __Fixture         fixture;
    struct GraphicsTestJob   job;
    struct GraphicsObjectRef buffers[2];
    struct GraphicsObjectRef mapping;
    struct GraphicsObjectRef first;
    struct GraphicsObjectRef second;
    struct GraphicsObjectRef* contexts;

    __CreateFixture(&fixture, 501);
    contexts = fixture.Client.Contexts;
    buffers[0] = GraphicsTestCreateBuffer(fixture.Service, &fixture.Client, 1, 64, 0x11);
    buffers[1] = GraphicsTestCreateBuffer(fixture.Service, &fixture.Client, 2, 64, 0x12);
    mapping = GraphicsTestMapBuffer(fixture.Service, &fixture.Client, 1, &buffers[1]);

    // A list job in context 0 that shares no buffer with the session job in
    // context 1. Only the session rule can hold the session job back. Nothing
    // blocks the list job, so its submit starts it, and the session job stays
    // waiting. The list job runs 4 ticks from its start, so 3 progress calls
    // later it still holds the session job back.
    __ListJob(&job, 1, &contexts[0], &buffers[0], GraphicsAccessWrite);
    first = __Submit(&fixture, &job, 4);
    assert(fixture.Backend.Execution.StartCalls == 1);
    __SessionJob(&job, 2, &contexts[1], &mapping);
    second = __Submit(&fixture, &job, 2);
    assert(fixture.Backend.Execution.StartCalls == 1);
    __Advance(&fixture, 3);
    assert(fixture.Backend.Execution.StartCalls == 1);
    // The fourth call ends the list job, and starts the session job.
    __Advance(&fixture, 1);
    GraphicsTestExpectCompletion(fixture.Service, &fixture.Client, &first, OS_EOK, OS_EOK);
    assert(fixture.Backend.Execution.StartCalls == 2);
    __RunUntilEnded(&fixture, &second);
    assert(fixture.Backend.Execution.StartCalls == 2);

    // A list job accepted after a session job, in another context and on a
    // buffer without a mapping, waits for the session job. Every earlier job
    // has ended, so the submit starts the session job.
    __SessionJob(&job, 3, &contexts[0], &mapping);
    first = __Submit(&fixture, &job, 4);
    assert(fixture.Backend.Execution.StartCalls == 3);
    __ListJob(&job, 4, &contexts[1], &buffers[0], GraphicsAccessRead);
    second = __Submit(&fixture, &job, 1);
    assert(fixture.Backend.Execution.StartCalls == 3);
    __Advance(&fixture, 3);
    assert(fixture.Backend.Execution.StartCalls == 3);
    __Advance(&fixture, 1);
    assert(fixture.Backend.Execution.StartCalls == 4);
    __RunUntilEnded(&fixture, &first);
    __RunUntilEnded(&fixture, &second);
    assert(fixture.Backend.Execution.StartCalls == 4);

    // A second session job waits for the first one too.
    __SessionJob(&job, 5, &contexts[0], &mapping);
    first = __Submit(&fixture, &job, 4);
    assert(fixture.Backend.Execution.StartCalls == 5);
    __SessionJob(&job, 6, &contexts[1], &mapping);
    second = __Submit(&fixture, &job, 1);
    assert(fixture.Backend.Execution.StartCalls == 5);
    __Advance(&fixture, 3);
    assert(fixture.Backend.Execution.StartCalls == 5);
    __Advance(&fixture, 1);
    assert(fixture.Backend.Execution.StartCalls == 6);
    __RunUntilEnded(&fixture, &first);
    __RunUntilEnded(&fixture, &second);

    // Ended session jobs hold nothing back. Two readers in two contexts both
    // start at their submit, while the other one still runs.
    __ListJob(&job, 7, &contexts[0], &buffers[0], GraphicsAccessRead);
    first = __Submit(&fixture, &job, 2);
    assert(fixture.Backend.Execution.StartCalls == 7);
    __ListJob(&job, 8, &contexts[1], &buffers[0], GraphicsAccessRead);
    second = __Submit(&fixture, &job, 2);
    assert(fixture.Backend.Execution.StartCalls == 8);
    __RunUntilEnded(&fixture, &first);
    __RunUntilEnded(&fixture, &second);
    GraphicsTestDestroy(fixture.Service, &fixture.Backend);
}

/**
 * A failed session job marks no contents invalid: later session and list jobs
 * succeed. Only an explicit dependency passes its failure on. A failed list
 * writer does not make a later session job fail either.
 */
static void
__FailureDoesNotSpread(void)
{
    struct __Fixture         fixture;
    struct GraphicsTestJob   job;
    struct GraphicsObjectRef buffers[2];
    struct GraphicsObjectRef mappings[2];
    struct GraphicsObjectRef failed;
    struct GraphicsObjectRef completions[3];
    struct GraphicsObjectRef* contexts;
    uint32_t                 i;

    __CreateFixture(&fixture, 502);
    contexts = fixture.Client.Contexts;
    for (i = 0; i < 2; i++) {
        buffers[i] = GraphicsTestCreateBuffer(fixture.Service, &fixture.Client, i + 1, 64, 0x21);
        mappings[i] = GraphicsTestMapBuffer(fixture.Service, &fixture.Client, i + 1, &buffers[i]);
    }

    fixture.Backend.Execution.Result = OS_EDEVFAULT;
    __SessionJob(&job, 1, &contexts[0], &mappings[0]);
    failed = __Submit(&fixture, &job, 1);
    fixture.Backend.Execution.Result = OS_EOK;
    __SessionJob(&job, 2, &contexts[1], &mappings[0]);
    completions[0] = __Submit(&fixture, &job, 1);
    __ListJob(&job, 3, &contexts[0], &mappings[0], GraphicsAccessRead);
    completions[1] = __Submit(&fixture, &job, 1);
    __ListJob(&job, 4, &contexts[1], &buffers[1], GraphicsAccessRead);
    GraphicsTestJobDepend(&job, &failed);
    completions[2] = __Submit(&fixture, &job, 1);
    for (i = 0; i < 3; i++) {
        __RunUntilEnded(&fixture, &completions[i]);
    }
    GraphicsTestExpectCompletion(fixture.Service, &fixture.Client, &failed, OS_EOK, OS_EDEVFAULT);
    GraphicsTestExpectCompletion(fixture.Service, &fixture.Client, &completions[0], OS_EOK, OS_EOK);
    GraphicsTestExpectCompletion(fixture.Service, &fixture.Client, &completions[1], OS_EOK, OS_EOK);
    GraphicsTestExpectCompletion(fixture.Service, &fixture.Client, &completions[2], OS_EOK, OS_EDEVFAULT);

    // A failed list writer of buffer 1 fails a later list reader of it, as
    // before, but not a later session job.
    fixture.Backend.Execution.Result = OS_EDEVFAULT;
    __ListJob(&job, 5, &contexts[0], &mappings[1], GraphicsAccessWrite);
    failed = __Submit(&fixture, &job, 1);
    fixture.Backend.Execution.Result = OS_EOK;
    __SessionJob(&job, 6, &contexts[1], &mappings[0]);
    completions[0] = __Submit(&fixture, &job, 1);
    __ListJob(&job, 7, &contexts[1], &buffers[1], GraphicsAccessRead);
    completions[1] = __Submit(&fixture, &job, 1);
    __RunUntilEnded(&fixture, &completions[0]);
    __RunUntilEnded(&fixture, &completions[1]);
    GraphicsTestExpectCompletion(fixture.Service, &fixture.Client, &failed, OS_EOK, OS_EDEVFAULT);
    GraphicsTestExpectCompletion(fixture.Service, &fixture.Client, &completions[0], OS_EOK, OS_EOK);
    GraphicsTestExpectCompletion(fixture.Service, &fixture.Client, &completions[1], OS_EOK, OS_EDEVFAULT);
    GraphicsTestDestroy(fixture.Service, &fixture.Backend);
}

/**
 * A mapping and a buffer that a pending session job uses stay bound and
 * alive after their release, even when the job does not name them. A session
 * job accepted after the release does not keep them.
 */
static void
__MappingKeptUntilJobsEnd(void)
{
    struct __Fixture         fixture;
    struct GraphicsTestJob   job;
    struct GraphicsObjectRef buffers[2];
    struct GraphicsObjectRef mappings[2];
    struct GraphicsObjectRef first;
    struct GraphicsObjectRef second;
    oserr_t                  result;
    uint32_t                 i;

    __CreateFixture(&fixture, 503);
    for (i = 0; i < 2; i++) {
        buffers[i] = GraphicsTestCreateBuffer(fixture.Service, &fixture.Client, i + 1, 64, 0x31);
        mappings[i] = GraphicsTestMapBuffer(fixture.Service, &fixture.Client, i + 1, &buffers[i]);
    }
    __SessionJob(&job, 1, &fixture.Client.Contexts[0], &mappings[1]);
    first = __Submit(&fixture, &job, 4);

    assert(GraphicsMappingRelease(fixture.Service, &fixture.Client.Caller, &fixture.Client.Session,
        &mappings[0]) == OS_EOK);
    assert(GraphicsBufferRelease(fixture.Service, &fixture.Client.Caller, &fixture.Client.Session,
        &buffers[0]) == OS_EOK);
    assert(fixture.Backend.Gpu.UnbindCalls == 0 && fixture.Backend.Gpu.LiveMappings == 2);
    assert(fixture.Backend.Memory.LiveBuffers == 2);

    // The second job is accepted after the release, so only the first one
    // keeps the released mapping.
    __SessionJob(&job, 2, &fixture.Client.Contexts[1], &mappings[1]);
    second = __Submit(&fixture, &job, 8);
    __RunUntilEnded(&fixture, &first);
    assert(GraphicsCompletionPoll(fixture.Service, &fixture.Client.Caller, &fixture.Client.Session,
        &second, &result) == OS_EINPROGRESS);
    assert(fixture.Backend.Gpu.UnbindCalls == 1 && fixture.Backend.Gpu.LiveMappings == 1);
    assert(fixture.Backend.Memory.LiveBuffers == 1);
    __RunUntilEnded(&fixture, &second);
    GraphicsTestDestroy(fixture.Service, &fixture.Backend);
}

/**
 * A buffer mapped after the newest session job is not used by it: no pending
 * use, a buffer wait answered at once, CPU access allowed, and its mapping
 * unbound at once on release. A buffer mapped before the job is used, also
 * when the job does not name it.
 */
static void
__MappedAfterTheJob(void)
{
    struct __Fixture         fixture;
    struct GraphicsTestJob   job;
    struct GraphicsObjectRef named;
    struct GraphicsObjectRef namedMapping;
    struct GraphicsObjectRef before;
    struct GraphicsObjectRef after;
    struct GraphicsObjectRef afterMapping;
    struct GraphicsObjectRef completion;
    uint32_t                 waitIndex = UINT32_MAX;

    __CreateFixture(&fixture, 504);
    named = GraphicsTestCreateBuffer(fixture.Service, &fixture.Client, 1, 64, 0x41);
    namedMapping = GraphicsTestMapBuffer(fixture.Service, &fixture.Client, 1, &named);
    before = GraphicsTestCreateBuffer(fixture.Service, &fixture.Client, 2, 64, 0x42);
    (void)GraphicsTestMapBuffer(fixture.Service, &fixture.Client, 2, &before);
    __SessionJob(&job, 1, &fixture.Client.Contexts[0], &namedMapping);
    completion = __Submit(&fixture, &job, 5);
    after = GraphicsTestCreateBuffer(fixture.Service, &fixture.Client, 3, 64, 0x43);
    afterMapping = GraphicsTestMapBuffer(fixture.Service, &fixture.Client, 3, &after);

    assert(GraphicsTestPendingUses(fixture.Service, &fixture.Client, &named) == 1);
    assert(GraphicsTestPendingUses(fixture.Service, &fixture.Client, &before) == 1);
    assert(GraphicsTestPendingUses(fixture.Service, &fixture.Client, &after) == 0);
    assert(GraphicsBufferWait(fixture.Service, &fixture.Client.Caller, &fixture.Client.Session,
        &after, 0, &waitIndex) == OS_EOK);
    assert(GraphicsBufferWait(fixture.Service, &fixture.Client.Caller, &fixture.Client.Session,
        &before, 0, &waitIndex) == OS_ETIMEOUT);
    assert(__Read(&fixture, &after) == OS_EOK);
    assert(__Read(&fixture, &before) == OS_EBUSY);
    assert(GraphicsMappingRelease(fixture.Service, &fixture.Client.Caller, &fixture.Client.Session,
        &afterMapping) == OS_EOK);
    assert(fixture.Backend.Gpu.UnbindCalls == 1);

    __RunUntilEnded(&fixture, &completion);
    assert(GraphicsTestPendingUses(fixture.Service, &fixture.Client, &before) == 0);
    assert(__Read(&fixture, &before) == OS_EOK);
    GraphicsTestDestroy(fixture.Service, &fixture.Backend);
}

/**
 * A buffer whose mapping was unbound no longer reaches that mapping entry,
 * also after another buffer's mapping takes the entry and a session job uses
 * it.
 */
static void
__MappingEntryReused(void)
{
    struct __Fixture         fixture;
    struct GraphicsTestJob   job;
    struct GraphicsObjectRef first;
    struct GraphicsObjectRef firstMapping;
    struct GraphicsObjectRef second;
    struct GraphicsObjectRef secondMapping;
    struct GraphicsObjectRef completion;

    __CreateFixture(&fixture, 513);
    first = GraphicsTestCreateBuffer(fixture.Service, &fixture.Client, 1, 64, 0xc1);
    firstMapping = GraphicsTestMapBuffer(fixture.Service, &fixture.Client, 1, &first);
    assert(GraphicsMappingRelease(fixture.Service, &fixture.Client.Caller, &fixture.Client.Session,
        &firstMapping) == OS_EOK);
    assert(fixture.Backend.Gpu.UnbindCalls == 1);
    second = GraphicsTestCreateBuffer(fixture.Service, &fixture.Client, 2, 64, 0xc2);
    secondMapping = GraphicsTestMapBuffer(fixture.Service, &fixture.Client, 2, &second);
    assert(secondMapping.Slot == firstMapping.Slot);

    __SessionJob(&job, 1, &fixture.Client.Contexts[0], &secondMapping);
    completion = __Submit(&fixture, &job, 3);
    assert(GraphicsTestPendingUses(fixture.Service, &fixture.Client, &first) == 0);
    assert(GraphicsTestPendingUses(fixture.Service, &fixture.Client, &second) == 1);
    assert(__Read(&fixture, &first) == OS_EOK);
    __RunUntilEnded(&fixture, &completion);
    GraphicsTestDestroy(fixture.Service, &fixture.Backend);
}

/**
 * PendingUses counts each pending session job that uses the buffer, and a
 * buffer wait is answered when the last one has ended. A buffer mapped
 * between two session jobs counts only the second.
 */
static void
__CountsAndWaits(void)
{
    struct __Fixture         fixture;
    struct GraphicsTestJob   job;
    struct GraphicsObjectRef early;
    struct GraphicsObjectRef earlyMapping;
    struct GraphicsObjectRef late;
    struct GraphicsObjectRef first;
    struct GraphicsObjectRef second;
    uint32_t                 waitIndex;

    __CreateFixture(&fixture, 505);
    early = GraphicsTestCreateBuffer(fixture.Service, &fixture.Client, 1, 64, 0x51);
    earlyMapping = GraphicsTestMapBuffer(fixture.Service, &fixture.Client, 1, &early);
    __SessionJob(&job, 1, &fixture.Client.Contexts[0], &earlyMapping);
    first = __Submit(&fixture, &job, 3);
    late = GraphicsTestCreateBuffer(fixture.Service, &fixture.Client, 2, 64, 0x52);
    (void)GraphicsTestMapBuffer(fixture.Service, &fixture.Client, 2, &late);
    __SessionJob(&job, 2, &fixture.Client.Contexts[1], &earlyMapping);
    second = __Submit(&fixture, &job, 3);

    assert(GraphicsTestPendingUses(fixture.Service, &fixture.Client, &early) == 2);
    assert(GraphicsTestPendingUses(fixture.Service, &fixture.Client, &late) == 1);
    waitIndex = GraphicsTestBufferWaitPending(fixture.Service, &fixture.Client, &early,
        GRAPHICS_WAIT_NO_DEADLINE);

    __RunUntilEnded(&fixture, &first);
    assert(GraphicsTestPendingUses(fixture.Service, &fixture.Client, &early) == 1);
    assert(GraphicsTestPendingUses(fixture.Service, &fixture.Client, &late) == 1);
    GraphicsTestExpectPending(fixture.Service, waitIndex);

    __RunUntilEnded(&fixture, &second);
    assert(GraphicsTestPendingUses(fixture.Service, &fixture.Client, &early) == 0);
    assert(GraphicsTestPendingUses(fixture.Service, &fixture.Client, &late) == 0);
    GraphicsTestExpectAnswer(fixture.Service, waitIndex, GraphicsWaitOnBuffer, GraphicsWaitReplySend,
        OS_EOK, OS_EOK);
    GraphicsTestDestroy(fixture.Service, &fixture.Backend);
}

/** Open a CPU interval on a buffer and return its end token. */
static struct GraphicsObjectRef
__BeginCpu(
    _InOut_ struct __Fixture*               fixture,
    _In_    const struct GraphicsObjectRef* buffer)
{
    struct GraphicsCpuView view;

    assert(GraphicsBufferBeginCpu(fixture->Service, &fixture->Client.Caller, &fixture->Client.Session,
        buffer, 0, 16, GraphicsCpuRead, &view) == OS_EOK);
    return view.Access;
}

/**
 * Service CPU access in both directions. CPU access to a buffer that a
 * pending session job uses is refused. A session job is refused while any
 * buffer of the session has a CPU interval, mapped or not, also one whose end
 * failed. The CpuIntervals count follows every change (private read).
 */
static void
__CpuAccessRules(void)
{
    struct __Fixture            fixture;
    struct GraphicsTestJob      job;
    struct GraphicsObjectRef    mapped;
    struct GraphicsObjectRef    mapping;
    struct GraphicsObjectRef    unmapped;
    struct GraphicsObjectRef    completion;
    struct GraphicsObjectRef    access;
    struct GraphicsCpuView      view;
    struct GraphicsSessionSlot* session;
    uint32_t                    fences;
    uint32_t                    prepares;

    __CreateFixture(&fixture, 506);
    session = __SessionSlot(&fixture);
    mapped = GraphicsTestCreateBuffer(fixture.Service, &fixture.Client, 1, 64, 0x61);
    mapping = GraphicsTestMapBuffer(fixture.Service, &fixture.Client, 1, &mapped);
    unmapped = GraphicsTestCreateBuffer(fixture.Service, &fixture.Client, 2, 64, 0x62);
    assert(session->Resources.CpuIntervals == 0);

    __SessionJob(&job, 1, &fixture.Client.Contexts[0], &mapping);
    completion = __Submit(&fixture, &job, 3);
    assert(__Read(&fixture, &mapped) == OS_EBUSY);
    assert(GraphicsBufferBeginCpu(fixture.Service, &fixture.Client.Caller, &fixture.Client.Session,
        &mapped, 0, 16, GraphicsCpuRead, &view) == OS_EBUSY);
    assert(__Read(&fixture, &unmapped) == OS_EOK);
    __RunUntilEnded(&fixture, &completion);
    assert(__Read(&fixture, &mapped) == OS_EOK);
    assert(session->Resources.CpuIntervals == 0);

    // An interval on a buffer without a mapping refuses a session job, and
    // the refused job takes nothing. A list job on another buffer is accepted.
    access = __BeginCpu(&fixture, &unmapped);
    assert(session->Resources.CpuIntervals == 1);
    fences = GraphicsTestFreeFences(fixture.Service);
    prepares = fixture.Backend.Execution.PrepareCalls;
    __SessionJob(&job, 2, &fixture.Client.Contexts[0], &mapping);
    assert(__TrySubmit(&fixture, &job) == OS_EBUSY);
    assert(GraphicsTestFreeFences(fixture.Service) == fences);
    assert(fixture.Backend.Execution.PrepareCalls == prepares);
    assert(session->Resources.SessionJobsAccepted == 1);
    __ListJob(&job, 2, &fixture.Client.Contexts[0], &mapped, GraphicsAccessRead);
    completion = __Submit(&fixture, &job, 1);
    __RunUntilEnded(&fixture, &completion);
    assert(GraphicsBufferEndCpu(fixture.Service, &fixture.Client.Caller, &fixture.Client.Session,
        &access, OS_EOK) == OS_EOK);
    assert(session->Resources.CpuIntervals == 0);
    __SessionJob(&job, 3, &fixture.Client.Contexts[0], &mapping);
    completion = __Submit(&fixture, &job, 1);
    __RunUntilEnded(&fixture, &completion);

    // An interval whose end failed stays open until collection ends it.
    access = __BeginCpu(&fixture, &unmapped);
    fixture.Backend.Memory.FailEnd = true;
    assert(GraphicsBufferEndCpu(fixture.Service, &fixture.Client.Caller, &fixture.Client.Session,
        &access, OS_EOK) != OS_EOK);
    assert(session->Resources.CpuIntervals == 1);
    __SessionJob(&job, 4, &fixture.Client.Contexts[0], &mapping);
    assert(__TrySubmit(&fixture, &job) == OS_EBUSY);
    fixture.Backend.Memory.FailEnd = false;
    assert(GraphicsServiceCollect(fixture.Service) == OS_EOK);
    assert(session->Resources.CpuIntervals == 0);
    completion = __Submit(&fixture, &job, 1);
    __RunUntilEnded(&fixture, &completion);

    // A Begin that the storage refuses opens no interval.
    fixture.Backend.Memory.FailBegin = true;
    assert(__Read(&fixture, &unmapped) != OS_EOK);
    fixture.Backend.Memory.FailBegin = false;
    assert(session->Resources.CpuIntervals == 0);
    __SessionJob(&job, 5, &fixture.Client.Contexts[0], &mapping);
    completion = __Submit(&fixture, &job, 1);
    __RunUntilEnded(&fixture, &completion);
    GraphicsTestDestroy(fixture.Service, &fixture.Backend);
}

/** Retries compare the form: a retry in the other form is a changed retry. */
static void
__RetryForms(void)
{
    struct __Fixture         fixture;
    struct GraphicsTestJob   job;
    struct GraphicsObjectRef buffers[2];
    struct GraphicsObjectRef mappings[2];
    struct GraphicsObjectRef first;
    struct GraphicsObjectRef retry;
    uint32_t                 prepares;
    uint32_t                 i;

    __CreateFixture(&fixture, 507);
    for (i = 0; i < 2; i++) {
        buffers[i] = GraphicsTestCreateBuffer(fixture.Service, &fixture.Client, i + 1, 64, 0x71);
        mappings[i] = GraphicsTestMapBuffer(fixture.Service, &fixture.Client, i + 1, &buffers[i]);
    }
    __SessionJob(&job, 1, &fixture.Client.Contexts[0], &mappings[0]);
    first = __Submit(&fixture, &job, 3);
    prepares = fixture.Backend.Execution.PrepareCalls;
    retry = __Submit(&fixture, &job, 3);
    assert(GraphicsObjectRefEqual(&first, &retry));
    assert(fixture.Backend.Execution.PrepareCalls == prepares);

    // The same ID, context, entry, mode and key as a list job.
    __ListJob(&job, 1, &fixture.Client.Contexts[0], &mappings[0], GraphicsAccessWrite);
    assert(__TrySubmit(&fixture, &job) == OS_EPROTOCOL);
    __SessionJob(&job, 1, &fixture.Client.Contexts[0], &mappings[1]);
    assert(__TrySubmit(&fixture, &job) == OS_EPROTOCOL);

    // A list job retried as a session job.
    __ListJob(&job, 2, &fixture.Client.Contexts[0], &mappings[0], GraphicsAccessWrite);
    first = __Submit(&fixture, &job, 1);
    __SessionJob(&job, 2, &fixture.Client.Contexts[0], &mappings[0]);
    assert(GraphicsTestSubmitOrderJob(fixture.Service, &fixture.Client, &job, 1, &retry) == OS_EPROTOCOL);
    assert(fixture.Backend.Execution.PrepareCalls == prepares + 1);
    __RunUntilEnded(&fixture, &first);
    GraphicsTestDestroy(fixture.Service, &fixture.Backend);
}

/** Everything a failed session admission could have changed. */
struct __Counts {
    uint32_t FreeFences;
    uint32_t LiveJobs;
    uint32_t PrepareCalls;
    uint32_t ContextJobs;
    uint64_t SessionJobsAccepted;
    uint64_t LastSubmissionId;
};

static void
__Count(
    _InOut_ struct __Fixture* fixture,
    _Out_   struct __Counts*  countsOut)
{
    struct GraphicsSessionSlot* session = __SessionSlot(fixture);

    countsOut->FreeFences = GraphicsTestFreeFences(fixture->Service);
    countsOut->LiveJobs = fixture->Backend.Execution.LiveJobs;
    countsOut->PrepareCalls = fixture->Backend.Execution.PrepareCalls;
    countsOut->ContextJobs = GraphicsTestContextJobs(fixture->Service, &fixture->Client,
        &fixture->Client.Contexts[0]);
    countsOut->SessionJobsAccepted = session->Resources.SessionJobsAccepted;
    countsOut->LastSubmissionId = session->Resources.LastSubmissionId;
}

/** Submit and check the status, then check that nothing changed. */
static void
__ExpectRefused(
    _InOut_ struct __Fixture*             fixture,
    _In_    const struct GraphicsTestJob* job,
    _In_    oserr_t                       expected)
{
    struct __Counts before;
    struct __Counts after;

    __Count(fixture, &before);
    assert(__TrySubmit(fixture, job) == expected);
    __Count(fixture, &after);
    assert(after.FreeFences == before.FreeFences && after.LiveJobs == before.LiveJobs);
    assert(after.ContextJobs == before.ContextJobs);
    assert(after.SessionJobsAccepted == before.SessionJobsAccepted);
    assert(after.LastSubmissionId == before.LastSubmissionId);
}

/**
 * Admission of a session job fails at each step and gives back exactly what
 * it took. The request ID stays unused, and the first accepted session job
 * then gets serial number 1.
 */
static void
__RollbackAtEachStep(void)
{
    struct __Fixture            fixture;
    struct GraphicsTestJob      job;
    struct GraphicsObjectRef    buffers[2];
    struct GraphicsObjectRef    mapping;
    struct GraphicsObjectRef    stale;
    struct GraphicsObjectRef    released;
    struct GraphicsObjectRef    completion;
    struct GraphicsObjectRef    access;
    struct GraphicsSessionSlot* session;
    OSFenceReference_t          fences[TEST_MAX_FENCES];
    uint32_t                    count = 0;
    uint32_t                    i;

    __CreateFixture(&fixture, 508);
    session = __SessionSlot(&fixture);
    buffers[0] = GraphicsTestCreateBuffer(fixture.Service, &fixture.Client, 1, 64, 0x81);
    buffers[1] = GraphicsTestCreateBuffer(fixture.Service, &fixture.Client, 2, 64, 0x82);
    mapping = GraphicsTestMapBuffer(fixture.Service, &fixture.Client, 1, &buffers[0]);
    stale = GraphicsTestMapBuffer(fixture.Service, &fixture.Client, 2, &buffers[1]);
    assert(GraphicsMappingRelease(fixture.Service, &fixture.Client.Caller, &fixture.Client.Session,
        &stale) == OS_EOK);
    __ListJob(&job, 1, &fixture.Client.Contexts[1], &buffers[1], GraphicsAccessRead);
    released = __Submit(&fixture, &job, 1);
    __RunUntilEnded(&fixture, &released);
    __Release(&fixture, &released);

    // The shape: an unknown form, a buffer, a mode other than Write.
    __SessionJob(&job, 2, &fixture.Client.Contexts[0], &mapping);
    job.Request.Form = (enum GraphicsJobForm)7;
    __ExpectRefused(&fixture, &job, OS_EINVALPARAMS);
    __SessionJob(&job, 2, &fixture.Client.Contexts[0], &buffers[0]);
    __ExpectRefused(&fixture, &job, OS_EINVALPARAMS);
    __SessionJob(&job, 2, &fixture.Client.Contexts[0], &mapping);
    job.Accesses[0].Mode = GraphicsAccessRead;
    __ExpectRefused(&fixture, &job, OS_EINVALPARAMS);

    // The lookups: a released mapping, a CPU interval, a released dependency.
    __SessionJob(&job, 2, &fixture.Client.Contexts[0], &stale);
    __ExpectRefused(&fixture, &job, OS_ENOENT);
    access = __BeginCpu(&fixture, &buffers[1]);
    __SessionJob(&job, 2, &fixture.Client.Contexts[0], &mapping);
    __ExpectRefused(&fixture, &job, OS_EBUSY);
    assert(GraphicsBufferEndCpu(fixture.Service, &fixture.Client.Caller, &fixture.Client.Session,
        &access, OS_EOK) == OS_EOK);
    GraphicsTestJobDepend(&job, &released);
    __ExpectRefused(&fixture, &job, OS_ENOENT);

    // The steps that take something: the fence, Prepare and publication.
    __SessionJob(&job, 2, &fixture.Client.Contexts[0], &mapping);
    memset(fences, 0, sizeof(fences));
    while (count < TEST_MAX_FENCES && OSFencePoolTryTake(&fixture.Service->Resources.Pool, &fences[count]) == OS_EOK) {
        count++;
    }
    assert(__TrySubmit(&fixture, &job) == OS_EBUSY);
    for (i = 0; i < count; i++) {
        assert(OSFencePoolRelease(&fixture.Service->Resources.Pool, &fences[i]) == OS_EOK);
    }
    fixture.Backend.Execution.FailPrepare = true;
    __ExpectRefused(&fixture, &job, OS_EOOM);
    fixture.Backend.Execution.FailPrepare = false;

    // Publication fails when the binding no longer matches the reservation.
    // No public call can do that, so this case changes the private binding.
    session->Resources.SessionReservation.Identity.Generation++;
    __ExpectRefused(&fixture, &job, OS_ENOENT);
    session->Resources.SessionReservation.Identity.Generation--;
    assert(fixture.Backend.Execution.LiveJobs == 0);

    completion = __Submit(&fixture, &job, 1);
    assert(GraphicsTestJobEntry(fixture.Service, &fixture.Client, &completion)->SessionSerial == 1);
    assert(session->Resources.SessionJobsAccepted == 1 && session->Resources.SessionJobsEnded == 0);
    __RunUntilEnded(&fixture, &completion);
    assert(session->Resources.SessionJobsEnded == 1);
    GraphicsTestDestroy(fixture.Service, &fixture.Backend);
}

/**
 * Session close, disconnect and service destroy drain a pending session job.
 * Its mappings stay bound until it has ended.
 */
static void
__CloseDisconnectAndDestroy(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService*    service;
    struct GraphicsTestClient  clients[3];
    struct GraphicsTestJob     job;
    struct GraphicsObjectRef   buffer;
    struct GraphicsObjectRef   mapping;
    struct GraphicsObjectRef   completion;
    uint32_t                   unbinds;
    uint32_t                   i;

    assert(GraphicsTestCreate(&backend, 509, &service) == OS_EOK);
    for (i = 0; i < 3; i++) {
        GraphicsTestOpenClient(service, i + 1, &clients[i]);
        buffer = GraphicsTestCreateBuffer(service, &clients[i], 1, 64, 0x91);
        mapping = GraphicsTestMapBuffer(service, &clients[i], 1, &buffer);
        __SessionJob(&job, 1, &clients[i].Contexts[0], &mapping);
        assert(GraphicsTestSubmitOrderJob(service, &clients[i], &job, 3, &completion) == OS_EOK);
        unbinds = backend.Gpu.UnbindCalls;
        if (i == 0) {
            assert(GraphicsSessionClose(service, &clients[i].Caller, &clients[i].Session) == OS_EBUSY);
        } else if (i == 1) {
            assert(GraphicsServiceDisconnect(service, clients[i].Caller.Endpoint) == OS_EBUSY);
        } else {
            assert(GraphicsServiceDestroy(service) == OS_EBUSY);
        }
        // The closing session stays busy while its job runs: it starts in the
        // submit and ends on the third tick.
        assert(GraphicsTestAdvance(&backend, service, 2) == OS_EBUSY);
        assert(backend.Gpu.UnbindCalls == unbinds);
        assert(GraphicsTestAdvance(&backend, service, 1) == OS_EOK);
        assert(backend.Gpu.UnbindCalls == unbinds + 1);
    }
    GraphicsTestDestroy(service, &backend);
}

/** Without memory callbacks a session has no mappings, so no session job. */
static void
__WithoutMemoryCallbacks(void)
{
    struct GraphicsTestBackend backend = { .Gpu = { .Disabled = true } };
    struct GraphicsService*    service;
    struct GraphicsTestClient  client;
    struct GraphicsTestJob     job;
    struct GraphicsObjectRef   mapping = { .Slot = 1, .Generation = 1, .Type = GraphicsObjectMapping };
    struct GraphicsObjectRef   completion;

    assert(GraphicsTestCreate(&backend, 510, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 1, &client);
    __SessionJob(&job, 1, &client.Contexts[0], &mapping);
    assert(GraphicsTestSubmitOrderJob(service, &client, &job, 1, &completion) == OS_ENOTSUPPORTED);
    GraphicsTestDestroy(service, &backend);
}

/**
 * The sizing rules of resources.c for session jobs. With one job entry the
 * libos dependency scratch has no room at all, and session jobs still run one
 * after the other. With two entries and one access it has room for exactly
 * one dependency, the previous session job. After every job has ended and its
 * completion was released, every fence is free again, so the session
 * reservation keeps no fence of a freed job entry.
 */
static void
__SizingRules(void)
{
    struct GraphicsResourceLimits limits = {
        .MaxBuffers = 1,
        .MaxJobs = 1,
        .MaxBufferBytes = 4096,
        .MaxSessionBytes = 4096,
        .MaxJobAccesses = 1,
        .MaxJobDependencies = 0
    };
    struct GraphicsTestBackend backend;
    struct GraphicsService*    service;
    struct GraphicsTestClient  client;
    struct GraphicsTestJob     job;
    struct GraphicsObjectRef   buffer;
    struct GraphicsObjectRef   mapping;
    struct GraphicsObjectRef   completions[2];
    uint32_t                   fences;
    uint32_t                   jobs;
    uint32_t                   i;

    for (jobs = 1; jobs <= 2; jobs++) {
        memset(&backend, 0, sizeof(backend));
        limits.MaxJobs = jobs;
        assert(GraphicsTestCreateWithLimits(&backend, 511, 1, &limits, &service) == OS_EOK);
        GraphicsTestOpenClient(service, 1, &client);
        buffer = GraphicsTestCreateBuffer(service, &client, 1, 64, 0xa1);
        mapping = GraphicsTestMapBuffer(service, &client, 1, &buffer);
        fences = GraphicsTestFreeFences(service);
        assert(fences == jobs + 1);
        for (i = 0; i < 4; i += jobs) {
            __SessionJob(&job, i + 1, &client.Contexts[0], &mapping);
            assert(GraphicsTestSubmitOrderJob(service, &client, &job, 2, &completions[0]) == OS_EOK);
            if (jobs == 2) {
                __SessionJob(&job, i + 2, &client.Contexts[1], &mapping);
                assert(GraphicsTestSubmitOrderJob(service, &client, &job, 2, &completions[1]) == OS_EOK);
            }
            GraphicsTestRunUntilEnded(&backend, service, &client, &completions[jobs - 1]);
            assert(GraphicsCompletionRelease(service, &client.Caller, &client.Session,
                &completions[0]) == OS_EOK);
            if (jobs == 2) {
                assert(GraphicsCompletionRelease(service, &client.Caller, &client.Session,
                    &completions[1]) == OS_EOK);
            }
            assert(GraphicsTestFreeFences(service) == fences);
        }
        GraphicsTestDestroy(service, &backend);
    }
}

/**
 * A failed libos finish keeps a session job Finishing. Its serial number does
 * not count as ended, the next session job does not start, and the mappings
 * it uses stay counted. The retry ends it once.
 */
static void
__FinishRetry(void)
{
    struct __Fixture            fixture;
    struct GraphicsTestJob      job;
    struct GraphicsObjectRef    buffer;
    struct GraphicsObjectRef    mapping;
    struct GraphicsObjectRef    first;
    struct GraphicsObjectRef    second;
    struct GraphicsJobSlot*     running;
    struct GraphicsSessionSlot* session;
    unsigned int                generation;

    __CreateFixture(&fixture, 512);
    session = __SessionSlot(&fixture);
    buffer = GraphicsTestCreateBuffer(fixture.Service, &fixture.Client, 1, 64, 0xb1);
    mapping = GraphicsTestMapBuffer(fixture.Service, &fixture.Client, 1, &buffer);
    __SessionJob(&job, 1, &fixture.Client.Contexts[0], &mapping);
    first = __Submit(&fixture, &job, 2);
    __SessionJob(&job, 2, &fixture.Client.Contexts[1], &mapping);
    second = __Submit(&fixture, &job, 2);
    __Advance(&fixture, 1);
    assert(fixture.Backend.Execution.StartCalls == 1);

    // Make the libos finish step fail once. No public call can do that, so
    // this case changes the generation of the running job's own completion.
    running = GraphicsTestJobEntry(fixture.Service, &fixture.Client, &first);
    generation = running->Access.Completion.Generation;
    running->Access.Completion.Generation = generation + 1000;
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 3) == OS_ENOENT);
    assert(running->State == GraphicsJobFinishing);
    assert(session->Resources.SessionJobsEnded == 0);
    assert(fixture.Backend.Execution.StartCalls == 1);
    assert(GraphicsTestPendingUses(fixture.Service, &fixture.Client, &buffer) == 2);

    running->Access.Completion.Generation = generation;
    __RunUntilEnded(&fixture, &first);
    assert(session->Resources.SessionJobsEnded == 1);
    assert(GraphicsTestPendingUses(fixture.Service, &fixture.Client, &buffer) == 1);
    __RunUntilEnded(&fixture, &second);
    assert(session->Resources.SessionJobsEnded == 2);
    assert(GraphicsTestPendingUses(fixture.Service, &fixture.Client, &buffer) == 0);
    GraphicsTestDestroy(fixture.Service, &fixture.Backend);
}

int
main(void)
{
    __OrderAgainstListJobs();
    __FailureDoesNotSpread();
    __MappingKeptUntilJobsEnd();
    __MappedAfterTheJob();
    __MappingEntryReused();
    __CountsAndWaits();
    __CpuAccessRules();
    __RetryForms();
    __RollbackAtEachStep();
    __CloseDisconnectAndDestroy();
    __WithoutMemoryCallbacks();
    __SizingRules();
    __FinishRetry();
    puts("graphics session jobs: order, failures, lifetime, counts, waits, CPU access, retries, rollback, "
        "close and sizing passed");
    return 0;
}
