/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The V3D device layer of Mesa against the real service: buffers, GPU
 * addresses, the client view and its mapping, requests the service refuses,
 * lost replies, and DRM_IOCTL_V3D_WAIT_BO.
 */
#include "v3d_vali_fixture.h"
#include "shm_host.h"
#include <drm-uapi/v3d_drm.h>
#include <v3d_vali.h>
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#define TEST_SIZE 1000U
#define TEST_NSEC_PER_MSEC UINT64_C(1000000)

/** Check a call result of -1 and its errno. */
#define EXPECT_FAILURE(call, error) do { \
        errno = 0;                       \
        assert((call) == -1);            \
        assert(errno == (error));        \
    } while (0)

/** What the service holds for the layer. Compared before and after a request. */
struct __ServiceCounts {
    uint32_t Buffers;
    uint32_t Mappings;
    uint32_t Exports;
    uint32_t Attachments;
};

static struct __ServiceCounts
__Counts(void)
{
    struct __ServiceCounts counts = {
        .Buffers = g_graphicsShmHost.LiveBuffers,
        .Mappings = g_v3dTest.Backend.Gpu.LiveMappings,
        .Exports = g_graphicsShmHost.LiveExports,
        .Attachments = g_graphicsShmHost.LiveTokenAttachments
    };
    return counts;
}

