/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The interrupt path of the V3D module (interrupt.c) on the register model:
 * the fast handler reads, acknowledges exactly what it read and collects it
 * for each block, signals once, and claims nothing when nothing was raised;
 * its failures are counted for the module to log; both lines of V3D 7.1 get
 * the same handler and resources; a failed line setup destroys every line;
 * and the worker step takes the collected bits.
 */
#include "v3d_module_fixture.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

/** Start the device on a GPU, without running the worker. */
static void
__Start(
    _Out_   struct V3dModuleFixture* fixture,
    _In_    enum V3dModelGpu         gpu)
{
    V3dModulePrepare(fixture, gpu);
    assert(V3dModuleRegister(fixture) == OS_EOK);
}

/** The bits the handler has collected, without taking them. */
static void
__Collected(
    _In_    struct V3dModuleFixture* fixture,
    _Out_   uint32_t*                coreBits,
    _Out_   uint32_t*                hubBits)
{
    *coreBits = atomic_load(&fixture->Device.Interrupt.Shared.CoreBits);
    *hubBits = atomic_load(&fixture->Device.Interrupt.Shared.HubBits);
}

/**
 * The handler reads the status of core0 and of the hub, writes exactly that
 * value to each block's clear register, adds it to the block's word and
 * signals the event once. A second run finds nothing, claims nothing, writes
 * nothing and does not signal. Bits of two runs add up until they are taken.
 */
static void
__ReadAcknowledgeCollect(void)
{
    struct V3dModuleFixture fixture;
    struct V3dModelWrite    expected[2];
    uint32_t                coreBits;
    uint32_t                hubBits;
    uint32_t                writes;

    __Start(&fixture, V3dModelV42);
    fixture.Model.CoreStatus = MODEL_CORE_INT_RENDER_DONE | MODEL_CORE_INT_OUT_OF_MEMORY;
    fixture.Model.HubStatus = MODEL_HUB_INT_MMU_PAGE_INVALID;
    writes = fixture.Model.WriteCount;
    assert(V3dModuleHostFire(0) == IRQSTATUS_HANDLED);
    expected[0] = (struct V3dModelWrite) {
        V3dModelCore, MODEL_INT_CLEAR, MODEL_CORE_INT_RENDER_DONE | MODEL_CORE_INT_OUT_OF_MEMORY
    };
    expected[1] = (struct V3dModelWrite) { V3dModelHub, MODEL_INT_CLEAR, MODEL_HUB_INT_MMU_PAGE_INVALID };
    V3dModelExpectWrites(&fixture.Model, writes, expected, 2);
    assert(fixture.Model.CoreStatus == 0 && fixture.Model.HubStatus == 0);
    __Collected(&fixture, &coreBits, &hubBits);
    assert(coreBits == (MODEL_CORE_INT_RENDER_DONE | MODEL_CORE_INT_OUT_OF_MEMORY));
    assert(hubBits == MODEL_HUB_INT_MMU_PAGE_INVALID);
    assert(g_v3dModuleHost.Signals == 1);

    // Nothing raised: nothing claimed, written or signalled.
    writes = fixture.Model.WriteCount;
    assert(V3dModuleHostFire(0) == IRQSTATUS_NOT_HANDLED);
    assert(fixture.Model.WriteCount == writes && g_v3dModuleHost.Signals == 1);

    // Only core0: the hub gets no clear write. A bit that is not unmasked is
    // collected too, the library ignores it.
    fixture.Model.CoreStatus = MODEL_CORE_INT_BINNING_DONE | 0x100U;
    assert(V3dModuleHostFire(0) == IRQSTATUS_HANDLED);
    expected[0] = (struct V3dModelWrite) { V3dModelCore, MODEL_INT_CLEAR, MODEL_CORE_INT_BINNING_DONE | 0x100U };
    V3dModelExpectWrites(&fixture.Model, writes, expected, 1);
    __Collected(&fixture, &coreBits, &hubBits);
    assert(coreBits == (MODEL_CORE_INT_RENDER_DONE | MODEL_CORE_INT_OUT_OF_MEMORY |
        MODEL_CORE_INT_BINNING_DONE | 0x100U));
    assert(hubBits == MODEL_HUB_INT_MMU_PAGE_INVALID && g_v3dModuleHost.Signals == 2);

    // Only the hub.
    writes = fixture.Model.WriteCount;
    fixture.Model.HubStatus = MODEL_HUB_INT_MMU_WRITE_VIOLATION;
    assert(V3dModuleHostFire(0) == IRQSTATUS_HANDLED);
    expected[0] = (struct V3dModelWrite) { V3dModelHub, MODEL_INT_CLEAR, MODEL_HUB_INT_MMU_WRITE_VIOLATION };
    V3dModelExpectWrites(&fixture.Model, writes, expected, 1);

    // Taking empties both words.
    V3dInterruptTake(&fixture.Device, &coreBits, &hubBits);
    assert(coreBits == (MODEL_CORE_INT_RENDER_DONE | MODEL_CORE_INT_OUT_OF_MEMORY |
        MODEL_CORE_INT_BINNING_DONE | 0x100U));
    assert(hubBits == (MODEL_HUB_INT_MMU_PAGE_INVALID | MODEL_HUB_INT_MMU_WRITE_VIOLATION));
    V3dInterruptTake(&fixture.Device, &coreBits, &hubBits);
    assert(coreBits == 0 && hubBits == 0);
    V3dModuleFinish(&fixture);
}

