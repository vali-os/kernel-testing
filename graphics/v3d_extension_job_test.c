/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "v3d_fixture.h"
#include "wait_fixture.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

/** One core with a client and a scene. */
struct __Fixture {
    struct GraphicsV3dDouble  Device;
    struct GraphicsService*   Service;
    struct GraphicsV3d*       Extension;
    struct GraphicsTestClient Client;
    struct GraphicsV3dScene   Scene;
};

static void
__CreateFixture(
    _Out_   struct __Fixture* fixture,
    _In_    uint32_t          jobTicks)
{
    memset(fixture, 0, sizeof(*fixture));
    fixture->Device.Gpu = GraphicsV3dDoubleV71;
    fixture->Device.JobTicks = jobTicks;
    GraphicsV3dDoubleCreate(&fixture->Device, 31, &fixture->Service, &fixture->Extension);
    GraphicsTestOpenClient(fixture->Service, 1, &fixture->Client);
    GraphicsV3dTestCreateScene(fixture->Service, &fixture->Client, 1, &fixture->Scene);
}

static void
__DestroyFixture(
    _InOut_ struct __Fixture* fixture)
{
    GraphicsV3dDoubleDestroy(fixture->Service, fixture->Extension, &fixture->Device);
}

static struct GraphicsObjectRef
__Submit(
    _InOut_ struct __Fixture*                fixture,
    _In_    const struct GraphicsV3dTestJob* job)
{
    struct GraphicsObjectRef completion;

    assert(GraphicsV3dTestSubmit(fixture->Service, fixture->Extension, &fixture->Client,
        job, &completion) == OS_EOK);
    return completion;
}

/**
 * A job that only reads the target mapping, so jobs of this kind wait for
 * nothing but their context and their dependencies. It has no binning list.
 */
static void
__ReaderJob(
    _In_    const struct __Fixture*         fixture,
    _In_    uint64_t                        requestId,
    _In_    const struct GraphicsObjectRef* context,
    _Out_   struct GraphicsV3dTestJob*      job)
{
    GraphicsV3dTestJobInit(job, requestId, context);
    GraphicsV3dTestJobAccess(job, &fixture->Scene.Target, GraphicsAccessRead);
    GraphicsV3dTestSetList(&job->Submission.Commands.Rendering, &fixture->Scene.Target, 0, 64);
}

static void
__Advance(
    _InOut_ struct __Fixture* fixture,
    _In_    uint32_t          ticks)
{
    assert(GraphicsTestAdvance(&fixture->Device.Test, fixture->Service, ticks) == OS_EOK);
}

/**
 * Both input sync points become dependencies of the one job. It starts only
 * after the completions of both lists have ended, whichever list holds the
 * one that ends last.
 * @param laterBeforeRendering Put the completion that ends last in the
 *                             rendering list, otherwise in the binning list.
 */
static void
__WaitsForBothLists(
    _In_    bool laterBeforeRendering)
{
    struct __Fixture          fixture;
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  earlier;
    struct GraphicsObjectRef  later;
    struct GraphicsObjectRef  last;

    // Two readers in one context. The second starts once the first has ended.
    __CreateFixture(&fixture, 4);
    __ReaderJob(&fixture, 1, &fixture.Client.Contexts[0], &job);
    earlier = __Submit(&fixture, &job);
    __ReaderJob(&fixture, 2, &fixture.Client.Contexts[0], &job);
    later = __Submit(&fixture, &job);

    // The new job runs in the other context and only reads, so nothing but
    // its two lists orders it.
    fixture.Device.JobTicks = 0;
    __ReaderJob(&fixture, 3, &fixture.Client.Contexts[1], &job);
    if (laterBeforeRendering) {
        GraphicsV3dTestJobWaitBeforeBinning(&job, &earlier);
        GraphicsV3dTestJobWaitBeforeRendering(&job, &later);
    } else {
        GraphicsV3dTestJobWaitBeforeBinning(&job, &later);
        GraphicsV3dTestJobWaitBeforeRendering(&job, &earlier);
    }
    last = __Submit(&fixture, &job);

    GraphicsTestRunUntilEnded(&fixture.Device.Test, fixture.Service, &fixture.Client, &earlier);
    __Advance(&fixture, 1);
    GraphicsTestExpectCompletion(fixture.Service, &fixture.Client, &later, OS_EINPROGRESS, OS_EOK);
    GraphicsTestExpectCompletion(fixture.Service, &fixture.Client, &last, OS_EINPROGRESS, OS_EOK);
    assert(fixture.Device.Test.Execution.StartCalls == 2);

    GraphicsTestRunUntilEnded(&fixture.Device.Test, fixture.Service, &fixture.Client, &later);
    __Advance(&fixture, 1);
    GraphicsTestExpectCompletion(fixture.Service, &fixture.Client, &last, OS_EOK, OS_EOK);
    assert(fixture.Device.Test.Execution.StartCalls == 3);
    __DestroyFixture(&fixture);
}

