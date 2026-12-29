/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "job_fixture.h"
#include "../../librt/libddk/graphics/private.h"
#include <ddk/graphics/cpu_access.h>
#include <assert.h>
#include <stdio.h>

static void
__ReleaseAfterAcceptance(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct GraphicsTestClient client;
    struct GraphicsTestJob job;
    struct GraphicsObjectRef source;
    struct GraphicsObjectRef target;
    struct GraphicsObjectRef mapping;
    struct GraphicsObjectRef completion;
    struct GraphicsObjectRef retry;
    uint32_t creates;

    assert(GraphicsTestCreate(&backend, 91, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 1, &client);
    source = GraphicsTestCreateBuffer(service, &client, 1, 64, 0x31);
    target = GraphicsTestCreateBuffer(service, &client, 2, 64, 0x32);
    mapping = GraphicsTestMapBuffer(service, &client, 1, &target);
    GraphicsTestJobInit(&job, 1, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &source, GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &mapping, GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 4, &completion) == OS_EOK);
    assert(GraphicsTestPendingUses(service, &client, &target) == 1);

    // Drop every public reference the job uses at once. The job keeps the
    // source storage, the mapping and the target storage until it has ended.
    assert(GraphicsBufferRelease(service, &client.Caller, &client.Session, &source) == OS_EOK);
    assert(GraphicsMappingRelease(service, &client.Caller, &client.Session, &mapping) == OS_EOK);
    assert(GraphicsCompletionRelease(service, &client.Caller, &client.Session, &completion) == OS_EOK);
    assert(backend.Memory.LiveBuffers == 2 && backend.Gpu.LiveMappings == 1);
    assert(backend.Gpu.UnbindCalls == 0 && backend.Execution.LiveJobs == 1);

    // The job keeps the released source's storage. A retry of its creation ID
    // is refused like any released ID and creates nothing. A retry with
    // another size is a changed retry, which is checked first.
    creates = backend.Memory.CreateCalls;
    assert(GraphicsBufferCreate(service, &client.Caller, &client.Session, 1, 64, &retry) == OS_ENOENT);
    assert(GraphicsBufferCreate(service, &client.Caller, &client.Session, 1, 128, &retry) == OS_EPROTOCOL);
    assert(backend.Memory.CreateCalls == creates);

    assert(GraphicsTestAdvance(&backend, service, 6) == OS_EOK);
    assert(backend.Execution.CompletedJobs == 1 && backend.Execution.LiveJobs == 0);
    assert(backend.Gpu.UnbindCalls == 1 && backend.Gpu.LiveMappings == 0);
    assert(backend.Memory.LiveBuffers == 1);
    GraphicsTestExpectBytes(service, &client, &target, 64, 0x31);
    // The storage is gone now, and the ID stays used.
    assert(GraphicsBufferCreate(service, &client.Caller, &client.Session, 1, 64, &retry) == OS_ENOENT);
    assert(backend.Memory.CreateCalls == creates);
    GraphicsTestDestroy(service, &backend);
}

static void
__UnbindWaitsForLastJob(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct GraphicsTestClient client;
    struct GraphicsTestJob job;
    struct GraphicsObjectRef buffers[3];
    struct GraphicsObjectRef mapping;
    struct GraphicsObjectRef first;
    struct GraphicsObjectRef second;

    assert(GraphicsTestCreate(&backend, 92, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 1, &client);
    buffers[0] = GraphicsTestCreateBuffer(service, &client, 1, 64, 0x41);
    buffers[1] = GraphicsTestCreateBuffer(service, &client, 2, 64, 0x42);
    buffers[2] = GraphicsTestCreateBuffer(service, &client, 3, 64, 0x43);
    mapping = GraphicsTestMapBuffer(service, &client, 1, &buffers[0]);

    // Two jobs use the mapping: the first writes through it, the second reads.
    GraphicsTestJobInit(&job, 1, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[1], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &mapping, GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 2, &first) == OS_EOK);
    GraphicsTestJobInit(&job, 2, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &mapping, GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[2], GraphicsAccessOverwrite);
    GraphicsTestJobAccess(&job, &mapping, GraphicsAccessRead);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 4, &second) == OS_EOK);
    assert(GraphicsTestMappingJobs(service, &client, &mapping) == 2);

    // Release waits for the last job before it unbinds.
    assert(GraphicsMappingRelease(service, &client.Caller, &client.Session, &mapping) == OS_EOK);
    assert(backend.Gpu.UnbindCalls == 0);
    assert(GraphicsTestAdvance(&backend, service, 4) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &first, OS_EOK, OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &second, OS_EINPROGRESS, OS_EOK);
    assert(backend.Gpu.UnbindCalls == 0 && backend.Gpu.LiveMappings == 1);
    assert(GraphicsTestAdvance(&backend, service, 4) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &second, OS_EOK, OS_EOK);
    assert(backend.Gpu.UnbindCalls == 1 && backend.Gpu.LiveMappings == 0);
    GraphicsTestExpectBytes(service, &client, &buffers[2], 64, 0x42);
    GraphicsTestDestroy(service, &backend);
}

