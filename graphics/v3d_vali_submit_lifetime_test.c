/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The V3D device layer of Mesa against the real service: the lifetime of the
 * completion of a SUBMIT_CL job, a reply lost in the transport, and a full
 * job table. The service runs the V3D extension with the hardware double of a
 * V3D 4.2. Its sessions have V3D_TEST_MAX_JOBS job slots.
 *
 * A completion stays in the service while the output sync object, a sync
 * file or the device (as its newest job) holds it, and is released when the
 * last of them lets go. V3DTestPoll answers OS_ENOENT once it is released.
 */
#include "v3d_vali_fixture.h"
#include <drm-uapi/drm.h>
#include <v3d_vali.h>
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

// Device ticks of a job that must not end while the test looks at it.
#define TEST_LONG_JOB 1000U

/** Check a call result of -1 and its errno. */
#define EXPECT_FAILURE(call, error) do { \
        errno = 0;                       \
        assert((call) == -1);            \
        assert(errno == (error));        \
    } while (0)

static int
__Submit(
    _In_    int                       fd,
    _InOut_ struct drm_v3d_submit_cl* submit)
{
    return v3d_vali_ioctl(fd, DRM_IOCTL_V3D_SUBMIT_CL, submit);
}

static bool
__SameReference(
    _In_    const struct ctt_graphicsobjectref* left,
    _In_    const struct ctt_graphicsobjectref* right)
{
    return left->Slot == right->Slot && left->Generation == right->Generation &&
        left->Type == right->Type;
}

/**
 * A job without an output sync object. Its completion stays in the service
 * while it is the newest job, and is released when the next job replaces it.
 * An out_sync that names no sync object is the same. Device close releases
 * the last one, which the device checks when it is freed.
 */
static void
__NoOutput(
    _In_    struct V3DTestDevice*      device,
    _In_    const struct V3DTestScene* scene)
{
    struct ctt_graphicsobjectref first;
    struct ctt_graphicsobjectref second;
    struct drm_v3d_submit_cl submit;

    V3DTestSceneJob(scene, &submit);
    assert(__Submit(device->Fd, &submit) == 0);
    first = g_v3dTest.Submits.Completion;
    assert(V3DTestPoll(device, &first) == OS_EINPROGRESS);

    submit.out_sync = 0x7777;
    assert(__Submit(device->Fd, &submit) == 0);
    second = g_v3dTest.Submits.Completion;
    assert(V3DTestPoll(device, &first) == OS_ENOENT);
    assert(V3DTestPoll(device, &second) == OS_EINPROGRESS);

    V3DTestSettle();
    assert(V3DTestPoll(device, &second) == OS_EOK);
}

/**
 * The output sync object replaces what it named. A sync file taken from it
 * keeps the completion after the sync object is destroyed and after a later
 * job became the newest. Closing the sync file releases it.
 */
static void
__Output(
    _In_    struct V3DTestDevice*      device,
    _In_    const struct V3DTestScene* scene)
{
    struct ctt_graphicsobjectref completion;
    struct drm_v3d_submit_cl submit;
    uint32_t syncobj;
    int file;

    assert(v3d_vali_syncobj_create(device->Fd, 0, &syncobj) == 0);
    V3DTestSceneJob(scene, &submit);
    submit.out_sync = syncobj;
    assert(__Submit(device->Fd, &submit) == 0);
    completion = g_v3dTest.Submits.Completion;
    assert(v3d_vali_syncobj_export_sync_file(device->Fd, syncobj, &file) == 0);
    assert(v3d_vali_syncobj_destroy(device->Fd, syncobj) == 0);

    submit.out_sync = 0;
    assert(__Submit(device->Fd, &submit) == 0);
    assert(V3DTestPoll(device, &completion) == OS_EINPROGRESS);
    V3DTestSettle();
    assert(V3DTestPoll(device, &completion) == OS_EOK);
    assert(v3d_vali_sync_file_close(file) == 0);
    assert(V3DTestPoll(device, &completion) == OS_ENOENT);
}

/**
 * A reply lost in the transport. The layer sends the same call once more,
 * and the service answers it with the completion of the job it accepted the
 * first time. The job runs once. When both replies are lost the request
 * fails with EIO, the job still runs once, and the next request takes the
 * next request ID.
 */
