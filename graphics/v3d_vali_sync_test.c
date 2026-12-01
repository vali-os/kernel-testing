/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The V3D device layer of Mesa against the real service: sync objects. Jobs
 * are test fills on the layer's session. The private step
 * v3d_vali_syncobj_set_completion gives their completions to sync objects, as
 * the submit path will.
 */
#include "v3d_vali_fixture.h"
#include <drm-uapi/drm.h>
#include <v3d_vali.h>
#include <assert.h>
#include <errno.h>
#include <stdio.h>

#define TEST_SIZE 64U
#define TEST_NSEC_PER_MSEC INT64_C(1000000)
// A job that does not end while the test waits for something else.
#define TEST_LONG_DELAY 1000U

/** An absolute deadline this many milliseconds from now, as Mesa computes it. */
static int64_t
__In(
    _In_    int64_t milliseconds)
{
    return (int64_t)V3DTestNow() + milliseconds * TEST_NSEC_PER_MSEC;
}

/** Sync objects created signaled and created without a fence. */
static void
__Created(
    _In_    struct V3DTestDevice* device)
{
    uint32_t signaled;
    uint32_t empty;
    uint32_t handles[2];
    uint32_t first = 77;
    int file;

    assert(v3d_vali_syncobj_create(device->Fd, DRM_SYNCOBJ_CREATE_SIGNALED, &signaled) == 0);
    assert(v3d_vali_syncobj_create(device->Fd, 0, &empty) == 0);
    V3DTestResetCounts();

    // Signaled: every wait succeeds at once, without asking the service.
    assert(v3d_vali_syncobj_wait(device->Fd, &signaled, 1, 0, 0, &first) == 0 && first == 0);
    assert(v3d_vali_syncobj_wait(device->Fd, &signaled, 1, INT64_MAX, 0, NULL) == 0);
    assert(v3d_vali_syncobj_wait(device->Fd, &signaled, 1, -5, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL) == 0);
    assert(g_v3dTest.Calls == 0);

    // Without a fence: DRM refuses the wait and the export.
    handles[0] = signaled;
    handles[1] = empty;
    assert(v3d_vali_syncobj_wait(device->Fd, &empty, 1, 0, 0, NULL) == -EINVAL);
    assert(v3d_vali_syncobj_wait(device->Fd, handles, 2, 0, 0, NULL) == -EINVAL);
    assert(v3d_vali_syncobj_wait(device->Fd, &empty, 1, 0,
        DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, NULL) == -ENOSYS);
    errno = 0;
    assert(v3d_vali_syncobj_export_sync_file(device->Fd, empty, &file) == -1 && errno == EINVAL);
    assert(g_v3dTest.Calls == 0);

    // WAIT_DEADLINE is a hint the layer accepts.
    assert(v3d_vali_syncobj_wait(device->Fd, &signaled, 1, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE, NULL) == 0);
    assert(v3d_vali_syncobj_destroy(device->Fd, signaled) == 0);
    assert(v3d_vali_syncobj_destroy(device->Fd, empty) == 0);
}

/**
 * A sync object with a pending job: a poll answers at once, a deadline before
 * the job ends runs out and not early, and a deadline after it succeeds.
 */
static void
__WaitForJob(
    _In_    struct V3DTestDevice* device,
    _In_    uint32_t              buffer)
{
    struct ctt_graphicsobjectref completion;
    uint32_t syncobj;
    uint64_t start;

    g_v3dTest.Mode = V3DTestDeviceStopped;
    syncobj = V3DTestJobSyncobj(device, buffer, TEST_SIZE, 5, &completion);

    V3DTestResetCounts();
    assert(v3d_vali_syncobj_wait(device->Fd, &syncobj, 1, 0, 0, NULL) == -ETIME);
    assert(v3d_vali_syncobj_wait(device->Fd, &syncobj, 1, -1, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL) == -ETIME);
    // A deadline that has passed is a poll too.
    assert(v3d_vali_syncobj_wait(device->Fd, &syncobj, 1, __In(-1), 0, NULL) == -ETIME);
    assert(g_v3dTest.ProgressSteps == 0);

    start = V3DTestNow();
    assert(v3d_vali_syncobj_wait(device->Fd, &syncobj, 1, __In(20), 0, NULL) == -ETIME);
    assert(V3DTestNow() - start >= 20 * (uint64_t)TEST_NSEC_PER_MSEC);
    assert(V3DTestPoll(device, &completion) == OS_EINPROGRESS);

    g_v3dTest.Mode = V3DTestDeviceRunning;
    assert(v3d_vali_syncobj_wait(device->Fd, &syncobj, 1, __In(10000), 0, NULL) == 0);
    assert(V3DTestPoll(device, &completion) == OS_EOK);
    assert(v3d_vali_syncobj_wait(device->Fd, &syncobj, 1, 0, 0, NULL) == 0);
    g_v3dTest.Mode = V3DTestDeviceStopped;

    // Destroy lets go of the last holder, so the completion is released.
    assert(v3d_vali_syncobj_destroy(device->Fd, syncobj) == 0);
    assert(V3DTestPoll(device, &completion) == OS_ENOENT);
    errno = 0;
    assert(v3d_vali_syncobj_destroy(device->Fd, syncobj) == -1 && errno == EINVAL);
}

