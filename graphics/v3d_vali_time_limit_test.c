/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The time limit of a reply in the V3D device layer of Mesa for Vali (see
 * "Time limit of a reply" in v3d_vali_call.h). The service takes a call and
 * does not answer it, as when the graphics driver ends in the middle of a
 * call. The call must fail with ETIMEDOUT, and every later call of the device
 * must fail at once. A reply that comes too late must reach no other call.
 * A wait without a deadline is asked in slices, which its caller must not see.
 *
 * The silent calls wait 20 ms in place of the layer's 10 seconds, and the test
 * checks the deadline that the layer asked for. With the argument "full" the
 * program runs one silent call for the whole limit.
 */
#include "v3d_vali_fixture.h"
#include "handle_host_os.h"
#include <drm-uapi/drm.h>
#include <v3d_vali.h>
#include <v3d_vali_call.h>
#include <v3d_vali_convert.h>
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#define TEST_BUFFER_BYTES 4096U
#define TEST_NS_PER_MS    UINT64_C(1000000)
// How long a silent call waits, unless the test runs the whole limit.
#define TEST_SILENT_NS    (20 * TEST_NS_PER_MS)
// The timeout of a WAIT_BO that runs out while its job stands still.
#define TEST_WAIT_NS      (30 * TEST_NS_PER_MS)
// The longest time in nanoseconds that 32 bits of milliseconds hold.
#define TEST_UINT32_MS    ((uint64_t)UINT32_MAX * TEST_NS_PER_MS)

/** Check a call result of -1 and its errno. */
#define EXPECT_FAILURE(call, error) do { \
        errno = 0;                       \
        assert((call) == -1);            \
        assert(errno == (error));        \
    } while (0)

static int
__CreateBuffer(
    _In_    int fd)
{
    struct drm_v3d_create_bo create = { .size = TEST_BUFFER_BYTES };

    return v3d_vali_ioctl(fd, DRM_IOCTL_V3D_CREATE_BO, &create);
}

static int
__WaitBuffer(
    _In_    int      fd,
    _In_    uint32_t handle,
    _In_    uint64_t timeoutNs)
{
    struct drm_v3d_wait_bo wait = { .handle = handle, .timeout_ns = timeoutNs };

    return v3d_vali_ioctl(fd, DRM_IOCTL_V3D_WAIT_BO, &wait);
}

static int
__Submit(
    _In_    int                        fd,
    _In_    const struct V3DTestScene* scene,
    _In_    uint32_t                   syncobj)
{
    struct drm_v3d_submit_cl submit;

    V3DTestSceneJob(scene, &submit);
    submit.out_sync = syncobj;
    return v3d_vali_ioctl(fd, DRM_IOCTL_V3D_SUBMIT_CL, &submit);
}

/** The last reply was due limitNs after a moment between before and now. */
static void
__ExpectReplyDue(
    _In_    uint64_t before,
    _In_    uint64_t limitNs)
{
    assert(g_v3dTest.ReplyDeadline >= before + limitNs);
    assert(g_v3dTest.ReplyDeadline <= V3DTestNow() + limitNs);
}

/** The time limit in milliseconds that Gracht gets for a deadline. */
static void
__Milliseconds(void)
{
    uint32_t timeoutMs = 7;
    uint64_t now;

    assert(v3d_vali_timeout_until(V3D_VALI_NO_DEADLINE, &timeoutMs) == 0 && timeoutMs == 0);

    // 0 would mean "no limit" to Gracht, so a passed deadline and a part of a
    // millisecond both give 1.
    now = V3DTestNow();
    assert(v3d_vali_timeout_until(now, &timeoutMs) == 0 && timeoutMs == 1);
    assert(v3d_vali_timeout_until(0, &timeoutMs) == 0 && timeoutMs == 1);
    assert(v3d_vali_timeout_until(V3DTestNow() + TEST_NS_PER_MS / 2, &timeoutMs) == 0 && timeoutMs == 1);

    now = V3DTestNow();
    assert(v3d_vali_timeout_until(now + 5000 * TEST_NS_PER_MS, &timeoutMs) == 0);
    assert(timeoutMs <= 5001 && timeoutMs > 4000);

    // Too long to count in 32 bits: no limit, never a shorter one.
    now = V3DTestNow();
    assert(v3d_vali_timeout_until(now + 2 * TEST_UINT32_MS, &timeoutMs) == 0 && timeoutMs == 0);
}

