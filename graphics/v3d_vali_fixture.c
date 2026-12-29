/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "v3d_vali_fixture.h"
#include "dma_host.h"
#include "shm_host.h"
#include "../../modules/graphics/v3d/hardware/private.h"
#include "test_protocol.h"
#include "transport.h"
#include <ctt_graphics_service_client.h>
#include <ctt_graphics_test_service_client.h>
#include <ctt_graphics_v3d_service.h>
#include <drm-uapi/v3d_drm.h>
#include <v3d_vali.h>
#include <v3d_vali_convert.h>
#include <ddk/graphics/shm_storage.h>
#include <graphics/v3d_protocol.h>
#include <os/memory.h>
#include <aio.h>
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

// Progress calls a single call may wait for before the test is stopped.
// The loop waits up to 1 ms for server events between progress calls.
#define __MAX_WAIT_STEPS 20000U
// Added to GPU addresses for V3DTestAddressAbove4GiB.
#define __HIGH_ADDRESS_OFFSET (UINT64_C(1) << 32)
// Device ticks V3DTestSettle allows before it gives up.
#define __MAX_SETTLE_TICKS 4096U
// Device ticks a job of the V3D double runs, unless a test changes it.
#define __V3D_JOB_TICKS 2U
// Every feature bit of graphics_v3d.describe_gpu, for V3DTestReplyAllFeatures.
#define __V3D_ALL_FEATURES UINT64_C(0x3FF)
// Feature bit 0 of describe_gpu: command list jobs.
#define __V3D_FEATURE_COMMAND_LISTS UINT64_C(1)
// Feature bit 9 of describe_gpu: submit_cl takes session jobs.
#define __V3D_FEATURE_SESSION_JOBS UINT64_C(0x200)
// Feature bit 3 of get_device: client views need no CPU access calls.
#define __FEATURE_VIEWS_ANY_TIME UINT64_C(0x8)

struct V3DTestFixture g_v3dTest;

/**
 * Context callbacks of the fixture's core. They count live contexts in the
 * backend, as the test backend's own callbacks do. The fixture creates its
 * own core because it wraps the GPU memory callbacks below.
 */
static oserr_t
__CreateContext(
    _In_    void*    device,
    _In_    uint32_t flags,
    _Out_   void**   contextOut)
{
    struct GraphicsTestBackend* backend = device;
    uint32_t* context;

    backend->CreateCalls++;
    if (backend->FailCreate) {
        return OS_EOOM;
    }
    context = malloc(sizeof(*context));
    if (context == NULL) {
        return OS_EOOM;
    }
    *context = flags;
    backend->LiveContexts++;
    *contextOut = context;
    return OS_EOK;
}

static oserr_t
__DestroyContext(
    _In_    void* device,
    _InOut_ void* context)
{
    struct GraphicsTestBackend* backend = device;

    backend->DestroyCalls++;
    free(context);
    backend->LiveContexts--;
    return OS_EOK;
}

static const struct GraphicsContextOps g_contexts = {
    .Create = __CreateContext,
    .Destroy = __DestroyContext
};

/** The test GPU allocator, with the address changed as AddressFault says. */
static oserr_t
__Bind(
    _In_    void*     device,
    _InOut_ void*     storage,
    _In_    uint64_t  length,
    _Out_   uint64_t* addressOut,
    _Out_   void**    mappingOut)
{
    oserr_t status;

    status = g_graphicsTestMemory.Bind(device, storage, length, addressOut, mappingOut);
    if (status != OS_EOK) {
        return status;
    }
    // The allocator keeps the real range, so Unbind frees it as usual.
    if (g_v3dTest.AddressFault == V3DTestAddressAbove4GiB) {
        *addressOut += __HIGH_ADDRESS_OFFSET;
    } else if (g_v3dTest.AddressFault == V3DTestAddressZero) {
        *addressOut = 0;
    }
    return OS_EOK;
}

static oserr_t
__Unbind(
    _In_    void* device,
    _InOut_ void* storage,
    _InOut_ void* mapping)
{
    return g_graphicsTestMemory.Unbind(device, storage, mapping);
}

static const struct GraphicsMemoryOps g_memory = {
    .Bind = __Bind,
    .Unbind = __Unbind
};

/** The SHM storage table without client view callbacks, or without Import. */
static struct GraphicsStorageOps g_storageWithoutViews;
static struct GraphicsStorageOps g_storageWithoutImport;

/**
 * Limits of the next V3D core. NULL selects the usual V3D test limits.
 * V3DTestStartV3dWithLimits sets them for one start.
 */
static const struct GraphicsResourceLimits* g_v3dLimits;

static bool
__IsHardwareKind(
    _In_    enum V3DTestServiceKind kind)
{
    return kind == V3DTestServiceHardware42;
}

/** A core of the V3D backend kind with the V3D extension, on the double or the hardware library. */
static bool
__IsV3dKind(
    _In_    enum V3DTestServiceKind kind)
{
    return kind == V3DTestServiceV3d42 || kind == V3DTestServiceV3d71 || __IsHardwareKind(kind);
}

/** Job records the hardware library holds (read from its private pool). */
static uint32_t
__HardwareJobs(void)
{
    return g_v3dTest.Hardware->LiveJobs;
}

/** Hand in what the model raised, as the module's event handler does. */
static void
__DeliverInterrupts(
    _In_    uint64_t now)
{
    uint32_t coreBits;
    uint32_t hubBits;

    V3dModelCollect(&g_v3dTest.Model, &coreBits, &hubBits);
    GraphicsV3dBackendInterrupt(g_v3dTest.Hardware, coreBits, hubBits, now);
}

/**
 * Create the hardware library on the register model and run its timer until
 * bring-up is done, then a core of the V3D backend kind on it, and the V3D
 * extension.
 */
