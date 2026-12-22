/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The clear test of the V3D board test (testing/target/v3dtest) against the
 * real driver, on the host. The test's steps (clear.c, render_list.c and the
 * shared test_run.c, test_calls.c, test_views.c) run unchanged, as a client
 * of the V3D module's graphics service over the host transport, on the
 * register model (see v3d_program_fixture.h).
 *
 * The register model runs command lists without rendering. So this test
 * plays the GPU's part where it matters: once the model's render executor
 * has started, it can write pixels into the target through the GPU's page
 * table. It also checks what the GPU was given: the render list start and
 * end registers, and the list bytes as the GPU reads them through the page
 * table.
 *
 * Cases, on V3D 4.2 and 7.1 where noted:
 * - The GPU writes nothing (4.2, 7.1): the whole flow runs to a completed
 *   job, and the comparison fails at pixel (0,0).
 * - The GPU writes the clear colour (4.2, 7.1): PASS.
 * - The GPU writes the colour with red and blue swapped, or every pixel but
 *   the last one: the comparison names the first wrong pixel.
 * - The job hangs and the reset ends it with an error: FAIL at job.
 * - The job hangs and the wait times out first: FAIL at wait. The release
 *   finds the context and the session busy, and the driver finishes them
 *   after the reset ended the job.
 * - describe_gpu reports V3D 5.0: FAIL at version.
 * - The export of the list view fails: FAIL at write-list.
 * - Buffer storage cannot be created: FAIL at create-buffers.
 * - The driver refuses a release: FAIL at release, and every release after
 *   it is still made.
 * - The job time measurement after a pass (4.2, 7.1): 16 more jobs, each
 *   released at once, and the shortest, median and longest time. A timed job
 *   that the reset ends with an error, or whose wait times out, stops the
 *   measurement and leaves the PASS alone.
 * - A release answers OS_EBUSY after the job ended: FAIL at release, counted
 *   as a release failure. Busy is fine only while a job still runs.
 * - The answer to create_mapping puts the target at GPU address 0, at
 *   4 GiB, or so that it ends past 4 GiB: FAIL at map-buffers. A target that
 *   ends exactly at 4 GiB is accepted.
 * - Feature bit 3 as the driver sets it (4.2, 7.1): PASS, and the views make
 *   no CPU access call. With the bit cleared in the get_device answer: PASS,
 *   and each view opens, begins, ends and closes CPU access once.
 * The other cases measure nothing, so each of their runs sends one job.
 * Every case ends with nothing of the program left in the driver: every
 * session slot is free, and the SHM and DMA models hold what they held
 * before the run. The cases that render also check that the driver started
 * each job while it handled submit_cl, before the module's worker ran a step.
 */
#include "v3d_program_fixture.h"
#include "shm_host.h"
#include <clear.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

// The waits of the cases: long enough for the reset to end a hung job, and
// shorter than the hang check.
#define TEST_LONG_WAIT_NS  (UINT64_C(5) * 1000000000U)
#define TEST_SHORT_WAIT_NS (UINT64_C(100) * 1000000U)

// How far the clock moves inside each submit_cl call in the timing cases.
#define TEST_SUBMIT_CLOCK_STEP_NS (UINT64_C(250) * 1000U)

// Jobs one run sends at most: the clear job and the timed ones.
#define TEST_MAX_JOBS (1U + V3D_CLEAR_TIMED_JOBS)

// Releases one run can make: a completion for each job, two mappings, two
// buffers, a context and the session.
#define TEST_MAX_RELEASES (TEST_MAX_JOBS + 6U)

/** What the stand-in of the GPU writes into the target once rendering started. */
enum __GpuWrites {
    __GpuWritesNothing,
    __GpuWritesClearColor,
    __GpuWritesSwappedColor,
    __GpuWritesAllButLastPixel
};

/** The buffers of the program, as the device uses name them. */
enum __UseBuffer {
    __UseOfList,
    __UseOfTarget
};

/**
 * The test.
 * Clear: The program's run.
 * WaitNs, TimedJobs: What the run is given: how long to wait for a job, and
 *          how many jobs the measurement sends after a pass.
 * Gpu: What the GPU stand-in writes.
 * RenderStarts: Render starts the stand-in has seen.
 * RenderStart, RenderEnd: The list the render executor was given.
 * ListSeen: The list buffer as the GPU read it through the page table when
 *           rendering started.
 */
static struct {
    struct V3dClear  Clear;
    uint64_t         WaitNs;
    uint32_t         TimedJobs;
    enum __GpuWrites Gpu;
    uint32_t         RenderStarts;
    uint32_t         RenderStart;
    uint32_t         RenderEnd;
    uint8_t          ListSeen[V3D_CLEAR_LIST_BYTES];
} g_test;

/**
 * Which of the program's buffers a device page belongs to: the page table
 * entry of each buffer's first GPU page holds the device page the GPU
 * reaches. Nothing is known before both buffers are mapped.
 */
