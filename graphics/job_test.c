/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "job_fixture.h"
#include <assert.h>
#include <stdio.h>

static void
__ExpectByteAt(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsObjectRef*  buffer,
    _In_    uint64_t                         offset,
    _In_    uint8_t                          value)
{
    uint8_t byte = (uint8_t)~value;

    assert(GraphicsBufferRead(service, &client->Caller, &client->Session,
        buffer, offset, &byte, 1) == OS_EOK);
    assert(byte == value);
}

static void
__MultiBufferCopy(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct GraphicsTestClient client;
    struct GraphicsTestJob job;
    struct GraphicsObjectRef buffers[3];
    struct GraphicsObjectRef completion;
    struct GraphicsObjectRef retry;
    uint32_t fences;

    assert(GraphicsTestCreate(&backend, 81, &service) == OS_EOK);
    fences = GraphicsTestFreeFences(service);
    GraphicsTestOpenClient(service, 1, &client);
    buffers[0] = GraphicsTestCreateBuffer(service, &client, 1, 64, 0x11);
    buffers[1] = GraphicsTestCreateBuffer(service, &client, 2, 64, 0x22);
    buffers[2] = GraphicsTestCreateBuffer(service, &client, 3, 64, 0x33);

    // A copy that also names a third buffer, only for ordering.
    GraphicsTestJobInit(&job, 1, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[1], GraphicsAccessOverwrite);
    GraphicsTestJobAccess(&job, &buffers[2], GraphicsAccessRead);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 2, &completion) == OS_EOK);
    assert(GraphicsTestPendingUses(service, &client, &buffers[0]) == 1);
    assert(GraphicsTestPendingUses(service, &client, &buffers[1]) == 1);
    assert(GraphicsTestPendingUses(service, &client, &buffers[2]) == 1);

    // An identical retry returns the same completion without preparing again.
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 2, &retry) == OS_EOK);
    assert(retry.Generation == completion.Generation && backend.Execution.PrepareCalls == 1);

    GraphicsTestExpectCompletion(service, &client, &completion, OS_EINPROGRESS, OS_EOK);
    assert(GraphicsTestAdvance(&backend, service, 3) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &completion, OS_EOK, OS_EOK);
    GraphicsTestExpectBytes(service, &client, &buffers[1], 64, 0x11);
    GraphicsTestExpectBytes(service, &client, &buffers[2], 64, 0x33);
    assert(GraphicsTestPendingUses(service, &client, &buffers[0]) == 0);
    assert(GraphicsCompletionRelease(service, &client.Caller, &client.Session, &completion) == OS_EOK);
    assert(GraphicsTestFreeFences(service) == fences);
    GraphicsTestDestroy(service, &backend);
}

static void
__DuplicateAccessesMerge(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct GraphicsTestClient client;
    struct GraphicsTestJob job;
    struct GraphicsObjectRef source;
    struct GraphicsObjectRef target;
    struct GraphicsObjectRef broken;
    struct GraphicsObjectRef merged;
    struct GraphicsObjectRef repaired;
    uint32_t starts;

    assert(GraphicsTestCreate(&backend, 82, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 1, &client);
    source = GraphicsTestCreateBuffer(service, &client, 1, 64, 0x10);
    target = GraphicsTestCreateBuffer(service, &client, 2, 64, 0x20);

    // A failed writer leaves the target's contents invalid.
    backend.Execution.Result = OS_EDEVFAULT;
    GraphicsTestJobInit(&job, 1, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &source, GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &target, GraphicsAccessWrite);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &broken) == OS_EOK);
    backend.Execution.Result = OS_EOK;
    assert(GraphicsTestAdvance(&backend, service, 2) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &broken, OS_EOK, OS_EDEVFAULT);
    starts = backend.Execution.StartCalls;

    // Overwrite and Read of the same buffer merge into Write. A write needs the
    // earlier contents, so the job fails without starting.
    GraphicsTestJobInit(&job, 2, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &source, GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &target, GraphicsAccessOverwrite);
    GraphicsTestJobAccess(&job, &target, GraphicsAccessRead);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &merged) == OS_EOK);
    assert(GraphicsTestPendingUses(service, &client, &target) == 1);
    assert(GraphicsTestAdvance(&backend, service, 2) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &merged, OS_EOK, OS_EDEVFAULT);
    assert(backend.Execution.StartCalls == starts);

    // The same overwrite alone ignores the failed writer and repairs the buffer.
    GraphicsTestJobInit(&job, 3, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &source, GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &target, GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &repaired) == OS_EOK);
    assert(GraphicsTestAdvance(&backend, service, 2) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &repaired, OS_EOK, OS_EOK);
    GraphicsTestExpectBytes(service, &client, &target, 64, 0x10);
    GraphicsTestDestroy(service, &backend);
}

