/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Jobs of the V3D hardware library on the register model: the binning and
 * render sequences register by register on V3D 4.2 and 7.1, a job without a
 * binning list, overflow memory (one chunk, several, the pool running out),
 * an MMU fault during a job, interrupt bits that belong to no step, and the
 * queue across sessions in start order. The queue order is read from the
 * library's private queue (private.h).
 */
#include "v3d_hardware_fixture.h"
#include "../../modules/graphics/v3d/hardware/private.h"
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

// Log lines of the harness's logging stand-in (fence_test_logging.c).
extern atomic_uint g_fenceLogCalls;

// Steps the hang check needs: two looks 500 ms apart, at 10 ms a step, and
// some room for the reset.
#define TEST_HANG_STEPS 160U

/** The register values of the fixture's scene job, from its mappings. */
static struct GraphicsV3dHardwareJob
__SceneAddresses(
    _In_    struct V3dHwFixture*           fixture,
    _In_    uint32_t                       client,
    _In_    const struct GraphicsV3dScene* scene)
{
    struct GraphicsV3dHardwareJob job;
    uint32_t                      commands = V3dHwAddress(fixture, client, &scene->Commands);

    memset(&job, 0, sizeof(job));
    job.Binning.Start = commands;
    job.Binning.End = commands + GRAPHICS_V3D_SCENE_LIST_BYTES;
    job.Rendering.Start = commands + GRAPHICS_V3D_SCENE_RENDERING;
    job.Rendering.End = commands + GRAPHICS_V3D_SCENE_RENDERING + GRAPHICS_V3D_SCENE_LIST_BYTES;
    job.TileAllocation.Address = V3dHwAddress(fixture, client, &scene->TileAllocation);
    job.TileAllocation.Length = GRAPHICS_V3D_SCENE_BYTES;
    job.TileState.Address = V3dHwAddress(fixture, client, &scene->TileState);
    job.TileState.Length = GRAPHICS_V3D_SCENE_BYTES;
    return job;
}

/**
 * The typical job: the binning start, then nothing until BINNING_DONE, then
 * the render start, then nothing until RENDER_DONE. Every write is checked
 * in order. The four mappings each hold one device use while the job runs.
 */
static void
__Sequences(
    _In_    enum V3dModelGpu gpu)
{
    struct V3dHwFixture           fixture;
    struct GraphicsV3dScene       scene;
    struct GraphicsV3dTestJob     job;
    struct GraphicsV3dHardwareJob addresses;
    struct GraphicsObjectRef      completion;
    struct V3dModelWrite          expected[16];
    uint32_t                      mark;
    uint32_t                      count;

    V3dHwStart(&fixture, gpu);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 1, &scene);
    addresses = __SceneAddresses(&fixture, 0, &scene);
    GraphicsV3dTestSceneJob(&scene, 1, &fixture.Clients[0].Contexts[0], &job);
    mark = fixture.Model.WriteCount;

    // Nothing blocks the job, so the core starts it during the submit. The
    // binning start is written before the submit returns.
    assert(V3dHwSubmit(&fixture, 0, &job, &completion) == OS_EOK);
    count = V3dHwBinningWrites(&addresses, expected);
    V3dModelExpectWrites(&fixture.Model, mark, expected, count);
    assert(g_graphicsDmaHost.ActiveUses == 1 + 4);
    assert(fixture.Model.Binning.State == V3dModelThreadRunning);
    assert(fixture.Model.Binning.Start == addresses.Binning.Start);

    // Binning runs its two ticks and ends. Until then nothing is written.
    V3dHwSteps(&fixture, 2);
    V3dModelExpectWrites(&fixture.Model, mark, expected, count);
    V3dHwSteps(&fixture, 1);
    count += V3dHwRenderWrites(&addresses, &expected[count]);
    V3dModelExpectWrites(&fixture.Model, mark, expected, count);
    assert(fixture.Model.Render.State == V3dModelThreadRunning);

    assert(V3dHwWait(&fixture, 0, &completion, 8) == OS_EOK);
    V3dModelExpectWrites(&fixture.Model, mark, expected, count);
    // Every use of the job has ended before the core saw the end.
    assert(g_graphicsDmaHost.ActiveUses == 1);
    assert(g_graphicsDmaHost.EndCalls == g_graphicsDmaHost.BeginCalls - 1);
    V3dHwStop(&fixture);
}