/** A job that ended with a failure has ended. Its sync object is signaled. */
static void
__FailedJob(
    _In_    struct V3DTestDevice* device,
    _In_    uint32_t              buffer)
{
    uint32_t syncobj;

    g_v3dTest.Backend.Execution.Result = OS_EDEVFAULT;
    syncobj = V3DTestJobSyncobj(device, buffer, TEST_SIZE, 1, NULL);
    g_v3dTest.Backend.Execution.Result = OS_EOK;

    g_v3dTest.Mode = V3DTestDeviceRunning;
    assert(v3d_vali_syncobj_wait(device->Fd, &syncobj, 1, INT64_MAX, 0, NULL) == 0);
    g_v3dTest.Mode = V3DTestDeviceStopped;
    assert(v3d_vali_syncobj_destroy(device->Fd, syncobj) == 0);
}

/**
 * Several sync objects. With WAIT_ALL the wait ends when all have signaled,
 * and first_signaled is not written. Without WAIT_ALL the answer comes from
 * what has ended already, and first_signaled names the first signaled one.
 * When none has ended and the deadline has not passed, the layer cannot wait:
 * the contract has no wait on several completions, so it answers -ENOSYS.
 * One sync object without WAIT_ALL is waited for with its deadline.
 */
static void
__WaitSeveral(
    _In_    struct V3DTestDevice* device,
    _In_    uint32_t              shortBuffer,
    _In_    uint32_t              longBuffer)
{
    struct ctt_graphicsobjectref shortJob;
    struct ctt_graphicsobjectref longJob;
    uint32_t handles[3];
    uint32_t first = 77;

    // Jobs of one context run in order, so the short job is submitted first.
    // Its sync object comes second, so first_signaled must name index 1.
    g_v3dTest.Mode = V3DTestDeviceStopped;
    handles[1] = V3DTestJobSyncobj(device, shortBuffer, TEST_SIZE, 3, &shortJob);
    handles[0] = V3DTestJobSyncobj(device, longBuffer, TEST_SIZE, 300, &longJob);
    assert(v3d_vali_syncobj_create(device->Fd, DRM_SYNCOBJ_CREATE_SIGNALED, &handles[2]) == 0);

    // Polls: one signaled object ends a wait for any, not a wait for all.
    assert(v3d_vali_syncobj_wait(device->Fd, handles, 2, 0, 0, &first) == -ETIME && first == 77);
    assert(v3d_vali_syncobj_wait(device->Fd, handles, 3, 0, 0, &first) == 0 && first == 2);
    first = 77;
    assert(v3d_vali_syncobj_wait(device->Fd, handles, 3, 0,
        DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, &first) == -ETIME);

    // Nothing has ended and the deadline lies ahead: no wait is possible.
    V3DTestResetCounts();
    assert(v3d_vali_syncobj_wait(device->Fd, handles, 2, __In(20), 0, &first) == -ENOSYS);
    assert(first == 77 && g_v3dTest.ProgressSteps == 0 && g_v3dTest.Calls == 2);

    // One sync object is waited for. The short job ends, the long one runs on.
    g_v3dTest.Mode = V3DTestDeviceRunning;
    assert(v3d_vali_syncobj_wait(device->Fd, &handles[1], 1, __In(10000), 0, &first) == 0);
    assert(first == 0);
    assert(V3DTestPoll(device, &longJob) == OS_EINPROGRESS);

    // The short job has ended, so a wait for any answers with its index.
    first = 77;
    assert(v3d_vali_syncobj_wait(device->Fd, handles, 2, __In(10000), 0, &first) == 0);
    assert(first == 1);
    assert(V3DTestPoll(device, &longJob) == OS_EINPROGRESS);

    // A wait for all ends only when the long job has ended too.
    first = 77;
    assert(v3d_vali_syncobj_wait(device->Fd, handles, 3, __In(10000),
        DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, &first) == 0);
    assert(first == 77);
    assert(V3DTestPoll(device, &longJob) == OS_EOK);
    g_v3dTest.Mode = V3DTestDeviceStopped;

    assert(v3d_vali_syncobj_destroy(device->Fd, handles[0]) == 0);
    assert(v3d_vali_syncobj_destroy(device->Fd, handles[1]) == 0);
    assert(v3d_vali_syncobj_destroy(device->Fd, handles[2]) == 0);
    assert(V3DTestPoll(device, &shortJob) == OS_ENOENT);
    assert(V3DTestPoll(device, &longJob) == OS_ENOENT);
}