/** Create two buffers, map the second and accept a copy into the mapping. */
static void
__StartMappedCopy(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    uint32_t                         delay)
{
    struct GraphicsTestJob   job;
    struct GraphicsObjectRef source;
    struct GraphicsObjectRef target;
    struct GraphicsObjectRef mapping;
    struct GraphicsObjectRef completion;

    source = GraphicsTestCreateBuffer(service, client, 1, 64, 0x51);
    target = GraphicsTestCreateBuffer(service, client, 2, 64, 0x52);
    mapping = GraphicsTestMapBuffer(service, client, 1, &target);
    GraphicsTestJobInit(&job, 1, &client->Contexts[0]);
    GraphicsTestJobAccess(&job, &source, GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &mapping, GraphicsAccessOverwrite);
    GraphicsTestJobAccess(&job, &target, GraphicsAccessRead);
    assert(GraphicsTestSubmitJob(service, client, &job, 64, delay, &completion) == OS_EOK);
}

static void
__CloseAndDisconnectWithJobs(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct GraphicsTestClient first;
    struct GraphicsTestClient second;
    struct GraphicsSessionInfo info;

    assert(GraphicsTestCreate(&backend, 93, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 1, &first);
    __StartMappedCopy(service, &first, 4);

    // Close drops the public references but waits for the accepted job.
    assert(GraphicsSessionClose(service, &first.Caller, &first.Session) == OS_EBUSY);
    assert(GraphicsSessionQuery(service, &first.Caller, &first.Session, &info) == OS_EOK);
    assert(info.Closing && backend.Gpu.LiveMappings == 1 && backend.Memory.LiveBuffers == 2);
    assert(GraphicsTestAdvance(&backend, service, 6) == OS_EBUSY);
    assert(GraphicsSessionQuery(service, &first.Caller, &first.Session, &info) == OS_ENOENT);
    assert(backend.Gpu.LiveMappings == 0 && backend.Memory.LiveBuffers == 0);
    assert(backend.Execution.CompletedJobs == 1);

    // A disconnect while the device hangs keeps everything the job uses.
    GraphicsTestOpenClient(service, 2, &second);
    __StartMappedCopy(service, &second, 0);
    backend.Execution.Hang = true;
    assert(GraphicsServiceDisconnect(service, second.Caller.Endpoint) == OS_EBUSY);
    assert(GraphicsTestAdvance(&backend, service, 4) == OS_EBUSY);
    assert(GraphicsSessionQuery(service, &second.Caller, &second.Session, &info) == OS_EOK);
    assert(info.Closing && backend.Gpu.LiveMappings == 1 && backend.Memory.LiveBuffers == 2);
    assert(backend.Execution.LiveJobs == 1 && backend.Gpu.UnbindCalls == 1);

    // Once the device moves again, cleanup finishes without the client.
    backend.Execution.Hang = false;
    assert(GraphicsTestAdvance(&backend, service, 1) == OS_EOK);
    assert(GraphicsSessionQuery(service, &second.Caller, &second.Session, &info) == OS_ENOENT);
    assert(backend.Gpu.LiveMappings == 0 && backend.Memory.LiveBuffers == 0);
    assert(backend.Gpu.UnbindCalls == 2);
    GraphicsTestDestroy(service, &backend);
}

static void
__WithoutMemoryCallbacks(void)
{
    struct GraphicsTestBackend backend = { .Gpu = { .Disabled = true } };
    struct GraphicsService* service;
    struct GraphicsTestClient client;
    struct GraphicsTestJob job;
    struct GraphicsObjectRef buffers[2];
    struct GraphicsObjectRef mapping = { .Slot = 1, .Generation = 1, .Type = GraphicsObjectMapping };
    struct GraphicsObjectRef completion = { 0 };
    uint32_t fences;

    assert(GraphicsTestCreate(&backend, 94, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 1, &client);
    buffers[0] = GraphicsTestCreateBuffer(service, &client, 1, 64, 0x61);
    buffers[1] = GraphicsTestCreateBuffer(service, &client, 2, 64, 0x62);
    fences = GraphicsTestFreeFences(service);

    // A mapping access cannot be resolved and leaves nothing behind.
    GraphicsTestJobInit(&job, 1, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &mapping, GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &completion) == OS_ENOTSUPPORTED);
    assert(completion.Generation == 0 && backend.Execution.PrepareCalls == 0);
    assert(GraphicsTestFreeFences(service) == fences);

    // Buffer accesses still work, with the same request ID.
    GraphicsTestJobInit(&job, 1, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[1], GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &completion) == OS_EOK);
    assert(GraphicsTestAdvance(&backend, service, 2) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &completion, OS_EOK, OS_EOK);
    GraphicsTestExpectBytes(service, &client, &buffers[1], 64, 0x61);
    GraphicsTestDestroy(service, &backend);
}