/** A job without a binning list starts the render executor at once. */
static void
__RenderOnly(void)
{
    struct V3dHwFixture           fixture;
    struct GraphicsV3dScene       scene;
    struct GraphicsV3dTestJob     job;
    struct GraphicsV3dHardwareJob addresses;
    struct GraphicsObjectRef      completion;
    struct V3dModelWrite          expected[4];
    uint32_t                      mark;
    uint32_t                      count;

    V3dHwStart(&fixture, V3dModelV42);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 1, &scene);
    addresses = __SceneAddresses(&fixture, 0, &scene);
    GraphicsV3dTestSceneJob(&scene, 1, &fixture.Clients[0].Contexts[0], &job);
    GraphicsV3dTestNoBinning(&job);
    mark = fixture.Model.WriteCount;
    assert(V3dHwSubmit(&fixture, 0, &job, &completion) == OS_EOK);
    count = V3dHwRenderWrites(&addresses, expected);
    V3dModelExpectWrites(&fixture.Model, mark, expected, count);
    assert(fixture.Model.Binning.Starts == 0);
    assert(V3dHwWait(&fixture, 0, &completion, 8) == OS_EOK);
    V3dModelExpectWrites(&fixture.Model, mark, expected, count);
    V3dHwStop(&fixture);
}

/**
 * Overflow memory: the binner asks three times and gets three chunks, in
 * order, each as an address write and then a size write. The chunks go back
 * to the pool when the job has ended.
 */
static void
__Overflow(void)
{
    struct V3dHwFixture       fixture;
    struct GraphicsV3dScene   scene;
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  completion;
    struct V3dModelScript     script = { .BinningTicks = 2, .RenderTicks = 2, .OutOfMemory = 3 };
    struct V3dModelWrite      expected[6];
    uint32_t                  base;
    uint32_t                  mark;
    uint32_t                  i;

    V3dHwStart(&fixture, V3dModelV71);
    base = fixture.Backend->Overflow.FirstGranule * 0x20000U;
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 1, &scene);
    V3dModelAddScript(&fixture.Model, &script);
    GraphicsV3dTestSceneJob(&scene, 1, &fixture.Clients[0].Contexts[0], &job);
    assert(V3dHwSubmit(&fixture, 0, &job, &completion) == OS_EOK);
    assert(fixture.Model.Binning.State == V3dModelThreadRunning);
    mark = fixture.Model.WriteCount;

    for (i = 0; i < 3; i++) {
        expected[2 * i] = (struct V3dModelWrite) {
            V3dModelCore, MODEL_PTB_OVERFLOW_ADDRESS, base + i * GRAPHICS_V3D_OVERFLOW_CHUNK_BYTES
        };
        expected[2 * i + 1] = (struct V3dModelWrite) {
            V3dModelCore, MODEL_PTB_OVERFLOW_SIZE, GRAPHICS_V3D_OVERFLOW_CHUNK_BYTES
        };
        V3dHwSteps(&fixture, 1);
        V3dModelExpectWrites(&fixture.Model, mark, expected, 2 * (i + 1));
        // Each chunk is mapped, and belongs to the job until it ends.
        assert(V3dModelTranslate(&fixture.Model, base + i * GRAPHICS_V3D_OVERFLOW_CHUNK_BYTES) != NULL);
        assert(fixture.Backend->Overflow.FreeChunks == UINT64_MAX << (i + 1));
    }
    assert(fixture.Model.OverflowGiven == 3);
    assert(V3dHwWait(&fixture, 0, &completion, 16) == OS_EOK);
    assert(fixture.Backend->Overflow.FreeChunks == UINT64_MAX);
    V3dHwStop(&fixture);
}

