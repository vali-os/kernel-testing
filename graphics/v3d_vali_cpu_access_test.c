/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * v3d_vali_buffer_begin_cpu of the V3D device layer of Mesa against the real
 * service. The driver calls it each time it gets the pointer of a buffer
 * (v3d_bo_map_unsynchronized). It waits until every job that named the
 * buffer has ended, the same wait WAIT_BO makes without a timeout. The
 * service runs the V3D extension with the hardware double of a V3D 4.2.
 * Every case runs once with session jobs and once with list jobs (feature
 * bit 9 cleared), because the rules are the same.
 *
 * The device moves only while a test sets V3DTestDeviceRunning, so a job
 * stays pending for as long as a case needs it. A begin with the device
 * stopped and a pending job would wait for ever, so no case does that.
 */
#include "v3d_vali_fixture.h"
#include <drm-uapi/drm.h>
#include <v3d_vali.h>
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#define TEST_BUFFER_BYTES  4096U
#define TEST_LIST_BYTES    64U

/** Check a call result of -1 and its errno. */
#define EXPECT_FAILURE(call, error) do { \
        errno = 0;                       \
        assert((call) == -1);            \
        assert(errno == (error));        \
    } while (0)

/** Which job form a case runs with. */
enum __Form {
    __FormSession,
    __FormList
};

/**
 * One device with a scene and two more buffers.
 * Single: named only by the one-buffer jobs of a case.
 * Unnamed: never named by a job.
 * SingleHandles: The handle array of a one-buffer job.
 */
struct __Fixture {
    struct V3DTestDevice Device;
    struct V3DTestScene  Scene;
    uint32_t             Single;
    uint32_t             SingleAddress;
    uint32_t             Unnamed;
    uint32_t             SingleHandles[1];
};

static int
__Submit(
    _In_    int                       fd,
    _InOut_ struct drm_v3d_submit_cl* submit)
{
    return v3d_vali_ioctl(fd, DRM_IOCTL_V3D_SUBMIT_CL, submit);
}

static void
__Start(
    _Out_   struct __Fixture* fixture,
    _In_    const char*       name,
    _In_    enum __Form       form)
{
    V3DTestStartService(name, V3DTestServiceV3d42);
    if (form == __FormList) {
        g_v3dTest.ReplyFault = V3DTestReplyNoSessionJobs;
    }
    V3DTestOpenOrAbort(&fixture->Device);
    V3DTestCreateScene(fixture->Device.Fd, &fixture->Scene);
    fixture->Single = V3DTestCreateBuffer(fixture->Device.Fd, TEST_BUFFER_BYTES, &fixture->SingleAddress);
    fixture->Unnamed = V3DTestCreateBuffer(fixture->Device.Fd, TEST_BUFFER_BYTES, NULL);
}

static void
__Stop(
    _InOut_ struct __Fixture* fixture)
{
    V3DTestSettle();
    V3DTestCloseBuffer(fixture->Device.Fd, fixture->Unnamed);
    V3DTestCloseBuffer(fixture->Device.Fd, fixture->Single);
    V3DTestCloseScene(fixture->Device.Fd, &fixture->Scene);
    V3DTestClose(&fixture->Device);
    V3DTestSettle();
    V3DTestStop();
}

/** A job that names only Single and runs a rendering list in it. */
static void
__SingleJob(
    _InOut_ struct __Fixture*         fixture,
    _Out_   struct drm_v3d_submit_cl* submit)
{
    memset(submit, 0, sizeof(*submit));
    fixture->SingleHandles[0] = fixture->Single;
    submit->rcl_start = fixture->SingleAddress;
    submit->rcl_end = fixture->SingleAddress + TEST_LIST_BYTES;
    submit->bo_handles = (uintptr_t)fixture->SingleHandles;
    submit->bo_handle_count = 1;
}

/** Begin CPU use of a buffer with the device running, and stop it again. */
static int
__BeginRunning(
    _In_    int      fd,
    _In_    uint32_t handle)
{
    int result;

    g_v3dTest.Mode = V3DTestDeviceRunning;
    result = v3d_vali_buffer_begin_cpu(fd, handle);
    g_v3dTest.Mode = V3DTestDeviceStopped;
    return result;
}

