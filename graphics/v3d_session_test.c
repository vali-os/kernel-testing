/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The session job tests of the V3D board test (testing/target/v3dtest,
 * session.c) against the real driver, on the host: the session clear test,
 * the write-while-busy test and the many-buffers test. Their steps and the
 * shared test_run.c, test_calls.c, test_views.c, clear.c and render_list.c
 * run unchanged, as a client of the V3D module's graphics service over the
 * host transport, on the register model (see v3d_program_fixture.h). The
 * driver is the real core, extension and hardware library, which offers
 * session jobs on its device storage.
 *
 * The register model runs command lists without rendering, so this test
 * plays the GPU's part: at each render start it finds the target whose list
 * the render executor was given, reads that list through the GPU's page
 * table, and writes the target's colour into the target only when the list
 * holds exactly the bytes the program builds for it. A list the program had
 * not written yet, or wrote for another target, leaves the target alone.
 *
 * Checked in every run that reached the GPU: the jobs were sent as session
 * jobs (Flags bit 0, no accesses), the hardware library took device uses only
 * of the list buffers, which the render lists name, and none of the targets,
 * the client views, the releases in reverse order, and that nothing is left.
 *
 * Cases:
 * - Session clear on V3D 4.2 and 7.1: PASS.
 * - Session clear with feature bit 9 hidden: FAIL at describe-gpu, saying
 *   that the driver offers list jobs only, before anything is created.
 * - Session clear where the GPU writes nothing: FAIL at compare.
 * - Write-while-busy on V3D 4.2 and 7.1: PASS. The second list's view was
 *   asked for while the first job was rendering, and every job ran its own
 *   list: eight times the first, once the second. The program logged no
 *   line from its first submit until it read the answer of the busy step,
 *   in this case and in each failing write-while-busy case below.
 * - Write-while-busy with a program so slow that the first jobs end before
 *   it writes the second list: FAIL at busy, nothing more is sent.
 * - Write-while-busy where the GPU writes the first colour into the second
 *   target: FAIL at compare, naming both colours.
 * - Write-while-busy where the third first job hangs and the driver's reset
 *   ends it with OS_ETIMEOUT, while the other first jobs and the second job
 *   end well: FAIL at job, naming the third first job. The first target
 *   still holds its colour from the other seven, so only that step sees it.
 * - Many-buffers on V3D 7.1: 65 buffers mapped, one more than the module's
 *   64 accesses, and PASS.
 * - Many-buffers when get_resource_limits answers 64 buffers: FAIL at
 *   limits, before a context or a buffer is created.
 */
#include "v3d_program_fixture.h"
#include <session.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

// The wait of the cases. The clear jobs end after a few worker steps.
#define TEST_WAIT_NS (UINT64_C(5) * 1000000000U)

// Access count of a job of the module (V3D_MAX_JOB_ACCESSES), and the
// buffers the many-buffers test maps then.
#define TEST_MAX_ACCESSES 64U
#define TEST_MANY_BUFFERS (TEST_MAX_ACCESSES + 1U)

// Worker steps before each view of the slow program: far more than eight
// clear jobs need.
#define TEST_SLOW_STEPS 200U

// How far the fixture's clock moves in one worker step: 10 ms, the period of
// the module's timer.
#define TEST_STEP_NS UINT64_C(10000000)

// How far the fixture's clock moves inside each submit call of the slow
// case: 250 us. With it the first and the last submit of the first jobs lie
// apart on the clock, so the test sees from which of them the program counts
// its times.
#define TEST_SUBMIT_STEP_NS (UINT64_C(250) * 1000U)

// The least supertile runs the write-while-busy test's first jobs must make.
// On a Compute Module 5 each clear job of one run had ended before the next
// submit was answered (2026-12-13), so the first jobs ended before the
// second list was written. Each first job must stay on the GPU far longer
// than a submit takes.
#define TEST_LEAST_BUSY_SUPERTILE_RUNS 100U

// The first job of the write-while-busy test that hangs in the hang case,
// counted from 1. The jobs before it get scripts that end normally.
#define TEST_HUNG_FIRST_JOB 3U

/** Which session test runs. */
enum __Test {
    __TestClear,
    __TestBusy,
    __TestMany
};

