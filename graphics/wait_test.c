/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Completion waits in the core: answers given at once, answers given later by
 * progress, deadlines against the test clock, several waits, the table bound,
 * references that do not resolve and two sessions side by side.
 */
#include "wait_fixture.h"
#include <assert.h>
#include <stdio.h>

#define TEST_SIZE 64U

/** One core with one client and one buffer, ready for jobs. */
struct __Setup {
    struct GraphicsTestBackend Backend;
    struct GraphicsService*    Service;
    struct GraphicsTestClient  Client;
    struct GraphicsObjectRef   Buffer;
};

static void
__Start(
    _Out_   struct __Setup* setup,
    _In_    uint64_t        generation)
{
    *setup = (struct __Setup) { 0 };
    assert(GraphicsTestCreate(&setup->Backend, generation, &setup->Service) == OS_EOK);
    GraphicsTestOpenClient(setup->Service, 1, &setup->Client);
    setup->Buffer = GraphicsTestCreateBuffer(setup->Service, &setup->Client, 1, TEST_SIZE, 0x10);
}

static oserr_t
__Wait(
    _In_    struct __Setup*                 setup,
    _In_    const struct GraphicsObjectRef* completion,
    _In_    uint64_t                        deadline,
    _Out_   oserr_t*                        resultOut)
{
    uint32_t waitIndex = UINT32_MAX;
    oserr_t  status;

    *resultOut = OS_EUNKNOWN;
    status = GraphicsCompletionWait(setup->Service, &setup->Client.Caller, &setup->Client.Session,
        completion, deadline, &waitIndex, resultOut);
    // An answer given at once never hands out an index.
    assert(status == OS_EINPROGRESS || waitIndex == UINT32_MAX);
    return status;
}

static void
__EndedJobAnswersAtOnce(void)
{
    struct __Setup           setup;
    struct GraphicsObjectRef completion;
    oserr_t                  result;

    __Start(&setup, 101);
    completion = GraphicsTestFill(setup.Service, &setup.Client, 1, &setup.Buffer, TEST_SIZE, 0x21, 0);
    GraphicsTestRunUntilEnded(&setup.Backend, setup.Service, &setup.Client, &completion);

    // Every deadline gets the result of an ended job, also one that passed.
    assert(__Wait(&setup, &completion, GRAPHICS_WAIT_NO_DEADLINE, &result) == OS_EOK);
    assert(result == OS_EOK);
    assert(__Wait(&setup, &completion, 0, &result) == OS_EOK && result == OS_EOK);
    assert(GraphicsTestUsedWaits(setup.Service) == 0);
    GraphicsTestDestroy(setup.Service, &setup.Backend);
}

static void
__PassedDeadlineAnswersAtOnce(void)
{
    struct __Setup           setup;
    struct GraphicsObjectRef completion;
    oserr_t                  result;

    __Start(&setup, 102);
    completion = GraphicsTestFill(setup.Service, &setup.Client, 1, &setup.Buffer, TEST_SIZE, 0x22, 50);

    // Zero has always passed. The job is not touched.
    assert(__Wait(&setup, &completion, 0, &result) == OS_ETIMEOUT && result == OS_EUNKNOWN);

    // A deadline at or before the last progress time has passed too.
    setup.Backend.Now = 1000;
    assert(GraphicsTestAdvance(&setup.Backend, setup.Service, 1) == OS_EOK);
    assert(__Wait(&setup, &completion, 999, &result) == OS_ETIMEOUT);
    assert(__Wait(&setup, &completion, 1000, &result) == OS_ETIMEOUT);

    // An older time passed in later does not move the core's time back.
    setup.Backend.Now = 10;
    assert(GraphicsTestAdvance(&setup.Backend, setup.Service, 1) == OS_EOK);
    assert(__Wait(&setup, &completion, 500, &result) == OS_ETIMEOUT);
    assert(GraphicsTestUsedWaits(setup.Service) == 0);
    GraphicsTestExpectCompletion(setup.Service, &setup.Client, &completion, OS_EINPROGRESS, OS_EOK);

    GraphicsTestRunUntilEnded(&setup.Backend, setup.Service, &setup.Client, &completion);
    GraphicsTestExpectBytes(setup.Service, &setup.Client, &setup.Buffer, TEST_SIZE, 0x22);
    GraphicsTestDestroy(setup.Service, &setup.Backend);
}

