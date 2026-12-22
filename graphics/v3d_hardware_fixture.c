/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "v3d_hardware_fixture.h"
#include "shm_host.h"
#include "../../modules/graphics/v3d/hardware/private.h"
#include <assert.h>
#include <string.h>

// Timer steps bring-up may take before the fixture gives up.
#define __BRING_UP_STEPS 64U

void
V3dHwPrepare(
    _Out_   struct V3dHwFixture* fixture,
    _In_    enum V3dModelGpu     gpu)
{
    memset(fixture, 0, sizeof(*fixture));
    GraphicsShmHostReset();
    fixture->Model.Gpu = gpu;
    V3dModelInit(&fixture->Model);
    fixture->Dma = GraphicsDmaHostOpen();
    fixture->Now = V3D_HW_START_NS;
    fixture->Setup.Variant = GraphicsV3dVariantFind(gpu == V3dModelV71 ? "brcm,2712-v3d" : "brcm,2711-v3d");
    assert(fixture->Setup.Variant != NULL);
    fixture->Setup.Hub = &fixture->Model.Blocks[V3dModelHub];
    fixture->Setup.Core = &fixture->Model.Blocks[V3dModelCore];
    fixture->Setup.Sms = gpu == V3dModelV71 ? &fixture->Model.Blocks[V3dModelSms] : NULL;
    fixture->Setup.Dma = fixture->Dma;
    fixture->Setup.MaxSessions = 2;
    fixture->Setup.Limits = (struct GraphicsResourceLimits) {
        .MaxBuffers = V3D_HW_MAX_BUFFERS,
        .MaxJobs = V3D_HW_MAX_JOBS,
        .MaxBufferBytes = V3D_HW_MAX_BUFFER_BYTES,
        .MaxSessionBytes = V3D_HW_MAX_BUFFERS * V3D_HW_MAX_BUFFER_BYTES,
        .MaxJobAccesses = V3D_HW_MAX_ACCESSES,
        .MaxJobDependencies = 2
    };
    fixture->Setup.PowerCycle = V3dModelPowerCycle;
    fixture->Setup.PowerContext = &fixture->Model;
}

void
V3dHwCreateBackend(
    _InOut_ struct V3dHwFixture* fixture)
{
    uint32_t i;

    assert(GraphicsV3dBackendCreate(&fixture->Setup, fixture->Now, &fixture->Backend) == OS_EOK);
    for (i = 0; i < __BRING_UP_STEPS && GraphicsV3dBackendState(fixture->Backend) == GraphicsV3dDeviceResetting; i++) {
        fixture->Now += V3D_HW_STEP_NS;
        GraphicsV3dBackendTimer(fixture->Backend, fixture->Now);
    }
    assert(GraphicsV3dBackendState(fixture->Backend) == GraphicsV3dDeviceRunning);
}

void
V3dHwStart(
    _Out_   struct V3dHwFixture* fixture,
    _In_    enum V3dModelGpu     gpu)
{
    V3dHwPrepare(fixture, gpu);
    V3dHwStartPrepared(fixture);
}

void
V3dHwStartPrepared(
    _InOut_ struct V3dHwFixture* fixture)
{
    struct GraphicsDeviceInfo  info = {
        .DeviceId = 1,
        .DeviceGeneration = 1,
        .Backend = GraphicsBackendV3d,
        .MaxSessions = 2
    };
    struct GraphicsBackend     callbacks;
    struct GraphicsV3dHardware hardware;

    V3dHwCreateBackend(fixture);
    info.MaxContextsPerSession = 2;
    info.Resources = fixture->Setup.Limits;
    callbacks = GraphicsV3dBackendCallbacks(fixture->Backend);
    assert(GraphicsServiceCreate(&info, &callbacks, GraphicsHandleHostOps(), &fixture->Service) == OS_EOK);
    hardware = GraphicsV3dBackendHardware(fixture->Backend);
    assert(GraphicsV3dCreate(&hardware, &fixture->Extension) == OS_EOK);
    GraphicsTestOpenClient(fixture->Service, 1, &fixture->Clients[0]);
    GraphicsTestOpenClient(fixture->Service, 2, &fixture->Clients[1]);
}

