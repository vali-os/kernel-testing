/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Hangs and resets of the V3D hardware library on the register model: the
 * hang check and its timing, a slow job that is not a hang, the reset
 * sequence on V3D 4.2 and 7.1 register by register, what the library does
 * and does not do while it resets, a missed register deadline, failed
 * resets that the next attempt repairs, and three failed attempts in a row
 * that put the device in Failed. Some checks read private state of the
 * library (private.h).
 */
#include "v3d_hardware_fixture.h"
#include "../../modules/graphics/v3d/hardware/private.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

// 500 ms, the period of the hang check, in fixture steps.
#define TEST_HANG_PERIOD_STEPS 50U

/** Submit the scene job of client 0 with a script. */
static void
__Submit(
    _InOut_ struct V3dHwFixture*           fixture,
    _In_    const struct GraphicsV3dScene* scene,
    _In_    uint64_t                       requestId,
    _In_    const struct V3dModelScript*   script,
    _Out_   struct GraphicsObjectRef*      completion)
{
    struct GraphicsV3dTestJob job;

    if (script != NULL) {
        V3dModelAddScript(&fixture->Model, script);
    }
    // Alternate contexts, so jobs do not wait for each other by context.
    GraphicsV3dTestSceneJob(scene, requestId, &fixture->Clients[0].Contexts[(requestId - 1) % 2], &job);
    assert(V3dHwSubmit(fixture, 0, &job, completion) == OS_EOK);
}

/** The register values of a scene job of client 0. */
static struct GraphicsV3dHardwareJob
__SceneAddresses(
    _In_    struct V3dHwFixture*           fixture,
    _In_    const struct GraphicsV3dScene* scene)
{
    struct GraphicsV3dHardwareJob job;
    uint32_t                      commands = V3dHwAddress(fixture, 0, &scene->Commands);

    memset(&job, 0, sizeof(job));
    job.Binning.Start = commands;
    job.Binning.End = commands + GRAPHICS_V3D_SCENE_LIST_BYTES;
    job.Rendering.Start = commands + GRAPHICS_V3D_SCENE_RENDERING;
    job.Rendering.End = commands + GRAPHICS_V3D_SCENE_RENDERING + GRAPHICS_V3D_SCENE_LIST_BYTES;
    job.TileAllocation.Address = V3dHwAddress(fixture, 0, &scene->TileAllocation);
    job.TileAllocation.Length = GRAPHICS_V3D_SCENE_BYTES;
    job.TileState.Address = V3dHwAddress(fixture, 0, &scene->TileState);
    job.TileState.Length = GRAPHICS_V3D_SCENE_BYTES;
    return job;
}

/**
 * Advance only through the interrupt entry point, one model tick and 10 ms
 * at a time, until the device leaves Running. No timer call, so a reset
 * stops before its power cycle.
 * @return The number of steps.
 */
static uint32_t
__RunUntilReset(
    _InOut_ struct V3dHwFixture* fixture,
    _In_    uint32_t             limit)
{
    uint32_t steps;

    for (steps = 0; GraphicsV3dBackendState(fixture->Backend) == GraphicsV3dDeviceRunning; steps++) {
        assert(steps < limit);
        V3dModelTick(&fixture->Model);
        fixture->Now += V3D_HW_STEP_NS;
        V3dHwDeliver(fixture);
    }
    return steps;
}

/**
 * A hung binner: the hang check looks every 500 ms and resets after two
 * looks with the same addresses, not before. While the reset waits for the
 * timer, nothing touches the GPU, but Bind writes the page table and Start
 * queues. The power cycle runs from the timer only, the GPU is programmed
 * again register by register, the hung job ends with OS_ETIMEOUT and the
 * queued job runs.
 */