static bool
__BufferAt(
    _In_  uint64_t  address,
    _Out_ uint32_t* bufferOut)
{
    const struct V3dModel* model = &g_v3dProgram.Module.Model;
    uint64_t               list;
    uint64_t               target;

    if (g_test.Clear.ListAddress == 0 || g_test.Clear.TargetAddress == 0 || model->TableBase == 0) {
        return false;
    }
    list = (uint64_t)(V3dModelEntry(model, g_test.Clear.ListAddress) & MODEL_PTE_FRAME_MASK) << MODEL_PAGE_SHIFT;
    target = (uint64_t)(V3dModelEntry(model, g_test.Clear.TargetAddress) & MODEL_PTE_FRAME_MASK)
        << MODEL_PAGE_SHIFT;
    if (address == list) {
        *bufferOut = __UseOfList;
        return true;
    }
    if (address == target) {
        *bufferOut = __UseOfTarget;
        return true;
    }
    return false;
}

/////////////////////////////////////////////////////////////////////////////
// The GPU stand-in.

/** Write one pixel through the GPU's page table. */
static void
__GpuWritePixel(
    _In_    uint32_t x,
    _In_    uint32_t y,
    _In_    uint32_t value)
{
    uint32_t address = g_test.Clear.TargetAddress + y * V3D_CLEAR_ROW_BYTES + x * V3D_CLEAR_BYTES_PER_PIXEL;
    uint32_t i;

    for (i = 0; i < V3D_CLEAR_BYTES_PER_PIXEL; i++) {
        uint8_t* byte = V3dModelTranslate(&g_v3dProgram.Module.Model, address + i);

        assert(byte != NULL);
        *byte = (uint8_t)(value >> (8U * i));
    }
}

/**
 * Called after every worker step. On the first render start of the job, it
 * records what the GPU was given and writes the target as chosen.
 */
static void
__GpuStandIn(void)
{
    const struct V3dModel* model = &g_v3dProgram.Module.Model;
    uint32_t               color = V3D_CLEAR_COLOR;
    uint32_t               x;
    uint32_t               y;
    uint32_t               i;

    if (model->Render.Starts == g_test.RenderStarts) {
        return;
    }
    g_test.RenderStarts = model->Render.Starts;
    g_test.RenderStart = model->Render.Start;
    g_test.RenderEnd = model->Render.End;
    for (i = 0; i < V3D_CLEAR_LIST_BYTES; i++) {
        uint8_t* byte = V3dModelTranslate(model, g_test.Clear.ListAddress + i);

        assert(byte != NULL);
        g_test.ListSeen[i] = *byte;
    }

    if (g_test.Gpu == __GpuWritesNothing) {
        return;
    }
    if (g_test.Gpu == __GpuWritesSwappedColor) {
        color = (V3D_CLEAR_COLOR & 0xFF00FF00U) | ((V3D_CLEAR_COLOR & 0xFFU) << 16) |
                ((V3D_CLEAR_COLOR >> 16) & 0xFFU);
    }
    for (y = 0; y < V3D_CLEAR_HEIGHT; y++) {
        for (x = 0; x < V3D_CLEAR_WIDTH; x++) {
            __GpuWritePixel(x, y, color);
        }
    }
    if (g_test.Gpu == __GpuWritesAllButLastPixel) {
        __GpuWritePixel(V3D_CLEAR_WIDTH - 1U, V3D_CLEAR_HEIGHT - 1U, 0);
    }
}

/////////////////////////////////////////////////////////////////////////////
// Setup, run and checks.

/** Bring the module up on a GPU, and connect the program's client. */
static void
__Start(
    _In_ enum V3dModelGpu gpu)
{
    struct V3dProgramHooks hooks = { __GpuStandIn, __BufferAt };

    V3dProgramStart(gpu, &hooks);
    g_test.TimedJobs = 0;
    g_test.Gpu = __GpuWritesNothing;
    g_test.RenderStarts = g_v3dProgram.Module.Model.Render.Starts;
    memset(g_test.ListSeen, 0, sizeof(g_test.ListSeen));
}

// The releases of a run that submitted its job, in the order the program
// must make them: the reverse of creation.
static const struct V3dProgramRelease g_releasesAfterSubmit[] = {
    { V3dProgramReleasedCompletion, OS_EOK },
    { V3dProgramReleasedMapping,    OS_EOK },
    { V3dProgramReleasedMapping,    OS_EOK },
    { V3dProgramReleasedBuffer,     OS_EOK },
    { V3dProgramReleasedBuffer,     OS_EOK },
    { V3dProgramReleasedContext,    OS_EOK },
    { V3dProgramReleasedSession,    OS_EOK }
};

