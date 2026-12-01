/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Buffer waits in the core: "have all accepted jobs that use this buffer
 * ended?". Jobs in several contexts, through a mapping, and accepted while the
 * wait is pending all count. The deadline rules are those of completion waits.
 */
#include "wait_fixture.h"
#include <assert.h>
#include <stdio.h>

#define TEST_SIZE 64U

static oserr_t
__BufferWait(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsObjectRef*  buffer,
    _In_    uint64_t                         deadline)
{
    uint32_t waitIndex = UINT32_MAX;
    oserr_t  status;

    status = GraphicsBufferWait(service, &client->Caller, &client->Session, buffer, deadline, &waitIndex);
    assert(status == OS_EINPROGRESS || waitIndex == UINT32_MAX);
    return status;
}

/** Submit an ordering-only job that reads a buffer or a mapping in a context. */
static struct GraphicsObjectRef
__Read(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    uint64_t                         requestId,
    _In_    uint32_t                         context,
    _In_    const struct GraphicsObjectRef*  object,
    _In_    uint32_t                         delay)
{
    struct GraphicsTestJob   job;
    struct GraphicsObjectRef completion;

    GraphicsTestJobInit(&job, requestId, &client->Contexts[context]);
    GraphicsTestJobAccess(&job, object, GraphicsAccessRead);
    assert(GraphicsTestSubmitOrderJob(service, client, &job, delay, &completion) == OS_EOK);
    return completion;
}

