/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The V3D device layer of Mesa against the real service: how
 * DRM_IOCTL_V3D_SUBMIT_CL becomes a graphics_v3d.submit_cl command list. The
 * service runs the V3D extension with the hardware double of a V3D 4.2. Its
 * describe_gpu answer has feature bit 9 cleared, so the layer sends list
 * jobs with an access list. v3d_vali_session_test.c covers session jobs.
 *
 * Each test checks two things: what the layer sent (V3DTestSubmitRecord), and
 * the GPU addresses the double received in Prepare, which must be the
 * addresses the driver wrote into the request.
 */
#include "v3d_vali_fixture.h"
#include <drm-uapi/drm.h>
#include <v3d_vali.h>
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

// The access mode the layer gives every buffer: write.
#define TEST_MODE_WRITE 2U
// A sync object handle that the device never gave out.
#define TEST_UNKNOWN_SYNCOBJ 0x7777U
// An address no buffer of the test holds.
#define TEST_NOWHERE 0xdead0000U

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

/** The service reference of the GPU mapping of a layer buffer. */
static struct ctt_graphicsobjectref
__Mapping(
    _In_    int      fd,
    _In_    uint32_t handle)
{
    struct ctt_graphicsobjectref buffer;
    struct ctt_graphicsobjectref mapping;

    assert(v3d_vali_buffer_references(fd, handle, &buffer, &mapping) == 0);
    return mapping;
}

static bool
__SameReference(
    _In_    const struct ctt_graphicsobjectref* left,
    _In_    const struct ctt_graphicsobjectref* right)
{
    return left->Slot == right->Slot && left->Generation == right->Generation &&
        left->Type == right->Type;
}

static void
__ExpectPosition(
    _In_    const struct ctt_graphicsv3dposition* position,
    _In_    int                                   fd,
    _In_    uint32_t                              handle,
    _In_    uint64_t                              offset)
{
    struct ctt_graphicsobjectref mapping = __Mapping(fd, handle);

    assert(__SameReference(&position->Mapping, &mapping));
    assert(position->Offset == offset);
}

static void
__ExpectRange(
    _In_    const struct ctt_graphicsmappingrange* range,
    _In_    int                                    fd,
    _In_    uint32_t                               handle,
    _In_    uint64_t                               offset,
    _In_    uint64_t                               length)
{
    struct ctt_graphicsobjectref mapping = __Mapping(fd, handle);

    assert(__SameReference(&range->Mapping, &mapping));
    assert(range->Offset == offset && range->Length == length);
}

static bool
__IsZeroPosition(
    _In_    const struct ctt_graphicsv3dposition* position)
{
    return position->Mapping.Slot == 0 && position->Mapping.Generation == 0 &&
        position->Mapping.Type == 0 && position->Offset == 0;
}

static bool
__IsZeroRange(
    _In_    const struct ctt_graphicsmappingrange* range)
{
    return range->Mapping.Slot == 0 && range->Mapping.Generation == 0 &&
        range->Mapping.Type == 0 && range->Offset == 0 && range->Length == 0;
}

/**
 * Requests the layer refuses before it sends anything: fields it does not
 * serve, malformed fields, unknown buffers and too many buffers. A refused
 * request uses no request ID. This runs first on its device, so it also
 * shows that the GPU description and the job limits are read once, and only
 * when the handles are looked at.
 */
