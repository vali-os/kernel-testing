/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * End to end: the V3D device layer of Mesa against the real core, the real
 * V3D extension and the real hardware library, which runs on the register
 * model of a V3D 4.2 and the host DMA model.
 *
 * The library offers session jobs on its device storage, so describe_gpu
 * sets feature bit 9 and SUBMIT_CL sends a session job. With the bit hidden
 * from the layer (V3DTestReplyNoSessionJobs) it sends a list job. In both
 * forms the bytes the driver writes through its client view are the bytes
 * the GPU reaches through the page table, the job runs through both
 * executors with the addresses of the request, and every device use has
 * ended when the layer sees it end. A list job holds a use of each of its
 * four buffers, a session job only of the three its lists and tile ranges
 * name. The library's device storage also gives feature bit 3 of
 * get_device. With it, v3d_vali_buffer_begin_cpu does not wait for a job.
 * Without it (the fixture hides it), begin waits until the job's device uses
 * have ended.
 */
#include "v3d_vali_fixture.h"
#include "dma_host.h"
#include <drm-uapi/drm.h>
#include <v3d_vali.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

// The session job flag of submit_cl (graphics_v3d.gr, Flags bit 0).
#define TEST_FLAG_SESSION_JOB 1U

/** The form the layer is to send, and what follows from it. */
enum __Form {
    __FormList,
    __FormSession
};

/** Device uses a job of the form holds: every buffer, or the named ones. */
static uint32_t
__UsesOf(
    _In_    enum __Form form)
{
    // The scene's lists, tile allocation, tile state and target. A session
    // job names the first three through its lists and tile ranges.
    return form == __FormList ? 4U : 3U;
}

/**
 * Open the device so the layer sees feature bit 9 as the form needs, and
 * feature bit 3 as viewsBit says.
 */
static void
__Open(
    _Out_   struct V3DTestDevice* device,
    _In_    enum __Form           form,
    _In_    enum V3DTestViewsBit  viewsBit)
{
    g_v3dTest.ReplyFault = form == __FormList ? V3DTestReplyNoSessionJobs : V3DTestReplyCorrect;
    g_v3dTest.ViewsBit = viewsBit;
    V3DTestOpenOrAbort(device);
}

/** Find the next write of a core register from a position on. */
static uint32_t
__FindCoreWrite(
    _In_    uint32_t from,
    _In_    uint32_t offset,
    _In_    uint32_t value)
{
    const struct V3dModel* model = &g_v3dTest.Model;
    uint32_t               at = V3dModelFindWrite(model, from, V3dModelCore, offset);

    assert(at < model->WriteCount);
    assert(model->Writes[at].Value == value);
    return at;
}