static void
__IdleAndBusy(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService*    service;
    struct GraphicsTestClient  client;
    struct GraphicsObjectRef   buffer;
    struct GraphicsObjectRef   writer;
    struct GraphicsObjectRef   reader;
    uint32_t                   waitIndex;

    assert(GraphicsTestCreate(&backend, 301, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 1, &client);
    buffer = GraphicsTestCreateBuffer(service, &client, 1, TEST_SIZE, 0x10);

    // An idle buffer is answered at once, whatever the deadline.
    assert(__BufferWait(service, &client, &buffer, GRAPHICS_WAIT_NO_DEADLINE) == OS_EOK);
    assert(__BufferWait(service, &client, &buffer, 0) == OS_EOK);

    // A short writer in context 0 and a long reader in context 1. The wait
    // ends only after both have ended.
    writer = GraphicsTestFill(service, &client, 1, &buffer, TEST_SIZE, 0x11, 0);
    reader = __Read(service, &client, 2, 1, &buffer, 12);
    assert(__BufferWait(service, &client, &buffer, 0) == OS_ETIMEOUT);
    waitIndex = GraphicsTestBufferWaitPending(service, &client, &buffer, GRAPHICS_WAIT_NO_DEADLINE);
    GraphicsTestRunUntilEnded(&backend, service, &client, &writer);
    GraphicsTestExpectPending(service, waitIndex);
    GraphicsTestRunUntilEnded(&backend, service, &client, &reader);
    GraphicsTestExpectAnswer(service, waitIndex, GraphicsWaitOnBuffer,
        GraphicsWaitReplySend, OS_EOK, OS_EOK);
    assert(GraphicsTestPendingUses(service, &client, &buffer) == 0);
    GraphicsTestDestroy(service, &backend);
}

static void
__LaterJobAndMappingCount(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService*    service;
    struct GraphicsTestClient  client;
    struct GraphicsObjectRef   buffer;
    struct GraphicsObjectRef   mapping;
    struct GraphicsObjectRef   first;
    struct GraphicsObjectRef   later;
    uint32_t                   waitIndex;

    assert(GraphicsTestCreate(&backend, 302, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 1, &client);
    buffer = GraphicsTestCreateBuffer(service, &client, 1, TEST_SIZE, 0x20);
    mapping = GraphicsTestMapBuffer(service, &client, 1, &buffer);

    // A job that names only the mapping uses the buffer as well.
    first = __Read(service, &client, 1, 0, &mapping, 2);
    waitIndex = GraphicsTestBufferWaitPending(service, &client, &buffer, GRAPHICS_WAIT_NO_DEADLINE);

    // A job accepted while the wait is pending counts too, so the buffer is
    // not idle when the first job ends.
    later = __Read(service, &client, 2, 1, &buffer, 10);
    GraphicsTestRunUntilEnded(&backend, service, &client, &first);
    GraphicsTestExpectPending(service, waitIndex);
    GraphicsTestRunUntilEnded(&backend, service, &client, &later);
    GraphicsTestExpectAnswer(service, waitIndex, GraphicsWaitOnBuffer,
        GraphicsWaitReplySend, OS_EOK, OS_EOK);
    GraphicsTestDestroy(service, &backend);
}

static void
__TimeoutKeepsJobs(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService*    service;
    struct GraphicsTestClient  client;
    struct GraphicsObjectRef   buffer;
    struct GraphicsObjectRef   completion;
    uint32_t                   freeFences;
    uint32_t                   waitIndex;

    assert(GraphicsTestCreate(&backend, 303, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 1, &client);
    buffer = GraphicsTestCreateBuffer(service, &client, 1, TEST_SIZE, 0x30);
    backend.Now = 1000;
    completion = GraphicsTestFill(service, &client, 1, &buffer, TEST_SIZE, 0x31, 20);
    waitIndex = GraphicsTestBufferWaitPending(service, &client, &buffer, 2000);
    assert(GraphicsTestAdvance(&backend, service, 2) == OS_EOK);
    freeFences = GraphicsTestFreeFences(service);

    // Never early: one nanosecond before the deadline the wait goes on.
    backend.Now = 1999;
    assert(GraphicsTestAdvance(&backend, service, 1) == OS_EOK);
    GraphicsTestExpectPending(service, waitIndex);
    backend.Now = 2000;
    assert(GraphicsTestAdvance(&backend, service, 1) == OS_EOK);
    GraphicsTestExpectAnswer(service, waitIndex, GraphicsWaitOnBuffer,
        GraphicsWaitReplySend, OS_ETIMEOUT, OS_EOK);

    // The job still uses the buffer and ends normally. A new wait then succeeds.
    assert(GraphicsTestPendingUses(service, &client, &buffer) == 1);
    assert(GraphicsTestFreeFences(service) == freeFences);
    waitIndex = GraphicsTestBufferWaitPending(service, &client, &buffer, GRAPHICS_WAIT_NO_DEADLINE);
    GraphicsTestRunUntilEnded(&backend, service, &client, &completion);
    GraphicsTestExpectAnswer(service, waitIndex, GraphicsWaitOnBuffer,
        GraphicsWaitReplySend, OS_EOK, OS_EOK);
    GraphicsTestExpectBytes(service, &client, &buffer, TEST_SIZE, 0x31);
    GraphicsTestDestroy(service, &backend);
}

static void
__ReferencesAndSharedTable(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService*    service;
    struct GraphicsTestClient  client;
    struct GraphicsTestClient  other;
    struct GraphicsObjectRef   buffer;
    struct GraphicsObjectRef   otherBuffer;
    struct GraphicsObjectRef   completion;
    struct GraphicsObjectRef   reference;
    uint32_t                   waits[8];
    uint32_t                   i;

    assert(GraphicsTestCreate(&backend, 304, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 1, &client);
    GraphicsTestOpenClient(service, 2, &other);
    buffer = GraphicsTestCreateBuffer(service, &client, 1, TEST_SIZE, 0x40);
    otherBuffer = GraphicsTestCreateBuffer(service, &other, 1, TEST_SIZE, 0x41);
    completion = GraphicsTestFill(service, &client, 1, &buffer, TEST_SIZE, 0x42, 20);

    // Stale, wrong-type and cross-session references find nothing.
    reference = buffer;
    reference.Generation++;
    assert(__BufferWait(service, &client, &reference, GRAPHICS_WAIT_NO_DEADLINE) == OS_ENOENT);
    assert(__BufferWait(service, &client, &completion, GRAPHICS_WAIT_NO_DEADLINE) == OS_ENOENT);
    assert(__BufferWait(service, &client, &otherBuffer, GRAPHICS_WAIT_NO_DEADLINE) == OS_ENOENT);

    // Buffer and completion waits share the session's table.
    for (i = 0; i < 4; i++) {
        waits[i] = GraphicsTestBufferWaitPending(service, &client, &buffer, GRAPHICS_WAIT_NO_DEADLINE);
    }
    for (i = 4; i < 8; i++) {
        waits[i] = GraphicsTestWaitPending(service, &client, &completion, GRAPHICS_WAIT_NO_DEADLINE);
    }
    assert(__BufferWait(service, &client, &buffer, GRAPHICS_WAIT_NO_DEADLINE) == OS_EBUSY);
    assert(GraphicsTestUsedWaits(service) == 8);

    GraphicsTestRunUntilEnded(&backend, service, &client, &completion);
    for (i = 0; i < 8; i++) {
        GraphicsTestExpectAnswer(service, waits[i], i < 4 ? GraphicsWaitOnBuffer : GraphicsWaitOnCompletion,
            GraphicsWaitReplySend, OS_EOK, OS_EOK);
    }
    GraphicsTestDestroy(service, &backend);
}

int
main(void)
{
    __IdleAndBusy();
    __LaterJobAndMappingCount();
    __TimeoutKeepsJobs();
    __ReferencesAndSharedTable();
    puts("graphics buffer waits: idle, busy, mappings, later jobs, deadlines and references passed");
    return 0;
}