/**
 * When the reply of each kind of call is due. The service holds back only the
 * two waits, and their limit counts from the caller's own deadline.
 */
static void
__ReplyDeadlines(void)
{
    struct V3DTestDevice device;
    struct V3DTestScene  scene;
    uint32_t             syncobj;
    uint64_t             before;

    V3DTestStartService("limit-due", V3DTestServiceV3d42);
    V3DTestOpenOrAbort(&device);
    V3DTestCreateScene(device.Fd, &scene);
    assert(v3d_vali_syncobj_create(device.Fd, 0, &syncobj) == 0);

    // A call the service answers at once.
    before = V3DTestNow();
    assert(__CreateBuffer(device.Fd) == 0);
    __ExpectReplyDue(before, V3D_VALI_ANSWER_NS);

    // The device stands still, so the job stays pending. A poll is answered
    // at once. A wait may take its own timeout as well.
    assert(__Submit(device.Fd, &scene, syncobj) == 0);
    before = V3DTestNow();
    EXPECT_FAILURE(__WaitBuffer(device.Fd, scene.Target, 0), ETIME);
    __ExpectReplyDue(before, V3D_VALI_ANSWER_NS);
    before = V3DTestNow();
    EXPECT_FAILURE(__WaitBuffer(device.Fd, scene.Target, TEST_WAIT_NS), ETIME);
    __ExpectReplyDue(before, TEST_WAIT_NS + V3D_VALI_ANSWER_NS);

    // A fence wait names an absolute time. The driver's endless one names the
    // largest signed time.
    before = V3DTestNow() + TEST_WAIT_NS;
    assert(v3d_vali_syncobj_wait(device.Fd, &syncobj, 1, (int64_t)before, 0, NULL) == -ETIME);
    assert(g_v3dTest.ReplyDeadline == before + V3D_VALI_ANSWER_NS);
    g_v3dTest.Mode = V3DTestDeviceRunning;
    before = V3DTestNow();
    assert(v3d_vali_syncobj_wait(device.Fd, &syncobj, 1, INT64_MAX, 0, NULL) == 0);
    __ExpectReplyDue(before, V3D_VALI_WAIT_SLICE_NS + V3D_VALI_ANSWER_NS);

    // A wait without a deadline gets the limit of its slice. A deadline whose
    // limit would pass the largest time has none.
    assert(__Submit(device.Fd, &scene, 0) == 0);
    before = V3DTestNow();
    assert(__WaitBuffer(device.Fd, scene.Target, UINT64_MAX) == 0);
    __ExpectReplyDue(before, V3D_VALI_WAIT_SLICE_NS + V3D_VALI_ANSWER_NS);
    assert(__Submit(device.Fd, &scene, 0) == 0);
    assert(__WaitBuffer(device.Fd, scene.Target, UINT64_MAX - V3DTestNow() - V3D_VALI_ANSWER_NS / 2) == 0);
    assert(g_v3dTest.ReplyDeadline == V3D_VALI_NO_DEADLINE);

    V3DTestClose(&device);
    V3DTestSettle();
    V3DTestStop();
}

/**
 * Let the next wait take three slices. The first two run out while the job
 * stands still, and the job ends before the third one is sent.
 */
static void
__PrepareSlices(void)
{
    V3DTestResetCounts();
    g_v3dTest.ServiceAheadNs = 2 * V3D_VALI_WAIT_SLICE_NS;
    g_v3dTest.EndJobsAtCall = 3;
}

/** The wait took its three calls, and logged nothing since lines was read. */
static void
__ExpectSlices(
    _In_    unsigned int lines)
{
    assert(g_v3dTest.Calls == 3 && g_v3dTest.EndJobsAtCall == 0);
    assert(g_v3dValiLogLines == lines);
}