static void
__AnsweredWhenJobEnds(void)
{
    struct __Setup           setup;
    struct GraphicsObjectRef completion;
    uint32_t                 waitIndex;

    __Start(&setup, 103);
    completion = GraphicsTestFill(setup.Service, &setup.Client, 1, &setup.Buffer, TEST_SIZE, 0x23, 3);
    waitIndex = GraphicsTestWaitPending(setup.Service, &setup.Client, &completion, GRAPHICS_WAIT_NO_DEADLINE);
    assert(GraphicsTestUsedWaits(setup.Service) == 1);

    // Each progress call checks the wait. It stays pending while the job runs.
    assert(GraphicsTestAdvance(&setup.Backend, setup.Service, 2) == OS_EOK);
    GraphicsTestExpectPending(setup.Service, waitIndex);
    GraphicsTestRunUntilEnded(&setup.Backend, setup.Service, &setup.Client, &completion);

    // The same progress call that ended the job finished the wait.
    GraphicsTestExpectAnswer(setup.Service, waitIndex, GraphicsWaitOnCompletion,
        GraphicsWaitReplySend, OS_EOK, OS_EOK);
    assert(GraphicsTestUsedWaits(setup.Service) == 0);
    GraphicsTestExpectBytes(setup.Service, &setup.Client, &setup.Buffer, TEST_SIZE, 0x23);
    GraphicsTestDestroy(setup.Service, &setup.Backend);
}

static void
__FailedJobAnswers(void)
{
    struct __Setup           setup;
    struct GraphicsObjectRef failed;
    struct GraphicsObjectRef rejected;
    uint32_t                 failedWait;
    uint32_t                 rejectedWait;
    oserr_t                  result;

    __Start(&setup, 104);

    // A job that the device fails, and a job whose Start is rejected. Both have
    // ended, so the wait answers OS_EOK and the failure is the job result.
    setup.Backend.Execution.Result = OS_EDEVFAULT;
    failed = GraphicsTestFill(setup.Service, &setup.Client, 1, &setup.Buffer, TEST_SIZE, 0x24, 2);
    setup.Backend.Execution.Result = OS_EOK;
    failedWait = GraphicsTestWaitPending(setup.Service, &setup.Client, &failed, GRAPHICS_WAIT_NO_DEADLINE);
    GraphicsTestRunUntilEnded(&setup.Backend, setup.Service, &setup.Client, &failed);
    GraphicsTestExpectAnswer(setup.Service, failedWait, GraphicsWaitOnCompletion,
        GraphicsWaitReplySend, OS_EOK, OS_EDEVFAULT);

    // A new wait on the failed job is answered at once with the same result,
    // also with a deadline that has passed.
    assert(__Wait(&setup, &failed, GRAPHICS_WAIT_NO_DEADLINE, &result) == OS_EOK);
    assert(result == OS_EDEVFAULT);
    assert(__Wait(&setup, &failed, 0, &result) == OS_EOK && result == OS_EDEVFAULT);

    setup.Backend.Execution.FailStart = true;
    rejected = GraphicsTestFill(setup.Service, &setup.Client, 2, &setup.Buffer, TEST_SIZE, 0x25, 0);
    rejectedWait = GraphicsTestWaitPending(setup.Service, &setup.Client, &rejected, GRAPHICS_WAIT_NO_DEADLINE);
    GraphicsTestRunUntilEnded(&setup.Backend, setup.Service, &setup.Client, &rejected);
    GraphicsTestExpectAnswer(setup.Service, rejectedWait, GraphicsWaitOnCompletion,
        GraphicsWaitReplySend, OS_EOK, OS_EDEVFAULT);
    setup.Backend.Execution.FailStart = false;
    GraphicsTestDestroy(setup.Service, &setup.Backend);
}