static void
__Refused(
    _In_    struct V3DTestDevice*      device,
    _In_    const struct V3DTestScene* scene)
{
    struct drm_v3d_submit_cl submit;
    uint32_t handles[5];
    uint32_t stale;

    V3DTestResetCounts();
    V3DTestSceneJob(scene, &submit);
    submit.pad = 1;
    EXPECT_FAILURE(__Submit(device->Fd, &submit), EINVAL);
    V3DTestSceneJob(scene, &submit);
    submit.flags = DRM_V3D_SUBMIT_CL_FLUSH_CACHE;
    EXPECT_FAILURE(__Submit(device->Fd, &submit), EINVAL);
    submit.flags = DRM_V3D_SUBMIT_EXTENSION;
    EXPECT_FAILURE(__Submit(device->Fd, &submit), EINVAL);
    submit.flags = 0x4;
    EXPECT_FAILURE(__Submit(device->Fd, &submit), EINVAL);
    submit.flags = 0;
    submit.perfmon_id = 1;
    EXPECT_FAILURE(__Submit(device->Fd, &submit), ENOENT);
    submit.perfmon_id = 0;
    submit.bo_handle_count = 0;
    EXPECT_FAILURE(__Submit(device->Fd, &submit), EINVAL);
    submit.bo_handle_count = 4;
    submit.bo_handles = 0;
    EXPECT_FAILURE(__Submit(device->Fd, &submit), EFAULT);
    assert(g_v3dTest.Calls == 0);

    // The first look at the handles reads the GPU description and the job
    // limits, once.
    stale = V3DTestCreateBuffer(device->Fd, 4096, NULL);
    V3DTestCloseBuffer(device->Fd, stale);
    V3DTestResetCounts();
    memcpy(handles, scene->Handles, sizeof(scene->Handles));
    handles[3] = stale;
    V3DTestSceneJob(scene, &submit);
    submit.bo_handles = (uintptr_t)handles;
    EXPECT_FAILURE(__Submit(device->Fd, &submit), ENOENT);
    assert(g_v3dTest.Calls == 2);
    handles[3] = 0;
    EXPECT_FAILURE(__Submit(device->Fd, &submit), ENOENT);

    // Five buffers, one more than the service allows for a job.
    memcpy(handles, scene->Handles, sizeof(scene->Handles));
    handles[4] = scene->Target;
    submit.bo_handle_count = 5;
    EXPECT_FAILURE(__Submit(device->Fd, &submit), E2BIG);
    assert(g_v3dTest.Calls == 2 && g_v3dTest.Submits.Sent == 0);

    // A pointer in extensions is not read without the extension flag.
    V3DTestSceneJob(scene, &submit);
    submit.extensions = 1;
    assert(__Submit(device->Fd, &submit) == 0);
    assert(g_v3dTest.Submits.Sent == 1 && g_v3dTest.Submits.RequestId == 1);
}

/**
 * The typical job, as v3d_job_submit sends it: both lists, the tile memory,
 * and one sync object as rendering input and as output. The first job finds
 * it signaled and waits for nothing. The second one waits for the first job,
 * not for itself.
 */