void
V3dHwStop(
    _InOut_ struct V3dHwFixture* fixture)
{
    uint32_t i;
    oserr_t  status;

    if (fixture->Service != NULL) {
        // Destroy answers OS_EBUSY while an Unbind waits for its flush. The
        // module then goes on with progress and tries again.
        for (i = 0; (status = GraphicsServiceDestroy(fixture->Service)) == OS_EBUSY; i++) {
            assert(i < __BRING_UP_STEPS);
            fixture->Now += V3D_HW_STEP_NS;
            (void)GraphicsServiceProgress(fixture->Service, fixture->Now);
            GraphicsV3dBackendTimer(fixture->Backend, fixture->Now);
        }
        assert(status == OS_EOK);
        GraphicsV3dDestroy(fixture->Extension);
    }
    if (fixture->Backend != NULL) {
        assert(GraphicsV3dBackendDestroy(fixture->Backend) == OS_EOK);
    }
    GraphicsDmaHostClose(fixture->Dma);
    assert(g_graphicsShmHost.LiveBuffers == 0 && g_graphicsShmHost.LiveStorage == 0);
    GraphicsShmHostReset();
}

void
V3dHwDeliver(
    _InOut_ struct V3dHwFixture* fixture)
{
    uint32_t coreBits;
    uint32_t hubBits;

    V3dModelCollect(&fixture->Model, &coreBits, &hubBits);
    GraphicsV3dBackendInterrupt(fixture->Backend, coreBits, hubBits, fixture->Now);
}

oserr_t
V3dHwStep(
    _InOut_ struct V3dHwFixture* fixture)
{
    oserr_t status = OS_EOK;

    V3dModelTick(&fixture->Model);
    V3dHwDeliver(fixture);
    fixture->Now += V3D_HW_STEP_NS;
    if (fixture->Service != NULL) {
        status = GraphicsServiceProgress(fixture->Service, fixture->Now);
    }
    // The module hands in what was collected before each timer call.
    V3dHwDeliver(fixture);
    GraphicsV3dBackendTimer(fixture->Backend, fixture->Now);
    return status;
}

void
V3dHwSteps(
    _InOut_ struct V3dHwFixture* fixture,
    _In_    uint32_t             steps)
{
    uint32_t i;

    for (i = 0; i < steps; i++) {
        assert(V3dHwStep(fixture) == OS_EOK);
    }
}

oserr_t
V3dHwSubmit(
    _InOut_ struct V3dHwFixture*             fixture,
    _In_    uint32_t                         client,
    _In_    const struct GraphicsV3dTestJob* job,
    _Out_   struct GraphicsObjectRef*        completionOut)
{
    return GraphicsV3dTestSubmit(fixture->Service, fixture->Extension, &fixture->Clients[client], job,
        completionOut);
}

uint32_t
V3dHwAddress(
    _In_    struct V3dHwFixture*            fixture,
    _In_    uint32_t                        client,
    _In_    const struct GraphicsObjectRef* mapping)
{
    return (uint32_t)GraphicsV3dTestMappingAddress(fixture->Service, &fixture->Clients[client], mapping);
}

oserr_t
V3dHwWait(
    _InOut_ struct V3dHwFixture*            fixture,
    _In_    uint32_t                        client,
    _In_    const struct GraphicsObjectRef* completion,
    _In_    uint32_t                        limit)
{
    const struct GraphicsTestClient* owner = &fixture->Clients[client];
    oserr_t                          result;
    uint32_t                         i;

    for (i = 0; i < limit; i++) {
        if (GraphicsCompletionPoll(fixture->Service, &owner->Caller, &owner->Session, completion,
                &result) == OS_EOK) {
            return result;
        }
        assert(V3dHwStep(fixture) == OS_EOK);
    }
    assert(GraphicsCompletionPoll(fixture->Service, &owner->Caller, &owner->Session, completion,
        &result) == OS_EOK);
    return result;
}

uint32_t
V3dHwLiveJobs(
    _In_    const struct V3dHwFixture* fixture)
{
    return fixture->Backend->LiveJobs;
}

uint32_t
V3dHwQueued(
    _In_    const struct V3dHwFixture* fixture)
{
    const struct GraphicsV3dJob* job;
    uint32_t                     count = 0;

    for (job = fixture->Backend->QueueHead; job != NULL; job = job->Next) {
        count++;
    }
    return count;
}

