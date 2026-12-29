/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * How jobs and the service's own copies meet a client that holds CPU access
 * through its client view. The core tracks none of this. The kernel model refuses the
 * conflicting access, and the test job waits for a later progress call.
 */
#include "job_fixture.h"
#include "view_client.h"
#include <ddk/graphics/shm_storage.h>
#include <ddk/graphics/client_view.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define TEST_BUFFER_SIZE 64U

/** One client with a source and a destination buffer, each with a client view. */
struct __Fixture {
    struct GraphicsTestBackend Backend;
    struct GraphicsService*    Service;
    struct GraphicsTestClient  Client;
    struct GraphicsObjectRef   Source;
    struct GraphicsObjectRef   Destination;
    struct GraphicsTestView    SourceView;
    struct GraphicsTestView    DestinationView;
};

static void
__AttachView(
    _InOut_ struct __Fixture*               fixture,
    _In_    const struct GraphicsObjectRef* buffer,
    _Out_   struct GraphicsTestView*        view)
{
    struct GraphicsClientView info;

    assert(GraphicsBufferExportClientView(fixture->Service, &fixture->Client.Caller,
        &fixture->Client.Session, buffer, GraphicsClientViewReadWrite, &info) == OS_EOK);
    GraphicsTestViewSetup(view, (uuid_t)fixture->Client.Caller.Principal, &info.Token,
        SHM_ACCESS_READ | SHM_ACCESS_WRITE);
}

/** The source holds 0x11 and the destination 0x00, written by the service. */
static void
__CreateFixture(
    _Out_   struct __Fixture* fixture)
{
    GraphicsShmHostReset();
    memset(fixture, 0, sizeof(*fixture));
    fixture->Backend.Storage = GraphicsShmStorageOperations();
    assert(GraphicsTestCreate(&fixture->Backend, 71, &fixture->Service) == OS_EOK);
    GraphicsTestOpenClient(fixture->Service, 42, &fixture->Client);
    fixture->Source = GraphicsTestCreateBuffer(fixture->Service, &fixture->Client, 1, TEST_BUFFER_SIZE, 0x11);
    fixture->Destination = GraphicsTestCreateBuffer(fixture->Service, &fixture->Client, 2, TEST_BUFFER_SIZE, 0);
    __AttachView(fixture, &fixture->Source, &fixture->SourceView);
    __AttachView(fixture, &fixture->Destination, &fixture->DestinationView);
}

static void
__DestroyFixture(
    _InOut_ struct __Fixture* fixture)
{
    GraphicsTestViewRelease(&fixture->SourceView);
    GraphicsTestViewRelease(&fixture->DestinationView);
    GraphicsTestDestroy(fixture->Service, &fixture->Backend);
    assert(g_graphicsShmHost.LiveBuffers == 0 && g_graphicsShmHost.LiveExports == 0);
    assert(g_graphicsShmHost.LiveSessions == 0 && g_graphicsShmHost.LiveStorage == 0);
}

/**
 * Submit a copy of the whole source into the whole destination. Nothing blocks
 * it, so the submit starts it and no storage is touched yet. Every progress
 * call after that polls the job once, and each poll tries the step the job is
 * at.
 */
static struct GraphicsObjectRef
__SubmitCopy(
    _InOut_ struct __Fixture* fixture,
    _In_    uint64_t          requestId)
{
    struct GraphicsTestJob   job;
    struct GraphicsObjectRef completion;
    uint32_t                 begins = g_graphicsShmHost.BeginCalls;

    GraphicsTestJobInit(&job, requestId, &fixture->Client.Contexts[0]);
    GraphicsTestJobAccess(&job, &fixture->Source, GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &fixture->Destination, GraphicsAccessWrite);
    assert(GraphicsTestSubmitJob(fixture->Service, &fixture->Client, &job,
        TEST_BUFFER_SIZE, 0, &completion) == OS_EOK);
    assert(fixture->Backend.Execution.StartCalls == 1);
    assert(g_graphicsShmHost.BeginCalls == begins);
    return completion;
}

static void
__ExpectPending(
    _InOut_ struct __Fixture*               fixture,
    _In_    const struct GraphicsObjectRef* completion)
{
    GraphicsTestExpectCompletion(fixture->Service, &fixture->Client, completion, OS_EINPROGRESS, OS_EOK);
}