/**
 * A failed completion in either list fails the job without Start.
 * @param beforeBinning Put the failed completion in the binning list.
 */
static void
__FailedDependency(
    _In_    bool beforeBinning)
{
    struct __Fixture          fixture;
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  failed;
    struct GraphicsObjectRef  good;
    struct GraphicsObjectRef  last;
    uint32_t                  starts;

    __CreateFixture(&fixture, 1);
    fixture.Device.Test.Execution.Result = OS_EDEVFAULT;
    __ReaderJob(&fixture, 1, &fixture.Client.Contexts[0], &job);
    failed = __Submit(&fixture, &job);
    fixture.Device.Test.Execution.Result = OS_EOK;
    __ReaderJob(&fixture, 2, &fixture.Client.Contexts[1], &job);
    good = __Submit(&fixture, &job);
    __Advance(&fixture, 3);
    GraphicsTestExpectCompletion(fixture.Service, &fixture.Client, &failed, OS_EOK, OS_EDEVFAULT);

    __ReaderJob(&fixture, 3, &fixture.Client.Contexts[1], &job);
    if (beforeBinning) {
        GraphicsV3dTestJobWaitBeforeBinning(&job, &failed);
        GraphicsV3dTestJobWaitBeforeRendering(&job, &good);
    } else {
        GraphicsV3dTestJobWaitBeforeBinning(&job, &good);
        GraphicsV3dTestJobWaitBeforeRendering(&job, &failed);
    }
    starts = fixture.Device.Test.Execution.StartCalls;
    last = __Submit(&fixture, &job);
    __Advance(&fixture, 3);
    GraphicsTestExpectCompletion(fixture.Service, &fixture.Client, &last, OS_EOK, OS_EDEVFAULT);
    assert(fixture.Device.Test.Execution.StartCalls == starts);
    __DestroyFixture(&fixture);
}