// The same while the job still runs: the context and the session are busy
// until it ends.
static const struct V3dProgramRelease g_releasesWhileJobRuns[] = {
    { V3dProgramReleasedCompletion, OS_EOK },
    { V3dProgramReleasedMapping,    OS_EOK },
    { V3dProgramReleasedMapping,    OS_EOK },
    { V3dProgramReleasedBuffer,     OS_EOK },
    { V3dProgramReleasedBuffer,     OS_EOK },
    { V3dProgramReleasedContext,    OS_EBUSY },
    { V3dProgramReleasedSession,    OS_EBUSY }
};

static void
__RunClear(
    _In_ const struct V3dTestTransport* transport)
{
    V3dClearRun(&g_test.Clear, transport, g_test.WaitNs, g_test.TimedJobs);
}

/** Run the program's clear test as its own security group, as on Vali. */
static void
__Run(
    _In_ uint64_t waitNs)
{
    g_test.WaitNs = waitNs;
    V3dProgramRun(__RunClear);
}

static void
__ExpectSummary(
    _In_ const char* expected)
{
    V3dProgramExpectSummary(&g_test.Clear.Run.Result, expected);
}

static void
__ExpectFailure(
    _In_ enum V3dTestStep step,
    _In_ oserr_t          status)
{
    V3dProgramExpectFailure(&g_test.Clear.Run.Result, step, status);
}

static void
__ExpectNothingLeft(void)
{
    V3dProgramExpectNothingLeft(&g_test.Clear.Run);
}

/**
 * What the GPU was given in a run that reached rendering: one render start
 * for each job with the list's start and end, no binning, and the list bytes
 * the program wrote, read through the page table.
 */
static void
__ExpectRendered(
    _In_ enum V3dModelGpu gpu,
    _In_ uint32_t         jobs)
{
    const struct V3dClear* clear = &g_test.Clear;
    struct V3dClearLists   expected;

    assert(clear->Version == (gpu == V3dModelV71 ? V3dClearVersion71 : V3dClearVersion42));
    assert(g_v3dProgram.Module.Model.Binning.Starts == 0);
    assert(g_v3dProgram.Module.Model.Render.Starts == jobs);
    assert(g_test.RenderStart == clear->ListAddress + V3D_CLEAR_RENDER_LIST_OFFSET);
    assert(g_test.RenderEnd == clear->ListAddress + V3D_CLEAR_RENDER_LIST_OFFSET + clear->Lists.RenderLength);
    assert(V3dClearBuildLists(clear->Version, clear->ListAddress, clear->TargetAddress, V3D_CLEAR_COLOR,
        V3D_CLEAR_SUPERTILE_ONCE, &expected) == OS_EOK);
    assert(memcmp(g_test.ListSeen, expected.Bytes, V3D_CLEAR_LIST_BYTES) == 0);
}

/**
 * Each job reached the GPU while the driver handled its submit_cl. Nothing
 * blocks a job in the core, because the program sends the next job only
 * after the one before it ended. So when the answer to job i arrived, no
 * worker step had run, and the render executor had started i + 1 times and
 * the binner never.
 */
static void
__ExpectStartedAtSubmit(
    _In_ uint32_t jobs)
{
    uint32_t i;

    assert(g_v3dProgram.Submits == jobs);
    for (i = 0; i < jobs; i++) {
        const struct V3dProgramSubmitAnswer* answer = &g_v3dProgram.Answers[i];

        assert(answer->Steps == 0);
        assert(answer->RenderStarts == i + 1U && answer->BinningStarts == 0);
    }
}

/**
 * What the program told the driver about its jobs: the given number of
 * submissions, the last of which names the list mapping with Read and the
 * target mapping with Write, and nothing else. The driver begins and ends a device use of exactly the buffers a job
 * names, which is what makes the GPU's pixels visible to the CPU afterwards
 * on a board.
 */
static void
__ExpectJobRequest(
    _In_ uint32_t jobs)
{
    assert(g_v3dProgram.Submits == jobs);
    assert(g_v3dProgram.Commands.Accesses_count == 2);
    assert(V3dProgramSameObject(&g_v3dProgram.Accesses[0].Mapping, &g_test.Clear.ListMapping));
    assert(g_v3dProgram.Accesses[0].Mode == 1U);
    assert(V3dProgramSameObject(&g_v3dProgram.Accesses[1].Mapping, &g_test.Clear.TargetMapping));
    assert(g_v3dProgram.Accesses[1].Mode == 2U);
}

/**
 * The client views the program asked for: the list buffer to write, and,
 * when the run reached the read back, the target to read only.
 */
static void
__ExpectViews(
    _In_ uint32_t count)
{
    assert(g_v3dProgram.ViewCount == count);
    if (count >= 1) {
        assert(V3dProgramSameObject(&g_v3dProgram.Views[0].Buffer, &g_test.Clear.List));
        assert(g_v3dProgram.Views[0].Access == CTT_GRAPHICSVIEWACCESS_READ_WRITE);
    }
    if (count >= 2) {
        assert(V3dProgramSameObject(&g_v3dProgram.Views[1].Buffer, &g_test.Clear.Target));
        assert(g_v3dProgram.Views[1].Access == CTT_GRAPHICSVIEWACCESS_READ);
    }
}