static void
__TimeoutKeepsJob(void)
{
    struct __Setup           setup;
    struct GraphicsObjectRef completion;
    uint32_t                 freeFences;
    uint32_t                 waitIndex;
    uint32_t                 completed;

    __Start(&setup, 105);
    setup.Backend.Now = 5000;
    completion = GraphicsTestFill(setup.Service, &setup.Client, 1, &setup.Buffer, TEST_SIZE, 0x26, 20);
    waitIndex = GraphicsTestWaitPending(setup.Service, &setup.Client, &completion, 5100);
    assert(GraphicsTestAdvance(&setup.Backend, setup.Service, 2) == OS_EOK);
    GraphicsTestExpectPending(setup.Service, waitIndex);
    freeFences = GraphicsTestFreeFences(setup.Service);
    completed = setup.Backend.Execution.CompletedJobs;

    // The deadline passes. The wait times out, and nothing about the job changes:
    // it still runs, still uses its buffer and context, and holds its fence.
    setup.Backend.Now = 5100;
    assert(GraphicsTestAdvance(&setup.Backend, setup.Service, 1) == OS_EOK);
    GraphicsTestExpectAnswer(setup.Service, waitIndex, GraphicsWaitOnCompletion,
        GraphicsWaitReplySend, OS_ETIMEOUT, OS_EOK);
    GraphicsTestExpectCompletion(setup.Service, &setup.Client, &completion, OS_EINPROGRESS, OS_EOK);
    assert(GraphicsTestPendingUses(setup.Service, &setup.Client, &setup.Buffer) == 1);
    assert(GraphicsTestContextJobs(setup.Service, &setup.Client, &setup.Client.Contexts[0]) == 1);
    assert(GraphicsTestFreeFences(setup.Service) == freeFences);
    assert(setup.Backend.Execution.LiveJobs == 1 && setup.Backend.Execution.CompletedJobs == completed);

    // A second wait on the same completion then gets the job's result.
    waitIndex = GraphicsTestWaitPending(setup.Service, &setup.Client, &completion, GRAPHICS_WAIT_NO_DEADLINE);
    GraphicsTestRunUntilEnded(&setup.Backend, setup.Service, &setup.Client, &completion);
    GraphicsTestExpectAnswer(setup.Service, waitIndex, GraphicsWaitOnCompletion,
        GraphicsWaitReplySend, OS_EOK, OS_EOK);
    GraphicsTestExpectBytes(setup.Service, &setup.Client, &setup.Buffer, TEST_SIZE, 0x26);
    assert(GraphicsTestUsedWaits(setup.Service) == 0);
    GraphicsTestDestroy(setup.Service, &setup.Backend);
}

static void
__NeverEarly(void)
{
    struct __Setup           setup;
    struct GraphicsObjectRef completion;
    uint32_t                 waitIndex;

    __Start(&setup, 106);
    setup.Backend.Now = 100;
    completion = GraphicsTestFill(setup.Service, &setup.Client, 1, &setup.Buffer, TEST_SIZE, 0x27, 40);
    waitIndex = GraphicsTestWaitPending(setup.Service, &setup.Client, &completion, 200);

    // One nanosecond before the deadline the wait goes on, through many calls.
    setup.Backend.Now = 199;
    assert(GraphicsTestAdvance(&setup.Backend, setup.Service, 5) == OS_EOK);
    GraphicsTestExpectPending(setup.Service, waitIndex);

    // Time moves on only between progress calls. The answer comes with the
    // first call at or after the deadline, never before it.
    setup.Backend.Now = 260;
    GraphicsTestExpectPending(setup.Service, waitIndex);
    assert(GraphicsTestAdvance(&setup.Backend, setup.Service, 1) == OS_EOK);
    GraphicsTestExpectAnswer(setup.Service, waitIndex, GraphicsWaitOnCompletion,
        GraphicsWaitReplySend, OS_ETIMEOUT, OS_EOK);
    GraphicsTestRunUntilEnded(&setup.Backend, setup.Service, &setup.Client, &completion);
    GraphicsTestDestroy(setup.Service, &setup.Backend);
}