static void
__Typical(
    _In_    struct V3DTestDevice*      device,
    _In_    const struct V3DTestScene* scene)
{
    const struct V3DTestSubmitRecord* sent = &g_v3dTest.Submits;
    struct GraphicsV3dDouble* gpu = &g_v3dTest.Gpu;
    struct ctt_graphicsobjectref first;
    struct drm_v3d_submit_cl submit;
    uint64_t requestId = sent->RequestId;
    uint32_t prepares = gpu->Test.Execution.PrepareCalls;
    uint32_t syncobj;
    uint32_t i;

    assert(v3d_vali_syncobj_create(device->Fd, DRM_SYNCOBJ_CREATE_SIGNALED, &syncobj) == 0);
    V3DTestSceneJob(scene, &submit);
    submit.in_sync_rcl = syncobj;
    submit.out_sync = syncobj;
    // The submission, and the release of the newest job before it.
    V3DTestResetCounts();
    assert(__Submit(device->Fd, &submit) == 0);
    assert(g_v3dTest.Calls == 2);
    assert(sent->RequestId == requestId + 1);
    first = sent->Completion;

    // What the layer sent.
    assert(sent->Commands.Accesses_count == 4);
    for (i = 0; i < 4; i++) {
        struct ctt_graphicsobjectref mapping = __Mapping(device->Fd, scene->Handles[i]);

        assert(__SameReference(&sent->Accesses[i].Mapping, &mapping));
        assert(sent->Accesses[i].Mode == TEST_MODE_WRITE);
    }
    __ExpectPosition(&sent->Commands.BinningStart, device->Fd, scene->Lists, 0);
    __ExpectPosition(&sent->Commands.BinningEnd, device->Fd, scene->Lists, V3D_TEST_SCENE_BINNING_LENGTH);
    __ExpectPosition(&sent->Commands.RenderingStart, device->Fd, scene->Lists, V3D_TEST_SCENE_RENDERING);
    __ExpectPosition(&sent->Commands.RenderingEnd, device->Fd, scene->Lists,
        V3D_TEST_SCENE_RENDERING + V3D_TEST_SCENE_RENDER_LENGTH);
    __ExpectRange(&sent->Commands.TileAllocation, device->Fd, scene->TileAllocation, 0, V3D_TEST_SCENE_TILE_BYTES);
    __ExpectRange(&sent->Commands.TileState, device->Fd, scene->TileState, 0, V3D_TEST_SCENE_STATE_BYTES);
    assert(sent->Commands.BinningDependencies_count == 0);
    assert(sent->Commands.RenderingDependencies_count == 0);
    assert(sent->Commands.Flags == 0);

    // What the hardware received: the addresses of the request.
    assert(gpu->Test.Execution.PrepareCalls == prepares + 1);
    assert(gpu->Prepared.Binning.Start == submit.bcl_start && gpu->Prepared.Binning.End == submit.bcl_end);
    assert(gpu->Prepared.Rendering.Start == submit.rcl_start && gpu->Prepared.Rendering.End == submit.rcl_end);
    assert(gpu->Prepared.TileAllocation.Address == submit.qma);
    assert(gpu->Prepared.TileAllocation.Length == submit.qms);
    assert(gpu->Prepared.TileState.Address == submit.qts);
    assert(gpu->Prepared.TileState.Length == V3D_TEST_SCENE_STATE_BYTES);
    assert(gpu->Test.Execution.PreparedCount == 4);
    for (i = 0; i < 4; i++) {
        assert(gpu->Test.Execution.Prepared[i].GpuAddress == scene->Addresses[i]);
        assert(gpu->Test.Execution.Prepared[i].Mode == GraphicsAccessWrite);
    }

    // The second job waits for the first one. The first completion is then
    // released: the sync object and the device both moved on to the second.
    V3DTestResetCounts();
    assert(__Submit(device->Fd, &submit) == 0);
    assert(sent->RequestId == requestId + 2);
    assert(sent->Commands.BinningDependencies_count == 0);
    assert(sent->Commands.RenderingDependencies_count == 1);
    assert(__SameReference(&sent->RenderingDependencies[0], &first));
    assert(!__SameReference(&sent->Completion, &first));
    assert(g_v3dTest.Calls == 2);
    assert(V3DTestPoll(device, &first) == OS_ENOENT);
    assert(V3DTestPoll(device, &sent->Completion) == OS_EINPROGRESS);

    g_v3dTest.Mode = V3DTestDeviceRunning;
    assert(v3d_vali_syncobj_wait(device->Fd, &syncobj, 1, INT64_MAX, 0, NULL) == 0);
    g_v3dTest.Mode = V3DTestDeviceStopped;
    assert(v3d_vali_syncobj_destroy(device->Fd, syncobj) == 0);
}

/**
 * Without a binning list (bcl_start equal to bcl_end) the tile memory and
 * the binning input are not looked at, as on Linux. With a binning list they
 * are: a binning input without a fence fails.
 */