static void
__CpuAccessBlocksEveryAccess(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct GraphicsTestClient client;
    struct GraphicsTestJob job;
    struct GraphicsObjectRef buffers[3];
    struct GraphicsObjectRef mapping;
    struct GraphicsObjectRef completion = { 0 };
    struct GraphicsCpuView view;

    assert(GraphicsTestCreate(&backend, 95, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 1, &client);
    buffers[0] = GraphicsTestCreateBuffer(service, &client, 1, 64, 0x71);
    buffers[1] = GraphicsTestCreateBuffer(service, &client, 2, 64, 0x72);
    buffers[2] = GraphicsTestCreateBuffer(service, &client, 3, 64, 0x73);
    mapping = GraphicsTestMapBuffer(service, &client, 1, &buffers[2]);
    GraphicsTestJobInit(&job, 1, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[1], GraphicsAccessOverwrite);
    GraphicsTestJobAccess(&job, &mapping, GraphicsAccessRead);

    // Active CPU access on the last buffer blocks the job, also through the
    // mapping.
    assert(GraphicsBufferBeginCpu(service, &client.Caller, &client.Session,
        &buffers[2], 0, 64, GraphicsCpuRead, &view) == OS_EOK);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &completion) == OS_EBUSY);

    // An End that failed leaves the access Ending, which still blocks.
    backend.Memory.FailEnd = true;
    assert(GraphicsBufferEndCpu(service, &client.Caller, &client.Session,
        &view.Access, OS_EOK) == OS_EDEVFAULT);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &completion) == OS_EBUSY);
    assert(completion.Generation == 0 && backend.Execution.PrepareCalls == 0);
    backend.Memory.FailEnd = false;
    assert(GraphicsServiceCollect(service) == OS_EOK);

    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &completion) == OS_EOK);
    assert(GraphicsTestAdvance(&backend, service, 2) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &completion, OS_EOK, OS_EOK);
    GraphicsTestDestroy(service, &backend);
}

/**
 * Fill one session with waiting jobs that each depend on a job that already
 * ended and was released. Returns after six such pairs.
 */
