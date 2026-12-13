/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The reset test of the V3D board test (testing/target/v3dtest) against the
 * real driver, on the host. The test's steps (reset.c, the clear test's
 * steps it uses, and the shared test_run.c, test_calls.c, test_views.c) run
 * unchanged, as a client of the V3D module's graphics service over the host
 * transport, on the register model (see v3d_program_fixture.h).
 *
 * The register model runs command lists without reading them. A script of
 * the model makes the first job hang, as the hang list does on a board. A
 * stand-in for the GPU records what each render start was given and the list
 * buffer as the GPU reads it through the page table, and writes the clear
 * colour into the target for the clear job when the case asks for it.
 *
 * Cases, on V3D 4.2 and 7.1 where noted:
 * - The pass (4.2, 7.1): the hang check finds the hung job, the module
 *   power cycles the GPU once, the job ends with OS_ETIMEOUT, and the clear
 *   job after it renders with the same list mapping and the same page table
 *   entries. Both jobs started while the driver handled their submit_cl.
 *   The hung job names only the list buffer, so the target, which it does
 *   not write, carries no error into the clear job. Each job has one device
 *   use of each buffer it names, begun and ended. The two
 *   completions, the mappings, the buffers, the context and the session are
 *   released in that order, and nothing is left behind.
 * - The reset works on its third attempt (7.1): deviced's stand-in refuses
 *   the first two DeviceReset requests, and the test passes.
 * - The hung job ends without an error, because the GPU did not hang.
 * - The hung job ends with another error: a failed register write when the
 *   job starts makes the driver reset with OS_EDEVFAULT.
 * - No reset comes before the deadline: the job keeps moving, so the hang
 *   check never sees two equal readings. FAIL at hang, the job stays pending
 *   and the context and the session are busy until it ends.
 * - The clear after the reset leaves the target untouched: FAIL at compare.
 * - The reset fails for good: three refused DeviceReset requests put the
 *   library in Failed. The hung job never ends then, because nothing shows that the GPU
 *   stopped it (modules/graphics/v3d/README.md, "Reset"), so the test fails
 *   at the hang step and the clear job is never sent. This case runs last:
 *   a Failed module keeps its job and cannot be stopped.
 */
#include "v3d_program_fixture.h"
#include "shm_host.h"
#include <reset.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

// How long the test waits for the hung job and for the clear job, the same
// as the program on a board.
#define TEST_HANG_WAIT_NS (UINT64_C(5) * 1000000000U)
#define TEST_WAIT_NS      (UINT64_C(3) * 1000000000U)

// Nanoseconds in a millisecond and in a second.
#define TEST_NS_PER_MS UINT64_C(1000000)
#define TEST_NS_PER_S  UINT64_C(1000000000)

// Ticks of a job that keeps moving for 6 s, longer than the hang wait.
#define TEST_MOVING_TICKS 600U

// Failed resets in a row that put the library in Failed
// (GRAPHICS_V3D_MAX_RESET_ATTEMPTS in modules/graphics/v3d/hardware/private.h).
#define TEST_RESET_ATTEMPTS 3U

// Render starts the test keeps: the hung job and the clear job.
#define TEST_MAX_STARTS 2U

/** What the stand-in of the GPU writes into the target for the clear job. */
enum __GpuWrites {
    __GpuWritesNothing,
    __GpuWritesClearColor
};

/** The buffers of the program, as the device uses name them. */
enum __UseBuffer {
    __UseOfList,
    __UseOfTarget
};

/**
 * What one render start was given.
 * Start, End: The list the render executor was given.
 * ListPage: The page table entry of the list buffer's first GPU page.
 * List: The list buffer as the GPU read it through the page table.
 */
struct __RenderStart {
    uint32_t Start;
    uint32_t End;
    uint32_t ListPage;
    uint8_t  List[V3D_RESET_LIST_BYTES];
};

/**
 * The test.
 * Reset: The program's run.
 * Gpu: What the GPU stand-in writes for the clear job.
 * RenderStarts: Render starts the stand-in has seen.
 * Starts: What each render start was given.
 */
static struct {
    struct V3dReset      Reset;
    enum __GpuWrites     Gpu;
    uint32_t             RenderStarts;
    struct __RenderStart Starts[TEST_MAX_STARTS];
} g_test;