static void
__NoDeadline(void)
{
    struct __Setup           setup;
    struct GraphicsObjectRef completion;
    uint32_t                 waitIndex;

    __Start(&setup, 107);
    completion = GraphicsTestFill(setup.Service, &setup.Client, 1, &setup.Buffer, TEST_SIZE, 0x28, 4);
    waitIndex = GraphicsTestWaitPending(setup.Service, &setup.Client, &completion, GRAPHICS_WAIT_NO_DEADLINE);

    // Even the largest time does not pass "no deadline".
    setup.Backend.Now = UINT64_MAX;
    assert(GraphicsTestAdvance(&setup.Backend, setup.Service, 2) == OS_EOK);
    GraphicsTestExpectPending(setup.Service, waitIndex);
    GraphicsTestRunUntilEnded(&setup.Backend, setup.Service, &setup.Client, &completion);
    GraphicsTestExpectAnswer(setup.Service, waitIndex, GraphicsWaitOnCompletion,
        GraphicsWaitReplySend, OS_EOK, OS_EOK);
    GraphicsTestDestroy(setup.Service, &setup.Backend);
}

static void
__SeveralWaitsOnOneCompletion(void)
{
    struct __Setup           setup;
    struct GraphicsObjectRef completion;
    uint32_t                 shortWait;
    uint32_t                 firstWait;
    uint32_t                 secondWait;

    __Start(&setup, 108);
    completion = GraphicsTestFill(setup.Service, &setup.Client, 1, &setup.Buffer, TEST_SIZE, 0x29, 6);
    shortWait = GraphicsTestWaitPending(setup.Service, &setup.Client, &completion, 10);
    firstWait = GraphicsTestWaitPending(setup.Service, &setup.Client, &completion, GRAPHICS_WAIT_NO_DEADLINE);
    secondWait = GraphicsTestWaitPending(setup.Service, &setup.Client, &completion, GRAPHICS_WAIT_NO_DEADLINE);
    assert(shortWait != firstWait && firstWait != secondWait && shortWait != secondWait);
    assert(GraphicsTestUsedWaits(setup.Service) == 3);

    // Each wait has its own deadline and its own answer.
    setup.Backend.Now = 10;
    assert(GraphicsTestAdvance(&setup.Backend, setup.Service, 1) == OS_EOK);
    GraphicsTestExpectAnswer(setup.Service, shortWait, GraphicsWaitOnCompletion,
        GraphicsWaitReplySend, OS_ETIMEOUT, OS_EOK);
    GraphicsTestExpectPending(setup.Service, firstWait);
    GraphicsTestExpectPending(setup.Service, secondWait);
    GraphicsTestRunUntilEnded(&setup.Backend, setup.Service, &setup.Client, &completion);
    GraphicsTestExpectAnswer(setup.Service, secondWait, GraphicsWaitOnCompletion,
        GraphicsWaitReplySend, OS_EOK, OS_EOK);
    GraphicsTestExpectAnswer(setup.Service, firstWait, GraphicsWaitOnCompletion,
        GraphicsWaitReplySend, OS_EOK, OS_EOK);

    // Answered waits do not come back on later progress.
    assert(GraphicsTestAdvance(&setup.Backend, setup.Service, 2) == OS_EOK);
    assert(GraphicsTestUsedWaits(setup.Service) == 0);
    GraphicsTestDestroy(setup.Service, &setup.Backend);
}