uint32_t
V3dHwBinningWrites(
    _In_    const struct GraphicsV3dHardwareJob* job,
    _Out_   struct V3dModelWrite*                expected)
{
    uint32_t count = 0;

    expected[count++] = (struct V3dModelWrite) { V3dModelCore, MODEL_PTB_OVERFLOW_SIZE, 0 };
    expected[count++] = (struct V3dModelWrite) { V3dModelCore, MODEL_CORE_L2T_CONTROL, MODEL_L2T_FLUSH };
    expected[count++] = (struct V3dModelWrite) {
        V3dModelCore, MODEL_CORE_SLICE_CACHE_CONTROL, MODEL_SLICE_CACHE_FLUSH_ALL
    };
    expected[count++] = (struct V3dModelWrite) {
        V3dModelCore, MODEL_CLE_BINNING_TILE_MEMORY, job->TileAllocation.Address
    };
    expected[count++] = (struct V3dModelWrite) {
        V3dModelCore, MODEL_CLE_BINNING_TILE_MEMORY_SIZE, job->TileAllocation.Length
    };
    expected[count++] = (struct V3dModelWrite) {
        V3dModelCore, MODEL_CLE_BINNING_TILE_STATE, job->TileState.Address | MODEL_CLE_TILE_STATE_ENABLE
    };
    expected[count++] = (struct V3dModelWrite) { V3dModelCore, MODEL_CLE_BINNING_START, job->Binning.Start };
    expected[count++] = (struct V3dModelWrite) { V3dModelCore, MODEL_CLE_BINNING_END, job->Binning.End };
    return count;
}

uint32_t
V3dHwRenderWrites(
    _In_    const struct GraphicsV3dHardwareJob* job,
    _Out_   struct V3dModelWrite*                expected)
{
    uint32_t count = 0;

    expected[count++] = (struct V3dModelWrite) { V3dModelCore, MODEL_CORE_L2T_CONTROL, MODEL_L2T_FLUSH };
    expected[count++] = (struct V3dModelWrite) {
        V3dModelCore, MODEL_CORE_SLICE_CACHE_CONTROL, MODEL_SLICE_CACHE_FLUSH_ALL
    };
    expected[count++] = (struct V3dModelWrite) { V3dModelCore, MODEL_CLE_RENDER_START, job->Rendering.Start };
    expected[count++] = (struct V3dModelWrite) { V3dModelCore, MODEL_CLE_RENDER_END, job->Rendering.End };
    return count;
}

uint32_t
V3dHwProgramWrites(
    _In_    const struct V3dHwFixture* fixture,
    _Out_   struct V3dModelWrite*      expected)
{
    const struct GraphicsV3dBackend* backend = fixture->Backend;
    uint32_t                         count = 0;

    expected[count++] = (struct V3dModelWrite) { V3dModelCore, MODEL_CORE_L2T_FLUSH_START, 0 };
    expected[count++] = (struct V3dModelWrite) { V3dModelCore, MODEL_CORE_L2T_FLUSH_END, 0xFFFFFFFFU };
    expected[count++] = (struct V3dModelWrite) {
        V3dModelHub, MODEL_MMU_TABLE_BASE, (uint32_t)(backend->PageTableAddress >> 12)
    };
    expected[count++] = (struct V3dModelWrite) { V3dModelHub, MODEL_MMU_CONTROL, MODEL_MMU_CONTROL_SETUP };
    expected[count++] = (struct V3dModelWrite) {
        V3dModelHub, MODEL_MMU_ILLEGAL_ADDRESS, (uint32_t)(backend->ScratchAddress >> 12) | (1U << 31)
    };
    expected[count++] = (struct V3dModelWrite) { V3dModelHub, MODEL_MMU_CACHE_CONTROL, MODEL_MMU_CACHE_ENABLE };
    expected[count++] = (struct V3dModelWrite) { V3dModelCore, MODEL_INT_CLEAR, MODEL_CORE_INTERRUPTS };
    expected[count++] = (struct V3dModelWrite) { V3dModelCore, MODEL_INT_MASK_SET, ~MODEL_CORE_INTERRUPTS };
    expected[count++] = (struct V3dModelWrite) { V3dModelCore, MODEL_INT_MASK_CLEAR, MODEL_CORE_INTERRUPTS };
    expected[count++] = (struct V3dModelWrite) { V3dModelHub, MODEL_INT_CLEAR, MODEL_HUB_INTERRUPTS };
    expected[count++] = (struct V3dModelWrite) { V3dModelHub, MODEL_INT_MASK_SET, ~MODEL_HUB_INTERRUPTS };
    expected[count++] = (struct V3dModelWrite) { V3dModelHub, MODEL_INT_MASK_CLEAR, MODEL_HUB_INTERRUPTS };
    return count;
}

uint32_t
V3dHwFlushWrites(
    _Out_   struct V3dModelWrite* expected)
{
    expected[0] = (struct V3dModelWrite) {
        V3dModelHub, MODEL_MMU_CACHE_CONTROL, MODEL_MMU_CACHE_FLUSH | MODEL_MMU_CACHE_ENABLE
    };
    expected[1] = (struct V3dModelWrite) {
        V3dModelHub, MODEL_MMU_CONTROL, MODEL_MMU_CONTROL_SETUP | MODEL_MMU_CONTROL_TLB_CLEAR
    };
    return 2;
}