/////////////////////////////////////////////////////////////////////////////
// The GPU stand-in.

static void
__GpuWrite(
    _In_ uint32_t address,
    _In_ uint8_t  value)
{
    uint8_t* byte = V3dModelTranslate(&g_v3dProgram.Module.Model, address);

    assert(byte != NULL);
    *byte = value;
}

/**
 * Called after every worker step. On each render start it records what the
 * GPU was given, and on the clear job's start it writes the target as
 * chosen.
 */
static void
__GpuStandIn(void)
{
    const struct V3dModel* model = &g_v3dProgram.Module.Model;
    const struct V3dClear* clear = &g_test.Reset.Clear;
    struct __RenderStart*  start;
    uint32_t               i;

    if (model->Render.Starts == g_test.RenderStarts) {
        return;
    }
    g_test.RenderStarts = model->Render.Starts;
    assert(g_test.RenderStarts <= TEST_MAX_STARTS);
    start = &g_test.Starts[g_test.RenderStarts - 1U];
    start->Start = model->Render.Start;
    start->End = model->Render.End;
    start->ListPage = V3dModelEntry(model, clear->ListAddress);
    for (i = 0; i < V3D_RESET_LIST_BYTES; i++) {
        uint8_t* byte = V3dModelTranslate(model, clear->ListAddress + i);

        assert(byte != NULL);
        start->List[i] = *byte;
    }

    // Only the clear job, the second render start, draws.
    if (g_test.RenderStarts != 2 || g_test.Gpu == __GpuWritesNothing) {
        return;
    }
    for (i = 0; i < V3D_CLEAR_TARGET_BYTES; i++) {
        __GpuWrite(clear->TargetAddress + i, (uint8_t)(V3D_CLEAR_COLOR >> (8U * (i % 4U))));
    }
}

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
    const struct V3dClear* clear = &g_test.Reset.Clear;
    uint64_t               list;
    uint64_t               target;

    if (clear->ListAddress == 0 || clear->TargetAddress == 0 || model->TableBase == 0) {
        return false;
    }
    list = (uint64_t)(V3dModelEntry(model, clear->ListAddress) & MODEL_PTE_FRAME_MASK) << MODEL_PAGE_SHIFT;
    target = (uint64_t)(V3dModelEntry(model, clear->TargetAddress) & MODEL_PTE_FRAME_MASK) << MODEL_PAGE_SHIFT;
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
// Setup, run and checks.

static void
__Start(
    _In_ enum V3dModelGpu gpu)
{
    struct V3dProgramHooks hooks = { __GpuStandIn, __BufferAt };

    V3dProgramStart(gpu, &hooks);
    g_test.Gpu = __GpuWritesClearColor;
    g_test.RenderStarts = g_v3dProgram.Module.Model.Render.Starts;
    memset(g_test.Starts, 0, sizeof(g_test.Starts));
}

static void
__RunReset(
    _In_ const struct V3dTestTransport* transport)
{
    V3dResetRun(&g_test.Reset, transport, TEST_WAIT_NS, TEST_HANG_WAIT_NS);
}

static void
__Run(void)
{
    V3dProgramRun(__RunReset);
}

static void
__ExpectSummary(
    _In_ const char* expected)
{
    V3dProgramExpectSummary(&g_test.Reset.Clear.Run.Result, expected);
}

/** Makes the next job end after it moved for TEST_MOVING_TICKS ticks, without a hang. */
static void
__KeepNextJobMoving(void)
{
    struct V3dModelScript moving = {
        .BinningTicks = 1,
        .RenderTicks = TEST_MOVING_TICKS,
        .BinningEnd = V3dModelEndsNormally,
        .RenderEnd = V3dModelEndsNormally
    };

    V3dModelAddScript(&g_v3dProgram.Module.Model, &moving);
}

/** The time the program measured for the hung job, in whole milliseconds. */
static uint64_t
__HangMs(void)
{
    assert(g_v3dProgram.Ended >= 1);
    return (g_v3dProgram.EndedAt[0] - g_v3dProgram.SentAt[0]) / TEST_NS_PER_MS;
}