static void
__HangAndReset42(void)
{
    struct V3dHwFixture      fixture;
    struct GraphicsV3dScene  scenes[2];
    struct GraphicsObjectRef hung;
    struct GraphicsObjectRef next;
    struct GraphicsObjectRef buffer;
    struct GraphicsObjectRef mapping;
    struct V3dModelScript    script = { .BinningTicks = 2, .RenderTicks = 2, .BinningEnd = V3dModelHangs };
    struct V3dModelWrite          expected[24];
    struct GraphicsV3dHardwareJob addresses;
    uint32_t                      steps;
    uint32_t                      mark;
    uint32_t                      count;
    uint32_t                      address;

    V3dHwStart(&fixture, V3dModelV42);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 1, &scenes[0]);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 5, &scenes[1]);
    __Submit(&fixture, &scenes[0], 1, &script, &hung);
    assert(GraphicsServiceProgress(fixture.Service, fixture.Now) == OS_EOK);
    assert(fixture.Model.Binning.State == V3dModelThreadRunning);

    // Two looks, 500 ms apart, after the first 500 ms.
    steps = __RunUntilReset(&fixture, 3 * TEST_HANG_PERIOD_STEPS);
    assert(steps >= 2 * TEST_HANG_PERIOD_STEPS && steps <= 2 * TEST_HANG_PERIOD_STEPS + 2);
    assert(GraphicsV3dBackendState(fixture.Backend) == GraphicsV3dDeviceResetting);
    assert(fixture.Backend->Reset.Step == GraphicsV3dResetPowerCycle);
    mark = fixture.Model.WriteCount;

    // While it resets: core progress, Bind and Start touch no register.
    __Submit(&fixture, &scenes[1], 2, NULL, &next);
    assert(GraphicsServiceProgress(fixture.Service, fixture.Now) == OS_EOK);
    assert(V3dHwQueued(&fixture) == 2);
    buffer = GraphicsTestCreateBuffer(fixture.Service, &fixture.Clients[1], 1, 4096, 9);
    mapping = GraphicsTestMapBuffer(fixture.Service, &fixture.Clients[1], 1, &buffer);
    address = V3dHwAddress(&fixture, 1, &mapping);
    assert(fixture.Backend->Entries[address / 4096] & MODEL_PTE_VALID);
    V3dHwDeliver(&fixture);
    assert(fixture.Model.WriteCount == mark && fixture.Model.PowerCycles == 0);

    // The timer runs the power cycle and the programming.
    fixture.Now += V3D_HW_STEP_NS;
    GraphicsV3dBackendTimer(fixture.Backend, fixture.Now);
    assert(fixture.Model.PowerCycles == 1);
    assert(GraphicsV3dBackendState(fixture.Backend) == GraphicsV3dDeviceRunning);
    count = V3dHwProgramWrites(&fixture, expected);
    count += V3dHwFlushWrites(&expected[count]);
    // The queued job starts right after the flush.
    addresses = __SceneAddresses(&fixture, &scenes[1]);
    count += V3dHwBinningWrites(&addresses, &expected[count]);
    V3dModelExpectWrites(&fixture.Model, mark, expected, count);
    assert(fixture.Model.CoreMask == ~MODEL_CORE_INTERRUPTS && fixture.Model.HubMask == ~MODEL_HUB_INTERRUPTS);

    assert(V3dHwWait(&fixture, 0, &hung, 4) == OS_ETIMEOUT);
    assert(V3dHwWait(&fixture, 0, &next, 16) == OS_EOK);
    assert(fixture.Model.PowerCycles == 1);
    assert(g_graphicsDmaHost.ActiveUses == 1);
    // The mapping made during the reset is in the GPU's view of the table.
    assert(V3dModelTranslate(&fixture.Model, address) != NULL);
    V3dHwStop(&fixture);
}

/**
 * Jobs that run longer than the hang period but move are not hangs: one
 * whose executors move their current address, through binning and through
 * rendering, one whose executors move only their return address, and one
 * whose executors move only their current address.
 */
static void
__SlowJobs(void)
{
    struct V3dHwFixture      fixture;
    struct GraphicsV3dScene  scenes[2];
    struct GraphicsObjectRef completion;
    struct V3dModelScript    script = {
        .BinningTicks = 3 * TEST_HANG_PERIOD_STEPS, .RenderTicks = 3 * TEST_HANG_PERIOD_STEPS
    };

    V3dHwStart(&fixture, V3dModelV42);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 1, &scenes[0]);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 5, &scenes[1]);
    __Submit(&fixture, &scenes[0], 1, &script, &completion);
    assert(V3dHwWait(&fixture, 0, &completion, 7 * TEST_HANG_PERIOD_STEPS) == OS_EOK);
    script.Motion = V3dModelMovesReturnOnly;
    __Submit(&fixture, &scenes[1], 2, &script, &completion);
    assert(V3dHwWait(&fixture, 0, &completion, 7 * TEST_HANG_PERIOD_STEPS) == OS_EOK);
    script.Motion = V3dModelMovesCurrentOnly;
    __Submit(&fixture, &scenes[0], 3, &script, &completion);
    assert(V3dHwWait(&fixture, 0, &completion, 7 * TEST_HANG_PERIOD_STEPS) == OS_EOK);
    assert(fixture.Model.PowerCycles == 0);
    V3dHwStop(&fixture);
}