static void
__NoBinning(
    _In_    struct V3DTestDevice*      device,
    _In_    const struct V3DTestScene* scene)
{
    const struct V3DTestSubmitRecord* sent = &g_v3dTest.Submits;
    struct GraphicsV3dDouble* gpu = &g_v3dTest.Gpu;
    struct drm_v3d_submit_cl submit;
    uint32_t empty;
    uint32_t sentBefore;

    assert(v3d_vali_syncobj_create(device->Fd, 0, &empty) == 0);
    V3DTestSceneJob(scene, &submit);
    submit.bcl_start = scene->Addresses[0] + 64;
    submit.bcl_end = submit.bcl_start;
    submit.qma = TEST_NOWHERE;
    submit.qms = 0;
    submit.qts = TEST_NOWHERE;
    submit.in_sync_bcl = empty;
    assert(__Submit(device->Fd, &submit) == 0);
    assert(__IsZeroPosition(&sent->Commands.BinningStart));
    assert(__IsZeroPosition(&sent->Commands.BinningEnd));
    assert(__IsZeroRange(&sent->Commands.TileAllocation));
    assert(__IsZeroRange(&sent->Commands.TileState));
    assert(sent->Commands.BinningDependencies_count == 0);
    assert(gpu->Prepared.Binning.Start == 0 && gpu->Prepared.Binning.End == 0);
    assert(gpu->Prepared.TileAllocation.Address == 0 && gpu->Prepared.TileState.Address == 0);
    assert(gpu->Prepared.Rendering.Start == submit.rcl_start);

    // A binning list makes the empty binning input an error, before sending.
    sentBefore = sent->Sent;
    V3DTestSceneJob(scene, &submit);
    submit.in_sync_bcl = empty;
    EXPECT_FAILURE(__Submit(device->Fd, &submit), EINVAL);
    submit.in_sync_bcl = 0;
    submit.in_sync_rcl = empty;
    EXPECT_FAILURE(__Submit(device->Fd, &submit), EINVAL);
    assert(sent->Sent == sentBefore);
    assert(v3d_vali_syncobj_destroy(device->Fd, empty) == 0);
}

/**
 * Each input sync object goes into its own dependency list. An unknown
 * handle and a signaled sync object add nothing. One sync object as both
 * inputs is in both lists.
 */
static void
__Dependencies(
    _In_    struct V3DTestDevice*      device,
    _In_    const struct V3DTestScene* scene)
{
    const struct V3DTestSubmitRecord* sent = &g_v3dTest.Submits;
    struct ctt_graphicsobjectref binning;
    struct ctt_graphicsobjectref rendering;
    struct drm_v3d_submit_cl submit;
    uint32_t binningSync;
    uint32_t renderingSync;
    uint32_t signaled;

    assert(v3d_vali_syncobj_create(device->Fd, 0, &binningSync) == 0);
    assert(v3d_vali_syncobj_create(device->Fd, 0, &renderingSync) == 0);
    assert(v3d_vali_syncobj_create(device->Fd, DRM_SYNCOBJ_CREATE_SIGNALED, &signaled) == 0);
    V3DTestSceneJob(scene, &submit);
    submit.out_sync = binningSync;
    assert(__Submit(device->Fd, &submit) == 0);
    binning = sent->Completion;
    submit.out_sync = renderingSync;
    assert(__Submit(device->Fd, &submit) == 0);
    rendering = sent->Completion;

    submit.out_sync = 0;
    submit.in_sync_bcl = binningSync;
    submit.in_sync_rcl = renderingSync;
    assert(__Submit(device->Fd, &submit) == 0);
    assert(sent->Commands.BinningDependencies_count == 1);
    assert(__SameReference(&sent->BinningDependencies[0], &binning));
    assert(sent->Commands.RenderingDependencies_count == 1);
    assert(__SameReference(&sent->RenderingDependencies[0], &rendering));

    submit.in_sync_bcl = TEST_UNKNOWN_SYNCOBJ;
    submit.in_sync_rcl = signaled;
    assert(__Submit(device->Fd, &submit) == 0);
    assert(sent->Commands.BinningDependencies_count == 0);
    assert(sent->Commands.RenderingDependencies_count == 0);

    submit.in_sync_bcl = renderingSync;
    submit.in_sync_rcl = renderingSync;
    assert(__Submit(device->Fd, &submit) == 0);
    assert(sent->Commands.BinningDependencies_count == 1);
    assert(__SameReference(&sent->BinningDependencies[0], &rendering));
    assert(sent->Commands.RenderingDependencies_count == 1);
    assert(__SameReference(&sent->RenderingDependencies[0], &rendering));

    assert(v3d_vali_syncobj_destroy(device->Fd, binningSync) == 0);
    assert(v3d_vali_syncobj_destroy(device->Fd, renderingSync) == 0);
    assert(v3d_vali_syncobj_destroy(device->Fd, signaled) == 0);
    V3DTestSettle();
}

