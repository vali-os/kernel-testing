/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Bring-up and teardown of the V3D hardware library on the register model:
 * the register writes of bring-up on V3D 4.2 and 7.1, in order; the version
 * check that refuses another GPU before core0 is touched; the setup checks;
 * the memory bring-up makes and gives back on every failure; the identity
 * and the address limit; and teardown.
 */
#include "v3d_hardware_fixture.h"
#include "shm_host.h"
#include "../../modules/graphics/v3d/hardware/private.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

/** Check the page table entries of the overflow chunks and where they lead. */
static void
__ExpectOverflowMapped(
    _In_    const struct V3dHwFixture* fixture)
{
    const struct GraphicsV3dBackend* backend = fixture->Backend;
    uint32_t                         base = backend->Overflow.FirstGranule * 0x20000U;
    uint32_t                         page;

    // Granule 0 is never handed out.
    assert(backend->Overflow.FirstGranule != 0);
    for (page = 0; page < GRAPHICS_V3D_OVERFLOW_CHUNKS * GRAPHICS_V3D_OVERFLOW_CHUNK_BYTES / 4096U; page++) {
        uint32_t entry = V3dModelEntry(&fixture->Model, base + page * 4096U);
        uint64_t bus = GraphicsDmaHostDeviceAddress(backend->Overflow.Shm.ID, (size_t)page * 4096U);

        assert(bus != 0);
        assert(entry == ((uint32_t)(bus >> 12) | MODEL_PTE_VALID | MODEL_PTE_WRITEABLE));
    }
    // The entries around the chunks are empty.
    assert(V3dModelEntry(&fixture->Model, base - 4096U) == 0);
    assert(V3dModelEntry(&fixture->Model, base + GRAPHICS_V3D_OVERFLOW_CHUNKS * GRAPHICS_V3D_OVERFLOW_CHUNK_BYTES) == 0);
    // One device use is kept for the overflow memory.
    assert(g_graphicsDmaHost.ActiveUses == 1);
}

/**
 * V3D 4.2: the module has powered the GPU, so bring-up programs the fixed
 * registers, the MMU and the interrupt masks, and flushes the MMU, all
 * inside the creation call because the flush is quick.
 */
static void
__BringUp42(void)
{
    struct V3dHwFixture        fixture;
    struct V3dModelWrite       expected[16];
    struct GraphicsV3dHardware hardware;
    struct GraphicsV3dIdentity identity;
    uint32_t                   count;

    V3dHwPrepare(&fixture, V3dModelV42);
    assert(GraphicsV3dBackendCheckVersion(fixture.Setup.Variant, fixture.Setup.Hub) == OS_EOK);
    assert(GraphicsV3dBackendAddressLimit(fixture.Setup.Hub) == (UINT64_C(1) << 35) - 1);
    assert(GraphicsV3dBackendCreate(&fixture.Setup, fixture.Now, &fixture.Backend) == OS_EOK);
    assert(GraphicsV3dBackendState(fixture.Backend) == GraphicsV3dDeviceRunning);

    count = V3dHwProgramWrites(&fixture, expected);
    count += V3dHwFlushWrites(&expected[count]);
    V3dModelExpectWrites(&fixture.Model, 0, expected, count);
    assert(fixture.Model.CacheFlushes == 1 && fixture.Model.TlbClears == 1);
    assert(fixture.Model.CoreMask == ~MODEL_CORE_INTERRUPTS && fixture.Model.HubMask == ~MODEL_HUB_INTERRUPTS);
    assert(fixture.Model.Accesses[V3dModelSms] == 0);
    __ExpectOverflowMapped(&fixture);

    // The identity was read once, and the callback reads no register. The
    // backend offers both job forms on its device storage
    // (graphics-v3d-hardware-session checks that further).
    hardware = GraphicsV3dBackendHardware(fixture.Backend);
    assert(hardware.Forms == GraphicsV3dListAndSessionJobs && hardware.Device == fixture.Backend);
    count = fixture.Model.Reads[V3dModelHub] + fixture.Model.Reads[V3dModelCore];
    assert(hardware.Ops->ReadIdentity(hardware.Device, &identity) == OS_EOK);
    assert(fixture.Model.Reads[V3dModelHub] + fixture.Model.Reads[V3dModelCore] == count);
    assert(identity.HubIdent1 == 0x000e1124 && identity.Core0Ident0 == 0x04443356);
    assert(identity.UifConfig == 0x45 && identity.HubIdent3 == 0xe00 && identity.Core0Ident2 == 0x40078121);

    // Teardown masks every interrupt and clears what is pending.
    count = fixture.Model.WriteCount;
    assert(GraphicsV3dBackendDestroy(fixture.Backend) == OS_EOK);
    fixture.Backend = NULL;
    expected[0] = (struct V3dModelWrite) { V3dModelCore, MODEL_INT_MASK_SET, 0xFFFFFFFFU };
    expected[1] = (struct V3dModelWrite) { V3dModelCore, MODEL_INT_CLEAR, 0xFFFFFFFFU };
    expected[2] = (struct V3dModelWrite) { V3dModelHub, MODEL_INT_MASK_SET, 0xFFFFFFFFU };
    expected[3] = (struct V3dModelWrite) { V3dModelHub, MODEL_INT_CLEAR, 0xFFFFFFFFU };
    V3dModelExpectWrites(&fixture.Model, count, expected, 4);
    assert(g_graphicsDmaHost.LiveBuffers == 0 && g_graphicsDmaHost.LiveMappings == 0);
    V3dHwStop(&fixture);
}

