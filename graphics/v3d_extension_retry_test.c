/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "v3d_fixture.h"
#include "wait_fixture.h"
#include "../../modules/graphics/common/private.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

/**
 * One core with a client, a scene and two ended jobs to depend on. Request
 * IDs 1 and 2 are used by those jobs.
 */
struct __Fixture {
    struct GraphicsV3dDouble  Device;
    struct GraphicsService*   Service;
    struct GraphicsV3d*       Extension;
    struct GraphicsTestClient Client;
    struct GraphicsV3dScene   Scene;
    struct GraphicsObjectRef  Ended[2];
};

/** Everything a refused submission could have changed. */
struct __Counts {
    uint32_t FreeFences;
    uint32_t FreeJobEntries;
    uint32_t LiveJobs;
    uint32_t ContextJobs;
    uint32_t MappingJobs[4];
};

static void
__CreateFixture(
    _Out_   struct __Fixture* fixture)
{
    struct GraphicsV3dTestJob job;
    uint32_t                  i;

    memset(fixture, 0, sizeof(*fixture));
    fixture->Device.Gpu = GraphicsV3dDoubleV42;
    GraphicsV3dDoubleCreate(&fixture->Device, 41, &fixture->Service, &fixture->Extension);
    GraphicsTestOpenClient(fixture->Service, 1, &fixture->Client);
    GraphicsV3dTestCreateScene(fixture->Service, &fixture->Client, 1, &fixture->Scene);
    for (i = 0; i < 2; i++) {
        GraphicsV3dTestSceneJob(&fixture->Scene, i + 1, &fixture->Client.Contexts[1], &job);
        assert(GraphicsV3dTestSubmit(fixture->Service, fixture->Extension, &fixture->Client,
            &job, &fixture->Ended[i]) == OS_EOK);
    }
    assert(GraphicsTestAdvance(&fixture->Device.Test, fixture->Service, 3) == OS_EOK);
}

static uint32_t
__FreeJobEntries(
    _In_    struct __Fixture* fixture)
{
    struct GraphicsSessionSlot* session;
    uint32_t                    count = 0;
    uint32_t                    i;

    // The job table is private. A refused job must leave every entry free.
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
    const struct GraphicsObjectRef* mappings[4] = {
        &fixture->Scene.Commands, &fixture->Scene.TileAllocation,
        &fixture->Scene.TileState, &fixture->Scene.Target
    };
    uint32_t i;

    memset(counts, 0, sizeof(*counts));
    counts->FreeFences = GraphicsTestFreeFences(fixture->Service);
    counts->FreeJobEntries = __FreeJobEntries(fixture);
    counts->LiveJobs = fixture->Device.Test.Execution.LiveJobs;
    counts->ContextJobs = GraphicsTestContextJobs(fixture->Service, &fixture->Client,
        &fixture->Client.Contexts[0]);
    for (i = 0; i < 4; i++) {
        counts->MappingJobs[i] = GraphicsTestMappingJobs(fixture->Service, &fixture->Client, mappings[i]);
    }
}

/**
 * The job every case starts from: request ID 3, the scene job in context 0,
 * waiting for the first ended job before binning and the second before
 * rendering. The tile ranges cover half of their mappings, so each offset and
 * each length can change on its own.
 */
static void
__BuildJob(
    _In_    const struct __Fixture*    fixture,
    _Out_   struct GraphicsV3dTestJob* job)
{
    GraphicsV3dTestSceneJob(&fixture->Scene, 3, &fixture->Client.Contexts[0], job);
    job->Submission.Commands.TileAllocation.Length = GRAPHICS_V3D_SCENE_BYTES / 2;
    job->Submission.Commands.TileState.Length = GRAPHICS_V3D_SCENE_BYTES / 2;
    GraphicsV3dTestJobWaitBeforeBinning(job, &fixture->Ended[0]);
    GraphicsV3dTestJobWaitBeforeRendering(job, &fixture->Ended[1]);
}

/**
 * Submit, expect a refusal, and check that nothing was taken.
 * @param reachesHardware Whether the refusal comes from the hardware's
 *                        Prepare, after every check of the library passed.
 */
static void
__Expect(
    _InOut_ struct __Fixture*                fixture,
    _In_    const struct GraphicsV3dTestJob* job,
    _In_    oserr_t                          expected,
    _In_    bool                             reachesHardware)
{
    struct GraphicsObjectRef completion = { 0 };
    struct __Counts          before;
    struct __Counts          after;
    uint32_t                 prepares = fixture->Device.Test.Execution.PrepareCalls;

    __Count(fixture, &before);
    assert(GraphicsV3dTestSubmit(fixture->Service, fixture->Extension, &fixture->Client,
        job, &completion) == expected);
    assert(completion.Slot == 0 && completion.Generation == 0);
    __Count(fixture, &after);
    assert(memcmp(&after, &before, sizeof(after)) == 0);
    assert(fixture->Device.Test.Execution.PrepareCalls == prepares + (reachesHardware ? 1 : 0));
}