static void
__LostReplies(
    _In_    struct V3DTestDevice*      device,
    _In_    const struct V3DTestScene* scene)
{
    const struct V3DTestSubmitRecord* sent = &g_v3dTest.Submits;
    struct GraphicsTestExecution* execution = &g_v3dTest.Gpu.Test.Execution;
    struct drm_v3d_submit_cl submit;
    uint32_t prepares = execution->PrepareCalls;
    uint32_t completed = execution->CompletedJobs;
    uint32_t sentBefore = sent->Sent;
    uint64_t requestId = sent->RequestId;
    uint32_t syncobj;

    assert(v3d_vali_syncobj_create(device->Fd, 0, &syncobj) == 0);
    V3DTestSceneJob(scene, &submit);
    submit.out_sync = syncobj;
    V3DTestResetCounts();
    g_v3dTest.LoseReplies = 1;
    assert(__Submit(device->Fd, &submit) == 0);
    assert(g_v3dTest.LoseReplies == 0);
    // The service sets feature bit 9, so these are session jobs.
    assert(sent->Commands.Flags == 1 && sent->Commands.Accesses_count == 0);
    assert(sent->Sent == sentBefore + 2);
    assert(sent->PreviousRequestId == requestId + 1 && sent->RequestId == requestId + 1);
    assert(execution->PrepareCalls == prepares + 1);
    assert(V3DTestPoll(device, &sent->Completion) == OS_EINPROGRESS);

    // The sync object names the job's completion: a wait on it ends with the job.
    g_v3dTest.Mode = V3DTestDeviceRunning;
    assert(v3d_vali_syncobj_wait(device->Fd, &syncobj, 1, INT64_MAX, 0, NULL) == 0);
    g_v3dTest.Mode = V3DTestDeviceStopped;
    assert(execution->CompletedJobs == completed + 1);

    // A call that fails before it is sent is sent once.
    g_v3dTest.FailPrepares = 1;
    assert(__Submit(device->Fd, &submit) == 0);
    assert(sent->Sent == sentBefore + 3 && sent->RequestId == requestId + 2);
    assert(execution->PrepareCalls == prepares + 2);

    // Both replies lost: EIO, and the sync object keeps what it named.
    g_v3dTest.LoseReplies = 2;
    EXPECT_FAILURE(__Submit(device->Fd, &submit), EIO);
    assert(sent->Sent == sentBefore + 5 && sent->RequestId == requestId + 3);
    assert(execution->PrepareCalls == prepares + 3);
    assert(__Submit(device->Fd, &submit) == 0);
    assert(sent->RequestId == requestId + 4);

    V3DTestSettle();
    assert(execution->CompletedJobs == completed + 4);
    assert(v3d_vali_syncobj_destroy(device->Fd, syncobj) == 0);
}

/**
 * A full job table, as a driver fills it: every job replaces the completion
 * in one sync object, which it also waits for. The jobs do not end while
 * they are submitted. The next job finds no free slot, waits for the newest
 * job, and is sent again with the same request ID.
 */
static void
__FullTable(
    _In_    struct V3DTestDevice*      device,
    _In_    const struct V3DTestScene* scene)
{
    const struct V3DTestSubmitRecord* sent = &g_v3dTest.Submits;
    struct drm_v3d_submit_cl submit;
    struct ctt_graphicsobjectref newest;
    uint32_t sentBefore;
    uint32_t syncobj;
    uint32_t i;

    assert(v3d_vali_syncobj_create(device->Fd, DRM_SYNCOBJ_CREATE_SIGNALED, &syncobj) == 0);
    V3DTestSceneJob(scene, &submit);
    submit.in_sync_rcl = syncobj;
    submit.out_sync = syncobj;
    g_v3dTest.Gpu.JobTicks = 3;
    for (i = 0; i < V3D_TEST_MAX_JOBS; i++) {
        assert(__Submit(device->Fd, &submit) == 0);
    }
    newest = sent->Completion;
    assert(V3DTestPoll(device, &newest) == OS_EINPROGRESS);

    // The submission, the wait, the second submission, and the release of
    // the newest job, which the sync object then lets go of.
    sentBefore = sent->Sent;
    g_v3dTest.Mode = V3DTestDeviceRunning;
    V3DTestResetCounts();
    assert(__Submit(device->Fd, &submit) == 0);
    g_v3dTest.Mode = V3DTestDeviceStopped;
    assert(g_v3dTest.Calls == 4);
    assert(sent->Commands.Flags == 1 && sent->Commands.Accesses_count == 0);
    assert(sent->Sent == sentBefore + 2);
    assert(sent->PreviousRequestId == sent->RequestId);
    assert(sent->Commands.RenderingDependencies_count == 1);
    assert(__SameReference(&sent->RenderingDependencies[0], &newest));
    assert(V3DTestPoll(device, &newest) == OS_ENOENT);

    V3DTestSettle();
    assert(v3d_vali_syncobj_destroy(device->Fd, syncobj) == 0);
    g_v3dTest.Gpu.JobTicks = 2;
}

