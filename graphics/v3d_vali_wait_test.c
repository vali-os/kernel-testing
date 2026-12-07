/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * DRM_IOCTL_V3D_WAIT_BO of the V3D device layer of Mesa against the real
 * service. Each buffer remembers the request ID of the newest SUBMIT_CL that
 * named it, and WAIT_BO waits only for the jobs up to that ID
 * (graphics.wait_jobs). The service runs the V3D extension with the hardware
 * double of a V3D 4.2. Every case runs once with session jobs and once with
 * list jobs (feature bit 9 cleared), because the rules are the same.
 *
 * The device moves only while a test sets V3DTestDeviceRunning, so a job
 * stays pending for as long as a case needs it.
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
#define TEST_NSEC_PER_MSEC UINT64_C(1000000)
// A timeout long enough for any job of the double to end.
#define TEST_LONG_TIMEOUT  (10000U * TEST_NSEC_PER_MSEC)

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

static int
__Wait(
    _In_    int      fd,
    _In_    uint32_t handle,
    _In_    uint64_t timeout)
{
    struct drm_v3d_wait_bo wait = { .handle = handle, .timeout_ns = timeout };

    return v3d_vali_ioctl(fd, DRM_IOCTL_V3D_WAIT_BO, &wait);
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

/** Check that the newest job of the device has not ended. */
static void
__ExpectNewestPending(
    _InOut_ struct __Fixture* fixture)
{
    assert(V3DTestPoll(&fixture->Device, &g_v3dTest.Submits.Completion) == OS_EINPROGRESS);
}

/**
 * The point of the new wait. Job 1 names the scene, job 2 names only Single.
 * Once job 1 has ended, the scene's buffers are free, while job 2 is still
 * pending. Before that, a zero timeout answers ETIME. A buffer that no job
 * named, and a buffer whose job is known to have ended, are answered without
 * a call to the service.
 */
static void
__Exact(
    _In_    enum __Form form)
{
    struct __Fixture         fixture;
    struct drm_v3d_submit_cl submit;
    uint32_t                 flags = form == __FormSession ? 1U : 0U;

    __Start(&fixture, form == __FormSession ? "wait-exact-session" : "wait-exact-list", form);
    V3DTestResetCounts();
    assert(__Wait(fixture.Device.Fd, fixture.Unnamed, 0) == 0);
    assert(__Wait(fixture.Device.Fd, fixture.Unnamed, UINT64_MAX) == 0);
    assert(g_v3dTest.Calls == 0 && g_v3dTest.ProgressSteps == 0);

    V3DTestSceneJob(&fixture.Scene, &submit);
    assert(__Submit(fixture.Device.Fd, &submit) == 0);
    assert(g_v3dTest.Submits.Commands.Flags == flags);
    __SingleJob(&fixture, &submit);
    assert(__Submit(fixture.Device.Fd, &submit) == 0);

    V3DTestResetCounts();
    EXPECT_FAILURE(__Wait(fixture.Device.Fd, fixture.Scene.Target, 0), ETIME);
    assert(g_v3dTest.Calls == 1 && g_v3dTest.ProgressSteps == 0);

    // The wait ends with job 1. Job 2 runs only after it, so it is pending.
    g_v3dTest.Mode = V3DTestDeviceRunning;
    assert(__Wait(fixture.Device.Fd, fixture.Scene.Target, TEST_LONG_TIMEOUT) == 0);
    g_v3dTest.Mode = V3DTestDeviceStopped;
    __ExpectNewestPending(&fixture);

    // Every buffer of job 1 is known to be free now. Single is not.
    V3DTestResetCounts();
    assert(__Wait(fixture.Device.Fd, fixture.Scene.Target, 0) == 0);
    assert(__Wait(fixture.Device.Fd, fixture.Scene.Lists, 0) == 0);
    assert(g_v3dTest.Calls == 0);
    EXPECT_FAILURE(__Wait(fixture.Device.Fd, fixture.Single, 0), ETIME);
    assert(g_v3dTest.Calls == 1);
    __Stop(&fixture);
}

/**
 * A deadline that passes answers ETIME, not early, while the job goes on. A
 * reply lost once is recovered by the repeated call. Lost twice, WAIT_BO
 * fails with EIO and learns nothing, so the next WAIT_BO asks again.
 */
static void
__DeadlineAndLostReplies(
    _In_    enum __Form form)
{
    struct __Fixture         fixture;
    struct drm_v3d_submit_cl submit;
    uint64_t                 start;

    __Start(&fixture, form == __FormSession ? "wait-time-session" : "wait-time-list", form);
    __SingleJob(&fixture, &submit);
    assert(__Submit(fixture.Device.Fd, &submit) == 0);

    start = V3DTestNow();
    EXPECT_FAILURE(__Wait(fixture.Device.Fd, fixture.Single, 20 * TEST_NSEC_PER_MSEC), ETIME);
    assert(V3DTestNow() - start >= 20 * TEST_NSEC_PER_MSEC);
    __ExpectNewestPending(&fixture);

    g_v3dTest.LoseReplies = 2;
    EXPECT_FAILURE(__Wait(fixture.Device.Fd, fixture.Single, 0), EIO);
    g_v3dTest.LoseReplies = 1;
    V3DTestResetCounts();
    EXPECT_FAILURE(__Wait(fixture.Device.Fd, fixture.Single, 0), ETIME);
    assert(g_v3dTest.Calls == 2 && g_v3dTest.LoseReplies == 0);

    // The job ends, the first reply is lost, and the repeated call answers.
    g_v3dTest.Mode = V3DTestDeviceRunning;
    g_v3dTest.LoseReplies = 1;
    assert(__Wait(fixture.Device.Fd, fixture.Single, TEST_LONG_TIMEOUT) == 0);
    g_v3dTest.Mode = V3DTestDeviceStopped;

    // Two lost replies teach WAIT_BO nothing, so it asks again. The answer
    // after that is remembered.
    __SingleJob(&fixture, &submit);
    assert(__Submit(fixture.Device.Fd, &submit) == 0);
    g_v3dTest.Mode = V3DTestDeviceRunning;
    g_v3dTest.LoseReplies = 2;
    EXPECT_FAILURE(__Wait(fixture.Device.Fd, fixture.Single, TEST_LONG_TIMEOUT), EIO);
    g_v3dTest.Mode = V3DTestDeviceStopped;
    V3DTestResetCounts();
    assert(__Wait(fixture.Device.Fd, fixture.Single, 0) == 0);
    assert(g_v3dTest.Calls == 1);
    V3DTestResetCounts();
    assert(__Wait(fixture.Device.Fd, fixture.Single, 0) == 0);
    assert(g_v3dTest.Calls == 0);
    __Stop(&fixture);
}

/**
 * A buffer closed while its job is pending, and a new buffer that gets its
 * slot: the new buffer has its own record, named by no job, so WAIT_BO
 * answers at once without a call. The job goes on.
 */
static void
__ClosedBuffer(
    _In_    enum __Form form)
{
    struct __Fixture         fixture;
    struct drm_v3d_submit_cl submit;
    uint32_t                 fresh;

    __Start(&fixture, form == __FormSession ? "wait-closed-session" : "wait-closed-list", form);
    // The pending job keeps the storage of Single, and so its slot in the
    // service. A session job also keeps every other buffer that was mapped
    // when it was accepted. Closing Unnamed before the job leaves a slot for
    // the new buffer in both forms.
    V3DTestCloseBuffer(fixture.Device.Fd, fixture.Unnamed);
    __SingleJob(&fixture, &submit);
    assert(__Submit(fixture.Device.Fd, &submit) == 0);
    V3DTestCloseBuffer(fixture.Device.Fd, fixture.Single);
    fresh = V3DTestCreateBuffer(fixture.Device.Fd, TEST_BUFFER_BYTES, NULL);
    assert(fresh != fixture.Single && (fresh & 0xffffU) == (fixture.Single & 0xffffU));

    V3DTestResetCounts();
    assert(__Wait(fixture.Device.Fd, fresh, 0) == 0);
    assert(g_v3dTest.Calls == 0);
    EXPECT_FAILURE(__Wait(fixture.Device.Fd, fixture.Single, 0), EINVAL);
    __ExpectNewestPending(&fixture);
    V3DTestSettle();
    fixture.Single = fresh;
    fixture.Unnamed = V3DTestCreateBuffer(fixture.Device.Fd, TEST_BUFFER_BYTES, NULL);
    __Stop(&fixture);
}

/**
 * Submissions that fail in the transport. One that never reached the service
 * (both attempts fail before they are sent) took a request ID that the
 * service never accepted. wait_jobs answers EINVAL for it, and WAIT_BO asks
 * one ID lower: answered at once when the earlier jobs are known to have
 * ended, and waiting for them otherwise. One whose replies were both lost
 * was accepted, and WAIT_BO waits for it.
 */
static void
__UncertainSubmissions(
    _In_    enum __Form form)
{
    struct __Fixture         fixture;
    struct drm_v3d_submit_cl submit;

    __Start(&fixture, form == __FormSession ? "wait-eio-session" : "wait-eio-list", form);
    __SingleJob(&fixture, &submit);
    assert(__Submit(fixture.Device.Fd, &submit) == 0);
    g_v3dTest.Mode = V3DTestDeviceRunning;
    assert(__Wait(fixture.Device.Fd, fixture.Single, TEST_LONG_TIMEOUT) == 0);
    g_v3dTest.Mode = V3DTestDeviceStopped;

    // Never sent: one call, EINVAL, and the earlier job is known to have ended.
    g_v3dTest.FailPrepares = 2;
    EXPECT_FAILURE(__Submit(fixture.Device.Fd, &submit), EIO);
    V3DTestResetCounts();
    assert(__Wait(fixture.Device.Fd, fixture.Single, 0) == 0);
    assert(g_v3dTest.Calls == 1);

    // Every job up to the refused ID counts as ended from now on.
    V3DTestResetCounts();
    assert(__Wait(fixture.Device.Fd, fixture.Single, 0) == 0);
    assert(g_v3dTest.Calls == 0);

    // A pending job, then a submission that never reached the service: two
    // calls, and the pending job answers ETIME.
    assert(__Submit(fixture.Device.Fd, &submit) == 0);
    g_v3dTest.FailPrepares = 2;
    EXPECT_FAILURE(__Submit(fixture.Device.Fd, &submit), EIO);
    V3DTestResetCounts();
    EXPECT_FAILURE(__Wait(fixture.Device.Fd, fixture.Single, 0), ETIME);
    assert(g_v3dTest.Calls == 2);
    V3DTestSettle();

    // Both replies lost: the service accepted the job, and WAIT_BO sees it.
    g_v3dTest.LoseReplies = 2;
    EXPECT_FAILURE(__Submit(fixture.Device.Fd, &submit), EIO);
    EXPECT_FAILURE(__Wait(fixture.Device.Fd, fixture.Single, 0), ETIME);
    g_v3dTest.Mode = V3DTestDeviceRunning;
    assert(__Wait(fixture.Device.Fd, fixture.Single, TEST_LONG_TIMEOUT) == 0);
    g_v3dTest.Mode = V3DTestDeviceStopped;
    __Stop(&fixture);
}

/**
 * A submission the service refuses, here for a buffer that was released
 * behind the layer, notes nothing: the other buffer of the job is still
 * answered without a call.
 */
static void
__RefusedSubmission(
    _In_    enum __Form form)
{
    struct __Fixture         fixture;
    struct drm_v3d_submit_cl submit;
    struct drm_gem_close     close = { 0 };
    uint32_t                 handles[2];

    __Start(&fixture, form == __FormSession ? "wait-refused-session" : "wait-refused-list", form);
    V3DTestReleaseBehindLayer(&fixture.Device, fixture.Single);
    __SingleJob(&fixture, &submit);
    handles[0] = fixture.Single;
    handles[1] = fixture.Unnamed;
    submit.bo_handles = (uintptr_t)handles;
    submit.bo_handle_count = 2;
    EXPECT_FAILURE(__Submit(fixture.Device.Fd, &submit), ENOENT);
    V3DTestResetCounts();
    assert(__Wait(fixture.Device.Fd, fixture.Unnamed, 0) == 0);
    assert(g_v3dTest.Calls == 0);

    close.handle = fixture.Single;
    EXPECT_FAILURE(v3d_vali_ioctl(fixture.Device.Fd, DRM_IOCTL_GEM_CLOSE, &close), ENOENT);
    fixture.Single = V3DTestCreateBuffer(fixture.Device.Fd, TEST_BUFFER_BYTES, NULL);
    __Stop(&fixture);
}

int
main(void)
{
    enum __Form forms[2] = { __FormSession, __FormList };
    uint32_t    i;

    for (i = 0; i < 2; i++) {
        __Exact(forms[i]);
        __DeadlineAndLostReplies(forms[i]);
        __ClosedBuffer(forms[i]);
        __UncertainSubmissions(forms[i]);
        __RefusedSubmission(forms[i]);
    }
    puts("v3d vali WAIT_BO: exact waits for each buffer's own job, answers without a call, deadlines, "
         "lost replies, closed buffers, failed and refused submissions passed in both job forms");
    return 0;
}