static void
__FullTable(void)
{
    struct __Setup            setup;
    struct GraphicsTestClient other;
    struct GraphicsObjectRef  otherBuffer;
    struct GraphicsObjectRef  otherCompletion;
    struct GraphicsObjectRef  pending;
    struct GraphicsObjectRef  ended;
    uint32_t                  waits[8];
    uint32_t                  waitIndex = UINT32_MAX;
    uint32_t                  i;
    oserr_t                   result;

    __Start(&setup, 109);
    GraphicsTestOpenClient(setup.Service, 2, &other);
    otherBuffer = GraphicsTestCreateBuffer(setup.Service, &other, 1, TEST_SIZE, 0x30);
    ended = GraphicsTestFill(setup.Service, &setup.Client, 1, &setup.Buffer, TEST_SIZE, 0x31, 0);
    GraphicsTestRunUntilEnded(&setup.Backend, setup.Service, &setup.Client, &ended);
    pending = GraphicsTestFill(setup.Service, &setup.Client, 2, &setup.Buffer, TEST_SIZE, 0x32, 30);
    otherCompletion = GraphicsTestFill(setup.Service, &other, 1, &otherBuffer, TEST_SIZE, 0x33, 30);

    // The test core has MaxJobs (8) wait entries per session.
    assert(GraphicsWaitCapacity(setup.Service) == 16);
    for (i = 0; i < 8; i++) {
        waits[i] = GraphicsTestWaitPending(setup.Service, &setup.Client, &pending, GRAPHICS_WAIT_NO_DEADLINE);
    }

    // A full table answers OS_EBUSY at once and keeps nothing. An answer that
    // is known at once needs no entry, so it still works.
    assert(GraphicsCompletionWait(setup.Service, &setup.Client.Caller, &setup.Client.Session,
        &pending, GRAPHICS_WAIT_NO_DEADLINE, &waitIndex, &result) == OS_EBUSY);
    assert(waitIndex == UINT32_MAX && GraphicsTestUsedWaits(setup.Service) == 8);
    assert(__Wait(&setup, &ended, GRAPHICS_WAIT_NO_DEADLINE, &result) == OS_EOK && result == OS_EOK);
    assert(__Wait(&setup, &pending, 0, &result) == OS_ETIMEOUT);

    // The other session has a table of its own.
    waitIndex = GraphicsTestWaitPending(setup.Service, &other, &otherCompletion, GRAPHICS_WAIT_NO_DEADLINE);
    assert(GraphicsTestUsedWaits(setup.Service) == 9);

    // A taken answer frees its entry for the next wait.
    setup.Backend.Now = 1;
    assert(GraphicsTestAdvance(&setup.Backend, setup.Service, 1) == OS_EOK);
    GraphicsTestRunUntilEnded(&setup.Backend, setup.Service, &setup.Client, &pending);
    for (i = 0; i < 8; i++) {
        GraphicsTestExpectAnswer(setup.Service, waits[i], GraphicsWaitOnCompletion,
            GraphicsWaitReplySend, OS_EOK, OS_EOK);
    }
    GraphicsTestRunUntilEnded(&setup.Backend, setup.Service, &other, &otherCompletion);
    GraphicsTestExpectAnswer(setup.Service, waitIndex, GraphicsWaitOnCompletion,
        GraphicsWaitReplySend, OS_EOK, OS_EOK);
    assert(GraphicsTestUsedWaits(setup.Service) == 0);
    GraphicsTestDestroy(setup.Service, &setup.Backend);
}

