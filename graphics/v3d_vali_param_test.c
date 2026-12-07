/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The V3D device layer of Mesa against the real service: DRM_IOCTL_V3D_GET_PARAM
 * through graphics_v3d.describe_gpu. The service runs the V3D extension with
 * the hardware double of a V3D 4.2 and of a V3D 7.1, and the test backend
 * without the extension.
 */
#include "v3d_vali_fixture.h"
#include <common/v3d_device_info.h>
#include <drm-uapi/v3d_drm.h>
#include <v3d_vali.h>
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

// The last parameter v3d_drm.h defines.
#define TEST_LAST_PARAM DRM_V3D_PARAM_CONTEXT_RESET_COUNTER

/** Check a call result of -1 and its errno. */
#define EXPECT_FAILURE(call, error) do { \
        errno = 0;                       \
        assert((call) == -1);            \
        assert(errno == (error));        \
    } while (0)

static const uint32_t g_features[] = {
    DRM_V3D_PARAM_SUPPORTS_TFU,
    DRM_V3D_PARAM_SUPPORTS_CSD,
    DRM_V3D_PARAM_SUPPORTS_CACHE_FLUSH,
    DRM_V3D_PARAM_SUPPORTS_PERFMON,
    DRM_V3D_PARAM_SUPPORTS_MULTISYNC_EXT,
    DRM_V3D_PARAM_SUPPORTS_CPU_QUEUE,
    DRM_V3D_PARAM_SUPPORTS_SUPER_PAGES
};

/** Ask one parameter. @return The layer's result. */
static int
__Get(
    _In_    int       fd,
    _In_    uint32_t  param,
    _Out_   uint64_t* valueOut)
{
    struct drm_v3d_get_param get = { .param = param };
    int result;

    result = v3d_vali_ioctl(fd, DRM_IOCTL_V3D_GET_PARAM, &get);
    *valueOut = get.value;
    return result;
}

/** Ask one parameter that must succeed. */
static uint64_t
__Value(
    _In_    int      fd,
    _In_    uint32_t param)
{
    uint64_t value;

    assert(__Get(fd, param, &value) == 0);
    return value;
}

/**
 * The seven registers are the double's, each under its own parameter, and
 * they decode as v3d_get_device_info decodes them.
 */
static void
__Registers(
    _In_    int                               fd,
    _In_    const struct GraphicsV3dIdentity* identity,
    _In_    uint32_t                          version,
    _In_    uint32_t                          qpus,
    _In_    uint32_t                          revision)
{
    uint64_t ident0;
    uint64_t ident1;
    uint64_t hub3;

    assert(__Value(fd, DRM_V3D_PARAM_V3D_UIFCFG) == identity->UifConfig);
    assert(__Value(fd, DRM_V3D_PARAM_V3D_HUB_IDENT1) == identity->HubIdent1);
    assert(__Value(fd, DRM_V3D_PARAM_V3D_HUB_IDENT2) == identity->HubIdent2);
    assert(__Value(fd, DRM_V3D_PARAM_V3D_HUB_IDENT3) == identity->HubIdent3);
    assert(__Value(fd, DRM_V3D_PARAM_V3D_CORE0_IDENT0) == identity->Core0Ident0);
    assert(__Value(fd, DRM_V3D_PARAM_V3D_CORE0_IDENT1) == identity->Core0Ident1);
    assert(__Value(fd, DRM_V3D_PARAM_V3D_CORE0_IDENT2) == identity->Core0Ident2);

    // The decoding of src/broadcom/common/v3d_device_info.c.
    ident0 = __Value(fd, DRM_V3D_PARAM_V3D_CORE0_IDENT0);
    ident1 = __Value(fd, DRM_V3D_PARAM_V3D_CORE0_IDENT1);
    hub3 = __Value(fd, DRM_V3D_PARAM_V3D_HUB_IDENT3);
    assert(((ident0 >> 24) & 0xff) * 10 + (ident1 & 0xf) == version);
    assert(((ident1 >> 4) & 0xf) * ((ident1 >> 8) & 0xf) == qpus);
    assert(((ident1 >> 28) & 0xf) * 8192 == 64 * 1024);
    assert(((hub3 >> 8) & 0xff) == revision);
}

/**
 * Every answer that does not come from a register: each feature 0, no
 * performance counters, and no reset counters. None of them asks the service
 * again once the device has its description.
 */