/** What the stand-in of the GPU writes into a target whose list it found. */
enum __GpuWrites {
    __GpuWritesNothing,
    __GpuWritesTargetColor,
    __GpuWritesFirstColor
};

/**
 * The test.
 * Clear, Busy, Many: The program's runs.
 * Which: The run that is going on.
 * Gpu: What the GPU stand-in writes.
 * RenderStarts: Render starts the stand-in has seen.
 * Rendered: Render starts that ran the list of each target, by target.
 * WrongLists: Render starts whose list did not hold what the program builds
 *             for its target.
 */
static struct {
    struct V3dSessionClear Clear;
    struct V3dSessionBusy  Busy;
    struct V3dSessionMany  Many;
    enum __Test            Which;
    enum __GpuWrites       Gpu;
    uint32_t               RenderStarts;
    uint32_t               Rendered[2];
    uint32_t               WrongLists;
} g_test;

/** The run that is going on. */
static struct V3dTestRun*
__Run(void)
{
    switch (g_test.Which) {
        case __TestClear: return &g_test.Clear.Run;
        case __TestBusy:  return &g_test.Busy.Run;
        case __TestMany:  return &g_test.Many.Run;
    }
    assert(0 && "no such test");
    return NULL;
}

/** The targets of the run that is going on, and the list encoding. */
static struct V3dSessionTarget*
__Targets(
    _Out_ uint32_t*             countOut,
    _Out_ enum V3dClearVersion* versionOut)
{
    switch (g_test.Which) {
        case __TestClear:
            *countOut = 1;
            *versionOut = g_test.Clear.Version;
            return &g_test.Clear.Target;
        case __TestBusy:
            *countOut = 2;
            *versionOut = g_test.Busy.Version;
            return g_test.Busy.Targets;
        case __TestMany:
            *countOut = 1;
            *versionOut = g_test.Many.Version;
            return &g_test.Many.Target;
    }
    assert(0 && "no such test");
    return NULL;
}

/////////////////////////////////////////////////////////////////////////////
// The GPU stand-in.

/**
 * How often the list of a target must run the supertile, as this test
 * expects it apart from the program: the first jobs of the write-while-busy
 * test repeat the tile V3D_SESSION_BUSY_SUPERTILE_RUNS times, every other
 * list runs it once.
 */
static uint32_t
__SupertileRunsOf(
    _In_ uint32_t target)
{
    if (g_test.Which == __TestBusy && target == 0) {
        return V3D_SESSION_BUSY_SUPERTILE_RUNS;
    }
    return V3D_CLEAR_SUPERTILE_ONCE;
}

/**
 * Whether the list buffer of a target holds, as the GPU reads it, the lists
 * this test expects for it: the target's colour, and the supertile run count
 * of __SupertileRunsOf.
 * @param renderLengthOut Receives the length of the expected render list.
 */
static bool
__ListIsTheTargets(
    _In_  const struct V3dSessionTarget* target,
    _In_  uint32_t                       index,
    _In_  enum V3dClearVersion           version,
    _Out_ uint32_t*                      renderLengthOut)
{
    static struct V3dClearLists expected;
    uint32_t                    i;

    assert(V3dClearBuildLists(version, target->ListAddress, target->TargetAddress, target->Color,
           __SupertileRunsOf(index), &expected) == OS_EOK);
    *renderLengthOut = expected.RenderLength;
    for (i = 0; i < V3D_CLEAR_LIST_BYTES; i++) {
        const uint8_t* byte = V3dModelTranslate(&g_v3dProgram.Module.Model, target->ListAddress + i);

        assert(byte != NULL);
        if (*byte != expected.Bytes[i]) {
            return false;
        }
    }
    return true;
}

/** Writes a colour into every pixel of a target through the GPU's page table. */
static void
__GpuFill(
    _In_ const struct V3dSessionTarget* target,
    _In_ uint32_t                       color)
{
    uint32_t offset;

    for (offset = 0; offset < V3D_CLEAR_TARGET_BYTES; offset++) {
        uint8_t* byte = V3dModelTranslate(&g_v3dProgram.Module.Model, target->TargetAddress + offset);

        assert(byte != NULL);
        *byte = (uint8_t)(color >> (8U * (offset % 4U)));
    }
}