/** The tile ranges: the tile allocation must fit its buffer, and the tile state is the rest of its buffer. */
static void
__TileRanges(
    _In_    struct V3DTestDevice*      device,
    _In_    const struct V3DTestScene* scene)
{
    const struct V3DTestSubmitRecord* sent = &g_v3dTest.Submits;
    struct GraphicsV3dDouble* gpu = &g_v3dTest.Gpu;
    struct drm_v3d_submit_cl submit;
    uint32_t sentBefore = sent->Sent;

    V3DTestSceneJob(scene, &submit);
    submit.qms = 0;
    EXPECT_FAILURE(__Submit(device->Fd, &submit), EINVAL);
    submit.qms = V3D_TEST_SCENE_TILE_BYTES + 1;
    EXPECT_FAILURE(__Submit(device->Fd, &submit), EINVAL);
    submit.qma = scene->Addresses[1] + 4096;
    submit.qms = V3D_TEST_SCENE_TILE_BYTES - 4096 + 1;
    EXPECT_FAILURE(__Submit(device->Fd, &submit), EINVAL);
    submit.qma = TEST_NOWHERE;
    EXPECT_FAILURE(__Submit(device->Fd, &submit), EINVAL);
    V3DTestSceneJob(scene, &submit);
    submit.qts = TEST_NOWHERE;
    EXPECT_FAILURE(__Submit(device->Fd, &submit), EINVAL);
    assert(sent->Sent == sentBefore);

    // A tile allocation that ends at the end of its buffer, and a tile state
    // that starts inside its buffer.
    V3DTestSceneJob(scene, &submit);
    submit.qma = scene->Addresses[1] + 4096;
    submit.qms = V3D_TEST_SCENE_TILE_BYTES - 4096;
    submit.qts = scene->Addresses[2] + 1024;
    assert(__Submit(device->Fd, &submit) == 0);
    __ExpectRange(&sent->Commands.TileAllocation, device->Fd, scene->TileAllocation, 4096,
        V3D_TEST_SCENE_TILE_BYTES - 4096);
    __ExpectRange(&sent->Commands.TileState, device->Fd, scene->TileState, 1024,
        V3D_TEST_SCENE_STATE_BYTES - 1024);
    assert(gpu->Prepared.TileAllocation.Address == submit.qma);
    assert(gpu->Prepared.TileAllocation.Length == submit.qms);
    assert(gpu->Prepared.TileState.Address == submit.qts);
    assert(gpu->Prepared.TileState.Length == V3D_TEST_SCENE_STATE_BYTES - 1024);

    // A tile allocation shorter than the rest of its buffer keeps its length.
    V3DTestSceneJob(scene, &submit);
    submit.qms = 4096;
    assert(__Submit(device->Fd, &submit) == 0);
    __ExpectRange(&sent->Commands.TileAllocation, device->Fd, scene->TileAllocation, 0, 4096);
    assert(gpu->Prepared.TileAllocation.Length == 4096);
    V3DTestSettle();
}

/**
 * Where an address belongs. Two buffers that touch: an end at the end of the
 * first one names the first one, a start at the start of the second one
 * names the second one, and a list may start in one and end in the other.
 * Only the named buffers count. A buffer that is not page sized leaves a gap
 * in the address space that no buffer holds.
 */