static void
__OtherAnswers(
    _In_    int fd)
{
    uint64_t value;
    size_t i;

    V3DTestResetCounts();
    for (i = 0; i < sizeof(g_features) / sizeof(g_features[0]); i++) {
        value = 77;
        assert(__Get(fd, g_features[i], &value) == 0);
        assert(value == 0);
    }
    value = 77;
    assert(__Get(fd, DRM_V3D_PARAM_MAX_PERF_COUNTERS, &value) == 0 && value == 0);
    EXPECT_FAILURE(__Get(fd, DRM_V3D_PARAM_GLOBAL_RESET_COUNTER, &value), EINVAL);
    EXPECT_FAILURE(__Get(fd, DRM_V3D_PARAM_CONTEXT_RESET_COUNTER, &value), EINVAL);
    assert(g_v3dTest.Calls == 0);
}

/**
 * Wrong questions fail as on Linux, without a call: a parameter past the last
 * one, pad not zero, and a register question with a value that is not zero.
 * The last question is a feature question, which asks the service once.
 */
static void
__WrongQuestions(
    _In_    int fd)
{
    struct drm_v3d_get_param get = { .param = DRM_V3D_PARAM_V3D_CORE0_IDENT0, .value = 1 };
    uint64_t value;

    EXPECT_FAILURE(__Get(fd, TEST_LAST_PARAM + 1, &value), EINVAL);
    EXPECT_FAILURE(__Get(fd, UINT32_MAX, &value), EINVAL);
    EXPECT_FAILURE(v3d_vali_ioctl(fd, DRM_IOCTL_V3D_GET_PARAM, &get), EINVAL);
    assert(get.value == 1);
    get.value = 0;
    get.pad = 1;
    EXPECT_FAILURE(v3d_vali_ioctl(fd, DRM_IOCTL_V3D_GET_PARAM, &get), EINVAL);
    assert(get.value == 0);

    assert(g_v3dTest.Calls == 0);

    // A feature question ignores the value it is given, as on Linux.
    get.param = DRM_V3D_PARAM_SUPPORTS_TFU;
    get.pad = 0;
    get.value = 5;
    assert(v3d_vali_ioctl(fd, DRM_IOCTL_V3D_GET_PARAM, &get) == 0 && get.value == 0);
}

/**
 * The driver's own decoder, v3d_get_device_info from
 * src/broadcom/common/v3d_device_info.c, over the layer's ioctl entry. It
 * asks five parameters, and one describe_gpu call answers them all.
 */
static void
__DriverDecoder(
    _In_    enum V3DTestServiceKind kind,
    _In_    int                     version,
    _In_    int                     revision,
    _In_    int                     qpus)
{
    struct V3DTestDevice device;
    struct v3d_device_info info;
    v3d_ioctl_fun ioctl = v3d_vali_ioctl;

    V3DTestStartService("param-decoder", kind);
    V3DTestOpenOrAbort(&device);

    memset(&info, 0, sizeof(info));
    V3DTestResetCounts();
    assert(v3d_get_device_info(device.Fd, &info, ioctl));
    assert(g_v3dTest.Calls == 1);
    assert(info.ver == version);
    assert(info.rev == revision);
    assert(info.compat_rev == 0);
    assert(info.vpm_size == 64 * 1024);
    assert(info.qpu_count == qpus);
    assert(info.max_perfcnt == 0);
    assert(!info.has_reset_counter);

    V3DTestClose(&device);
    V3DTestStop();
}

/**
 * A V3D 4.2. The first question asks the service once, wrong questions ask
 * nothing, and every later question answers from the kept description.
 */
static void
__V3d42(void)
{
    struct V3DTestDevice device;

    V3DTestStartService("param-42", V3DTestServiceV3d42);
    V3DTestOpenOrAbort(&device);

    // The feature question at the end of the wrong ones is the first call.
    V3DTestResetCounts();
    __WrongQuestions(device.Fd);
    assert(g_v3dTest.Calls == 1);
    __Registers(device.Fd, GraphicsV3dDoubleIdentity(GraphicsV3dDoubleV42), 42, 8, 14);
    assert(g_v3dTest.Calls == 1);
    __OtherAnswers(device.Fd);
    assert(g_v3dTest.Gpu.IdentityCalls == 1);

    V3DTestClose(&device);
    V3DTestStop();
}

/**
 * A V3D 7.1. A reply lost in the transport is asked again, and the second
 * answer is used.
 */
