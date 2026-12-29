/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The DMA use rule of the V3D hardware library: before the GPU starts a list
 * job, one device use begins on each mapping the job names, without waiting.
 * A client that holds CPU access to one of the buffers through its client
 * view makes the job wait, and the job holds none of its buffers meanwhile.
 * After the GPU has stopped, every use ends, and Poll does not answer
 * OS_EOK before they have. Also a failed begin, a mapping named twice, and
 * teardown with jobs queued.
 */
#include "v3d_hardware_fixture.h"
#include "view_client.h"
#include <ddk/graphics/client_view.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

/** Export a read and write client view of a buffer and attach it as the client. */
static void
__AttachView(
    _InOut_ struct V3dHwFixture*            fixture,
    _In_    const struct GraphicsObjectRef* buffer,
    _Out_   struct GraphicsTestView*        view)
{
    const struct GraphicsTestClient* client = &fixture->Clients[0];
    struct GraphicsClientView        info;

    assert(GraphicsBufferExportClientView(fixture->Service, &client->Caller, &client->Session, buffer,
        GraphicsClientViewReadWrite, &info) == OS_EOK);
    GraphicsTestViewSetup(view, (uuid_t)client->Caller.Principal, &info.Token,
        SHM_ACCESS_READ | SHM_ACCESS_WRITE);
}

/**
 * A client reads the render target through its view. The job waits: it
 * begins no use that it keeps, and the GPU sees nothing. It neither fails
 * nor runs. Once the client ends its access the job runs, and while it runs
 * the client cannot begin CPU access. After the job the client can.
 */
static void
__ClientHoldsCpuAccess(void)
{
    struct V3dHwFixture       fixture;
    struct GraphicsV3dScene   scene;
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  completion;
    struct GraphicsTestView   view;
    struct V3dModelScript     script = { .BinningTicks = 4, .RenderTicks = 4 };
    uint32_t                  mark;
    uint32_t                  busy;
    oserr_t                   result;
    uint32_t                  i;

    V3dHwStart(&fixture, V3dModelV42);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 1, &scene);
    __AttachView(&fixture, &scene.Buffers[3], &view);
    assert(GraphicsTestViewBegin(&view, SHMCpuAccessRead) == OS_EOK);

    V3dModelAddScript(&fixture.Model, &script);
    GraphicsV3dTestSceneJob(&scene, 1, &fixture.Clients[0].Contexts[0], &job);
    assert(V3dHwSubmit(&fixture, 0, &job, &completion) == OS_EOK);
    mark = fixture.Model.WriteCount;
    assert(V3dHwStep(&fixture) == OS_EOK);
    // The target is the last access: on each try the three uses begun
    // before it were ended again when its begin was refused.
    assert(g_graphicsDmaHost.BusyBegins >= 1);
    assert(g_graphicsDmaHost.BeginCalls == 1 + 4 * g_graphicsDmaHost.BusyBegins);
    assert(g_graphicsDmaHost.EndCalls == 3 * g_graphicsDmaHost.BusyBegins);
    for (i = 0; i < 10; i++) {
        assert(V3dHwStep(&fixture) == OS_EOK);
        // Only the overflow memory holds a use. No register was written.
        assert(g_graphicsDmaHost.ActiveUses == 1);
        assert(fixture.Model.WriteCount == mark);
        assert(GraphicsCompletionPoll(fixture.Service, &fixture.Clients[0].Caller,
            &fixture.Clients[0].Session, &completion, &result) == OS_EINPROGRESS);
    }
    busy = g_graphicsDmaHost.BusyBegins;
    assert(busy >= 11);
    assert(fixture.Model.PowerCycles == 0);

    // The client lets go. The job starts on the next call.
    GraphicsTestViewEnd(&view);
    assert(V3dHwStep(&fixture) == OS_EOK);
    assert(g_graphicsDmaHost.BusyBegins == busy);
    assert(g_graphicsDmaHost.ActiveUses == 1 + 4);
    assert(fixture.Model.Binning.Starts == 1);
    // While the GPU may write the target, the client cannot read it.
    assert(GraphicsTestViewBegin(&view, SHMCpuAccessRead) == OS_EBUSY);

    assert(V3dHwWait(&fixture, 0, &completion, 32) == OS_EOK);
    assert(g_graphicsDmaHost.ActiveUses == 1);
    assert(GraphicsTestViewBegin(&view, SHMCpuAccessRead) == OS_EOK);
    GraphicsTestViewEnd(&view);
    GraphicsTestViewRelease(&view);
    V3dHwStop(&fixture);
}

/**
 * A client reader of the command buffer, which the job only reads, still
 * stops the job: Bind cannot know how jobs will use a buffer, so every
 * mapping is made for device reads and writes.
 */
