/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The V3D device layer of Mesa against the real service: sync files. Export
 * takes a snapshot, import, duplicate, merge, every close order of the
 * holders of a completion, and sync files of two devices.
 */
#include "v3d_vali_fixture.h"
#include <drm-uapi/drm.h>
#include <v3d_vali.h>
#include <assert.h>
#include <errno.h>
#include <stdio.h>

#define TEST_SIZE 64U
// A job that does not end while the test runs, unless the test lets it.
#define TEST_LONG_DELAY 1000U

/** Check a call result of -1 and its errno. */
#define EXPECT_FAILURE(call, error) do { \
        errno = 0;                       \
        assert((call) == -1);            \
        assert(errno == (error));        \
    } while (0)

/** Ask whether a sync object has signaled, without waiting. */
static bool
__Signaled(
    _In_    int      fd,
    _In_    uint32_t syncobj)
{
    int result = v3d_vali_syncobj_wait(fd, &syncobj, 1, 0, 0, NULL);

    assert(result == 0 || result == -ETIME);
    return result == 0;
}

/** Make a new sync object that names what a sync file names. */
static uint32_t
__Import(
    _In_    int fd,
    _In_    int file)
{
    uint32_t syncobj;

    assert(v3d_vali_syncobj_create(fd, 0, &syncobj) == 0);
    assert(v3d_vali_syncobj_import_sync_file(fd, syncobj, file) == 0);
    return syncobj;
}

/**
 * Export takes a snapshot: when the sync object later names another
 * completion, the sync file still names the old one.
 */
static void
__ExportSnapshot(
    _In_    struct V3DTestDevice* device,
    _In_    uint32_t              buffer)
{
    struct ctt_graphicsobjectref older;
    struct ctt_graphicsobjectref newer;
    uint32_t syncobj;
    uint32_t imported;
    int file;

    g_v3dTest.Mode = V3DTestDeviceRunning;
    syncobj = V3DTestJobSyncobj(device, buffer, TEST_SIZE, 1, &older);
    assert(v3d_vali_syncobj_wait(device->Fd, &syncobj, 1, INT64_MAX, 0, NULL) == 0);
    g_v3dTest.Mode = V3DTestDeviceStopped;
    assert(v3d_vali_syncobj_export_sync_file(device->Fd, syncobj, &file) == 0);

    newer = V3DTestFill(device, buffer, TEST_SIZE, 0x44, TEST_LONG_DELAY);
    assert(v3d_vali_syncobj_set_completion(device->Fd, syncobj, &newer) == 0);
    assert(!__Signaled(device->Fd, syncobj));

    // The sync file holds the older completion, which has ended.
    assert(V3DTestPoll(device, &older) == OS_EOK);
    imported = __Import(device->Fd, file);
    assert(__Signaled(device->Fd, imported));

    // Closing the sync file leaves the imported sync object as the last holder.
    assert(v3d_vali_sync_file_close(file) == 0);
    assert(V3DTestPoll(device, &older) == OS_EOK);
    assert(v3d_vali_syncobj_destroy(device->Fd, imported) == 0);
    assert(V3DTestPoll(device, &older) == OS_ENOENT);
    assert(v3d_vali_syncobj_destroy(device->Fd, syncobj) == 0);
    V3DTestSettle();
}

/**
 * A signaled sync object exports a sync file that names nothing, and that is
 * signaled. Importing it replaces what a sync object named before.
 */
static void
__ExportSignaled(
    _In_    struct V3DTestDevice* device,
    _In_    uint32_t              buffer)
{
    struct ctt_graphicsobjectref completion;
    uint32_t signaled;
    uint32_t pending;
    uint32_t empty;
    int file;

    assert(v3d_vali_syncobj_create(device->Fd, DRM_SYNCOBJ_CREATE_SIGNALED, &signaled) == 0);
    assert(v3d_vali_syncobj_export_sync_file(device->Fd, signaled, &file) == 0);

    assert(v3d_vali_syncobj_create(device->Fd, 0, &empty) == 0);
    assert(v3d_vali_syncobj_import_sync_file(device->Fd, empty, file) == 0);
    assert(__Signaled(device->Fd, empty));

    // The pending sync object lets go of its job, the last holder.
    pending = V3DTestJobSyncobj(device, buffer, TEST_SIZE, TEST_LONG_DELAY, &completion);
    assert(!__Signaled(device->Fd, pending));
    assert(v3d_vali_syncobj_import_sync_file(device->Fd, pending, file) == 0);
    assert(__Signaled(device->Fd, pending));
    assert(V3DTestPoll(device, &completion) == OS_ENOENT);

    assert(v3d_vali_sync_file_close(file) == 0);
    assert(v3d_vali_syncobj_destroy(device->Fd, signaled) == 0);
    assert(v3d_vali_syncobj_destroy(device->Fd, empty) == 0);
    assert(v3d_vali_syncobj_destroy(device->Fd, pending) == 0);
    V3DTestSettle();
}