/** A changed field of an accepted job. Each one stays valid on its own. */
typedef void (*__ChangeFn)(
    _In_    const struct __Fixture*    fixture,
    _InOut_ struct GraphicsV3dTestJob* job);

static void
__ChangeBinningStartMapping(const struct __Fixture* fixture, struct GraphicsV3dTestJob* job)
{
    job->Submission.Commands.Binning.Start.Mapping = fixture->Scene.Target;
}

static void
__ChangeBinningStartOffset(const struct __Fixture* fixture, struct GraphicsV3dTestJob* job)
{
    (void)fixture;
    job->Submission.Commands.Binning.Start.Offset = 8;
}

static void
__ChangeBinningEndMapping(const struct __Fixture* fixture, struct GraphicsV3dTestJob* job)
{
    job->Submission.Commands.Binning.End.Mapping = fixture->Scene.Target;
}

static void
__ChangeBinningEndOffset(const struct __Fixture* fixture, struct GraphicsV3dTestJob* job)
{
    (void)fixture;
    job->Submission.Commands.Binning.End.Offset = 512;
}

static void
__ChangeRenderingStartMapping(const struct __Fixture* fixture, struct GraphicsV3dTestJob* job)
{
    job->Submission.Commands.Rendering.Start.Mapping = fixture->Scene.Target;
}

static void
__ChangeRenderingStartOffset(const struct __Fixture* fixture, struct GraphicsV3dTestJob* job)
{
    (void)fixture;
    job->Submission.Commands.Rendering.Start.Offset = 520;
}

static void
__ChangeRenderingEndMapping(const struct __Fixture* fixture, struct GraphicsV3dTestJob* job)
{
    job->Submission.Commands.Rendering.End.Mapping = fixture->Scene.Target;
}

static void
__ChangeRenderingEndOffset(const struct __Fixture* fixture, struct GraphicsV3dTestJob* job)
{
    (void)fixture;
    job->Submission.Commands.Rendering.End.Offset = 700;
}

static void
__ChangeTileAllocationMapping(const struct __Fixture* fixture, struct GraphicsV3dTestJob* job)
{
    job->Submission.Commands.TileAllocation.Mapping = fixture->Scene.Target;
}

static void
__ChangeTileAllocationOffset(const struct __Fixture* fixture, struct GraphicsV3dTestJob* job)
{
    (void)fixture;
    job->Submission.Commands.TileAllocation.Offset = 4;
}

static void
__ChangeTileAllocationLength(const struct __Fixture* fixture, struct GraphicsV3dTestJob* job)
{
    (void)fixture;
    job->Submission.Commands.TileAllocation.Length = 256;
}

static void
__ChangeTileStateMapping(const struct __Fixture* fixture, struct GraphicsV3dTestJob* job)
{
    job->Submission.Commands.TileState.Mapping = fixture->Scene.Target;
}

static void
__ChangeTileStateOffset(const struct __Fixture* fixture, struct GraphicsV3dTestJob* job)
{
    (void)fixture;
    job->Submission.Commands.TileState.Offset = 256;
}

static void
__ChangeTileStateLength(const struct __Fixture* fixture, struct GraphicsV3dTestJob* job)
{
    (void)fixture;
    job->Submission.Commands.TileState.Length = 256;
}

static void
__ChangeAccessMode(const struct __Fixture* fixture, struct GraphicsV3dTestJob* job)
{
    (void)fixture;
    job->Accesses[3].Mode = GraphicsAccessRead;
}

static void
__ChangeAccessOrder(const struct __Fixture* fixture, struct GraphicsV3dTestJob* job)
{
    struct GraphicsJobAccess first = job->Accesses[1];

    (void)fixture;
    job->Accesses[1] = job->Accesses[2];
    job->Accesses[2] = first;
}

static void
__ChangeContext(const struct __Fixture* fixture, struct GraphicsV3dTestJob* job)
{
    job->Submission.Context = fixture->Client.Contexts[1];
}

/** Both completions wait before binning. The joined list stays the same. */
static void
__MoveDependencyToBinning(const struct __Fixture* fixture, struct GraphicsV3dTestJob* job)
{
    (void)fixture;
    job->Submission.RenderingDependencyCount = 0;
    GraphicsV3dTestJobWaitBeforeBinning(job, &job->RenderingDependencies[0]);
}

