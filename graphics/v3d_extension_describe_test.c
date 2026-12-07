/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "v3d_fixture.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

/** The values Mesa's v3d_get_device_info derives from the identity registers. */
struct __MesaDeviceInfo {
    uint32_t Version;
    uint32_t QpuCount;
    uint32_t VpmBytes;
    uint32_t Revision;
    uint32_t CompatibilityRevision;
};

/** Decode the identity as Mesa's src/broadcom/common/v3d_device_info.c does. */
static struct __MesaDeviceInfo
__DecodeAsMesa(
    _In_    const struct GraphicsV3dIdentity* identity)
{
    struct __MesaDeviceInfo info;
    uint32_t                major = (identity->Core0Ident0 >> 24) & 0xff;
    uint32_t                minor = identity->Core0Ident1 & 0xf;

    info.Version = major * 10 + minor;
    info.QpuCount = ((identity->Core0Ident1 >> 4) & 0xf) * ((identity->Core0Ident1 >> 8) & 0xf);
    info.VpmBytes = ((identity->Core0Ident1 >> 28) & 0xf) * 8192;
    info.Revision = (identity->HubIdent3 >> 8) & 0xff;
    info.CompatibilityRevision = (identity->HubIdent3 >> 16) & 0xff;
    return info;
}

/**
 * The identity reaches the client exactly as the hardware reported it, and
 * the features say yes only to command list jobs, in both forms.
 */
static void
__DescribeGpu(
    _In_    enum GraphicsV3dDoubleGpu gpu,
    _In_    uint32_t                  expectedVersion,
    _In_    uint32_t                  expectedQpus,
    _In_    uint32_t                  expectedRevision)
{
    struct GraphicsV3dDouble  device = { .Gpu = gpu };
    struct GraphicsService*   service;
    struct GraphicsV3d*       extension;
    struct GraphicsTestClient client;
    struct GraphicsV3dInfo    info;
    struct __MesaDeviceInfo   decoded;

    GraphicsV3dDoubleCreate(&device, 11, &service, &extension);
    assert(device.IdentityCalls == 1);
    GraphicsTestOpenClient(service, 1, &client);

    memset(&info, 0xa5, sizeof(info));
    assert(GraphicsV3dDescribe(service, extension, &client.Caller, &client.Session, &info) == OS_EOK);
    assert(memcmp(&info.Identity, GraphicsV3dDoubleIdentity(gpu), sizeof(info.Identity)) == 0);
    assert(info.Features == (GRAPHICS_V3D_FEATURE_COMMAND_LISTS | GRAPHICS_V3D_FEATURE_SESSION_JOBS));
    assert((info.Features & GRAPHICS_V3D_FEATURE_TEXTURE_FORMATTING) == 0);
    assert((info.Features & GRAPHICS_V3D_FEATURE_COMPUTE) == 0);
    assert((info.Features & GRAPHICS_V3D_FEATURE_CACHE_FLUSH) == 0);
    assert((info.Features & GRAPHICS_V3D_FEATURE_PERFORMANCE_COUNTERS) == 0);
    assert((info.Features & GRAPHICS_V3D_FEATURE_MULTIPLE_SYNCS) == 0);
    assert((info.Features & GRAPHICS_V3D_FEATURE_CPU_JOBS) == 0);
    assert((info.Features & GRAPHICS_V3D_FEATURE_SUPER_PAGES) == 0);
    assert((info.Features & GRAPHICS_V3D_FEATURE_RESET_COUNTERS) == 0);

    // The registers are what Mesa decodes. The double's values must give the
    // GPU they stand for.
    decoded = __DecodeAsMesa(&info.Identity);
    assert(decoded.Version == expectedVersion && decoded.QpuCount == expectedQpus);
    assert(decoded.VpmBytes == 65536 && decoded.Revision == expectedRevision);
    assert(decoded.CompatibilityRevision == 0);

    // Describing again reads nothing from the hardware.
    assert(GraphicsV3dDescribe(service, extension, &client.Caller, &client.Session, &info) == OS_EOK);
    assert(device.IdentityCalls == 1);
    GraphicsV3dDoubleDestroy(service, extension, &device);
}

/** A caller without the session learns nothing, and the answer is untouched. */
static void
__DescribeNeedsSession(void)
{
    struct GraphicsV3dDouble  device = { .Gpu = GraphicsV3dDoubleV42 };
    struct GraphicsService*   service;
    struct GraphicsV3d*       extension;
    struct GraphicsTestClient client;
    struct GraphicsTestClient other;
    struct GraphicsSessionRef stale;
    struct GraphicsV3dInfo    info;
    struct GraphicsV3dInfo    untouched;

    GraphicsV3dDoubleCreate(&device, 12, &service, &extension);
    GraphicsTestOpenClient(service, 1, &client);
    GraphicsTestOpenClient(service, 2, &other);
    memset(&info, 0x5a, sizeof(info));
    untouched = info;

    assert(GraphicsV3dDescribe(service, extension, &other.Caller, &client.Session, &info) == OS_EPERMISSIONS);
    stale = client.Session;
    stale.Generation++;
    assert(GraphicsV3dDescribe(service, extension, &client.Caller, &stale, &info) == OS_ENOENT);
    assert(memcmp(&info, &untouched, sizeof(info)) == 0);

    // A closing session may still ask which GPU it has.
    device.Test.BusyDestroy = true;
    assert(GraphicsSessionClose(service, &client.Caller, &client.Session) != OS_EOK);
    assert(GraphicsV3dDescribe(service, extension, &client.Caller, &client.Session, &info) == OS_EOK);
    device.Test.BusyDestroy = false;
    GraphicsV3dDoubleDestroy(service, extension, &device);
}