/**
 * The list buffer as the GPU read it: the clear test's image as
 * V3dClearBuildLists writes it, the hang list's NOP packets, and zero up to
 * the end.
 */
static void
__ExpectListSeen(
    _In_ const struct __RenderStart* start)
{
    const struct V3dClear* clear = &g_test.Reset.Clear;
    static struct V3dClearLists expected;
    uint32_t                    i;

    assert(V3dClearBuildLists(clear->Version, clear->ListAddress, clear->TargetAddress, V3D_CLEAR_COLOR,
        V3D_CLEAR_SUPERTILE_ONCE, &expected) == OS_EOK);
    assert(memcmp(start->List, expected.Bytes, V3D_CLEAR_LIST_BYTES) == 0);
    for (i = V3D_CLEAR_LIST_BYTES; i < V3D_RESET_LIST_BYTES; i++) {
        bool inHangList = i >= V3D_RESET_HANG_LIST_OFFSET &&
                          i < V3D_RESET_HANG_LIST_OFFSET + V3D_RESET_HANG_LIST_BYTES;

        assert(start->List[i] == (inHangList ? V3D_RESET_NOP_OPCODE : 0));
    }
}

/** The hung job's render start: the hang list, from its start to its end. */
static void
__ExpectHangStart(void)
{
    const struct V3dClear*               clear = &g_test.Reset.Clear;
    const struct V3dProgramSubmitAnswer* answer = &g_v3dProgram.Answers[0];

    assert(g_test.Starts[0].Start == clear->ListAddress + V3D_RESET_HANG_LIST_OFFSET);
    assert(g_test.Starts[0].End == clear->ListAddress + V3D_RESET_HANG_LIST_OFFSET + V3D_RESET_HANG_LIST_BYTES);
    __ExpectListSeen(&g_test.Starts[0]);

    // The job reached the GPU while the driver handled its submit_cl.
    assert(answer->Steps == 0 && answer->RenderStarts == 1 && answer->BinningStarts == 0);
}

/**
 * The clear job after the reset: the clear render list in the same list
 * mapping, the page table entry of the list buffer the same as before the
 * reset, and the same bytes seen through it. The job started at its submit.
 */
static void
__ExpectClearAfterReset(void)
{
    const struct V3dClear*               clear = &g_test.Reset.Clear;
    const struct V3dProgramSubmitAnswer* answer = &g_v3dProgram.Answers[1];

    assert(g_test.RenderStarts == 2);
    assert(g_test.Starts[1].Start == clear->ListAddress + V3D_CLEAR_RENDER_LIST_OFFSET);
    assert(g_test.Starts[1].End == clear->ListAddress + V3D_CLEAR_RENDER_LIST_OFFSET + clear->Lists.RenderLength);
    assert(g_test.Starts[1].ListPage == g_test.Starts[0].ListPage);
    __ExpectListSeen(&g_test.Starts[1]);
    assert(answer->Steps == 0 && answer->RenderStarts == 2 && answer->BinningStarts == 0);
}

/**
 * What the program asked for. The fixture keeps the last request. After one
 * job that is the hung job: the list mapping with Read, and nothing else.
 * After two it is the clear job: the list mapping with Read and the target
 * mapping with Write. The hung job's list is also checked through its render
 * start, and its one access through its device uses.
 */
static void
__ExpectJobRequests(
    _In_ uint32_t jobs)
{
    const struct V3dClear* clear = &g_test.Reset.Clear;

    assert(g_v3dProgram.Submits == jobs);
    assert(g_v3dProgram.Commands.Accesses_count == (jobs == 1 ? 1U : 2U));
    assert(V3dProgramSameObject(&g_v3dProgram.Accesses[0].Mapping, &clear->ListMapping));
    assert(g_v3dProgram.Accesses[0].Mode == 1U);
    if (jobs == 2) {
        assert(V3dProgramSameObject(&g_v3dProgram.Accesses[1].Mapping, &clear->TargetMapping));
        assert(g_v3dProgram.Accesses[1].Mode == 2U);
    }
}

/**
 * The hardware library began and ended one device use of the list buffer
 * for each job, and one of the target for each clear job. The hung job
 * names only the list buffer, so it never uses the target. Each use ended
 * before the next use of the same buffer began.
 */
