/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The worker step and the service of the V3D module (service.c), with the
 * power cycle of platform.c, on the register model: bring-up to a service
 * that is attached to the server, a job that ends through the interrupt
 * path only, the limits of the core and of the library's pools, a bring-up
 * that fails and releases the device, a common or V3D protocol that cannot
 * be attached, a stop that waits for accepted jobs, the power cycle with
 * DeviceReset and its failure, failed resets in the library with the
 * teardown from deviced's resetting state, a device that is not used, and
 * the period of the timer step.
 */
#include "v3d_module_fixture.h"
#include "transport.h"
#include "../../modules/graphics/v3d/hardware/private.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

// The next call of GraphicsV3dProtocolAttach fails with this status when it
// is not OS_EOK. The test links with --wrap=GraphicsV3dProtocolAttach.
static oserr_t g_failV3dAttach = OS_EOK;

oserr_t
__real_GraphicsV3dProtocolAttach(
    _In_ gracht_server_t*    server,
    _In_ struct GraphicsV3d* extension);

oserr_t
__wrap_GraphicsV3dProtocolAttach(
    _In_ gracht_server_t*    server,
    _In_ struct GraphicsV3d* extension)
{
    oserr_t status = g_failV3dAttach;

    if (status != OS_EOK) {
        g_failV3dAttach = OS_EOK;
        return status;
    }
    return __real_GraphicsV3dProtocolAttach(server, extension);
}

// Worker steps a bring-up may take before the test gives up.
#define TEST_SETTLE_STEPS 128U
// 500 ms, the period of the hang check, in worker steps.
#define TEST_HANG_PERIOD_STEPS 50U

/** Bring a GPU up through the worker until the service is attached. */
static void
__Serve(
    _Out_   struct V3dModuleFixture* fixture,
    _In_    enum V3dModelGpu         gpu)
{
    V3dModulePrepare(fixture, gpu);
    assert(V3dModuleRegister(fixture) == OS_EOK);
    assert(fixture->Device.Stage == V3dDeviceBringingUp);
    V3dModuleStepsUntilSettled(fixture, TEST_SETTLE_STEPS);
    assert(fixture->Device.Stage == V3dDeviceServing);
}

/** Submit the scene job of client 0 and return its completion. */
static struct GraphicsObjectRef
__SubmitScene(
    _InOut_ struct V3dModuleFixture*     fixture,
    _In_    const struct V3dModelScript* script)
{
    struct GraphicsV3dScene   scene;
    struct GraphicsV3dTestJob job;
    struct GraphicsObjectRef  completion;

    if (script != NULL) {
        V3dModelAddScript(&fixture->Model, script);
    }
    GraphicsV3dTestCreateScene(fixture->Device.Graphics, &fixture->Clients[0], 1, &scene);
    GraphicsV3dTestSceneJob(&scene, 1, &fixture->Clients[0].Contexts[0], &job);
    assert(GraphicsV3dTestSubmit(fixture->Device.Graphics, fixture->Device.Extension, &fixture->Clients[0],
        &job, &completion) == OS_EOK);
    return completion;
}

/** Run worker steps until a completion of client 0 has ended. @return Its result. */
static oserr_t
__Wait(
    _InOut_ struct V3dModuleFixture*        fixture,
    _In_    const struct GraphicsObjectRef* completion,
    _In_    uint32_t                        limit)
{
    const struct GraphicsTestClient* owner = &fixture->Clients[0];
    oserr_t                          result;
    uint32_t                         i;

    for (i = 0; i < limit; i++) {
        if (GraphicsCompletionPoll(fixture->Device.Graphics, &owner->Caller, &owner->Session, completion,
                &result) == OS_EOK) {
            return result;
        }
        V3dModuleStep(fixture);
    }
    assert(0 && "the job did not end");
    return OS_EUNKNOWN;
}

/**
 * The worker brings the GPU up, then creates the core and the extension and
 * attaches both protocols, in that order. A job then ends with only the
 * fast handler and the worker step between the GPU and the core.
 */