/**
 * A clear write that fails and a signal that fails are counted, and the bits
 * are still collected. Both answers of a working signal count as success.
 * Taking the bits resets the count.
 */
static void
__HandlerFailures(void)
{
    struct V3dModuleFixture fixture;
    uint32_t                coreBits;
    uint32_t                hubBits;

    __Start(&fixture, V3dModelV42);
    fixture.Model.CoreStatus = MODEL_CORE_INT_RENDER_DONE;
    fixture.Model.FailWriteBlock = V3dModelCore;
    fixture.Model.FailWriteOffset = MODEL_INT_CLEAR;
    fixture.Model.FailWrites = 1;
    assert(V3dModuleHostFire(0) == IRQSTATUS_HANDLED);
    assert(atomic_load(&fixture.Device.Interrupt.Shared.Failures) == 1);
    __Collected(&fixture, &coreBits, &hubBits);
    assert(coreBits == MODEL_CORE_INT_RENDER_DONE);

    // The bit stayed set, because the clear failed. OS_EOK means the event
    // was signalled already, which is no failure.
    g_v3dModuleHost.SignalStatus = OS_EOK;
    assert(V3dModuleHostFire(0) == IRQSTATUS_HANDLED);
    assert(atomic_load(&fixture.Device.Interrupt.Shared.Failures) == 1);
    assert(fixture.Model.CoreStatus == 0);

    g_v3dModuleHost.SignalStatus = OS_EDEVFAULT;
    fixture.Model.HubStatus = MODEL_HUB_INT_MMU_CAP_EXCEEDED;
    assert(V3dModuleHostFire(0) == IRQSTATUS_HANDLED);
    assert(atomic_load(&fixture.Device.Interrupt.Shared.Failures) == 2);
    __Collected(&fixture, &coreBits, &hubBits);
    assert(hubBits == MODEL_HUB_INT_MMU_CAP_EXCEEDED);

    V3dInterruptTake(&fixture.Device, &coreBits, &hubBits);
    assert(atomic_load(&fixture.Device.Interrupt.Shared.Failures) == 0);
    g_v3dModuleHost.SignalStatus = OS_EINCOMPLETE;
    V3dModuleFinish(&fixture);
}

/**
 * V3D 7.1 has two lines, the hub's first. Both run the same handler on the
 * same blocks and memory, so either line collects what either block raised.
 */
static void
__TwoLines(void)
{
    struct V3dModuleFixture fixture;
    uint32_t                coreBits;
    uint32_t                hubBits;

    __Start(&fixture, V3dModelV71);
    assert(g_v3dModuleHost.Lines[0].Source == 0 && g_v3dModuleHost.Lines[1].Source == 1);
    assert(g_v3dModuleHost.Lines[0].Handler == g_v3dModuleHost.Lines[1].Handler);
    assert(g_v3dModuleHost.Lines[0].Memory == g_v3dModuleHost.Lines[1].Memory);

    fixture.Model.HubStatus = MODEL_HUB_INT_MMU_PAGE_INVALID;
    fixture.Model.CoreStatus = MODEL_CORE_INT_RENDER_DONE;
    assert(V3dModuleHostFire(1) == IRQSTATUS_HANDLED);
    assert(V3dModuleHostFire(0) == IRQSTATUS_NOT_HANDLED);
    V3dInterruptTake(&fixture.Device, &coreBits, &hubBits);
    assert(coreBits == MODEL_CORE_INT_RENDER_DONE && hubBits == MODEL_HUB_INT_MMU_PAGE_INVALID);
    V3dModuleFinish(&fixture);
}

/** A line that fails to set up destroys every line, also the first one. */
static void
__LineSetupFailure(void)
{
    struct V3dModuleFixture fixture;

    V3dModulePrepare(&fixture, V3dModelV71);
    V3dModuleHostFailAt(V3dHostInterruptEnable, 2, OS_EDEVFAULT);
    assert(V3dModuleRegister(&fixture) == OS_EDEVFAULT);
    assert(g_v3dModuleHost.Calls[V3dHostInterruptDestroy] == 2);
    assert(!V3dModuleHostLineHeld(0) && !V3dModuleHostLineHeld(1));
    V3dModuleFinish(&fixture);
}

/**
 * The worker step takes the collected bits and hands them to the library,
 * so nothing stays in the shared memory after it.
 */
static void
__WorkerTakesBits(void)
{
    struct V3dModuleFixture fixture;
    uint32_t                coreBits;
    uint32_t                hubBits;

    __Start(&fixture, V3dModelV42);
    V3dModuleStepsUntilSettled(&fixture, 8);
    assert(fixture.Device.Stage == V3dDeviceServing);
    fixture.Model.HubStatus = MODEL_HUB_INT_MMU_PAGE_INVALID;
    assert(V3dModuleHostFire(0) == IRQSTATUS_HANDLED);
    fixture.Now += V3D_TIMER_PERIOD_NS;
    V3dDeviceStep(&fixture.Device, fixture.Now);
    __Collected(&fixture, &coreBits, &hubBits);
    assert(coreBits == 0 && hubBits == 0);
    V3dModuleFinish(&fixture);
}

int
main(void)
{
    __ReadAcknowledgeCollect();
    __HandlerFailures();
    __TwoLines();
    __LineSetupFailure();
    __WorkerTakesBits();
    puts("graphics v3d module interrupt: read, acknowledge and collect, handler failures, two lines, "
         "a failed line setup and the worker hand-in passed");
    return 0;
}
