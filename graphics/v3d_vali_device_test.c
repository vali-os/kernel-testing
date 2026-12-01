/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The V3D device layer of Mesa against the real service: device open and
 * close, close with everything still held, close order with sync files, two
 * devices in one process, and an open the service refuses.
 */
#include "v3d_vali_fixture.h"
#include "shm_host.h"
#include <drm-uapi/v3d_drm.h>
#include <v3d_vali.h>
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#define TEST_SIZE 256U

/** Open and close. The handle stops working, and the service holds nothing. */
static void
__OpenAndClose(void)
{
    struct V3DTestDevice device;
    struct ctt_graphicssessionref session;
    struct ctt_graphicsobjectref context;

    V3DTestOpenOrAbort(&device);
    assert(device.Context.Type == CTT_GRAPHICSOBJECTTYPE_CONTEXT);
    assert(g_v3dTest.Backend.LiveContexts == 1);

    V3DTestClose(&device);
    assert(g_v3dTest.Backend.LiveContexts == 0);
    assert(g_v3dTest.TransportsClosed == 1);

    errno = 0;
    assert(v3d_vali_device_close(device.Fd) == -1 && errno == EBADF);
    errno = 0;
    assert(v3d_vali_device_references(device.Fd, &session, &context) == -1 && errno == EBADF);
}

/**
 * Close while the device holds two buffers, a GPU mapping each, a mapped view,
 * sync objects in every state and a sync file, and while a job still runs.
 * The close does not wait for the job. Once it ends, nothing is left.
 */
static void
__CloseWithEverythingHeld(void)
{
    struct V3DTestDevice device;
    uint32_t first;
    uint32_t second;
    uint32_t signaled;
    uint32_t empty;
    uint32_t pending;
    int file;

    V3DTestOpenOrAbort(&device);
    first = V3DTestCreateBuffer(device.Fd, TEST_SIZE, NULL);
    second = V3DTestCreateBuffer(device.Fd, TEST_SIZE, NULL);
    memset(V3DTestMap(device.Fd, first, TEST_SIZE), 0x42, TEST_SIZE);
    assert(v3d_vali_syncobj_create(device.Fd, DRM_SYNCOBJ_CREATE_SIGNALED, &signaled) == 0);
    assert(v3d_vali_syncobj_create(device.Fd, 0, &empty) == 0);
    pending = V3DTestJobSyncobj(&device, second, TEST_SIZE, 1000, NULL);
    assert(v3d_vali_syncobj_export_sync_file(device.Fd, pending, &file) == 0);
    assert(g_graphicsShmHost.LiveTokenAttachments == 1);
    assert(g_v3dTest.Backend.Gpu.LiveMappings == 2);

    V3DTestClose(&device);
    assert(g_graphicsShmHost.LiveTokenAttachments == 0);
    assert(g_v3dTest.Backend.Execution.LiveJobs == 1);

    // The sync file outlives its device. Closing it frees the last local state.
    assert(v3d_vali_sync_file_close(file) == 0);
    V3DTestSettle();
    assert(g_graphicsShmHost.LiveBuffers == 0 && g_v3dTest.Backend.Gpu.LiveMappings == 0);
}

/**
 * Sync files closed before and after their device, also a duplicate and a
 * merge, and a closed device that sync files keep alive.
 */
static void
__SyncFilesAndDeviceClose(void)
{
    struct V3DTestDevice device;
    uint32_t buffer;
    uint32_t syncobj;
    int early;
    int late;
    int merged = -1;

    V3DTestOpenOrAbort(&device);
    buffer = V3DTestCreateBuffer(device.Fd, TEST_SIZE, NULL);
    syncobj = V3DTestJobSyncobj(&device, buffer, TEST_SIZE, 1, NULL);
    assert(v3d_vali_syncobj_export_sync_file(device.Fd, syncobj, &early) == 0);
    late = v3d_vali_sync_file_dup(early);
    assert(late >= 0);
    assert(v3d_vali_sync_file_merge(&merged, late) == 0);
    assert(v3d_vali_sync_file_close(early) == 0);

    V3DTestClose(&device);

    // The sync files still work for duplicates and merges, and close cleanly.
    early = v3d_vali_sync_file_dup(late);
    assert(early >= 0);
    assert(v3d_vali_sync_file_merge(&merged, early) == 0);
    assert(v3d_vali_sync_file_close(late) == 0);
    assert(v3d_vali_sync_file_close(early) == 0);
    assert(v3d_vali_sync_file_close(merged) == 0);
    errno = 0;
    assert(v3d_vali_sync_file_close(merged) == -1 && errno == EBADF);
    V3DTestSettle();
}