static void
__MappingAliasesBuffer(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct GraphicsTestClient client;
    struct GraphicsTestJob job;
    struct GraphicsObjectRef buffers[3];
    struct GraphicsObjectRef mapping;
    struct GraphicsObjectRef writer;
    struct GraphicsObjectRef reader;

    assert(GraphicsTestCreate(&backend, 83, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 1, &client);
    buffers[0] = GraphicsTestCreateBuffer(service, &client, 1, 64, 0x01);
    buffers[1] = GraphicsTestCreateBuffer(service, &client, 2, 64, 0x02);
    buffers[2] = GraphicsTestCreateBuffer(service, &client, 3, 64, 0x03);
    mapping = GraphicsTestMapBuffer(service, &client, 1, &buffers[0]);

    // A buffer named directly and through its mapping is one storage. It is
    // counted once and tracked as one access.
    GraphicsTestJobInit(&job, 1, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[1], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &mapping, GraphicsAccessOverwrite);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 6, &writer) == OS_EOK);
    assert(GraphicsTestPendingUses(service, &client, &buffers[0]) == 1);

    // A reader in another context names the buffer directly. It must still
    // wait for the writer that used the mapping.
    GraphicsTestJobInit(&job, 2, &client.Contexts[1]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[2], GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &reader) == OS_EOK);
    assert(GraphicsTestAdvance(&backend, service, 3) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &reader, OS_EINPROGRESS, OS_EOK);
    assert(GraphicsTestAdvance(&backend, service, 8) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &writer, OS_EOK, OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &reader, OS_EOK, OS_EOK);
    GraphicsTestExpectBytes(service, &client, &buffers[2], 64, 0x02);
    GraphicsTestDestroy(service, &backend);
}

static void
__ReadersAndWriters(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct GraphicsTestClient client;
    struct GraphicsTestJob job;
    struct GraphicsObjectRef buffers[4];
    struct GraphicsObjectRef slowReader;
    struct GraphicsObjectRef fastReader;
    struct GraphicsObjectRef sameContext;
    struct GraphicsObjectRef writer;
    struct GraphicsObjectRef lastWriter;

    assert(GraphicsTestCreate(&backend, 84, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 1, &client);
    buffers[0] = GraphicsTestCreateBuffer(service, &client, 1, 64, 0x41);
    buffers[1] = GraphicsTestCreateBuffer(service, &client, 2, 64, 0x42);
    buffers[2] = GraphicsTestCreateBuffer(service, &client, 3, 64, 0x43);
    buffers[3] = GraphicsTestCreateBuffer(service, &client, 4, 64, 0x44);

    // Two readers of buffer 0 in different contexts do not wait for each other.
    GraphicsTestJobInit(&job, 1, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[1], GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 8, &slowReader) == OS_EOK);
    GraphicsTestJobInit(&job, 2, &client.Contexts[1]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[2], GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &fastReader) == OS_EOK);

    // Jobs of one context still run in request order, even read-only ones.
    GraphicsTestJobInit(&job, 3, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[3], GraphicsAccessWrite);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &sameContext) == OS_EOK);

    // A writer of buffer 0 waits for all three earlier readers. Another
    // writer of buffer 0 then waits for that writer.
    GraphicsTestJobInit(&job, 4, &client.Contexts[1]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitFillJob(service, &client, &job, 64, 0x99, 0, &writer) == OS_EOK);
    GraphicsTestJobInit(&job, 5, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessWrite);
    assert(GraphicsTestSubmitFillJob(service, &client, &job, 32, 0xaa, 0, &lastWriter) == OS_EOK);

    assert(GraphicsTestAdvance(&backend, service, 3) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &fastReader, OS_EOK, OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &slowReader, OS_EINPROGRESS, OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &sameContext, OS_EINPROGRESS, OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &writer, OS_EINPROGRESS, OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &lastWriter, OS_EINPROGRESS, OS_EOK);
    assert(GraphicsTestAdvance(&backend, service, 20) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &lastWriter, OS_EOK, OS_EOK);

    // Every reader saw the original bytes, so the first writer waited for all
    // of them. The last writer changed only the first half, after the first
    // writer had filled the whole buffer.
    GraphicsTestExpectBytes(service, &client, &buffers[1], 64, 0x41);
    GraphicsTestExpectBytes(service, &client, &buffers[2], 64, 0x41);
    GraphicsTestExpectBytes(service, &client, &buffers[3], 64, 0x41);
    GraphicsTestExpectBytes(service, &client, &buffers[0], 32, 0xaa);
    __ExpectByteAt(service, &client, &buffers[0], 63, 0x99);
    GraphicsTestDestroy(service, &backend);
}