static void
__WaitBehindBlocker(
    _In_    struct GraphicsService*          service,
    _InOut_ struct GraphicsTestBackend*      backend,
    _In_    const struct GraphicsTestClient* client)
{
    struct GraphicsTestJob   job;
    struct GraphicsObjectRef buffers[4];
    struct GraphicsObjectRef finished;
    struct GraphicsObjectRef unused;
    uint64_t                 id = 1;
    uint32_t                 i;

    buffers[0] = GraphicsTestCreateBuffer(service, client, 1, 64, 0x81);
    buffers[1] = GraphicsTestCreateBuffer(service, client, 2, 64, 0x82);
    buffers[2] = GraphicsTestCreateBuffer(service, client, 3, 64, 0x83);
    buffers[3] = GraphicsTestCreateBuffer(service, client, 4, 64, 0x84);

    // A long job blocks the first context, so every later job there waits.
    GraphicsTestJobInit(&job, id++, &client->Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[1], GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitJob(service, client, &job, 64, 1000, &unused) == OS_EOK);
    for (i = 0; i < 6; i++) {
        // The dependency is still pending when the waiting job is accepted,
        // so the waiting job takes a fence reference on it.
        GraphicsTestJobInit(&job, id++, &client->Contexts[1]);
        GraphicsTestJobAccess(&job, &buffers[2], GraphicsAccessOverwrite);
        assert(GraphicsTestSubmitFillJob(service, client, &job, 64, (uint8_t)i, 0, &finished) == OS_EOK);
        GraphicsTestJobInit(&job, id++, &client->Contexts[0]);
        GraphicsTestJobAccess(&job, &buffers[3], GraphicsAccessWrite);
        GraphicsTestJobDepend(&job, &finished);
        assert(GraphicsTestSubmitFillJob(service, client, &job, 64, 0x90, 0, &unused) == OS_EOK);

        // The dependency ends and its entry is freed. Progress must have
        // released the waiting job's reference by then.
        assert(GraphicsTestAdvance(backend, service, 2) == OS_EOK);
        assert(GraphicsCompletionRelease(service, &client->Caller, &client->Session, &finished) == OS_EOK);
    }
}

/**
 * Fill one session with waiting jobs that each depend on a job that had
 * already ended when the waiting job was accepted. Each ended job is released
 * at once, with no progress in between.
 */
static void
__WaitOnEndedJobs(
    _In_    struct GraphicsService*          service,
    _InOut_ struct GraphicsTestBackend*      backend,
    _In_    const struct GraphicsTestClient* client)
{
    struct GraphicsTestJob   job;
    struct GraphicsObjectRef buffers[4];
    struct GraphicsObjectRef ended[6];
    struct GraphicsObjectRef unused;
    uint32_t                 i;

    buffers[0] = GraphicsTestCreateBuffer(service, client, 1, 64, 0x81);
    buffers[1] = GraphicsTestCreateBuffer(service, client, 2, 64, 0x82);
    buffers[2] = GraphicsTestCreateBuffer(service, client, 3, 64, 0x83);
    buffers[3] = GraphicsTestCreateBuffer(service, client, 4, 64, 0x84);
    GraphicsTestJobInit(&job, 1, &client->Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[1], GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitJob(service, client, &job, 64, 1000, &unused) == OS_EOK);
    for (i = 0; i < 6; i++) {
        GraphicsTestJobInit(&job, i + 2, &client->Contexts[1]);
        GraphicsTestJobAccess(&job, &buffers[2], GraphicsAccessOverwrite);
        assert(GraphicsTestSubmitFillJob(service, client, &job, 64, (uint8_t)i, 0, &ended[i]) == OS_EOK);
    }
    assert(GraphicsTestAdvance(backend, service, 15) == OS_EOK);
    for (i = 0; i < 6; i++) {
        GraphicsTestExpectCompletion(service, client, &ended[i], OS_EOK, OS_EOK);
    }

    // Each dependency has ended, so the waiting job records its result and
    // takes no fence reference. Releasing it then frees its fence at once.
    for (i = 0; i < 6; i++) {
        GraphicsTestJobInit(&job, i + 8, &client->Contexts[0]);
        GraphicsTestJobAccess(&job, &buffers[3], GraphicsAccessWrite);
        GraphicsTestJobDepend(&job, &ended[i]);
        assert(GraphicsTestSubmitFillJob(service, client, &job, 64, 0x90, 0, &unused) == OS_EOK);
        assert(GraphicsCompletionRelease(service, &client->Caller, &client->Session, &ended[i]) == OS_EOK);
    }
}