static void
__ReferencesThatDoNotResolve(void)
{
    struct __Setup            setup;
    struct GraphicsTestClient other;
    struct GraphicsObjectRef  otherBuffer;
    struct GraphicsObjectRef  otherCompletion;
    struct GraphicsObjectRef  completion;
    struct GraphicsObjectRef  released;
    struct GraphicsObjectRef  reference;
    struct GraphicsWaitAnswer answer;
    uint32_t                  waitIndex = UINT32_MAX;
    oserr_t                   result;

    __Start(&setup, 110);
    GraphicsTestOpenClient(setup.Service, 2, &other);
    otherBuffer = GraphicsTestCreateBuffer(setup.Service, &other, 1, TEST_SIZE, 0x40);
    released = GraphicsTestFill(setup.Service, &setup.Client, 1, &setup.Buffer, TEST_SIZE, 0x41, 0);
    completion = GraphicsTestFill(setup.Service, &setup.Client, 2, &setup.Buffer, TEST_SIZE, 0x42, 20);
    otherCompletion = GraphicsTestFill(setup.Service, &other, 1, &otherBuffer, TEST_SIZE, 0x43, 20);
    assert(GraphicsCompletionRelease(setup.Service, &setup.Client.Caller, &setup.Client.Session,
        &released) == OS_EOK);

    // Released, stale, wrong-type, out-of-range and cross-session references.
    assert(__Wait(&setup, &released, GRAPHICS_WAIT_NO_DEADLINE, &result) == OS_ENOENT);
    reference = completion;
    reference.Generation++;
    assert(__Wait(&setup, &reference, GRAPHICS_WAIT_NO_DEADLINE, &result) == OS_ENOENT);
    reference = completion;
    reference.Type = GraphicsObjectBuffer;
    assert(__Wait(&setup, &reference, GRAPHICS_WAIT_NO_DEADLINE, &result) == OS_ENOENT);
    assert(__Wait(&setup, &setup.Buffer, GRAPHICS_WAIT_NO_DEADLINE, &result) == OS_ENOENT);
    reference = completion;
    reference.Slot = 99;
    assert(__Wait(&setup, &reference, GRAPHICS_WAIT_NO_DEADLINE, &result) == OS_ENOENT);
    assert(__Wait(&setup, &otherCompletion, GRAPHICS_WAIT_NO_DEADLINE, &result) == OS_ENOENT);
    assert(result == OS_EUNKNOWN);

    // Another caller cannot wait in this session.
    assert(GraphicsCompletionWait(setup.Service, &other.Caller, &setup.Client.Session,
        &completion, GRAPHICS_WAIT_NO_DEADLINE, &waitIndex, &result) == OS_EPERMISSIONS);
    assert(GraphicsTestUsedWaits(setup.Service) == 0 && waitIndex == UINT32_MAX);

    // An index that no wait uses has nothing to hand over.
    assert(GraphicsWaitTake(setup.Service, 0, &answer) == OS_ENOENT);
    assert(GraphicsWaitTake(setup.Service, GraphicsWaitCapacity(setup.Service), &answer) == OS_ENOENT);
    GraphicsTestRunUntilEnded(&setup.Backend, setup.Service, &setup.Client, &completion);
    GraphicsTestRunUntilEnded(&setup.Backend, setup.Service, &other, &otherCompletion);
    GraphicsTestDestroy(setup.Service, &setup.Backend);
}

static void
__TwoSessions(void)
{
    struct __Setup            setup;
    struct GraphicsTestClient other;
    struct GraphicsObjectRef  otherBuffer;
    struct GraphicsObjectRef  otherCompletion;
    struct GraphicsObjectRef  otherReleased;
    struct GraphicsObjectRef  completion;
    uint32_t                  waitIndex;
    uint32_t                  otherWait;
    uint32_t                  otherShortWait;
    uint32_t                  otherReleasedWait;

    __Start(&setup, 111);
    GraphicsTestOpenClient(setup.Service, 2, &other);
    otherBuffer = GraphicsTestCreateBuffer(setup.Service, &other, 1, TEST_SIZE, 0x50);
    completion = GraphicsTestFill(setup.Service, &setup.Client, 1, &setup.Buffer, TEST_SIZE, 0x51, 2);
    otherCompletion = GraphicsTestFill(setup.Service, &other, 1, &otherBuffer, TEST_SIZE, 0x52, 30);
    otherReleased = GraphicsTestFill(setup.Service, &other, 2, &otherBuffer, TEST_SIZE, 0x53, 30);
    waitIndex = GraphicsTestWaitPending(setup.Service, &setup.Client, &completion, 1000);
    otherWait = GraphicsTestWaitPending(setup.Service, &other, &otherCompletion, GRAPHICS_WAIT_NO_DEADLINE);
    otherShortWait = GraphicsTestWaitPending(setup.Service, &other, &otherCompletion, 500);
    otherReleasedWait = GraphicsTestWaitPending(setup.Service, &other, &otherReleased, GRAPHICS_WAIT_NO_DEADLINE);

    // The first session's job ends. Only its wait is answered.
    GraphicsTestRunUntilEnded(&setup.Backend, setup.Service, &setup.Client, &completion);
    GraphicsTestExpectAnswer(setup.Service, waitIndex, GraphicsWaitOnCompletion,
        GraphicsWaitReplySend, OS_EOK, OS_EOK);
    GraphicsTestExpectPending(setup.Service, otherWait);
    GraphicsTestExpectPending(setup.Service, otherShortWait);

    // A wait in the first session again. A release in the other session and
    // a deadline in the other session do not end it.
    completion = GraphicsTestFill(setup.Service, &setup.Client, 2, &setup.Buffer, TEST_SIZE, 0x54, 30);
    waitIndex = GraphicsTestWaitPending(setup.Service, &setup.Client, &completion, GRAPHICS_WAIT_NO_DEADLINE);
    assert(GraphicsCompletionRelease(setup.Service, &other.Caller, &other.Session,
        &otherReleased) == OS_EOK);
    GraphicsTestExpectAnswer(setup.Service, otherReleasedWait, GraphicsWaitOnCompletion,
        GraphicsWaitReplySend, OS_ENOENT, OS_EOK);
    setup.Backend.Now = 500;
    assert(GraphicsTestAdvance(&setup.Backend, setup.Service, 1) == OS_EOK);
    GraphicsTestExpectAnswer(setup.Service, otherShortWait, GraphicsWaitOnCompletion,
        GraphicsWaitReplySend, OS_ETIMEOUT, OS_EOK);
    GraphicsTestExpectPending(setup.Service, waitIndex);
    GraphicsTestExpectPending(setup.Service, otherWait);

    GraphicsTestRunUntilEnded(&setup.Backend, setup.Service, &setup.Client, &completion);
    GraphicsTestRunUntilEnded(&setup.Backend, setup.Service, &other, &otherCompletion);
    GraphicsTestExpectAnswer(setup.Service, waitIndex, GraphicsWaitOnCompletion,
        GraphicsWaitReplySend, OS_EOK, OS_EOK);
    GraphicsTestExpectAnswer(setup.Service, otherWait, GraphicsWaitOnCompletion,
        GraphicsWaitReplySend, OS_EOK, OS_EOK);

    // The released completion's job went on and wrote its bytes.
    assert(GraphicsTestAdvance(&setup.Backend, setup.Service, 40) == OS_EOK);
    GraphicsTestExpectBytes(setup.Service, &other, &otherBuffer, TEST_SIZE, 0x53);
    GraphicsTestDestroy(setup.Service, &setup.Backend);
}