/** How a job's device uses must lie against the render executor. */
enum __UseTiming {
    // Each began before its job's render start and ended after the executor
    // stopped.
    __UsesAroundRender,
    // Each began and ended once, whenever: a job that the reset ended.
    __UsesBegunAndEnded
};

/**
 * For each of the given number of jobs, the hardware library began one
 * device use of the list buffer and one of the target, and ended each of
 * them before the next job began its use.
 */
static void
__ExpectDeviceUses(
    _In_ enum __UseTiming timing,
    _In_ uint32_t         jobs)
{
    uint32_t began[2] = { 0, 0 };
    uint32_t ended[2] = { 0, 0 };
    uint32_t i;

    for (i = 0; i < g_v3dProgram.UseCount; i++) {
        const struct V3dProgramUse* use = &g_v3dProgram.Uses[i];

        if (use->Event == V3dProgramUseBegan) {
            // A use begins after the one before it ended, and the GPU starts
            // the job only after both began.
            assert(ended[use->Buffer] == began[use->Buffer]);
            began[use->Buffer]++;
            if (timing == __UsesAroundRender) {
                assert(use->RenderStarts == began[use->Buffer] - 1U);
            }
        } else {
            assert(began[use->Buffer] == ended[use->Buffer] + 1U);
            ended[use->Buffer]++;
            if (timing == __UsesAroundRender) {
                assert(use->RenderStarts == ended[use->Buffer] && use->RenderState == V3dModelThreadIdle);
            }
        }
    }
    assert(began[__UseOfList] == jobs && ended[__UseOfList] == jobs);
    assert(began[__UseOfTarget] == jobs && ended[__UseOfTarget] == jobs);
}

/////////////////////////////////////////////////////////////////////////////
// The cases.

static void
__GpuWritesNothingCase(
    _In_ enum V3dModelGpu gpu)
{
    char expected[V3D_TEST_REASON_BYTES + 64U];

    __Start(gpu);
    __Run(TEST_LONG_WAIT_NS);
    __ExpectFailure(V3dTestStepCompare, OS_EOK);
    snprintf(expected, sizeof(expected),
        "v3d-clear: FAIL at compare: 4096 of 4096 pixels differ, the first at (0,0) holds 0x00000000, "
        "expected 0x%08x", V3D_CLEAR_COLOR);
    __ExpectSummary(expected);
    __ExpectRendered(gpu, 1);
    __ExpectStartedAtSubmit(1);
    __ExpectJobRequest(1);
    __ExpectViews(2);
    __ExpectDeviceUses(__UsesAroundRender, 1);
    assert(g_test.Clear.Run.Job == V3dTestJobEnded);
    V3dProgramExpectReleases(g_releasesAfterSubmit, 7);
    __ExpectNothingLeft();
    V3dProgramFinish();
}

static void
__GpuWritesClearColorCase(
    _In_ enum V3dModelGpu gpu)
{
    __Start(gpu);
    g_test.Gpu = __GpuWritesClearColor;
    __Run(TEST_LONG_WAIT_NS);
    assert(g_test.Clear.Run.Result.Verdict == V3dTestPassed);
    __ExpectSummary("v3d-clear: PASS");
    __ExpectRendered(gpu, 1);
    __ExpectStartedAtSubmit(1);
    __ExpectJobRequest(1);
    __ExpectViews(2);
    __ExpectDeviceUses(__UsesAroundRender, 1);
    V3dProgramExpectReleases(g_releasesAfterSubmit, 7);
    __ExpectNothingLeft();
    V3dProgramFinish();
}

static void
__GpuWritesWrongPixelsCase(void)
{
    char expected[V3D_TEST_REASON_BYTES + 64U];

    __Start(V3dModelV42);
    g_test.Gpu = __GpuWritesSwappedColor;
    __Run(TEST_LONG_WAIT_NS);
    snprintf(expected, sizeof(expected),
        "v3d-clear: FAIL at compare: 4096 of 4096 pixels differ, the first at (0,0) holds 0x8020c040, "
        "expected 0x%08x (red and blue swapped)", V3D_CLEAR_COLOR);
    __ExpectSummary(expected);
    __ExpectJobRequest(1);
    __ExpectViews(2);
    __ExpectDeviceUses(__UsesAroundRender, 1);
    V3dProgramExpectReleases(g_releasesAfterSubmit, 7);
    __ExpectNothingLeft();
    V3dProgramFinish();

    // Every pixel counts, the last one too.
    __Start(V3dModelV71);
    g_test.Gpu = __GpuWritesAllButLastPixel;
    __Run(TEST_LONG_WAIT_NS);
    snprintf(expected, sizeof(expected),
        "v3d-clear: FAIL at compare: 1 of 4096 pixels differ, the first at (63,63) holds 0x00000000, "
        "expected 0x%08x", V3D_CLEAR_COLOR);
    __ExpectSummary(expected);
    __ExpectJobRequest(1);
    __ExpectViews(2);
    __ExpectDeviceUses(__UsesAroundRender, 1);
    V3dProgramExpectReleases(g_releasesAfterSubmit, 7);
    __ExpectNothingLeft();
    V3dProgramFinish();
}