/**
 * Buffers that no job named, and buffers whose jobs are known to have ended,
 * cost no call to the service and no progress, also while another job is
 * pending.
 */
static void
__NoCall(
    _In_    enum __Form form)
{
    struct __Fixture         fixture;
    struct drm_v3d_submit_cl submit;
    uint32_t                 i;

    __Start(&fixture, form == __FormSession ? "begin-nocall-session" : "begin-nocall-list", form);
    V3DTestResetCounts();
    assert(v3d_vali_buffer_begin_cpu(fixture.Device.Fd, fixture.Unnamed) == 0);
    assert(v3d_vali_buffer_begin_cpu(fixture.Device.Fd, fixture.Single) == 0);
    for (i = 0; i < 4; i++) {
        assert(v3d_vali_buffer_begin_cpu(fixture.Device.Fd, fixture.Scene.Handles[i]) == 0);
    }
    assert(g_v3dTest.Calls == 0 && g_v3dTest.ProgressSteps == 0);

    // A pending job that names Single leaves Unnamed free.
    __SingleJob(&fixture, &submit);
    assert(__Submit(fixture.Device.Fd, &submit) == 0);
    V3DTestResetCounts();
    assert(v3d_vali_buffer_begin_cpu(fixture.Device.Fd, fixture.Unnamed) == 0);
    assert(g_v3dTest.Calls == 0 && g_v3dTest.ProgressSteps == 0);
    assert(V3DTestPoll(&fixture.Device, &g_v3dTest.Submits.Completion) == OS_EINPROGRESS);
    __Stop(&fixture);
}

/**
 * The point of the call. Job 1 names the scene, job 2 names only Single.
 * Begin on the scene's target returns once job 1 has ended, and job 2 is
 * still pending then. Begin on Single returns only after job 2 has ended.
 * After that, both are answered without a call.
 */
static void
__WaitsForJobs(
    _In_    enum __Form form)
{
    struct __Fixture             fixture;
    struct drm_v3d_submit_cl     submit;
    struct ctt_graphicsobjectref first;
    uint32_t                     syncobj;

    __Start(&fixture, form == __FormSession ? "begin-wait-session" : "begin-wait-list", form);
    // The sync object keeps the completion of job 1, so the test can ask
    // about it after job 2 became the newest job of the device.
    assert(v3d_vali_syncobj_create(fixture.Device.Fd, 0, &syncobj) == 0);
    V3DTestSceneJob(&fixture.Scene, &submit);
    submit.out_sync = syncobj;
    assert(__Submit(fixture.Device.Fd, &submit) == 0);
    first = g_v3dTest.Submits.Completion;
    __SingleJob(&fixture, &submit);
    assert(__Submit(fixture.Device.Fd, &submit) == 0);
    assert(V3DTestPoll(&fixture.Device, &first) == OS_EINPROGRESS);

    V3DTestResetCounts();
    assert(__BeginRunning(fixture.Device.Fd, fixture.Scene.Target) == 0);
    assert(g_v3dTest.Calls == 1 && g_v3dTest.ProgressSteps > 0);
    assert(V3DTestPoll(&fixture.Device, &first) == OS_EOK);
    assert(V3DTestPoll(&fixture.Device, &g_v3dTest.Submits.Completion) == OS_EINPROGRESS);

    V3DTestResetCounts();
    assert(__BeginRunning(fixture.Device.Fd, fixture.Single) == 0);
    assert(g_v3dTest.Calls == 1 && g_v3dTest.ProgressSteps > 0);
    assert(V3DTestPoll(&fixture.Device, &g_v3dTest.Submits.Completion) == OS_EOK);

    V3DTestResetCounts();
    assert(v3d_vali_buffer_begin_cpu(fixture.Device.Fd, fixture.Single) == 0);
    assert(v3d_vali_buffer_begin_cpu(fixture.Device.Fd, fixture.Scene.Lists) == 0);
    assert(g_v3dTest.Calls == 0);
    assert(v3d_vali_syncobj_destroy(fixture.Device.Fd, syncobj) == 0);
    __Stop(&fixture);
}