static void
__WriterOrderAcrossContexts(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct GraphicsTestClient client;
    struct GraphicsTestJob job;
    struct GraphicsObjectRef buffers[4];
    struct GraphicsObjectRef first;
    struct GraphicsObjectRef second;
    struct GraphicsObjectRef reader;

    assert(GraphicsTestCreate(&backend, 85, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 1, &client);
    buffers[0] = GraphicsTestCreateBuffer(service, &client, 1, 64, 0x50);
    buffers[1] = GraphicsTestCreateBuffer(service, &client, 2, 64, 0x51);
    buffers[2] = GraphicsTestCreateBuffer(service, &client, 3, 64, 0x52);
    buffers[3] = GraphicsTestCreateBuffer(service, &client, 4, 64, 0x53);

    // Two writers of buffer 0 in different contexts run in request order.
    GraphicsTestJobInit(&job, 1, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[1], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 6, &first) == OS_EOK);
    GraphicsTestJobInit(&job, 2, &client.Contexts[1]);
    GraphicsTestJobAccess(&job, &buffers[2], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &second) == OS_EOK);

    // A reader in the first context waits for the second writer.
    GraphicsTestJobInit(&job, 3, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[3], GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &reader) == OS_EOK);

    assert(GraphicsTestAdvance(&backend, service, 3) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &second, OS_EINPROGRESS, OS_EOK);
    assert(GraphicsTestAdvance(&backend, service, 12) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &first, OS_EOK, OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &second, OS_EOK, OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &reader, OS_EOK, OS_EOK);
    GraphicsTestExpectBytes(service, &client, &buffers[0], 64, 0x52);
    GraphicsTestExpectBytes(service, &client, &buffers[3], 64, 0x52);
    GraphicsTestDestroy(service, &backend);
}

