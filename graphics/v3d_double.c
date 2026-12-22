/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "v3d_double.h"
#include <assert.h>
#include <stdlib.h>

// Identity registers from Mesa's drm-shim for V3D
// (librt/mesa/src/broadcom/drm-shim/v3d_noop.c). Decoded the way Mesa does:
// 4.2 has 2 slices of 4 QPUs, a 64 KiB VPM and revision 14. 7.1 has 4 slices
// of 4 QPUs, a 64 KiB VPM and revision 7.
static const struct GraphicsV3dIdentity g_identity42 = {
    .UifConfig = 0x00000045,
    .HubIdent1 = 0x000e1124,
    .HubIdent2 = 0x00000100,
    .HubIdent3 = 0x00000e00,
    .Core0Ident0 = 0x04443356,
    .Core0Ident1 = 0x81001422,
    .Core0Ident2 = 0x40078121
};

static const struct GraphicsV3dIdentity g_identity71 = {
    .UifConfig = 0x00000045,
    .HubIdent1 = 0x00081117,
    .HubIdent2 = 0x00001900,
    .HubIdent3 = 0x00000700,
    .Core0Ident0 = 0x07443356,
    .Core0Ident1 = 0x81001441,
    .Core0Ident2 = 0xc0078101
};

/**
 * One job of the double. It does no work, it only takes time.
 * Ticks: Device ticks from Start until the job ends, taken from JobTicks at
 *        Prepare.
 * ReadyTick: The device tick at which the job ends. Set by Start.
 * Result: The result the job ends with.
 */
struct __DoubleJob {
    uint32_t Ticks;
    uint64_t ReadyTick;
    oserr_t  Result;
};

const struct GraphicsV3dIdentity*
GraphicsV3dDoubleIdentity(
    _In_    enum GraphicsV3dDoubleGpu gpu)
{
    return gpu == GraphicsV3dDoubleV71 ? &g_identity71 : &g_identity42;
}

static oserr_t
__ReadIdentity(
    _In_    void*                       device,
    _Out_   struct GraphicsV3dIdentity* identityOut)
{
    struct GraphicsV3dDouble* gpu = device;

    gpu->IdentityCalls++;
    if (gpu->FailIdentity) {
        return OS_EDEVFAULT;
    }
    *identityOut = *GraphicsV3dDoubleIdentity(gpu->Gpu);
    return OS_EOK;
}

/** Keep what Prepare received, for tests to compare with what they sent. */
static void
__RecordPrepare(
    _InOut_ struct GraphicsV3dDouble*            gpu,
    _In_    const struct GraphicsJobResources*   resources,
    _In_    const struct GraphicsV3dHardwareJob* job)
{
    struct GraphicsTestExecution* execution = &gpu->Test.Execution;
    uint32_t                      i;

    execution->PrepareCalls++;
    execution->PreparedCount = resources->AccessCount;
    for (i = 0; i < resources->AccessCount && i < GRAPHICS_TEST_RECORDED_ACCESSES; i++) {
        execution->Prepared[i] = resources->Accesses[i];
    }
    gpu->Prepared = *job;
    gpu->PreparedContext = resources->Context;
}

static oserr_t
__PrepareCommandList(
    _In_    void*                                device,
    _In_    const struct GraphicsJobResources*   resources,
    _In_    const struct GraphicsV3dHardwareJob* job,
    _Out_   void**                               preparedOut)
{
    struct GraphicsV3dDouble* gpu = device;
    struct __DoubleJob*       record;

    __RecordPrepare(gpu, resources, job);
    if (gpu->Test.Execution.FailPrepare) {
        return OS_EOOM;
    }
    record = calloc(1, sizeof(*record));
    if (record == NULL) {
        return OS_EOOM;
    }
    // A preset failure result is the answer of a GPU that rejected the job.
    record->Result = gpu->Test.Execution.Result;
    record->Ticks = gpu->JobTicks;
    gpu->Test.Execution.LiveJobs++;
    *preparedOut = record;
    return OS_EOK;
}