/**
 * Duplicate and merge. A merge of two sync files names both completions and
 * cannot be imported yet. A merge that adds nothing new, and a merge into
 * none, name one completion and can be imported.
 */
static void
__DupAndMerge(
    _In_    struct V3DTestDevice* device,
    _In_    uint32_t              buffer)
{
    struct ctt_graphicsobjectref first;
    struct ctt_graphicsobjectref second;
    uint32_t firstSyncobj;
    uint32_t secondSyncobj;
    uint32_t imported;
    int firstFile;
    int secondFile;
    int copy;
    int merged;
    int old;

    firstSyncobj = V3DTestJobSyncobj(device, buffer, TEST_SIZE, TEST_LONG_DELAY, &first);
    secondSyncobj = V3DTestJobSyncobj(device, buffer, TEST_SIZE, TEST_LONG_DELAY, &second);
    assert(v3d_vali_syncobj_export_sync_file(device->Fd, firstSyncobj, &firstFile) == 0);
    assert(v3d_vali_syncobj_export_sync_file(device->Fd, secondSyncobj, &secondFile) == 0);
    assert(v3d_vali_syncobj_destroy(device->Fd, firstSyncobj) == 0);
    assert(v3d_vali_syncobj_destroy(device->Fd, secondSyncobj) == 0);

    // A duplicate is a holder of its own.
    copy = v3d_vali_sync_file_dup(firstFile);
    assert(copy >= 0 && copy != firstFile);

    // Merge into none: a new handle that names the same completion.
    merged = -1;
    assert(v3d_vali_sync_file_merge(&merged, copy) == 0);
    assert(merged >= 0 && merged != copy);
    imported = __Import(device->Fd, merged);
    assert(!__Signaled(device->Fd, imported));
    assert(v3d_vali_syncobj_destroy(device->Fd, imported) == 0);

    // Merging a duplicate adds nothing new.
    old = merged;
    assert(v3d_vali_sync_file_merge(&merged, firstFile) == 0);
    assert(merged != old);
    EXPECT_FAILURE(v3d_vali_sync_file_close(old), EBADF);
    imported = __Import(device->Fd, merged);
    assert(v3d_vali_syncobj_destroy(device->Fd, imported) == 0);

    // Two jobs: the merge names both, and import is not possible yet.
    old = merged;
    assert(v3d_vali_sync_file_merge(&merged, secondFile) == 0);
    EXPECT_FAILURE(v3d_vali_sync_file_close(old), EBADF);
    assert(v3d_vali_syncobj_create(device->Fd, DRM_SYNCOBJ_CREATE_SIGNALED, &imported) == 0);
    EXPECT_FAILURE(v3d_vali_syncobj_import_sync_file(device->Fd, imported, merged), ENOSYS);
    assert(__Signaled(device->Fd, imported));
    assert(v3d_vali_syncobj_destroy(device->Fd, imported) == 0);

    // Each completion goes when its last sync file goes.
    assert(v3d_vali_sync_file_close(firstFile) == 0);
    assert(v3d_vali_sync_file_close(copy) == 0);
    assert(v3d_vali_sync_file_close(secondFile) == 0);
    assert(V3DTestPoll(device, &first) == OS_EINPROGRESS);
    assert(V3DTestPoll(device, &second) == OS_EINPROGRESS);
    assert(v3d_vali_sync_file_close(merged) == 0);
    assert(V3DTestPoll(device, &first) == OS_ENOENT);
    assert(V3DTestPoll(device, &second) == OS_ENOENT);
    V3DTestSettle();
}

/** The three kinds of holder of one completion. */
enum __Holder {
    __HolderSyncobj,
    __HolderSyncFile,
    __HolderCopy,
    __HolderCount
};

/** Let go of one holder. */
static void
__Drop(
    _In_    int           fd,
    _In_    enum __Holder holder,
    _In_    uint32_t      syncobj,
    _In_    int           file,
    _In_    int           copy)
{
    switch (holder) {
        case __HolderSyncobj:
            assert(v3d_vali_syncobj_destroy(fd, syncobj) == 0);
            break;
        case __HolderSyncFile:
            assert(v3d_vali_sync_file_close(file) == 0);
            break;
        default:
            assert(v3d_vali_sync_file_close(copy) == 0);
            break;
    }
}

/**
 * A sync object, a sync file and its duplicate name one completion. For each
 * of the six orders in which they let go, the completion stays in the service
 * until the last one goes, and is released then.
 */