static void
__JobFailsCase(void)
{
    __Start(V3dModelV42);
    V3dProgramHangNextJob();
    __Run(TEST_LONG_WAIT_NS);
    __ExpectFailure(V3dTestStepJob, g_test.Clear.Run.Result.Status);
    assert(g_test.Clear.Run.Result.Status != OS_EOK);
    assert(g_test.Clear.Run.Job == V3dTestJobEnded);
    assert(g_v3dProgram.Module.Model.PowerCycles == 1);
    assert(strncmp(g_test.Clear.Run.Result.Reason, "the job ended with error ", 25) == 0);
    __ExpectJobRequest(1);
    __ExpectViews(1);
    __ExpectDeviceUses(__UsesBegunAndEnded, 1);
    V3dProgramExpectReleases(g_releasesAfterSubmit, 7);
    __ExpectNothingLeft();
    V3dProgramFinish();
}

static void
__WaitTimesOutCase(void)
{
    __Start(V3dModelV71);
    V3dProgramHangNextJob();
    __Run(TEST_SHORT_WAIT_NS);
    __ExpectFailure(V3dTestStepWait, OS_ETIMEOUT);
    __ExpectSummary("v3d-clear: FAIL at wait: the job did not end within 100 ms");
    // The job was still running when the program let go: the driver ends it
    // with the reset, and then finishes the busy releases.
    assert(g_test.Clear.Run.Job == V3dTestJobPending);
    assert(g_v3dProgram.Module.Model.PowerCycles == 0);
    V3dProgramExpectReleases(g_releasesWhileJobRuns, 7);
    __ExpectNothingLeft();
    assert(g_v3dProgram.Module.Model.PowerCycles == 1);
    __ExpectJobRequest(1);
    __ExpectViews(1);
    __ExpectDeviceUses(__UsesBegunAndEnded, 1);
    V3dProgramFinish();
}

static void
__UnknownVersionCase(void)
{
    __Start(V3dModelV42);
    g_v3dProgram.Identity = V3dProgramIdentityVersion50;
    __Run(TEST_LONG_WAIT_NS);
    __ExpectFailure(V3dTestStepVersion, OS_ENOTSUPPORTED);
    __ExpectSummary("v3d-clear: FAIL at version: V3D 5.0 is neither 4.2 nor 7.1, no render list is known for it");
    assert(g_v3dProgram.Module.Model.Render.Starts == 0);
    V3dProgramExpectReleases(&g_releasesAfterSubmit[6], 1);
    assert(g_v3dProgram.Submits == 0 && g_v3dProgram.UseCount == 0);
    __ExpectViews(0);
    __ExpectNothingLeft();
    V3dProgramFinish();
}

/**
 * The session handle cannot be imported: the run fails at open-session, and
 * the program closes the session again, as it would outlive the program.
 */
static void
__HandleImportFailsCase(void)
{
    struct V3dProgramRelease release = { V3dProgramReleasedSession, OS_EOK };

    __Start(V3dModelV42);
    g_graphicsHandleHost.FailImport = OS_EOOM;
    __Run(TEST_LONG_WAIT_NS);
    __ExpectFailure(V3dTestStepOpenSession, OS_EOOM);
    V3dProgramExpectReleases(&release, 1);
    assert(g_graphicsHandleHost.LiveReferences == 0);
    __ExpectNothingLeft();
    V3dProgramFinish();
}

static void
__ExportFailsCase(void)
{
    __Start(V3dModelV42);
    g_graphicsShmHost.FailExport = true;
    __Run(TEST_LONG_WAIT_NS);
    g_graphicsShmHost.FailExport = false;
    __ExpectFailure(V3dTestStepWriteList, g_test.Clear.Run.Result.Status);
    assert(g_test.Clear.Run.Result.Status != OS_EOK);
    assert(g_v3dProgram.Module.Model.Render.Starts == 0);
    // Everything but the completion: the job was never submitted.
    V3dProgramExpectReleases(&g_releasesAfterSubmit[1], 6);
    assert(g_v3dProgram.Submits == 0 && g_v3dProgram.UseCount == 0);
    __ExpectViews(1);
    __ExpectNothingLeft();
    V3dProgramFinish();
}

static void
__CreateFailsCase(void)
{
    __Start(V3dModelV71);
    g_v3dProgram.FailBufferCreate = 1;
    __Run(TEST_LONG_WAIT_NS);
    __ExpectFailure(V3dTestStepCreateBuffers, g_test.Clear.Run.Result.Status);
    assert(g_test.Clear.Run.Result.Status != OS_EOK);
    // The context and the session: the first buffer was not created.
    V3dProgramExpectReleases(&g_releasesAfterSubmit[5], 2);
    __ExpectNothingLeft();
    V3dProgramFinish();
}