static void
__ExpectDeviceUses(
    _In_ uint32_t listJobs,
    _In_ uint32_t targetJobs)
{
    uint32_t began[2] = { 0, 0 };
    uint32_t ended[2] = { 0, 0 };
    uint32_t i;

    for (i = 0; i < g_v3dProgram.UseCount; i++) {
        const struct V3dProgramUse* use = &g_v3dProgram.Uses[i];

        if (use->Event == V3dProgramUseBegan) {
            assert(ended[use->Buffer] == began[use->Buffer]);
            began[use->Buffer]++;
        } else {
            assert(began[use->Buffer] == ended[use->Buffer] + 1U);
            ended[use->Buffer]++;
        }
    }
    assert(began[__UseOfList] == listJobs && ended[__UseOfList] == listJobs);
    assert(began[__UseOfTarget] == targetJobs && ended[__UseOfTarget] == targetJobs);
}

/** The client views: the list buffer to write, and, after the clear job, the target to read. */
static void
__ExpectViews(
    _In_ uint32_t count)
{
    const struct V3dClear* clear = &g_test.Reset.Clear;

    assert(g_v3dProgram.ViewCount == count);
    assert(V3dProgramSameObject(&g_v3dProgram.Views[0].Buffer, &clear->List));
    assert(g_v3dProgram.Views[0].Access == CTT_GRAPHICSVIEWACCESS_READ_WRITE);
    if (count >= 2) {
        assert(V3dProgramSameObject(&g_v3dProgram.Views[1].Buffer, &clear->Target));
        assert(g_v3dProgram.Views[1].Access == CTT_GRAPHICSVIEWACCESS_READ);
    }
}

// The releases after both jobs, in the order the program must make them.
static const struct V3dProgramRelease g_releasesAfterBothJobs[] = {
    { V3dProgramReleasedCompletion, OS_EOK },
    { V3dProgramReleasedCompletion, OS_EOK },
    { V3dProgramReleasedMapping,    OS_EOK },
    { V3dProgramReleasedMapping,    OS_EOK },
    { V3dProgramReleasedBuffer,     OS_EOK },
    { V3dProgramReleasedBuffer,     OS_EOK },
    { V3dProgramReleasedContext,    OS_EOK },
    { V3dProgramReleasedSession,    OS_EOK }
};

// The releases after the hang step failed with the hung job ended.
static const struct V3dProgramRelease g_releasesAfterHang[] = {
    { V3dProgramReleasedCompletion, OS_EOK },
    { V3dProgramReleasedMapping,    OS_EOK },
    { V3dProgramReleasedMapping,    OS_EOK },
    { V3dProgramReleasedBuffer,     OS_EOK },
    { V3dProgramReleasedBuffer,     OS_EOK },
    { V3dProgramReleasedContext,    OS_EOK },
    { V3dProgramReleasedSession,    OS_EOK }
};

// The same while the hung job still runs: the context and the session are
// busy until it ends.
static const struct V3dProgramRelease g_releasesWhileHung[] = {
    { V3dProgramReleasedCompletion, OS_EOK },
    { V3dProgramReleasedMapping,    OS_EOK },
    { V3dProgramReleasedMapping,    OS_EOK },
    { V3dProgramReleasedBuffer,     OS_EOK },
    { V3dProgramReleasedBuffer,     OS_EOK },
    { V3dProgramReleasedContext,    OS_EBUSY },
    { V3dProgramReleasedSession,    OS_EBUSY }
};

/////////////////////////////////////////////////////////////////////////////
// The cases.

/**
 * Makes the first count DeviceReset requests to deviced's stand-in fail, as
 * a pm owner that refuses would.
 */
static void
__FailResets(
    _In_ uint32_t count)
{
    uint32_t i;

    for (i = 0; i < count; i++) {
        V3dModuleHostFailAt(V3dHostDeviceReset, i + 1U, OS_EDEVFAULT);
    }
}

/**
 * The pass. attempts is how many DeviceReset requests the reset takes: the
 * stand-in of deviced refuses all but the last one.
 */