/**
 * Two identical jobs one after the other, in the same job record: the
 * second job's first look sees the same addresses as the first job's last
 * look. The first look of a job only records, so neither job is reset.
 */
static void
__IdenticalJobs(void)
{
    struct V3dHwFixture          fixture;
    struct GraphicsV3dScene      scene;
    struct GraphicsObjectRef     completion;
    struct V3dModelScript        script = {
        .BinningTicks = TEST_HANG_PERIOD_STEPS + TEST_HANG_PERIOD_STEPS / 2, .RenderTicks = 2
    };
    const struct GraphicsV3dJob* record;
    uint32_t                     lastCurrent;
    uint32_t                     i;

    V3dHwStart(&fixture, V3dModelV42);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 1, &scene);
    __Submit(&fixture, &scene, 1, &script, &completion);
    assert(GraphicsServiceProgress(fixture.Service, fixture.Now) == OS_EOK);
    record = fixture.Backend->QueueHead;
    // Run to the first look of the hang check (private), which records.
    for (i = 0; record->Hang.Readings == 0; i++) {
        assert(i < 2 * TEST_HANG_PERIOD_STEPS);
        V3dHwSteps(&fixture, 1);
    }
    assert(record->Step == GraphicsV3dJobBinning);
    lastCurrent = record->Hang.Current;
    assert(V3dHwWait(&fixture, 0, &completion, 4 * TEST_HANG_PERIOD_STEPS) == OS_EOK);
    assert(GraphicsCompletionRelease(fixture.Service, &fixture.Clients[0].Caller,
        &fixture.Clients[0].Session, &completion) == OS_EOK);
    assert(GraphicsServiceProgress(fixture.Service, fixture.Now) == OS_EOK);
    assert(V3dHwLiveJobs(&fixture) == 0);

    // The same lists again, on the same context, which take the same record.
    __Submit(&fixture, &scene, 3, &script, &completion);
    assert(GraphicsServiceProgress(fixture.Service, fixture.Now) == OS_EOK);
    assert(fixture.Backend->QueueHead == record);
    for (i = 0; record->Hang.Readings == 0; i++) {
        assert(i < 2 * TEST_HANG_PERIOD_STEPS);
        V3dHwSteps(&fixture, 1);
    }
    // The first look of the second job read what the first job's look read.
    assert(record->Step == GraphicsV3dJobBinning && record->Hang.Current == lastCurrent);
    assert(V3dHwWait(&fixture, 0, &completion, 4 * TEST_HANG_PERIOD_STEPS) == OS_EOK);
    assert(fixture.Model.PowerCycles == 0);
    V3dHwStop(&fixture);
}

/**
 * The reset of V3D 7.1, register by register: isolate through the sms reset
 * path and wait, power cycle, clear the power off state and wait, program,
 * flush. A hung render executor is found the same way as a hung binner.
 */
static void
__Reset71(void)
{
    struct V3dHwFixture      fixture;
    struct GraphicsV3dScene  scene;
    struct GraphicsObjectRef completion;
    struct V3dModelScript    script = { .BinningTicks = 2, .RenderTicks = 2, .RenderEnd = V3dModelHangs };
    struct V3dModelWrite     expected[20];
    uint32_t                 mark;
    uint32_t                 count = 0;

    V3dHwStart(&fixture, V3dModelV71);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 1, &scene);
    __Submit(&fixture, &scene, 1, &script, &completion);
    assert(GraphicsServiceProgress(fixture.Service, fixture.Now) == OS_EOK);
    (void)__RunUntilReset(&fixture, 3 * TEST_HANG_PERIOD_STEPS);
    assert(fixture.Model.Render.State == V3dModelThreadHung);
    mark = fixture.Model.WriteCount;

    // The isolate wait needs a few reads, then the timer power cycles.
    assert(V3dHwWait(&fixture, 0, &completion, 8) == OS_ETIMEOUT);
    assert(fixture.Model.PowerCycles == 1);
    // The power was cut only after the isolation had ended.
    assert(fixture.Model.ResetStateAtPowerCycle == MODEL_SMS_RESET_REQUEST);
    expected[count++] = (struct V3dModelWrite) { V3dModelSms, MODEL_SMS_RESET_CONTROL, MODEL_SMS_RESET_REQUEST };
    expected[count++] = (struct V3dModelWrite) { V3dModelSms, MODEL_SMS_POWER_CONTROL, MODEL_SMS_CLEAR_POWER_OFF };
    count += V3dHwProgramWrites(&fixture, &expected[count]);
    count += V3dHwFlushWrites(&expected[count]);
    V3dModelExpectWrites(&fixture.Model, mark, expected, count);
    assert(GraphicsV3dBackendState(fixture.Backend) == GraphicsV3dDeviceRunning);
    V3dHwStop(&fixture);
}