static oserr_t
__CreateHardwareService(void)
{
    struct GraphicsDeviceInfo      info = {
        .DeviceId = V3D_TEST_DEVICE_ID,
        .DeviceGeneration = 1,
        .Backend = GraphicsBackendV3d,
        .MaxSessions = 2,
        .MaxContextsPerSession = 2,
        .Resources = V3DTestV3dLimits()
    };
    struct GraphicsV3dBackendSetup setup = { 0 };
    struct GraphicsBackend         operations;
    struct GraphicsV3dHardware     hardware;
    uint32_t                       i;
    oserr_t                        status;

    g_v3dTest.Model.Gpu = V3dModelV42;
    V3dModelInit(&g_v3dTest.Model);
    g_v3dTest.Dma = GraphicsDmaHostOpen();
    setup.Variant = GraphicsV3dVariantFind("brcm,2711-v3d");
    setup.Hub = &g_v3dTest.Model.Blocks[V3dModelHub];
    setup.Core = &g_v3dTest.Model.Blocks[V3dModelCore];
    setup.Dma = g_v3dTest.Dma;
    setup.MaxSessions = info.MaxSessions;
    setup.Limits = info.Resources;
    setup.PowerCycle = V3dModelPowerCycle;
    setup.PowerContext = &g_v3dTest.Model;
    status = GraphicsV3dBackendCreate(&setup, V3DTestNow(), &g_v3dTest.Hardware);
    if (status != OS_EOK) {
        return status;
    }
    for (i = 0; i < 16 && GraphicsV3dBackendState(g_v3dTest.Hardware) != GraphicsV3dDeviceRunning; i++) {
        GraphicsV3dBackendTimer(g_v3dTest.Hardware, V3DTestNow());
    }
    assert(GraphicsV3dBackendState(g_v3dTest.Hardware) == GraphicsV3dDeviceRunning);
    operations = GraphicsV3dBackendCallbacks(g_v3dTest.Hardware);
    status = GraphicsServiceCreate(&info, &operations, GraphicsHandleHostOps(), &g_v3dTest.Service);
    if (status != OS_EOK) {
        return status;
    }
    hardware = GraphicsV3dBackendHardware(g_v3dTest.Hardware);
    return GraphicsV3dCreate(&hardware, &g_v3dTest.Extension);
}

struct GraphicsTestBackend*
V3DTestBackend(void)
{
    // The hardware kind has no test backend. Its clock is kept in Backend.
    if (__IsV3dKind(g_v3dTest.Kind) && !__IsHardwareKind(g_v3dTest.Kind)) {
        return &g_v3dTest.Gpu.Test;
    }
    return &g_v3dTest.Backend;
}

/**
 * Create a core of the V3D backend kind with the double as its device, the
 * SHM storage, and the V3D extension.
 */
static oserr_t
__CreateV3dService(
    _In_    enum V3DTestServiceKind kind)
{
    struct GraphicsDeviceInfo info = {
        .DeviceId = V3D_TEST_DEVICE_ID,
        .DeviceGeneration = 1,
        .Backend = GraphicsBackendV3d,
        .MaxSessions = 2,
        .MaxContextsPerSession = 2,
        .Resources = V3DTestV3dLimits()
    };
    struct GraphicsBackend operations;
    struct GraphicsV3dHardware hardware;
    oserr_t status;

    if (g_v3dLimits != NULL) {
        info.Resources = *g_v3dLimits;
    }
    g_v3dTest.Gpu.Gpu = kind == V3DTestServiceV3d71 ? GraphicsV3dDoubleV71 : GraphicsV3dDoubleV42;
    g_v3dTest.Gpu.JobTicks = __V3D_JOB_TICKS;
    operations = GraphicsV3dDoubleBackend(&g_v3dTest.Gpu, GraphicsShmStorageOperations());
    g_v3dTest.Gpu.Test.Storage = operations.Storage;
    status = GraphicsServiceCreate(&info, &operations, GraphicsHandleHostOps(), &g_v3dTest.Service);
    if (status != OS_EOK) {
        return status;
    }
    hardware = GraphicsV3dDoubleHardware(&g_v3dTest.Gpu);
    return GraphicsV3dCreate(&hardware, &g_v3dTest.Extension);
}

static oserr_t
__CreateService(
    _In_    enum V3DTestServiceKind kind)
{
    struct GraphicsDeviceInfo info = {
        .DeviceId = V3D_TEST_DEVICE_ID,
        .DeviceGeneration = 1,
        .Backend = GraphicsBackendTest,
        .MaxSessions = 2,
        .MaxContextsPerSession = 2,
        .Resources = {
            .MaxBuffers = V3D_TEST_MAX_BUFFERS,
            .MaxJobs = 8,
            .MaxBufferBytes = V3D_TEST_MAX_BUFFER_BYTES,
            .MaxSessionBytes = V3D_TEST_MAX_BUFFERS * V3D_TEST_MAX_BUFFER_BYTES,
            .MaxJobAccesses = 4,
            .MaxJobDependencies = 2
        }
    };
    struct GraphicsBackend operations = {
        .Contexts = &g_contexts,
        .Device = &g_v3dTest.Backend,
        .Storage = GraphicsShmStorageOperations(),
        .Jobs = &g_graphicsTestJobs,
        .Memory = &g_memory
    };

    if (__IsHardwareKind(kind)) {
        return __CreateHardwareService();
    }
    if (__IsV3dKind(kind)) {
        return __CreateV3dService(kind);
    }
    if (kind == V3DTestServiceNoMappings) {
        operations.Memory = NULL;
    } else if (kind == V3DTestServiceNoClientViews) {
        g_storageWithoutViews = *GraphicsShmStorageOperations();
        g_storageWithoutViews.ClientViews = NULL;
        operations.Storage = &g_storageWithoutViews;
    } else if (kind == V3DTestServiceNoImport) {
        g_storageWithoutImport = *GraphicsShmStorageOperations();
        g_storageWithoutImport.Import = NULL;
        operations.Storage = &g_storageWithoutImport;
    }
    g_v3dTest.Backend.Storage = operations.Storage;
    return GraphicsServiceCreate(&info, &operations, GraphicsHandleHostOps(), &g_v3dTest.Service);
}