static void
__PassCase(
    _In_ enum V3dModelGpu gpu,
    _In_ uint32_t         attempts)
{
    __Start(gpu);
    V3dProgramHangNextJob();
    __FailResets(attempts - 1U);
    __Run();
    __ExpectSummary("v3d-reset: PASS");
    assert(g_v3dModuleHost.Calls[V3dHostDeviceReset] == attempts);
    assert(g_v3dProgram.Module.Model.PowerCycles == 1);
    assert(g_test.Reset.HangResult == OS_ETIMEOUT);
    // Two looks of the hang check, 500 ms apart, come first.
    assert(g_test.Reset.HangNs >= TEST_NS_PER_S && g_test.Reset.HangNs < TEST_HANG_WAIT_NS);
    assert(g_test.Reset.HangNs == g_v3dProgram.EndedAt[0] - g_v3dProgram.SentAt[0]);
    assert(g_v3dProgram.Module.Model.Binning.Starts == 0 && g_v3dProgram.Module.Model.Render.Starts == 2);
    __ExpectHangStart();
    __ExpectClearAfterReset();
    __ExpectJobRequests(2);
    __ExpectDeviceUses(2, 1);
    __ExpectViews(2);
    assert(g_test.Reset.Clear.Run.Job == V3dTestJobEnded);
    V3dProgramExpectReleases(g_releasesAfterBothJobs, 8);
    V3dProgramExpectNothingLeft(&g_test.Reset.Clear.Run);
    V3dProgramFinish();
}

/** The GPU does not hang: the hung job ends without an error, and no reset comes. */
static void
__NoHangCase(void)
{
    char expected[V3D_TEST_REASON_BYTES + 64U];

    __Start(V3dModelV42);
    __Run();
    V3dProgramExpectFailure(&g_test.Reset.Clear.Run.Result, V3dTestStepHang, OS_EOK);
    snprintf(expected, sizeof(expected), "v3d-reset: FAIL at hang: the hang list ended without an error after "
             "%llu ms, the GPU did not hang", (unsigned long long)__HangMs());
    __ExpectSummary(expected);
    assert(g_v3dProgram.Module.Model.PowerCycles == 0);
    __ExpectHangStart();
    __ExpectJobRequests(1);
    __ExpectDeviceUses(1, 0);
    __ExpectViews(1);
    V3dProgramExpectReleases(g_releasesAfterHang, 7);
    V3dProgramExpectNothingLeft(&g_test.Reset.Clear.Run);
    V3dProgramFinish();
}

/**
 * The driver resets for another reason: the write of the render end
 * register fails when the job starts. The job ends with OS_EDEVFAULT after
 * the reset.
 */
static void
__OtherErrorCase(void)
{
    char expected[V3D_TEST_REASON_BYTES + 64U];

    __Start(V3dModelV71);
    g_v3dProgram.Module.Model.FailWriteBlock = V3dModelCore;
    g_v3dProgram.Module.Model.FailWriteOffset = MODEL_CLE_RENDER_END;
    g_v3dProgram.Module.Model.FailWrites = 1;
    __Run();
    V3dProgramExpectFailure(&g_test.Reset.Clear.Run.Result, V3dTestStepHang, OS_EDEVFAULT);
    snprintf(expected, sizeof(expected), "v3d-reset: FAIL at hang: the hung job ended with error %u after %llu ms, "
             "the hang check ends it with %u", OS_EDEVFAULT, (unsigned long long)__HangMs(), OS_ETIMEOUT);
    __ExpectSummary(expected);
    assert(g_v3dProgram.Module.Model.PowerCycles == 1);
    __ExpectJobRequests(1);
    __ExpectDeviceUses(1, 0);
    __ExpectViews(1);
    V3dProgramExpectReleases(g_releasesAfterHang, 7);
    V3dProgramExpectNothingLeft(&g_test.Reset.Clear.Run);
    V3dProgramFinish();
}

/**
 * The job keeps moving for longer than the hang wait, so the hang check
 * never sees it stand still and no reset comes. The job stays pending, and
 * the driver finishes the busy releases once it ended by itself.
 */