/**
 * The pool running out: the binner asks once more than there are chunks.
 * Only a reset can stop a binner that waits for memory, so the reset starts
 * at once, without waiting for the hang check, and ends the job with
 * OS_EOOM. Every chunk goes back, and the next job runs.
 */
static void
__OverflowRunsOut(void)
{
    struct V3dHwFixture       fixture;
    struct GraphicsV3dScene   scene;
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  completion;
    struct V3dModelScript     script = {
        .BinningTicks = 2, .RenderTicks = 2, .OutOfMemory = GRAPHICS_V3D_OVERFLOW_CHUNKS + 1
    };
    uint32_t                  i;

    V3dHwStart(&fixture, V3dModelV42);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 1, &scene);
    V3dModelAddScript(&fixture.Model, &script);
    GraphicsV3dTestSceneJob(&scene, 1, &fixture.Clients[0].Contexts[0], &job);
    assert(V3dHwSubmit(&fixture, 0, &job, &completion) == OS_EOK);
    for (i = 0; fixture.Model.OverflowGiven < GRAPHICS_V3D_OVERFLOW_CHUNKS; i++) {
        assert(i < 2 * GRAPHICS_V3D_OVERFLOW_CHUNKS);
        V3dHwSteps(&fixture, 1);
    }
    assert(fixture.Backend->Overflow.FreeChunks == 0);
    assert(fixture.Model.PowerCycles == 0);

    // The next request finds no chunk. The step that hands it in resets.
    V3dHwSteps(&fixture, 1);
    assert(fixture.Model.OverflowGiven == GRAPHICS_V3D_OVERFLOW_CHUNKS);
    assert(fixture.Model.PowerCycles == 1);
    assert(V3dHwWait(&fixture, 0, &completion, 2) == OS_EOOM);
    assert(fixture.Model.PowerCycles == 1);
    assert(fixture.Backend->Overflow.FreeChunks == UINT64_MAX);
    assert(GraphicsV3dBackendState(fixture.Backend) == GraphicsV3dDeviceRunning);
    assert(g_graphicsDmaHost.ActiveUses == 1);

    // The failed job is the last writer of its tile memory, so the next job
    // uses a scene of its own.
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 5, &scene);
    GraphicsV3dTestSceneJob(&scene, 2, &fixture.Clients[0].Contexts[0], &job);
    assert(V3dHwSubmit(&fixture, 0, &job, &completion) == OS_EOK);
    assert(V3dHwWait(&fixture, 0, &completion, 16) == OS_EOK);
    V3dHwStop(&fixture);
}

/**
 * An MMU fault during a job: the binner writes an address that no mapping
 * holds. The library reads the fault state and writes the control register
 * back with the value it read, which clears it. The job runs to its end and
 * fails. The next job succeeds.
 */