static void
__ServeAndRunJob(
    _In_    enum V3dModelGpu gpu)
{
    struct V3dModuleFixture  fixture;
    struct GraphicsObjectRef completion;
    struct GraphicsService*  other;
    struct GraphicsV3dDouble device = { .Gpu = GraphicsV3dDoubleV42 };
    struct GraphicsDeviceInfo info;

    __Serve(&fixture, gpu);
    assert(fixture.Device.ServiceStep == V3dServiceV3dAttached);

    // The core has the device's ID, the time of its creation as generation
    // (the step that saw Running), and the limits of design section 6.9.
    GraphicsServiceDescribe(fixture.Device.Graphics, &info);
    assert(info.DeviceId == V3D_MODULE_DEVICE_ID && info.DeviceGeneration == fixture.Now);
    assert(info.Backend == GraphicsBackendV3d && info.MaxSessions == 8 && info.MaxContextsPerSession == 8);
    assert(info.Resources.MaxBuffers == 1024 && info.Resources.MaxJobs == 16);
    assert(info.Resources.MaxBufferBytes == 256U * 1024U * 1024U);
    assert(info.Resources.MaxSessionBytes == UINT64_C(1024) * 1024U * 1024U);
    assert(info.Resources.MaxJobAccesses == 64 && info.Resources.MaxJobDependencies == 16);

    // The library sized its pools from the same limits: one job record for
    // each job slot and one mapping record for each buffer of every session.
    // This reads its private record (private.h).
    assert(fixture.Device.Backend->JobCount == info.MaxSessions * info.Resources.MaxJobs);
    assert(fixture.Device.Backend->MappingCount == info.MaxSessions * info.Resources.MaxBuffers);
    assert(fixture.Device.Graphics != NULL && fixture.Device.Extension != NULL);
    assert(GraphicsV3dBackendState(fixture.Device.Backend) == GraphicsV3dDeviceRunning);
    assert(GraphicsServiceFeatures(fixture.Device.Graphics) != 0);

    // Both protocols are attached to this server: a second core cannot
    // attach, and the extension's slot is taken.
    GraphicsV3dDoubleCreateService(&device, 99, &other);
    assert(GraphicsProtocolAttach(fixture.Server, other, GraphicsHostAuthenticate) == OS_EBUSY);
    assert(GraphicsV3dProtocolAttach(fixture.Server, fixture.Device.Extension) == OS_EBUSY);
    GraphicsV3dDoubleDestroy(other, NULL, &device);

    V3dModuleOpenClients(&fixture);
    completion = __SubmitScene(&fixture, NULL);
    assert(__Wait(&fixture, &completion, 32) == OS_EOK);
    assert(g_v3dModuleHost.Signals != 0);
    V3dModuleFinish(&fixture);
}

/**
 * V3D 4.2 whose MMU flush never ends: the first attempt misses its deadline,
 * and the two retries each start with a DeviceReset, which works, and then
 * miss the deadline again. After three attempts the library reports Failed,
 * and the worker releases the device completely.
 */
static void
__BringUpFails(void)
{
    struct V3dModuleFixture fixture;

    V3dModulePrepare(&fixture, V3dModelV42);
    fixture.Model.MmuStuck = true;
    assert(V3dModuleRegister(&fixture) == OS_EOK);
    V3dModuleStepsUntilSettled(&fixture, TEST_SETTLE_STEPS);
    assert(fixture.Device.Stage == V3dDeviceStopped);
    assert(fixture.Device.ServiceStep == V3dServiceNone && fixture.Device.Graphics == NULL);
    assert(fixture.Device.StartStep == V3dStartNone && fixture.Device.Backend == NULL);
    assert(g_v3dModuleHost.Dma == NULL && !V3dModuleHostLineHeld(0));
    assert(g_v3dModuleHost.Stage == V3dHostStopped);

    // Two resets ran, and the stage calls are DevicePrepare, DeviceStart and
    // the DeviceStop of the release.
    assert(g_v3dModuleHost.Calls[V3dHostDeviceReset] == 2 && g_v3dModuleHost.Resets == 2);
    assert(fixture.Model.PowerCycles == 2 && g_v3dModuleHost.Calls[V3dHostSetStage] == 3);

    // The worker does nothing with a device that is not used.
    {
        uint32_t events = g_v3dModuleHost.EventCount;
        uint32_t accesses = fixture.Model.Accesses[V3dModelHub] + fixture.Model.Accesses[V3dModelCore];

        V3dModuleSteps(&fixture, 4);
        assert(g_v3dModuleHost.EventCount == events);
        assert(fixture.Model.Accesses[V3dModelHub] + fixture.Model.Accesses[V3dModelCore] == accesses);
    }
    V3dModuleFinish(&fixture);
}