static void
__SeveralDependencies(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct GraphicsTestClient client;
    struct GraphicsTestJob job;
    struct GraphicsObjectRef buffers[4];
    struct GraphicsObjectRef good;
    struct GraphicsObjectRef failed;
    struct GraphicsObjectRef slow;
    struct GraphicsObjectRef waiting;
    struct GraphicsObjectRef blocked;
    uint32_t fences;
    uint32_t starts;
    uint8_t byte;

    assert(GraphicsTestCreate(&backend, 86, &service) == OS_EOK);
    fences = GraphicsTestFreeFences(service);
    GraphicsTestOpenClient(service, 1, &client);
    buffers[0] = GraphicsTestCreateBuffer(service, &client, 1, 64, 0x60);
    buffers[1] = GraphicsTestCreateBuffer(service, &client, 2, 64, 0x61);
    buffers[2] = GraphicsTestCreateBuffer(service, &client, 3, 64, 0x62);
    buffers[3] = GraphicsTestCreateBuffer(service, &client, 4, 64, 0x63);

    // One dependency succeeds, the other fails. Both end before the new job is
    // accepted, so it records their results and holds no fence.
    GraphicsTestJobInit(&job, 1, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[1], GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &good) == OS_EOK);
    backend.Execution.Result = OS_EDEVFAULT;
    GraphicsTestJobInit(&job, 2, &client.Contexts[1]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[2], GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &failed) == OS_EOK);
    backend.Execution.Result = OS_EOK;
    assert(GraphicsTestAdvance(&backend, service, 2) == OS_EOK);
    starts = backend.Execution.StartCalls;
    GraphicsTestJobInit(&job, 3, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[3], GraphicsAccessOverwrite);
    GraphicsTestJobDepend(&job, &good);
    GraphicsTestJobDepend(&job, &failed);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &blocked) == OS_EOK);
    assert(GraphicsTestAdvance(&backend, service, 2) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &blocked, OS_EOK, OS_EDEVFAULT);
    assert(backend.Execution.StartCalls == starts);

    // The failed job is the last writer of buffer 3, so its contents now count
    // as invalid until an overwrite.
    assert(GraphicsBufferRead(service, &client.Caller, &client.Session,
        &buffers[3], 0, &byte, 1) == OS_EDEVFAULT);

    // Dependencies that are still pending at admission are waited for. The
    // job starts only after the slower one ended, and then succeeds.
    GraphicsTestJobInit(&job, 4, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[1], GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 8, &slow) == OS_EOK);
    GraphicsTestJobInit(&job, 5, &client.Contexts[1]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[3], GraphicsAccessOverwrite);
    GraphicsTestJobDepend(&job, &slow);
    GraphicsTestJobDepend(&job, &good);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &waiting) == OS_EOK);
    assert(GraphicsCompletionRelease(service, &client.Caller, &client.Session, &slow) == OS_EOK);
    assert(GraphicsTestAdvance(&backend, service, 4) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &waiting, OS_EINPROGRESS, OS_EOK);
    assert(GraphicsTestAdvance(&backend, service, 8) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &waiting, OS_EOK, OS_EOK);
    GraphicsTestExpectBytes(service, &client, &buffers[3], 64, 0x60);

    // A dependency that fails after admission also fails the waiting job.
    // Nothing blocks the dependency, so its submit starts it. The waiting job
    // is not started at its submit, and never starts.
    starts = backend.Execution.StartCalls;
    backend.Execution.Result = OS_EDEVFAULT;
    GraphicsTestJobInit(&job, 6, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[1], GraphicsAccessWrite);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 4, &slow) == OS_EOK);
    assert(backend.Execution.StartCalls == starts + 1);
    backend.Execution.Result = OS_EOK;
    GraphicsTestJobInit(&job, 7, &client.Contexts[1]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[3], GraphicsAccessOverwrite);
    GraphicsTestJobDepend(&job, &slow);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &waiting) == OS_EOK);
    assert(backend.Execution.StartCalls == starts + 1);
    assert(GraphicsTestAdvance(&backend, service, 8) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &waiting, OS_EOK, OS_EDEVFAULT);
    assert(backend.Execution.StartCalls == starts + 1);

    // Every dependency reference was released once its fence ended.
    assert(GraphicsSessionClose(service, &client.Caller, &client.Session) == OS_EOK);
    assert(GraphicsTestFreeFences(service) == fences);
    GraphicsTestDestroy(service, &backend);
}

static void
__ListLimits(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct GraphicsTestClient client;
    struct GraphicsTestJob job;
    struct GraphicsObjectRef buffers[2];
    struct GraphicsObjectRef earlier;
    struct GraphicsObjectRef completion = { 0 };
    uint32_t i;

    assert(GraphicsTestCreate(&backend, 87, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 1, &client);
    buffers[0] = GraphicsTestCreateBuffer(service, &client, 1, 64, 0x70);
    buffers[1] = GraphicsTestCreateBuffer(service, &client, 2, 64, 0x71);
    GraphicsTestJobInit(&job, 1, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[1], GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &earlier) == OS_EOK);

    // No accesses.
    GraphicsTestJobInit(&job, 2, &client.Contexts[0]);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &completion) == OS_EINVALPARAMS);

    // One access more than MaxJobAccesses (4).
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    for (i = 0; i < 4; i++) {
        GraphicsTestJobAccess(&job, &buffers[1], GraphicsAccessWrite);
    }
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &completion) == OS_EINVALPARAMS);

    // One dependency more than MaxJobDependencies (2).
    GraphicsTestJobInit(&job, 2, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[1], GraphicsAccessWrite);
    for (i = 0; i < 3; i++) {
        GraphicsTestJobDepend(&job, &earlier);
    }
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &completion) == OS_EINVALPARAMS);

    // An unknown mode.
    GraphicsTestJobInit(&job, 2, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[1], (enum GraphicsAccessMode)7);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &completion) == OS_EINVALPARAMS);
    assert(completion.Generation == 0 && backend.Execution.PrepareCalls == 1);

    // Exactly at the limits works, with the ID none of the rejections used.
    GraphicsTestJobInit(&job, 2, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    for (i = 0; i < 3; i++) {
        GraphicsTestJobAccess(&job, &buffers[1], GraphicsAccessWrite);
    }
    GraphicsTestJobDepend(&job, &earlier);
    GraphicsTestJobDepend(&job, &earlier);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &completion) == OS_EOK);
    assert(GraphicsTestAdvance(&backend, service, 4) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &completion, OS_EOK, OS_EOK);
    GraphicsTestDestroy(service, &backend);
}