/** Both completions wait before rendering. The joined list stays the same. */
static void
__MoveDependencyToRendering(const struct __Fixture* fixture, struct GraphicsV3dTestJob* job)
{
    (void)fixture;
    job->Submission.BinningDependencyCount = 0;
    job->Submission.RenderingDependencyCount = 0;
    GraphicsV3dTestJobWaitBeforeRendering(job, &job->BinningDependencies[0]);
    GraphicsV3dTestJobWaitBeforeRendering(job, &fixture->Ended[1]);
}

static void
__SwapDependencies(const struct __Fixture* fixture, struct GraphicsV3dTestJob* job)
{
    job->BinningDependencies[0] = fixture->Ended[1];
    job->RenderingDependencies[0] = fixture->Ended[0];
}

static void
__DropRenderingDependency(const struct __Fixture* fixture, struct GraphicsV3dTestJob* job)
{
    (void)fixture;
    job->Submission.RenderingDependencyCount = 0;
}

static void
__DropBinningList(const struct __Fixture* fixture, struct GraphicsV3dTestJob* job)
{
    (void)fixture;
    GraphicsV3dTestNoBinning(job);
}

static const __ChangeFn g_changes[] = {
    __ChangeBinningStartMapping, __ChangeBinningStartOffset,
    __ChangeBinningEndMapping, __ChangeBinningEndOffset,
    __ChangeRenderingStartMapping, __ChangeRenderingStartOffset,
    __ChangeRenderingEndMapping, __ChangeRenderingEndOffset,
    __ChangeTileAllocationMapping, __ChangeTileAllocationOffset, __ChangeTileAllocationLength,
    __ChangeTileStateMapping, __ChangeTileStateOffset, __ChangeTileStateLength,
    __ChangeAccessMode, __ChangeAccessOrder, __ChangeContext,
    __MoveDependencyToBinning, __MoveDependencyToRendering, __SwapDependencies,
    __DropRenderingDependency, __DropBinningList
};

/**
 * An identical retry returns the same completion without a second Prepare.
 * A retry that changes any one field returns OS_EPROTOCOL. Each changed job
 * is also accepted under a new ID, which shows the change alone is valid.
 */
static void
__RetryRules(void)
{
    struct __Fixture          fixture;
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  first;
    struct GraphicsObjectRef  retry;
    struct GraphicsObjectRef  other;
    uint32_t                  prepares;
    uint32_t                  i;

    __CreateFixture(&fixture);
    __BuildJob(&fixture, &job);
    assert(GraphicsV3dTestSubmit(fixture.Service, fixture.Extension, &fixture.Client, &job, &first) == OS_EOK);
    prepares = fixture.Device.Test.Execution.PrepareCalls;
    assert(GraphicsV3dTestSubmit(fixture.Service, fixture.Extension, &fixture.Client, &job, &retry) == OS_EOK);
    assert(GraphicsObjectRefEqual(&retry, &first));
    assert(fixture.Device.Test.Execution.PrepareCalls == prepares);

    for (i = 0; i < sizeof(g_changes) / sizeof(g_changes[0]); i++) {
        __BuildJob(&fixture, &job);
        g_changes[i](&fixture, &job);
        __Expect(&fixture, &job, OS_EPROTOCOL, false);

        // The changed job alone is valid: it is accepted under a new ID.
        job.Submission.RequestId = 4 + i;
        assert(GraphicsV3dTestSubmit(fixture.Service, fixture.Extension, &fixture.Client,
            &job, &other) == OS_EOK);
        GraphicsTestRunUntilEnded(&fixture.Device.Test, fixture.Service, &fixture.Client, &other);
        GraphicsTestExpectCompletion(fixture.Service, &fixture.Client, &other, OS_EOK, OS_EOK);
        assert(GraphicsCompletionRelease(fixture.Service, &fixture.Client.Caller,
            &fixture.Client.Session, &other) == OS_EOK);
    }

    // A retry that breaks a rule checked before admission is refused as
    // invalid, like any request that breaks it: here the session flag on a
    // job with an access list.
    __BuildJob(&fixture, &job);
    job.Submission.Commands.Flags = 1;
    __Expect(&fixture, &job, OS_EINVALPARAMS, false);
    __BuildJob(&fixture, &job);
    job.Submission.Commands.Rendering.End.Mapping = fixture.Scene.Target;
    job.Submission.Commands.Rendering.End.Offset = 0;
    __Expect(&fixture, &job, OS_EINVALPARAMS, false);

    // The first job is unchanged by all of this and still returns the same
    // completion.
    __BuildJob(&fixture, &job);
    assert(GraphicsV3dTestSubmit(fixture.Service, fixture.Extension, &fixture.Client, &job, &retry) == OS_EOK);
    assert(GraphicsObjectRefEqual(&retry, &first));
    assert(fixture.Device.Test.Execution.PrepareCalls == prepares + sizeof(g_changes) / sizeof(g_changes[0]));
    GraphicsV3dDoubleDestroy(fixture.Service, fixture.Extension, &fixture.Device);
}

