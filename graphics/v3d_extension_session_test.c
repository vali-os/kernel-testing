/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Session jobs of the V3D extension: submit_cl with GRAPHICS_V3D_FLAG_SESSION_JOB
 * and no access list. The job uses every live mapping of the session, and the
 * library names only the mappings its lists and tile ranges point at.
 */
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
    _Out_   struct __Fixture* fixture)
{
    memset(fixture, 0, sizeof(*fixture));
    fixture->Device.Gpu = GraphicsV3dDoubleV42;
    fixture->Device.JobTicks = 3;
    GraphicsV3dDoubleCreate(&fixture->Device, 41, &fixture->Service, &fixture->Extension);
    GraphicsTestOpenClient(fixture->Service, 1, &fixture->Client);
    GraphicsV3dTestCreateScene(fixture->Service, &fixture->Client, 1, &fixture->Scene);
}

static void
__DestroyFixture(
    _InOut_ struct __Fixture* fixture)
{
    GraphicsV3dDoubleDestroy(fixture->Service, fixture->Extension, &fixture->Device);
}

static uint64_t
__Address(
    _In_    struct __Fixture*               fixture,
    _In_    const struct GraphicsObjectRef* mapping)
{
    return GraphicsV3dTestMappingAddress(fixture->Service, &fixture->Client, mapping);
}

/** The scene job of the fixture, as a session job without an access list. */
static void
__SessionJob(
    _In_    const struct __Fixture*         fixture,
    _In_    uint64_t                        requestId,
    _In_    const struct GraphicsObjectRef* context,
    _Out_   struct GraphicsV3dTestJob*      job)
{
    GraphicsV3dTestSceneJob(&fixture->Scene, requestId, context, job);
    job->Submission.Commands.Flags = GRAPHICS_V3D_FLAG_SESSION_JOB;
    job->Submission.AccessCount = 0;
}

static oserr_t
__TrySubmit(
    _InOut_ struct __Fixture*                fixture,
    _In_    const struct GraphicsV3dTestJob* job,
    _Out_   struct GraphicsObjectRef*        completionOut)
{
    return GraphicsV3dTestSubmit(fixture->Service, fixture->Extension, &fixture->Client, job, completionOut);
}

static struct GraphicsObjectRef
__Submit(
    _InOut_ struct __Fixture*                fixture,
    _In_    const struct GraphicsV3dTestJob* job)
{
    struct GraphicsObjectRef completion;

    assert(__TrySubmit(fixture, job, &completion) == OS_EOK);
    return completion;
}

static void
__RunUntilEnded(
    _InOut_ struct __Fixture*               fixture,
    _In_    const struct GraphicsObjectRef* completion)
{
    GraphicsTestRunUntilEnded(&fixture->Device.Test, fixture->Service, &fixture->Client, completion);
    GraphicsTestExpectCompletion(fixture->Service, &fixture->Client, completion, OS_EOK, OS_EOK);
}

/** The submission is refused with the status, never reaches the double and takes nothing. */
static void
__ExpectRefused(
    _InOut_ struct __Fixture*                fixture,
    _In_    const struct GraphicsV3dTestJob* job,
    _In_    oserr_t                          expected)
{
    struct GraphicsObjectRef completion = { 0 };
    uint32_t                 prepares = fixture->Device.Test.Execution.PrepareCalls;
    uint32_t                 fences = GraphicsTestFreeFences(fixture->Service);

    assert(__TrySubmit(fixture, job, &completion) == expected);
    assert(completion.Slot == 0 && completion.Generation == 0);
    assert(fixture->Device.Test.Execution.PrepareCalls == prepares);
    assert(fixture->Device.Test.Execution.LiveJobs == 0);
    assert(GraphicsTestFreeFences(fixture->Service) == fences);
}

/** The resolved named mapping at a position of what Prepare received. */
static void
__ExpectNamed(
    _InOut_ struct __Fixture*               fixture,
    _In_    uint32_t                        index,
    _In_    const struct GraphicsObjectRef* mapping)
{
    const struct GraphicsResolvedAccess* access = &fixture->Device.Test.Execution.Prepared[index];

    assert(access->GpuAddress == __Address(fixture, mapping));
    assert(access->Mode == GraphicsAccessWrite);
    assert(access->Size == GRAPHICS_V3D_SCENE_BYTES);
}

/**
 * A session job reaches the hardware with the same GPU addresses as the list
 * form. Prepare receives each named mapping once, in region order. A binning
 * list that ends in another mapping adds that mapping.
 */
