/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The V3D device layer of Mesa against the real service: requests that are
 * not connected yet, and wrong, stale and malformed handles and arguments for
 * every call, the import, the render point and the device ID included. None
 * of them may reach the service or change anything.
 */
#include "v3d_vali_fixture.h"
#include "shm_host.h"
#include <drm-uapi/v3d_drm.h>
#include <v3d_vali.h>
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#define TEST_SIZE 128U
// A request structure large enough for every V3D request, filled with a pattern.
#define TEST_ARG_BYTES 256U
#define TEST_PATTERN   0xa5

/** Check a call result of -1 and its errno. */
#define EXPECT_FAILURE(call, error) do { \
        errno = 0;                       \
        assert((call) == -1);            \
        assert(errno == (error));        \
    } while (0)

static const unsigned long g_unconnected[] = {
    DRM_IOCTL_GEM_OPEN,
    DRM_IOCTL_GEM_FLINK,
    DRM_IOCTL_V3D_SUBMIT_TFU,
    DRM_IOCTL_V3D_SUBMIT_CSD,
    DRM_IOCTL_V3D_SUBMIT_CPU,
    DRM_IOCTL_V3D_PERFMON_CREATE,
    DRM_IOCTL_V3D_PERFMON_DESTROY,
    DRM_IOCTL_V3D_PERFMON_GET_VALUES,
    DRM_IOCTL_V3D_PERFMON_GET_COUNTER,
    DRM_IOCTL_V3D_PERFMON_SET_GLOBAL
};

/**
 * Every request without a connection fails with ENOSYS, writes nothing into
 * its structure and sends nothing to the service, also with a valid device.
 */
static void
__Unconnected(
    _In_    int fd)
{
    uint8_t arg[TEST_ARG_BYTES];
    uint32_t handle = 0;
    size_t i;
    size_t j;
    int shared = -1;

    V3DTestResetCounts();
    for (i = 0; i < sizeof(g_unconnected) / sizeof(g_unconnected[0]); i++) {
        memset(arg, TEST_PATTERN, sizeof(arg));
        EXPECT_FAILURE(v3d_vali_ioctl(fd, g_unconnected[i], arg), ENOSYS);
        for (j = 0; j < sizeof(arg); j++) {
            assert(arg[j] == TEST_PATTERN);
        }
    }
    EXPECT_FAILURE(v3d_vali_buffer_import(fd, 3, &handle), ENOSYS);
    EXPECT_FAILURE(v3d_vali_buffer_export(fd, 1, &shared), ENOSYS);
    assert(handle == 0 && shared == -1);

    // An unknown request number is a mistake, not a missing connection.
    EXPECT_FAILURE(v3d_vali_ioctl(fd, 0x12345678UL, arg), EINVAL);
    assert(g_v3dTest.Calls == 0);
}