/**
 * V3D 7.1: bring-up first clears the sms power off state and waits for idle
 * on later timer calls. Core0 and the MMU are written only after that.
 */
static void
__BringUp71(void)
{
    struct V3dHwFixture        fixture;
    struct V3dModelWrite       expected[16];
    struct GraphicsV3dHardware hardware;
    struct GraphicsV3dIdentity identity;
    uint32_t                   count;
    uint32_t                   steps = 0;

    V3dHwPrepare(&fixture, V3dModelV71);
    fixture.Model.SmsBusyReads = 3;
    assert(GraphicsV3dBackendAddressLimit(fixture.Setup.Hub) == (UINT64_C(1) << 36) - 1);
    assert(GraphicsV3dBackendCreate(&fixture.Setup, fixture.Now, &fixture.Backend) == OS_EOK);
    expected[0] = (struct V3dModelWrite) { V3dModelSms, MODEL_SMS_POWER_CONTROL, MODEL_SMS_CLEAR_POWER_OFF };
    V3dModelExpectWrites(&fixture.Model, 0, expected, 1);
    hardware = GraphicsV3dBackendHardware(fixture.Backend);
    while (GraphicsV3dBackendState(fixture.Backend) == GraphicsV3dDeviceResetting) {
        // Nothing else is written, and core0 is not even read, while the sms
        // block is not idle. The identity is not known yet.
        assert(fixture.Model.WriteCount == 1);
        assert(fixture.Model.Accesses[V3dModelCore] == 0);
        assert(hardware.Ops->ReadIdentity(hardware.Device, &identity) == OS_EBUSY);
        fixture.Now += V3D_HW_STEP_NS;
        GraphicsV3dBackendTimer(fixture.Backend, fixture.Now);
        steps++;
        assert(steps < 8);
    }
    assert(GraphicsV3dBackendState(fixture.Backend) == GraphicsV3dDeviceRunning);
    assert(steps == 2);
    count = 1 + V3dHwProgramWrites(&fixture, &expected[1]);
    count += V3dHwFlushWrites(&expected[count]);
    V3dModelExpectWrites(&fixture.Model, 0, expected, count);
    // The fault address shift comes from the GPU width of 33 bits.
    assert(fixture.Backend->FaultShift == 1);
    assert(hardware.Ops->ReadIdentity(hardware.Device, &identity) == OS_EOK);
    assert(identity.HubIdent1 == 0x00081117 && identity.Core0Ident1 == 0x81001441);
    __ExpectOverflowMapped(&fixture);
    V3dHwStop(&fixture);
}

/**
 * Another GPU than the variant expects: the version check refuses it after
 * one read of the hub, and creation does too, without touching core0 or the
 * sms block and without allocating anything.
 */