static void
__SessionJobReachesPrepare(void)
{
    struct __Fixture                     fixture;
    struct GraphicsV3dTestJob            job;
    const struct GraphicsV3dHardwareJob* prepared = &fixture.Device.Prepared;
    struct GraphicsObjectRef             completion;
    uint64_t                             commands;
    uint64_t                             target;

    __CreateFixture(&fixture);
    commands = __Address(&fixture, &fixture.Scene.Commands);
    target = __Address(&fixture, &fixture.Scene.Target);
    __SessionJob(&fixture, 1, &fixture.Client.Contexts[0], &job);
    completion = __Submit(&fixture, &job);
    assert(prepared->Binning.Start == commands);
    assert(prepared->Binning.End == commands + GRAPHICS_V3D_SCENE_LIST_BYTES);
    assert(prepared->Rendering.Start == commands + GRAPHICS_V3D_SCENE_RENDERING);
    assert(prepared->TileAllocation.Address == __Address(&fixture, &fixture.Scene.TileAllocation));
    assert(prepared->TileState.Address == __Address(&fixture, &fixture.Scene.TileState));
    assert(fixture.Device.Test.Execution.PreparedCount == 3);
    __ExpectNamed(&fixture, 0, &fixture.Scene.Commands);
    __ExpectNamed(&fixture, 1, &fixture.Scene.TileAllocation);
    __ExpectNamed(&fixture, 2, &fixture.Scene.TileState);
    __RunUntilEnded(&fixture, &completion);

    __SessionJob(&fixture, 2, &fixture.Client.Contexts[0], &job);
    job.Submission.Commands.Binning.End.Mapping = fixture.Scene.Target;
    job.Submission.Commands.Binning.End.Offset = 64;
    completion = __Submit(&fixture, &job);
    assert(prepared->Binning.Start == commands && prepared->Binning.End == target + 64);
    assert(fixture.Device.Test.Execution.PreparedCount == 4);
    __ExpectNamed(&fixture, 0, &fixture.Scene.Commands);
    __ExpectNamed(&fixture, 1, &fixture.Scene.Target);
    __ExpectNamed(&fixture, 2, &fixture.Scene.TileAllocation);
    __ExpectNamed(&fixture, 3, &fixture.Scene.TileState);
    __RunUntilEnded(&fixture, &completion);
    __DestroyFixture(&fixture);
}

/**
 * The rules of the session form: no access list, no other flag, a mapping
 * reference in every region, a live mapping, and a region inside it. Each
 * refused job takes nothing and uses no request ID.
 */
static void
__SessionRules(void)
{
    struct __Fixture          fixture;
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  completion;

    __CreateFixture(&fixture);
    GraphicsV3dTestSceneJob(&fixture.Scene, 1, &fixture.Client.Contexts[0], &job);
    job.Submission.Commands.Flags = GRAPHICS_V3D_FLAG_SESSION_JOB;
    __ExpectRefused(&fixture, &job, OS_EINVALPARAMS);
    __SessionJob(&fixture, 1, &fixture.Client.Contexts[0], &job);
    job.Submission.Commands.Flags |= 2;
    __ExpectRefused(&fixture, &job, OS_EINVALPARAMS);
    __SessionJob(&fixture, 1, &fixture.Client.Contexts[0], &job);
    job.Submission.Commands.TileState.Mapping = fixture.Scene.Buffers[2];
    __ExpectRefused(&fixture, &job, OS_EINVALPARAMS);
    __SessionJob(&fixture, 1, &fixture.Client.Contexts[0], &job);
    memset(&job.Submission.Commands.Rendering.Start.Mapping, 0, sizeof(struct GraphicsObjectRef));
    job.Submission.Commands.Rendering.Start.Offset = 8;
    __ExpectRefused(&fixture, &job, OS_EINVALPARAMS);
    __SessionJob(&fixture, 1, &fixture.Client.Contexts[0], &job);
    job.Submission.Commands.TileState.Length = GRAPHICS_V3D_SCENE_BYTES + 1;
    __ExpectRefused(&fixture, &job, OS_EINVALPARAMS);

    // A region in a mapping that no longer resolves.
    assert(GraphicsMappingRelease(fixture.Service, &fixture.Client.Caller, &fixture.Client.Session,
        &fixture.Scene.Target) == OS_EOK);
    __SessionJob(&fixture, 1, &fixture.Client.Contexts[0], &job);
    job.Submission.Commands.Binning.End.Mapping = fixture.Scene.Target;
    job.Submission.Commands.Binning.End.Offset = 64;
    __ExpectRefused(&fixture, &job, OS_ENOENT);

    __SessionJob(&fixture, 1, &fixture.Client.Contexts[0], &job);
    completion = __Submit(&fixture, &job);
    __RunUntilEnded(&fixture, &completion);
    __DestroyFixture(&fixture);
}