/** Jobs of one context run in order, and so do writers of one mapping. */
static void
__Ordering(void)
{
    struct __Fixture          fixture;
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  first;
    struct GraphicsObjectRef  second;

    // Two readers in one context: the second starts after the first ended.
    __CreateFixture(&fixture, 3);
    __ReaderJob(&fixture, 1, &fixture.Client.Contexts[0], &job);
    first = __Submit(&fixture, &job);
    __ReaderJob(&fixture, 2, &fixture.Client.Contexts[0], &job);
    second = __Submit(&fixture, &job);
    __Advance(&fixture, 2);
    assert(fixture.Device.Test.Execution.StartCalls == 1);
    GraphicsTestRunUntilEnded(&fixture.Device.Test, fixture.Service, &fixture.Client, &first);
    __Advance(&fixture, 1);
    assert(fixture.Device.Test.Execution.StartCalls == 2);
    GraphicsTestRunUntilEnded(&fixture.Device.Test, fixture.Service, &fixture.Client, &second);

    // Two readers in two contexts run side by side.
    __ReaderJob(&fixture, 3, &fixture.Client.Contexts[0], &job);
    first = __Submit(&fixture, &job);
    __ReaderJob(&fixture, 4, &fixture.Client.Contexts[1], &job);
    second = __Submit(&fixture, &job);
    __Advance(&fixture, 1);
    assert(fixture.Device.Test.Execution.StartCalls == 4);
    __Advance(&fixture, 4);

    // Two full jobs in two contexts write the same tile memory, so the
    // second one waits for the first.
    GraphicsV3dTestSceneJob(&fixture.Scene, 5, &fixture.Client.Contexts[0], &job);
    first = __Submit(&fixture, &job);
    GraphicsV3dTestSceneJob(&fixture.Scene, 6, &fixture.Client.Contexts[1], &job);
    second = __Submit(&fixture, &job);
    __Advance(&fixture, 2);
    assert(fixture.Device.Test.Execution.StartCalls == 5);
    GraphicsTestRunUntilEnded(&fixture.Device.Test, fixture.Service, &fixture.Client, &first);
    __Advance(&fixture, 1);
    assert(fixture.Device.Test.Execution.StartCalls == 6);
    GraphicsTestRunUntilEnded(&fixture.Device.Test, fixture.Service, &fixture.Client, &second);
    __DestroyFixture(&fixture);
}

/** Two clients with their own scenes share nothing, so their jobs run side by side. */
static void
__TwoSessions(void)
{
    struct __Fixture          fixture;
    struct GraphicsTestClient other;
    struct GraphicsV3dScene   otherScene;
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  first;
    struct GraphicsObjectRef  second;

    __CreateFixture(&fixture, 3);
    GraphicsTestOpenClient(fixture.Service, 2, &other);
    GraphicsV3dTestCreateScene(fixture.Service, &other, 1, &otherScene);
    GraphicsV3dTestSceneJob(&fixture.Scene, 1, &fixture.Client.Contexts[0], &job);
    first = __Submit(&fixture, &job);
    GraphicsV3dTestSceneJob(&otherScene, 1, &other.Contexts[0], &job);
    assert(GraphicsV3dTestSubmit(fixture.Service, fixture.Extension, &other, &job, &second) == OS_EOK);
    __Advance(&fixture, 1);
    assert(fixture.Device.Test.Execution.StartCalls == 2);
    __Advance(&fixture, 3);
    GraphicsTestExpectCompletion(fixture.Service, &fixture.Client, &first, OS_EOK, OS_EOK);
    GraphicsTestExpectCompletion(fixture.Service, &other, &second, OS_EOK, OS_EOK);

    // A completion of the other session is not a dependency this client can name.
    GraphicsV3dTestSceneJob(&fixture.Scene, 2, &fixture.Client.Contexts[0], &job);
    GraphicsV3dTestJobWaitBeforeRendering(&job, &second);
    assert(GraphicsV3dTestSubmit(fixture.Service, fixture.Extension, &fixture.Client,
        &job, &first) == OS_ENOENT);
    __DestroyFixture(&fixture);
}

