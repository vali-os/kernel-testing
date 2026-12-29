/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "job_fixture.h"
#include "../../librt/libddk/graphics/private.h"
#include <ddk/graphics/cpu_access.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

/**
 * One core with a pending job and an ended job to depend on. Every case builds
 * the same request with ID 4 and changes one thing so admission fails at a
 * different step.
 * Buffers: A, B and C. Mapping maps C. Pending copies A into B and is still
 * running. Ended is a completed job. Stale is a released buffer reference and
 * Released a released completion. InitialFences is the free fence count of the
 * new core.
 */
struct __Fixture {
    struct GraphicsTestBackend Backend;
    struct GraphicsService*    Service;
    struct GraphicsTestClient  Client;
    struct GraphicsObjectRef   Buffers[3];
    struct GraphicsObjectRef   Mapping;
    struct GraphicsObjectRef   Pending;
    struct GraphicsObjectRef   Ended;
    struct GraphicsObjectRef   Stale;
    struct GraphicsObjectRef   Released;
    uint32_t                   InitialFences;
};

/** Everything a failed admission could have changed. */
struct __Counts {
    uint32_t FreeFences;
    uint32_t FreeJobEntries;
    uint32_t LiveJobs;
    uint32_t BufferUses[3];
    uint32_t ContextJobs;
    uint32_t MappingJobs;
};

static uint32_t
__FreeJobEntries(
    _In_    struct __Fixture* fixture)
{
    struct GraphicsSessionSlot* session;
    uint32_t                    count = 0;
    uint32_t                    i;

    assert(GraphicsFindSession(fixture->Service, &fixture->Client.Caller,
        &fixture->Client.Session, &session) == OS_EOK);
    for (i = 0; i < fixture->Service->Info.Resources.MaxJobs; i++) {
        if (session->Resources.Jobs[i].State == GraphicsJobFree) {
            count++;
        }
    }
    return count;
}

static void
__Count(
    _In_    struct __Fixture* fixture,
    _Out_   struct __Counts*  counts)
{
    uint32_t i;

    memset(counts, 0, sizeof(*counts));
    counts->FreeFences = GraphicsTestFreeFences(fixture->Service);
    counts->FreeJobEntries = __FreeJobEntries(fixture);
    counts->LiveJobs = fixture->Backend.Execution.LiveJobs;
    for (i = 0; i < 3; i++) {
        counts->BufferUses[i] = GraphicsTestPendingUses(fixture->Service, &fixture->Client,
            &fixture->Buffers[i]);
    }
    counts->ContextJobs = GraphicsTestContextJobs(fixture->Service, &fixture->Client,
        &fixture->Client.Contexts[0]);
    counts->MappingJobs = GraphicsTestMappingJobs(fixture->Service, &fixture->Client,
        &fixture->Mapping);
}

static void
__ExpectUnchanged(
    _In_    struct __Fixture*      fixture,
    _In_    const struct __Counts* before)
{
    struct __Counts after;

    __Count(fixture, &after);
    assert(memcmp(&after, before, sizeof(after)) == 0);
}

static void
__CreateFixture(
    _Out_   struct __Fixture* fixture)
{
    struct GraphicsTestJob job;

    memset(fixture, 0, sizeof(*fixture));
    assert(GraphicsTestCreate(&fixture->Backend, 101, &fixture->Service) == OS_EOK);
    fixture->InitialFences = GraphicsTestFreeFences(fixture->Service);
    GraphicsTestOpenClient(fixture->Service, 1, &fixture->Client);
    fixture->Buffers[0] = GraphicsTestCreateBuffer(fixture->Service, &fixture->Client, 1, 64, 0xa0);
    fixture->Buffers[1] = GraphicsTestCreateBuffer(fixture->Service, &fixture->Client, 2, 64, 0xa1);
    fixture->Buffers[2] = GraphicsTestCreateBuffer(fixture->Service, &fixture->Client, 3, 64, 0xa2);
    fixture->Stale = GraphicsTestCreateBuffer(fixture->Service, &fixture->Client, 4, 64, 0xa3);
    assert(GraphicsBufferRelease(fixture->Service, &fixture->Client.Caller,
        &fixture->Client.Session, &fixture->Stale) == OS_EOK);
    fixture->Mapping = GraphicsTestMapBuffer(fixture->Service, &fixture->Client, 1, &fixture->Buffers[2]);

    GraphicsTestJobInit(&job, 1, &fixture->Client.Contexts[1]);
    GraphicsTestJobAccess(&job, &fixture->Buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &fixture->Buffers[1], GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitJob(fixture->Service, &fixture->Client, &job, 64, 0, &fixture->Ended) == OS_EOK);
    job.Request.RequestId = 2;
    assert(GraphicsTestSubmitJob(fixture->Service, &fixture->Client, &job, 64, 0, &fixture->Released) == OS_EOK);
    assert(GraphicsTestAdvance(&fixture->Backend, fixture->Service, 3) == OS_EOK);
    assert(GraphicsCompletionRelease(fixture->Service, &fixture->Client.Caller,
        &fixture->Client.Session, &fixture->Released) == OS_EOK);

    // The pending job takes ID 3 and keeps running, so a new job that writes B
    // must capture it as an earlier user.
    GraphicsTestJobInit(&job, 3, &fixture->Client.Contexts[1]);
    GraphicsTestJobAccess(&job, &fixture->Buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &fixture->Buffers[1], GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitJob(fixture->Service, &fixture->Client, &job, 64, 50, &fixture->Pending) == OS_EOK);
    assert(GraphicsTestAdvance(&fixture->Backend, fixture->Service, 1) == OS_EOK);
}