/**
 * A full job table whose wait for the newest job fails in the transport, on
 * the first attempt and on the repeated one. The submission fails with that
 * error (EIO), not with EBUSY: no second submit_cl is sent, and the device
 * keeps its hold on the newest job. Once the transport works again, the same
 * job is accepted. The jobs have no output sync object, so the device is the
 * only holder of the newest completion.
 */
static void
__FailedWait(
    _In_    struct V3DTestDevice*      device,
    _In_    const struct V3DTestScene* scene)
{
    const struct V3DTestSubmitRecord* sent = &g_v3dTest.Submits;
    struct drm_v3d_submit_cl submit;
    struct ctt_graphicsobjectref newest;
    uint32_t sentBefore;
    uint32_t i;

    V3DTestSceneJob(scene, &submit);
    for (i = 0; i < V3D_TEST_MAX_JOBS; i++) {
        assert(__Submit(device->Fd, &submit) == 0);
    }
    newest = sent->Completion;

    // The refused submission's reply arrives, both replies of the wait are lost.
    sentBefore = sent->Sent;
    g_v3dTest.Mode = V3DTestDeviceRunning;
    g_v3dTest.SkipReplies = 1;
    g_v3dTest.LoseReplies = 2;
    V3DTestResetCounts();
    EXPECT_FAILURE(__Submit(device->Fd, &submit), EIO);
    g_v3dTest.Mode = V3DTestDeviceStopped;
    assert(g_v3dTest.SkipReplies == 0 && g_v3dTest.LoseReplies == 0);
    assert(g_v3dTest.Calls == 3);
    assert(sent->Sent == sentBefore + 1);
    assert(V3DTestPoll(device, &newest) == OS_EOK);

    // The device let go of nothing, so the next job replaces the newest one
    // and releases it.
    assert(__Submit(device->Fd, &submit) == 0);
    assert(sent->Sent == sentBefore + 2);
    assert(V3DTestPoll(device, &newest) == OS_ENOENT);
    V3DTestSettle();
}

/**
 * A full job table that waiting cannot free: a sync file holds the
 * completion of every job. The submission waits for the newest job, finds
 * the table full again, and fails with EBUSY. A further one fails at once,
 * as the device holds no job to wait for. Once the sync files are closed,
 * submissions succeed again.
 */
static void
__HeldTable(
    _In_    struct V3DTestDevice*      device,
    _In_    const struct V3DTestScene* scene)
{
    const struct V3DTestSubmitRecord* sent = &g_v3dTest.Submits;
    struct drm_v3d_submit_cl submit;
    int files[V3D_TEST_MAX_JOBS];
    uint32_t sentBefore;
    uint32_t syncobj;
    uint32_t i;

    assert(v3d_vali_syncobj_create(device->Fd, 0, &syncobj) == 0);
    V3DTestSceneJob(scene, &submit);
    submit.out_sync = syncobj;
    for (i = 0; i < V3D_TEST_MAX_JOBS; i++) {
        assert(__Submit(device->Fd, &submit) == 0);
        assert(v3d_vali_syncobj_export_sync_file(device->Fd, syncobj, &files[i]) == 0);
    }
    V3DTestSettle();

    sentBefore = sent->Sent;
    V3DTestResetCounts();
    EXPECT_FAILURE(__Submit(device->Fd, &submit), EBUSY);
    assert(g_v3dTest.Calls == 3 && sent->Sent == sentBefore + 2);
    assert(sent->PreviousRequestId == sent->RequestId);
    V3DTestResetCounts();
    EXPECT_FAILURE(__Submit(device->Fd, &submit), EBUSY);
    assert(g_v3dTest.Calls == 1);

    for (i = 0; i < V3D_TEST_MAX_JOBS; i++) {
        assert(v3d_vali_sync_file_close(files[i]) == 0);
    }
    assert(__Submit(device->Fd, &submit) == 0);
    assert(sent->RequestId == sent->PreviousRequestId + 1);
    V3DTestSettle();
    assert(v3d_vali_syncobj_destroy(device->Fd, syncobj) == 0);
}

