/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * SUBMIT_CL of the V3D device layer of Mesa as a session job: when
 * describe_gpu sets feature bit 9, the layer sends Flags bit 0 and no access
 * list, and the number of handles has no limit. The service runs the V3D
 * extension with the hardware double of a V3D 4.2, whose jobs may name 4
 * accesses. With the bit cleared the layer sends the list form, with its
 * limit. v3d_vali_submit_test.c covers the rest of the list form, and
 * v3d_vali_many_buffers_test.c a session job that names 500 buffers.
 */
#include "v3d_vali_fixture.h"
#include <drm-uapi/drm.h>
#include <v3d_vali.h>
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#define TEST_BUFFER_BYTES 4096U
// An address that no buffer of the test holds.
#define TEST_NOWHERE      0xdead0000U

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

/**
 * The first submission of a device that never asked GET_PARAM: it reads the
 * GPU description and the job limits itself, then sends a session job. The
 * hardware gets the addresses of the request, and the service names only the
 * mappings the lists and tile ranges point at.
 */
static void
__FirstSubmission(
    _In_    struct V3DTestDevice*      device,
    _In_    const struct V3DTestScene* scene)
{
    const struct V3DTestSubmitRecord* sent = &g_v3dTest.Submits;
    struct GraphicsV3dDouble*         gpu = &g_v3dTest.Gpu;
    struct drm_v3d_submit_cl          submit;

    V3DTestSceneJob(scene, &submit);
    V3DTestResetCounts();
    assert(__Submit(device->Fd, &submit) == 0);
    assert(g_v3dTest.Calls == 3);
    assert(sent->Sent == 1 && sent->RequestId == 1);
    assert(sent->Commands.Flags == 1 && sent->Commands.Accesses_count == 0);
    assert(gpu->Prepared.Binning.Start == submit.bcl_start && gpu->Prepared.Binning.End == submit.bcl_end);
    assert(gpu->Prepared.Rendering.Start == submit.rcl_start && gpu->Prepared.Rendering.End == submit.rcl_end);
    assert(gpu->Prepared.TileAllocation.Address == submit.qma);
    assert(gpu->Prepared.TileState.Address == submit.qts);
    assert(gpu->Test.Execution.PreparedCount == 3);
    assert(gpu->Test.Execution.Prepared[0].GpuAddress == scene->Addresses[0]);
    assert(gpu->Test.Execution.Prepared[1].GpuAddress == scene->Addresses[1]);
    assert(gpu->Test.Execution.Prepared[2].GpuAddress == scene->Addresses[2]);
    V3DTestSettle();
}

/**
 * More handles than the job limit of the session are sent: the session form
 * has no limit. Every handle must still exist, and every address must lie in
 * a buffer the job names, also when another buffer of the device holds it.
 * A refused job sends nothing and uses no request ID.
 */
static void
__Handles(
    _In_    struct V3DTestDevice*      device,
    _In_    const struct V3DTestScene* scene)
{
    const struct V3DTestSubmitRecord* sent = &g_v3dTest.Submits;
    struct drm_v3d_submit_cl          submit;
    uint32_t                          handles[6];
    uint32_t                          extra[2];
    uint32_t                          stale;
    uint32_t                          before;

    extra[0] = V3DTestCreateBuffer(device->Fd, TEST_BUFFER_BYTES, NULL);
    extra[1] = V3DTestCreateBuffer(device->Fd, TEST_BUFFER_BYTES, NULL);
    memcpy(handles, scene->Handles, sizeof(scene->Handles));
    handles[4] = extra[0];
    handles[5] = extra[1];
    V3DTestSceneJob(scene, &submit);
    submit.bo_handles = (uintptr_t)handles;
    submit.bo_handle_count = 6;
    before = sent->Sent;
    assert(__Submit(device->Fd, &submit) == 0);
    assert(sent->Sent == before + 1 && sent->Commands.Accesses_count == 0);
    V3DTestSettle();

    // An unknown handle among them.
    V3DTestCloseBuffer(device->Fd, extra[1]);
    stale = extra[1];
    handles[5] = stale;
    before = sent->Sent;
    EXPECT_FAILURE(__Submit(device->Fd, &submit), ENOENT);

    // The tile state in a buffer of the device that the job does not name.
    V3DTestSceneJob(scene, &submit);
    handles[0] = scene->Lists;
    handles[1] = scene->TileAllocation;
    handles[2] = scene->Target;
    submit.bo_handles = (uintptr_t)handles;
    submit.bo_handle_count = 3;
    EXPECT_FAILURE(__Submit(device->Fd, &submit), EINVAL);
    V3DTestSceneJob(scene, &submit);
    submit.rcl_start = TEST_NOWHERE;
    EXPECT_FAILURE(__Submit(device->Fd, &submit), EINVAL);
    assert(sent->Sent == before);

    // The next job gets the next request ID.
    V3DTestSceneJob(scene, &submit);
    assert(__Submit(device->Fd, &submit) == 0);
    assert(sent->RequestId == 3);
    V3DTestSettle();
    V3DTestCloseBuffer(device->Fd, extra[0]);
}

/**
 * With feature bit 9 cleared the layer sends list jobs: an access list with
 * one write access for each handle, no flag, and E2BIG past the job limit.
 */
static void
__ListForm(void)
{
    const struct V3DTestSubmitRecord* sent = &g_v3dTest.Submits;
    struct V3DTestDevice              device;
    struct V3DTestScene               scene;
    struct drm_v3d_submit_cl          submit;
    uint32_t                          handles[5];

    V3DTestStartService("session-list", V3DTestServiceV3d42);
    g_v3dTest.ReplyFault = V3DTestReplyNoSessionJobs;
    V3DTestOpenOrAbort(&device);
    V3DTestCreateScene(device.Fd, &scene);
    memcpy(handles, scene.Handles, sizeof(scene.Handles));
    handles[4] = scene.Target;
    V3DTestSceneJob(&scene, &submit);
    submit.bo_handles = (uintptr_t)handles;
    submit.bo_handle_count = 5;
    EXPECT_FAILURE(__Submit(device.Fd, &submit), E2BIG);
    assert(sent->Sent == 0);
    V3DTestSceneJob(&scene, &submit);
    assert(__Submit(device.Fd, &submit) == 0);
    assert(sent->Commands.Flags == 0 && sent->Commands.Accesses_count == 4);
    assert(g_v3dTest.Gpu.Test.Execution.PreparedCount == 4);
    V3DTestCloseScene(device.Fd, &scene);
    V3DTestClose(&device);
    V3DTestSettle();
    V3DTestStop();
}

int
main(void)
{
    struct V3DTestDevice device;
    struct V3DTestScene  scene;

    V3DTestStartService("session", V3DTestServiceV3d42);
    V3DTestOpenOrAbort(&device);
    V3DTestCreateScene(device.Fd, &scene);
    __FirstSubmission(&device, &scene);
    __Handles(&device, &scene);
    V3DTestCloseScene(device.Fd, &scene);
    V3DTestClose(&device);
    V3DTestSettle();
    V3DTestStop();
    __ListForm();
    puts("v3d vali session jobs: the first submission without GET_PARAM, more handles than the job "
         "limit, unknown handles, addresses outside the named buffers and the list form passed");
    return 0;
}