/** Called after every worker step. On a new render start it runs the list it finds. */
static void
__GpuStandIn(void)
{
    const struct V3dModel*   model = &g_v3dProgram.Module.Model;
    struct V3dSessionTarget* targets;
    enum V3dClearVersion     version;
    uint32_t                 renderLength;
    uint32_t                 count;
    uint32_t                 i;

    if (model->Render.Starts == g_test.RenderStarts) {
        return;
    }
    // Each clear job renders for more than one step, so no start is missed.
    assert(model->Render.Starts == g_test.RenderStarts + 1U);
    g_test.RenderStarts = model->Render.Starts;
    targets = __Targets(&count, &version);
    for (i = 0; i < count; i++) {
        if (targets[i].ListAddress != 0 &&
            model->Render.Start == targets[i].ListAddress + V3D_CLEAR_RENDER_LIST_OFFSET) {
            break;
        }
    }
    assert(i < count);
    if (!__ListIsTheTargets(&targets[i], i, version, &renderLength)) {
        g_test.WrongLists++;
        return;
    }
    // The executor was given the whole render list, every supertile run of
    // it included.
    assert(model->Render.End == model->Render.Start + renderLength);
    g_test.Rendered[i]++;
    if (g_test.Gpu == __GpuWritesTargetColor) {
        __GpuFill(&targets[i], targets[i].Color);
    } else if (g_test.Gpu == __GpuWritesFirstColor) {
        __GpuFill(&targets[i], V3D_CLEAR_COLOR);
    }
}

/**
 * Which buffer a device page belongs to: target i is buffer 2 i, its list
 * buffer 2 i + 1. Only mapped buffers are known.
 */
static bool
__BufferAt(
    _In_  uint64_t  address,
    _Out_ uint32_t* bufferOut)
{
    const struct V3dModel*   model = &g_v3dProgram.Module.Model;
    struct V3dSessionTarget* targets;
    enum V3dClearVersion     version;
    uint32_t                 addresses[2];
    uint32_t                 count;
    uint32_t                 i;
    uint32_t                 j;

    if (model->TableBase == 0) {
        return false;
    }
    targets = __Targets(&count, &version);
    for (i = 0; i < count; i++) {
        addresses[0] = targets[i].TargetAddress;
        addresses[1] = targets[i].ListAddress;
        for (j = 0; j < 2; j++) {
            if (addresses[j] != 0 &&
                ((uint64_t)(V3dModelEntry(model, addresses[j]) & MODEL_PTE_FRAME_MASK) << MODEL_PAGE_SHIFT) ==
                    address) {
                *bufferOut = 2U * i + j;
                return true;
            }
        }
    }
    return false;
}

/////////////////////////////////////////////////////////////////////////////
// Setup, run and checks.

static void
__Start(
    _In_ enum V3dModelGpu gpu,
    _In_ enum __Test      which)
{
    struct V3dProgramHooks hooks = { __GpuStandIn, __BufferAt };

    V3dProgramStart(gpu, &hooks);
    g_test.Which = which;
    g_test.Gpu = __GpuWritesTargetColor;
    g_test.RenderStarts = g_v3dProgram.Module.Model.Render.Starts;
    memset(g_test.Rendered, 0, sizeof(g_test.Rendered));
    g_test.WrongLists = 0;
}

static void
__RunTest(
    _In_ const struct V3dTestTransport* transport)
{
    switch (g_test.Which) {
        case __TestClear:
            V3dSessionClearRun(&g_test.Clear, transport, TEST_WAIT_NS);
            break;
        case __TestBusy:
            V3dSessionBusyRun(&g_test.Busy, transport, TEST_WAIT_NS);
            break;
        case __TestMany:
            V3dSessionManyRun(&g_test.Many, transport, TEST_WAIT_NS);
            break;
    }
}

/** Every job was a session job: Flags bit 0 and no accesses. The fixture keeps the last one. */
static void
__ExpectSessionJobs(
    _In_ uint32_t jobs)
{
    assert(g_v3dProgram.Submits == jobs);
    assert(g_v3dProgram.Commands.Flags == 1U);
    assert(g_v3dProgram.Commands.Accesses_count == 0);
}