/**
 * A busy bit that misses its 100 ms deadline is a device fault: the device
 * resets after the deadline, not before. A reset that then works brings the
 * device back.
 */
static void
__MissedDeadline(void)
{
    struct V3dHwFixture      fixture;
    struct GraphicsObjectRef buffer;
    struct V3dModelWrite     expected[16];
    uint64_t                 started;
    uint32_t                 steps;
    uint32_t                 mark;
    uint32_t                 count;

    V3dHwStart(&fixture, V3dModelV42);
    fixture.Model.MmuStuck = true;
    buffer = GraphicsTestCreateBuffer(fixture.Service, &fixture.Clients[0], 1, 4096, 1);
    (void)GraphicsTestMapBuffer(fixture.Service, &fixture.Clients[0], 1, &buffer);
    // The flush started inside Bind, which brings no time. Its deadline
    // counts from the next call that brings one.
    started = fixture.Now;
    steps = __RunUntilReset(&fixture, 20);
    // The first call with a time came one step after Bind, and the deadline
    // is missed exactly 100 ms after that.
    assert(fixture.Now - started == GRAPHICS_V3D_REGISTER_WAIT_NS + V3D_HW_STEP_NS);
    assert(steps == 11);
    mark = fixture.Model.WriteCount;
    fixture.Model.MmuStuck = false;
    fixture.Now += V3D_HW_STEP_NS;
    GraphicsV3dBackendTimer(fixture.Backend, fixture.Now);
    assert(GraphicsV3dBackendState(fixture.Backend) == GraphicsV3dDeviceRunning);
    assert(fixture.Model.PowerCycles == 1 && !GraphicsV3dFlushPending(fixture.Backend));
    // The flush that was lost with the power starts again from its first step.
    count = V3dHwProgramWrites(&fixture, expected);
    count += V3dHwFlushWrites(&expected[count]);
    V3dModelExpectWrites(&fixture.Model, mark, expected, count);
    V3dHwStop(&fixture);
}

/**
 * Two failed power cycles, then one that works: each failed attempt waits
 * for the next timer call, and success clears the count. A job queued
 * behind the hung one runs afterwards.
 */
static void
__FailedResetsRepaired(void)
{
    struct V3dHwFixture      fixture;
    struct GraphicsV3dScene  scenes[2];
    struct GraphicsObjectRef hung;
    struct GraphicsObjectRef next;
    struct V3dModelScript    script = { .BinningTicks = 2, .RenderTicks = 2, .BinningEnd = V3dModelHangs };

    V3dHwStart(&fixture, V3dModelV42);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 1, &scenes[0]);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 5, &scenes[1]);
    __Submit(&fixture, &scenes[0], 1, &script, &hung);
    __Submit(&fixture, &scenes[1], 2, NULL, &next);
    assert(GraphicsServiceProgress(fixture.Service, fixture.Now) == OS_EOK);
    (void)__RunUntilReset(&fixture, 3 * TEST_HANG_PERIOD_STEPS);
    fixture.Model.FailPowerCycles = 2;
    GraphicsV3dBackendTimer(fixture.Backend, fixture.Now);
    assert(fixture.Model.PowerCycles == 1 && fixture.Backend->Reset.FailedAttempts == 1);
    GraphicsV3dBackendTimer(fixture.Backend, fixture.Now);
    assert(fixture.Model.PowerCycles == 2 && fixture.Backend->Reset.FailedAttempts == 2);
    assert(GraphicsV3dBackendState(fixture.Backend) == GraphicsV3dDeviceResetting);
    // The hung job has not ended: the GPU was not proven to have stopped.
    assert(fixture.Backend->QueueHead->Step == GraphicsV3dJobBinning);
    GraphicsV3dBackendTimer(fixture.Backend, fixture.Now);
    assert(fixture.Model.PowerCycles == 3 && fixture.Backend->Reset.FailedAttempts == 0);
    assert(GraphicsV3dBackendState(fixture.Backend) == GraphicsV3dDeviceRunning);
    assert(V3dHwWait(&fixture, 0, &hung, 4) == OS_ETIMEOUT);
    assert(V3dHwWait(&fixture, 0, &next, 16) == OS_EOK);
    V3dHwStop(&fixture);
}