static void
__NoResetCase(void)
{
    __Start(V3dModelV42);
    __KeepNextJobMoving();
    __Run();
    V3dProgramExpectFailure(&g_test.Reset.Clear.Run.Result, V3dTestStepHang, OS_ETIMEOUT);
    __ExpectSummary("v3d-reset: FAIL at hang: the hung job did not end within 5000 ms, the driver did not "
                    "reset the GPU");
    // The wait used the hang deadline, not the shorter one of other jobs:
    // the clock moves only in worker steps, and they ran until it passed.
    assert(g_v3dProgram.Module.Now >= g_v3dProgram.SentAt[0] + TEST_HANG_WAIT_NS);
    assert(g_test.Reset.Clear.Run.Job == V3dTestJobPending);
    assert(g_v3dProgram.Module.Model.PowerCycles == 0);
    V3dProgramExpectReleases(g_releasesWhileHung, 7);
    V3dProgramExpectNothingLeft(&g_test.Reset.Clear.Run);
    assert(g_v3dProgram.Module.Model.PowerCycles == 0);
    __ExpectJobRequests(1);
    __ExpectDeviceUses(1, 0);
    __ExpectViews(1);
    V3dProgramFinish();
}

/** The clear job after the reset leaves the target as it was, all zero. */
static void
__ClearFailsAfterResetCase(void)
{
    char expected[V3D_TEST_REASON_BYTES + 64U];

    __Start(V3dModelV71);
    V3dProgramHangNextJob();
    g_test.Gpu = __GpuWritesNothing;
    __Run();
    V3dProgramExpectFailure(&g_test.Reset.Clear.Run.Result, V3dTestStepCompare, OS_EOK);
    snprintf(expected, sizeof(expected), "v3d-reset: FAIL at compare: 4096 of 4096 pixels differ, the first at "
             "(0,0) holds 0x00000000, expected 0x%08x", V3D_CLEAR_COLOR);
    __ExpectSummary(expected);
    assert(g_v3dProgram.Module.Model.PowerCycles == 1);
    __ExpectClearAfterReset();
    __ExpectJobRequests(2);
    __ExpectDeviceUses(2, 1);
    __ExpectViews(2);
    V3dProgramExpectReleases(g_releasesAfterBothJobs, 8);
    V3dProgramExpectNothingLeft(&g_test.Reset.Clear.Run);
    V3dProgramFinish();
}

/**
 * Every DeviceReset is refused, so after three attempts the library is Failed.
 * The hung job never ends, the hang step reports that no reset came, and the
 * clear job is never sent. The releases of the completion, the mappings and
 * the buffers are taken, the context and the session stay busy.
 */
static void
__ResetFailsForGoodCase(void)
{
    __Start(V3dModelV71);
    V3dProgramHangNextJob();
    __FailResets(TEST_RESET_ATTEMPTS);
    __Run();
    V3dProgramExpectFailure(&g_test.Reset.Clear.Run.Result, V3dTestStepHang, OS_ETIMEOUT);
    __ExpectSummary("v3d-reset: FAIL at hang: the hung job did not end within 5000 ms, the driver did not "
                    "reset the GPU");
    assert(g_v3dModuleHost.Calls[V3dHostDeviceReset] == TEST_RESET_ATTEMPTS);
    assert(g_v3dProgram.Module.Model.PowerCycles == 0);
    assert(GraphicsV3dBackendState(g_v3dProgram.Module.Device.Backend) == GraphicsV3dDeviceFailed);
    assert(g_test.Reset.Clear.Run.Job == V3dTestJobPending);
    assert(g_v3dProgram.Submits == 1 && g_test.RenderStarts == 1);
    V3dProgramExpectReleases(g_releasesWhileHung, 7);
    assert(g_test.Reset.Clear.Run.HeldCount == 0 && g_test.Reset.Clear.Run.ReleaseFailures == 0);
}

int
main(void)
{
    __PassCase(V3dModelV42, 1);
    __PassCase(V3dModelV71, 1);
    __PassCase(V3dModelV71, 3);
    __NoHangCase();
    __OtherErrorCase();
    __NoResetCase();
    __ClearFailsAfterResetCase();
    __ResetFailsForGoodCase();
    puts("graphics v3d reset: the reset test program against the V3D module on V3D 4.2 and 7.1 sees the hung job "
         "end with OS_ETIMEOUT after the reset and the clear job render on the same mappings, also after two "
         "refused resets, and reports the right failure for a job that does not hang, another error, no "
         "reset, a wrong clear after the reset and a reset that fails for good");
    return 0;
}