/**
 * When the service cannot be attached, the core and the extension are freed
 * again, and the device is released.
 */
static void
__AttachFails(void)
{
    struct V3dModuleFixture  fixture;
    struct GraphicsService*  other;
    struct GraphicsV3dDouble device = { .Gpu = GraphicsV3dDoubleV42 };

    V3dModulePrepare(&fixture, V3dModelV42);
    GraphicsV3dDoubleCreateService(&device, 99, &other);
    assert(GraphicsProtocolAttach(fixture.Server, other, GraphicsHostAuthenticate) == OS_EOK);
    assert(V3dModuleRegister(&fixture) == OS_EOK);
    V3dModuleStepsUntilSettled(&fixture, TEST_SETTLE_STEPS);
    assert(fixture.Device.Stage == V3dDeviceStopped);
    assert(fixture.Device.ServiceStep == V3dServiceNone);
    assert(fixture.Device.Graphics == NULL && fixture.Device.Extension == NULL);
    assert(fixture.Device.StartStep == V3dStartNone);
    assert(g_v3dModuleHost.Stage == V3dHostStopped);
    assert(GraphicsProtocolDetach(fixture.Server) == OS_EOK);
    GraphicsV3dDoubleDestroy(other, NULL, &device);
    V3dModuleFinish(&fixture);

    // The V3D protocol fails to attach after the common one did: the common
    // protocol is detached again, and nothing of the service is left.
    V3dModulePrepare(&fixture, V3dModelV42);
    g_failV3dAttach = OS_EBUSY;
    assert(V3dModuleRegister(&fixture) == OS_EOK);
    V3dModuleStepsUntilSettled(&fixture, TEST_SETTLE_STEPS);
    assert(g_failV3dAttach == OS_EOK);
    assert(fixture.Device.Stage == V3dDeviceStopped && fixture.Device.ServiceStep == V3dServiceNone);
    assert(fixture.Device.Graphics == NULL && fixture.Device.Extension == NULL);
    assert(fixture.Device.StartStep == V3dStartNone && g_v3dModuleHost.Stage == V3dHostStopped);
    GraphicsV3dDoubleCreateService(&device, 99, &other);
    assert(GraphicsProtocolAttach(fixture.Server, other, GraphicsHostAuthenticate) == OS_EOK);
    assert(GraphicsProtocolDetach(fixture.Server) == OS_EOK);
    GraphicsV3dDoubleDestroy(other, NULL, &device);
    V3dModuleFinish(&fixture);
}

/**
 * The stop detaches both protocols at once, then waits with the core's
 * destroy until the accepted job has ended. The extension is freed only
 * after the core.
 */
static void
__StopWaitsForJobs(void)
{
    struct V3dModuleFixture fixture;
    struct V3dModelScript   slow = {
        .BinningTicks = 20,
        .RenderTicks = 20,
        .BinningEnd = V3dModelEndsNormally,
        .RenderEnd = V3dModelEndsNormally
    };

    __Serve(&fixture, V3dModelV42);
    V3dModuleOpenClients(&fixture);
    (void)__SubmitScene(&fixture, &slow);
    V3dModuleSteps(&fixture, 2);
    assert(V3dServiceStop(&fixture.Device) == OS_EBUSY);
    assert(fixture.Device.ServiceStep == V3dServiceExtensionCreated);
    assert(fixture.Device.Graphics != NULL && fixture.Device.Extension != NULL);
    assert(GraphicsProtocolAttach(fixture.Server, fixture.Device.Graphics, GraphicsHostAuthenticate) == OS_EOK);
    assert(GraphicsProtocolDetach(fixture.Server) == OS_EOK);
    V3dModuleFinish(&fixture);
}

/**
 * The power cycle is one DeviceReset. It needs no stage call, and deviced
 * does not check DMA or interrupt lines for it. A failed reset leaves the
 * device resetting and reports the error, and the next reset ends that.
 */