/** Every call with a device handle that was never valid, and with a closed one. */
static void
__WrongDevices(
    _In_    int closed)
{
    const int wrong[] = { -1, 0, 1, 0x7fffffff, closed };
    struct ctt_graphicssessionref session;
    struct ctt_graphicsobjectref context;
    struct ctt_graphicsobjectref buffer;
    struct ctt_graphicsobjectref completion = { .Type = CTT_GRAPHICSOBJECTTYPE_COMPLETION };
    struct drm_v3d_create_bo create = { .size = TEST_SIZE };
    struct drm_v3d_mmap_bo map = { .handle = 1 };
    struct drm_v3d_wait_bo wait = { .handle = 1 };
    struct drm_gem_close close = { .handle = 1 };
    struct drm_v3d_get_param param = { .param = DRM_V3D_PARAM_V3D_CORE0_IDENT0 };
    struct drm_v3d_get_bo_offset offset = { .handle = 1 };
    GrantToken_t token = { 0 };
    uint32_t handles[1] = { 1 };
    struct drm_v3d_submit_cl submit = {
        .bo_handles = (uintptr_t)handles,
        .bo_handle_count = 1
    };
    uint32_t syncobj = 0x10001;
    uint32_t imported = 0;
    uint32_t size = 0;
    uint32_t deviceId = 0;
    uint64_t renderPoint = 0;
    int file;
    size_t i;

    V3DTestResetCounts();
    for (i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
        int fd = wrong[i];

        EXPECT_FAILURE(v3d_vali_ioctl(fd, DRM_IOCTL_V3D_GET_PARAM, &param), EBADF);
        EXPECT_FAILURE(v3d_vali_ioctl(fd, DRM_IOCTL_V3D_SUBMIT_CL, &submit), EBADF);
        assert(param.value == 0);

        EXPECT_FAILURE(v3d_vali_ioctl(fd, DRM_IOCTL_V3D_CREATE_BO, &create), EBADF);
        EXPECT_FAILURE(v3d_vali_ioctl(fd, DRM_IOCTL_V3D_MMAP_BO, &map), EBADF);
        EXPECT_FAILURE(v3d_vali_ioctl(fd, DRM_IOCTL_V3D_WAIT_BO, &wait), EBADF);
        EXPECT_FAILURE(v3d_vali_ioctl(fd, DRM_IOCTL_GEM_CLOSE, &close), EBADF);
        EXPECT_FAILURE(v3d_vali_ioctl(fd, DRM_IOCTL_V3D_GET_BO_OFFSET, &offset), EBADF);
        EXPECT_FAILURE(v3d_vali_buffer_import_token(fd, &token, &imported, &size), EBADF);
        EXPECT_FAILURE(v3d_vali_buffer_render_point(fd, 1, &renderPoint), EBADF);
        EXPECT_FAILURE(v3d_vali_device_id(fd, &deviceId), EBADF);
        assert(offset.offset == 0 && imported == 0 && size == 0 && renderPoint == 0 && deviceId == 0);
        errno = 0;
        assert(v3d_vali_mmap(fd, 1, TEST_SIZE) == NULL && errno == EBADF);
        EXPECT_FAILURE(v3d_vali_syncobj_create(fd, 0, &syncobj), EBADF);
        EXPECT_FAILURE(v3d_vali_syncobj_destroy(fd, syncobj), EBADF);
        assert(v3d_vali_syncobj_wait(fd, &syncobj, 1, 0, 0, NULL) == -EBADF);
        EXPECT_FAILURE(v3d_vali_syncobj_export_sync_file(fd, syncobj, &file), EBADF);
        EXPECT_FAILURE(v3d_vali_syncobj_import_sync_file(fd, syncobj, 1), EBADF);
        EXPECT_FAILURE(v3d_vali_syncobj_set_completion(fd, syncobj, &completion), EBADF);
        EXPECT_FAILURE(v3d_vali_device_references(fd, &session, &context), EBADF);
        EXPECT_FAILURE(v3d_vali_buffer_references(fd, 1, &buffer, &context), EBADF);
        EXPECT_FAILURE(v3d_vali_device_close(fd), EBADF);
    }
    assert(g_v3dTest.Calls == 0);
}