/**
 * The request every case starts from: copy A into the mapping of C while also
 * writing B, after the pending and the ended job.
 */
static void
__BuildRequest(
    _In_    const struct __Fixture* fixture,
    _Out_   struct GraphicsTestJob* job)
{
    GraphicsTestJobInit(job, 4, &fixture->Client.Contexts[0]);
    GraphicsTestJobAccess(job, &fixture->Buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(job, &fixture->Mapping, GraphicsAccessOverwrite);
    GraphicsTestJobAccess(job, &fixture->Buffers[1], GraphicsAccessWrite);
    GraphicsTestJobDepend(job, &fixture->Pending);
    GraphicsTestJobDepend(job, &fixture->Ended);
}

static void
__Expect(
    _In_    struct __Fixture*             fixture,
    _In_    const struct GraphicsTestJob* job,
    _In_    uint64_t                      length,
    _In_    oserr_t                       expected)
{
    struct GraphicsObjectRef completion = { 0 };
    struct __Counts          before;

    __Count(fixture, &before);
    assert(GraphicsTestSubmitJob(fixture->Service, &fixture->Client, job, length, 0, &completion) == expected);
    assert(completion.Slot == 0 && completion.Generation == 0);
    __ExpectUnchanged(fixture, &before);
}

static struct GraphicsBufferSlot*
__BufferSlot(
    _In_    struct __Fixture*               fixture,
    _In_    const struct GraphicsObjectRef* buffer)
{
    struct GraphicsSessionSlot* session;
    struct GraphicsBufferSlot*  slot;

    assert(GraphicsFindSession(fixture->Service, &fixture->Client.Caller,
        &fixture->Client.Session, &session) == OS_EOK);
    assert(GraphicsFindBuffer(fixture->Service, session, buffer, &slot) == OS_EOK);
    return slot;
}

static void
__RollbackAtEachStep(void)
{
    struct __Fixture         fixture;
    struct GraphicsTestJob   job;
    struct GraphicsCpuView   view;
    struct GraphicsObjectRef completion;
    struct __Counts          before;
    OSFenceReference_t       fences[64] = { 0 };
    uint32_t                 taken = 0;
    uint32_t                 i;

    __CreateFixture(&fixture);

    // A bad reference in the middle of the access list.
    __BuildRequest(&fixture, &job);
    job.Accesses[1].Object = fixture.Stale;
    __Expect(&fixture, &job, 64, OS_ENOENT);

    // A buffer with CPU access, reached late in the list through its mapping.
    __BuildRequest(&fixture, &job);
    assert(GraphicsBufferBeginCpu(fixture.Service, &fixture.Client.Caller, &fixture.Client.Session,
        &fixture.Buffers[2], 0, 64, GraphicsCpuRead, &view) == OS_EOK);
    __Expect(&fixture, &job, 64, OS_EBUSY);
    assert(GraphicsBufferEndCpu(fixture.Service, &fixture.Client.Caller, &fixture.Client.Session,
        &view.Access, OS_EOK) == OS_EOK);

    // The second dependency is released, after the first one took a reference.
    __BuildRequest(&fixture, &job);
    job.Dependencies[1] = fixture.Released;
    __Expect(&fixture, &job, 64, OS_ENOENT);

    // No fence is left for the completion, after both dependencies resolved.
    // Only this case holds private fences, so it counts before taking them.
    __BuildRequest(&fixture, &job);
    __Count(&fixture, &before);
    while (taken < 64 && OSFencePoolTryTake(&fixture.Service->Resources.Pool, &fences[taken]) == OS_EOK) {
        taken++;
    }
    completion.Generation = 0;
    assert(GraphicsTestSubmitJob(fixture.Service, &fixture.Client, &job, 64, 0, &completion) == OS_EBUSY);
    assert(completion.Generation == 0);
    for (i = 0; i < taken; i++) {
        assert(OSFencePoolRelease(&fixture.Service->Resources.Pool, &fences[i]) == OS_EOK);
    }
    __ExpectUnchanged(&fixture, &before);

    // Prepare fails, after the completion was reserved.
    fixture.Backend.Execution.FailPrepare = true;
    __Expect(&fixture, &job, 64, OS_EOOM);
    fixture.Backend.Execution.FailPrepare = false;

    // Prepare rejects a range that does not fit the destination.
    __Expect(&fixture, &job, 128, OS_EINVALPARAMS);

    // Publication fails after Prepare. A changed reservation binding makes
    // libos refuse the publish, and the prepared backend job is destroyed.
    __BufferSlot(&fixture, &fixture.Buffers[1])->Reservation.Identity.Generation++;
    __Expect(&fixture, &job, 64, OS_ENOENT);
    __BufferSlot(&fixture, &fixture.Buffers[1])->Reservation.Identity.Generation--;

    // None of the failures used request ID 4. The same request is accepted,
    // waits for the pending job, and then copies A into C.
    assert(GraphicsTestSubmitJob(fixture.Service, &fixture.Client, &job, 64, 0, &completion) == OS_EOK);
    assert(GraphicsTestContextJobs(fixture.Service, &fixture.Client, &fixture.Client.Contexts[0]) == 1);
    assert(GraphicsTestMappingJobs(fixture.Service, &fixture.Client, &fixture.Mapping) == 1);
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 10) == OS_EOK);
    GraphicsTestExpectCompletion(fixture.Service, &fixture.Client, &completion, OS_EINPROGRESS, OS_EOK);
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 50) == OS_EOK);
    GraphicsTestExpectCompletion(fixture.Service, &fixture.Client, &completion, OS_EOK, OS_EOK);
    GraphicsTestExpectBytes(fixture.Service, &fixture.Client, &fixture.Buffers[2], 64, 0xa0);

    // A reference that a failed admission took on a pending fence cannot be
    // seen while that fence is in use. Once every job ended and the session is
    // closed, all fences must be free again.
    assert(GraphicsSessionClose(fixture.Service, &fixture.Client.Caller, &fixture.Client.Session) == OS_EOK);
    assert(GraphicsTestFreeFences(fixture.Service) == fixture.InitialFences);
    GraphicsTestDestroy(fixture.Service, &fixture.Backend);
}