/**
 * Bring-up of V3D 7.1 with an sms block that never answers: every attempt
 * misses its deadline, and after three the device is Failed without a power
 * cycle ever running. Nothing touches the GPU afterwards.
 */
static void
__BringUpFails(void)
{
    struct V3dHwFixture fixture;
    uint32_t            writes;
    uint32_t            i;

    V3dHwPrepare(&fixture, V3dModelV71);
    fixture.Model.SmsStuck = true;
    assert(GraphicsV3dBackendCreate(&fixture.Setup, fixture.Now, &fixture.Backend) == OS_EOK);
    for (i = 0; i < 64 && GraphicsV3dBackendState(fixture.Backend) == GraphicsV3dDeviceResetting; i++) {
        // The deadline is not missed before 100 ms.
        assert(fixture.Backend->Reset.FailedAttempts == 0 || i >= 10);
        fixture.Now += V3D_HW_STEP_NS;
        GraphicsV3dBackendTimer(fixture.Backend, fixture.Now);
    }
    assert(GraphicsV3dBackendState(fixture.Backend) == GraphicsV3dDeviceFailed);
    assert(i >= 30 && i <= 34);
    assert(fixture.Model.PowerCycles == 0);
    // Core0 was never powered up, so it was never touched.
    assert(fixture.Model.Accesses[V3dModelCore] == 0);
    writes = fixture.Model.WriteCount;
    for (i = 0; i < 4; i++) {
        fixture.Now += V3D_HW_STEP_NS;
        GraphicsV3dBackendTimer(fixture.Backend, fixture.Now);
    }
    assert(fixture.Model.WriteCount == writes);
    V3dHwStop(&fixture);
}

/**
 * Three failed resets in a row: the device is Failed. Queued jobs end with
 * OS_EDEVFAULT, a later job ends at its Start, and the job that ran when the
 * GPU hung is never reported as ended, because nothing proves that the GPU
 * stopped it. Poll reports that as an error. Nothing touches the GPU any
 * more. This case runs last: the core cannot be destroyed while that job
 * keeps its buffers. The fixture is static, so what stays alive is still
 * reachable when the program ends.
 */
static void
__ThreeFailedResets(void)
{
    static struct V3dHwFixture fixture;
    struct GraphicsV3dScene  scenes[2];
    struct GraphicsObjectRef hung;
    struct GraphicsObjectRef queued;
    struct GraphicsObjectRef later;
    struct V3dModelScript    script = { .BinningTicks = 2, .RenderTicks = 2, .BinningEnd = V3dModelHangs };
    oserr_t                  result;
    uint32_t                 writes;

    V3dHwStart(&fixture, V3dModelV42);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 1, &scenes[0]);
    GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[0], 5, &scenes[1]);
    __Submit(&fixture, &scenes[0], 1, &script, &hung);
    __Submit(&fixture, &scenes[1], 2, NULL, &queued);
    assert(GraphicsServiceProgress(fixture.Service, fixture.Now) == OS_EOK);
    (void)__RunUntilReset(&fixture, 3 * TEST_HANG_PERIOD_STEPS);
    fixture.Model.FailPowerCycles = 3;
    GraphicsV3dBackendTimer(fixture.Backend, fixture.Now);
    GraphicsV3dBackendTimer(fixture.Backend, fixture.Now);
    assert(GraphicsV3dBackendState(fixture.Backend) == GraphicsV3dDeviceResetting);
    GraphicsV3dBackendTimer(fixture.Backend, fixture.Now);
    assert(GraphicsV3dBackendState(fixture.Backend) == GraphicsV3dDeviceFailed);
    assert(fixture.Model.PowerCycles == 3);
    writes = fixture.Model.WriteCount;

    // The queued job ends at once with OS_EDEVFAULT. The hung one does not.
    assert(GraphicsServiceProgress(fixture.Service, fixture.Now) == OS_EDEVFAULT);
    assert(GraphicsCompletionPoll(fixture.Service, &fixture.Clients[0].Caller, &fixture.Clients[0].Session,
        &queued, &result) == OS_EOK);
    assert(result == OS_EDEVFAULT);
    assert(GraphicsCompletionPoll(fixture.Service, &fixture.Clients[0].Caller, &fixture.Clients[0].Session,
        &hung, &result) == OS_EINPROGRESS);
    assert(V3dHwQueued(&fixture) == 1);
    // Its buffers stay in use: the hung job keeps its device uses.
    assert(g_graphicsDmaHost.ActiveUses == 1 + 4);

    // A later job ends at its Start, on another context and scene.
    {
        struct GraphicsV3dScene   scene;
        struct GraphicsV3dTestJob job;

        GraphicsV3dTestCreateScene(fixture.Service, &fixture.Clients[1], 1, &scene);
        GraphicsV3dTestSceneJob(&scene, 1, &fixture.Clients[1].Contexts[0], &job);
        // The submit hands the job to Start. On a Failed device the library
        // ends it at once, and the next progress call sees that it ended.
        // Each progress call also returns the poll error of the hung job.
        assert(V3dHwSubmit(&fixture, 1, &job, &later) == OS_EOK);
        assert(GraphicsCompletionPoll(fixture.Service, &fixture.Clients[1].Caller, &fixture.Clients[1].Session,
            &later, &result) == OS_EINPROGRESS);
        assert(GraphicsServiceProgress(fixture.Service, fixture.Now) == OS_EDEVFAULT);
        assert(GraphicsCompletionPoll(fixture.Service, &fixture.Clients[1].Caller, &fixture.Clients[1].Session,
            &later, &result) == OS_EOK);
        assert(result == OS_EDEVFAULT);
    }
    fixture.Now += 10 * V3D_HW_STEP_NS;
    GraphicsV3dBackendTimer(fixture.Backend, fixture.Now);
    assert(fixture.Model.WriteCount == writes);
    assert(GraphicsV3dBackendDestroy(fixture.Backend) == OS_EBUSY);
}