/**
 * The driver refuses the first mapping release. The run fails at the
 * release step, and the program still makes every release after it.
 */
static void
__ReleaseRefusedCase(void)
{
    struct V3dProgramRelease expected[TEST_MAX_RELEASES];

    __Start(V3dModelV42);
    g_test.Gpu = __GpuWritesClearColor;
    g_v3dProgram.RefusedRelease = V3dProgramReleasedMapping;
    __Run(TEST_LONG_WAIT_NS);
    __ExpectFailure(V3dTestStepRelease, OS_EUNKNOWN);
    memcpy(expected, g_releasesAfterSubmit, sizeof(g_releasesAfterSubmit));
    expected[1].Status = OS_EUNKNOWN;
    V3dProgramExpectReleases(expected, 7);
    __ExpectSummary("v3d-clear: FAIL at release: releasing the list mapping answered 1");
    __ExpectJobRequest(1);
    __ExpectViews(2);
    __ExpectDeviceUses(__UsesAroundRender, 1);
    __ExpectNothingLeft();
    V3dProgramFinish();
}

/**
 * Let each job of a run take a different time: the first job two render
 * ticks, job i of the measurement 2 + i ticks.
 */
static void
__VaryJobTimes(void)
{
    uint32_t i;

    for (i = 0; i < TEST_MAX_JOBS; i++) {
        struct V3dModelScript script = {
            .BinningTicks = 1,
            .RenderTicks = 2 + i,
            .BinningEnd = V3dModelEndsNormally,
            .RenderEnd = V3dModelEndsNormally
        };

        V3dModelAddScript(&g_v3dProgram.Module.Model, &script);
    }
}

/** Sort times, shortest first. */
static void
__SortTimes(
    _InOut_ uint64_t* times,
    _In_    uint32_t  count)
{
    uint32_t i;
    uint32_t j;

    for (i = 0; i < count; i++) {
        for (j = i + 1; j < count; j++) {
            if (times[j] < times[i]) {
                uint64_t moved = times[i];

                times[i] = times[j];
                times[j] = moved;
            }
        }
    }
}

/**
 * The releases of a run that timed the given number of jobs: the completion
 * of each timed job at once, and the run's own objects after the last.
 */
static void
__ExpectReleasesAfterTiming(
    _In_ uint32_t                timed,
    _In_ const struct V3dProgramRelease* own,
    _In_ uint32_t                ownCount)
{
    struct V3dProgramRelease expected[TEST_MAX_RELEASES];
    uint32_t         i;

    for (i = 0; i < timed; i++) {
        expected[i] = (struct V3dProgramRelease) { V3dProgramReleasedCompletion, OS_EOK };
    }
    memcpy(&expected[timed], own, ownCount * sizeof(own[0]));
    V3dProgramExpectReleases(expected, timed + ownCount);
}

/**
 * The measurement after a pass: 16 more jobs, each released before the next
 * one goes out, all with the accesses of the first, each with its device
 * uses around its render. The program reports the shortest, the median (the
 * mean of the two middle times of 16) and the longest of the times the test
 * saw, which all differ here. The clock moves inside each submit_cl call, so
 * a job time that starts after the call returned would come out shorter.
 * The time must start before the request goes out, because a job can end
 * before its submit reply is read.
 */
static void
__TimedJobsCase(
    _In_ enum V3dModelGpu gpu)
{
    const struct V3dTestTiming* timing = &g_test.Clear.Run.Timing;
    uint64_t                    times[V3D_CLEAR_TIMED_JOBS];
    uint32_t                    i;

    __Start(gpu);
    __VaryJobTimes();
    g_test.Gpu = __GpuWritesClearColor;
    g_test.TimedJobs = V3D_CLEAR_TIMED_JOBS;
    g_v3dProgram.SubmitClockStepNs = TEST_SUBMIT_CLOCK_STEP_NS;
    __Run(TEST_LONG_WAIT_NS);
    __ExpectSummary("v3d-clear: PASS");
    __ExpectRendered(gpu, TEST_MAX_JOBS);
    __ExpectStartedAtSubmit(TEST_MAX_JOBS);
    __ExpectJobRequest(TEST_MAX_JOBS);
    __ExpectViews(2);
    __ExpectDeviceUses(__UsesAroundRender, TEST_MAX_JOBS);
    __ExpectReleasesAfterTiming(V3D_CLEAR_TIMED_JOBS, g_releasesAfterSubmit, 7);

    assert(g_v3dProgram.Ended == TEST_MAX_JOBS);
    for (i = 0; i < V3D_CLEAR_TIMED_JOBS; i++) {
        times[i] = g_v3dProgram.EndedAt[i + 1] - g_v3dProgram.SentAt[i + 1];
    }
    __SortTimes(times, V3D_CLEAR_TIMED_JOBS);
    assert(times[0] < times[V3D_CLEAR_TIMED_JOBS - 1]);
    assert(times[0] > TEST_SUBMIT_CLOCK_STEP_NS);
    assert(timing->Count == V3D_CLEAR_TIMED_JOBS);
    assert(timing->ShortestNs == times[0]);
    assert(timing->MedianNs == (times[V3D_CLEAR_TIMED_JOBS / 2 - 1] + times[V3D_CLEAR_TIMED_JOBS / 2]) / 2);
    assert(timing->LongestNs == times[V3D_CLEAR_TIMED_JOBS - 1]);
    __ExpectNothingLeft();
    V3dProgramFinish();
}