/**
 * A completion the service no longer has when the sync object, its last
 * holder, is destroyed. Destroy reports the failed release, and the handle
 * is gone anyway.
 */
static void
__GoneBehindLayer(
    _In_    struct V3DTestDevice* device,
    _In_    uint32_t              buffer)
{
    struct ctt_graphicsobjectref completion;
    uint32_t syncobj;

    syncobj = V3DTestJobSyncobj(device, buffer, TEST_SIZE, 1, &completion);
    V3DTestReleaseCompletion(device, &completion);
    errno = 0;
    assert(v3d_vali_syncobj_destroy(device->Fd, syncobj) == -1 && errno == ENOENT);
    errno = 0;
    assert(v3d_vali_syncobj_destroy(device->Fd, syncobj) == -1 && errno == EINVAL);
    V3DTestSettle();
}

/**
 * Replacing the completion a sync object names, as a later submission does.
 * The old completion is released when its last holder goes, and the sync
 * object answers for the new job only. Two sync objects that name the same
 * completion share it, and it is released after both are gone.
 */
static void
__Replace(
    _In_    struct V3DTestDevice* device,
    _In_    uint32_t              buffer)
{
    struct ctt_graphicsobjectref older;
    struct ctt_graphicsobjectref newer;
    uint32_t syncobj;
    uint32_t sharing;

    g_v3dTest.Mode = V3DTestDeviceRunning;
    syncobj = V3DTestJobSyncobj(device, buffer, TEST_SIZE, 1, &older);
    assert(v3d_vali_syncobj_wait(device->Fd, &syncobj, 1, INT64_MAX, 0, NULL) == 0);
    g_v3dTest.Mode = V3DTestDeviceStopped;

    newer = V3DTestFill(device, buffer, TEST_SIZE, 0x22, TEST_LONG_DELAY);
    assert(v3d_vali_syncobj_set_completion(device->Fd, syncobj, &newer) == 0);
    assert(V3DTestPoll(device, &older) == OS_ENOENT);
    assert(v3d_vali_syncobj_wait(device->Fd, &syncobj, 1, 0, 0, NULL) == -ETIME);

    // Naming the completion it already names changes nothing.
    assert(v3d_vali_syncobj_set_completion(device->Fd, syncobj, &newer) == 0);
    assert(V3DTestPoll(device, &newer) == OS_EINPROGRESS);

    // A second sync object for the same job, as with several output syncs.
    assert(v3d_vali_syncobj_create(device->Fd, DRM_SYNCOBJ_CREATE_SIGNALED, &sharing) == 0);
    assert(v3d_vali_syncobj_set_completion(device->Fd, sharing, &newer) == 0);
    assert(v3d_vali_syncobj_wait(device->Fd, &sharing, 1, 0, 0, NULL) == -ETIME);
    assert(v3d_vali_syncobj_destroy(device->Fd, syncobj) == 0);
    assert(V3DTestPoll(device, &newer) == OS_EINPROGRESS);
    assert(v3d_vali_syncobj_destroy(device->Fd, sharing) == 0);
    assert(V3DTestPoll(device, &newer) == OS_ENOENT);
    V3DTestSettle();
}

int
main(void)
{
    struct V3DTestDevice device;
    uint32_t shortBuffer;
    uint32_t longBuffer;

    V3DTestStart("sync");
    V3DTestOpenOrAbort(&device);
    shortBuffer = V3DTestCreateBuffer(device.Fd, TEST_SIZE, NULL);
    longBuffer = V3DTestCreateBuffer(device.Fd, TEST_SIZE, NULL);
    __Created(&device);
    __WaitForJob(&device, shortBuffer);
    __FailedJob(&device, shortBuffer);
    __WaitSeveral(&device, shortBuffer, longBuffer);
    __Replace(&device, shortBuffer);
    __GoneBehindLayer(&device, shortBuffer);
    V3DTestClose(&device);
    V3DTestStop();
    puts("v3d vali sync objects: created states, waits with deadlines, a failed job, "
         "WAIT_ALL and wait for any, replacing and sharing completions, a completion gone "
         "behind the layer passed");
    return 0;
}