/**
 * The MMU flush after programming is part of the reset: until it is done the
 * device stays Resetting, and when it never ends, the attempt fails. Three
 * such attempts at bring-up put the device in Failed.
 */
static void
__BringUpFlushStuck(void)
{
    struct V3dHwFixture fixture;
    uint32_t            i;

    V3dHwPrepare(&fixture, V3dModelV42);
    fixture.Model.FlushBusyReads = GRAPHICS_V3D_IMMEDIATE_POLLS + 4;
    assert(GraphicsV3dBackendCreate(&fixture.Setup, fixture.Now, &fixture.Backend) == OS_EOK);
    assert(GraphicsV3dBackendState(fixture.Backend) == GraphicsV3dDeviceResetting);
    assert(fixture.Backend->Reset.Step == GraphicsV3dResetFlushWait);
    for (i = 0; GraphicsV3dBackendState(fixture.Backend) == GraphicsV3dDeviceResetting; i++) {
        // Each busy bit reads busy four more times, once on each call.
        assert(i < 10);
        fixture.Now += V3D_HW_STEP_NS;
        GraphicsV3dBackendTimer(fixture.Backend, fixture.Now);
    }
    assert(GraphicsV3dBackendState(fixture.Backend) == GraphicsV3dDeviceRunning);
    assert(fixture.Model.TlbClears == 1);
    V3dHwStop(&fixture);

    V3dHwPrepare(&fixture, V3dModelV42);
    fixture.Model.MmuStuck = true;
    assert(GraphicsV3dBackendCreate(&fixture.Setup, fixture.Now, &fixture.Backend) == OS_EOK);
    for (i = 0; i < 64 && GraphicsV3dBackendState(fixture.Backend) == GraphicsV3dDeviceResetting; i++) {
        fixture.Now += V3D_HW_STEP_NS;
        GraphicsV3dBackendTimer(fixture.Backend, fixture.Now);
    }
    assert(GraphicsV3dBackendState(fixture.Backend) == GraphicsV3dDeviceFailed);
    // Each attempt after the first ran a power cycle.
    assert(fixture.Model.PowerCycles == 2);
    V3dHwStop(&fixture);
}

int
main(void)
{
    __HangAndReset42();
    __SlowJobs();
    __IdenticalJobs();
    __Reset71();
    __MissedDeadline();
    __FailedResetsRepaired();
    __BringUpFails();
    __BringUpFlushStuck();
    __ThreeFailedResets();
    puts("graphics v3d hardware reset: hang check, reset on V3D 4.2 and 7.1, a missed deadline, "
         "repaired and failed resets passed");
    return 0;
}