/**
 * The device uses: the given number of jobs on the list buffer of each
 * target, each use begun before its job's render start and ended after the
 * executor stopped, and none on a target. A session job names only the list
 * buffer, through its render list start and end.
 */
static void
__ExpectListUsesOnly(
    _In_ const uint32_t* jobs,
    _In_ uint32_t        targetCount)
{
    uint32_t began[4] = { 0 };
    uint32_t ended[4] = { 0 };
    uint32_t i;

    for (i = 0; i < g_v3dProgram.UseCount; i++) {
        const struct V3dProgramUse* use = &g_v3dProgram.Uses[i];

        assert(use->Buffer < 2U * targetCount && (use->Buffer % 2U) == 1U);
        if (use->Event == V3dProgramUseBegan) {
            assert(began[use->Buffer] == ended[use->Buffer]);
            began[use->Buffer]++;
        } else {
            assert(began[use->Buffer] == ended[use->Buffer] + 1U);
            assert(use->RenderState == V3dModelThreadIdle);
            ended[use->Buffer]++;
        }
    }
    for (i = 0; i < targetCount; i++) {
        assert(began[2U * i + 1U] == jobs[i] && ended[2U * i + 1U] == jobs[i]);
    }
}

/** A view the program asked for: its buffer and its access. */
static void
__ExpectView(
    _In_ uint32_t                            index,
    _In_ const struct ctt_graphicsobjectref* buffer,
    _In_ enum ctt_graphicsviewaccess         access)
{
    assert(index < g_v3dProgram.ViewCount);
    assert(V3dProgramSameObject(&g_v3dProgram.Views[index].Buffer, buffer));
    assert(g_v3dProgram.Views[index].Access == access);
}

/**
 * The releases of a run: completions, then for each target in reverse order
 * of creation its mappings and buffers as session.c creates them, then for
 * the many-buffers test the extra mappings and buffers, then the context and
 * the session.
 */
static void
__ExpectReleases(
    _In_ uint32_t completions,
    _In_ uint32_t targets,
    _In_ uint32_t extras)
{
    struct V3dProgramRelease expected[V3D_PROGRAM_MAX_RELEASES];
    uint32_t                 count = 0;
    uint32_t                 i;

    for (i = 0; i < completions; i++) {
        expected[count++] = (struct V3dProgramRelease) { V3dProgramReleasedCompletion, OS_EOK };
    }
    for (i = 0; i < 2U * targets; i++) {
        expected[count++] = (struct V3dProgramRelease) { V3dProgramReleasedMapping, OS_EOK };
    }
    for (i = 0; i < 2U * targets; i++) {
        expected[count++] = (struct V3dProgramRelease) { V3dProgramReleasedBuffer, OS_EOK };
    }
    for (i = 0; i < extras; i++) {
        expected[count++] = (struct V3dProgramRelease) { V3dProgramReleasedMapping, OS_EOK };
        expected[count++] = (struct V3dProgramRelease) { V3dProgramReleasedBuffer, OS_EOK };
    }
    expected[count++] = (struct V3dProgramRelease) { V3dProgramReleasedContext, OS_EOK };
    expected[count++] = (struct V3dProgramRelease) { V3dProgramReleasedSession, OS_EOK };
    V3dProgramExpectReleases(expected, count);
}

static void
__Finish(void)
{
    V3dProgramExpectNothingLeft(__Run());
    V3dProgramFinish();
}

/////////////////////////////////////////////////////////////////////////////
// The session clear test.

static void
__ClearPasses(
    _In_ enum V3dModelGpu gpu)
{
    const uint32_t jobs[] = { 1 };

    __Start(gpu, __TestClear);
    V3dProgramRun(__RunTest);
    V3dProgramExpectSummary(&g_test.Clear.Run.Result, "v3d-session-clear: PASS");
    assert(g_test.Clear.Version == (gpu == V3dModelV71 ? V3dClearVersion71 : V3dClearVersion42));
    __ExpectSessionJobs(1);
    assert(g_test.Rendered[0] == 1 && g_test.WrongLists == 0);
    __ExpectListUsesOnly(jobs, 1);
    assert(g_v3dProgram.ViewCount == 2);
    __ExpectView(0, &g_test.Clear.Target.List, CTT_GRAPHICSVIEWACCESS_READ_WRITE);
    __ExpectView(1, &g_test.Clear.Target.Target, CTT_GRAPHICSVIEWACCESS_READ);
    __ExpectReleases(1, 1, 0);
    __Finish();
}