/*
 * The test executables link with --wrap for the generated reply functions
 * below, so these run between the service and the wire. They write the
 * wrong answers that ReplyFault asks for.
 */
int
__real_ctt_graphics_open_response(
    _In_    struct gracht_message*         message,
    _In_    oserr_t                        status,
    _In_    struct ctt_graphicssessionref* session,
    _In_    struct sys_grant_token*        token);

int
__wrap_ctt_graphics_open_response(
    _In_    struct gracht_message*         message,
    _In_    oserr_t                        status,
    _In_    struct ctt_graphicssessionref* session,
    _In_    struct sys_grant_token*        token)
{
    struct sys_grant_token reply = *token;

    if (status == OS_EOK && g_v3dTest.ReplyFault == V3DTestReplyBadSessionToken) {
        reply.version++;
    }
    return __real_ctt_graphics_open_response(message, status, session, &reply);
}

int
__real_ctt_graphics_create_mapping_response(
    _In_    struct gracht_message*          message,
    _In_    oserr_t                         status,
    _In_    struct ctt_graphicsobjectref*   mapping,
    _In_    struct ctt_graphicsmappinginfo* info);

int
__wrap_ctt_graphics_create_mapping_response(
    _In_    struct gracht_message*          message,
    _In_    oserr_t                         status,
    _In_    struct ctt_graphicsobjectref*   mapping,
    _In_    struct ctt_graphicsmappinginfo* info)
{
    struct ctt_graphicsmappinginfo reply = *info;

    if (status == OS_EOK && g_v3dTest.ReplyFault == V3DTestReplyShortMapping) {
        reply.Length--;
    }
    return __real_ctt_graphics_create_mapping_response(message, status, mapping, &reply);
}

int
__real_ctt_graphics_export_buffer_view_response(
    _In_    struct gracht_message*  message,
    _In_    oserr_t                 status,
    _In_    struct sys_grant_token* token,
    _In_    uint64_t                size);

int
__wrap_ctt_graphics_export_buffer_view_response(
    _In_    struct gracht_message*  message,
    _In_    oserr_t                 status,
    _In_    struct sys_grant_token* token,
    _In_    uint64_t                size)
{
    struct sys_grant_token reply = *token;

    if (status == OS_EOK && g_v3dTest.ReplyFault == V3DTestReplyWrongViewSize) {
        size++;
    } else if (status == OS_EOK && g_v3dTest.ReplyFault == V3DTestReplyShortView) {
        // data1 carries the length of an SHM token range (GrantTokenData_t).
        reply.data1 = (uint32_t)size - 1;
    }
    return __real_ctt_graphics_export_buffer_view_response(message, status, &reply, size);
}

int
__real_ctt_graphics_import_buffer_response(
    _In_    struct gracht_message*        message,
    _In_    oserr_t                       status,
    _In_    struct ctt_graphicsobjectref* buffer,
    _In_    uint64_t                      size);

int
__wrap_ctt_graphics_import_buffer_response(
    _In_    struct gracht_message*        message,
    _In_    oserr_t                       status,
    _In_    struct ctt_graphicsobjectref* buffer,
    _In_    uint64_t                      size)
{
    if (status == OS_EOK && g_v3dTest.ReplyFault == V3DTestReplyWrongImportSize) {
        size += (uint64_t)MemoryPageSize();
    }
    return __real_ctt_graphics_import_buffer_response(message, status, buffer, size);
}

/** The status of an answer to a wait, changed as WaitError says. */
static oserr_t
__WaitStatus(
    _In_    oserr_t status)
{
    if (g_v3dTest.WaitError == OS_EOK) {
        return status;
    }
    if (g_v3dTest.WaitErrorAfter > 0) {
        g_v3dTest.WaitErrorAfter--;
        return status;
    }
    return g_v3dTest.WaitError;
}

int
__real_ctt_graphics_wait_jobs_response(
    _In_    struct gracht_message* message,
    _In_    oserr_t                status);

int
__wrap_ctt_graphics_wait_jobs_response(
    _In_    struct gracht_message* message,
    _In_    oserr_t                status)
{
    return __real_ctt_graphics_wait_jobs_response(message, __WaitStatus(status));
}

int
__real_ctt_graphics_wait_completion_response(
    _In_    struct gracht_message* message,
    _In_    oserr_t                status,
    _In_    oserr_t                result);

int
__wrap_ctt_graphics_wait_completion_response(
    _In_    struct gracht_message* message,
    _In_    oserr_t                status,
    _In_    oserr_t                result)
{
    return __real_ctt_graphics_wait_completion_response(message, __WaitStatus(status), result);
}

int
__real_ctt_graphics_get_device_response(
    _In_    struct gracht_message*         message,
    _In_    oserr_t                        status,
    _In_    struct ctt_graphicsdeviceinfo* info);

int
__wrap_ctt_graphics_get_device_response(
    _In_    struct gracht_message*         message,
    _In_    oserr_t                        status,
    _In_    struct ctt_graphicsdeviceinfo* info)
{
    struct ctt_graphicsdeviceinfo reply = *info;

    if (status == OS_EOK && g_v3dTest.ViewsBit == V3DTestViewsBitSet) {
        reply.Features |= __FEATURE_VIEWS_ANY_TIME;
    } else if (status == OS_EOK && g_v3dTest.ViewsBit == V3DTestViewsBitClear) {
        reply.Features &= ~__FEATURE_VIEWS_ANY_TIME;
    }
    return __real_ctt_graphics_get_device_response(message, status, &reply);
}