static void
__PowerCycle(void)
{
    struct V3dModuleFixture fixture;
    struct V3dHostEvent     expected[1] = { { V3dHostDeviceReset, 0 } };
    uint32_t                from;

    __Serve(&fixture, V3dModelV42);
    from = g_v3dModuleHost.EventCount;
    assert(V3dPlatformPowerCycle(&fixture.Device) == OS_EOK);
    V3dModuleHostExpect(from, expected, 1);
    assert(fixture.Model.PowerCycles == 1 && g_v3dModuleHost.Stage == V3dHostStarted);
    assert(g_v3dModuleHost.Dma != NULL && V3dModuleHostLineHeld(0));

    from = g_v3dModuleHost.EventCount;
    V3dModuleHostFailNext(V3dHostDeviceReset, OS_ETIMEOUT);
    assert(V3dPlatformPowerCycle(&fixture.Device) == OS_ETIMEOUT);
    V3dModuleHostExpect(from, expected, 1);
    assert(fixture.Model.PowerCycles == 1 && g_v3dModuleHost.Stage == V3dHostResetting);

    from = g_v3dModuleHost.EventCount;
    assert(V3dPlatformPowerCycle(&fixture.Device) == OS_EOK);
    V3dModuleHostExpect(from, expected, 1);
    assert(fixture.Model.PowerCycles == 2 && g_v3dModuleHost.Stage == V3dHostStarted);
    V3dModuleFinish(&fixture);
}

/**
 * Failed resets in the library: one failed DeviceReset counts as a failed
 * attempt, and the next attempt calls DeviceReset again and repairs it.
 * Three failed resets in a row put the library in Failed, with deviced's
 * device left resetting. The teardown still works from there: the core and
 * the backend go, then the DMA context and the interrupt lines, and then
 * DeviceStop, which deviced accepts from the resetting state once DMA and
 * the lines are given back.
 */
static void
__ResetFailures(void)
{
    struct V3dModuleFixture fixture;
    struct V3dHostEvent     expected[5];
    uint32_t                i;
    uint32_t                from;

    __Serve(&fixture, V3dModelV42);
    V3dModuleHostFailNext(V3dHostDeviceReset, OS_EDEVFAULT);
    GraphicsV3dResetStart(fixture.Device.Backend, OS_EDEVFAULT, "the test asks for a reset");
    for (i = 0; i < 8 && GraphicsV3dBackendState(fixture.Device.Backend) != GraphicsV3dDeviceRunning; i++) {
        V3dModuleStep(&fixture);
    }
    assert(GraphicsV3dBackendState(fixture.Device.Backend) == GraphicsV3dDeviceRunning);
    assert(g_v3dModuleHost.Calls[V3dHostDeviceReset] == 2 && g_v3dModuleHost.Resets == 1);
    assert(fixture.Device.Backend->Reset.FailedAttempts == 0 && g_v3dModuleHost.Stage == V3dHostStarted);
    V3dModuleFinish(&fixture);

    __Serve(&fixture, V3dModelV42);
    for (i = 1; i <= 3; i++) {
        V3dModuleHostFailAt(V3dHostDeviceReset, g_v3dModuleHost.Calls[V3dHostDeviceReset] + i, OS_EDEVFAULT);
    }
    GraphicsV3dResetStart(fixture.Device.Backend, OS_EDEVFAULT, "the test asks for a reset");
    for (i = 0; i < 8 && GraphicsV3dBackendState(fixture.Device.Backend) != GraphicsV3dDeviceFailed; i++) {
        V3dModuleStep(&fixture);
    }
    assert(GraphicsV3dBackendState(fixture.Device.Backend) == GraphicsV3dDeviceFailed);
    assert(g_v3dModuleHost.Calls[V3dHostDeviceReset] == 3 && g_v3dModuleHost.Resets == 0);
    assert(g_v3dModuleHost.Stage == V3dHostResetting && fixture.Device.Stage == V3dDeviceServing);

    // A Failed library takes no more resets.
    V3dModuleSteps(&fixture, 4);
    assert(g_v3dModuleHost.Calls[V3dHostDeviceReset] == 3);

    // DeviceStop while the DMA context and the line are held is refused, as
    // deviced does. The release undoes those first.
    assert(V3dServiceStop(&fixture.Device) == OS_EOK);
    assert(DeviceSetStage(V3D_MODULE_DEVICE_ID, DeviceStop) == OS_EBUSY);
    from = g_v3dModuleHost.EventCount;
    assert(V3dPlatformStop(&fixture.Device) == OS_EOK);
    expected[0] = (struct V3dHostEvent) { V3dHostDmaClose, 0 };
    expected[1] = (struct V3dHostEvent) { V3dHostInterruptDestroy, 0 };
    expected[2] = (struct V3dHostEvent) { V3dHostIoRelease, V3dModelCore };
    expected[3] = (struct V3dHostEvent) { V3dHostIoRelease, V3dModelHub };
    expected[4] = (struct V3dHostEvent) { V3dHostSetStage, DeviceStop };
    V3dModuleHostExpect(from, expected, 5);
    assert(g_v3dModuleHost.Stage == V3dHostStopped);
    V3dModuleFinish(&fixture);
}