/**
 * Two devices in one process. Each has its own session and its own handles.
 * A handle of one device means nothing to the other, and the same handle
 * number on both names two different objects.
 */
static void
__TwoDevices(void)
{
    struct V3DTestDevice first;
    struct V3DTestDevice second;
    struct drm_gem_close close = { 0 };
    struct drm_v3d_mmap_bo map = { 0 };
    struct ctt_graphicsobjectref buffer;
    struct ctt_graphicsobjectref mapping;
    uint32_t firstBuffer;
    uint32_t secondBuffer;
    uint32_t firstSyncobj;
    uint32_t secondSyncobj;
    uint8_t* firstBytes;
    uint8_t* secondBytes;
    uint8_t bytes[TEST_SIZE];

    V3DTestOpenOrAbort(&first);
    V3DTestOpenOrAbort(&second);
    assert(first.Fd != second.Fd);
    assert(first.Session.Slot != second.Session.Slot);

    // Handles that only the first device has.
    firstBuffer = V3DTestCreateBuffer(first.Fd, TEST_SIZE, NULL);
    assert(v3d_vali_syncobj_create(first.Fd, 0, &firstSyncobj) == 0);
    errno = 0;
    assert(v3d_vali_buffer_references(second.Fd, firstBuffer, &buffer, &mapping) == -1 && errno == EINVAL);
    map.handle = firstBuffer;
    errno = 0;
    assert(v3d_vali_ioctl(second.Fd, DRM_IOCTL_V3D_MMAP_BO, &map) == -1 && errno == ENOENT);
    close.handle = firstBuffer;
    errno = 0;
    assert(v3d_vali_ioctl(second.Fd, DRM_IOCTL_GEM_CLOSE, &close) == -1 && errno == EINVAL);
    errno = 0;
    assert(v3d_vali_mmap(second.Fd, firstBuffer, TEST_SIZE) == NULL && errno == EINVAL);
    assert(v3d_vali_syncobj_wait(second.Fd, &firstSyncobj, 1, 0, 0, NULL) == -ENOENT);
    errno = 0;
    assert(v3d_vali_syncobj_destroy(second.Fd, firstSyncobj) == -1 && errno == EINVAL);

    // The same numbers on the second device name its own objects.
    secondBuffer = V3DTestCreateBuffer(second.Fd, TEST_SIZE, NULL);
    assert(v3d_vali_syncobj_create(second.Fd, DRM_SYNCOBJ_CREATE_SIGNALED, &secondSyncobj) == 0);
    assert(secondBuffer == firstBuffer && secondSyncobj == firstSyncobj);
    assert(v3d_vali_syncobj_wait(first.Fd, &firstSyncobj, 1, 0, 0, NULL) == -EINVAL);
    assert(v3d_vali_syncobj_wait(second.Fd, &secondSyncobj, 1, 0, 0, NULL) == 0);
    firstBytes = V3DTestMap(first.Fd, firstBuffer, TEST_SIZE);
    secondBytes = V3DTestMap(second.Fd, secondBuffer, TEST_SIZE);
    assert(firstBytes != secondBytes);
    memset(firstBytes, 0x11, TEST_SIZE);
    memset(secondBytes, 0x22, TEST_SIZE);
    assert(V3DTestRead(&first, firstBuffer, TEST_SIZE, bytes) == OS_EOK && bytes[0] == 0x11);
    assert(V3DTestRead(&second, secondBuffer, TEST_SIZE, bytes) == OS_EOK && bytes[0] == 0x22);

    // Closing a buffer of one device leaves the other device's buffer alone.
    close.handle = firstBuffer;
    assert(v3d_vali_ioctl(first.Fd, DRM_IOCTL_GEM_CLOSE, &close) == 0);
    errno = 0;
    assert(v3d_vali_ioctl(first.Fd, DRM_IOCTL_GEM_CLOSE, &close) == -1 && errno == EINVAL);
    assert(secondBytes[0] == 0x22);
    assert(V3DTestRead(&second, secondBuffer, TEST_SIZE, bytes) == OS_EOK && bytes[0] == 0x22);

    // Closing one device leaves the other one working.
    V3DTestClose(&first);
    assert(g_v3dTest.Backend.LiveContexts == 1);
    memset(secondBytes, 0x33, TEST_SIZE);
    assert(V3DTestRead(&second, secondBuffer, TEST_SIZE, bytes) == OS_EOK && bytes[0] == 0x33);
    assert(v3d_vali_syncobj_wait(second.Fd, &secondSyncobj, 1, 0, 0, NULL) == 0);
    V3DTestClose(&second);
}