static void
__ExpectCounts(
    _In_    struct __ServiceCounts expected)
{
    struct __ServiceCounts now = __Counts();

    assert(now.Buffers == expected.Buffers && now.Mappings == expected.Mappings);
    assert(now.Exports == expected.Exports && now.Attachments == expected.Attachments);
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

/**
 * Create, map, write, read back and close. Addresses are nonzero, distinct and
 * stable. A second map returns the same mapping without a second view.
 */
static void
__CreateMapWriteRead(
    _In_    struct V3DTestDevice* device)
{
    struct ctt_graphicsobjectref completion;
    struct drm_v3d_mmap_bo map = { 0 };
    uint32_t first;
    uint32_t second;
    uint32_t firstAddress;
    uint32_t secondAddress;
    uint32_t exports;
    uint8_t bytes[TEST_SIZE];
    uint8_t* view;
    uint32_t i;

    first = V3DTestCreateBuffer(device->Fd, TEST_SIZE, &firstAddress);
    second = V3DTestCreateBuffer(device->Fd, TEST_SIZE, &secondAddress);
    assert(first != second && firstAddress != 0 && secondAddress != 0);
    assert(firstAddress != secondAddress);
    // The ranges do not overlap.
    assert(firstAddress + TEST_SIZE <= secondAddress || secondAddress + TEST_SIZE <= firstAddress);

    // Storage starts zeroed. A write through the view reaches the service.
    view = V3DTestMap(device->Fd, first, TEST_SIZE);
    for (i = 0; i < TEST_SIZE; i++) {
        assert(view[i] == 0);
        view[i] = (uint8_t)i;
    }
    assert(V3DTestRead(device, first, 200, bytes) == OS_EOK);
    for (i = 0; i < 200; i++) {
        assert(bytes[i] == (uint8_t)i);
    }

    // A job's write is visible through the view once the job has ended.
    g_v3dTest.Mode = V3DTestDeviceRunning;
    completion = V3DTestFill(device, first, TEST_SIZE, 0x7e, 2);
    assert(__Wait(device->Fd, first, UINT64_MAX) == 0);
    for (i = 0; i < TEST_SIZE; i++) {
        assert(view[i] == 0x7e);
    }
    V3DTestReleaseCompletion(device, &completion);
    g_v3dTest.Mode = V3DTestDeviceStopped;

    // One view and one mapping for each buffer, also when mapped again.
    exports = g_graphicsShmHost.ExportCalls;
    assert(V3DTestMap(device->Fd, first, TEST_SIZE) == view);
    map.handle = first;
    assert(v3d_vali_ioctl(device->Fd, DRM_IOCTL_V3D_MMAP_BO, &map) == 0);
    assert(v3d_vali_mmap(device->Fd, map.offset, 16) == view);
    assert(g_graphicsShmHost.ExportCalls == exports);
    assert(g_graphicsShmHost.LiveTokenAttachments == 1);

    // munmap leaves the mapping in place until GEM_CLOSE.
    assert(v3d_vali_munmap(view, TEST_SIZE) == 0);
    assert(view[0] == 0x7e && V3DTestMap(device->Fd, first, TEST_SIZE) == view);

    // The addresses stay the same while the buffers live.
    assert(V3DTestQueryAddress(device, first) == firstAddress);
    assert(V3DTestQueryAddress(device, second) == secondAddress);

    V3DTestCloseBuffer(device->Fd, first);
    assert(g_graphicsShmHost.LiveTokenAttachments == 0 && g_graphicsShmHost.LiveExports == 0);
    assert(g_v3dTest.Backend.Gpu.LiveMappings == 1);
    V3DTestCloseBuffer(device->Fd, second);
    assert(g_graphicsShmHost.LiveBuffers == 0 && g_v3dTest.Backend.Gpu.LiveMappings == 0);
}

/**
 * Requests the service refuses: the buffer limit, the byte limit, a storage
 * failure, a GPU bind failure, an address past 4 GiB and a view export
 * failure. Each leaves the layer and the service holding what they held.
 */
static void
__Refusals(
    _In_    struct V3DTestDevice* device)
{
    struct drm_v3d_create_bo create = { .size = TEST_SIZE };
    struct drm_v3d_mmap_bo map = { 0 };
    struct __ServiceCounts before;
    uint32_t handles[V3D_TEST_MAX_BUFFERS];
    uint32_t i;

    for (i = 0; i < V3D_TEST_MAX_BUFFERS; i++) {
        handles[i] = V3DTestCreateBuffer(device->Fd, TEST_SIZE, NULL);
    }
    before = __Counts();
    assert(v3d_vali_ioctl(device->Fd, DRM_IOCTL_V3D_CREATE_BO, &create) == -1);
    __ExpectCounts(before);
    for (i = 0; i < V3D_TEST_MAX_BUFFERS; i++) {
        V3DTestCloseBuffer(device->Fd, handles[i]);
    }

    before = __Counts();
    create.size = V3D_TEST_MAX_BUFFER_BYTES + 1;
    assert(v3d_vali_ioctl(device->Fd, DRM_IOCTL_V3D_CREATE_BO, &create) == -1);
    __ExpectCounts(before);
    create.size = TEST_SIZE;

    g_graphicsShmHost.FailCreate = true;
    assert(v3d_vali_ioctl(device->Fd, DRM_IOCTL_V3D_CREATE_BO, &create) == -1);
    g_graphicsShmHost.FailCreate = false;
    __ExpectCounts(before);

    // The buffer was created before its mapping failed. It is given back.
    g_v3dTest.Backend.Gpu.FailBind = true;
    assert(v3d_vali_ioctl(device->Fd, DRM_IOCTL_V3D_CREATE_BO, &create) == -1);
    g_v3dTest.Backend.Gpu.FailBind = false;
    __ExpectCounts(before);

    // A GPU address past 4 GiB cannot be used by V3D. Both are given back.
    g_v3dTest.AddressFault = V3DTestAddressAbove4GiB;
    EXPECT_FAILURE(v3d_vali_ioctl(device->Fd, DRM_IOCTL_V3D_CREATE_BO, &create), EOVERFLOW);
    g_v3dTest.AddressFault = V3DTestAddressCorrect;
    __ExpectCounts(before);

    // A failed export leaves the buffer without a view. The next MMAP_BO works.
    map.handle = V3DTestCreateBuffer(device->Fd, TEST_SIZE, NULL);
    before = __Counts();
    g_graphicsShmHost.FailExport = true;
    assert(v3d_vali_ioctl(device->Fd, DRM_IOCTL_V3D_MMAP_BO, &map) == -1);
    g_graphicsShmHost.FailExport = false;
    __ExpectCounts(before);
    errno = 0;
    assert(v3d_vali_mmap(device->Fd, map.handle, TEST_SIZE) == NULL && errno == EINVAL);
    assert(V3DTestMap(device->Fd, map.handle, TEST_SIZE) != NULL);
    V3DTestCloseBuffer(device->Fd, map.handle);
}

/**
 * Answers that break the contract: GPU address 0, a mapping shorter than the
 * buffer, a view of another size and a token shorter than the buffer. The
 * layer refuses each, and gives back what the service handed out.
 */
static void
__WrongAnswers(
    _In_    struct V3DTestDevice* device)
{
    struct drm_v3d_create_bo create = { .size = TEST_SIZE };
    struct drm_v3d_mmap_bo map = { 0 };
    struct __ServiceCounts before;
    enum V3DTestReplyFault viewFaults[2] = { V3DTestReplyWrongViewSize, V3DTestReplyShortView };
    uint32_t i;

    before = __Counts();
    g_v3dTest.AddressFault = V3DTestAddressZero;
    EXPECT_FAILURE(v3d_vali_ioctl(device->Fd, DRM_IOCTL_V3D_CREATE_BO, &create), EOVERFLOW);
    g_v3dTest.AddressFault = V3DTestAddressCorrect;
    __ExpectCounts(before);

    g_v3dTest.ReplyFault = V3DTestReplyShortMapping;
    EXPECT_FAILURE(v3d_vali_ioctl(device->Fd, DRM_IOCTL_V3D_CREATE_BO, &create), EOVERFLOW);
    g_v3dTest.ReplyFault = V3DTestReplyCorrect;
    __ExpectCounts(before);

    // The service exported the view, so it holds a token until the buffer
    // goes. The layer keeps no view: v3d_vali_mmap refuses the buffer.
    for (i = 0; i < 2; i++) {
        map.handle = V3DTestCreateBuffer(device->Fd, TEST_SIZE, NULL);
        g_v3dTest.ReplyFault = viewFaults[i];
        EXPECT_FAILURE(v3d_vali_ioctl(device->Fd, DRM_IOCTL_V3D_MMAP_BO, &map), EPROTO);
        g_v3dTest.ReplyFault = V3DTestReplyCorrect;
        assert(g_graphicsShmHost.LiveTokenAttachments == before.Attachments);
        errno = 0;
        assert(v3d_vali_mmap(device->Fd, map.handle, TEST_SIZE) == NULL && errno == EINVAL);

        // With correct answers the same buffer maps.
        assert(V3DTestMap(device->Fd, map.handle, TEST_SIZE) != NULL);
        V3DTestCloseBuffer(device->Fd, map.handle);
        __ExpectCounts(before);
    }
}

/**
 * The wait for a reply reports success while the reply has not arrived. The
 * call counts as failed in the transport and is sent once more.
 */
static void
__IncompleteReply(
    _In_    struct V3DTestDevice* device)
{
    struct __ServiceCounts before = __Counts();
    uint32_t creates = g_graphicsShmHost.CreateCalls;
    uint32_t handle;

    V3DTestResetCounts();
    g_v3dTest.IncompleteReplies = 1;
    handle = V3DTestCreateBuffer(device->Fd, TEST_SIZE, NULL);
    assert(g_v3dTest.IncompleteReplies == 0);
    // create_buffer twice, create_mapping once.
    assert(g_v3dTest.Calls == 3);
    assert(g_graphicsShmHost.CreateCalls == creates + 1);
    assert(g_graphicsShmHost.LiveBuffers == before.Buffers + 1);
    V3DTestCloseBuffer(device->Fd, handle);
    __ExpectCounts(before);
}

/**
 * Objects the service no longer has, when the layer releases them on the
 * first attempt. ENOENT is a failure then. Only a repeated release may
 * count ENOENT as done.
 */
static void
__GoneBehindLayer(
    _In_    struct V3DTestDevice* device)
{
    struct drm_gem_close close = { 0 };
    struct __ServiceCounts before = __Counts();

    close.handle = V3DTestCreateBuffer(device->Fd, TEST_SIZE, NULL);
    V3DTestReleaseBehindLayer(device, close.handle);
    EXPECT_FAILURE(v3d_vali_ioctl(device->Fd, DRM_IOCTL_GEM_CLOSE, &close), ENOENT);

    // The handle is gone anyway, as with close(2).
    EXPECT_FAILURE(v3d_vali_ioctl(device->Fd, DRM_IOCTL_GEM_CLOSE, &close), EINVAL);
    __ExpectCounts(before);
}

/**
 * Lost replies. A repeated create uses the same creation ID and gets the same
 * object, so the service holds one buffer and one mapping, not two.
 */
static void
__LostReplies(
    _In_    struct V3DTestDevice* device)
{
    struct drm_v3d_create_bo create = { .size = TEST_SIZE };
    struct __ServiceCounts before = __Counts();
    uint32_t creates;
    uint32_t binds;
    uint32_t handle;

    // The reply of create_buffer is lost once.
    creates = g_graphicsShmHost.CreateCalls;
    g_v3dTest.LoseReplies = 1;
    handle = V3DTestCreateBuffer(device->Fd, TEST_SIZE, NULL);
    assert(g_v3dTest.LoseReplies == 0 && g_graphicsShmHost.CreateCalls == creates + 1);
    assert(g_graphicsShmHost.LiveBuffers == before.Buffers + 1);
    V3DTestCloseBuffer(device->Fd, handle);

    // The reply of create_mapping is lost once.
    binds = g_v3dTest.Backend.Gpu.BindCalls;
    g_v3dTest.SkipReplies = 1;
    g_v3dTest.LoseReplies = 1;
    handle = V3DTestCreateBuffer(device->Fd, TEST_SIZE, NULL);
    assert(g_v3dTest.LoseReplies == 0 && g_v3dTest.Backend.Gpu.BindCalls == binds + 1);
    assert(g_v3dTest.Backend.Gpu.LiveMappings == before.Mappings + 1);

    // The replies of release_mapping and release_buffer are lost once each.
    // The repeated releases find nothing, which means the first ones worked.
    g_v3dTest.LoseReplies = 1;
    V3DTestCloseBuffer(device->Fd, handle);
    handle = V3DTestCreateBuffer(device->Fd, TEST_SIZE, NULL);
    g_v3dTest.SkipReplies = 1;
    g_v3dTest.LoseReplies = 1;
    V3DTestCloseBuffer(device->Fd, handle);
    assert(g_v3dTest.SkipReplies == 0 && g_v3dTest.LoseReplies == 0);
    __ExpectCounts(before);

    // A call that fails before it is sent is sent again.
    g_v3dTest.FailPrepares = 1;
    handle = V3DTestCreateBuffer(device->Fd, TEST_SIZE, NULL);
    assert(g_v3dTest.FailPrepares == 0);
    V3DTestCloseBuffer(device->Fd, handle);

    // Both replies are lost. The create fails, and the buffer the service made
    // stays in the session until the device closes.
    g_v3dTest.LoseReplies = 2;
    EXPECT_FAILURE(v3d_vali_ioctl(device->Fd, DRM_IOCTL_V3D_CREATE_BO, &create), EIO);
    assert(g_graphicsShmHost.LiveBuffers == before.Buffers + 1);
    assert(g_v3dTest.Backend.Gpu.LiveMappings == before.Mappings);

    // The next create uses new IDs and works.
    handle = V3DTestCreateBuffer(device->Fd, TEST_SIZE, NULL);
    assert(g_graphicsShmHost.LiveBuffers == before.Buffers + 2);
    V3DTestCloseBuffer(device->Fd, handle);
}

/**
 * WAIT_BO: an idle buffer answers at once, a pending one with a zero timeout
 * answers at once with ETIME, a short timeout runs out while the job goes on,
 * and a long one ends when the job ends.
 */
static void
__WaitBo(
    _In_    struct V3DTestDevice* device)
{
    struct ctt_graphicsobjectref completion;
    uint32_t handle;
    uint64_t start;

    handle = V3DTestCreateBuffer(device->Fd, TEST_SIZE, NULL);
    V3DTestResetCounts();
    assert(__Wait(device->Fd, handle, 0) == 0);
    assert(__Wait(device->Fd, handle, 10 * TEST_NSEC_PER_MSEC) == 0);
    assert(g_v3dTest.ProgressSteps == 0);

    // A pending job with a zero timeout: the service answers without waiting
    // for a progress call.
    g_v3dTest.Mode = V3DTestDeviceStopped;
    completion = V3DTestFill(device, handle, TEST_SIZE, 0x31, 5);
    V3DTestResetCounts();
    EXPECT_FAILURE(__Wait(device->Fd, handle, 0), ETIME);
    assert(g_v3dTest.ProgressSteps == 0 && g_v3dTest.Calls == 1);

    // The device does not move, so the timeout runs out. Not early.
    start = V3DTestNow();
    EXPECT_FAILURE(__Wait(device->Fd, handle, 20 * TEST_NSEC_PER_MSEC), ETIME);
    assert(V3DTestNow() - start >= 20 * TEST_NSEC_PER_MSEC);
    assert(g_v3dTest.ProgressSteps > 0);
    assert(V3DTestPoll(device, &completion) == OS_EINPROGRESS);

    // The device moves, and the wait ends when the job ends.
    g_v3dTest.Mode = V3DTestDeviceRunning;
    assert(__Wait(device->Fd, handle, 10000 * TEST_NSEC_PER_MSEC) == 0);
    assert(V3DTestPoll(device, &completion) == OS_EOK);
    V3DTestReleaseCompletion(device, &completion);

    // No deadline at all.
    completion = V3DTestFill(device, handle, TEST_SIZE, 0x32, 5);
    assert(__Wait(device->Fd, handle, UINT64_MAX) == 0);
    assert(V3DTestPoll(device, &completion) == OS_EOK);
    V3DTestReleaseCompletion(device, &completion);
    g_v3dTest.Mode = V3DTestDeviceStopped;
    V3DTestCloseBuffer(device->Fd, handle);
}

int
main(void)
{
    struct V3DTestDevice device;

    V3DTestStart("buffer");
    V3DTestOpenOrAbort(&device);
    __CreateMapWriteRead(&device);
    __Refusals(&device);
    __WrongAnswers(&device);
    __IncompleteReply(&device);
    __GoneBehindLayer(&device);
    __WaitBo(&device);
    __LostReplies(&device);
    V3DTestClose(&device);
    V3DTestStop();
    puts("v3d vali buffer: create, map, write, read back, GPU addresses, refused requests, wrong answers, "
         "lost replies and WAIT_BO passed");
    return 0;
}