/**
 * The frames of a driver: each frame is a job whose output sync object is
 * also its rendering input, and each frame takes a fence (a sync file) of
 * it and waits for that fence two frames later. More frames run than the
 * service has job slots, without a full table.
 */
static void
__Frames(
    _In_    struct V3DTestDevice*      device,
    _In_    const struct V3DTestScene* scene)
{
    struct drm_v3d_submit_cl submit;
    uint32_t syncobj;
    uint32_t fenceSyncobj;
    uint32_t frame;
    int fences[2] = { -1, -1 };

    assert(v3d_vali_syncobj_create(device->Fd, DRM_SYNCOBJ_CREATE_SIGNALED, &syncobj) == 0);
    assert(v3d_vali_syncobj_create(device->Fd, 0, &fenceSyncobj) == 0);
    V3DTestSceneJob(scene, &submit);
    submit.in_sync_rcl = syncobj;
    submit.out_sync = syncobj;
    g_v3dTest.Mode = V3DTestDeviceRunning;
    for (frame = 0; frame < 3 * V3D_TEST_MAX_JOBS; frame++) {
        int* fence = &fences[frame % 2];

        // Wait for the fence of two frames ago, as v3d_fence_wait does.
        if (*fence >= 0) {
            assert(v3d_vali_syncobj_import_sync_file(device->Fd, fenceSyncobj, *fence) == 0);
            assert(v3d_vali_syncobj_wait(device->Fd, &fenceSyncobj, 1, INT64_MAX, 0, NULL) == 0);
            assert(v3d_vali_sync_file_close(*fence) == 0);
        }
        assert(__Submit(device->Fd, &submit) == 0);
        assert(v3d_vali_syncobj_export_sync_file(device->Fd, syncobj, fence) == 0);
    }
    g_v3dTest.Mode = V3DTestDeviceStopped;
    assert(v3d_vali_sync_file_close(fences[0]) == 0);
    assert(v3d_vali_sync_file_close(fences[1]) == 0);
    assert(v3d_vali_syncobj_destroy(device->Fd, fenceSyncobj) == 0);
    assert(v3d_vali_syncobj_destroy(device->Fd, syncobj) == 0);
    V3DTestSettle();
}

/**
 * Device close while a job runs: the sync object, the newest job and the
 * buffers are let go of, the session closes when the job has ended, and a
 * sync file of the job can still be closed afterwards.
 */
static void
__CloseWhileRunning(void)
{
    struct V3DTestDevice device;
    struct V3DTestScene scene;
    struct drm_v3d_submit_cl submit;
    uint32_t syncobj;
    int file;

    V3DTestOpenOrAbort(&device);
    V3DTestCreateScene(device.Fd, &scene);
    assert(v3d_vali_syncobj_create(device.Fd, 0, &syncobj) == 0);
    g_v3dTest.Gpu.JobTicks = TEST_LONG_JOB;
    V3DTestSceneJob(&scene, &submit);
    submit.out_sync = syncobj;
    assert(__Submit(device.Fd, &submit) == 0);
    assert(v3d_vali_syncobj_export_sync_file(device.Fd, syncobj, &file) == 0);
    submit.out_sync = 0;
    assert(__Submit(device.Fd, &submit) == 0);
    g_v3dTest.Gpu.JobTicks = 2;

    V3DTestClose(&device);
    assert(v3d_vali_sync_file_close(file) == 0);
    V3DTestSettle();
}

int
main(void)
{
    struct V3DTestDevice device;
    struct V3DTestScene scene;

    V3DTestStartService("submit-lifetime", V3DTestServiceV3d42);
    V3DTestOpenOrAbort(&device);
    V3DTestCreateScene(device.Fd, &scene);

    __NoOutput(&device, &scene);
    __Output(&device, &scene);
    __FullTable(&device, &scene);
    __FailedWait(&device, &scene);
    __HeldTable(&device, &scene);
    __Frames(&device, &scene);
    // Last, because a job whose replies were both lost keeps its job slot
    // until the session closes.
    __LostReplies(&device, &scene);

    V3DTestCloseScene(device.Fd, &scene);
    V3DTestClose(&device);
    __CloseWhileRunning();
    V3DTestStop();
    puts("v3d vali SUBMIT_CL lifetimes: jobs without an output, outputs and sync files, lost "
         "replies, a full job table, a failed wait for the newest job, a table held by sync files, a run of frames and device "
         "close with a running job passed");
    return 0;
}