static void
__CloseOrders(
    _In_    struct V3DTestDevice* device,
    _In_    uint32_t              buffer)
{
    static const enum __Holder orders[6][__HolderCount] = {
        { __HolderSyncobj, __HolderSyncFile, __HolderCopy },
        { __HolderSyncobj, __HolderCopy, __HolderSyncFile },
        { __HolderSyncFile, __HolderSyncobj, __HolderCopy },
        { __HolderSyncFile, __HolderCopy, __HolderSyncobj },
        { __HolderCopy, __HolderSyncobj, __HolderSyncFile },
        { __HolderCopy, __HolderSyncFile, __HolderSyncobj }
    };
    struct ctt_graphicsobjectref completion;
    uint32_t syncobj;
    int file;
    int copy;
    int order;
    int step;

    for (order = 0; order < 6; order++) {
        syncobj = V3DTestJobSyncobj(device, buffer, TEST_SIZE, 1, &completion);
        assert(v3d_vali_syncobj_export_sync_file(device->Fd, syncobj, &file) == 0);
        copy = v3d_vali_sync_file_dup(file);
        assert(copy >= 0);

        for (step = 0; step < __HolderCount; step++) {
            assert(V3DTestPoll(device, &completion) != OS_ENOENT);
            __Drop(device->Fd, orders[order][step], syncobj, file, copy);
        }
        assert(V3DTestPoll(device, &completion) == OS_ENOENT);
        V3DTestSettle();
    }
}

/**
 * A completion the service no longer has when the sync file, its last
 * holder, is closed. Close reports the failed release, and the handle is
 * gone anyway.
 */
static void
__GoneBehindLayer(
    _In_    struct V3DTestDevice* device,
    _In_    uint32_t              buffer)
{
    struct ctt_graphicsobjectref completion;
    uint32_t syncobj;
    int file;

    syncobj = V3DTestJobSyncobj(device, buffer, TEST_SIZE, 1, &completion);
    assert(v3d_vali_syncobj_export_sync_file(device->Fd, syncobj, &file) == 0);
    assert(v3d_vali_syncobj_destroy(device->Fd, syncobj) == 0);
    V3DTestReleaseCompletion(device, &completion);
    EXPECT_FAILURE(v3d_vali_sync_file_close(file), ENOENT);
    EXPECT_FAILURE(v3d_vali_sync_file_close(file), EBADF);
    V3DTestSettle();
}

/**
 * Completions belong to one session. A sync file of one device cannot be
 * merged with one of another device, or imported into its sync objects.
 */
static void
__TwoDevices(
    _In_    struct V3DTestDevice* first,
    _In_    struct V3DTestDevice* second)
{
    uint32_t firstSyncobj;
    uint32_t secondSyncobj;
    uint32_t emptySyncobj;
    int firstFile;
    int secondFile;
    int merged;

    assert(v3d_vali_syncobj_create(first->Fd, DRM_SYNCOBJ_CREATE_SIGNALED, &firstSyncobj) == 0);
    assert(v3d_vali_syncobj_create(second->Fd, 0, &emptySyncobj) == 0);
    assert(v3d_vali_syncobj_export_sync_file(first->Fd, firstSyncobj, &firstFile) == 0);

    // The sync object stays without a fence.
    EXPECT_FAILURE(v3d_vali_syncobj_import_sync_file(second->Fd, emptySyncobj, firstFile), EINVAL);
    assert(v3d_vali_syncobj_wait(second->Fd, &emptySyncobj, 1, 0, 0, NULL) == -EINVAL);

    assert(v3d_vali_syncobj_create(second->Fd, DRM_SYNCOBJ_CREATE_SIGNALED, &secondSyncobj) == 0);
    assert(v3d_vali_syncobj_export_sync_file(second->Fd, secondSyncobj, &secondFile) == 0);
    merged = firstFile;
    EXPECT_FAILURE(v3d_vali_sync_file_merge(&merged, secondFile), EINVAL);
    assert(merged == firstFile);

    assert(v3d_vali_sync_file_close(firstFile) == 0);
    assert(v3d_vali_sync_file_close(secondFile) == 0);
    assert(v3d_vali_syncobj_destroy(first->Fd, firstSyncobj) == 0);
    assert(v3d_vali_syncobj_destroy(second->Fd, secondSyncobj) == 0);
    assert(v3d_vali_syncobj_destroy(second->Fd, emptySyncobj) == 0);
}

int
main(void)
{
    struct V3DTestDevice device;
    struct V3DTestDevice other;
    uint32_t buffer;

    V3DTestStart("sync-file");
    V3DTestOpenOrAbort(&device);
    buffer = V3DTestCreateBuffer(device.Fd, TEST_SIZE, NULL);
    __ExportSnapshot(&device, buffer);
    __ExportSignaled(&device, buffer);
    __DupAndMerge(&device, buffer);
    __CloseOrders(&device, buffer);
    __GoneBehindLayer(&device, buffer);

    V3DTestOpenOrAbort(&other);
    __TwoDevices(&device, &other);
    V3DTestClose(&other);
    V3DTestClose(&device);
    V3DTestStop();
    puts("v3d vali sync files: export snapshot, import, duplicate, merge, every close "
         "order, a completion gone behind the layer and two devices passed");
    return 0;
}