int
__real_ctt_graphics_v3d_describe_gpu_response(
    _In_    struct gracht_message*      message,
    _In_    oserr_t                     status,
    _In_    struct ctt_graphicsv3dinfo* info);

int
__wrap_ctt_graphics_v3d_describe_gpu_response(
    _In_    struct gracht_message*      message,
    _In_    oserr_t                     status,
    _In_    struct ctt_graphicsv3dinfo* info)
{
    struct ctt_graphicsv3dinfo reply = *info;

    if (status == OS_EOK && g_v3dTest.ReplyFault == V3DTestReplyNoCommandLists) {
        reply.Features &= ~__V3D_FEATURE_COMMAND_LISTS;
    } else if (status == OS_EOK && g_v3dTest.ReplyFault == V3DTestReplyAllFeatures) {
        reply.Features = __V3D_ALL_FEATURES;
    } else if (status == OS_EOK && g_v3dTest.ReplyFault == V3DTestReplyNoSessionJobs) {
        reply.Features &= ~__V3D_FEATURE_SESSION_JOBS;
    }
    return __real_ctt_graphics_v3d_describe_gpu_response(message, status, &reply);
}

/*
 * The test executables also link with --wrap for the two generated client
 * functions of submit_cl, which the layer calls. They copy what the layer
 * sends and the completion the service answers, into g_v3dTest.Submits.
 */
int
__real_ctt_graphics_v3d_submit_cl(
    _In_    gracht_client_t*                         client,
    _In_    struct gracht_message_context*           context,
    _In_    const struct ctt_graphicssessionref*     session,
    _In_    const uint32_t                           version,
    _In_    const struct ctt_graphicsobjectref*      contextRef,
    _In_    const uint64_t                           requestId,
    _In_    const struct ctt_graphicsv3dcommandlist* commands);

/** Copy count references, at most V3D_TEST_RECORDED_ENTRIES. */
static uint32_t
__RecordReferences(
    _Out_   struct ctt_graphicsobjectref*       copies,
    _In_    const struct ctt_graphicsobjectref* references,
    _In_    uint32_t                            count)
{
    uint32_t i;

    for (i = 0; i < count && i < V3D_TEST_RECORDED_ENTRIES; i++) {
        copies[i] = references[i];
    }
    return i;
}

int
__wrap_ctt_graphics_v3d_submit_cl(
    _In_    gracht_client_t*                         client,
    _In_    struct gracht_message_context*           context,
    _In_    const struct ctt_graphicssessionref*     session,
    _In_    const uint32_t                           version,
    _In_    const struct ctt_graphicsobjectref*      contextRef,
    _In_    const uint64_t                           requestId,
    _In_    const struct ctt_graphicsv3dcommandlist* commands)
{
    struct V3DTestSubmitRecord* record = &g_v3dTest.Submits;
    uint32_t i;

    record->Sent++;
    record->PreviousRequestId = record->RequestId;
    record->RequestId = requestId;
    record->Commands = *commands;
    for (i = 0; i < commands->Accesses_count && i < V3D_TEST_RECORDED_ENTRIES; i++) {
        record->Accesses[i] = commands->Accesses[i];
    }
    record->Commands.Accesses_count = i;
    record->Commands.Accesses = record->Accesses;
    record->Commands.BinningDependencies_count = __RecordReferences(record->BinningDependencies,
        commands->BinningDependencies, commands->BinningDependencies_count);
    record->Commands.BinningDependencies = record->BinningDependencies;
    record->Commands.RenderingDependencies_count = __RecordReferences(record->RenderingDependencies,
        commands->RenderingDependencies, commands->RenderingDependencies_count);
    record->Commands.RenderingDependencies = record->RenderingDependencies;
    return __real_ctt_graphics_v3d_submit_cl(client, context, session, version, contextRef, requestId, commands);
}

int
__real_ctt_graphics_v3d_submit_cl_result(
    _In_    gracht_client_t*               client,
    _In_    struct gracht_message_context* context,
    _Out_   oserr_t*                       status,
    _Out_   struct ctt_graphicsobjectref*  completion);

int
__wrap_ctt_graphics_v3d_submit_cl_result(
    _In_    gracht_client_t*               client,
    _In_    struct gracht_message_context* context,
    _Out_   oserr_t*                       status,
    _Out_   struct ctt_graphicsobjectref*  completion)
{
    int result;

    result = __real_ctt_graphics_v3d_submit_cl_result(client, context, status, completion);
    if (result == 0 && *status == OS_EOK) {
        g_v3dTest.Submits.Completion = *completion;
    }
    return result;
}