/**
 * A session job waits for an earlier list job of another context that shares
 * no named mapping with it, and a later list job of another context waits
 * for the session job.
 */
static void
__OrderWithListJobs(void)
{
    struct __Fixture          fixture;
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  first;
    struct GraphicsObjectRef  second;

    __CreateFixture(&fixture);
    GraphicsV3dTestJobInit(&job, 1, &fixture.Client.Contexts[0]);
    GraphicsV3dTestJobAccess(&job, &fixture.Scene.Target, GraphicsAccessRead);
    GraphicsV3dTestSetList(&job.Submission.Commands.Rendering, &fixture.Scene.Target, 0, 64);
    first = __Submit(&fixture, &job);
    __SessionJob(&fixture, 2, &fixture.Client.Contexts[1], &job);
    second = __Submit(&fixture, &job);
    assert(GraphicsTestAdvance(&fixture.Device.Test, fixture.Service, 2) == OS_EOK);
    assert(fixture.Device.Test.Execution.StartCalls == 1);
    __RunUntilEnded(&fixture, &first);
    __RunUntilEnded(&fixture, &second);

    __SessionJob(&fixture, 3, &fixture.Client.Contexts[0], &job);
    first = __Submit(&fixture, &job);
    GraphicsV3dTestJobInit(&job, 4, &fixture.Client.Contexts[1]);
    GraphicsV3dTestJobAccess(&job, &fixture.Scene.Target, GraphicsAccessRead);
    GraphicsV3dTestSetList(&job.Submission.Commands.Rendering, &fixture.Scene.Target, 0, 64);
    second = __Submit(&fixture, &job);
    assert(GraphicsTestAdvance(&fixture.Device.Test, fixture.Service, 2) == OS_EOK);
    assert(fixture.Device.Test.Execution.StartCalls == 3);
    __RunUntilEnded(&fixture, &first);
    __RunUntilEnded(&fixture, &second);
    assert(fixture.Device.Test.Execution.StartCalls == 4);
    __DestroyFixture(&fixture);
}

/** A retry in the other form, with the same lists and ranges, is a changed retry. */
static void
__RetryForms(void)
{
    struct __Fixture          fixture;
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  completion;
    struct GraphicsObjectRef  retry;
    uint32_t                  prepares;

    __CreateFixture(&fixture);
    __SessionJob(&fixture, 1, &fixture.Client.Contexts[0], &job);
    completion = __Submit(&fixture, &job);
    prepares = fixture.Device.Test.Execution.PrepareCalls;
    retry = __Submit(&fixture, &job);
    assert(GraphicsObjectRefEqual(&completion, &retry));
    assert(fixture.Device.Test.Execution.PrepareCalls == prepares);
    GraphicsV3dTestSceneJob(&fixture.Scene, 1, &fixture.Client.Contexts[0], &job);
    assert(__TrySubmit(&fixture, &job, &retry) == OS_EPROTOCOL);
    __RunUntilEnded(&fixture, &completion);

    GraphicsV3dTestSceneJob(&fixture.Scene, 2, &fixture.Client.Contexts[0], &job);
    completion = __Submit(&fixture, &job);
    __SessionJob(&fixture, 2, &fixture.Client.Contexts[0], &job);
    assert(__TrySubmit(&fixture, &job, &retry) == OS_EPROTOCOL);
    __RunUntilEnded(&fixture, &completion);
    __DestroyFixture(&fixture);
}

/**
 * A mapping that the session job does not name, released right after the job
 * was accepted, stays bound until the job has ended.
 */
static void
__ReleaseAfterAcceptance(void)
{
    struct __Fixture          fixture;
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  completion;

    __CreateFixture(&fixture);
    __SessionJob(&fixture, 1, &fixture.Client.Contexts[0], &job);
    completion = __Submit(&fixture, &job);
    assert(GraphicsMappingRelease(fixture.Service, &fixture.Client.Caller, &fixture.Client.Session,
        &fixture.Scene.Target) == OS_EOK);
    assert(GraphicsBufferRelease(fixture.Service, &fixture.Client.Caller, &fixture.Client.Session,
        &fixture.Scene.Buffers[3]) == OS_EOK);
    assert(fixture.Device.Test.Gpu.UnbindCalls == 0);
    __RunUntilEnded(&fixture, &completion);
    assert(fixture.Device.Test.Gpu.UnbindCalls == 1);
    __DestroyFixture(&fixture);
}

int
main(void)
{
    __SessionJobReachesPrepare();
    __SessionRules();
    __OrderWithListJobs();
    __RetryForms();
    __ReleaseAfterAcceptance();
    puts("graphics v3d extension session jobs: Prepare, rules, order, retries and lifetime passed");
    return 0;
}