static void
__V3d71(void)
{
    struct V3DTestDevice device;

    V3DTestStartService("param-71", V3DTestServiceV3d71);
    V3DTestOpenOrAbort(&device);

    V3DTestResetCounts();
    g_v3dTest.LoseReplies = 1;
    __Registers(device.Fd, GraphicsV3dDoubleIdentity(GraphicsV3dDoubleV71), 71, 16, 7);
    assert(g_v3dTest.Calls == 2 && g_v3dTest.LoseReplies == 0);
    __OtherAnswers(device.Fd);

    V3DTestClose(&device);
    V3DTestStop();
}

/**
 * Features the layer does not serve stay 0, also when the service sets every
 * bit. A service that cannot run command lists fails every known question
 * with ENODEV, and the layer asks again once the service can.
 */
static void
__Features(void)
{
    struct V3DTestDevice device;
    uint64_t value;

    V3DTestStartService("param-features", V3DTestServiceV3d42);
    V3DTestOpenOrAbort(&device);

    g_v3dTest.ReplyFault = V3DTestReplyNoCommandLists;
    V3DTestResetCounts();
    EXPECT_FAILURE(__Get(device.Fd, DRM_V3D_PARAM_V3D_CORE0_IDENT0, &value), ENODEV);
    EXPECT_FAILURE(__Get(device.Fd, DRM_V3D_PARAM_SUPPORTS_TFU, &value), ENODEV);
    EXPECT_FAILURE(__Get(device.Fd, DRM_V3D_PARAM_MAX_PERF_COUNTERS, &value), ENODEV);
    EXPECT_FAILURE(__Get(device.Fd, DRM_V3D_PARAM_GLOBAL_RESET_COUNTER, &value), ENODEV);
    assert(g_v3dTest.Calls == 4);

    g_v3dTest.ReplyFault = V3DTestReplyAllFeatures;
    __Registers(device.Fd, GraphicsV3dDoubleIdentity(GraphicsV3dDoubleV42), 42, 8, 14);
    __OtherAnswers(device.Fd);
    g_v3dTest.ReplyFault = V3DTestReplyCorrect;

    V3DTestClose(&device);
    V3DTestStop();
}

/**
 * A service without the V3D extension answers describe_gpu and submit_cl
 * with ENOTSUPPORTED. Unknown parameters still fail with EINVAL without a
 * call.
 */
static void
__NoExtension(void)
{
    struct V3DTestDevice device;
    uint32_t handle;
    struct drm_v3d_submit_cl submit = { 0 };
    uint64_t value;

    V3DTestStart("param-none");
    V3DTestOpenOrAbort(&device);
    handle = V3DTestCreateBuffer(device.Fd, 4096, NULL);

    V3DTestResetCounts();
    EXPECT_FAILURE(__Get(device.Fd, TEST_LAST_PARAM + 1, &value), EINVAL);
    assert(g_v3dTest.Calls == 0);
    EXPECT_FAILURE(__Get(device.Fd, DRM_V3D_PARAM_V3D_CORE0_IDENT0, &value), EOPNOTSUPP);
    EXPECT_FAILURE(__Get(device.Fd, DRM_V3D_PARAM_SUPPORTS_CSD, &value), EOPNOTSUPP);
    assert(g_v3dTest.Calls == 2);

    // The submission asks describe_gpu first, to choose the form of the job.
    // The service refuses it, so no job is sent.
    submit.bo_handles = (uintptr_t)&handle;
    submit.bo_handle_count = 1;
    submit.rcl_start = V3DTestQueryAddress(&device, handle);
    submit.rcl_end = submit.rcl_start + 64;
    V3DTestResetCounts();
    EXPECT_FAILURE(v3d_vali_ioctl(device.Fd, DRM_IOCTL_V3D_SUBMIT_CL, &submit), EOPNOTSUPP);
    assert(g_v3dTest.Calls == 1 && g_v3dTest.Submits.Sent == 0);

    V3DTestCloseBuffer(device.Fd, handle);
    V3DTestClose(&device);
    V3DTestStop();
}

int
main(void)
{
    __V3d42();
    __V3d71();
    __DriverDecoder(V3DTestServiceV3d42, 42, 14, 8);
    __DriverDecoder(V3DTestServiceV3d71, 71, 7, 16);
    __Features();
    __NoExtension();
    puts("v3d vali GET_PARAM: the registers of V3D 4.2 and 7.1, the driver's own decoder, features the layer does not "
         "serve, performance and reset counters, wrong questions, a lost reply, a service "
         "without command lists and a service without the V3D extension passed");
    return 0;
}