static void
__Addresses(
    _In_    struct V3DTestDevice* device)
{
    const struct V3DTestSubmitRecord* sent = &g_v3dTest.Submits;
    struct GraphicsV3dDouble* gpu = &g_v3dTest.Gpu;
    struct drm_v3d_submit_cl submit = { 0 };
    uint32_t handles[2];
    uint32_t first;
    uint32_t second;
    uint32_t odd;
    uint32_t firstAddress;
    uint32_t secondAddress;
    uint32_t oddAddress;
    uint32_t sentBefore;

    first = V3DTestCreateBuffer(device->Fd, 4096, &firstAddress);
    second = V3DTestCreateBuffer(device->Fd, 4096, &secondAddress);
    assert(secondAddress == firstAddress + 4096);
    handles[0] = first;
    handles[1] = second;
    submit.bo_handles = (uintptr_t)handles;
    submit.bo_handle_count = 2;

    // An end at the end of the first buffer names the first buffer.
    submit.rcl_start = secondAddress - 64;
    submit.rcl_end = secondAddress;
    assert(__Submit(device->Fd, &submit) == 0);
    __ExpectPosition(&sent->Commands.RenderingStart, device->Fd, first, 4096 - 64);
    __ExpectPosition(&sent->Commands.RenderingEnd, device->Fd, first, 4096);
    assert(gpu->Prepared.Rendering.End == secondAddress);

    // A start at the start of the second buffer names the second buffer.
    submit.rcl_start = secondAddress;
    submit.rcl_end = secondAddress + 64;
    assert(__Submit(device->Fd, &submit) == 0);
    __ExpectPosition(&sent->Commands.RenderingStart, device->Fd, second, 0);
    __ExpectPosition(&sent->Commands.RenderingEnd, device->Fd, second, 64);

    // A list that starts in the first buffer and ends in the second one.
    submit.rcl_start = firstAddress + 4000;
    submit.rcl_end = secondAddress + 32;
    assert(__Submit(device->Fd, &submit) == 0);
    __ExpectPosition(&sent->Commands.RenderingStart, device->Fd, first, 4000);
    __ExpectPosition(&sent->Commands.RenderingEnd, device->Fd, second, 32);
    assert(gpu->Prepared.Rendering.Start == submit.rcl_start);
    assert(gpu->Prepared.Rendering.End == submit.rcl_end);

    // With the first buffer alone: an end at its first byte and a start just
    // past it are in no named buffer. So is an address of the second buffer,
    // which is a buffer of the device but not of the job.
    sentBefore = sent->Sent;
    submit.bo_handle_count = 1;
    submit.rcl_start = firstAddress;
    submit.rcl_end = firstAddress;
    EXPECT_FAILURE(__Submit(device->Fd, &submit), EINVAL);
    submit.rcl_start = secondAddress;
    submit.rcl_end = secondAddress + 64;
    EXPECT_FAILURE(__Submit(device->Fd, &submit), EINVAL);
    submit.rcl_start = firstAddress + 64;
    submit.rcl_end = secondAddress + 1;
    EXPECT_FAILURE(__Submit(device->Fd, &submit), EINVAL);
    assert(sent->Sent == sentBefore);

    // A binning list in the first buffer, then with each end of it nowhere.
    submit.rcl_end = firstAddress + 128;
    submit.qma = firstAddress;
    submit.qms = 4096;
    submit.qts = firstAddress;
    submit.bcl_start = firstAddress;
    submit.bcl_end = firstAddress + 32;
    assert(__Submit(device->Fd, &submit) == 0);
    sentBefore = sent->Sent;
    submit.bcl_end = TEST_NOWHERE;
    EXPECT_FAILURE(__Submit(device->Fd, &submit), EINVAL);
    submit.bcl_start = TEST_NOWHERE;
    submit.bcl_end = firstAddress + 32;
    EXPECT_FAILURE(__Submit(device->Fd, &submit), EINVAL);
    assert(sent->Sent == sentBefore);
    V3DTestSettle();

    // A buffer of 4000 bytes: its last 96 page bytes belong to no buffer,
    // and an end may sit at its last byte plus one.
    V3DTestCloseBuffer(device->Fd, second);
    odd = V3DTestCreateBuffer(device->Fd, 4000, &oddAddress);
    handles[1] = odd;
    submit.bo_handle_count = 2;
    submit.bcl_start = 0;
    submit.bcl_end = 0;
    submit.qma = 0;
    submit.qms = 0;
    submit.qts = 0;
    submit.rcl_start = oddAddress + 4000;
    submit.rcl_end = oddAddress + 4064;
    EXPECT_FAILURE(__Submit(device->Fd, &submit), EINVAL);
    submit.rcl_start = oddAddress + 3936;
    submit.rcl_end = oddAddress + 4001;
    EXPECT_FAILURE(__Submit(device->Fd, &submit), EINVAL);
    submit.rcl_end = oddAddress + 4000;
    assert(__Submit(device->Fd, &submit) == 0);
    __ExpectPosition(&sent->Commands.RenderingEnd, device->Fd, odd, 4000);
    V3DTestSettle();

    V3DTestCloseBuffer(device->Fd, first);
    V3DTestCloseBuffer(device->Fd, odd);
}