static void
__Job(
    _In_    enum __Form form)
{
    struct drm_v3d_get_param param = { .param = DRM_V3D_PARAM_V3D_CORE0_IDENT0 };
    struct drm_v3d_submit_cl submit;
    struct V3DTestDevice     device;
    struct V3DTestScene      scene;
    uint8_t*                 lists;
    uint8_t*                 seen;
    uint32_t                 syncobj;
    uint32_t                 sent;
    uint32_t                 mark;
    uint32_t                 at;
    uint32_t                 i;

    __Open(&device, form, V3DTestViewsBitOfService);
    // The identity the library read from the model reaches the driver.
    assert(v3d_vali_ioctl(device.Fd, DRM_IOCTL_V3D_GET_PARAM, &param) == 0);
    assert(param.value == 0x04443356);

    V3DTestCreateScene(device.Fd, &scene);
    lists = V3DTestMap(device.Fd, scene.Lists, V3D_TEST_SCENE_LIST_BYTES);
    for (i = 0; i < V3D_TEST_SCENE_LIST_BYTES; i++) {
        lists[i] = (uint8_t)(i * 7 + 3);
    }
    // The GPU reaches the same bytes through the page table, in every page.
    for (i = 0; i < 4; i++) {
        assert(V3DTestQueryAddress(&device, scene.Handles[i]) == scene.Addresses[i]);
    }
    for (i = 0; i < V3D_TEST_SCENE_LIST_BYTES; i += 509) {
        seen = V3dModelTranslate(&g_v3dTest.Model, scene.Addresses[0] + i);
        assert(seen != NULL && *seen == (uint8_t)(i * 7 + 3));
    }

    assert(v3d_vali_syncobj_create(device.Fd, 0, &syncobj) == 0);
    V3DTestSceneJob(&scene, &submit);
    submit.out_sync = syncobj;
    sent = g_v3dTest.Submits.Sent;
    mark = g_v3dTest.Model.WriteCount;
    assert(v3d_vali_ioctl(device.Fd, DRM_IOCTL_V3D_SUBMIT_CL, &submit) == 0);
    // The layer picks the form from feature bit 9 alone: a session job names
    // no buffer, a list job every one.
    assert(g_v3dTest.Submits.Sent == sent + 1);
    if (form == __FormSession) {
        assert(g_v3dTest.Submits.Commands.Flags == TEST_FLAG_SESSION_JOB);
        assert(g_v3dTest.Submits.Commands.Accesses_count == 0);
    } else {
        assert(g_v3dTest.Submits.Commands.Flags == 0);
        assert(g_v3dTest.Submits.Commands.Accesses_count == 4);
    }

    g_v3dTest.Mode = V3DTestDeviceRunning;
    assert(v3d_vali_syncobj_wait(device.Fd, &syncobj, 1, INT64_MAX, 0, NULL) == 0);
    g_v3dTest.Mode = V3DTestDeviceStopped;

    // The GPU ran the request's lists, binning before rendering.
    at = __FindCoreWrite(mark, MODEL_CLE_BINNING_TILE_MEMORY, submit.qma);
    at = __FindCoreWrite(at, MODEL_CLE_BINNING_TILE_MEMORY_SIZE, submit.qms);
    at = __FindCoreWrite(at, MODEL_CLE_BINNING_TILE_STATE, submit.qts | MODEL_CLE_TILE_STATE_ENABLE);
    at = __FindCoreWrite(at, MODEL_CLE_BINNING_START, submit.bcl_start);
    at = __FindCoreWrite(at, MODEL_CLE_BINNING_END, submit.bcl_end);
    at = __FindCoreWrite(at, MODEL_CLE_RENDER_START, submit.rcl_start);
    (void)__FindCoreWrite(at, MODEL_CLE_RENDER_END, submit.rcl_end);
    // Only the overflow memory still holds a device use.
    assert(g_graphicsDmaHost.ActiveUses == 1);

    assert(v3d_vali_syncobj_destroy(device.Fd, syncobj) == 0);
    V3DTestCloseScene(device.Fd, &scene);
    V3DTestClose(&device);
}

/**
 * The rule of v3d_vali_buffer_begin_cpu without feature bit 3, on real job
 * steps: a CPU write after a submission happens only after the job has ended.
 * The fixture hides the bit that the library's storage gives. The job is started
 * first, so its uses are active when the begin is called. The begin returns
 * only after the hardware library ended them, and the write that follows
 * reaches the GPU's view of the buffer. In the session form the lists are
 * one of the named buffers, so the same holds.
 */