/**
 * A job that hangs makes the library reset the GPU from the worker's timer
 * step. The power cycle runs, the job ends with OS_ETIMEOUT, and the device
 * serves again.
 */
static void
__HangReset(void)
{
    struct V3dModuleFixture  fixture;
    struct GraphicsObjectRef completion;
    struct V3dModelScript    hang = {
        .BinningTicks = 2,
        .RenderTicks = 2,
        .BinningEnd = V3dModelHangs,
        .RenderEnd = V3dModelEndsNormally
    };

    __Serve(&fixture, V3dModelV42);
    V3dModuleOpenClients(&fixture);
    completion = __SubmitScene(&fixture, &hang);
    assert(__Wait(&fixture, &completion, 4 * TEST_HANG_PERIOD_STEPS) == OS_ETIMEOUT);
    assert(fixture.Model.PowerCycles == 1);
    assert(GraphicsV3dBackendState(fixture.Device.Backend) == GraphicsV3dDeviceRunning);
    assert(fixture.Device.Stage == V3dDeviceServing);
    V3dModuleFinish(&fixture);
}

/**
 * The library's timer step runs once a period: a step before NextTimer only
 * hands in interrupts and makes progress, so a reset that waits for its power
 * cycle keeps waiting. The step at NextTimer runs the power cycle and moves
 * NextTimer on by one period.
 */
static void
__TimerPeriod(void)
{
    struct V3dModuleFixture fixture;
    uint64_t                due;

    __Serve(&fixture, V3dModelV42);

    // Start a reset the way a hang does. On V3D 4.2 its first step is the
    // power cycle. This calls into the library's private reset code.
    GraphicsV3dResetStart(fixture.Device.Backend, OS_EDEVFAULT, "the test asks for a reset");
    assert(fixture.Device.Backend->Reset.Step == GraphicsV3dResetPowerCycle);

    due = fixture.Device.NextTimer;
    assert(due > fixture.Now);
    V3dDeviceStep(&fixture.Device, due - 1);
    assert(fixture.Model.PowerCycles == 0 && fixture.Device.NextTimer == due);
    assert(GraphicsV3dBackendState(fixture.Device.Backend) == GraphicsV3dDeviceResetting);

    V3dDeviceStep(&fixture.Device, due);
    assert(fixture.Model.PowerCycles == 1 && fixture.Device.NextTimer == due + V3D_TIMER_PERIOD_NS);
    assert(GraphicsV3dBackendState(fixture.Device.Backend) == GraphicsV3dDeviceRunning);
    fixture.Now = due;
    V3dModuleFinish(&fixture);
}

int
main(void)
{
    __ServeAndRunJob(V3dModelV42);
    __ServeAndRunJob(V3dModelV71);
    __BringUpFails();
    __AttachFails();
    __StopWaitsForJobs();
    __PowerCycle();
    __ResetFailures();
    __HangReset();
    __TimerPeriod();
    puts("graphics v3d module service: bring-up to a served device, a job through the interrupt path, "
         "failed bring-up, failed attach, stop with a pending job, the power cycle and resets passed");
    return 0;
}