static void
__WrongVersion(void)
{
    struct V3dHwFixture        fixture;
    struct GraphicsV3dBackend* backend = NULL;

    V3dHwPrepare(&fixture, V3dModelV71);
    fixture.Setup.Variant = GraphicsV3dVariantFind("brcm,2711-v3d");
    fixture.Setup.Sms = NULL;
    assert(GraphicsV3dBackendCheckVersion(fixture.Setup.Variant, fixture.Setup.Hub) == OS_ENOTSUPPORTED);
    assert(fixture.Model.Reads[V3dModelHub] == 1);
    assert(GraphicsV3dBackendCreate(&fixture.Setup, fixture.Now, &backend) == OS_ENOTSUPPORTED);
    assert(backend == NULL);
    assert(fixture.Model.Accesses[V3dModelCore] == 0 && fixture.Model.Accesses[V3dModelSms] == 0);
    assert(fixture.Model.Reads[V3dModelHub] == 2 && fixture.Model.WriteCount == 0);
    assert(g_graphicsDmaHost.LiveBuffers == 0 && g_graphicsShmHost.CreateCalls == 0);
    V3dHwStop(&fixture);

    // The other way round.
    V3dHwPrepare(&fixture, V3dModelV42);
    fixture.Setup.Variant = GraphicsV3dVariantFind("brcm,2712-v3d");
    fixture.Setup.Sms = &fixture.Model.Blocks[V3dModelSms];
    assert(GraphicsV3dBackendCreate(&fixture.Setup, fixture.Now, &backend) == OS_ENOTSUPPORTED);
    assert(fixture.Model.Accesses[V3dModelCore] == 0 && fixture.Model.Accesses[V3dModelSms] == 0);
    V3dHwStop(&fixture);

    assert(GraphicsV3dVariantFind("brcm,2835-v3d") == NULL);
    assert(GraphicsV3dVariantFind(NULL) == NULL);
    assert(GraphicsV3dVariantFind("brcm,2711-v3d")->Sms == GraphicsV3dSmsNone);
    assert(GraphicsV3dVariantFind("brcm,2711-v3d")->InterruptLines == 1);
    assert(GraphicsV3dVariantFind("brcm,2712-v3d")->Sms == GraphicsV3dSmsPresent);
    assert(GraphicsV3dVariantFind("brcm,2712-v3d")->InterruptLines == 2);
}

/** Incomplete setups are refused before any register is read. */
static void
__SetupChecks(void)
{
    struct V3dHwFixture            fixture;
    struct GraphicsV3dBackendSetup setup;
    struct GraphicsV3dBackend*     backend = NULL;

    V3dHwPrepare(&fixture, V3dModelV71);
    setup = fixture.Setup;
    setup.Sms = NULL;
    assert(GraphicsV3dBackendCreate(&setup, fixture.Now, &backend) == OS_EINVALPARAMS);
    setup = fixture.Setup;
    setup.PowerCycle = NULL;
    assert(GraphicsV3dBackendCreate(&setup, fixture.Now, &backend) == OS_EINVALPARAMS);
    setup = fixture.Setup;
    setup.Dma = NULL;
    assert(GraphicsV3dBackendCreate(&setup, fixture.Now, &backend) == OS_EINVALPARAMS);
    setup = fixture.Setup;
    setup.MaxSessions = GRAPHICS_V3D_BACKEND_MAX_SESSIONS + 1;
    assert(GraphicsV3dBackendCreate(&setup, fixture.Now, &backend) == OS_EINVALPARAMS);
    setup = fixture.Setup;
    setup.Limits.MaxJobs = GRAPHICS_V3D_BACKEND_MAX_JOBS + 1;
    assert(GraphicsV3dBackendCreate(&setup, fixture.Now, &backend) == OS_EINVALPARAMS);
    setup = fixture.Setup;
    setup.Limits.MaxJobAccesses = GRAPHICS_MAX_JOB_ACCESSES + 1;
    assert(GraphicsV3dBackendCreate(&setup, fixture.Now, &backend) == OS_EINVALPARAMS);
    assert(backend == NULL);
    assert(fixture.Model.Reads[V3dModelHub] == 0 && fixture.Model.Accesses[V3dModelCore] == 0);
    V3dHwStop(&fixture);

    V3dHwPrepare(&fixture, V3dModelV42);
    setup = fixture.Setup;
    setup.Sms = &fixture.Model.Blocks[V3dModelSms];
    assert(GraphicsV3dBackendCreate(&setup, fixture.Now, &backend) == OS_EINVALPARAMS);
    V3dHwStop(&fixture);
}

/** A failure at each step of the memory set-up gives back everything. */
static void
__CreateFailures(void)
{
    struct V3dHwFixture        fixture;
    struct GraphicsV3dBackend* backend = NULL;
    uint32_t                   step;

    for (step = 0; step < 4; step++) {
        V3dHwPrepare(&fixture, V3dModelV42);
        switch (step) {
            case 0: g_graphicsDmaHost.FailAllocate = true; break;
            case 1: g_graphicsShmHost.FailCreate = true; break;
            case 2: g_graphicsDmaHost.FailMap = true; break;
            default: g_graphicsDmaHost.FailBegins = 1; break;
        }
        assert(GraphicsV3dBackendCreate(&fixture.Setup, fixture.Now, &backend) != OS_EOK);
        assert(backend == NULL);
        assert(g_graphicsDmaHost.LiveBuffers == 0 && g_graphicsDmaHost.LiveMappings == 0);
        assert(g_graphicsDmaHost.ActiveUses == 0);
        assert(g_graphicsShmHost.LiveBuffers == 0 && g_graphicsShmHost.LiveStorage == 0);
        // Nothing was written to the GPU.
        assert(fixture.Model.WriteCount == 0);
        g_graphicsShmHost.FailCreate = false;
        V3dHwStop(&fixture);
    }
}