static void
__ReplayRules(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct GraphicsTestClient client;
    struct GraphicsTestJob job;
    struct GraphicsTestJob changed;
    struct GraphicsObjectRef buffers[3];
    struct GraphicsObjectRef dependencies[2];
    struct GraphicsObjectRef completion;
    struct GraphicsObjectRef retry = { 0 };
    uint32_t prepares;

    assert(GraphicsTestCreate(&backend, 88, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 1, &client);
    buffers[0] = GraphicsTestCreateBuffer(service, &client, 1, 64, 0x80);
    buffers[1] = GraphicsTestCreateBuffer(service, &client, 2, 64, 0x81);
    buffers[2] = GraphicsTestCreateBuffer(service, &client, 3, 64, 0x82);
    GraphicsTestJobInit(&job, 1, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[2], GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &dependencies[0]) == OS_EOK);
    GraphicsTestJobInit(&job, 2, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[2], GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &dependencies[1]) == OS_EOK);

    GraphicsTestJobInit(&job, 3, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[1], GraphicsAccessOverwrite);
    GraphicsTestJobDepend(&job, &dependencies[0]);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 4, &completion) == OS_EOK);
    prepares = backend.Execution.PrepareCalls;
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 4, &retry) == OS_EOK);
    assert(retry.Generation == completion.Generation && backend.Execution.PrepareCalls == prepares);

    // Each change below is a changed retry: another object, another mode,
    // another dependency, no dependency, another order, another context and
    // another key.
    changed = job;
    changed.Request.Accesses = changed.Accesses;
    changed.Request.Dependencies = changed.Dependencies;
    changed.Accesses[1].Object = buffers[2];
    assert(GraphicsTestSubmitJob(service, &client, &changed, 64, 4, &retry) == OS_EPROTOCOL);
    changed.Accesses[1] = job.Accesses[1];
    changed.Accesses[1].Mode = GraphicsAccessWrite;
    assert(GraphicsTestSubmitJob(service, &client, &changed, 64, 4, &retry) == OS_EPROTOCOL);
    changed.Accesses[1] = job.Accesses[1];
    changed.Dependencies[0] = dependencies[1];
    assert(GraphicsTestSubmitJob(service, &client, &changed, 64, 4, &retry) == OS_EPROTOCOL);
    changed.Dependencies[0] = job.Dependencies[0];
    changed.Request.DependencyCount = 0;
    assert(GraphicsTestSubmitJob(service, &client, &changed, 64, 4, &retry) == OS_EPROTOCOL);
    changed.Request.DependencyCount = 1;
    changed.Accesses[0] = job.Accesses[1];
    changed.Accesses[1] = job.Accesses[0];
    assert(GraphicsTestSubmitJob(service, &client, &changed, 64, 4, &retry) == OS_EPROTOCOL);
    changed.Accesses[0] = job.Accesses[0];
    changed.Accesses[1] = job.Accesses[1];
    changed.Request.Context = client.Contexts[1];
    assert(GraphicsTestSubmitJob(service, &client, &changed, 64, 4, &retry) == OS_EPROTOCOL);
    changed.Request.Context = job.Request.Context;
    assert(GraphicsTestSubmitJob(service, &client, &changed, 32, 4, &retry) == OS_EPROTOCOL);
    assert(GraphicsTestSubmitJob(service, &client, &changed, 64, 4, &retry) == OS_EOK);
    assert(retry.Generation == completion.Generation && backend.Execution.PrepareCalls == prepares);

    // A released completion and an older ID cannot create work again.
    assert(GraphicsCompletionRelease(service, &client.Caller, &client.Session, &completion) == OS_EOK);
    retry.Generation = 0;
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 4, &retry) == OS_ENOENT);
    assert(GraphicsTestAdvance(&backend, service, 10) == OS_EOK);
    assert(backend.Execution.LiveJobs == 0);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 4, &retry) == OS_ENOENT);
    GraphicsTestJobInit(&job, 2, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[1], GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &retry) == OS_EPROTOCOL);
    assert(GraphicsCompletionRelease(service, &client.Caller, &client.Session, &dependencies[1]) == OS_EOK);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &retry) == OS_ENOENT);
    assert(retry.Generation == 0 && backend.Execution.PrepareCalls == prepares);
    GraphicsTestDestroy(service, &backend);
}