static void
__Fault(
    _In_    enum V3dModelGpu gpu)
{
    struct V3dHwFixture       fixture;
    struct GraphicsV3dScene   scene;
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  completion;
    struct V3dModelScript     script = { .BinningTicks = 2, .RenderTicks = 2, .FaultAddress = 0x7FF00000U };
    struct V3dModelWrite      expected;
    uint32_t                  mark;
    uint32_t                  at;

    V3dHwStart(&fixture, gpu);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 1, &scene);
    V3dModelAddScript(&fixture.Model, &script);
    GraphicsV3dTestSceneJob(&scene, 1, &fixture.Clients[0].Contexts[0], &job);
    mark = fixture.Model.WriteCount;
    // The submit starts the binner, and its first access faults.
    assert(V3dHwSubmit(&fixture, 0, &job, &completion) == OS_EOK);
    assert(fixture.Model.MmuFaults == MODEL_MMU_CONTROL_PAGE_INVALID);
    assert(fixture.Model.HubStatus == MODEL_HUB_INT_MMU_PAGE_INVALID);

    V3dHwSteps(&fixture, 1);
    at = V3dModelFindWrite(&fixture.Model, mark, V3dModelHub, MODEL_MMU_CONTROL);
    expected = (struct V3dModelWrite) {
        V3dModelHub, MODEL_MMU_CONTROL, MODEL_MMU_CONTROL_SETUP | MODEL_MMU_CONTROL_PAGE_INVALID
    };
    assert(at < fixture.Model.WriteCount);
    V3dModelExpectWrites(&fixture.Model, at, &expected, 1);
    assert(fixture.Model.MmuFaults == 0);
    assert(GraphicsV3dBackendState(fixture.Backend) == GraphicsV3dDeviceRunning);

    assert(V3dHwWait(&fixture, 0, &completion, 16) == OS_EDEVFAULT);
    assert(fixture.Model.Render.Starts == 1 && fixture.Model.PowerCycles == 0);
    assert(g_graphicsDmaHost.ActiveUses == 1);
    // The failed job is the last writer of its tile memory, so the next job
    // uses a scene of its own.
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 5, &scene);
    GraphicsV3dTestSceneJob(&scene, 2, &fixture.Clients[0].Contexts[0], &job);
    assert(V3dHwSubmit(&fixture, 0, &job, &completion) == OS_EOK);
    assert(V3dHwWait(&fixture, 0, &completion, 16) == OS_EOK);
    V3dHwStop(&fixture);
}

/**
 * Bits that belong to no step are dropped: RENDER_DONE while the job bins,
 * bits the library never unmasked, and core bits that come while no job
 * runs.
 */
static void
__StrayBits(void)
{
    struct V3dHwFixture       fixture;
    struct GraphicsV3dScene   scene;
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  completion;
    struct V3dModelScript     script = { .BinningTicks = 6, .RenderTicks = 2 };
    uint32_t                  mark;

    V3dHwStart(&fixture, V3dModelV42);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 1, &scene);
    mark = fixture.Model.WriteCount;
    GraphicsV3dBackendInterrupt(fixture.Backend, MODEL_CORE_INTERRUPTS, 0, fixture.Now);
    assert(fixture.Model.WriteCount == mark);

    V3dModelAddScript(&fixture.Model, &script);
    GraphicsV3dTestSceneJob(&scene, 1, &fixture.Clients[0].Contexts[0], &job);
    assert(V3dHwSubmit(&fixture, 0, &job, &completion) == OS_EOK);
    mark = fixture.Model.WriteCount;
    GraphicsV3dBackendInterrupt(fixture.Backend, MODEL_CORE_INT_RENDER_DONE | (1U << 3) | (1U << 7),
        MODEL_HUB_INTERRUPTS << 4, fixture.Now);
    assert(fixture.Model.WriteCount == mark);
    assert(fixture.Backend->QueueHead->Step == GraphicsV3dJobBinning);
    assert(V3dHwWait(&fixture, 0, &completion, 16) == OS_EOK);
    V3dHwStop(&fixture);
}

/**
 * Four jobs of two sessions that do not wait for each other. The core starts
 * each one during its submit, and the GPU runs them one at a time in exactly
 * that order: each binning starts after the render of the job before it.
 */