/** The lists of one job are bounded by the core's limits and by the library's arrays. */
static void
__ListLimits(void)
{
    struct __Fixture          fixture;
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  completion;
    struct GraphicsObjectRef  done;
    uint32_t                  i;

    __CreateFixture(&fixture, 0);
    __ReaderJob(&fixture, 1, &fixture.Client.Contexts[0], &job);
    done = __Submit(&fixture, &job);
    __Advance(&fixture, 1);

    // Five accesses where the core allows four, and none at all.
    GraphicsV3dTestSceneJob(&fixture.Scene, 2, &fixture.Client.Contexts[0], &job);
    GraphicsV3dTestJobAccess(&job, &fixture.Scene.Target, GraphicsAccessRead);
    assert(GraphicsV3dTestSubmit(fixture.Service, fixture.Extension, &fixture.Client,
        &job, &completion) == OS_EINVALPARAMS);
    __ReaderJob(&fixture, 2, &fixture.Client.Contexts[0], &job);
    job.Submission.AccessCount = 0;
    assert(GraphicsV3dTestSubmit(fixture.Service, fixture.Extension, &fixture.Client,
        &job, &completion) == OS_EINVALPARAMS);

    // Two dependencies are allowed in all. Two in one list and one in the
    // other are one too many, in either order.
    __ReaderJob(&fixture, 2, &fixture.Client.Contexts[0], &job);
    GraphicsV3dTestJobWaitBeforeBinning(&job, &done);
    GraphicsV3dTestJobWaitBeforeBinning(&job, &done);
    GraphicsV3dTestJobWaitBeforeRendering(&job, &done);
    assert(GraphicsV3dTestSubmit(fixture.Service, fixture.Extension, &fixture.Client,
        &job, &completion) == OS_EINVALPARAMS);
    __ReaderJob(&fixture, 2, &fixture.Client.Contexts[0], &job);
    GraphicsV3dTestJobWaitBeforeBinning(&job, &done);
    GraphicsV3dTestJobWaitBeforeRendering(&job, &done);
    GraphicsV3dTestJobWaitBeforeRendering(&job, &done);
    assert(GraphicsV3dTestSubmit(fixture.Service, fixture.Extension, &fixture.Client,
        &job, &completion) == OS_EINVALPARAMS);

    // Lists longer than any service allows are refused before the core, also
    // when each list alone would fit.
    job.Submission.BinningDependencyCount = GRAPHICS_MAX_JOB_DEPENDENCIES + 1;
    job.Submission.RenderingDependencyCount = 0;
    assert(GraphicsV3dTestSubmit(fixture.Service, fixture.Extension, &fixture.Client,
        &job, &completion) == OS_EINVALPARAMS);
    job.Submission.BinningDependencyCount = 1;
    job.Submission.RenderingDependencyCount = GRAPHICS_MAX_JOB_DEPENDENCIES;
    assert(GraphicsV3dTestSubmit(fixture.Service, fixture.Extension, &fixture.Client,
        &job, &completion) == OS_EINVALPARAMS);
    job.Submission.BinningDependencyCount = UINT32_MAX;
    job.Submission.RenderingDependencyCount = 2;
    assert(GraphicsV3dTestSubmit(fixture.Service, fixture.Extension, &fixture.Client,
        &job, &completion) == OS_EINVALPARAMS);

    // A count without its array.
    __ReaderJob(&fixture, 2, &fixture.Client.Contexts[0], &job);
    GraphicsV3dTestJobWaitBeforeRendering(&job, &done);
    job.Submission.RenderingDependencies = NULL;
    assert(GraphicsV3dTestSubmit(fixture.Service, fixture.Extension, &fixture.Client,
        &job, &completion) == OS_EINVALPARAMS);
    __ReaderJob(&fixture, 2, &fixture.Client.Contexts[0], &job);
    job.Submission.Accesses = NULL;
    assert(GraphicsV3dTestSubmit(fixture.Service, fixture.Extension, &fixture.Client,
        &job, &completion) == OS_EINVALPARAMS);
    assert(fixture.Device.Test.Execution.PrepareCalls == 1);

    // Exactly the limits are accepted.
    __ReaderJob(&fixture, 2, &fixture.Client.Contexts[0], &job);
    for (i = 0; i < 3; i++) {
        GraphicsV3dTestJobAccess(&job, &fixture.Scene.Target, GraphicsAccessRead);
    }
    GraphicsV3dTestJobWaitBeforeBinning(&job, &done);
    GraphicsV3dTestJobWaitBeforeRendering(&job, &done);
    completion = __Submit(&fixture, &job);
    GraphicsTestRunUntilEnded(&fixture.Device.Test, fixture.Service, &fixture.Client, &completion);
    GraphicsTestExpectCompletion(fixture.Service, &fixture.Client, &completion, OS_EOK, OS_EOK);
    __DestroyFixture(&fixture);
}