static void
__ReaderOfReadBuffer(void)
{
    struct V3dHwFixture       fixture;
    struct GraphicsV3dScene   scene;
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  completion;
    struct GraphicsTestView   view;

    V3dHwStart(&fixture, V3dModelV42);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 1, &scene);
    __AttachView(&fixture, &scene.Buffers[0], &view);
    assert(GraphicsTestViewBegin(&view, SHMCpuAccessRead) == OS_EOK);
    GraphicsV3dTestSceneJob(&scene, 1, &fixture.Clients[0].Contexts[0], &job);
    assert(V3dHwSubmit(&fixture, 0, &job, &completion) == OS_EOK);
    assert(V3dHwStep(&fixture) == OS_EOK);
    assert(g_graphicsDmaHost.ActiveUses == 1 && g_graphicsDmaHost.BusyBegins >= 1);
    assert(fixture.Model.Binning.Starts == 0);
    GraphicsTestViewEnd(&view);
    assert(V3dHwWait(&fixture, 0, &completion, 32) == OS_EOK);
    GraphicsTestViewRelease(&view);
    V3dHwStop(&fixture);
}

/**
 * Ending a use fails once after the GPU has stopped the job. Poll keeps
 * answering OS_EINPROGRESS until a later try ends it. The GPU is free in the
 * meantime: the next job runs.
 */
static void
__UsesEndBeforePoll(void)
{
    struct V3dHwFixture       fixture;
    struct GraphicsV3dScene   scenes[2];
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  first;
    struct GraphicsObjectRef  second;
    oserr_t                   result;
    uint32_t                  i;

    V3dHwStart(&fixture, V3dModelV42);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 1, &scenes[0]);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 5, &scenes[1]);
    GraphicsV3dTestSceneJob(&scenes[0], 1, &fixture.Clients[0].Contexts[0], &job);
    assert(V3dHwSubmit(&fixture, 0, &job, &first) == OS_EOK);
    GraphicsV3dTestSceneJob(&scenes[1], 2, &fixture.Clients[0].Contexts[1], &job);
    assert(V3dHwSubmit(&fixture, 0, &job, &second) == OS_EOK);
    assert(GraphicsServiceProgress(fixture.Service, fixture.Now) == OS_EOK);

    // Run until the first job renders, then until its render has ended
    // without handing in the end. Then make the ends fail.
    for (i = 0; fixture.Model.Render.Starts == 0; i++) {
        assert(i < 16);
        V3dModelTick(&fixture.Model);
        V3dHwDeliver(&fixture);
    }
    for (i = 0; fixture.Model.Render.State != V3dModelThreadIdle; i++) {
        assert(i < 16);
        V3dModelTick(&fixture.Model);
    }
    g_graphicsDmaHost.FailEnds = 1;
    V3dHwDeliver(&fixture);
    // The GPU took the second job at once. The first still holds a use.
    assert(fixture.Model.Binning.Starts == 2);
    assert(g_graphicsDmaHost.ActiveUses == 1 + 4 + 1);
    assert(GraphicsServiceProgress(fixture.Service, fixture.Now) == OS_EOK);
    // Poll retried the end, and succeeded.
    assert(g_graphicsDmaHost.ActiveUses == 1 + 4);
    assert(GraphicsCompletionPoll(fixture.Service, &fixture.Clients[0].Caller, &fixture.Clients[0].Session,
        &first, &result) == OS_EOK);
    assert(result == OS_EOK);

    // Now the ends of the second job keep failing for a while.
    for (i = 0; fixture.Model.Render.Starts < 2; i++) {
        assert(i < 16);
        V3dModelTick(&fixture.Model);
        V3dHwDeliver(&fixture);
    }
    for (i = 0; fixture.Model.Render.State != V3dModelThreadIdle; i++) {
        assert(i < 16);
        V3dModelTick(&fixture.Model);
    }
    // Each try ends the four uses, so this fails four tries in a row.
    g_graphicsDmaHost.FailEnds = 16;
    V3dHwDeliver(&fixture);
    for (i = 0; i < 3; i++) {
        assert(GraphicsServiceProgress(fixture.Service, fixture.Now) == OS_EOK);
        assert(GraphicsCompletionPoll(fixture.Service, &fixture.Clients[0].Caller,
            &fixture.Clients[0].Session, &second, &result) == OS_EINPROGRESS);
        assert(g_graphicsDmaHost.ActiveUses > 1);
    }
    assert(V3dHwWait(&fixture, 0, &second, 8) == OS_EOK);
    assert(g_graphicsDmaHost.ActiveUses == 1 && g_graphicsDmaHost.FailEnds == 0);
    V3dHwStop(&fixture);
}

/**
 * A begin that fails with another error than busy fails the job before the
 * GPU sees it. A mapping named twice gets one use.
 */