static void
__QueueOrder(void)
{
    struct V3dHwFixture           fixture;
    struct GraphicsV3dScene       scenes[4];
    struct GraphicsV3dTestJob     job;
    struct GraphicsObjectRef      completions[4];
    uint32_t                      order[4];
    const struct GraphicsV3dJob*  queued;
    uint32_t                      position;
    uint32_t                      i;

    V3dHwStart(&fixture, V3dModelV42);
    for (i = 0; i < 4; i++) {
        uint32_t client = i % 2;

        GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[client], 1 + (i / 2) * 4, &scenes[i]);
        GraphicsV3dTestSceneJob(&scenes[i], 1 + i / 2, &fixture.Clients[client].Contexts[i / 2], &job);
        assert(V3dHwSubmit(&fixture, client, &job, &completions[i]) == OS_EOK);
        assert(V3dHwQueued(&fixture) == i + 1);
    }
    assert(V3dHwQueued(&fixture) == 4 && V3dHwLiveJobs(&fixture) == 4);
    for (queued = fixture.Backend->QueueHead, i = 0; queued != NULL; queued = queued->Next, i++) {
        order[i] = queued->Addresses.Binning.Start;
    }
    // Both sessions have jobs in the queue.
    assert(order[0] != order[1]);

    for (i = 0; i < 4; i++) {
        assert(V3dHwWait(&fixture, i % 2, &completions[i], 64) == OS_EOK);
    }
    position = 0;
    for (i = 0; i < 4; i++) {
        uint32_t binning = V3dModelFindWrite(&fixture.Model, position, V3dModelCore, MODEL_CLE_BINNING_START);
        uint32_t render = V3dModelFindWrite(&fixture.Model, binning, V3dModelCore, MODEL_CLE_RENDER_END);

        assert(binning < fixture.Model.WriteCount && fixture.Model.Writes[binning].Value == order[i]);
        assert(render < fixture.Model.WriteCount);
        assert(fixture.Model.Writes[render].Value == order[i] + GRAPHICS_V3D_SCENE_RENDERING +
            GRAPHICS_V3D_SCENE_LIST_BYTES);
        position = render + 1;
    }
    assert(V3dModelFindWrite(&fixture.Model, position, V3dModelCore, MODEL_CLE_BINNING_START) ==
        fixture.Model.WriteCount);
    assert(fixture.Model.Binning.Starts == 4 && fixture.Model.Render.Starts == 4);
    V3dHwStop(&fixture);
}

/**
 * Every job slot of both sessions at once: the record pool has room for
 * each, and the jobs run one after the other.
 */
static void
__FullPool(void)
{
    struct V3dHwFixture       fixture;
    struct GraphicsV3dScene   scenes[2];
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  completions[2][V3D_HW_MAX_JOBS];
    uint32_t                  client;
    uint32_t                  i;

    V3dHwStart(&fixture, V3dModelV42);
    for (client = 0; client < 2; client++) {
        GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[client], 1, &scenes[client]);
        for (i = 0; i < V3D_HW_MAX_JOBS; i++) {
            GraphicsV3dTestSceneJob(&scenes[client], 1 + i, &fixture.Clients[client].Contexts[i % 2], &job);
            assert(V3dHwSubmit(&fixture, client, &job, &completions[client][i]) == OS_EOK);
        }
    }
    assert(V3dHwLiveJobs(&fixture) == 2 * V3D_HW_MAX_JOBS);
    for (client = 0; client < 2; client++) {
        for (i = 0; i < V3D_HW_MAX_JOBS; i++) {
            assert(V3dHwWait(&fixture, client, &completions[client][i], 64) == OS_EOK);
            assert(GraphicsCompletionRelease(fixture.Service, &fixture.Clients[client].Caller,
                &fixture.Clients[client].Session, &completions[client][i]) == OS_EOK);
        }
    }
    // The records went back to the pool: a second round fits as well.
    assert(GraphicsServiceProgress(fixture.Service, fixture.Now) == OS_EOK);
    assert(V3dHwLiveJobs(&fixture) == 0);
    for (client = 0; client < 2; client++) {
        for (i = 0; i < V3D_HW_MAX_JOBS; i++) {
            GraphicsV3dTestSceneJob(&scenes[client], 1 + V3D_HW_MAX_JOBS + i,
                &fixture.Clients[client].Contexts[i % 2], &job);
            assert(V3dHwSubmit(&fixture, client, &job, &completions[client][i]) == OS_EOK);
        }
    }
    for (client = 0; client < 2; client++) {
        for (i = 0; i < V3D_HW_MAX_JOBS; i++) {
            assert(V3dHwWait(&fixture, client, &completions[client][i], 64) == OS_EOK);
        }
    }
    assert(fixture.Model.Binning.Starts == 4 * V3D_HW_MAX_JOBS);
    V3dHwStop(&fixture);
}