/**
 * A service whose jobs may wait for one completion. A job with both inputs
 * fails with E2BIG before it is sent, and one with a single input is sent.
 */
static void
__FewDependencies(void)
{
    const struct V3DTestSubmitRecord* sent = &g_v3dTest.Submits;
    struct V3DTestDevice device;
    struct V3DTestScene scene;
    struct drm_v3d_submit_cl submit;
    uint32_t syncobj;

    V3DTestStartV3d("submit-dependencies", V3DTestServiceV3d42, 1);
    V3DTestOpenOrAbort(&device);
    V3DTestCreateScene(device.Fd, &scene);
    assert(v3d_vali_syncobj_create(device.Fd, 0, &syncobj) == 0);
    V3DTestSceneJob(&scene, &submit);
    submit.out_sync = syncobj;
    assert(__Submit(device.Fd, &submit) == 0);

    submit.in_sync_bcl = syncobj;
    submit.in_sync_rcl = syncobj;
    EXPECT_FAILURE(__Submit(device.Fd, &submit), E2BIG);
    assert(sent->Sent == 1);
    submit.in_sync_bcl = 0;
    assert(__Submit(device.Fd, &submit) == 0);
    assert(sent->Sent == 2 && sent->Commands.RenderingDependencies_count == 1);

    assert(v3d_vali_syncobj_destroy(device.Fd, syncobj) == 0);
    V3DTestCloseScene(device.Fd, &scene);
    V3DTestClose(&device);
    V3DTestSettle();
    V3DTestStop();
}

int
main(void)
{
    struct V3DTestDevice device;
    struct V3DTestScene scene;

    V3DTestStartService("submit", V3DTestServiceV3d42);
    g_v3dTest.ReplyFault = V3DTestReplyNoSessionJobs;
    V3DTestOpenOrAbort(&device);
    V3DTestCreateScene(device.Fd, &scene);

    __Refused(&device, &scene);
    V3DTestSettle();
    __Typical(&device, &scene);
    __NoBinning(&device, &scene);
    __Dependencies(&device, &scene);
    __TileRanges(&device, &scene);
    __Addresses(&device);

    V3DTestCloseScene(device.Fd, &scene);
    V3DTestClose(&device);
    V3DTestSettle();
    V3DTestStop();
    __FewDependencies();
    puts("v3d vali SUBMIT_CL: refused fields, the typical job as the hardware sees it, jobs "
         "without binning, the dependencies of each list, the tile ranges, the buffers that "
         "addresses belong to, and the dependency limit passed");
    return 0;
}