static void
__ClosingContext(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct GraphicsTestClient client;
    struct GraphicsTestJob job;
    struct GraphicsObjectRef buffers[2];
    struct GraphicsObjectRef pending;
    struct GraphicsObjectRef completion = { 0 };
    uint32_t fences;
    uint32_t prepares;

    assert(GraphicsTestCreate(&backend, 102, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 1, &client);
    buffers[0] = GraphicsTestCreateBuffer(service, &client, 1, 64, 0xb0);
    buffers[1] = GraphicsTestCreateBuffer(service, &client, 2, 64, 0xb1);
    GraphicsTestJobInit(&job, 1, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[1], GraphicsAccessOverwrite);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 4, &pending) == OS_EOK);

    // Releasing a context with pending work leaves it closing. A closing
    // context accepts no new job, and the rejection takes nothing.
    assert(GraphicsContextRelease(service, &client.Caller, &client.Session, &client.Contexts[0]) == OS_EBUSY);
    fences = GraphicsTestFreeFences(service);
    prepares = backend.Execution.PrepareCalls;
    GraphicsTestJobInit(&job, 2, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffers[0], GraphicsAccessRead);
    GraphicsTestJobAccess(&job, &buffers[1], GraphicsAccessWrite);
    assert(GraphicsTestSubmitJob(service, &client, &job, 64, 0, &completion) == OS_EBUSY);
    assert(completion.Generation == 0 && backend.Execution.PrepareCalls == prepares);
    assert(GraphicsTestFreeFences(service) == fences);

    assert(GraphicsTestAdvance(&backend, service, 6) == OS_EOK);
    assert(GraphicsContextRelease(service, &client.Caller, &client.Session, &client.Contexts[0]) == OS_EOK);
    GraphicsTestDestroy(service, &backend);
}