/**
 * Releasing every buffer, mapping and the completion right after acceptance
 * keeps the job and its memory until the job has ended.
 */
static void
__ReleaseAfterAcceptance(void)
{
    struct __Fixture          fixture;
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  completion;
    struct GraphicsObjectRef  mappings[4];
    uint32_t                  i;

    __CreateFixture(&fixture, 3);
    GraphicsV3dTestSceneJob(&fixture.Scene, 1, &fixture.Client.Contexts[0], &job);
    completion = __Submit(&fixture, &job);
    mappings[0] = fixture.Scene.Commands;
    mappings[1] = fixture.Scene.TileAllocation;
    mappings[2] = fixture.Scene.TileState;
    mappings[3] = fixture.Scene.Target;
    for (i = 0; i < 4; i++) {
        assert(GraphicsMappingRelease(fixture.Service, &fixture.Client.Caller, &fixture.Client.Session,
            &mappings[i]) == OS_EOK);
        assert(GraphicsBufferRelease(fixture.Service, &fixture.Client.Caller, &fixture.Client.Session,
            &fixture.Scene.Buffers[i]) == OS_EOK);
    }
    assert(GraphicsCompletionRelease(fixture.Service, &fixture.Client.Caller, &fixture.Client.Session,
        &completion) == OS_EOK);
    assert(fixture.Device.Test.Gpu.LiveMappings == 4 && fixture.Device.Test.Memory.LiveBuffers == 4);
    assert(fixture.Device.Test.Gpu.UnbindCalls == 0);

    __Advance(&fixture, 2);
    assert(fixture.Device.Test.Execution.StartCalls == 1 && fixture.Device.Test.Gpu.LiveMappings == 4);
    __Advance(&fixture, 2);
    assert(fixture.Device.Test.Execution.CompletedJobs == 1);
    assert(fixture.Device.Test.Gpu.LiveMappings == 0 && fixture.Device.Test.Memory.LiveBuffers == 0);
    __DestroyFixture(&fixture);
}

/** A wait on the completion ends when the job ends, or when its deadline passes. */
static void
__WaitWithDeadline(void)
{
    struct __Fixture          fixture;
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  completion;
    uint32_t                  early;
    uint32_t                  late;

    __CreateFixture(&fixture, 5);
    fixture.Device.Test.Now = 1000;
    GraphicsV3dTestSceneJob(&fixture.Scene, 1, &fixture.Client.Contexts[0], &job);
    completion = __Submit(&fixture, &job);
    early = GraphicsTestWaitPending(fixture.Service, &fixture.Client, &completion, 2000);
    late = GraphicsTestWaitPending(fixture.Service, &fixture.Client, &completion, GRAPHICS_WAIT_NO_DEADLINE);

    // The first deadline passes while the job runs. The job goes on.
    __Advance(&fixture, 2);
    GraphicsTestExpectPending(fixture.Service, early);
    fixture.Device.Test.Now = 2000;
    __Advance(&fixture, 1);
    GraphicsTestExpectAnswer(fixture.Service, early, GraphicsWaitOnCompletion, GraphicsWaitReplySend,
        OS_ETIMEOUT, OS_EOK);
    GraphicsTestExpectPending(fixture.Service, late);

    __Advance(&fixture, 3);
    GraphicsTestExpectAnswer(fixture.Service, late, GraphicsWaitOnCompletion, GraphicsWaitReplySend,
        OS_EOK, OS_EOK);
    __DestroyFixture(&fixture);
}

int
main(void)
{
    __WaitsForBothLists(true);
    __WaitsForBothLists(false);
    __FailedDependency(true);
    __FailedDependency(false);
    __Ordering();
    __TwoSessions();
    __ListLimits();
    __ReleaseAfterAcceptance();
    __WaitWithDeadline();
    puts("graphics v3d extension jobs: dependencies, ordering, limits, release and waits passed");
    return 0;
}