static const struct GraphicsV3dHardwareOps g_hardwareOps = {
    .ReadIdentity = __ReadIdentity,
    .PrepareCommandList = __PrepareCommandList
};

struct GraphicsV3dHardware
GraphicsV3dDoubleHardware(
    _In_    struct GraphicsV3dDouble* device)
{
    struct GraphicsV3dHardware hardware = {
        .Ops = &g_hardwareOps,
        .Device = device,
        .Forms = GraphicsV3dListAndSessionJobs
    };

    if (device->ListJobsOnly) {
        hardware.Forms = GraphicsV3dListJobsOnly;
    }
    return hardware;
}

static oserr_t
__StartJob(
    _In_    void* device,
    _InOut_ void* preparedJob)
{
    struct GraphicsV3dDouble* gpu = device;
    struct __DoubleJob*       job = preparedJob;

    gpu->Test.Execution.StartCalls++;
    if (gpu->Test.Execution.FailStart) {
        return OS_EDEVFAULT;
    }
    job->ReadyTick = gpu->Test.Execution.Tick + job->Ticks;
    return OS_EOK;
}

static oserr_t
__PollJob(
    _In_    void*    device,
    _InOut_ void*    preparedJob,
    _Out_   oserr_t* resultOut)
{
    struct GraphicsV3dDouble* gpu = device;
    struct __DoubleJob*       job = preparedJob;

    if (gpu->Test.Execution.PollError) {
        return OS_EUNKNOWN;
    }
    if (gpu->Test.Execution.Hang || gpu->Test.Execution.Tick < job->ReadyTick) {
        return OS_EINPROGRESS;
    }
    gpu->Test.Execution.CompletedJobs++;
    *resultOut = job->Result;
    return OS_EOK;
}

static void
__DestroyJob(
    _In_    void* device,
    _InOut_ void* preparedJob)
{
    struct GraphicsV3dDouble* gpu = device;

    free(preparedJob);
    gpu->Test.Execution.LiveJobs--;
}

static const struct GraphicsJobOps g_jobOps = {
    .Start = __StartJob,
    .Poll = __PollJob,
    .Destroy = __DestroyJob
};

// The double is the core's device. Contexts, storage and mappings go on to the
// test backend, so the double only adds what a V3D backend adds.

static oserr_t
__CreateContext(
    _In_    void*    device,
    _In_    uint32_t flags,
    _Out_   void**   contextOut)
{
    struct GraphicsV3dDouble* gpu = device;

    return g_graphicsTestContexts.Create(&gpu->Test, flags, contextOut);
}

static oserr_t
__DestroyContext(
    _In_    void* device,
    _InOut_ void* context)
{
    struct GraphicsV3dDouble* gpu = device;

    return g_graphicsTestContexts.Destroy(&gpu->Test, context);
}

static const struct GraphicsContextOps g_contextOps = {
    .Create = __CreateContext,
    .Destroy = __DestroyContext
};

static oserr_t
__CreateStorage(
    _In_    void*    device,
    _In_    uint64_t size,
    _Out_   void**   storageOut)
{
    struct GraphicsV3dDouble* gpu = device;

    return g_graphicsTestStorage.Create(&gpu->Test, size, storageOut);
}

static oserr_t
__DestroyStorage(
    _In_    void* device,
    _InOut_ void* storage)
{
    struct GraphicsV3dDouble* gpu = device;

    return g_graphicsTestStorage.Destroy(&gpu->Test, storage);
}

static oserr_t
__BeginCpu(
    _In_    void*                device,
    _InOut_ void*                storage,
    _In_    uint64_t             offset,
    _In_    size_t               length,
    _In_    enum GraphicsCpuMode mode,
    _Out_   void**               addressOut)
{
    struct GraphicsV3dDouble* gpu = device;

    return g_graphicsTestStorage.BeginCpu(&gpu->Test, storage, offset, length, mode, addressOut);
}

