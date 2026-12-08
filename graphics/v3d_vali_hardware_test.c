/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * End to end: the V3D device layer of Mesa against the real core, the real
 * V3D extension and the real hardware library, which runs on the register
 * model of a V3D 4.2 and the host DMA model.
 *
 * The layer asks describe_gpu, which leaves feature bit 9 clear because the
 * hardware runs list jobs only, so SUBMIT_CL sends a list job. The bytes the
 * driver writes through its client view are the bytes the GPU reaches through
 * the page table. The job runs through both executors with the addresses of
 * the request, and every device use has ended when the layer sees it end.
 */
#include "v3d_vali_fixture.h"
#include "dma_host.h"
#include <drm-uapi/drm.h>
#include <v3d_vali.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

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
__ListJob(
    _In_    struct V3DTestDevice* device)
{
    struct drm_v3d_get_param param = { .param = DRM_V3D_PARAM_V3D_CORE0_IDENT0 };
    struct drm_v3d_submit_cl submit;
    struct V3DTestScene      scene;
    uint8_t*                 lists;
    uint8_t*                 seen;
    uint32_t                 syncobj;
    uint32_t                 mark;
    uint32_t                 at;
    uint32_t                 i;

    // The identity the library read from the model reaches the driver.
    assert(v3d_vali_ioctl(device->Fd, DRM_IOCTL_V3D_GET_PARAM, &param) == 0);
    assert(param.value == 0x04443356);

    V3DTestCreateScene(device->Fd, &scene);
    lists = V3DTestMap(device->Fd, scene.Lists, V3D_TEST_SCENE_LIST_BYTES);
    for (i = 0; i < V3D_TEST_SCENE_LIST_BYTES; i++) {
        lists[i] = (uint8_t)(i * 7 + 3);
    }
    // The GPU reaches the same bytes through the page table, in every page.
    for (i = 0; i < 4; i++) {
        assert(V3DTestQueryAddress(device, scene.Handles[i]) == scene.Addresses[i]);
    }
    for (i = 0; i < V3D_TEST_SCENE_LIST_BYTES; i += 509) {
        seen = V3dModelTranslate(&g_v3dTest.Model, scene.Addresses[0] + i);
        assert(seen != NULL && *seen == (uint8_t)(i * 7 + 3));
    }

    assert(v3d_vali_syncobj_create(device->Fd, 0, &syncobj) == 0);
    V3DTestSceneJob(&scene, &submit);
    submit.out_sync = syncobj;
    mark = g_v3dTest.Model.WriteCount;
    assert(v3d_vali_ioctl(device->Fd, DRM_IOCTL_V3D_SUBMIT_CL, &submit) == 0);
    // A list job: no session flag, and every buffer in the access list. The
    // layer sends a session job when describe_gpu sets feature bit 9, so
    // this also shows that the bit is clear.
    assert(g_v3dTest.Submits.Sent == 1);
    assert(g_v3dTest.Submits.Commands.Flags == 0);
    assert(g_v3dTest.Submits.Commands.Accesses_count == 4);

    g_v3dTest.Mode = V3DTestDeviceRunning;
    assert(v3d_vali_syncobj_wait(device->Fd, &syncobj, 1, INT64_MAX, 0, NULL) == 0);
    g_v3dTest.Mode = V3DTestDeviceStopped;

    // The GPU ran the request's lists, binning before rendering.
    at = __FindCoreWrite(mark, MODEL_CLE_BINNING_TILE_MEMORY, submit.qma);
    at = __FindCoreWrite(at, MODEL_CLE_BINNING_TILE_MEMORY_SIZE, submit.qms);
    at = __FindCoreWrite(at, MODEL_CLE_BINNING_TILE_STATE, submit.qts | MODEL_CLE_TILE_STATE_ENABLE);
    at = __FindCoreWrite(at, MODEL_CLE_BINNING_START, submit.bcl_start);
    at = __FindCoreWrite(at, MODEL_CLE_BINNING_END, submit.bcl_end);
    at = __FindCoreWrite(at, MODEL_CLE_RENDER_START, submit.rcl_start);
    (void)__FindCoreWrite(at, MODEL_CLE_RENDER_END, submit.rcl_end);
    assert(g_v3dTest.Model.Binning.Starts == 1 && g_v3dTest.Model.Render.Starts == 1);
    // Only the overflow memory still holds a device use.
    assert(g_graphicsDmaHost.ActiveUses == 1);

    assert(v3d_vali_syncobj_destroy(device->Fd, syncobj) == 0);
    V3DTestCloseScene(device->Fd, &scene);
}

/**
 * The rule of v3d_vali_buffer_begin_cpu on real job steps: a CPU write after
 * a submission happens only after the job's device uses have ended. The
 * job is started first, so its uses are active when the begin is called.
 * The begin returns only after the hardware library ended them, and the
 * write that follows reaches the GPU's view of the buffer.
 */
static void
__CpuAfterJob(
    _In_    struct V3DTestDevice* device)
{
    struct drm_v3d_submit_cl submit;
    struct V3DTestScene      scene;
    uint8_t*                 lists;
    uint8_t*                 seen;
    uint32_t                 polls;

    V3DTestCreateScene(device->Fd, &scene);
    V3DTestSceneJob(&scene, &submit);
    assert(v3d_vali_ioctl(device->Fd, DRM_IOCTL_V3D_SUBMIT_CL, &submit) == 0);

    // Run the device until the job holds a device use of each of its four
    // buffers, beside the overflow memory. The progress calls made while the
    // submission waited for its reply may have started the job already.
    g_v3dTest.Mode = V3DTestDeviceRunning;
    for (polls = 0; g_graphicsDmaHost.ActiveUses == 1; polls++) {
        assert(polls < 1000);
        assert(V3DTestPoll(device, &g_v3dTest.Submits.Completion) == OS_EINPROGRESS);
    }
    assert(g_graphicsDmaHost.ActiveUses == 5);

    assert(v3d_vali_buffer_begin_cpu(device->Fd, scene.Lists) == 0);
    g_v3dTest.Mode = V3DTestDeviceStopped;
    assert(g_graphicsDmaHost.ActiveUses == 1);
    assert(V3DTestPoll(device, &g_v3dTest.Submits.Completion) == OS_EOK);

    lists = V3DTestMap(device->Fd, scene.Lists, V3D_TEST_SCENE_LIST_BYTES);
    lists[0] = 0x5a;
    seen = V3dModelTranslate(&g_v3dTest.Model, scene.Addresses[0]);
    assert(seen != NULL && *seen == 0x5a);
    V3DTestCloseScene(device->Fd, &scene);
}

int
main(void)
{
    struct V3DTestDevice device;

    V3DTestStartService("hardware", V3DTestServiceHardware42);
    V3DTestOpenOrAbort(&device);
    __ListJob(&device);
    __CpuAfterJob(&device);
    V3DTestClose(&device);
    V3DTestSettle();
    V3DTestStop();
    puts("v3d vali on the hardware library: a list job from SUBMIT_CL through the core, the "
         "extension and the hardware library on the register model, and a CPU write only "
         "after the job's device uses ended passed");
    return 0;
}