static void
__ExpectDone(
    _InOut_ struct __Fixture*               fixture,
    _In_    const struct GraphicsObjectRef* completion)
{
    GraphicsTestExpectCompletion(fixture->Service, &fixture->Client, completion, OS_EOK, OS_EOK);
}

static void
__JobWaitsForClientWriter(void)
{
    struct __Fixture         fixture;
    struct GraphicsObjectRef completion;
    uint32_t                 begins;

    __CreateFixture(&fixture);
    assert(GraphicsTestViewBegin(&fixture.SourceView, SHMCpuAccessWrite) == OS_EOK);
    memset(fixture.SourceView.Bytes, 0x22, TEST_BUFFER_SIZE);

    // The job is accepted while the client writes. It tries the source on each
    // progress call, and the kernel refuses it every time.
    completion = __SubmitCopy(&fixture, 1);
    begins = g_graphicsShmHost.BeginCalls;
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 3) == OS_EOK);
    assert(g_graphicsShmHost.BeginCalls == begins + 3);
    __ExpectPending(&fixture, &completion);
    assert(fixture.Backend.Execution.CompletedJobs == 0);

    // Nothing reached the destination yet.
    assert(GraphicsTestViewBegin(&fixture.DestinationView, SHMCpuAccessRead) == OS_EOK);
    GraphicsTestViewExpect(&fixture.DestinationView, TEST_BUFFER_SIZE, 0);
    GraphicsTestViewEnd(&fixture.DestinationView);

    // Once the client ends its access the job runs on the next progress call.
    GraphicsTestViewEnd(&fixture.SourceView);
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 1) == OS_EOK);
    __ExpectDone(&fixture, &completion);
    GraphicsTestExpectBytes(fixture.Service, &fixture.Client, &fixture.Destination, TEST_BUFFER_SIZE, 0x22);
    __DestroyFixture(&fixture);
}

static void
__ReaderDoesNotBlockReadingJob(void)
{
    struct __Fixture         fixture;
    struct GraphicsObjectRef completion;

    __CreateFixture(&fixture);
    assert(GraphicsTestViewBegin(&fixture.SourceView, SHMCpuAccessRead) == OS_EOK);
    completion = __SubmitCopy(&fixture, 1);
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 1) == OS_EOK);
    __ExpectDone(&fixture, &completion);
    GraphicsTestViewExpect(&fixture.SourceView, TEST_BUFFER_SIZE, 0x11);
    GraphicsTestViewEnd(&fixture.SourceView);
    GraphicsTestExpectBytes(fixture.Service, &fixture.Client, &fixture.Destination, TEST_BUFFER_SIZE, 0x11);
    __DestroyFixture(&fixture);
}

static void
__ReaderBlocksWritingJob(void)
{
    struct __Fixture         fixture;
    struct GraphicsObjectRef completion;
    uint32_t                 reads;

    __CreateFixture(&fixture);
    assert(GraphicsTestViewBegin(&fixture.DestinationView, SHMCpuAccessRead) == OS_EOK);
    completion = __SubmitCopy(&fixture, 1);

    // The job reads the source once, then waits to write the destination. It
    // never reads the source a second time while it waits.
    reads = g_graphicsShmHost.ReadBegins;
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 1) == OS_EOK);
    assert(g_graphicsShmHost.ReadBegins == reads + 1);
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 3) == OS_EOK);
    assert(g_graphicsShmHost.ReadBegins == reads + 1);
    __ExpectPending(&fixture, &completion);
    GraphicsTestViewExpect(&fixture.DestinationView, TEST_BUFFER_SIZE, 0);

    GraphicsTestViewEnd(&fixture.DestinationView);
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 1) == OS_EOK);
    __ExpectDone(&fixture, &completion);
    assert(g_graphicsShmHost.ReadBegins == reads + 1);
    assert(GraphicsTestViewBegin(&fixture.DestinationView, SHMCpuAccessRead) == OS_EOK);
    GraphicsTestViewExpect(&fixture.DestinationView, TEST_BUFFER_SIZE, 0x11);
    GraphicsTestViewEnd(&fixture.DestinationView);
    __DestroyFixture(&fixture);
}