/**
 * MMU fault logging: a job that faults ten times logs its first fault in
 * full and one line with the count of the others when it ends. Faults with
 * no running job are each logged. The logging stand-in of the harness
 * counts the lines (g_fenceLogCalls).
 */
static void
__FaultLogging(void)
{
    struct V3dHwFixture       fixture;
    struct GraphicsV3dScene   scene;
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  completion;
    struct V3dModelScript     script = {
        .BinningTicks = 12, .RenderTicks = 2, .FaultAddress = 0x7FF00000U, .FaultRepeats = 9
    };
    const struct GraphicsV3dJob* record;
    unsigned int              logged;

    V3dHwStart(&fixture, V3dModelV42);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 1, &scene);
    V3dModelAddScript(&fixture.Model, &script);
    GraphicsV3dTestSceneJob(&scene, 1, &fixture.Clients[0].Contexts[0], &job);
    logged = atomic_load(&g_fenceLogCalls);
    assert(V3dHwSubmit(&fixture, 0, &job, &completion) == OS_EOK);
    // The fault of the binning start goes in on its own, before the ticks.
    V3dHwDeliver(&fixture);
    V3dHwSteps(&fixture, 11);
    // Every fault was handed in on its own and counted by the job (private).
    record = fixture.Backend->QueueHead;
    assert(record->Faults == 10);
    assert(atomic_load(&g_fenceLogCalls) == logged + 1);
    assert(V3dHwWait(&fixture, 0, &completion, 16) == OS_EDEVFAULT);
    assert(atomic_load(&g_fenceLogCalls) == logged + 2);
    // Every fault was cleared, also those that were not logged.
    assert(fixture.Model.MmuFaults == 0);

    // The next faulting job takes the same record (private) and counts from
    // zero, so its one fault is logged in full.
    assert(GraphicsCompletionRelease(fixture.Service, &fixture.Clients[0].Caller,
        &fixture.Clients[0].Session, &completion) == OS_EOK);
    assert(GraphicsServiceProgress(fixture.Service, fixture.Now) == OS_EOK);
    script.FaultRepeats = 0;
    V3dModelAddScript(&fixture.Model, &script);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 5, &scene);
    GraphicsV3dTestSceneJob(&scene, 2, &fixture.Clients[0].Contexts[1], &job);
    logged = atomic_load(&g_fenceLogCalls);
    assert(V3dHwSubmit(&fixture, 0, &job, &completion) == OS_EOK);
    V3dHwDeliver(&fixture);
    assert(fixture.Backend->QueueHead == record && record->Faults == 1);
    assert(atomic_load(&g_fenceLogCalls) == logged + 1);
    assert(V3dHwWait(&fixture, 0, &completion, 16) == OS_EDEVFAULT);
    assert(atomic_load(&g_fenceLogCalls) == logged + 1);

    // Without a running job each fault gets its own line.
    logged = atomic_load(&g_fenceLogCalls);
    GraphicsV3dBackendInterrupt(fixture.Backend, 0, MODEL_HUB_INT_MMU_PAGE_INVALID, fixture.Now);
    GraphicsV3dBackendInterrupt(fixture.Backend, 0, MODEL_HUB_INT_MMU_PAGE_INVALID, fixture.Now);
    assert(atomic_load(&g_fenceLogCalls) == logged + 2);
    V3dHwStop(&fixture);
}

/**
 * The job callbacks refuse misuse without touching the queue: a second
 * Start of a queued and of a running record answers OS_EINVALPARAMS, and
 * Destroy of a queued or running record keeps it. The callbacks are called
 * directly here, on records read from the private queue.
 */