/** Buffer handles that were never valid, closed ones, and bad structures. */
static void
__WrongBuffers(
    _In_    int fd)
{
    struct ctt_graphicsobjectref buffer;
    struct ctt_graphicsobjectref mapping;
    struct drm_v3d_create_bo create = { .size = TEST_SIZE, .flags = 1 };
    struct drm_v3d_mmap_bo map = { 0 };
    struct drm_v3d_wait_bo wait = { 0 };
    struct drm_gem_close close = { 0 };
    struct drm_v3d_get_bo_offset offset = { 0 };
    GrantToken_t token = { 0 };
    uint32_t imported = 0;
    uint32_t size = 0;
    uint64_t renderPoint = 0;
    uint32_t wrong[5];
    uint32_t stale;
    uint32_t fresh;
    size_t i;

    stale = V3DTestCreateBuffer(fd, TEST_SIZE, NULL);
    V3DTestCloseBuffer(fd, stale);
    // The new buffer gets the slot of the closed one, with another handle.
    fresh = V3DTestCreateBuffer(fd, TEST_SIZE, NULL);
    assert(fresh != stale && (fresh & 0xffffU) == (stale & 0xffffU));

    wrong[0] = 0;
    wrong[1] = 1;
    wrong[2] = stale;
    wrong[3] = fresh + 1;
    wrong[4] = 0xffffffffU;
    V3DTestResetCounts();
    for (i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
        map.handle = wrong[i];
        map.flags = 0;
        EXPECT_FAILURE(v3d_vali_ioctl(fd, DRM_IOCTL_V3D_MMAP_BO, &map), ENOENT);
        wait.handle = wrong[i];
        EXPECT_FAILURE(v3d_vali_ioctl(fd, DRM_IOCTL_V3D_WAIT_BO, &wait), EINVAL);
        close.handle = wrong[i];
        EXPECT_FAILURE(v3d_vali_ioctl(fd, DRM_IOCTL_GEM_CLOSE, &close), EINVAL);
        errno = 0;
        assert(v3d_vali_mmap(fd, wrong[i], TEST_SIZE) == NULL && errno == EINVAL);
        EXPECT_FAILURE(v3d_vali_buffer_references(fd, wrong[i], &buffer, &mapping), EINVAL);
        offset.handle = wrong[i];
        EXPECT_FAILURE(v3d_vali_ioctl(fd, DRM_IOCTL_V3D_GET_BO_OFFSET, &offset), ENOENT);
        EXPECT_FAILURE(v3d_vali_buffer_render_point(fd, wrong[i], &renderPoint), EINVAL);
        assert(offset.offset == 0 && renderPoint == 0);
    }

    // Malformed structures and arguments.
    EXPECT_FAILURE(v3d_vali_ioctl(fd, DRM_IOCTL_V3D_CREATE_BO, &create), EINVAL);
    create.flags = 0;
    create.size = 0;
    EXPECT_FAILURE(v3d_vali_ioctl(fd, DRM_IOCTL_V3D_CREATE_BO, &create), EINVAL);
    EXPECT_FAILURE(v3d_vali_ioctl(fd, DRM_IOCTL_V3D_CREATE_BO, NULL), EFAULT);
    EXPECT_FAILURE(v3d_vali_ioctl(fd, DRM_IOCTL_V3D_GET_PARAM, NULL), EFAULT);
    EXPECT_FAILURE(v3d_vali_ioctl(fd, DRM_IOCTL_V3D_SUBMIT_CL, NULL), EFAULT);
    map.handle = fresh;
    map.flags = 1;
    EXPECT_FAILURE(v3d_vali_ioctl(fd, DRM_IOCTL_V3D_MMAP_BO, &map), EINVAL);
    wait.handle = fresh;
    wait.pad = 1;
    EXPECT_FAILURE(v3d_vali_ioctl(fd, DRM_IOCTL_V3D_WAIT_BO, &wait), EINVAL);
    EXPECT_FAILURE(v3d_vali_buffer_references(fd, fresh, NULL, &mapping), EINVAL);
    EXPECT_FAILURE(v3d_vali_ioctl(fd, DRM_IOCTL_V3D_GET_BO_OFFSET, NULL), EFAULT);
    EXPECT_FAILURE(v3d_vali_buffer_render_point(fd, fresh, NULL), EINVAL);
    EXPECT_FAILURE(v3d_vali_device_id(fd, NULL), EINVAL);
    EXPECT_FAILURE(v3d_vali_buffer_import_token(fd, NULL, &imported, &size), EINVAL);
    EXPECT_FAILURE(v3d_vali_buffer_import_token(fd, &token, NULL, &size), EINVAL);
    EXPECT_FAILURE(v3d_vali_buffer_import_token(fd, &token, &imported, NULL), EINVAL);
    assert(imported == 0 && size == 0);

    // v3d_vali_mmap needs the offset from MMAP_BO, and no more than the buffer.
    errno = 0;
    assert(v3d_vali_mmap(fd, fresh, TEST_SIZE) == NULL && errno == EINVAL);
    assert(g_v3dTest.Calls == 0);
    map.flags = 0;
    assert(v3d_vali_ioctl(fd, DRM_IOCTL_V3D_MMAP_BO, &map) == 0);
    errno = 0;
    assert(v3d_vali_mmap(fd, map.offset, TEST_SIZE + 1) == NULL && errno == EINVAL);
    errno = 0;
    assert(v3d_vali_mmap(fd, map.offset, 0) == NULL && errno == EINVAL);
    errno = 0;
    assert(v3d_vali_mmap(fd, map.offset + (UINT64_C(1) << 32), TEST_SIZE) == NULL && errno == EINVAL);
    EXPECT_FAILURE(v3d_vali_munmap(NULL, TEST_SIZE), EINVAL);
    V3DTestCloseBuffer(fd, fresh);
}