static void
__PoolHoldsEndedDependencies(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct GraphicsTestClient first;
    struct GraphicsTestClient second;
    uint32_t fences;

    // As above: 14 live jobs fit, 26 fences would not.
    assert(GraphicsTestCreate(&backend, 97, &service) == OS_EOK);
    fences = GraphicsTestFreeFences(service);
    GraphicsTestOpenClient(service, 1, &first);
    GraphicsTestOpenClient(service, 2, &second);
    __WaitOnEndedJobs(service, &backend, &first);
    __WaitOnEndedJobs(service, &backend, &second);
    assert(GraphicsTestFreeFences(service) == fences - 14);
    assert(GraphicsTestAdvance(&backend, service, 1010) == OS_EOK);
    assert(backend.Execution.LiveJobs == 0);
    GraphicsTestDestroy(service, &backend);
}

static void
__PoolHoldsWaitingJobs(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct GraphicsTestClient first;
    struct GraphicsTestClient second;
    uint32_t fences;

    // The pool holds MaxJobs + MaxBuffers fences per session, 24 here. Two
    // sessions with seven live jobs each need 14. If waiting jobs kept their
    // references to the six ended jobs each, they would need 26.
    assert(GraphicsTestCreate(&backend, 96, &service) == OS_EOK);
    fences = GraphicsTestFreeFences(service);
    assert(fences == 24);
    GraphicsTestOpenClient(service, 1, &first);
    GraphicsTestOpenClient(service, 2, &second);
    __WaitBehindBlocker(service, &backend, &first);
    __WaitBehindBlocker(service, &backend, &second);
    assert(GraphicsTestFreeFences(service) == fences - 14);
    assert(GraphicsTestAdvance(&backend, service, 1010) == OS_EOK);
    assert(backend.Execution.LiveJobs == 0);
    GraphicsTestDestroy(service, &backend);
}

/** Find the session's job entry in a given state. Tests use it to reach private state. */
static struct GraphicsJobSlot*
__JobInState(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    enum GraphicsJobState            state)
{
    struct GraphicsSessionSlot* session;
    uint32_t                    i;

    assert(GraphicsFindSession(service, &client->Caller, &client->Session, &session) == OS_EOK);
    for (i = 0; i < service->Info.Resources.MaxJobs; i++) {
        if (session->Resources.Jobs[i].State == state) {
            return &session->Resources.Jobs[i];
        }
    }
    return NULL;
}

static void
__FinishRetryDropsUsesOnce(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct GraphicsTestClient client;
    struct GraphicsTestJob job;
    struct GraphicsObjectRef buffers[2];
    struct GraphicsObjectRef mapping;
    struct GraphicsObjectRef completion;
    struct GraphicsJobSlot* running;
    unsigned int generation;

    assert(GraphicsTestCreate(&backend, 98, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 1, &client);
    buffers[0] = GraphicsTestCreateBuffer(service, &client, 1, 64, 0x91);
    buffers[1] = GraphicsTestCreateBuffer(service, &client, 2, 64, 0x92);
    mapping = GraphicsTestMapBuffer(service, &client, 1, &buffers[1]);
    GraphicsTestJobInit(&job, 1, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &mapping, GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 2, &completion) == OS_EOK);
    assert(GraphicsTestAdvance(&backend, service, 1) == OS_EOK);

    // Make the libos finish step fail once. No public call can do that, so
    // this case changes the generation of the running job's own completion
    // reference. libos then rejects the signal and changes nothing.
    running = __JobInState(service, &client, GraphicsJobRunning);
    assert(running != NULL);
    generation = running->Access.Completion.Generation;
    running->Access.Completion.Generation = generation + 1000;
    assert(GraphicsTestAdvance(&backend, service, 3) == OS_ENOENT);
    assert(running->State == GraphicsJobFinishing);
    GraphicsTestExpectCompletion(service, &client, &completion, OS_EINPROGRESS, OS_EOK);

    // A failed finish keeps every count, so storage and mapping stay in use.
    assert(GraphicsTestPendingUses(service, &client, &buffers[0]) == 1);
    assert(GraphicsTestPendingUses(service, &client, &buffers[1]) == 1);
    assert(GraphicsTestMappingJobs(service, &client, &mapping) == 1);
    assert(GraphicsTestContextJobs(service, &client, &client.Contexts[0]) == 1);

    // The retry succeeds and drops each count exactly once.
    running->Access.Completion.Generation = generation;
    assert(GraphicsTestAdvance(&backend, service, 1) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &completion, OS_EOK, OS_EOK);
    assert(GraphicsTestPendingUses(service, &client, &buffers[0]) == 0);
    assert(GraphicsTestPendingUses(service, &client, &buffers[1]) == 0);
    assert(GraphicsTestMappingJobs(service, &client, &mapping) == 0);
    assert(GraphicsTestContextJobs(service, &client, &client.Contexts[0]) == 0);
    assert(backend.Execution.CompletedJobs == 1);
    GraphicsTestDestroy(service, &backend);
}