/**
 * A wait that fails in the transport is reported with EIO and teaches the
 * layer nothing: the next begin asks again. A reply lost once is recovered
 * by the repeated call. A failed begin leaves WAIT_BO as it was.
 */
static void
__WaitFailure(
    _In_    enum __Form form)
{
    struct __Fixture         fixture;
    struct drm_v3d_submit_cl submit;

    __Start(&fixture, form == __FormSession ? "begin-fail-session" : "begin-fail-list", form);
    __SingleJob(&fixture, &submit);
    assert(__Submit(fixture.Device.Fd, &submit) == 0);

    g_v3dTest.LoseReplies = 2;
    EXPECT_FAILURE(__BeginRunning(fixture.Device.Fd, fixture.Single), EIO);
    assert(g_v3dTest.LoseReplies == 0);

    g_v3dTest.LoseReplies = 1;
    V3DTestResetCounts();
    assert(__BeginRunning(fixture.Device.Fd, fixture.Single) == 0);
    assert(g_v3dTest.Calls == 2);
    assert(V3DTestPoll(&fixture.Device, &g_v3dTest.Submits.Completion) == OS_EOK);

    V3DTestResetCounts();
    assert(v3d_vali_buffer_begin_cpu(fixture.Device.Fd, fixture.Single) == 0);
    assert(g_v3dTest.Calls == 0);
    __Stop(&fixture);
}

/**
 * A submission that never reached the service took a request ID that the
 * service never accepted. Begin then asks one ID lower, as WAIT_BO does, and
 * waits for the job before it.
 */
static void
__UncertainSubmission(
    _In_    enum __Form form)
{
    struct __Fixture         fixture;
    struct drm_v3d_submit_cl submit;

    __Start(&fixture, form == __FormSession ? "begin-eio-session" : "begin-eio-list", form);
    __SingleJob(&fixture, &submit);
    assert(__Submit(fixture.Device.Fd, &submit) == 0);
    g_v3dTest.FailPrepares = 2;
    EXPECT_FAILURE(__Submit(fixture.Device.Fd, &submit), EIO);

    V3DTestResetCounts();
    assert(__BeginRunning(fixture.Device.Fd, fixture.Single) == 0);
    assert(g_v3dTest.Calls == 2);
    assert(V3DTestPoll(&fixture.Device, &g_v3dTest.Submits.Completion) == OS_EOK);
    __Stop(&fixture);
}

/** Unknown buffer handles and device handles fail without a call. */
static void
__BadHandles(
    _In_    enum __Form form)
{
    struct __Fixture fixture;
    uint32_t         closed;

    __Start(&fixture, form == __FormSession ? "begin-handles-session" : "begin-handles-list", form);
    // The service allows six buffers, so the closed one is Unnamed.
    closed = fixture.Unnamed;
    V3DTestCloseBuffer(fixture.Device.Fd, closed);

    V3DTestResetCounts();
    EXPECT_FAILURE(v3d_vali_buffer_begin_cpu(fixture.Device.Fd, 0), EINVAL);
    EXPECT_FAILURE(v3d_vali_buffer_begin_cpu(fixture.Device.Fd, closed), EINVAL);
    EXPECT_FAILURE(v3d_vali_buffer_begin_cpu(-1, fixture.Single), EBADF);
    EXPECT_FAILURE(v3d_vali_buffer_begin_cpu(fixture.Device.Fd + 1000, fixture.Single), EBADF);
    assert(g_v3dTest.Calls == 0);
    fixture.Unnamed = V3DTestCreateBuffer(fixture.Device.Fd, TEST_BUFFER_BYTES, NULL);
    __Stop(&fixture);
}

int
main(void)
{
    enum __Form forms[2] = { __FormSession, __FormList };
    uint32_t    i;

    for (i = 0; i < 2; i++) {
        __NoCall(forms[i]);
        __WaitsForJobs(forms[i]);
        __WaitFailure(forms[i]);
        __UncertainSubmission(forms[i]);
        __BadHandles(forms[i]);
    }
    puts("v3d vali begin CPU use: no call without a pending job, waits for each buffer's own jobs, "
         "failed waits, failed submissions and bad handles passed in both job forms");
    return 0;
}