/**
 * A refusal at each step of a submission gives back everything: fences, job
 * entries, backend jobs and use counts. The request ID stays free.
 */
static void
__RollbackAtEachStep(void)
{
    struct __Fixture          fixture;
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  pending;
    struct GraphicsObjectRef  released;
    struct GraphicsObjectRef  completion;
    struct GraphicsSessionRef session;
    struct GraphicsCaller     stranger = { .Principal = 9, .Endpoint = 90 };

    // A job that keeps running holds a fence that a dependency on it takes,
    // and a released completion cannot be named any more.
    __CreateFixture(&fixture);
    fixture.Device.JobTicks = 20;
    __BuildJob(&fixture, &job);
    job.Submission.Context = fixture.Client.Contexts[1];
    assert(GraphicsV3dTestSubmit(fixture.Service, fixture.Extension, &fixture.Client,
        &job, &pending) == OS_EOK);
    fixture.Device.JobTicks = 0;
    __BuildJob(&fixture, &job);
    job.Submission.RequestId = 4;
    job.Submission.Context = fixture.Client.Contexts[1];
    assert(GraphicsV3dTestSubmit(fixture.Service, fixture.Extension, &fixture.Client,
        &job, &released) == OS_EOK);
    assert(GraphicsCompletionRelease(fixture.Service, &fixture.Client.Caller,
        &fixture.Client.Session, &released) == OS_EOK);

    // Before admission: the session, and then the rules that need no lookup.
    // A caller without the session learns nothing about its command.
    __BuildJob(&fixture, &job);
    job.Submission.RequestId = 5;
    job.BinningDependencies[0] = pending;
    job.Submission.Commands.Flags = 2;
    session = fixture.Client.Session;
    session.Generation++;
    assert(GraphicsV3dSubmit(fixture.Service, fixture.Extension, &fixture.Client.Caller, &session,
        &job.Submission, &completion) == OS_ENOENT);
    assert(GraphicsV3dSubmit(fixture.Service, fixture.Extension, &stranger, &fixture.Client.Session,
        &job.Submission, &completion) == OS_EPERMISSIONS);
    __Expect(&fixture, &job, OS_EINVALPARAMS, false);
    job.Submission.Commands.Flags = 0;

    // In the core: a mapping that no longer resolves, late in the access
    // list, and a released completion after a pending one.
    job.Accesses[3].Object.Generation += 100;
    __Expect(&fixture, &job, OS_ENOENT, false);
    job.Accesses[3].Object = fixture.Scene.Target;
    job.RenderingDependencies[0] = released;
    __Expect(&fixture, &job, OS_ENOENT, false);
    job.RenderingDependencies[0] = fixture.Ended[1];

    // In Prepare, after the fences were taken: a range past its mapping, and
    // a hardware that cannot build its job.
    job.Submission.Commands.TileState.Offset = GRAPHICS_V3D_SCENE_BYTES / 2 + 8;
    __Expect(&fixture, &job, OS_EINVALPARAMS, false);
    job.Submission.Commands.TileState.Offset = 0;
    fixture.Device.Test.Execution.FailPrepare = true;
    __Expect(&fixture, &job, OS_EOOM, true);
    fixture.Device.Test.Execution.FailPrepare = false;

    // The request ID was never used. The same job is accepted with it now,
    // and runs once the pending job has ended.
    assert(GraphicsV3dTestSubmit(fixture.Service, fixture.Extension, &fixture.Client,
        &job, &completion) == OS_EOK);
    GraphicsTestRunUntilEnded(&fixture.Device.Test, fixture.Service, &fixture.Client, &completion);
    GraphicsTestExpectCompletion(fixture.Service, &fixture.Client, &pending, OS_EOK, OS_EOK);
    GraphicsTestExpectCompletion(fixture.Service, &fixture.Client, &completion, OS_EOK, OS_EOK);
    GraphicsV3dDoubleDestroy(fixture.Service, fixture.Extension, &fixture.Device);
}

int
main(void)
{
    __RetryRules();
    __RollbackAtEachStep();
    puts("graphics v3d extension retries: identical and changed retries, and rollback at each step passed");
    return 0;
}