/**
 * One slice in real time: it lasts its second, and the second slice gets a new
 * deadline.
 */
static void
__SliceLength(void)
{
    struct V3DTestDevice device;
    struct V3DTestScene  scene;
    uint64_t             before;

    // The length is a promise: one call each second, and a driver that ended
    // is noticed after about 11 seconds.
    assert(V3D_VALI_WAIT_SLICE_NS == 1000 * TEST_NS_PER_MS);

    V3DTestStartService("limit-length", V3DTestServiceV3d42);
    V3DTestOpenOrAbort(&device);
    V3DTestCreateScene(device.Fd, &scene);
    assert(__Submit(device.Fd, &scene, 0) == 0);
    V3DTestResetCounts();
    g_v3dTest.EndJobsAtCall = 2;
    before = V3DTestNow();
    assert(__WaitBuffer(device.Fd, scene.Target, UINT64_MAX) == 0);
    assert(g_v3dTest.Calls == 2);
    __ExpectReplyDue(before + V3D_VALI_WAIT_SLICE_NS, V3D_VALI_WAIT_SLICE_NS + V3D_VALI_ANSWER_NS);
    V3DTestClose(&device);
    V3DTestStop();
}

/**
 * Waits without a deadline whose job outlasts a slice. The caller sees one
 * success each time.
 */
static void
__Slices(void)
{
    struct V3DTestDevice device;
    struct V3DTestScene  scene;
    uint32_t             syncobj;
    unsigned int         lines;

    V3DTestStartService("limit-slices", V3DTestServiceV3d42);
    g_v3dTest.ViewsBit = V3DTestViewsBitClear;
    V3DTestOpenOrAbort(&device);
    V3DTestCreateScene(device.Fd, &scene);
    assert(v3d_vali_syncobj_create(device.Fd, 0, &syncobj) == 0);

    assert(__Submit(device.Fd, &scene, syncobj) == 0);
    __PrepareSlices();
    lines = g_v3dValiLogLines;
    assert(__WaitBuffer(device.Fd, scene.Target, UINT64_MAX) == 0);
    __ExpectSlices(lines);

    assert(__Submit(device.Fd, &scene, syncobj) == 0);
    __PrepareSlices();
    lines = g_v3dValiLogLines;
    assert(v3d_vali_buffer_begin_cpu(device.Fd, scene.Target) == 0);
    __ExpectSlices(lines);

    assert(__Submit(device.Fd, &scene, syncobj) == 0);
    __PrepareSlices();
    lines = g_v3dValiLogLines;
    assert(v3d_vali_syncobj_wait(device.Fd, &syncobj, 1, INT64_MAX, 0, NULL) == 0);
    __ExpectSlices(lines);

    V3DTestClose(&device);
    V3DTestSettle();
    V3DTestStop();
}

/**
 * A submission that finds every job slot taken waits for the newest job in
 * slices, and is then sent again.
 */
static void
__SlicesOfFullTable(void)
{
    struct V3DTestDevice device;
    struct V3DTestScene  scene;
    uint32_t             i;

    V3DTestStartService("limit-full-table", V3DTestServiceV3d42);
    V3DTestOpenOrAbort(&device);
    V3DTestCreateScene(device.Fd, &scene);
    for (i = 0; i < V3D_TEST_MAX_JOBS; i++) {
        assert(__Submit(device.Fd, &scene, 0) == 0);
    }

    // The refused submission is the first call, then come the three slices.
    V3DTestResetCounts();
    g_v3dTest.ServiceAheadNs = 2 * V3D_VALI_WAIT_SLICE_NS;
    g_v3dTest.EndJobsAtCall = 4;
    assert(__Submit(device.Fd, &scene, 0) == 0);
    assert(g_v3dTest.EndJobsAtCall == 0);

    // After the slices: the release of the newest job and the submission.
    assert(g_v3dTest.Calls == 6);
    assert(g_v3dTest.Submits.Sent == V3D_TEST_MAX_JOBS + 2);
    V3DTestSettle();
    V3DTestClose(&device);
    V3DTestStop();
}

