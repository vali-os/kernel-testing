/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The V3D device layer of Mesa with far more buffers than the old limit of
 * 64. One device keeps 1000 buffers alive, each with its own GPU address. A
 * full buffer table and a full session byte limit both fail
 * DRM_IOCTL_V3D_CREATE_BO with EBUSY and leave nothing behind. The service
 * runs the V3D extension with the hardware double of a V3D 4.2.
 *
 * The first device sees feature bit 9 cleared and sends a list job that
 * names 64 buffers, the most the list form allows. The second device sends
 * a session job that names 500 buffers, every second one. The service then
 * gets no list at all, and WAIT_BO waits only for buffers the job named.
 */
#include "shm_host.h"
#include "v3d_vali_fixture.h"
#include <drm-uapi/drm.h>
#include <v3d_vali.h>
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_BUFFERS        1000U
#define TEST_PAGE           4096U
// The session holds one page more than its 1000 one-page buffers. A full
// table and a full byte limit can then be reached one at a time.
#define TEST_SESSION_BYTES  ((TEST_BUFFERS + 1U) * TEST_PAGE)
#define TEST_BUFFER_BYTES   (4U * TEST_PAGE)
// The most buffers one job may name, as the V3D contract allows.
#define TEST_JOB_BUFFERS    64U
// The job names every 15th buffer: buffers 0, 15, ..., 945.
#define TEST_JOB_STRIDE     15U
#define TEST_BINNING_BYTES  256U
#define TEST_RENDER_BYTES   512U
#define TEST_GPU_LIMIT      UINT64_C(0x100000000)
// The session job names every second buffer: buffers 0, 2, ..., 998.
#define TEST_SESSION_BUFFERS 500U
#define TEST_SESSION_STRIDE  2U

/** Check a call result of -1 and its errno. */
#define EXPECT_FAILURE(call, error) do { \
        errno = 0;                       \
        assert((call) == -1);            \
        assert(errno == (error));        \
    } while (0)

static uint32_t g_handles[TEST_BUFFERS];
static uint32_t g_offsets[TEST_BUFFERS];
static uint32_t g_sizes[TEST_BUFFERS];

static int
__CreateBo(
    _In_    int                       fd,
    _InOut_ struct drm_v3d_create_bo* create)
{
    return v3d_vali_ioctl(fd, DRM_IOCTL_V3D_CREATE_BO, create);
}

static int
__CompareOffsets(
    _In_    const void* left,
    _In_    const void* right)
{
    uint32_t a = g_offsets[*(const uint32_t*)left];
    uint32_t b = g_offsets[*(const uint32_t*)right];

    return a < b ? -1 : (a > b ? 1 : 0);
}

/**
 * Every live buffer has a nonzero GPU address, lies below 4 GiB, and no two
 * of them overlap. The buffers are sorted by address and each one must end
 * at or before the next one starts.
 */
static void
__ExpectSeparateAddresses(void)
{
    static uint32_t order[TEST_BUFFERS];
    uint32_t        i;

    for (i = 0; i < TEST_BUFFERS; i++) {
        order[i] = i;
        assert(g_offsets[i] != 0);
        assert((uint64_t)g_offsets[i] + g_sizes[i] <= TEST_GPU_LIMIT);
    }
    qsort(order, TEST_BUFFERS, sizeof(order[0]), __CompareOffsets);
    for (i = 1; i < TEST_BUFFERS; i++) {
        assert((uint64_t)g_offsets[order[i - 1]] + g_sizes[order[i - 1]] <= g_offsets[order[i]]);
    }
}

static void
__CreateBuffers(
    _In_    int fd)
{
    uint32_t i;

    for (i = 0; i < TEST_BUFFERS; i++) {
        g_handles[i] = V3DTestCreateBuffer(fd, TEST_PAGE, &g_offsets[i]);
        g_sizes[i] = TEST_PAGE;
    }
    assert(V3DTestBackend()->Gpu.LiveMappings == TEST_BUFFERS);
    assert(g_graphicsShmHost.LiveStorage == TEST_BUFFERS);
    __ExpectSeparateAddresses();
}

/**
 * A CREATE_BO that the service refuses. It must leave no buffer, mapping or
 * storage behind, and no handle.
 */
static void
__ExpectRefused(
    _In_    int      fd,
    _In_    uint32_t size)
{
    struct drm_v3d_create_bo create = { .size = size };
    uint32_t                 mappings = V3DTestBackend()->Gpu.LiveMappings;
    uint32_t                 storage = g_graphicsShmHost.LiveStorage;

    EXPECT_FAILURE(__CreateBo(fd, &create), EBUSY);
    assert(create.handle == 0 && create.offset == 0);
    assert(V3DTestBackend()->Gpu.LiveMappings == mappings);
    assert(g_graphicsShmHost.LiveStorage == storage);
}