/**
 * A timed job that the reset ends with an error, and one whose wait times
 * out: the measurement stops and reports no times, the verdict stays PASS,
 * and the release finishes. A timed job that still runs keeps the context
 * and the session busy until the driver ends it.
 */
static void
__TimedJobFailsCase(void)
{
    struct V3dModelScript normal = { .BinningTicks = 1, .RenderTicks = 2 };
    struct V3dModelScript hang = { .BinningTicks = 1, .RenderTicks = 2, .RenderEnd = V3dModelHangs };

    // The third timed job, the fourth job of the run, hangs.
    __Start(V3dModelV42);
    V3dModelAddScript(&g_v3dProgram.Module.Model, &normal);
    V3dModelAddScript(&g_v3dProgram.Module.Model, &normal);
    V3dModelAddScript(&g_v3dProgram.Module.Model, &normal);
    V3dModelAddScript(&g_v3dProgram.Module.Model, &hang);
    g_test.Gpu = __GpuWritesClearColor;
    g_test.TimedJobs = V3D_CLEAR_TIMED_JOBS;
    __Run(TEST_LONG_WAIT_NS);
    __ExpectSummary("v3d-clear: PASS");
    assert(g_test.Clear.Run.Timing.Count == 0);
    assert(g_v3dProgram.Module.Model.PowerCycles == 1);
    __ExpectJobRequest(4);
    __ExpectReleasesAfterTiming(3, g_releasesAfterSubmit, 7);
    __ExpectDeviceUses(__UsesBegunAndEnded, 4);
    __ExpectNothingLeft();
    V3dProgramFinish();

    // The first timed job hangs, and its wait times out before the reset.
    __Start(V3dModelV71);
    V3dModelAddScript(&g_v3dProgram.Module.Model, &normal);
    V3dModelAddScript(&g_v3dProgram.Module.Model, &hang);
    g_test.Gpu = __GpuWritesClearColor;
    g_test.TimedJobs = V3D_CLEAR_TIMED_JOBS;
    __Run(TEST_SHORT_WAIT_NS);
    __ExpectSummary("v3d-clear: PASS");
    assert(g_test.Clear.Run.Timing.Count == 0);
    assert(g_test.Clear.Run.Job == V3dTestJobPending);
    __ExpectJobRequest(2);
    __ExpectReleasesAfterTiming(1, g_releasesWhileJobRuns, 7);
    __ExpectNothingLeft();
    assert(g_v3dProgram.Module.Model.PowerCycles == 1);
    __ExpectDeviceUses(__UsesBegunAndEnded, 2);
    V3dProgramFinish();
}

/**
 * The context release answers OS_EBUSY after the job ended. Only a job that
 * still runs keeps a context busy, so this is a release failure.
 */
static void
__BusyAfterJobCase(void)
{
    struct V3dProgramRelease expected[TEST_MAX_RELEASES];

    __Start(V3dModelV71);
    g_test.Gpu = __GpuWritesClearColor;
    g_v3dProgram.RefusedRelease = V3dProgramReleasedContext;
    g_v3dProgram.RefusedStatus = OS_EBUSY;
    __Run(TEST_LONG_WAIT_NS);
    assert(g_test.Clear.Run.Job == V3dTestJobEnded);
    __ExpectFailure(V3dTestStepRelease, OS_EBUSY);
    assert(g_test.Clear.Run.ReleaseFailures == 1);
    memcpy(expected, g_releasesAfterSubmit, sizeof(g_releasesAfterSubmit));
    expected[5].Status = OS_EBUSY;
    V3dProgramExpectReleases(expected, 7);
    __ExpectSummary("v3d-clear: FAIL at release: releasing the context answered 10");
    __ExpectNothingLeft();
    V3dProgramFinish();
}

/**
 * The target mapping is answered with a GPU address that the lists cannot
 * use: 0, 4 GiB, and one where the 16 KiB target ends 4 KiB past 4 GiB.
 * Each fails at map-buffers, and the mapping that was made is released with
 * the rest. A target that ends exactly at 4 GiB passes the check, and the
 * run goes on to a comparison that fails, because the GPU wrote nothing.
 */