static void
__DropUndoesRegistration(void)
{
    struct __Setup           setup;
    struct GraphicsObjectRef completion;
    uint32_t                 dropped;
    uint32_t                 finished;

    __Start(&setup, 112);
    completion = GraphicsTestFill(setup.Service, &setup.Client, 1, &setup.Buffer, TEST_SIZE, 0x55, 4);

    // A registration that the protocol layer cannot keep is undone. The entry
    // is free again and nothing is answered later.
    dropped = GraphicsTestWaitPending(setup.Service, &setup.Client, &completion, GRAPHICS_WAIT_NO_DEADLINE);
    assert(GraphicsWaitDrop(setup.Service, dropped) == OS_EOK);
    assert(GraphicsTestUsedWaits(setup.Service) == 0);
    assert(GraphicsWaitDrop(setup.Service, dropped) == OS_ENOENT);
    assert(GraphicsWaitDrop(setup.Service, GraphicsWaitCapacity(setup.Service)) == OS_ENOENT);

    // Only a pending wait can be dropped. A finished one keeps its answer.
    finished = GraphicsTestWaitPending(setup.Service, &setup.Client, &completion, GRAPHICS_WAIT_NO_DEADLINE);
    GraphicsTestRunUntilEnded(&setup.Backend, setup.Service, &setup.Client, &completion);
    assert(GraphicsWaitDrop(setup.Service, finished) == OS_ENOENT);
    GraphicsTestExpectAnswer(setup.Service, finished, GraphicsWaitOnCompletion,
        GraphicsWaitReplySend, OS_EOK, OS_EOK);
    assert(GraphicsTestUsedWaits(setup.Service) == 0);
    GraphicsTestDestroy(setup.Service, &setup.Backend);
}

int
main(void)
{
    __EndedJobAnswersAtOnce();
    __PassedDeadlineAnswersAtOnce();
    __AnsweredWhenJobEnds();
    __FailedJobAnswers();
    __TimeoutKeepsJob();
    __NeverEarly();
    __NoDeadline();
    __SeveralWaitsOnOneCompletion();
    __FullTable();
    __ReferencesThatDoNotResolve();
    __TwoSessions();
    __DropUndoesRegistration();
    puts("graphics waits: answers, deadlines, several waits, table bound, references and sessions passed");
    return 0;
}