static void
__WriteNeedsContents(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct GraphicsTestClient client;
    struct GraphicsTestJob job;
    struct GraphicsObjectRef buffer;
    struct GraphicsObjectRef broken;
    struct GraphicsObjectRef write;
    struct GraphicsObjectRef overwrite;
    uint32_t starts;

    assert(GraphicsTestCreate(&backend, 89, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 1, &client);
    buffer = GraphicsTestCreateBuffer(service, &client, 1, 64, 0x10);

    // A failed writer leaves the buffer's contents invalid.
    backend.Execution.Result = OS_EDEVFAULT;
    GraphicsTestJobInit(&job, 1, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffer, GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitFillJob(service, &client, &job, 64, 0x11, 0, &broken) == OS_EOK);
    backend.Execution.Result = OS_EOK;
    assert(GraphicsTestAdvance(&backend, service, 2) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &broken, OS_EOK, OS_EDEVFAULT);
    starts = backend.Execution.StartCalls;

    // A partial write keeps the bytes it does not touch, so it needs valid
    // contents. It fails with the writer's error and never starts.
    GraphicsTestJobInit(&job, 2, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffer, GraphicsAccessWrite);
    assert(GraphicsTestSubmitFillJob(service, &client, &job, 32, 0x12, 0, &write) == OS_EOK);
    assert(GraphicsTestAdvance(&backend, service, 2) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &write, OS_EOK, OS_EDEVFAULT);
    assert(backend.Execution.StartCalls == starts);

    // An overwrite replaces everything, so it runs and repairs the buffer.
    GraphicsTestJobInit(&job, 3, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffer, GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitFillJob(service, &client, &job, 64, 0x13, 0, &overwrite) == OS_EOK);
    assert(GraphicsTestAdvance(&backend, service, 2) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &overwrite, OS_EOK, OS_EOK);
    assert(backend.Execution.StartCalls == starts + 1);
    GraphicsTestExpectBytes(service, &client, &buffer, 64, 0x13);
    GraphicsTestDestroy(service, &backend);
}

/** Find the test backend's record for the mapping bound at an address. */
static const struct GraphicsTestMapping*
__BoundAt(
    _In_    const struct GraphicsTestBackend* backend,
    _In_    uint64_t                          address)
{
    uint32_t i;

    for (i = 0; i < GRAPHICS_TEST_MAX_MAPPINGS; i++) {
        if (backend->Gpu.Mappings[i].State == GraphicsTestMappingBound &&
            backend->Gpu.Mappings[i].Address == address) {
            return &backend->Gpu.Mappings[i];
        }
    }
    return NULL;
}

static void
__PrepareSeesAccesses(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct GraphicsTestClient client;
    struct GraphicsTestJob job;
    struct GraphicsObjectRef buffers[3];
    struct GraphicsObjectRef mappings[2];
    struct GraphicsObjectRef completion;
    struct GraphicsMappingInfo infos[2];
    const struct GraphicsResolvedAccess* prepared = backend.Execution.Prepared;
    uint32_t i;

    assert(GraphicsTestCreate(&backend, 90, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 1, &client);
    buffers[0] = GraphicsTestCreateBuffer(service, &client, 1, 64, 0x21);
    buffers[1] = GraphicsTestCreateBuffer(service, &client, 2, 128, 0x22);
    buffers[2] = GraphicsTestCreateBuffer(service, &client, 3, 256, 0x23);
    for (i = 0; i < 2; i++) {
        mappings[i] = GraphicsTestMapBuffer(service, &client, i + 1, &buffers[i + 1]);
        assert(GraphicsMappingQuery(service, &client.Caller, &client.Session,
            &mappings[i], &infos[i]) == OS_EOK);
    }

    // Buffers and mappings mixed. Prepare gets them in this order, unmerged.
    GraphicsTestJobInit(&job, 1, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &mappings[0], GraphicsAccessWrite);
    GraphicsTestJobAccess(&job, &buffers[2], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &mappings[1], GraphicsAccessRead);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &completion) == OS_EOK);
    assert(backend.Execution.PreparedCount == 4);

    // A buffer access carries no GPU address and no backend mapping state.
    assert(prepared[0].Size == 64 && prepared[0].Mode == GraphicsAccessRead);
    assert(prepared[0].GpuAddress == 0 && prepared[0].BackendMapping == NULL);
    assert(prepared[2].Size == 256 && prepared[2].Mode == GraphicsAccessRead);
    assert(prepared[2].GpuAddress == 0 && prepared[2].BackendMapping == NULL);

    // A mapping access carries the address create_mapping returned and the
    // state Bind returned, and reaches the mapped buffer's storage.
    assert(prepared[1].Size == 128 && prepared[1].Mode == GraphicsAccessWrite);
    assert(prepared[1].GpuAddress == infos[0].Address);
    assert(prepared[1].BackendMapping == __BoundAt(&backend, infos[0].Address));
    assert(prepared[3].Size == 256 && prepared[3].Mode == GraphicsAccessRead);
    assert(prepared[3].GpuAddress == infos[1].Address);
    assert(prepared[3].BackendMapping == __BoundAt(&backend, infos[1].Address));
    assert(prepared[3].Storage == prepared[2].Storage);
    assert(prepared[1].Storage == __BoundAt(&backend, infos[0].Address)->Storage);
    assert(prepared[0].Storage != prepared[1].Storage && prepared[0].Storage != prepared[2].Storage);

    assert(GraphicsTestAdvance(&backend, service, 2) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &completion, OS_EOK, OS_EOK);
    GraphicsTestDestroy(service, &backend);
}