/**
 * Both waits without a deadline, answered with a real error after a number of
 * slices whose deadline passed. The caller gets the error, and nothing is
 * asked again. The device stays usable.
 */
static void
__ErrorInSlice(
    _In_    uint32_t answered)
{
    struct V3DTestDevice device;
    struct V3DTestScene  scene;
    uint32_t             syncobj;

    V3DTestStartService("limit-error", V3DTestServiceV3d42);
    V3DTestOpenOrAbort(&device);
    V3DTestCreateScene(device.Fd, &scene);
    assert(v3d_vali_syncobj_create(device.Fd, 0, &syncobj) == 0);
    assert(__Submit(device.Fd, &scene, syncobj) == 0);
    g_v3dTest.ServiceAheadNs = 2 * V3D_VALI_WAIT_SLICE_NS;

    // MaxCalls ends the test when the layer asks again after the error.
    V3DTestResetCounts();
    g_v3dTest.MaxCalls = answered + 1;
    g_v3dTest.WaitError = OS_EPROTOCOL;
    g_v3dTest.WaitErrorAfter = answered;
    EXPECT_FAILURE(__WaitBuffer(device.Fd, scene.Target, UINT64_MAX), EPROTO);
    assert(g_v3dTest.Calls == answered + 1);

    V3DTestResetCounts();
    g_v3dTest.WaitErrorAfter = answered;
    assert(v3d_vali_syncobj_wait(device.Fd, &syncobj, 1, INT64_MAX, 0, NULL) == -EPROTO);
    assert(g_v3dTest.Calls == answered + 1);

    g_v3dTest.WaitError = OS_EOK;
    g_v3dTest.MaxCalls = 0;
    V3DTestSettle();
    assert(__WaitBuffer(device.Fd, scene.Target, UINT64_MAX) == 0);
    V3DTestClose(&device);
    V3DTestStop();
}

/**
 * One silent call after which the device is lost.
 * The call is not repeated, logs one line with its name, and leaves nothing
 * in the Gracht client, so the client drops the late reply.
 */
static void
__ExpectLost(
    _In_    struct V3DTestDevice* device,
    _In_    const char*           name)
{
    uint32_t calls;

    assert(g_v3dTest.SilentCalls == 0);
    EXPECT_FAILURE(gracht_client_abandon(device->Client, &g_v3dTest.SilentMessage), ENOENT);

    // Now the service answers, too late. Later calls are not sent, so none
    // of them can read that answer.
    V3DTestServe();
    calls = g_v3dTest.Calls;
    EXPECT_FAILURE(__CreateBuffer(device->Fd), EIO);
    EXPECT_FAILURE(__CreateBuffer(device->Fd), EIO);
    assert(g_v3dTest.Calls == calls);
    printf("v3d vali time limit: %s passed\n", name);
}

/** Close a lost device. Nothing is sent, and the handle ends the session. */
static void
__CloseLost(
    _InOut_ struct V3DTestDevice* device)
{
    uint32_t calls = g_v3dTest.Calls;
    uint32_t ended = g_v3dTest.SessionsEndedByHandle;

    EXPECT_FAILURE(v3d_vali_device_close(device->Fd), EIO);
    assert(device->State == V3DTestConnectionClosed);
    assert(g_v3dTest.Calls == calls);
    assert(g_v3dTest.SessionsEndedByHandle == ended + 1);
}