/** Sync object handles that were never valid, destroyed ones, and bad arguments. */
static void
__WrongSyncobjs(
    _In_    int fd)
{
    struct ctt_graphicsobjectref completion = { .Type = CTT_GRAPHICSOBJECTTYPE_COMPLETION };
    struct ctt_graphicsobjectref notCompletion = { .Type = CTT_GRAPHICSOBJECTTYPE_BUFFER };
    uint32_t wrong[4];
    uint32_t stale;
    uint32_t live;
    uint32_t handles[2];
    uint32_t first = 77;
    size_t i;
    int file;

    assert(v3d_vali_syncobj_create(fd, DRM_SYNCOBJ_CREATE_SIGNALED, &stale) == 0);
    assert(v3d_vali_syncobj_destroy(fd, stale) == 0);
    assert(v3d_vali_syncobj_create(fd, DRM_SYNCOBJ_CREATE_SIGNALED, &live) == 0);
    assert(live != stale);
    assert(v3d_vali_syncobj_export_sync_file(fd, live, &file) == 0);

    wrong[0] = 0;
    wrong[1] = 1;
    wrong[2] = stale;
    wrong[3] = live + 1;
    V3DTestResetCounts();
    for (i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
        EXPECT_FAILURE(v3d_vali_syncobj_destroy(fd, wrong[i]), EINVAL);
        handles[0] = live;
        handles[1] = wrong[i];
        assert(v3d_vali_syncobj_wait(fd, handles, 2, 0, 0, &first) == -ENOENT);
        assert(first == 77);
        EXPECT_FAILURE(v3d_vali_syncobj_export_sync_file(fd, wrong[i], &file), ENOENT);
        EXPECT_FAILURE(v3d_vali_syncobj_import_sync_file(fd, wrong[i], file), ENOENT);
        EXPECT_FAILURE(v3d_vali_syncobj_set_completion(fd, wrong[i], &completion), ENOENT);
    }

    // Bad flags and arguments.
    EXPECT_FAILURE(v3d_vali_syncobj_create(fd, 2, &stale), EINVAL);
    EXPECT_FAILURE(v3d_vali_syncobj_create(fd, 0, NULL), EINVAL);
    assert(v3d_vali_syncobj_wait(fd, &live, 1, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE, NULL) == -EINVAL);
    assert(v3d_vali_syncobj_wait(fd, NULL, 1, 0, 0, NULL) == -EINVAL);
    assert(v3d_vali_syncobj_wait(fd, NULL, 0, 0, 0, NULL) == 0);
    EXPECT_FAILURE(v3d_vali_syncobj_export_sync_file(fd, live, NULL), EINVAL);
    EXPECT_FAILURE(v3d_vali_syncobj_set_completion(fd, live, &notCompletion), EINVAL);
    EXPECT_FAILURE(v3d_vali_syncobj_set_completion(fd, live, NULL), EINVAL);
    assert(g_v3dTest.Calls == 0);

    // A wrong sync file for import, and the sync object stays as it was.
    EXPECT_FAILURE(v3d_vali_syncobj_import_sync_file(fd, live, -1), EINVAL);
    EXPECT_FAILURE(v3d_vali_syncobj_import_sync_file(fd, live, file + 1), EINVAL);
    assert(v3d_vali_syncobj_wait(fd, &live, 1, 0, 0, NULL) == 0);

    assert(v3d_vali_sync_file_close(file) == 0);
    EXPECT_FAILURE(v3d_vali_syncobj_import_sync_file(fd, live, file), EINVAL);
    assert(v3d_vali_syncobj_destroy(fd, live) == 0);
}

/** Sync file handles that were never valid, closed ones, and bad arguments. */
static void
__WrongSyncFiles(
    _In_    int fd)
{
    uint32_t syncobj;
    size_t i;
    int wrong[5];
    int stale;
    int live;
    int merged;

    assert(v3d_vali_syncobj_create(fd, DRM_SYNCOBJ_CREATE_SIGNALED, &syncobj) == 0);
    assert(v3d_vali_syncobj_export_sync_file(fd, syncobj, &stale) == 0);
    assert(v3d_vali_sync_file_close(stale) == 0);
    assert(v3d_vali_syncobj_export_sync_file(fd, syncobj, &live) == 0);

    wrong[0] = -1;
    wrong[1] = 0;
    wrong[2] = 1;
    wrong[3] = stale;
    wrong[4] = live + 1;
    for (i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
        EXPECT_FAILURE(v3d_vali_sync_file_close(wrong[i]), EBADF);
        EXPECT_FAILURE(v3d_vali_sync_file_dup(wrong[i]), EBADF);

        // A failed merge leaves *merged as it was.
        merged = live;
        EXPECT_FAILURE(v3d_vali_sync_file_merge(&merged, wrong[i]), EBADF);
        assert(merged == live);
        if (wrong[i] >= 0) {
            merged = wrong[i];
            EXPECT_FAILURE(v3d_vali_sync_file_merge(&merged, live), EBADF);
            assert(merged == wrong[i]);
        }
    }
    EXPECT_FAILURE(v3d_vali_sync_file_merge(NULL, live), EINVAL);

    assert(v3d_vali_sync_file_close(live) == 0);
    assert(v3d_vali_syncobj_destroy(fd, syncobj) == 0);
}

int
main(void)
{
    struct V3DTestDevice device;
    struct V3DTestDevice closed;

    V3DTestStart("handles");
    V3DTestOpenOrAbort(&closed);
    V3DTestClose(&closed);
    V3DTestOpenOrAbort(&device);

    __Unconnected(device.Fd);
    __Unconnected(closed.Fd);
    __WrongDevices(closed.Fd);
    __WrongBuffers(device.Fd);
    __WrongSyncobjs(device.Fd);
    __WrongSyncFiles(device.Fd);

    // The device is unchanged by all of the above.
    assert(g_graphicsShmHost.LiveBuffers == 0 && g_v3dTest.Backend.Gpu.LiveMappings == 0);
    V3DTestClose(&device);
    V3DTestStop();
    puts("v3d vali handles: requests without a connection, and wrong, stale and malformed "
         "handles and arguments for every call passed");
    return 0;
}