static void
__ServiceCopiesBusy(void)
{
    struct __Fixture fixture;
    uint8_t          bytes[TEST_BUFFER_SIZE];
    uint32_t         fences;

    __CreateFixture(&fixture);
    fences = GraphicsTestFreeFences(fixture.Service);
    memset(bytes, 0x44, sizeof(bytes));

    // A client writer keeps out both service copies.
    assert(GraphicsTestViewBegin(&fixture.SourceView, SHMCpuAccessWrite) == OS_EOK);
    assert(GraphicsBufferRead(fixture.Service, &fixture.Client.Caller, &fixture.Client.Session,
        &fixture.Source, 0, bytes, sizeof(bytes)) == OS_EBUSY);
    assert(GraphicsBufferWrite(fixture.Service, &fixture.Client.Caller, &fixture.Client.Session,
        &fixture.Source, 0, bytes, sizeof(bytes)) == OS_EBUSY);
    GraphicsTestViewEnd(&fixture.SourceView);

    // A client reader keeps out only the service's write.
    assert(GraphicsTestViewBegin(&fixture.SourceView, SHMCpuAccessRead) == OS_EOK);
    assert(GraphicsBufferWrite(fixture.Service, &fixture.Client.Caller, &fixture.Client.Session,
        &fixture.Source, 0, bytes, sizeof(bytes)) == OS_EBUSY);
    GraphicsTestExpectBytes(fixture.Service, &fixture.Client, &fixture.Source, TEST_BUFFER_SIZE, 0x11);
    GraphicsTestViewEnd(&fixture.SourceView);

    // A refused copy leaves no CPU interval and no fence behind.
    assert(GraphicsTestPendingUses(fixture.Service, &fixture.Client, &fixture.Source) == 0);
    assert(GraphicsTestFreeFences(fixture.Service) == fences);
    assert(GraphicsBufferWrite(fixture.Service, &fixture.Client.Caller, &fixture.Client.Session,
        &fixture.Source, 0, bytes, sizeof(bytes)) == OS_EOK);
    __DestroyFixture(&fixture);
}

static void
__ClientStallsSessionClose(void)
{
    struct __Fixture         fixture;
    struct GraphicsObjectRef completion;

    __CreateFixture(&fixture);
    assert(GraphicsTestViewBegin(&fixture.SourceView, SHMCpuAccessWrite) == OS_EOK);
    memset(fixture.SourceView.Bytes, 0x22, TEST_BUFFER_SIZE);
    completion = __SubmitCopy(&fixture, 1);
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 1) == OS_EOK);
    __ExpectPending(&fixture, &completion);

    // The close revokes both tokens at once, but must wait for the job, and
    // the job waits for the client. Buffers are private to the session, so
    // the client only stalls its own work.
    assert(GraphicsSessionClose(fixture.Service, &fixture.Client.Caller, &fixture.Client.Session) == OS_EBUSY);
    assert(g_graphicsShmHost.LiveExports == 0);
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 3) == OS_EBUSY);
    assert(g_graphicsShmHost.LiveBuffers == 2);

    // The client's session still works after the revoke. Ending it lets the
    // job run, and collection finishes the close.
    GraphicsTestViewEnd(&fixture.SourceView);
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 1) == OS_EOK);
    assert(fixture.Backend.Execution.CompletedJobs == 1);
    assert(g_graphicsShmHost.LiveBuffers == 0);
    assert(GraphicsTestViewBegin(&fixture.DestinationView, SHMCpuAccessRead) == OS_EOK);
    GraphicsTestViewExpect(&fixture.DestinationView, TEST_BUFFER_SIZE, 0x22);
    GraphicsTestViewEnd(&fixture.DestinationView);
    __DestroyFixture(&fixture);
}

int
main(void)
{
    __JobWaitsForClientWriter();
    __ReaderDoesNotBlockReadingJob();
    __ReaderBlocksWritingJob();
    __ServiceCopiesBusy();
    __ClientStallsSessionClose();
    puts("graphics client view jobs: client CPU access, waiting jobs and busy copies passed");
    return 0;
}