/** A call the service answers at once, and a second device that goes on. */
static void
__SilentCreate(void)
{
    struct V3DTestDevice device;
    struct V3DTestDevice other;
    uint32_t             idle;

    V3DTestStartService("limit-create", V3DTestServiceV3d42);
    V3DTestOpenOrAbort(&device);
    V3DTestOpenOrAbort(&other);
    idle = V3DTestCreateBuffer(device.Fd, TEST_BUFFER_BYTES, NULL);

    V3DTestResetCounts();
    g_v3dTest.SilentWaitNs = TEST_SILENT_NS;
    g_v3dTest.SilentCalls = 1;
    EXPECT_FAILURE(__CreateBuffer(device.Fd), ETIMEDOUT);
    assert(g_v3dTest.Calls == 1);
    __ExpectLost(&device, "create_buffer");

    // The layer still answers what it knows itself: no job named the buffer.
    assert(__WaitBuffer(device.Fd, idle, UINT64_MAX) == 0);
    assert(__CreateBuffer(other.Fd) == 0);
    __CloseLost(&device);
    assert(__CreateBuffer(other.Fd) == 0);
    V3DTestClose(&other);
    assert(g_graphicsHandleHost.LiveReferences == 0);
    V3DTestStop();
}

/** A wait. Its caller logs nothing, so the one error line is the layer's. */
static void
__SilentWait(void)
{
    struct V3DTestDevice device;
    struct V3DTestScene  scene;
    unsigned int         errors;

    V3DTestStartService("limit-wait", V3DTestServiceV3d42);
    V3DTestOpenOrAbort(&device);
    V3DTestCreateScene(device.Fd, &scene);
    assert(__Submit(device.Fd, &scene, 0) == 0);

    V3DTestResetCounts();
    errors = g_v3dValiLogErrors;
    g_v3dTest.SilentWaitNs = TEST_SILENT_NS;
    g_v3dTest.SilentCalls = 1;
    EXPECT_FAILURE(__WaitBuffer(device.Fd, scene.Target, TEST_WAIT_NS), ETIMEDOUT);
    assert(g_v3dTest.Calls == 1);
    assert(g_v3dValiLogErrors == errors + 1);
    assert(strstr(g_v3dValiLastError, "wait_jobs") != NULL);
    __ExpectLost(&device, "wait_jobs");

    // The buffer still counts as busy.
    EXPECT_FAILURE(__WaitBuffer(device.Fd, scene.Target, UINT64_MAX), EIO);
    V3DTestSettle();
    __CloseLost(&device);
    V3DTestStop();
}

/**
 * A wait without a deadline: the service falls silent in the first slice, or
 * after it answered two.
 */
static void
__SilentSlice(
    _In_    uint32_t answered)
{
    struct V3DTestDevice device;
    struct V3DTestScene  scene;
    unsigned int         errors;
    uint64_t             before;

    V3DTestStartService("limit-slice", V3DTestServiceV3d42);
    V3DTestOpenOrAbort(&device);
    V3DTestCreateScene(device.Fd, &scene);
    assert(__Submit(device.Fd, &scene, 0) == 0);

    V3DTestResetCounts();
    errors = g_v3dValiLogErrors;
    g_v3dTest.ServiceAheadNs = 2 * V3D_VALI_WAIT_SLICE_NS;
    g_v3dTest.SkipReplies = answered;
    g_v3dTest.SilentWaitNs = TEST_SILENT_NS;
    g_v3dTest.SilentCalls = 1;
    before = V3DTestNow();
    EXPECT_FAILURE(__WaitBuffer(device.Fd, scene.Target, UINT64_MAX), ETIMEDOUT);
    __ExpectReplyDue(before, V3D_VALI_WAIT_SLICE_NS + V3D_VALI_ANSWER_NS);
    assert(g_v3dTest.Calls == answered + 1);
    assert(g_v3dValiLogErrors == errors + 1);
    assert(strstr(g_v3dValiLastError, "wait_jobs") != NULL);
    __ExpectLost(&device, answered == 0 ? "the first slice" : "a later slice");
    V3DTestSettle();
    __CloseLost(&device);
    V3DTestStop();
}

/** The layer does not read the state of the transport it is given. */
static void
__PassedState(void)
{
    struct V3DTestDevice device;

    V3DTestStartService("limit-state", V3DTestServiceV3d42);
    g_v3dTest.PassedState = V3D_VALI_TRANSPORT_LOST;
    V3DTestOpenOrAbort(&device);
    assert(__CreateBuffer(device.Fd) == 0);
    V3DTestClose(&device);
    V3DTestStop();
}