/** A driver without feature bit 9: nothing is created, and the reason says why. */
static void
__ClearListJobsOnly(void)
{
    static const struct V3dProgramRelease expected[] = { { V3dProgramReleasedSession, OS_EOK } };

    __Start(V3dModelV42, __TestClear);
    g_v3dProgram.Features = V3dProgramFeaturesListJobsOnly;
    V3dProgramRun(__RunTest);
    V3dProgramExpectFailure(&g_test.Clear.Run.Result, V3dTestStepDescribeGpu, OS_ENOTSUPPORTED);
    V3dProgramExpectSummary(&g_test.Clear.Run.Result, "v3d-session-clear: FAIL at describe-gpu: feature bit 9 is "
        "clear (features 0x1), the driver offers list jobs only");
    assert(g_v3dProgram.BufferCreates == 0 && g_v3dProgram.Submits == 0);
    V3dProgramExpectReleases(expected, 1);
    __Finish();
}

static void
__ClearGpuWritesNothing(void)
{
    char expected[V3D_TEST_REASON_BYTES + 64U];

    __Start(V3dModelV71, __TestClear);
    g_test.Gpu = __GpuWritesNothing;
    V3dProgramRun(__RunTest);
    snprintf(expected, sizeof(expected), "v3d-session-clear: FAIL at compare: 4096 of 4096 pixels differ, the "
             "first at (0,0) holds 0x00000000, expected 0x%08x", V3D_CLEAR_COLOR);
    V3dProgramExpectSummary(&g_test.Clear.Run.Result, expected);
    assert(g_test.Rendered[0] == 1);
    __ExpectReleases(1, 1, 0);
    __Finish();
}

/////////////////////////////////////////////////////////////////////////////
// The write-while-busy test.

/**
 * The quiet window of the write-while-busy test: the program logged no line
 * from its first submit_cl until it read the answer to the busy step's wait.
 * On a Raspberry Pi 4 two lines there took 28.8 ms, longer than the first
 * jobs ran (2026-12-13).
 */
static void
__ExpectQuietWindow(void)
{
    assert(g_v3dProgram.Window == V3dProgramWindowClosed);
    assert(g_v3dProgram.LinesInWindow == 0);
}

static void
__BusyPasses(
    _In_ enum V3dModelGpu gpu)
{
    const struct V3dSessionBusy* busy = &g_test.Busy;
    const uint32_t               jobs[] = { V3D_SESSION_BUSY_JOBS, 1 };

    __Start(gpu, __TestBusy);
    V3dProgramRun(__RunTest);
    V3dProgramExpectSummary(&busy->Run.Result, "v3d-session-write-while-busy: PASS");
    __ExpectSessionJobs(V3D_SESSION_BUSY_JOBS + 1U);
    assert(busy->FirstJobCount == V3D_SESSION_BUSY_JOBS);
    // The first jobs repeat their tile often enough to stay on the GPU. The
    // stand-in checked that each ran that many runs (__SupertileRunsOf).
    assert(V3D_SESSION_BUSY_SUPERTILE_RUNS >= TEST_LEAST_BUSY_SUPERTILE_RUNS);
    assert(busy->Targets[0].SupertileRuns == V3D_SESSION_BUSY_SUPERTILE_RUNS);
    assert(busy->FirstSubmitAt != 0 && busy->FirstSubmitAt <= busy->Run.SubmittedAt);
    // Every job ran its own list. The last one ran the second list.
    assert(g_test.Rendered[0] == V3D_SESSION_BUSY_JOBS && g_test.Rendered[1] == 1 && g_test.WrongLists == 0);
    assert(g_v3dProgram.Module.Model.Render.Start == busy->Targets[1].ListAddress + V3D_CLEAR_RENDER_LIST_OFFSET);
    __ExpectListUsesOnly(jobs, 2);

    // The first list before any job, the second list while the first job
    // rendered, then both targets.
    assert(g_v3dProgram.ViewCount == 4);
    __ExpectView(0, &busy->Targets[0].List, CTT_GRAPHICSVIEWACCESS_READ_WRITE);
    assert(g_v3dProgram.Views[0].RenderStarts == 0);
    __ExpectView(1, &busy->Targets[1].List, CTT_GRAPHICSVIEWACCESS_READ_WRITE);
    assert(g_v3dProgram.Views[1].RenderStarts == 1 && g_v3dProgram.Views[1].RenderState == V3dModelThreadRunning);
    __ExpectView(2, &busy->Targets[0].Target, CTT_GRAPHICSVIEWACCESS_READ);
    __ExpectView(3, &busy->Targets[1].Target, CTT_GRAPHICSVIEWACCESS_READ);
    __ExpectQuietWindow();
    __ExpectReleases(V3D_SESSION_BUSY_JOBS + 1U, 2, 0);
    __Finish();
}

