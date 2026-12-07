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
    _Out_   struct __Fixture* fixture)
{
    memset(fixture, 0, sizeof(*fixture));
    fixture->Device.Gpu = GraphicsV3dDoubleV42;
    GraphicsV3dDoubleCreate(&fixture->Device, 21, &fixture->Service, &fixture->Extension);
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

/** The submission is refused, never reaches the double and takes nothing. */
static void
__ExpectRefused(
    _InOut_ struct __Fixture*                fixture,
    _In_    const struct GraphicsV3dTestJob* job)
{
    struct GraphicsObjectRef completion = { 0 };
    uint32_t                 prepares = fixture->Device.Test.Execution.PrepareCalls;
    uint32_t                 fences = GraphicsTestFreeFences(fixture->Service);

    assert(GraphicsV3dTestSubmit(fixture->Service, fixture->Extension, &fixture->Client,
        job, &completion) == OS_EINVALPARAMS);
    assert(completion.Slot == 0 && completion.Generation == 0);
    assert(fixture->Device.Test.Execution.PrepareCalls == prepares);
    assert(fixture->Device.Test.Execution.LiveJobs == 0);
    assert(GraphicsTestFreeFences(fixture->Service) == fences);
}

/** The job is accepted, runs, and ends with success. */
static void
__ExpectAccepted(
    _InOut_ struct __Fixture*                fixture,
    _In_    const struct GraphicsV3dTestJob* job)
{
    struct GraphicsObjectRef completion;

    assert(GraphicsV3dTestSubmit(fixture->Service, fixture->Extension, &fixture->Client,
        job, &completion) == OS_EOK);
    GraphicsTestRunUntilEnded(&fixture->Device.Test, fixture->Service, &fixture->Client, &completion);
    GraphicsTestExpectCompletion(fixture->Service, &fixture->Client, &completion, OS_EOK, OS_EOK);
    assert(GraphicsCompletionRelease(fixture->Service, &fixture->Client.Caller,
        &fixture->Client.Session, &completion) == OS_EOK);
}

static void
__ExpectGpuList(
    _In_    const struct GraphicsV3dGpuList* list,
    _In_    uint64_t                         start,
    _In_    uint64_t                         end)
{
    assert(list->Start == start && list->End == end);
}

static void
__ExpectGpuRange(
    _In_    const struct GraphicsV3dGpuRange* range,
    _In_    uint64_t                          address,
    _In_    uint64_t                          length)
{
    assert(range->Address == address && range->Length == length);
}

/** Every list and range reaches the hardware at the GPU address of its mapping plus its offset. */
static void
__FullJobReachesPrepare(void)
{
    struct __Fixture                     fixture;
    struct GraphicsV3dTestJob            job;
    const struct GraphicsV3dHardwareJob* prepared = &fixture.Device.Prepared;
    uint64_t                             commands;
    uint64_t                             target;
    uint32_t                             i;

    __CreateFixture(&fixture);
    commands = __Address(&fixture, &fixture.Scene.Commands);
    target = __Address(&fixture, &fixture.Scene.Target);
    GraphicsV3dTestSceneJob(&fixture.Scene, 1, &fixture.Client.Contexts[0], &job);
    __ExpectAccepted(&fixture, &job);

    assert(fixture.Device.Test.Execution.PrepareCalls == 1 && fixture.Device.PreparedContext != NULL);
    __ExpectGpuList(&prepared->Binning, commands, commands + GRAPHICS_V3D_SCENE_LIST_BYTES);
    __ExpectGpuList(&prepared->Rendering, commands + GRAPHICS_V3D_SCENE_RENDERING,
        commands + GRAPHICS_V3D_SCENE_RENDERING + GRAPHICS_V3D_SCENE_LIST_BYTES);
    __ExpectGpuRange(&prepared->TileAllocation, __Address(&fixture, &fixture.Scene.TileAllocation),
        GRAPHICS_V3D_SCENE_BYTES);
    __ExpectGpuRange(&prepared->TileState, __Address(&fixture, &fixture.Scene.TileState),
        GRAPHICS_V3D_SCENE_BYTES);

    // The hardware also gets every access, in the client's order.
    assert(fixture.Device.Test.Execution.PreparedCount == 4);
    for (i = 0; i < 4; i++) {
        assert(fixture.Device.Test.Execution.Prepared[i].GpuAddress ==
            __Address(&fixture, &job.Accesses[i].Object));
        assert(fixture.Device.Test.Execution.Prepared[i].Mode == job.Accesses[i].Mode);
        assert(fixture.Device.Test.Execution.Prepared[i].Size == GRAPHICS_V3D_SCENE_BYTES);
    }

    // A list may end at the very end of its mapping.
    job.Submission.RequestId = 2;
    GraphicsV3dTestSetList(&job.Submission.Commands.Rendering, &fixture.Scene.Commands,
        GRAPHICS_V3D_SCENE_BYTES - 1, 1);
    __ExpectAccepted(&fixture, &job);
    __ExpectGpuList(&prepared->Rendering, commands + GRAPHICS_V3D_SCENE_BYTES - 1,
        commands + GRAPHICS_V3D_SCENE_BYTES);

    // A binning list that branched into the target mapping ends there, as
    // Mesa's lists do when they grow.
    job.Submission.RequestId = 3;
    job.Submission.Commands.Binning.End.Mapping = fixture.Scene.Target;
    job.Submission.Commands.Binning.End.Offset = 100;
    __ExpectAccepted(&fixture, &job);
    __ExpectGpuList(&prepared->Binning, commands, target + 100);
    __DestroyFixture(&fixture);
}

/** A job without a binning list has no tile memory either. */
static void
__EmptyBinningList(void)
{
    struct __Fixture                     fixture;
    struct GraphicsV3dTestJob            job;
    const struct GraphicsV3dHardwareJob* prepared = &fixture.Device.Prepared;
    uint64_t                             commands;

    __CreateFixture(&fixture);
    commands = __Address(&fixture, &fixture.Scene.Commands);
    GraphicsV3dTestSceneJob(&fixture.Scene, 1, &fixture.Client.Contexts[0], &job);
    GraphicsV3dTestNoBinning(&job);
    __ExpectAccepted(&fixture, &job);
    __ExpectGpuList(&prepared->Binning, 0, 0);
    __ExpectGpuList(&prepared->Rendering, commands + GRAPHICS_V3D_SCENE_RENDERING,
        commands + GRAPHICS_V3D_SCENE_RENDERING + GRAPHICS_V3D_SCENE_LIST_BYTES);
    __ExpectGpuRange(&prepared->TileAllocation, 0, 0);
    __ExpectGpuRange(&prepared->TileState, 0, 0);
    __DestroyFixture(&fixture);
}

/** Whether each list and range must be there, and the one form of an absent one. */
static void
__PresenceRules(void)
{
    struct __Fixture          fixture;
    struct GraphicsV3dTestJob job;
    struct GraphicsV3dRange*  tiles[2];
    uint32_t                  i;

    __CreateFixture(&fixture);
    tiles[0] = &job.Submission.Commands.TileAllocation;
    tiles[1] = &job.Submission.Commands.TileState;

    // The rendering list is always required.
    GraphicsV3dTestSceneJob(&fixture.Scene, 1, &fixture.Client.Contexts[0], &job);
    GraphicsV3dTestSetList(&job.Submission.Commands.Rendering, NULL, 0, 0);
    __ExpectRefused(&fixture, &job);

    // A list has both positions or neither.
    GraphicsV3dTestSceneJob(&fixture.Scene, 1, &fixture.Client.Contexts[0], &job);
    memset(&job.Submission.Commands.Rendering.End, 0, sizeof(struct GraphicsV3dPosition));
    __ExpectRefused(&fixture, &job);
    GraphicsV3dTestSceneJob(&fixture.Scene, 1, &fixture.Client.Contexts[0], &job);
    memset(&job.Submission.Commands.Binning.Start, 0, sizeof(struct GraphicsV3dPosition));
    __ExpectRefused(&fixture, &job);

    // A binning end left over in a job without binning and without tile
    // memory is refused too.
    GraphicsV3dTestNoBinning(&job);
    job.Submission.Commands.Binning.End.Mapping = fixture.Scene.Commands;
    job.Submission.Commands.Binning.End.Offset = 16;
    __ExpectRefused(&fixture, &job);

    for (i = 0; i < 2; i++) {
        // With a binning list, each tile range is required.
        GraphicsV3dTestSceneJob(&fixture.Scene, 1, &fixture.Client.Contexts[0], &job);
        GraphicsV3dTestSetRange(tiles[i], NULL, 0, 0);
        __ExpectRefused(&fixture, &job);

        // Without one, each tile range is refused, also one left with only a
        // mapping or only an offset in it.
        GraphicsV3dTestSceneJob(&fixture.Scene, 1, &fixture.Client.Contexts[0], &job);
        GraphicsV3dTestNoBinning(&job);
        GraphicsV3dTestSetRange(tiles[i], &fixture.Scene.TileState, 0, 64);
        __ExpectRefused(&fixture, &job);
        tiles[i]->Length = 0;
        __ExpectRefused(&fixture, &job);
        GraphicsV3dTestSetRange(tiles[i], NULL, 0, 0);
        tiles[i]->Offset = 16;
        __ExpectRefused(&fixture, &job);
    }
    __DestroyFixture(&fixture);
}

/** The end of a list names the mapping of its last command, after the start. */
static void
__ListEndRules(void)
{
    struct __Fixture          fixture;
    struct GraphicsV3dTestJob job;
    struct GraphicsV3dList*   lists[2];
    uint32_t                  i;

    __CreateFixture(&fixture);
    lists[0] = &job.Submission.Commands.Binning;
    lists[1] = &job.Submission.Commands.Rendering;
    for (i = 0; i < 2; i++) {
        // An end at offset 0 holds no command, also in another mapping.
        GraphicsV3dTestSceneJob(&fixture.Scene, i + 1, &fixture.Client.Contexts[0], &job);
        lists[i]->End.Mapping = fixture.Scene.Target;
        lists[i]->End.Offset = 0;
        __ExpectRefused(&fixture, &job);

        // In one mapping, an end at the start or before it.
        GraphicsV3dTestSetList(lists[i], &fixture.Scene.Commands, 128, 0);
        __ExpectRefused(&fixture, &job);
        lists[i]->End.Offset = 64;
        __ExpectRefused(&fixture, &job);

        // In another mapping, an end before the start's offset is fine.
        lists[i]->End.Mapping = fixture.Scene.Target;
        __ExpectAccepted(&fixture, &job);
    }
    __DestroyFixture(&fixture);
}

/** Every place the GPU is pointed at must lie inside a mapping the job names. */
static void
__MappingRules(void)
{
    struct __Fixture            fixture;
    struct GraphicsV3dTestJob   job;
    struct GraphicsV3dPosition* positions[4];
    struct GraphicsV3dRange*    tiles[2];
    struct GraphicsObjectRef    tileMappings[2];
    uint32_t                    i;

    __CreateFixture(&fixture);
    positions[0] = &job.Submission.Commands.Binning.Start;
    positions[1] = &job.Submission.Commands.Binning.End;
    positions[2] = &job.Submission.Commands.Rendering.Start;
    positions[3] = &job.Submission.Commands.Rendering.End;
    tiles[0] = &job.Submission.Commands.TileAllocation;
    tiles[1] = &job.Submission.Commands.TileState;
    tileMappings[0] = fixture.Scene.TileAllocation;
    tileMappings[1] = fixture.Scene.TileState;

    for (i = 0; i < 4; i++) {
        // A start at the end of its mapping, an end one past it, and offsets
        // that would wrap around 64 bits.
        GraphicsV3dTestSceneJob(&fixture.Scene, 1, &fixture.Client.Contexts[0], &job);
        positions[i]->Mapping = fixture.Scene.Target;
        positions[i]->Offset = (i % 2) == 0 ? GRAPHICS_V3D_SCENE_BYTES : GRAPHICS_V3D_SCENE_BYTES + 1;
        __ExpectRefused(&fixture, &job);
        positions[i]->Offset = UINT64_MAX;
        __ExpectRefused(&fixture, &job);

        // The same position in the target mapping, which is not listed.
        positions[i]->Offset = 64;
        job.Submission.AccessCount = 3;
        __ExpectRefused(&fixture, &job);
    }
    for (i = 0; i < 2; i++) {
        // A tile range past the end of its mapping, beyond it, and wrapping.
        GraphicsV3dTestSceneJob(&fixture.Scene, 1, &fixture.Client.Contexts[0], &job);
        GraphicsV3dTestSetRange(tiles[i], &tileMappings[i], GRAPHICS_V3D_SCENE_BYTES - 8, 16);
        __ExpectRefused(&fixture, &job);
        GraphicsV3dTestSetRange(tiles[i], &tileMappings[i], GRAPHICS_V3D_SCENE_BYTES, 1);
        __ExpectRefused(&fixture, &job);
        GraphicsV3dTestSetRange(tiles[i], &tileMappings[i], UINT64_MAX - 7, 16);
        __ExpectRefused(&fixture, &job);

        // A tile range in the target mapping, which is not listed.
        GraphicsV3dTestSetRange(tiles[i], &fixture.Scene.Target, 0, 64);
        job.Submission.AccessCount = 3;
        __ExpectRefused(&fixture, &job);
    }

    // Each position and range in the target mapping, which is listed, is
    // accepted, and so is an end at the very end of its mapping.
    GraphicsV3dTestSceneJob(&fixture.Scene, 1, &fixture.Client.Contexts[0], &job);
    for (i = 0; i < 4; i++) {
        positions[i]->Mapping = fixture.Scene.Target;
        positions[i]->Offset = (i % 2) == 0 ? 0 : GRAPHICS_V3D_SCENE_BYTES;
    }
    __ExpectAccepted(&fixture, &job);

    // Each access must name a mapping. A buffer reference is refused, even
    // the buffer of a listed mapping.
    GraphicsV3dTestSceneJob(&fixture.Scene, 2, &fixture.Client.Contexts[0], &job);
    job.Accesses[3].Object = fixture.Scene.Buffers[3];
    __ExpectRefused(&fixture, &job);
    __DestroyFixture(&fixture);
}

/** The access mode must allow what the GPU does with each place. */
static void
__ModeRules(void)
{
    struct __Fixture            fixture;
    struct GraphicsV3dTestJob   job;
    struct GraphicsV3dPosition* positions[4];
    uint32_t                    i;

    __CreateFixture(&fixture);
    positions[0] = &job.Submission.Commands.Binning.Start;
    positions[1] = &job.Submission.Commands.Binning.End;
    positions[2] = &job.Submission.Commands.Rendering.Start;
    positions[3] = &job.Submission.Commands.Rendering.End;

    // Command lists are read, so each position is refused in a mapping named
    // only for overwrite, and accepted in one named for reading.
    for (i = 0; i < 4; i++) {
        GraphicsV3dTestSceneJob(&fixture.Scene, i + 1, &fixture.Client.Contexts[0], &job);
        positions[i]->Mapping = fixture.Scene.Target;
        positions[i]->Offset = 64;
        job.Accesses[3].Mode = GraphicsAccessOverwrite;
        __ExpectRefused(&fixture, &job);
        job.Accesses[3].Mode = GraphicsAccessRead;
        __ExpectAccepted(&fixture, &job);
    }

    // Tile memory is written, so Read and Overwrite are refused, for each.
    for (i = 1; i <= 2; i++) {
        GraphicsV3dTestSceneJob(&fixture.Scene, 5, &fixture.Client.Contexts[0], &job);
        job.Accesses[i].Mode = GraphicsAccessRead;
        __ExpectRefused(&fixture, &job);
        job.Accesses[i].Mode = GraphicsAccessOverwrite;
        __ExpectRefused(&fixture, &job);
    }

    // Command lists in a mapping named for writing are accepted.
    GraphicsV3dTestSceneJob(&fixture.Scene, 5, &fixture.Client.Contexts[0], &job);
    job.Accesses[0].Mode = GraphicsAccessWrite;
    __ExpectAccepted(&fixture, &job);

    // One access that allows the use is enough, also when another access
    // names the same mapping with a mode that does not.
    GraphicsV3dTestSceneJob(&fixture.Scene, 6, &fixture.Client.Contexts[0], &job);
    job.Accesses[3].Object = fixture.Scene.Commands;
    job.Accesses[3].Mode = GraphicsAccessOverwrite;
    __ExpectAccepted(&fixture, &job);
    __DestroyFixture(&fixture);
}

/**
 * A mapping named twice: the access that allows the use counts, also when
 * the first one that names the mapping does not allow it. Two accesses that
 * both forbid the use are refused.
 */
static void
__MappingNamedTwice(void)
{
    struct __Fixture                     fixture;
    struct GraphicsV3dTestJob            job;
    const struct GraphicsV3dHardwareJob* prepared = &fixture.Device.Prepared;
    uint64_t                             commands;
    uint64_t                             tileAllocation;

    __CreateFixture(&fixture);
    commands = __Address(&fixture, &fixture.Scene.Commands);
    tileAllocation = __Address(&fixture, &fixture.Scene.TileAllocation);

    // The command lists: first named for overwrite, then for reading.
    GraphicsV3dTestSceneJob(&fixture.Scene, 1, &fixture.Client.Contexts[0], &job);
    job.Accesses[0].Mode = GraphicsAccessOverwrite;
    job.Accesses[3].Object = fixture.Scene.Commands;
    job.Accesses[3].Mode = GraphicsAccessRead;
    __ExpectAccepted(&fixture, &job);
    __ExpectGpuList(&prepared->Binning, commands, commands + GRAPHICS_V3D_SCENE_LIST_BYTES);
    __ExpectGpuList(&prepared->Rendering, commands + GRAPHICS_V3D_SCENE_RENDERING,
        commands + GRAPHICS_V3D_SCENE_RENDERING + GRAPHICS_V3D_SCENE_LIST_BYTES);

    // Both named for overwrite.
    job.Submission.RequestId = 2;
    job.Accesses[3].Mode = GraphicsAccessOverwrite;
    __ExpectRefused(&fixture, &job);

    // The tile allocation: first named for reading, then for writing.
    GraphicsV3dTestSceneJob(&fixture.Scene, 2, &fixture.Client.Contexts[0], &job);
    job.Accesses[1].Mode = GraphicsAccessRead;
    job.Accesses[3].Object = fixture.Scene.TileAllocation;
    job.Accesses[3].Mode = GraphicsAccessWrite;
    __ExpectAccepted(&fixture, &job);
    __ExpectGpuRange(&prepared->TileAllocation, tileAllocation, GRAPHICS_V3D_SCENE_BYTES);

    // Named for reading and for overwrite, neither of which may write.
    job.Submission.RequestId = 3;
    job.Accesses[3].Mode = GraphicsAccessOverwrite;
    __ExpectRefused(&fixture, &job);
    __DestroyFixture(&fixture);
}

/**
 * Every flag bit is refused on a job with an access list. Bit 0 makes a
 * session job, which has no access list, and no other bit is defined.
 */
static void
__FlagRules(void)
{
    struct __Fixture          fixture;
    struct GraphicsV3dTestJob job;
    uint32_t                  bit;

    __CreateFixture(&fixture);
    for (bit = 0; bit < 32; bit++) {
        GraphicsV3dTestSceneJob(&fixture.Scene, 1, &fixture.Client.Contexts[0], &job);
        job.Submission.Commands.Flags = UINT32_C(1) << bit;
        __ExpectRefused(&fixture, &job);
    }
    __DestroyFixture(&fixture);
}

/**
 * Every address and every end must fit in 32 bits. The double moves its
 * mappings so the first one starts at 0xFFFFF000 and the second one at 4 GiB.
 */
static void
__AddressRule(void)
{
    struct __Fixture          fixture;
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  buffers[2];
    struct GraphicsObjectRef  mappings[2];

    memset(&fixture, 0, sizeof(fixture));
    fixture.Device.Gpu = GraphicsV3dDoubleV71;
    fixture.Device.AddressShift = UINT64_C(0xFFFFF000) - UINT64_C(0x10000);
    GraphicsV3dDoubleCreate(&fixture.Device, 22, &fixture.Service, &fixture.Extension);
    GraphicsTestOpenClient(fixture.Service, 1, &fixture.Client);
    buffers[0] = GraphicsTestCreateBuffer(fixture.Service, &fixture.Client, 1, 4096, 0);
    buffers[1] = GraphicsTestCreateBuffer(fixture.Service, &fixture.Client, 2, 4096, 0);
    mappings[0] = GraphicsTestMapBuffer(fixture.Service, &fixture.Client, 1, &buffers[0]);
    mappings[1] = GraphicsTestMapBuffer(fixture.Service, &fixture.Client, 2, &buffers[1]);
    assert(__Address(&fixture, &mappings[0]) == UINT64_C(0xFFFFF000));
    assert(__Address(&fixture, &mappings[1]) == UINT64_C(0x100000000));

    // A rendering list and a tile range that end at 0xFFFFFFFF are accepted.
    GraphicsV3dTestJobInit(&job, 1, &fixture.Client.Contexts[0]);
    GraphicsV3dTestJobAccess(&job, &mappings[0], GraphicsAccessWrite);
    GraphicsV3dTestSetList(&job.Submission.Commands.Rendering, &mappings[0], 0, 4095);
    GraphicsV3dTestSetList(&job.Submission.Commands.Binning, &mappings[0], 0, 16);
    GraphicsV3dTestSetRange(&job.Submission.Commands.TileAllocation, &mappings[0], 2048, 2047);
    GraphicsV3dTestSetRange(&job.Submission.Commands.TileState, &mappings[0], 0, 64);
    __ExpectAccepted(&fixture, &job);
    __ExpectGpuList(&fixture.Device.Prepared.Rendering, 0xFFFFF000, 0xFFFFFFFF);
    __ExpectGpuRange(&fixture.Device.Prepared.TileAllocation, 0xFFFFF800, 2047);

    // One byte more ends at 4 GiB, which 32 bits cannot hold, for a list and
    // for a range.
    job.Submission.RequestId = 2;
    job.Submission.Commands.Rendering.End.Offset = 4096;
    __ExpectRefused(&fixture, &job);
    job.Submission.Commands.Rendering.End.Offset = 4095;
    job.Submission.Commands.TileAllocation.Length = 2048;
    __ExpectRefused(&fixture, &job);
    job.Submission.Commands.TileAllocation.Length = 2047;

    // A mapping above 4 GiB cannot hold any place, also not the end of a
    // binning list that branched there.
    GraphicsV3dTestJobAccess(&job, &mappings[1], GraphicsAccessWrite);
    job.Submission.Commands.Binning.End.Mapping = mappings[1];
    __ExpectRefused(&fixture, &job);
    GraphicsV3dTestSetList(&job.Submission.Commands.Binning, &mappings[0], 0, 16);
    GraphicsV3dTestSetRange(&job.Submission.Commands.TileState, &mappings[1], 0, 64);
    __ExpectRefused(&fixture, &job);
    GraphicsV3dTestSetRange(&job.Submission.Commands.TileState, &mappings[0], 0, 64);
    __ExpectAccepted(&fixture, &job);
    GraphicsV3dDoubleDestroy(fixture.Service, fixture.Extension, &fixture.Device);
}

int
main(void)
{
    __FullJobReachesPrepare();
    __EmptyBinningList();
    __PresenceRules();
    __ListEndRules();
    __MappingRules();
    __ModeRules();
    __MappingNamedTwice();
    __FlagRules();
    __AddressRule();
    puts("graphics v3d extension command lists: GPU addresses, presence, list ends, mapping, mode, a mapping named twice, flag and 32-bit rules passed");
    return 0;
}