/**
 * A submission. The service may have taken the job, so its buffers must not
 * count as idle afterwards.
 */
static void
__SilentSubmit(void)
{
    struct V3DTestDevice device;
    struct V3DTestScene  scene;
    uint64_t             renderPoint = 0;

    V3DTestStartService("limit-submit", V3DTestServiceV3d42);
    V3DTestOpenOrAbort(&device);
    V3DTestCreateScene(device.Fd, &scene);

    // The first submission reads the GPU description and the job limits.
    g_v3dTest.SkipReplies = 2;
    g_v3dTest.SilentWaitNs = TEST_SILENT_NS;
    g_v3dTest.SilentCalls = 1;
    EXPECT_FAILURE(__Submit(device.Fd, &scene, 0), ETIMEDOUT);
    assert(g_v3dTest.Submits.Sent == 1);
    __ExpectLost(&device, "submit_cl");
    assert(v3d_vali_buffer_render_point(device.Fd, scene.Target, &renderPoint) == 0);
    assert(renderPoint == 1);
    EXPECT_FAILURE(__WaitBuffer(device.Fd, scene.Target, UINT64_MAX), EIO);

    // The late request started the job.
    V3DTestSettle();
    __CloseLost(&device);
    V3DTestStop();
}

/** Each call of a device open. The open fails and closes its transport. */
static void
__SilentOpen(void)
{
    struct V3DTestDevice device;
    uint32_t             answered;

    // get_device, open and create_context, in this order.
    for (answered = 0; answered < 3; answered++) {
        V3DTestStartService("limit-open", V3DTestServiceV3d42);
        g_v3dTest.SkipReplies = answered;
        g_v3dTest.SilentWaitNs = TEST_SILENT_NS;
        g_v3dTest.SilentCalls = 1;
        EXPECT_FAILURE(V3DTestOpen(&device), ETIMEDOUT);
        assert(g_v3dTest.Calls == answered + 1);
        assert(g_v3dTest.TransportsClosed == 1);
        assert(g_graphicsHandleHost.LiveReferences == 0);
        V3DTestStop();
    }
}

/** One silent call with the whole time limit of the layer. */
static void
__WholeLimit(void)
{
    struct V3DTestDevice device;
    uint64_t             before;
    uint64_t             elapsed;

    V3DTestStartService("limit-full", V3DTestServiceV3d42);
    V3DTestOpenOrAbort(&device);
    g_v3dTest.SilentCalls = 1;
    before = V3DTestNow();
    EXPECT_FAILURE(__CreateBuffer(device.Fd), ETIMEDOUT);
    elapsed = V3DTestNow() - before;
    assert(elapsed >= V3D_VALI_ANSWER_NS);
    assert(elapsed < V3D_VALI_ANSWER_NS + V3D_VALI_ANSWER_NS / 2);
    __ExpectLost(&device, "the whole limit");
    before = V3DTestNow();
    EXPECT_FAILURE(__CreateBuffer(device.Fd), EIO);
    assert(V3DTestNow() - before < V3D_VALI_ANSWER_NS / 10);
    __CloseLost(&device);
    V3DTestStop();
}

int
main(
    _In_    int    argc,
    _In_    char** argv)
{
    if (argc > 1) {
        assert(strcmp(argv[1], "full") == 0);
        __WholeLimit();
        return 0;
    }
    __Milliseconds();
    __ReplyDeadlines();
    __PassedState();
    __SliceLength();
    __Slices();
    __SlicesOfFullTable();
    __ErrorInSlice(0);
    __ErrorInSlice(2);
    __SilentCreate();
    __SilentWait();
    __SilentSlice(0);
    __SilentSlice(2);
    __SilentSubmit();
    __SilentOpen();
    puts("v3d vali time limit: the time limit of each kind of call, waits in slices, a silent service for create_buffer, "
         "wait_jobs, submit_cl and the calls of an open, late replies and lost devices passed");
    return 0;
}