/** The first jobs end before the slow program writes the second list: FAIL at busy. */
static void
__BusyTooSlow(void)
{
    char expected[V3D_TEST_REASON_BYTES + 64U];

    __Start(V3dModelV42, __TestBusy);
    g_v3dProgram.StepsBeforeExport = TEST_SLOW_STEPS;
    g_v3dProgram.SubmitClockStepNs = TEST_SUBMIT_STEP_NS;
    V3dProgramRun(__RunTest);
    V3dProgramExpectFailure(&g_test.Busy.Run.Result, V3dTestStepBusy, OS_EOK);
    // The clock moves inside each submit and in worker steps. The time from
    // the first submit to the busy step is therefore the step of every first
    // submit, the first one included, and the second view's worker steps.
    snprintf(expected, sizeof(expected), "v3d-session-write-while-busy: FAIL at busy: all %u first jobs had ended "
             "before the second list was written, %llu us after the first submit, so this run wrote nothing while "
             "the GPU was busy", V3D_SESSION_BUSY_JOBS,
             (unsigned long long)((V3D_SESSION_BUSY_JOBS * TEST_SUBMIT_STEP_NS + TEST_SLOW_STEPS * TEST_STEP_NS) /
                                  1000U));
    V3dProgramExpectSummary(&g_test.Busy.Run.Result, expected);
    assert(g_v3dProgram.Submits == V3D_SESSION_BUSY_JOBS);
    assert(g_test.Rendered[0] == V3D_SESSION_BUSY_JOBS && g_test.Rendered[1] == 0);
    __ExpectQuietWindow();
    __ExpectReleases(V3D_SESSION_BUSY_JOBS, 2, 0);
    __Finish();
}

/** The GPU writes the first colour into the second target: FAIL at compare. */
static void
__BusyWrongColor(void)
{
    char expected[V3D_TEST_REASON_BYTES + 64U];

    __Start(V3dModelV71, __TestBusy);
    g_test.Gpu = __GpuWritesFirstColor;
    V3dProgramRun(__RunTest);
    snprintf(expected, sizeof(expected), "v3d-session-write-while-busy: FAIL at compare: 4096 of 4096 pixels "
             "differ, the first at (0,0) holds 0x%08x, expected 0x%08x", V3D_CLEAR_COLOR, V3D_SESSION_SECOND_COLOR);
    V3dProgramExpectSummary(&g_test.Busy.Run.Result, expected);
    // The first target was compared and passed. The second target's read
    // back was the last view.
    assert(g_v3dProgram.ViewCount == 4);
    __ExpectQuietWindow();
    __ExpectReleases(V3D_SESSION_BUSY_JOBS + 1U, 2, 0);
    __Finish();
}

/**
 * The third first job hangs, and the driver's hang check resets the GPU and
 * ends it with OS_ETIMEOUT. The other first jobs and the second job end
 * without an error, and both targets hold their colours, so only the check
 * of every first job's result fails the run: FAIL at job, naming the job.
 */