static oserr_t
__EndCpu(
    _In_    void* device,
    _InOut_ void* storage)
{
    struct GraphicsV3dDouble* gpu = device;

    return g_graphicsTestStorage.EndCpu(&gpu->Test, storage);
}

static const struct GraphicsStorageOps g_storageOps = {
    .Create = __CreateStorage,
    .Destroy = __DestroyStorage,
    .BeginCpu = __BeginCpu,
    .EndCpu = __EndCpu
};

static oserr_t
__Bind(
    _In_    void*     device,
    _InOut_ void*     storage,
    _In_    uint64_t  length,
    _Out_   uint64_t* addressOut,
    _Out_   void**    mappingOut)
{
    struct GraphicsV3dDouble* gpu = device;
    uint64_t                  address;
    oserr_t                   status;

    status = g_graphicsTestMemory.Bind(&gpu->Test, storage, length, &address, mappingOut);
    if (status != OS_EOK) {
        return status;
    }
    *addressOut = address + gpu->AddressShift;
    return OS_EOK;
}

static oserr_t
__Unbind(
    _In_    void* device,
    _InOut_ void* storage,
    _InOut_ void* mapping)
{
    struct GraphicsV3dDouble* gpu = device;

    // The test backend finds the range by its own record, not by address.
    return g_graphicsTestMemory.Unbind(&gpu->Test, storage, mapping);
}

static const struct GraphicsMemoryOps g_memoryOps = {
    .Bind = __Bind,
    .Unbind = __Unbind
};

struct GraphicsBackend
GraphicsV3dDoubleBackend(
    _In_    struct GraphicsV3dDouble*        device,
    _In_    const struct GraphicsStorageOps* storage)
{
    struct GraphicsBackend backend = {
        .Contexts = &g_contextOps,
        .Device = device,
        .Storage = storage,
        .Jobs = &g_jobOps,
        .Memory = &g_memoryOps
    };

    return backend;
}

void
GraphicsV3dDoubleCreateService(
    _InOut_ struct GraphicsV3dDouble* device,
    _In_    uint64_t                  generation,
    _Out_   struct GraphicsService**  serviceOut)
{
    struct GraphicsDeviceInfo info = {
        .DeviceId = 1,
        .DeviceGeneration = generation,
        .Backend = GraphicsBackendV3d,
        .MaxSessions = 2,
        .MaxContextsPerSession = 2,
        .Resources = {
            .MaxBuffers = 4,
            .MaxJobs = 8,
            .MaxBufferBytes = 4096,
            .MaxSessionBytes = 8192,
            .MaxJobAccesses = 4,
            .MaxJobDependencies = 2
        }
    };
    struct GraphicsBackend backend = GraphicsV3dDoubleBackend(device, &g_storageOps);

    // The test storage callbacks read their table from the test backend.
    device->Test.Storage = &g_graphicsTestStorage;
    assert(GraphicsServiceCreate(&info, &backend, GraphicsHandleHostOps(), serviceOut) == OS_EOK);
}

void
GraphicsV3dDoubleCreate(
    _InOut_ struct GraphicsV3dDouble* device,
    _In_    uint64_t                  generation,
    _Out_   struct GraphicsService**  serviceOut,
    _Out_   struct GraphicsV3d**      extensionOut)
{
    struct GraphicsV3dHardware hardware = GraphicsV3dDoubleHardware(device);

    GraphicsV3dDoubleCreateService(device, generation, serviceOut);
    assert(GraphicsV3dCreate(&hardware, extensionOut) == OS_EOK);
}

void
GraphicsV3dDoubleDestroy(
    _In_    struct GraphicsService*         service,
    _In_    struct GraphicsV3d*             extension,
    _In_    const struct GraphicsV3dDouble* device)
{
    GraphicsTestDestroy(service, &device->Test);
    GraphicsV3dDestroy(extension);
}