static void
__DependencyScratchEdge(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct GraphicsTestClient client;
    struct GraphicsTestJob job;
    struct GraphicsObjectRef buffers[4];
    struct GraphicsObjectRef completion;
    uint32_t i;
    uint32_t j;

    // The harness allows 8 jobs and 4 accesses per job. Seven pending jobs
    // read all four buffers. A job that writes all four then waits for 7
    // readers of each buffer: 28 entries, exactly MaxJobAccesses * (MaxJobs - 1).
    assert(GraphicsTestCreate(&backend, 103, &service) == OS_EOK);
    GraphicsTestOpenClient(service, 1, &client);
    for (i = 0; i < 4; i++) {
        buffers[i] = GraphicsTestCreateBuffer(service, &client, i + 1, 64, (uint8_t)(0xc0 + i));
    }
    for (i = 0; i < 7; i++) {
        GraphicsTestJobInit(&job, i + 1, &client.Contexts[1]);
        for (j = 0; j < 4; j++) {
            GraphicsTestJobAccess(&job, &buffers[j], GraphicsAccessRead);
        }
        assert(GraphicsTestSubmitOrderJob(service, &client, &job, 0, &completion) == OS_EOK);
    }
    GraphicsTestJobInit(&job, 8, &client.Contexts[0]);
    for (j = 0; j < 4; j++) {
        GraphicsTestJobAccess(&job, &buffers[j], GraphicsAccessWrite);
    }
    assert(GraphicsTestSubmitOrderJob(service, &client, &job, 0, &completion) == OS_EOK);
    assert(GraphicsTestAdvance(&backend, service, 12) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &completion, OS_EOK, OS_EOK);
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

/** Create and destroy a core with the given limits, and return the create status. */
static oserr_t
__TryLimits(
    _In_    const struct GraphicsResourceLimits* limits,
    _In_    bool                                 withBuffers)
{
    static const struct GraphicsContextOps contexts = {
        .Create = __CreateContext,
        .Destroy = __DestroyContext
    };
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsDeviceInfo info = {
        .DeviceId = 1,
        .DeviceGeneration = 104,
        .Backend = GraphicsBackendTest,
        .MaxSessions = 1,
        .MaxContextsPerSession = 1,
        .Resources = *limits
    };
    struct GraphicsBackend operations = { .Contexts = &contexts, .Device = &backend };
    struct GraphicsService* service = NULL;
    oserr_t status;

    if (withBuffers) {
        operations.Storage = &g_graphicsTestStorage;
        operations.Jobs = &g_graphicsTestJobs;
    }
    status = GraphicsServiceCreate(&info, &operations, GraphicsHandleHostOps(), &service);
    if (status == OS_EOK) {
        assert(GraphicsServiceDestroy(service) == OS_EOK);
    } else {
        assert(service == NULL);
    }
    return status;
}

static void
__JobLimitsAtCreation(void)
{
    struct GraphicsResourceLimits limits = {
        .MaxBuffers = 1,
        .MaxJobs = 1,
        .MaxBufferBytes = 64,
        .MaxSessionBytes = 64,
        .MaxJobAccesses = 1,
        .MaxJobDependencies = 0
    };
    struct GraphicsResourceLimits none = { 0 };

    assert(__TryLimits(&limits, true) == OS_EOK);
    limits.MaxJobAccesses = GRAPHICS_MAX_JOB_ACCESSES;
    limits.MaxJobDependencies = GRAPHICS_MAX_JOB_DEPENDENCIES;
    assert(__TryLimits(&limits, true) == OS_EOK);

    // Each job limit out of range is rejected on its own.
    limits.MaxJobAccesses = 0;
    assert(__TryLimits(&limits, true) == OS_EINVALPARAMS);
    limits.MaxJobAccesses = GRAPHICS_MAX_JOB_ACCESSES + 1;
    assert(__TryLimits(&limits, true) == OS_EINVALPARAMS);
    limits.MaxJobAccesses = GRAPHICS_MAX_JOB_ACCESSES;
    limits.MaxJobDependencies = GRAPHICS_MAX_JOB_DEPENDENCIES + 1;
    assert(__TryLimits(&limits, true) == OS_EINVALPARAMS);

    // A context-only backend must leave both job limits at zero.
    assert(__TryLimits(&none, false) == OS_EOK);
    none.MaxJobAccesses = 1;
    assert(__TryLimits(&none, false) == OS_EINVALPARAMS);
    none.MaxJobAccesses = 0;
    none.MaxJobDependencies = 1;
    assert(__TryLimits(&none, false) == OS_EINVALPARAMS);
}

int
main(void)
{
    __RollbackAtEachStep();
    __ClosingContext();
    __DependencyScratchEdge();
    __JobLimitsAtCreation();
    puts("graphics job rollback: admission failures leave nothing behind, limits are checked");
    return 0;
}