static void
__BusyFirstJobFails(void)
{
    struct V3dModelScript normal = { .BinningTicks = 2, .RenderTicks = 2 };
    char                  expected[V3D_TEST_REASON_BYTES + 64U];
    uint32_t              i;

    __Start(V3dModelV42, __TestBusy);
    for (i = 1; i < TEST_HUNG_FIRST_JOB; i++) {
        V3dModelAddScript(&g_v3dProgram.Module.Model, &normal);
    }
    V3dProgramHangNextJob();
    V3dProgramRun(__RunTest);
    V3dProgramExpectFailure(&g_test.Busy.Run.Result, V3dTestStepJob, OS_ETIMEOUT);
    snprintf(expected, sizeof(expected), "v3d-session-write-while-busy: FAIL at job: first job %u ended with "
             "error %u", TEST_HUNG_FIRST_JOB, (uint32_t)OS_ETIMEOUT);
    V3dProgramExpectSummary(&g_test.Busy.Run.Result, expected);
    assert(g_v3dProgram.Module.Model.PowerCycles == 1);
    // Every job ran its own list, the hung one included, and the second job
    // ended well: the wait step passed before the first jobs were checked.
    __ExpectSessionJobs(V3D_SESSION_BUSY_JOBS + 1U);
    assert(g_test.Rendered[0] == V3D_SESSION_BUSY_JOBS && g_test.Rendered[1] == 1 && g_test.WrongLists == 0);
    assert(g_test.Busy.Run.Job == V3dTestJobEnded);
    // The targets were not read back.
    assert(g_v3dProgram.ViewCount == 2);
    __ExpectQuietWindow();
    __ExpectReleases(V3D_SESSION_BUSY_JOBS + 1U, 2, 0);
    __Finish();
}

/////////////////////////////////////////////////////////////////////////////
// The many-buffers test.

static void
__ManyPasses(void)
{
    const uint32_t jobs[] = { 1 };

    __Start(V3dModelV71, __TestMany);
    V3dProgramRun(__RunTest);
    V3dProgramExpectSummary(&g_test.Many.Run.Result, "v3d-session-many-buffers: PASS");
    assert(g_test.Many.JobLimits.MaxAccesses == TEST_MAX_ACCESSES);
    assert(g_test.Many.BufferCount == TEST_MANY_BUFFERS);
    assert(g_v3dProgram.BufferCreates == TEST_MANY_BUFFERS && g_v3dProgram.MappingReplies == TEST_MANY_BUFFERS);
    __ExpectSessionJobs(1);
    assert(g_test.Rendered[0] == 1 && g_test.WrongLists == 0);
    __ExpectListUsesOnly(jobs, 1);
    __ExpectReleases(1, 1, TEST_MANY_BUFFERS - 2U);
    __Finish();
}

/** The session limit is one buffer short: FAIL at limits, before anything is created. */
static void
__ManyTooFewBuffers(void)
{
    static const struct V3dProgramRelease expected[] = { { V3dProgramReleasedSession, OS_EOK } };

    __Start(V3dModelV42, __TestMany);
    g_v3dProgram.MaxBuffersAnswer = TEST_MAX_ACCESSES;
    V3dProgramRun(__RunTest);
    V3dProgramExpectFailure(&g_test.Many.Run.Result, V3dTestStepLimits, OS_ENOTSUPPORTED);
    V3dProgramExpectSummary(&g_test.Many.Run.Result, "v3d-session-many-buffers: FAIL at limits: the test needs 65 "
        "buffers of 282624 bytes in all, a session may hold 64 buffers of 1073741824 bytes");
    assert(g_v3dProgram.BufferCreates == 0);
    V3dProgramExpectReleases(expected, 1);
    __Finish();
}

int
main(void)
{
    __ClearPasses(V3dModelV42);
    __ClearPasses(V3dModelV71);
    __ClearListJobsOnly();
    __ClearGpuWritesNothing();
    __BusyPasses(V3dModelV42);
    __BusyPasses(V3dModelV71);
    __BusyTooSlow();
    __BusyWrongColor();
    __BusyFirstJobFails();
    __ManyPasses();
    __ManyTooFewBuffers();
    puts("graphics v3d session: the session clear, write-while-busy and many-buffers tests of the board test "
         "program against the V3D module send session jobs, pass on V3D 4.2 and 7.1, and fail at the right step "
         "without feature bit 9, without a picture, when the program is too slow, with the wrong colour, with "
         "a failed first job and with too few buffers");
    return 0;
}