/**
 * GraphicsJobStartAccepted, called directly (private), only tries to start a
 * Waiting job. A job that runs is not started a second time, and a job that a
 * rejected start moved to Finishing stays there until progress finishes it.
 */
static void
__StartAcceptedOnlyTriesWaitingJobs(void)
{
    struct GraphicsTestBackend  backend = { 0 };
    struct GraphicsService*     service;
    struct GraphicsTestClient   client;
    struct GraphicsTestJob      job;
    struct GraphicsObjectRef    buffers[4];
    struct GraphicsObjectRef    started;
    struct GraphicsObjectRef    rejected;
    struct GraphicsSessionSlot* session;
    struct GraphicsJobSlot*     running;
    struct GraphicsJobSlot*     finishing;

    assert(GraphicsTestCreate(&backend, 102, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 1, &client);
    assert(GraphicsFindSession(service, &client.Caller, &client.Session, &session) == OS_EOK);
    buffers[0] = GraphicsTestCreateBuffer(service, &client, 1, 64, 0xb1);
    buffers[1] = GraphicsTestCreateBuffer(service, &client, 2, 64, 0xb2);
    buffers[2] = GraphicsTestCreateBuffer(service, &client, 3, 64, 0xb3);
    buffers[3] = GraphicsTestCreateBuffer(service, &client, 4, 64, 0xb4);

    GraphicsTestJobInit(&job, 1, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[1], GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 4, &started) == OS_EOK);
    running = __JobInState(service, &client, GraphicsJobRunning);
    assert(running != NULL && backend.Execution.StartCalls == 1);
    assert(GraphicsJobStartAccepted(service, session, running) == OS_EOK);
    assert(running->State == GraphicsJobRunning && backend.Execution.StartCalls == 1);

    // In another context and on other buffers, so nothing blocks it.
    backend.Execution.FailStart = true;
    GraphicsTestJobInit(&job, 2, &client.Contexts[1]);
    GraphicsTestJobAccess(&job, &buffers[2], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[3], GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &rejected) == OS_EOK);
    backend.Execution.FailStart = false;
    finishing = __JobInState(service, &client, GraphicsJobFinishing);
    assert(finishing != NULL && backend.Execution.StartCalls == 2);
    assert(GraphicsJobStartAccepted(service, session, finishing) == OS_EOK);
    assert(finishing->State == GraphicsJobFinishing && backend.Execution.StartCalls == 2);
    GraphicsTestExpectCompletion(service, &client, &rejected, OS_EINPROGRESS, OS_EOK);

    assert(GraphicsTestAdvance(&backend, service, 4) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &rejected, OS_EOK, OS_EDEVFAULT);
    GraphicsTestExpectCompletion(service, &client, &started, OS_EOK, OS_EOK);
    assert(backend.Execution.StartCalls == 2);
    GraphicsTestDestroy(service, &backend);
}

int
main(void)
{
    __ReleaseAfterAcceptance();
    __UnbindWaitsForLastJob();
    __CloseAndDisconnectWithJobs();
    __WithoutMemoryCallbacks();
    __CpuAccessBlocksEveryAccess();
    __PoolHoldsWaitingJobs();
    __PoolHoldsEndedDependencies();
    __FinishRetryDropsUsesOnce();
    __StartAcceptedOnlyTriesWaitingJobs();
    puts("graphics job lifetimes: releases, unbind, close, disconnect, CPU access, fence capacity and the "
        "start of accepted jobs passed");
    return 0;
}