/**
 * A job that nothing blocks reaches Start inside its submit, before any
 * progress call. A job behind an unfinished job of its own context waits,
 * also without a shared buffer, and starts in the progress call that ends
 * the earlier job. An identical retry of a started job does not start it
 * again.
 */
static void
__StartAtSubmit(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct GraphicsTestClient client;
    struct GraphicsTestJob job;
    struct GraphicsObjectRef buffers[4];
    struct GraphicsObjectRef first;
    struct GraphicsObjectRef second;
    struct GraphicsObjectRef retry;
    uint32_t prepares;

    assert(GraphicsTestCreate(&backend, 100, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 1, &client);
    buffers[0] = GraphicsTestCreateBuffer(service, &client, 1, 64, 0x91);
    buffers[1] = GraphicsTestCreateBuffer(service, &client, 2, 64, 0x92);
    buffers[2] = GraphicsTestCreateBuffer(service, &client, 3, 64, 0x93);
    buffers[3] = GraphicsTestCreateBuffer(service, &client, 4, 64, 0x94);

    // The device tick is still 0, so no progress call has run.
    GraphicsTestJobInit(&job, 1, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[1], GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 4, &first) == OS_EOK);
    assert(backend.Execution.StartCalls == 1 && backend.Execution.Tick == 0);
    GraphicsTestExpectCompletion(service, &client, &first, OS_EINPROGRESS, OS_EOK);

    // The retry answers the same completion. The job is not prepared or
    // started again.
    prepares = backend.Execution.PrepareCalls;
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 4, &retry) == OS_EOK);
    assert(GraphicsObjectRefEqual(&first, &retry));
    assert(backend.Execution.PrepareCalls == prepares && backend.Execution.StartCalls == 1);

    // The second job shares no buffer with the first. Only the order of the
    // context holds it back.
    GraphicsTestJobInit(&job, 2, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[2], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[3], GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &second) == OS_EOK);
    assert(backend.Execution.StartCalls == 1);

    // The first job started at tick 0 and runs 4 ticks. The fourth progress
    // call ends it, and then starts the second job.
    assert(GraphicsTestAdvance(&backend, service, 3) == OS_EOK);
    assert(backend.Execution.StartCalls == 1);
    GraphicsTestExpectCompletion(service, &client, &first, OS_EINPROGRESS, OS_EOK);
    assert(GraphicsTestAdvance(&backend, service, 1) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &first, OS_EOK, OS_EOK);
    assert(backend.Execution.StartCalls == 2);
    GraphicsTestExpectCompletion(service, &client, &second, OS_EINPROGRESS, OS_EOK);
    assert(GraphicsTestAdvance(&backend, service, 1) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &second, OS_EOK, OS_EOK);
    assert(backend.Execution.StartCalls == 2);
    GraphicsTestExpectBytes(service, &client, &buffers[1], 64, 0x91);
    GraphicsTestExpectBytes(service, &client, &buffers[3], 64, 0x93);
    GraphicsTestDestroy(service, &backend);
}