/**
 * The service allows two sessions. A third open fails, holds nothing in the
 * service, and its transport is closed. After a close, an open works again.
 */
static void
__RefusedOpen(void)
{
    struct V3DTestDevice first;
    struct V3DTestDevice second;
    struct V3DTestDevice third;

    V3DTestOpenOrAbort(&first);
    V3DTestOpenOrAbort(&second);
    g_v3dTest.TransportsClosed = 0;
    errno = 0;
    assert(V3DTestOpen(&third) == -1 && errno != 0);
    assert(third.State == V3DTestConnectionClosed && g_v3dTest.TransportsClosed == 1);
    assert(g_v3dTest.Backend.LiveContexts == 2);

    V3DTestClose(&first);
    V3DTestOpenOrAbort(&third);
    V3DTestClose(&second);
    V3DTestClose(&third);
}

/**
 * The reply of create_context is lost. The repeated create uses the same ID
 * and gets the same context, so the session holds one context.
 */
static void
__LostOpenReplies(void)
{
    struct V3DTestDevice device;

    // Replies: get_device, open, then create_context is lost once.
    g_v3dTest.SkipReplies = 2;
    g_v3dTest.LoseReplies = 1;
    V3DTestOpenOrAbort(&device);
    assert(g_v3dTest.LoseReplies == 0);
    assert(g_v3dTest.Backend.CreateCalls == 1 && g_v3dTest.Backend.LiveContexts == 1);
    V3DTestClose(&device);
}

/**
 * A service that lacks GPU mappings or client views. The open fails with
 * ENODEV after get_device, so no session is opened, and the transport is
 * closed once.
 */
static void
__MissingFeature(
    _In_    enum V3DTestServiceKind kind)
{
    struct V3DTestDevice device;

    V3DTestStartService("device-features", kind);
    V3DTestResetCounts();
    errno = 0;
    assert(V3DTestOpen(&device) == -1 && errno == ENODEV);
    assert(g_v3dTest.Calls == 1);
    assert(g_v3dTest.Backend.LiveContexts == 0);
    assert(device.State == V3DTestConnectionClosed && g_v3dTest.TransportsClosed == 1);
    V3DTestStop();
}

int
main(void)
{
    V3DTestStart("device");
    __OpenAndClose();
    __CloseWithEverythingHeld();
    __SyncFilesAndDeviceClose();
    __TwoDevices();
    __RefusedOpen();
    g_v3dTest.Backend.CreateCalls = 0;
    __LostOpenReplies();
    V3DTestStop();
    __MissingFeature(V3DTestServiceNoMappings);
    __MissingFeature(V3DTestServiceNoClientViews);
    puts("v3d vali device: open, close with everything held, sync files after close, "
         "two devices, a refused open, a lost reply and missing features passed");
    return 0;
}