uint64_t
V3DTestNow(void)
{
    struct timespec now;

    assert(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

/**
 * What the cleanup job of the V3D module does: give the ID of each closed
 * session handle to the service. An ID of a session that closed first names
 * none, and a session with jobs stays closing.
 */
static void
__EndClosedSessions(void)
{
    uuid_t  resourceID;
    oserr_t status;

    while (GraphicsHandleHostRead(&resourceID, 1) != 0) {
        status = GraphicsProtocolSessionHandleClosed(g_v3dTest.Server, resourceID);
        assert(status == OS_EOK || status == OS_ENOENT || status == OS_EBUSY);
        if (status != OS_ENOENT) {
            g_v3dTest.SessionsEndedByHandle++;
        }
    }
}

/** Handle the server events that arrive within timeoutMs, as the service group. */
static void
__PumpServer(
    _In_    int timeoutMs)
{
    gracht_aio_event_t events[8];
    uuid_t previous;
    int count;
    int i;

    // A handle that was closed before a request was sent may end its session
    // before the service sees the request, so it does here.
    previous = GraphicsShmHostSwitchGroup(GRAPHICS_SHM_HOST_SERVICE_GROUP);
    __EndClosedSessions();
    count = epoll_wait(gracht_server_get_aio_handle(g_v3dTest.Server), events, 8, timeoutMs);
    assert(count >= 0 || errno == EINTR);
    for (i = 0; i < count; i++) {
        assert(gracht_server_handle_event(g_v3dTest.Server, events[i].data.fd, events[i].events) == 0);
    }
    __EndClosedSessions();
    GraphicsShmHostSwitchGroup(previous);
}

/** One progress call of the service at the current host time, as the service group. */
static void
__Progress(void)
{
    uuid_t previous;

    previous = GraphicsShmHostSwitchGroup(GRAPHICS_SHM_HOST_SERVICE_GROUP);
    V3DTestBackend()->Now = V3DTestNow() + g_v3dTest.ServiceAheadNs;
    if (__IsHardwareKind(g_v3dTest.Kind)) {
        // What the module does: the interrupt event, then the timer job.
        if (g_v3dTest.Mode == V3DTestDeviceRunning) {
            V3dModelTick(&g_v3dTest.Model);
        }
        __DeliverInterrupts(V3DTestBackend()->Now);
        assert(GraphicsProtocolProgress(g_v3dTest.Server, V3DTestBackend()->Now) == OS_EOK);
        __DeliverInterrupts(V3DTestBackend()->Now);
        GraphicsV3dBackendTimer(g_v3dTest.Hardware, V3DTestBackend()->Now);
    } else if (g_v3dTest.Mode == V3DTestDeviceRunning) {
        assert(GraphicsTestProtocolAdvance(1) == OS_EOK);
    } else {
        assert(GraphicsProtocolProgress(g_v3dTest.Server, V3DTestBackend()->Now) == OS_EOK);
    }
    g_v3dTest.ProgressSteps++;
    GraphicsShmHostSwitchGroup(previous);
}

/**
 * Run the server until the reply of a call is in. Without a reply after the
 * requests were handled, one progress call follows, and so on.
 * @return The final message status.
 */
static int
__Exchange(
    _In_    gracht_client_t*               client,
    _In_    struct gracht_message_context* context)
{
    uint32_t step;
    int status;

    for (step = 0; step < __MAX_WAIT_STEPS; step++) {
        __PumpServer(step == 0 ? 0 : 1);
        while (gracht_client_wait_message(client, NULL, 0) == 0) {
        }
        status = gracht_client_get_status(client, context);
        if (status != GRACHT_MESSAGE_INPROGRESS) {
            return status;
        }
        __Progress();
    }
    fprintf(stderr, "v3d vali fixture: a call waited for more than %u progress calls\n", step);
    abort();
}

/** Run the device until every job has ended, for the kinds with a test backend. */
static void
__EndJobs(void)
{
    enum V3DTestDeviceMode mode = g_v3dTest.Mode;
    uint32_t               i;

    g_v3dTest.Mode = V3DTestDeviceRunning;
    for (i = 0; i < __MAX_SETTLE_TICKS && V3DTestBackend()->Execution.LiveJobs > 0; i++) {
        __Progress();
    }
    assert(V3DTestBackend()->Execution.LiveJobs == 0);
    g_v3dTest.Mode = mode;
}

static int
__TransportPrepare(
    _In_    void*                   data,
    _InOut_ union v3d_vali_message* message)
{
    (void)data;
    (void)message;
    g_v3dTest.Calls++;
    assert(g_v3dTest.MaxCalls == 0 || g_v3dTest.Calls <= g_v3dTest.MaxCalls);
    if (g_v3dTest.EndJobsAtCall > 0 && --g_v3dTest.EndJobsAtCall == 0) {
        __EndJobs();
    }
    if (g_v3dTest.FailPrepares > 0) {
        g_v3dTest.FailPrepares--;
        errno = ECONNRESET;
        return -1;
    }
    return 0;
}

/**
 * Wait for a reply while the service does nothing. This is the wait of the
 * Vali transport (v3d_vali_link_await in v3d_vali_transport.c).
 * @return 0, or -1 with errno ETIMEDOUT once the time limit has passed.
 */
static int
__AwaitSilentService(
    _In_    gracht_client_t*               client,
    _In_    struct gracht_message_context* context,
    _In_    uint64_t                       deadline)
{
    uint64_t now = V3DTestNow();
    uint32_t timeoutMs;

    g_v3dTest.SilentMessage = *context;
    if (g_v3dTest.SilentWaitNs != 0 && deadline > now + g_v3dTest.SilentWaitNs) {
        deadline = now + g_v3dTest.SilentWaitNs;
    }
    assert(v3d_vali_timeout_until(deadline, &timeoutMs) == 0);
    return gracht_client_await_timeout(client, context, 0, timeoutMs);
}

static int
__TransportAwait(
    _In_    void*                          data,
    _In_    gracht_client_t*               client,
    _In_    struct gracht_message_context* context,
    _In_    uint64_t                       deadline)
{
    (void)data;
    g_v3dTest.ReplyDeadline = deadline;
    if (g_v3dTest.SilentCalls > 0 && g_v3dTest.SkipReplies == 0) {
        g_v3dTest.SilentCalls--;
        return __AwaitSilentService(client, context, deadline);
    }
    if (g_v3dTest.IncompleteReplies > 0) {
        // Report success without running the server. The reply is missing.
        g_v3dTest.IncompleteReplies--;
        return 0;
    }
    if (__Exchange(client, context) != GRACHT_MESSAGE_COMPLETED) {
        errno = EIO;
        return -1;
    }
    if (g_v3dTest.SkipReplies > 0) {
        g_v3dTest.SkipReplies--;
        return 0;
    }
    if (g_v3dTest.LoseReplies > 0) {
        // The service carried the call out. Drop its reply as a lost one.
        g_v3dTest.LoseReplies--;
        assert(gracht_client_abandon(client, context) == 0);
        errno = EIO;
        return -1;
    }
    return 0;
}

static void
__TransportClose(
    _In_    void* data)
{
    struct V3DTestDevice* device = data;
    uint32_t disconnects = g_v3dTest.Disconnects;
    uint32_t i;

    gracht_client_shutdown(device->Client);
    device->Client = NULL;
    device->State = V3DTestConnectionClosed;
    g_v3dTest.TransportsClosed++;

    // Run the server until it has seen the disconnect and cleaned up.
    for (i = 0; i < 1000 && g_v3dTest.Disconnects == disconnects; i++) {
        __PumpServer(10);
    }
    assert(g_v3dTest.Disconnects != disconnects);
}

static const struct v3d_vali_transport_ops g_transport = {
    .prepare = __TransportPrepare,
    .await = __TransportAwait,
    .close = __TransportClose
};

static void
__Connected(
    _In_    gracht_conn_t endpoint)
{
    g_v3dTest.Accepted = endpoint;
}

static void
__Disconnected(
    _In_    gracht_conn_t endpoint)
{
    // Not passed on to the service. The Vali link gives a server no notice
    // of a client that is gone, so only the session handle may end a session.
    (void)endpoint;
    g_v3dTest.Disconnects++;
}

void
V3DTestStart(
    _In_    const char* name)
{
    V3DTestStartService(name, V3DTestServiceFull);
}

struct GraphicsResourceLimits
V3DTestV3dLimits(void)
{
    struct GraphicsResourceLimits limits = {
        .MaxBuffers = V3D_TEST_V3D_MAX_BUFFERS,
        .MaxJobs = V3D_TEST_MAX_JOBS,
        .MaxBufferBytes = V3D_TEST_MAX_BUFFER_BYTES,
        .MaxSessionBytes = V3D_TEST_V3D_MAX_BUFFERS * V3D_TEST_MAX_BUFFER_BYTES,
        .MaxJobAccesses = V3D_TEST_MAX_JOB_ACCESSES,
        .MaxJobDependencies = V3D_TEST_MAX_JOB_DEPENDENCIES
    };

    return limits;
}

void
V3DTestStartV3d(
    _In_    const char*             name,
    _In_    enum V3DTestServiceKind kind,
    _In_    uint32_t                maxDependencies)
{
    struct GraphicsResourceLimits limits = V3DTestV3dLimits();

    limits.MaxJobDependencies = maxDependencies;
    V3DTestStartV3dWithLimits(name, kind, &limits);
}

void
V3DTestStartV3dWithLimits(
    _In_    const char*                          name,
    _In_    enum V3DTestServiceKind              kind,
    _In_    const struct GraphicsResourceLimits* limits)
{
    g_v3dLimits = limits;
    V3DTestStartService(name, kind);
    g_v3dLimits = NULL;
}

void
V3DTestStartService(
    _In_    const char*             name,
    _In_    enum V3DTestServiceKind kind)
{
    // Each start listens on a new name. A stopped server keeps its old one.
    static uint32_t starts;

    memset(&g_v3dTest, 0, sizeof(g_v3dTest));
    g_v3dTest.Kind = kind;
    GraphicsShmHostReset();
    starts++;
    snprintf(g_v3dTest.Name, sizeof(g_v3dTest.Name), "vali-v3d-%s-%ld-%u",
        name, (long)getpid(), starts);
    assert(__CreateService(kind) == OS_EOK);
    g_v3dTest.Server = GraphicsHostListen(g_v3dTest.Name, __Connected, __Disconnected, &g_v3dTest.Listener);
    assert(GraphicsProtocolAttach(g_v3dTest.Server, g_v3dTest.Service, GraphicsHostAuthenticate) == OS_EOK);
    assert(GraphicsTestProtocolAttach(g_v3dTest.Server, V3DTestBackend(), g_v3dTest.Service) == OS_EOK);
    if (__IsV3dKind(kind)) {
        assert(GraphicsV3dProtocolAttach(g_v3dTest.Server, g_v3dTest.Extension) == OS_EOK);
    }
    GraphicsShmHostSwitchGroup((uuid_t)getpid());
}

void
V3DTestStop(void)
{
    struct GraphicsTestBackend* backend = V3DTestBackend();

    GraphicsShmHostSwitchGroup(GRAPHICS_SHM_HOST_SERVICE_GROUP);
    if (__IsV3dKind(g_v3dTest.Kind)) {
        assert(GraphicsV3dProtocolDetach(g_v3dTest.Server) == OS_EOK);
    }
    GraphicsTestProtocolDetach(g_v3dTest.Server);
    assert(GraphicsProtocolDetach(g_v3dTest.Server) == OS_EOK);
    gracht_server_request_shutdown(g_v3dTest.Server);
    (void)gracht_server_handle_event(g_v3dTest.Server, g_v3dTest.Listener, 0);
    assert(GraphicsServiceDestroy(g_v3dTest.Service) == OS_EOK);
    GraphicsV3dDestroy(g_v3dTest.Extension);
    g_v3dTest.Extension = NULL;
    if (__IsHardwareKind(g_v3dTest.Kind)) {
        assert(GraphicsV3dBackendDestroy(g_v3dTest.Hardware) == OS_EOK);
        g_v3dTest.Hardware = NULL;
        GraphicsDmaHostClose(g_v3dTest.Dma);
    }

    // The layer let go of everything: attachments, views, storage, mappings.
    assert(g_graphicsShmHost.LiveTokenAttachments == 0);
    assert(g_graphicsShmHost.LiveExports == 0);
    assert(g_graphicsShmHost.LiveBuffers == 0 && g_graphicsShmHost.LiveStorage == 0);
    assert(backend->Gpu.LiveMappings == 0);
    assert(backend->LiveContexts == 0);
    assert(backend->Execution.LiveJobs == 0);
    GraphicsShmHostReset();
}

int
V3DTestOpen(
    _Out_   struct V3DTestDevice* device)
{
    struct v3d_vali_transport transport;
    uint32_t i;

    memset(device, 0, sizeof(*device));
    device->Fd = -1;
    device->Client = GraphicsHostConnect(g_v3dTest.Name);
    g_v3dTest.Accepted = 0;
    for (i = 0; i < 1000 && g_v3dTest.Accepted == 0; i++) {
        __PumpServer(10);
    }
    assert(g_v3dTest.Accepted != 0);
    device->Endpoint = g_v3dTest.Accepted;
    device->State = V3DTestConnectionOpen;

    transport.client = device->Client;
    transport.ops = &g_transport;
    transport.data = device;
    transport.state = g_v3dTest.PassedState;
    device->Fd = v3d_vali_device_open_transport(&transport);
    if (device->Fd >= 0) {
        assert(v3d_vali_device_references(device->Fd, &device->Session, &device->Context) == 0);
    }
    return device->Fd;
}

void
V3DTestOpenOrAbort(
    _Out_   struct V3DTestDevice* device)
{
    assert(V3DTestOpen(device) >= 0);
}

void
V3DTestClose(
    _InOut_ struct V3DTestDevice* device)
{
    assert(v3d_vali_device_close(device->Fd) == 0);
    assert(device->State == V3DTestConnectionClosed);
}

void
V3DTestSettle(void)
{
    uint32_t i;

    // Ticks and progress run without a client, as the module's timer does.
    if (__IsHardwareKind(g_v3dTest.Kind)) {
        g_v3dTest.Mode = V3DTestDeviceRunning;
        for (i = 0; i < __MAX_SETTLE_TICKS && __HardwareJobs() > 0; i++) {
            __Progress();
            __PumpServer(0);
        }
        g_v3dTest.Mode = V3DTestDeviceStopped;
        assert(__HardwareJobs() == 0);
        return;
    }
    for (i = 0; i < __MAX_SETTLE_TICKS && V3DTestBackend()->Execution.LiveJobs > 0; i++) {
        uuid_t previous = GraphicsShmHostSwitchGroup(GRAPHICS_SHM_HOST_SERVICE_GROUP);

        // Progress reports OS_EBUSY while a closing session drains its jobs,
        // which is what this loop waits for. LiveJobs is the check.
        V3DTestBackend()->Now = V3DTestNow();
        (void)GraphicsTestProtocolAdvance(1);
        GraphicsShmHostSwitchGroup(previous);
        __PumpServer(0);
    }
    assert(V3DTestBackend()->Execution.LiveJobs == 0);
}

void
V3DTestServe(void)
{
    __PumpServer(10);
}

void
V3DTestResetCounts(void)
{
    g_v3dTest.Calls = 0;
    g_v3dTest.ProgressSteps = 0;
}

/** Run a test call of the fixture itself through the server. */
static void
__TestExchange(
    _InOut_ struct V3DTestDevice*          device,
    _In_    struct gracht_message_context* context)
{
    assert(__Exchange(device->Client, context) == GRACHT_MESSAGE_COMPLETED);
}

struct ctt_graphicsobjectref
V3DTestFill(
    _InOut_ struct V3DTestDevice* device,
    _In_    uint32_t              handle,
    _In_    uint32_t              size,
    _In_    uint8_t               value,
    _In_    uint32_t              delay)
{
    struct gracht_message_context call = { 0 };
    struct ctt_graphicsobjectref none = { 0 };
    struct ctt_graphicsobjectref buffer;
    struct ctt_graphicsobjectref mapping;
    struct ctt_graphicsobjectref completion;
    oserr_t status;

    assert(v3d_vali_buffer_references(device->Fd, handle, &buffer, &mapping) == 0);
    device->LastJobId++;
    assert(ctt_graphics_test_fill(device->Client, &call, &device->Session, device->LastJobId,
        &device->Context, &buffer, 0, size, value, delay, &none) == 0);
    __TestExchange(device, &call);
    assert(ctt_graphics_test_fill_result(device->Client, &call, &status, &completion) == 0);
    assert(status == OS_EOK);
    return completion;
}

oserr_t
V3DTestRead(
    _InOut_ struct V3DTestDevice* device,
    _In_    uint32_t              handle,
    _In_    uint32_t              length,
    _Out_   uint8_t*              bytesOut)
{
    struct gracht_message_context call = { 0 };
    struct ctt_graphicsobjectref buffer;
    struct ctt_graphicsobjectref mapping;
    uint32_t count = length;
    oserr_t status;

    assert(v3d_vali_buffer_references(device->Fd, handle, &buffer, &mapping) == 0);
    assert(ctt_graphics_test_read(device->Client, &call, &device->Session, &buffer, 0, length) == 0);
    __TestExchange(device, &call);
    assert(ctt_graphics_test_read_result(device->Client, &call, &status, bytesOut, &count) == 0);
    assert(status != OS_EOK || count == length);
    return status;
}

oserr_t
V3DTestPoll(
    _InOut_ struct V3DTestDevice*               device,
    _In_    const struct ctt_graphicsobjectref* completion)
{
    struct gracht_message_context call = { 0 };
    oserr_t status;
    oserr_t result;

    assert(ctt_graphics_poll_completion(device->Client, &call, &device->Session, completion) == 0);
    __TestExchange(device, &call);
    assert(ctt_graphics_poll_completion_result(device->Client, &call, &status, &result) == 0);
    return status;
}

void
V3DTestReleaseCompletion(
    _InOut_ struct V3DTestDevice*               device,
    _In_    const struct ctt_graphicsobjectref* completion)
{
    struct gracht_message_context call = { 0 };
    oserr_t status;

    assert(ctt_graphics_release_completion(device->Client, &call, &device->Session, completion) == 0);
    __TestExchange(device, &call);
    assert(ctt_graphics_release_completion_result(device->Client, &call, &status) == 0);
    assert(status == OS_EOK);
}

void
V3DTestReleaseBehindLayer(
    _InOut_ struct V3DTestDevice* device,
    _In_    uint32_t              handle)
{
    struct gracht_message_context call = { 0 };
    struct ctt_graphicsobjectref buffer;
    struct ctt_graphicsobjectref mapping;
    oserr_t status;

    assert(v3d_vali_buffer_references(device->Fd, handle, &buffer, &mapping) == 0);
    assert(ctt_graphics_release_mapping(device->Client, &call, &device->Session, &mapping) == 0);
    __TestExchange(device, &call);
    assert(ctt_graphics_release_mapping_result(device->Client, &call, &status) == 0);
    assert(status == OS_EOK);
    assert(ctt_graphics_release_buffer(device->Client, &call, &device->Session, &buffer) == 0);
    __TestExchange(device, &call);
    assert(ctt_graphics_release_buffer_result(device->Client, &call, &status) == 0);
    assert(status == OS_EOK);
}

uint64_t
V3DTestQueryAddress(
    _InOut_ struct V3DTestDevice* device,
    _In_    uint32_t              handle)
{
    struct gracht_message_context call = { 0 };
    struct ctt_graphicsobjectref buffer;
    struct ctt_graphicsobjectref mapping;
    struct ctt_graphicsmappinginfo info;
    oserr_t status;

    assert(v3d_vali_buffer_references(device->Fd, handle, &buffer, &mapping) == 0);
    assert(ctt_graphics_query_mapping(device->Client, &call, &device->Session, &mapping) == 0);
    __TestExchange(device, &call);
    assert(ctt_graphics_query_mapping_result(device->Client, &call, &status, &info) == 0);
    assert(status == OS_EOK);
    return info.Address;
}

uint32_t
V3DTestCreateBuffer(
    _In_    int       fd,
    _In_    uint32_t  size,
    _Out_   uint32_t* offsetOut)
{
    struct drm_v3d_create_bo create = { .size = size };

    assert(v3d_vali_ioctl(fd, DRM_IOCTL_V3D_CREATE_BO, &create) == 0);
    assert(create.handle != 0 && create.offset != 0);
    if (offsetOut != NULL) {
        *offsetOut = create.offset;
    }
    return create.handle;
}

void
V3DTestCloseBuffer(
    _In_    int      fd,
    _In_    uint32_t handle)
{
    struct drm_gem_close close = { .handle = handle };

    assert(v3d_vali_ioctl(fd, DRM_IOCTL_GEM_CLOSE, &close) == 0);
}

uint8_t*
V3DTestMap(
    _In_    int      fd,
    _In_    uint32_t handle,
    _In_    uint32_t size)
{
    struct drm_v3d_mmap_bo map = { .handle = handle };
    uint8_t* bytes;

    assert(v3d_vali_ioctl(fd, DRM_IOCTL_V3D_MMAP_BO, &map) == 0);
    bytes = v3d_vali_mmap(fd, map.offset, size);
    assert(bytes != NULL);
    return bytes;
}

uint32_t
V3DTestJobSyncobj(
    _InOut_ struct V3DTestDevice*         device,
    _In_    uint32_t                      buffer,
    _In_    uint32_t                      size,
    _In_    uint32_t                      delay,
    _Out_   struct ctt_graphicsobjectref* completionOut)
{
    struct ctt_graphicsobjectref completion;
    uint32_t syncobj;

    completion = V3DTestFill(device, buffer, size, 0x11, delay);
    assert(v3d_vali_syncobj_create(device->Fd, 0, &syncobj) == 0);
    assert(v3d_vali_syncobj_set_completion(device->Fd, syncobj, &completion) == 0);
    if (completionOut != NULL) {
        *completionOut = completion;
    }
    return syncobj;
}

void
V3DTestCreateScene(
    _In_    int                  fd,
    _Out_   struct V3DTestScene* sceneOut)
{
    sceneOut->Lists = V3DTestCreateBuffer(fd, V3D_TEST_SCENE_LIST_BYTES, &sceneOut->Addresses[0]);
    sceneOut->TileAllocation = V3DTestCreateBuffer(fd, V3D_TEST_SCENE_TILE_BYTES, &sceneOut->Addresses[1]);
    sceneOut->TileState = V3DTestCreateBuffer(fd, V3D_TEST_SCENE_STATE_BYTES, &sceneOut->Addresses[2]);
    sceneOut->Target = V3DTestCreateBuffer(fd, V3D_TEST_SCENE_TARGET_BYTES, &sceneOut->Addresses[3]);
    sceneOut->Handles[0] = sceneOut->Lists;
    sceneOut->Handles[1] = sceneOut->TileAllocation;
    sceneOut->Handles[2] = sceneOut->TileState;
    sceneOut->Handles[3] = sceneOut->Target;
}

void
V3DTestCloseScene(
    _In_    int                        fd,
    _In_    const struct V3DTestScene* scene)
{
    uint32_t i;

    for (i = 0; i < 4; i++) {
        V3DTestCloseBuffer(fd, scene->Handles[i]);
    }
}

void
V3DTestSceneJob(
    _In_    const struct V3DTestScene* scene,
    _Out_   struct drm_v3d_submit_cl*  submitOut)
{
    uint32_t lists = scene->Addresses[0];

    memset(submitOut, 0, sizeof(*submitOut));
    submitOut->bcl_start = lists;
    submitOut->bcl_end = lists + V3D_TEST_SCENE_BINNING_LENGTH;
    submitOut->rcl_start = lists + V3D_TEST_SCENE_RENDERING;
    submitOut->rcl_end = lists + V3D_TEST_SCENE_RENDERING + V3D_TEST_SCENE_RENDER_LENGTH;
    submitOut->qma = scene->Addresses[1];
    submitOut->qms = V3D_TEST_SCENE_TILE_BYTES;
    submitOut->qts = scene->Addresses[2];
    submitOut->bo_handles = (uintptr_t)scene->Handles;
    submitOut->bo_handle_count = 4;
}