static void
__CpuAfterJob(
    _In_    enum __Form form)
{
    struct drm_v3d_submit_cl submit;
    struct V3DTestDevice     device;
    struct V3DTestScene      scene;
    uint8_t*                 lists;
    uint8_t*                 seen;
    uint32_t                 polls;

    __Open(&device, form, V3DTestViewsBitClear);
    V3DTestCreateScene(device.Fd, &scene);
    V3DTestSceneJob(&scene, &submit);
    assert(v3d_vali_ioctl(device.Fd, DRM_IOCTL_V3D_SUBMIT_CL, &submit) == 0);

    // Run the device until the job holds its device uses, beside the
    // overflow memory. The progress calls made while the submission waited
    // for its reply may have started the job already.
    g_v3dTest.Mode = V3DTestDeviceRunning;
    for (polls = 0; g_graphicsDmaHost.ActiveUses == 1; polls++) {
        assert(polls < 1000);
        assert(V3DTestPoll(&device, &g_v3dTest.Submits.Completion) == OS_EINPROGRESS);
    }
    assert(g_graphicsDmaHost.ActiveUses == 1 + __UsesOf(form));

    assert(v3d_vali_buffer_begin_cpu(device.Fd, scene.Lists) == 0);
    g_v3dTest.Mode = V3DTestDeviceStopped;
    assert(g_graphicsDmaHost.ActiveUses == 1);
    assert(V3DTestPoll(&device, &g_v3dTest.Submits.Completion) == OS_EOK);

    lists = V3DTestMap(device.Fd, scene.Lists, V3D_TEST_SCENE_LIST_BYTES);
    lists[0] = 0x5a;
    seen = V3dModelTranslate(&g_v3dTest.Model, scene.Addresses[0]);
    assert(seen != NULL && *seen == 0x5a);
    V3DTestCloseScene(device.Fd, &scene);
    V3DTestClose(&device);
}

/**
 * With feature bit 3, which the library's device storage gives, begin
 * returns at once while the job still holds its device uses, and asks the
 * service nothing. The job ends on its own afterwards.
 */
static void
__CpuWhileJobRuns(
    _In_    enum __Form form)
{
    struct drm_v3d_submit_cl submit;
    struct V3DTestDevice     device;
    struct V3DTestScene      scene;
    uint32_t                 polls;

    __Open(&device, form, V3DTestViewsBitOfService);
    V3DTestCreateScene(device.Fd, &scene);
    V3DTestSceneJob(&scene, &submit);
    assert(v3d_vali_ioctl(device.Fd, DRM_IOCTL_V3D_SUBMIT_CL, &submit) == 0);

    g_v3dTest.Mode = V3DTestDeviceRunning;
    for (polls = 0; g_graphicsDmaHost.ActiveUses == 1; polls++) {
        assert(polls < 1000);
        assert(V3DTestPoll(&device, &g_v3dTest.Submits.Completion) == OS_EINPROGRESS);
    }
    assert(g_graphicsDmaHost.ActiveUses == 1 + __UsesOf(form));

    // The device still runs, so a begin that waited would end, and its call
    // would be seen.
    V3DTestResetCounts();
    assert(v3d_vali_buffer_begin_cpu(device.Fd, scene.Lists) == 0);
    g_v3dTest.Mode = V3DTestDeviceStopped;
    assert(g_v3dTest.Calls == 0 && g_v3dTest.ProgressSteps == 0);
    assert(g_graphicsDmaHost.ActiveUses == 1 + __UsesOf(form));
    assert(V3DTestPoll(&device, &g_v3dTest.Submits.Completion) == OS_EINPROGRESS);

    V3DTestSettle();
    assert(g_graphicsDmaHost.ActiveUses == 1);
    V3DTestCloseScene(device.Fd, &scene);
    V3DTestClose(&device);
}

int
main(void)
{
    V3DTestStartService("hardware", V3DTestServiceHardware42);
    __Job(__FormSession);
    __Job(__FormList);
    __CpuAfterJob(__FormSession);
    __CpuAfterJob(__FormList);
    __CpuWhileJobRuns(__FormSession);
    __CpuWhileJobRuns(__FormList);
    g_v3dTest.ReplyFault = V3DTestReplyCorrect;
    g_v3dTest.ViewsBit = V3DTestViewsBitOfService;
    V3DTestSettle();
    V3DTestStop();
    puts("v3d vali on the hardware library: a session job and a list job from SUBMIT_CL through the core, "
         "the extension and the hardware library on the register model, without feature bit 3 a CPU write only "
         "after the job's device uses ended, and with the library's bit 3 no wait for them, in both forms, passed");
    return 0;
}