/**
 * Dependencies at submit. A dependency that has not ended keeps the job
 * waiting, and the job starts in the progress call that ends it. A dependency
 * that has already failed fails the job without Start. Jobs end only in
 * progress, so its completion reads in progress until the next progress call.
 */
static void
__DependenciesAtSubmit(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct GraphicsTestClient client;
    struct GraphicsTestJob job;
    struct GraphicsObjectRef buffers[4];
    struct GraphicsObjectRef slow;
    struct GraphicsObjectRef waiting;
    struct GraphicsObjectRef failed;
    struct GraphicsObjectRef dependent;
    uint32_t starts;

    assert(GraphicsTestCreate(&backend, 101, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 1, &client);
    buffers[0] = GraphicsTestCreateBuffer(service, &client, 1, 64, 0xa1);
    buffers[1] = GraphicsTestCreateBuffer(service, &client, 2, 64, 0xa2);
    buffers[2] = GraphicsTestCreateBuffer(service, &client, 3, 64, 0xa3);
    buffers[3] = GraphicsTestCreateBuffer(service, &client, 4, 64, 0xa4);

    // The waiting job is in another context and shares no buffer with the
    // slow one. Only the explicit dependency holds it back.
    GraphicsTestJobInit(&job, 1, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[1], GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 4, &slow) == OS_EOK);
    assert(backend.Execution.StartCalls == 1);
    GraphicsTestJobInit(&job, 2, &client.Contexts[1]);
    GraphicsTestJobAccess(&job, &buffers[2], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[3], GraphicsAccessOverwrite);
    GraphicsTestJobDepend(&job, &slow);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &waiting) == OS_EOK);
    assert(backend.Execution.StartCalls == 1);
    assert(GraphicsTestAdvance(&backend, service, 3) == OS_EOK);
    assert(backend.Execution.StartCalls == 1);
    assert(GraphicsTestAdvance(&backend, service, 1) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &slow, OS_EOK, OS_EOK);
    assert(backend.Execution.StartCalls == 2);
    assert(GraphicsTestAdvance(&backend, service, 1) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &waiting, OS_EOK, OS_EOK);

    // A dependency that failed before the submit.
    backend.Execution.Result = OS_EDEVFAULT;
    GraphicsTestJobInit(&job, 3, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[1], GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &failed) == OS_EOK);
    backend.Execution.Result = OS_EOK;
    assert(GraphicsTestAdvance(&backend, service, 1) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &failed, OS_EOK, OS_EDEVFAULT);
    starts = backend.Execution.StartCalls;
    GraphicsTestJobInit(&job, 4, &client.Contexts[1]);
    GraphicsTestJobAccess(&job, &buffers[2], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[3], GraphicsAccessOverwrite);
    GraphicsTestJobDepend(&job, &failed);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &dependent) == OS_EOK);
    assert(backend.Execution.StartCalls == starts);
    GraphicsTestExpectCompletion(service, &client, &dependent, OS_EINPROGRESS, OS_EOK);
    assert(GraphicsTestAdvance(&backend, service, 1) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &dependent, OS_EOK, OS_EDEVFAULT);
    assert(GraphicsTestAdvance(&backend, service, 2) == OS_EOK);
    assert(backend.Execution.StartCalls == starts);
    GraphicsTestDestroy(service, &backend);
}

int
main(void)
{
    __MultiBufferCopy();
    __DuplicateAccessesMerge();
    __MappingAliasesBuffer();
    __ReadersAndWriters();
    __WriterOrderAcrossContexts();
    __SeveralDependencies();
    __ListLimits();
    __ReplayRules();
    __WriteNeedsContents();
    __PrepareSeesAccesses();
    __StartAtSubmit();
    __DependenciesAtSubmit();
    puts("graphics jobs: multi-buffer copies, merging, ordering, dependencies, limits, replay and the start "
        "at submit passed");
    return 0;
}