static void
__CallbackMisuse(void)
{
    struct V3dHwFixture       fixture;
    struct GraphicsV3dScene   scenes[2];
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  completions[2];
    struct GraphicsV3dJob*    running;
    struct GraphicsV3dJob*    queued;

    V3dHwStart(&fixture, V3dModelV42);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 1, &scenes[0]);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 5, &scenes[1]);
    GraphicsV3dTestSceneJob(&scenes[0], 1, &fixture.Clients[0].Contexts[0], &job);
    assert(V3dHwSubmit(&fixture, 0, &job, &completions[0]) == OS_EOK);
    GraphicsV3dTestSceneJob(&scenes[1], 2, &fixture.Clients[0].Contexts[1], &job);
    assert(V3dHwSubmit(&fixture, 0, &job, &completions[1]) == OS_EOK);
    running = fixture.Backend->QueueHead;
    queued = running->Next;
    assert(running->Step == GraphicsV3dJobBinning && queued->Step == GraphicsV3dJobQueued);

    assert(g_graphicsV3dJobs.Start(fixture.Backend, running) == OS_EINVALPARAMS);
    assert(g_graphicsV3dJobs.Start(fixture.Backend, queued) == OS_EINVALPARAMS);
    g_graphicsV3dJobs.Destroy(fixture.Backend, running);
    g_graphicsV3dJobs.Destroy(fixture.Backend, queued);
    assert(V3dHwLiveJobs(&fixture) == 2 && V3dHwQueued(&fixture) == 2);
    assert(fixture.Backend->QueueHead == running && running->Next == queued);
    assert(fixture.Backend->QueueTail == queued && queued->Next == NULL);
    assert(running->Step == GraphicsV3dJobBinning && queued->Step == GraphicsV3dJobQueued);

    assert(V3dHwWait(&fixture, 0, &completions[0], 16) == OS_EOK);
    assert(V3dHwWait(&fixture, 0, &completions[1], 16) == OS_EOK);
    assert(fixture.Model.Binning.Starts == 2);
    V3dHwStop(&fixture);
}

/**
 * A job that fails twice keeps its first failure: an MMU fault, and then the
 * binner needing more overflow memory than there is.
 */
static void
__FirstFailureKept(void)
{
    struct V3dHwFixture       fixture;
    struct GraphicsV3dScene   scene;
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  completion;
    struct V3dModelScript     script = {
        .BinningTicks = 2, .RenderTicks = 2, .OutOfMemory = GRAPHICS_V3D_OVERFLOW_CHUNKS + 1,
        .FaultAddress = 0x7FF00000U
    };

    V3dHwStart(&fixture, V3dModelV42);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 1, &scene);
    V3dModelAddScript(&fixture.Model, &script);
    GraphicsV3dTestSceneJob(&scene, 1, &fixture.Clients[0].Contexts[0], &job);
    assert(V3dHwSubmit(&fixture, 0, &job, &completion) == OS_EOK);
    assert(V3dHwWait(&fixture, 0, &completion, 2 * GRAPHICS_V3D_OVERFLOW_CHUNKS) == OS_EDEVFAULT);
    assert(fixture.Model.PowerCycles == 1);
    V3dHwStop(&fixture);
}

int
main(void)
{
    __Sequences(V3dModelV42);
    __Sequences(V3dModelV71);
    __RenderOnly();
    __Overflow();
    __OverflowRunsOut();
    __Fault(V3dModelV42);
    __Fault(V3dModelV71);
    __StrayBits();
    __QueueOrder();
    __FullPool();
    __FaultLogging();
    __FirstFailureKept();
    __CallbackMisuse();
    puts("graphics v3d hardware jobs: binning and render sequences, render-only jobs, overflow, "
         "the pool running out, MMU faults and their logging, stray bits, the queue order, a full job "
         "pool and callback misuse passed");
    return 0;
}