/**
 * The errno of a full buffer table, and of a full session byte limit. Both
 * are EBUSY. The driver's v3d_bo_alloc empties its buffer cache and tries
 * again after any failure of CREATE_BO, so it does not look at the errno.
 */
static void
__Limits(
    _In_    int fd)
{
    uint32_t reused = 500;

    // Every slot is in use, and one page of the byte limit is still free.
    __ExpectRefused(fd, TEST_PAGE);

    // One slot and two pages are free. Three pages do not fit the bytes.
    V3DTestCloseBuffer(fd, g_handles[reused]);
    __ExpectRefused(fd, 3 * TEST_PAGE);

    // Two pages fit, and take the freed slot.
    g_handles[reused] = V3DTestCreateBuffer(fd, 2 * TEST_PAGE, &g_offsets[reused]);
    g_sizes[reused] = 2 * TEST_PAGE;
    __ExpectSeparateAddresses();
    __ExpectRefused(fd, TEST_PAGE);
}

/**
 * A job that names 64 buffers from across the range. The binning list is in
 * the last of them, the rendering list in the first, and the tile memory in
 * the second and third. The hardware double must get the addresses that the
 * request gave.
 */
static void
__WideJob(
    _In_    int fd)
{
    struct GraphicsV3dDouble* gpu = &g_v3dTest.Gpu;
    struct drm_v3d_submit_cl  submit;
    uint32_t                  handles[TEST_JOB_BUFFERS];
    uint32_t                  chosen[TEST_JOB_BUFFERS];
    uint32_t                  prepares = gpu->Test.Execution.PrepareCalls;
    uint32_t                  sent = g_v3dTest.Submits.Sent;
    uint32_t                  i;

    for (i = 0; i < TEST_JOB_BUFFERS; i++) {
        chosen[i] = i * TEST_JOB_STRIDE;
        handles[i] = g_handles[chosen[i]];
    }
    memset(&submit, 0, sizeof(submit));
    submit.bcl_start = g_offsets[chosen[TEST_JOB_BUFFERS - 1]];
    submit.bcl_end = submit.bcl_start + TEST_BINNING_BYTES;
    submit.rcl_start = g_offsets[chosen[0]];
    submit.rcl_end = submit.rcl_start + TEST_RENDER_BYTES;
    submit.qma = g_offsets[chosen[1]];
    submit.qms = TEST_PAGE;
    submit.qts = g_offsets[chosen[2]];
    submit.bo_handles = (uintptr_t)handles;
    submit.bo_handle_count = TEST_JOB_BUFFERS;
    assert(v3d_vali_ioctl(fd, DRM_IOCTL_V3D_SUBMIT_CL, &submit) == 0);
    assert(g_v3dTest.Submits.Sent == sent + 1);

    // The service handed all 64 accesses to the double. It keeps the first
    // GRAPHICS_TEST_RECORDED_ACCESSES of them.
    assert(gpu->Test.Execution.PrepareCalls == prepares + 1);
    assert(gpu->Test.Execution.PreparedCount == TEST_JOB_BUFFERS);
    for (i = 0; i < GRAPHICS_TEST_RECORDED_ACCESSES; i++) {
        assert(gpu->Test.Execution.Prepared[i].GpuAddress == g_offsets[chosen[i]]);
    }
    assert(gpu->Prepared.Binning.Start == submit.bcl_start && gpu->Prepared.Binning.End == submit.bcl_end);
    assert(gpu->Prepared.Rendering.Start == submit.rcl_start && gpu->Prepared.Rendering.End == submit.rcl_end);
    assert(gpu->Prepared.TileAllocation.Address == submit.qma);
    assert(gpu->Prepared.TileState.Address == submit.qts);
    V3DTestSettle();
    assert(gpu->Test.Execution.CompletedJobs == 1);
}

/**
 * A session job that names 500 of the 1000 buffers. The binning list is in
 * the last of them, the rendering list in the first, and the tile memory in
 * the second and third. The service receives the flag and no access list,
 * and the double the addresses of the request and the four mappings they
 * lie in. A buffer the job named is busy until it ends, and one it did not
 * name is free at once, without a call.
 */