static void
__BeginFailsAndDuplicates(void)
{
    struct V3dHwFixture       fixture;
    struct GraphicsV3dScene   scenes[2];
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  completion;

    V3dHwStart(&fixture, V3dModelV42);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 1, &scenes[0]);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 5, &scenes[1]);
    GraphicsV3dTestSceneJob(&scenes[0], 1, &fixture.Clients[0].Contexts[0], &job);
    g_graphicsDmaHost.FailBegins = 1;
    assert(V3dHwSubmit(&fixture, 0, &job, &completion) == OS_EOK);
    assert(V3dHwWait(&fixture, 0, &completion, 4) == OS_EDEVFAULT);
    assert(fixture.Model.Binning.Starts == 0 && fixture.Model.Render.Starts == 0);
    assert(g_graphicsDmaHost.ActiveUses == 1);

    GraphicsV3dTestSceneJob(&scenes[1], 2, &fixture.Clients[0].Contexts[1], &job);
    GraphicsV3dTestJobAccess(&job, &scenes[1].Commands, GraphicsAccessRead);
    GraphicsV3dTestJobAccess(&job, &scenes[1].Target, GraphicsAccessWrite);
    assert(V3dHwSubmit(&fixture, 0, &job, &completion) == OS_EOK);
    assert(GraphicsServiceProgress(fixture.Service, fixture.Now) == OS_EOK);
    assert(fixture.Model.Binning.Starts == 1);
    assert(g_graphicsDmaHost.ActiveUses == 1 + 4);
    assert(V3dHwWait(&fixture, 0, &completion, 16) == OS_EOK);
    V3dHwStop(&fixture);
}

/**
 * Teardown while jobs are queued is refused and changes nothing. It works
 * once the jobs have ended and the core is gone.
 */
static void
__TeardownWithJobsQueued(void)
{
    struct V3dHwFixture       fixture;
    struct GraphicsV3dScene   scenes[2];
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  completions[2];
    uint32_t                  mark;

    V3dHwStart(&fixture, V3dModelV71);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 1, &scenes[0]);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 5, &scenes[1]);
    GraphicsV3dTestSceneJob(&scenes[0], 1, &fixture.Clients[0].Contexts[0], &job);
    assert(V3dHwSubmit(&fixture, 0, &job, &completions[0]) == OS_EOK);
    GraphicsV3dTestSceneJob(&scenes[1], 2, &fixture.Clients[0].Contexts[1], &job);
    assert(V3dHwSubmit(&fixture, 0, &job, &completions[1]) == OS_EOK);
    assert(GraphicsServiceProgress(fixture.Service, fixture.Now) == OS_EOK);
    assert(V3dHwQueued(&fixture) == 2);

    mark = fixture.Model.WriteCount;
    assert(GraphicsV3dBackendDestroy(fixture.Backend) == OS_EBUSY);
    assert(fixture.Model.WriteCount == mark);
    assert(GraphicsV3dBackendState(fixture.Backend) == GraphicsV3dDeviceRunning);
    assert(V3dHwQueued(&fixture) == 2 && g_graphicsDmaHost.LiveBuffers == 2);

    assert(V3dHwWait(&fixture, 0, &completions[0], 16) == OS_EOK);
    assert(V3dHwWait(&fixture, 0, &completions[1], 16) == OS_EOK);
    V3dHwStop(&fixture);
}

/**
 * A use whose end fails while the job rolls back after a busy begin stays
 * active. The next try keeps it and begins only the others.
 */
static void
__RollbackEndFails(void)
{
    struct V3dHwFixture       fixture;
    struct GraphicsV3dScene   scene;
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  completion;
    struct GraphicsTestView   view;

    V3dHwStart(&fixture, V3dModelV42);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 1, &scene);
    __AttachView(&fixture, &scene.Buffers[3], &view);
    assert(GraphicsTestViewBegin(&view, SHMCpuAccessRead) == OS_EOK);
    GraphicsV3dTestSceneJob(&scene, 1, &fixture.Clients[0].Contexts[0], &job);
    // The submit makes the first try, so the failure is set before it.
    g_graphicsDmaHost.FailEnds = 1;
    assert(V3dHwSubmit(&fixture, 0, &job, &completion) == OS_EOK);
    // The first of the three rollback ends failed: that use is still active.
    assert(g_graphicsDmaHost.ActiveUses == 1 + 1);
    GraphicsTestViewEnd(&view);
    // The next try keeps the active use and starts the job at once.
    assert(GraphicsServiceProgress(fixture.Service, fixture.Now) == OS_EOK);
    assert(fixture.Model.Binning.Starts == 1);
    assert(V3dHwWait(&fixture, 0, &completion, 32) == OS_EOK);
    assert(g_graphicsDmaHost.ActiveUses == 1);
    GraphicsTestViewRelease(&view);
    V3dHwStop(&fixture);
}

int
main(void)
{
    __ClientHoldsCpuAccess();
    __ReaderOfReadBuffer();
    __UsesEndBeforePoll();
    __RollbackEndFails();
    __BeginFailsAndDuplicates();
    __TeardownWithJobsQueued();
    puts("graphics v3d hardware DMA uses: a client holding CPU access, uses ended before Poll, "
         "a failed begin, a mapping named twice and teardown with jobs queued passed");
    return 0;
}