static void
__MappingAddressCase(void)
{
    static const uint64_t refused[] = { 0, UINT64_C(0x100000000), UINT64_C(0xFFFFD000) };
    static const struct V3dProgramRelease afterMapping[] = {
        { V3dProgramReleasedMapping, OS_EOK },
        { V3dProgramReleasedBuffer,  OS_EOK },
        { V3dProgramReleasedBuffer,  OS_EOK },
        { V3dProgramReleasedContext, OS_EOK },
        { V3dProgramReleasedSession, OS_EOK }
    };
    char     expected[V3D_TEST_REASON_BYTES + 64U];
    uint32_t i;

    for (i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        __Start(V3dModelV42);
        g_v3dProgram.ChangedMapping = 1;
        g_v3dProgram.ChangedAddress = refused[i];
        __Run(TEST_LONG_WAIT_NS);
        __ExpectFailure(V3dTestStepMapBuffers, OS_EINVALPARAMS);
        snprintf(expected, sizeof(expected), "v3d-clear: FAIL at map-buffers: the target mapping at 0x%llx does "
                 "not fit in 32 bit GPU addresses", (unsigned long long)refused[i]);
        __ExpectSummary(expected);
        V3dProgramExpectReleases(afterMapping, 5);
        assert(g_v3dProgram.Submits == 0);
        __ExpectNothingLeft();
        V3dProgramFinish();
    }

    __Start(V3dModelV42);
    g_v3dProgram.ChangedMapping = 1;
    g_v3dProgram.ChangedAddress = UINT64_C(0x100000000) - V3D_CLEAR_TARGET_BYTES;
    __Run(TEST_LONG_WAIT_NS);
    __ExpectFailure(V3dTestStepCompare, OS_EOK);
    assert(g_test.Clear.TargetAddress == UINT64_C(0x100000000) - V3D_CLEAR_TARGET_BYTES);
    V3dProgramExpectReleases(g_releasesAfterSubmit, 7);
    __ExpectNothingLeft();
    V3dProgramFinish();
}

/**
 * Feature bit 3 of get_device. The driver's device storage sets it, so the
 * program's two views make no CPU access call: each view is only mapped.
 * With the bit cleared in the answer, each view opens a session, begins and
 * ends CPU access once and closes the session, as before bit 3. The run
 * passes both ways, with the same views and device uses.
 */
static void
__ViewAccessCallsCase(
    _In_ enum V3dModelGpu gpu)
{
    const struct V3dProgramAccessCalls* calls = &g_v3dProgram.AccessCalls;

    __Start(gpu);
    g_test.Gpu = __GpuWritesClearColor;
    __Run(TEST_LONG_WAIT_NS);
    __ExpectSummary("v3d-clear: PASS");
    assert(g_test.Clear.Run.Views == V3dTestViewsAnyTime);
    assert(calls->Opens == 0 && calls->Begins == 0 && calls->Ends == 0 && calls->Closes == 0);
    __ExpectViews(2);
    __ExpectDeviceUses(__UsesAroundRender, 1);
    __ExpectNothingLeft();
    V3dProgramFinish();

    __Start(gpu);
    g_test.Gpu = __GpuWritesClearColor;
    g_v3dProgram.ViewsBit = V3dProgramViewsBitClear;
    __Run(TEST_LONG_WAIT_NS);
    __ExpectSummary("v3d-clear: PASS");
    assert(g_test.Clear.Run.Views == V3dTestViewsWithAccessCalls);
    assert(calls->Opens == 2 && calls->Begins == 2 && calls->Ends == 2 && calls->Closes == 2);
    __ExpectViews(2);
    __ExpectDeviceUses(__UsesAroundRender, 1);
    __ExpectNothingLeft();
    V3dProgramFinish();
}

int
main(void)
{
    __GpuWritesNothingCase(V3dModelV42);
    __GpuWritesNothingCase(V3dModelV71);
    __GpuWritesClearColorCase(V3dModelV42);
    __GpuWritesClearColorCase(V3dModelV71);
    __GpuWritesWrongPixelsCase();
    __JobFailsCase();
    __WaitTimesOutCase();
    __UnknownVersionCase();
    __HandleImportFailsCase();
    __ExportFailsCase();
    __CreateFailsCase();
    __ReleaseRefusedCase();
    __TimedJobsCase(V3dModelV42);
    __TimedJobsCase(V3dModelV71);
    __TimedJobFailsCase();
    __BusyAfterJobCase();
    __MappingAddressCase();
    __ViewAccessCallsCase(V3dModelV42);
    __ViewAccessCallsCase(V3dModelV71);
    puts("graphics v3d clear: the clear test program against the V3D module on V3D 4.2 and 7.1 reports PASS "
         "for a cleared target and the right failure for an untouched or wrong target, a failed job, a wait "
         "that timed out, an unknown version, a session handle that cannot be imported, a failed export, a failed buffer and a refused release, times 16 more "
         "jobs after a pass and keeps the PASS when a timed job fails, refuses a busy release after the job and a "
         "mapping outside 32 bit addresses, makes CPU access calls on its views only without feature bit 3, and "
         "leaves nothing behind");
    return 0;
}