/** An extension is only made from complete hardware with a readable identity. */
static void
__CreateNeedsHardware(void)
{
    struct GraphicsV3dDouble      device = { .Gpu = GraphicsV3dDoubleV71 };
    struct GraphicsV3dHardware    hardware = GraphicsV3dDoubleHardware(&device);
    struct GraphicsV3dHardwareOps incomplete = *hardware.Ops;
    struct GraphicsV3dHardware    broken = hardware;
    struct GraphicsV3d*           extension = NULL;

    device.FailIdentity = true;
    assert(GraphicsV3dCreate(&hardware, &extension) == OS_EDEVFAULT);
    assert(extension == NULL && device.IdentityCalls == 1);

    broken.Ops = NULL;
    assert(GraphicsV3dCreate(&broken, &extension) == OS_EINVALPARAMS);
    broken.Ops = &incomplete;
    incomplete.PrepareCommandList = NULL;
    assert(GraphicsV3dCreate(&broken, &extension) == OS_EINVALPARAMS);
    incomplete = *hardware.Ops;
    incomplete.ReadIdentity = NULL;
    assert(GraphicsV3dCreate(&broken, &extension) == OS_EINVALPARAMS);
    assert(extension == NULL && device.IdentityCalls == 1);

    device.FailIdentity = false;
    assert(GraphicsV3dCreate(&hardware, &extension) == OS_EOK);
    assert(extension != NULL && device.IdentityCalls == 2);
    GraphicsV3dDestroy(extension);
}

/**
 * Hardware that runs list jobs only: describe_gpu leaves feature bit 9
 * clear, and a session job is refused before anything is taken. The same
 * request ID then still takes a list job. An unknown job form is refused at
 * creation.
 */
static void
__ListJobsOnly(void)
{
    struct GraphicsV3dDouble   device = { .Gpu = GraphicsV3dDoubleV42, .ListJobsOnly = true, .JobTicks = 1 };
    struct GraphicsV3dHardware hardware;
    struct GraphicsService*    service;
    struct GraphicsV3d*        extension;
    struct GraphicsV3d*        refused = NULL;
    struct GraphicsTestClient  client;
    struct GraphicsV3dScene    scene;
    struct GraphicsV3dTestJob  job;
    struct GraphicsV3dInfo     info;
    struct GraphicsObjectRef   completion;
    struct GraphicsObjectRef   untouched;
    uint32_t                   freeFences;

    GraphicsV3dDoubleCreate(&device, 13, &service, &extension);
    GraphicsTestOpenClient(service, 1, &client);
    assert(GraphicsV3dDescribe(service, extension, &client.Caller, &client.Session, &info) == OS_EOK);
    assert(info.Features == GRAPHICS_V3D_FEATURE_COMMAND_LISTS);

    GraphicsV3dTestCreateScene(service, &client, 1, &scene);
    freeFences = GraphicsTestFreeFences(service);
    GraphicsV3dTestJobInit(&job, 1, &client.Contexts[0]);
    GraphicsV3dTestSetList(&job.Submission.Commands.Rendering, &scene.Commands,
        GRAPHICS_V3D_SCENE_RENDERING, GRAPHICS_V3D_SCENE_LIST_BYTES);
    job.Submission.Commands.Flags = GRAPHICS_V3D_FLAG_SESSION_JOB;
    memset(&completion, 0x5a, sizeof(completion));
    untouched = completion;
    assert(GraphicsV3dTestSubmit(service, extension, &client, &job, &completion) == OS_EINVALPARAMS);
    assert(memcmp(&completion, &untouched, sizeof(completion)) == 0);
    assert(device.Test.Execution.PrepareCalls == 0 && device.Test.Execution.LiveJobs == 0);
    assert(GraphicsTestFreeFences(service) == freeFences);
    assert(GraphicsTestContextJobs(service, &client, &client.Contexts[0]) == 0);

    // The refused request used no ID: a list job takes the same one.
    GraphicsV3dTestSceneJob(&scene, 1, &client.Contexts[0], &job);
    assert(GraphicsV3dTestSubmit(service, extension, &client, &job, &completion) == OS_EOK);
    assert(device.Test.Execution.PrepareCalls == 1);
    assert(GraphicsTestAdvance(&device.Test, service, 2) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &completion, OS_EOK, OS_EOK);
    GraphicsV3dDoubleDestroy(service, extension, &device);

    hardware = GraphicsV3dDoubleHardware(&device);
    hardware.Forms = (enum GraphicsV3dJobForms)(GraphicsV3dListAndSessionJobs + 1);
    assert(GraphicsV3dCreate(&hardware, &refused) == OS_EINVALPARAMS);
    assert(refused == NULL);
}

int
main(void)
{
    __DescribeGpu(GraphicsV3dDoubleV42, 42, 8, 14);
    __DescribeGpu(GraphicsV3dDoubleV71, 71, 16, 7);
    __DescribeNeedsSession();
    __CreateNeedsHardware();
    __ListJobsOnly();
    puts("graphics v3d extension describe: identity of V3D 4.2 and 7.1, service features, job forms and creation passed");
    return 0;
}