static void
__SessionJob(
    _In_    int fd)
{
    static uint32_t           handles[TEST_SESSION_BUFFERS];
    const struct V3DTestSubmitRecord* sent = &g_v3dTest.Submits;
    struct GraphicsV3dDouble* gpu = &g_v3dTest.Gpu;
    struct drm_v3d_submit_cl  submit;
    struct drm_v3d_wait_bo    wait;
    uint32_t                  last = (TEST_SESSION_BUFFERS - 1) * TEST_SESSION_STRIDE;
    uint32_t                  i;

    for (i = 0; i < TEST_SESSION_BUFFERS; i++) {
        handles[i] = g_handles[i * TEST_SESSION_STRIDE];
    }
    memset(&submit, 0, sizeof(submit));
    submit.bcl_start = g_offsets[last];
    submit.bcl_end = submit.bcl_start + TEST_BINNING_BYTES;
    submit.rcl_start = g_offsets[0];
    submit.rcl_end = submit.rcl_start + TEST_RENDER_BYTES;
    submit.qma = g_offsets[TEST_SESSION_STRIDE];
    submit.qms = TEST_PAGE;
    submit.qts = g_offsets[2 * TEST_SESSION_STRIDE];
    submit.bo_handles = (uintptr_t)handles;
    submit.bo_handle_count = TEST_SESSION_BUFFERS;
    assert(v3d_vali_ioctl(fd, DRM_IOCTL_V3D_SUBMIT_CL, &submit) == 0);
    assert(sent->Commands.Flags == 1 && sent->Commands.Accesses_count == 0);
    assert(gpu->Test.Execution.PreparedCount == 4);
    assert(gpu->Test.Execution.Prepared[0].GpuAddress == g_offsets[last]);
    assert(gpu->Test.Execution.Prepared[1].GpuAddress == g_offsets[0]);
    assert(gpu->Test.Execution.Prepared[2].GpuAddress == g_offsets[TEST_SESSION_STRIDE]);
    assert(gpu->Test.Execution.Prepared[3].GpuAddress == g_offsets[2 * TEST_SESSION_STRIDE]);
    assert(gpu->Prepared.Binning.Start == submit.bcl_start && gpu->Prepared.Binning.End == submit.bcl_end);
    assert(gpu->Prepared.Rendering.Start == submit.rcl_start && gpu->Prepared.Rendering.End == submit.rcl_end);
    assert(gpu->Prepared.TileAllocation.Address == submit.qma);
    assert(gpu->Prepared.TileState.Address == submit.qts);

    memset(&wait, 0, sizeof(wait));
    wait.handle = g_handles[1];
    V3DTestResetCounts();
    assert(v3d_vali_ioctl(fd, DRM_IOCTL_V3D_WAIT_BO, &wait) == 0);
    assert(g_v3dTest.Calls == 0);
    wait.handle = g_handles[last - TEST_SESSION_STRIDE];
    EXPECT_FAILURE(v3d_vali_ioctl(fd, DRM_IOCTL_V3D_WAIT_BO, &wait), ETIME);
    assert(g_v3dTest.Calls == 1);
    V3DTestSettle();
    assert(v3d_vali_ioctl(fd, DRM_IOCTL_V3D_WAIT_BO, &wait) == 0);
}

int
main(void)
{
    struct GraphicsResourceLimits limits = V3DTestV3dLimits();
    struct V3DTestDevice          device;
    uint32_t                      i;

    limits.MaxBuffers = TEST_BUFFERS;
    limits.MaxBufferBytes = TEST_BUFFER_BYTES;
    limits.MaxSessionBytes = TEST_SESSION_BYTES;
    limits.MaxJobAccesses = TEST_JOB_BUFFERS;
    V3DTestStartV3dWithLimits("many-buffers", V3DTestServiceV3d42, &limits);
    g_v3dTest.ReplyFault = V3DTestReplyNoSessionJobs;
    V3DTestOpenOrAbort(&device);

    __CreateBuffers(device.Fd);
    __Limits(device.Fd);
    __WideJob(device.Fd);

    for (i = 0; i < TEST_BUFFERS; i++) {
        V3DTestCloseBuffer(device.Fd, g_handles[i]);
    }
    assert(V3DTestBackend()->Gpu.LiveMappings == 0);
    V3DTestClose(&device);
    V3DTestSettle();

    // A second device that sees feature bit 9, with all buffers again.
    g_v3dTest.ReplyFault = V3DTestReplyCorrect;
    V3DTestOpenOrAbort(&device);
    __CreateBuffers(device.Fd);
    __SessionJob(device.Fd);
    for (i = 0; i < TEST_BUFFERS; i++) {
        V3DTestCloseBuffer(device.Fd, g_handles[i]);
    }
    V3DTestClose(&device);
    V3DTestSettle();
    V3DTestStop();
    puts("v3d vali many buffers: 1000 buffers with separate GPU addresses, EBUSY for a full "
         "table and for the byte limit, a list job that names 64 of them and a session job "
         "that names 500 of them passed");
    return 0;
}