/**
 * Teardown refuses while a mapping is bound, and a failed DMA call stops it
 * where it was. The next call goes on from there and nothing is given back
 * twice.
 */
static void
__TeardownRetry(void)
{
    struct V3dHwFixture      fixture;
    struct GraphicsObjectRef buffer;
    struct GraphicsObjectRef mapping;
    uint32_t                 writes;

    V3dHwStart(&fixture, V3dModelV42);
    buffer = GraphicsTestCreateBuffer(fixture.Service, &fixture.Clients[0], 1, 4096, 0);
    mapping = GraphicsTestMapBuffer(fixture.Service, &fixture.Clients[0], 1, &buffer);
    (void)mapping;
    assert(GraphicsV3dBackendDestroy(fixture.Backend) == OS_EBUSY);
    assert(GraphicsServiceDestroy(fixture.Service) == OS_EOK);
    GraphicsV3dDestroy(fixture.Extension);
    fixture.Service = NULL;

    g_graphicsDmaHost.FailEnds = 1;
    assert(GraphicsV3dBackendDestroy(fixture.Backend) == OS_EDEVFAULT);
    writes = fixture.Model.WriteCount;
    g_graphicsDmaHost.FailUnmaps = 1;
    assert(GraphicsV3dBackendDestroy(fixture.Backend) == OS_EDEVFAULT);
    g_graphicsDmaHost.FailFrees = 1;
    assert(GraphicsV3dBackendDestroy(fixture.Backend) == OS_EDEVFAULT);
    assert(g_graphicsDmaHost.LiveMappings == 0 && g_graphicsDmaHost.ActiveUses == 0);
    assert(g_graphicsDmaHost.LiveBuffers == 2);
    assert(GraphicsV3dBackendDestroy(fixture.Backend) == OS_EOK);
    fixture.Backend = NULL;
    // A teardown that stopped once touches the GPU no more.
    assert(fixture.Model.WriteCount == writes);
    V3dHwStop(&fixture);
}

/** The address limit never passes what a page table entry can hold. */
static void
__AddressLimit(void)
{
    struct V3dHwFixture fixture;

    V3dHwPrepare(&fixture, V3dModelV42);
    // A bus width of 37 bits: the limit stays at 2^36 - 1.
    fixture.Model.DebugInfo = (7U << 8) | (2U << 4);
    assert(GraphicsV3dBackendAddressLimit(fixture.Setup.Hub) == (UINT64_C(1) << 36) - 1);
    fixture.Model.DebugInfo = (4U << 8) | (2U << 4);
    assert(GraphicsV3dBackendAddressLimit(fixture.Setup.Hub) == (UINT64_C(1) << 34) - 1);
    V3dHwStop(&fixture);
}

/**
 * Teardown refuses while a job record is in use, also without any mapping.
 * The record is made with the private Prepare callback and a mapping record
 * of the test's own.
 */
static void
__TeardownWithJobRecord(void)
{
    struct V3dHwFixture           fixture;
    struct GraphicsV3dMapping     mapping = { .State = GraphicsV3dMappingBound };
    struct GraphicsResolvedAccess access = { .Mode = GraphicsAccessRead, .BackendMapping = &mapping };
    struct GraphicsJobResources   resources = { .Accesses = &access, .AccessCount = 1 };
    struct GraphicsV3dHardwareJob job = { .Rendering = { 0x40000, 0x40100 } };
    void*                         prepared = NULL;

    V3dHwPrepare(&fixture, V3dModelV42);
    V3dHwCreateBackend(&fixture);
    assert(GraphicsV3dPrepareCommandList(fixture.Backend, &resources, &job, &prepared) == OS_EOK);
    assert(GraphicsV3dBackendDestroy(fixture.Backend) == OS_EBUSY);
    g_graphicsV3dJobs.Destroy(fixture.Backend, prepared);
    V3dHwStop(&fixture);
}

int
main(void)
{
    __BringUp42();
    __BringUp71();
    __WrongVersion();
    __SetupChecks();
    __CreateFailures();
    __TeardownRetry();
    __AddressLimit();
    __TeardownWithJobRecord();
    puts("graphics v3d hardware bring-up: register order on V3D 4.2 and 7.1, version and setup checks, "
         "creation failures and teardown passed");
    return 0;
}
