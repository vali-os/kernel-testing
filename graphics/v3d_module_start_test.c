/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The start and the release of the V3D module (platform.c) on the register
 * model and the stand-ins of deviced: the variant choice from the compatible
 * list, the order of the start steps on V3D 4.2 and 7.1, the refusal of a
 * GPU that does not answer (QEMU) or reports another version before core0 is
 * touched, the window checks, a failure at every call of the start with the
 * undo of exactly the steps before it in reverse order, and an undo step
 * that fails and is finished by a later call.
 */
#include "v3d_module_fixture.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

// The highest bus address of the model's MMU: 35 bits on 4.2, the 36 bits a
// page table entry holds on 7.1.
#define TEST_LIMIT_42 ((UINT64_C(1) << 35) - 1)
#define TEST_LIMIT_71 ((UINT64_C(1) << 36) - 1)

/** Append one expected call. */
static void
__Add(
    _InOut_ struct V3dHostEvent* events,
    _InOut_ uint32_t*            count,
    _In_    enum V3dHostCall     call,
    _In_    uint32_t             value)
{
    events[(*count)++] = (struct V3dHostEvent) { call, value };
}

/** The calls of a start that succeeds. @return Their number. */
static uint32_t
__StartCalls(
    _In_    enum V3dModelGpu     gpu,
    _Out_   struct V3dHostEvent* events)
{
    uint32_t lines = gpu == V3dModelV71 ? 2 : 1;
    uint32_t count = 0;
    uint32_t line;

    __Add(events, &count, V3dHostSetStage, DevicePrepare);
    __Add(events, &count, V3dHostGetResources, 0);
    __Add(events, &count, V3dHostIoAcquire, V3dModelHub);
    __Add(events, &count, V3dHostIoAcquire, V3dModelCore);
    if (gpu == V3dModelV71) {
        __Add(events, &count, V3dHostIoAcquire, V3dModelSms);
    }
    for (line = 0; line < lines; line++) {
        __Add(events, &count, V3dHostInterruptInitialize, line);
    }
    for (line = 0; line < lines; line++) {
        __Add(events, &count, V3dHostInterruptSelect, line);
        __Add(events, &count, V3dHostInterruptAllocate, line);
        __Add(events, &count, V3dHostInterruptSetDescriptor, line);
        __Add(events, &count, V3dHostInterruptSetHandler, line);
        __Add(events, &count, V3dHostInterruptAddIo, V3dModelHub);
        __Add(events, &count, V3dHostInterruptAddIo, V3dModelCore);
        __Add(events, &count, V3dHostInterruptAddMemory, line);
        __Add(events, &count, V3dHostInterruptEnable, line);
    }
    // The DMA context comes before DeviceStart: deviced refuses to start a
    // device for a driver that holds no DMA context.
    __Add(events, &count, V3dHostDmaOpen, 0);
    __Add(events, &count, V3dHostSetStage, DeviceStart);
    return count;
}

/** The calls of a release after a start that succeeded. @return Their number. */
static uint32_t
__StopCalls(
    _In_    enum V3dModelGpu     gpu,
    _Out_   struct V3dHostEvent* events)
{
    uint32_t count = 0;

    __Add(events, &count, V3dHostDmaClose, 0);
    __Add(events, &count, V3dHostInterruptDestroy, 0);
    if (gpu == V3dModelV71) {
        __Add(events, &count, V3dHostInterruptDestroy, 1);
        __Add(events, &count, V3dHostIoRelease, V3dModelSms);
    }
    __Add(events, &count, V3dHostIoRelease, V3dModelCore);
    __Add(events, &count, V3dHostIoRelease, V3dModelHub);
    __Add(events, &count, V3dHostSetStage, DeviceStop);
    return count;
}

/** Check that the stand-ins hold nothing of the device any more. */
static void
__ExpectReleased(
    _In_    const struct V3dModuleFixture* fixture)
{
    uint32_t i;

    assert(fixture->Device.StartStep == V3dStartNone);
    assert(fixture->Device.Backend == NULL && fixture->Device.Dma == NULL);
    for (i = 0; i < V3dModelBlockCount; i++) {
        assert(!g_v3dModuleHost.Mapped[i]);
    }
    for (i = 0; i < V3D_HOST_LINES; i++) {
        assert(!V3dModuleHostLineHeld(i));
    }
    assert(g_v3dModuleHost.Dma == NULL && g_v3dModuleHost.Stage == V3dHostStopped);
    assert(g_graphicsDmaHost.LiveBuffers == 0 && g_graphicsDmaHost.LiveMappings == 0);
}

/**
 * The compatibles are tried in firmware order: the first one the library
 * drives decides, a later entry is found too, and a node with none of them
 * gets no variant.
 */
static void
__VariantChoice(void)
{
    struct {
        const char* Entries[2];
        uint32_t    Version;
    } cases[] = {
        { { "brcm,2711-v3d", NULL }, 42 },
        { { "brcm,2712-v3d", NULL }, 71 },
        { { "brcm,2712-v3d", "brcm,2711-v3d" }, 71 },
        { { "brcm,2711-v3d", "brcm,2712-v3d" }, 42 },
        { { "vendor,other-gpu", "brcm,2712-v3d" }, 71 },
        { { "brcm,2835-v3d", NULL }, 0 },
        { { "brcm,2711-v3d-other", "brcm,7268-v3d" }, 0 }
    };
    PlatformDevice_t                 platform;
    const struct GraphicsV3dVariant* variant;
    size_t                           length;
    uint32_t                         i;
    uint32_t                         j;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        memset(&platform, 0, sizeof(platform));
        platform.Base.Id = V3D_MODULE_DEVICE_ID;
        for (j = 0; j < 2 && cases[i].Entries[j] != NULL; j++) {
            length = strlen(cases[i].Entries[j]) + 1;
            memcpy(platform.Compatibles + platform.CompatibleLength, cases[i].Entries[j], length);
            platform.CompatibleLength += (uint32_t)length;
        }
        variant = V3dPlatformFindVariant(&platform);
        if (cases[i].Version == 0) {
            assert(variant == NULL);
        } else {
            assert(variant != NULL && variant->Version == cases[i].Version);
        }
    }
}

/**
 * A start that succeeds runs every step in the order of the design, gives
 * each line the hub and core0 blocks, the shared memory and the event, and
 * opens the DMA context with the MMU's address limit. The release undoes the
 * steps in reverse order.
 */
static void
__StartOrder(
    _In_    enum V3dModelGpu gpu)
{
    struct V3dModuleFixture fixture;
    struct V3dHostEvent     expected[64];
    uint32_t                count;
    uint32_t                from;
    uint32_t                line;

    V3dModulePrepare(&fixture, gpu);
    assert(V3dModuleRegister(&fixture) == OS_EOK);
    count = __StartCalls(gpu, expected);
    V3dModuleHostExpect(0, expected, count);
    assert(fixture.Device.StartStep == V3dStartBackend && fixture.Device.Backend != NULL);
    assert(g_v3dModuleHost.AddressLimit == (gpu == V3dModelV71 ? TEST_LIMIT_71 : TEST_LIMIT_42));
    assert(g_v3dModuleHost.Stage == V3dHostStarted);

    for (line = 0; line < fixture.Device.Variant->InterruptLines; line++) {
        const struct V3dHostLine* entry = &g_v3dModuleHost.Lines[line];

        assert(entry->State == V3dHostLineEnabled && entry->Source == line);
        assert(entry->Handler == V3dFastInterrupt && entry->Descriptor == V3D_MODULE_EVENT);
        assert(entry->IoCount == 2 && entry->MemoryCount == 1);
        assert(entry->Io[V3D_INTERRUPT_IO_HUB]->Id == fixture.Model.Blocks[V3dModelHub].Id);
        assert(entry->Io[V3D_INTERRUPT_IO_CORE]->Id == fixture.Model.Blocks[V3dModelCore].Id);
        assert(entry->Memory == (uintptr_t)&fixture.Device.Interrupt.Shared);
        assert(entry->MemoryLength == sizeof(fixture.Device.Interrupt.Shared));
    }
    assert(fixture.Device.Variant->InterruptLines == (gpu == V3dModelV71 ? 2U : 1U));

    // The release, without a service, undoes the steps in reverse order.
    from = g_v3dModuleHost.EventCount;
    assert(V3dPlatformStop(&fixture.Device) == OS_EOK);
    count = __StopCalls(gpu, expected);
    V3dModuleHostExpect(from, expected, count);
    __ExpectReleased(&fixture);
    V3dModuleFinish(&fixture);
}

/**
 * QEMU's raspi4b machine has no V3D: the hub reads zero. The start maps only
 * the hub, reads it, logs, releases it and stops the device. core0 and sms
 * are neither mapped nor touched, and no interrupt line is set up. The same
 * happens for a GPU of another version than the compatible names.
 */
static void
__NoGpu(
    _In_    enum V3dModelGpu gpu,
    _In_    bool             otherVersion)
{
    struct V3dModuleFixture fixture;
    struct V3dHostEvent     expected[8];
    uint32_t                count = 0;

    V3dModulePrepare(&fixture, gpu);
    if (otherVersion) {
        V3dModuleSetCompatible(&fixture.Platform, gpu == V3dModelV71 ? "brcm,2711-v3d" : "brcm,2712-v3d");
    } else {
        fixture.Model.NoGpu = true;
    }
    assert(V3dModuleRegister(&fixture) == OS_ENOTSUPPORTED);
    __Add(expected, &count, V3dHostSetStage, DevicePrepare);
    __Add(expected, &count, V3dHostGetResources, 0);
    __Add(expected, &count, V3dHostIoAcquire, V3dModelHub);
    __Add(expected, &count, V3dHostIoRelease, V3dModelHub);
    __Add(expected, &count, V3dHostSetStage, DeviceStop);
    V3dModuleHostExpect(0, expected, count);
    assert(fixture.Model.Accesses[V3dModelCore] == 0 && fixture.Model.Accesses[V3dModelSms] == 0);
    assert(fixture.Model.Reads[V3dModelHub] == 1);
    __ExpectReleased(&fixture);
    V3dModuleFinish(&fixture);
}

/**
 * A failure at any call of the start undoes exactly the steps done before
 * it, in reverse order, and leaves nothing behind. The expected undo is
 * worked out from the calls that succeeded before the failing one.
 */
static void
__FailEveryCall(
    _In_    enum V3dModelGpu gpu)
{
    struct V3dHostEvent start[64];
    struct V3dHostEvent undo[16];
    struct V3dHostEvent expected[80];
    uint32_t            startCount = __StartCalls(gpu, start);
    uint32_t            lines = gpu == V3dModelV71 ? 2 : 1;
    uint32_t            position;
    uint32_t            occurrence;
    uint32_t            undoCount;
    uint32_t            line;
    uint32_t            i;
    bool                linesTouched;

    for (position = 0; position < startCount; position++) {
        struct V3dModuleFixture fixture;

        // Initialize cannot fail. For the others: which call of its kind the
        // failing one is.
        if (start[position].Call == V3dHostInterruptInitialize) {
            continue;
        }
        occurrence = 0;
        for (i = 0; i <= position; i++) {
            occurrence += start[i].Call == start[position].Call ? 1 : 0;
        }

        // What must be undone: every step before the failing call, in
        // reverse order. The interrupt lines are destroyed together, line 0
        // first, once any of their calls has run.
        undoCount = 0;
        linesTouched = false;
        for (i = 0; i < position; i++) {
            if (start[i].Call == V3dHostSetStage && start[i].Value == DevicePrepare) {
                __Add(undo, &undoCount, V3dHostSetStage, DeviceStop);
            } else if (start[i].Call == V3dHostIoAcquire) {
                __Add(undo, &undoCount, V3dHostIoRelease, start[i].Value);
            } else if (start[i].Call == V3dHostDmaOpen) {
                __Add(undo, &undoCount, V3dHostDmaClose, 0);
            } else if (start[i].Call == V3dHostInterruptInitialize && !linesTouched) {
                linesTouched = true;
                for (line = lines; line > 0; line--) {
                    __Add(undo, &undoCount, V3dHostInterruptDestroy, line - 1);
                }
            }
        }
        // The calls up to the failing one, then the undo.
        memcpy(expected, start, (position + 1) * sizeof(start[0]));
        for (i = 0; i < undoCount; i++) {
            expected[position + 1 + i] = undo[undoCount - 1 - i];
        }

        V3dModulePrepare(&fixture, gpu);
        V3dModuleHostFailAt(start[position].Call, occurrence, OS_EDEVFAULT);
        assert(V3dModuleRegister(&fixture) == OS_EDEVFAULT);
        V3dModuleHostExpect(0, expected, position + 1 + undoCount);
        __ExpectReleased(&fixture);
        V3dModuleFinish(&fixture);
    }
}

/**
 * Bring-up that cannot allocate its memory fails the last step. Everything
 * before it is undone, the DMA context first.
 */
static void
__BackendFailure(void)
{
    struct V3dModuleFixture fixture;
    struct V3dHostEvent     expected[16];
    uint32_t                count;
    uint32_t                from;

    V3dModulePrepare(&fixture, V3dModelV42);
    g_graphicsDmaHost.FailAllocate = true;
    from = __StartCalls(V3dModelV42, expected);
    assert(V3dModuleRegister(&fixture) == OS_EOOM);
    count = __StopCalls(V3dModelV42, expected);
    V3dModuleHostExpect(from, expected, count);
    __ExpectReleased(&fixture);
    V3dModuleFinish(&fixture);
}

/** A failed DMAOpen that returns a cleanup context has it closed by the undo. */
static void
__DmaCleanupContext(void)
{
    struct V3dModuleFixture fixture;
    struct V3dHostEvent     expected[16];
    uint32_t                count;
    uint32_t                from;

    V3dModulePrepare(&fixture, V3dModelV42);
    g_v3dModuleHost.CleanupContext = true;
    V3dModuleHostFailNext(V3dHostDmaOpen, OS_EPROTOCOL);
    // DMAOpen is the last call of the start but one, so the failed start
    // makes every call of a good start except DeviceStart.
    from = __StartCalls(V3dModelV42, expected) - 1;
    assert(V3dModuleRegister(&fixture) == OS_EPROTOCOL);
    count = __StopCalls(V3dModelV42, expected);
    V3dModuleHostExpect(from, expected, count);
    __ExpectReleased(&fixture);
    V3dModuleFinish(&fixture);
}

/**
 * A block that deviced does not list, that is not a memory window, or whose
 * window is too small for the registers the library uses, is refused before
 * it is mapped.
 */
static void
__WindowChecks(void)
{
    struct V3dModuleFixture fixture;

    V3dModulePrepare(&fixture, V3dModelV42);
    g_v3dModuleHost.WindowBytes[V3dModelHub] = V3D_HUB_WINDOW_BYTES - 4;
    assert(V3dModuleRegister(&fixture) == OS_ENOTSUPPORTED);
    assert(g_v3dModuleHost.Calls[V3dHostIoAcquire] == 0);
    __ExpectReleased(&fixture);
    V3dModuleFinish(&fixture);

    V3dModulePrepare(&fixture, V3dModelV42);
    g_v3dModuleHost.WindowBytes[V3dModelCore] = V3D_CORE_WINDOW_BYTES - 4;
    assert(V3dModuleRegister(&fixture) == OS_ENOTSUPPORTED);
    assert(g_v3dModuleHost.Calls[V3dHostIoAcquire] == 1);
    __ExpectReleased(&fixture);
    V3dModuleFinish(&fixture);

    // The windows of the firmware trees are large enough. The smallest one
    // is the sms block of V3D 7.1.
    V3dModulePrepare(&fixture, V3dModelV71);
    g_v3dModuleHost.WindowBytes[V3dModelSms] = V3D_SMS_WINDOW_BYTES - 4;
    assert(V3dModuleRegister(&fixture) == OS_ENOTSUPPORTED);
    assert(fixture.Model.Accesses[V3dModelSms] == 0);
    __ExpectReleased(&fixture);
    V3dModuleFinish(&fixture);

    // A range that is not a memory window, here a port range, is refused
    // too, however large it says it is.
    V3dModulePrepare(&fixture, V3dModelV42);
    g_v3dModuleHost.Types[V3dModelCore] = DeviceIoPortBased;
    assert(V3dModuleRegister(&fixture) == OS_ENOTSUPPORTED);
    assert(g_v3dModuleHost.Calls[V3dHostIoAcquire] == 1);
    assert(fixture.Model.Accesses[V3dModelCore] == 0);
    __ExpectReleased(&fixture);
    V3dModuleFinish(&fixture);

    V3dModulePrepare(&fixture, V3dModelV71);
    g_v3dModuleHost.ResourceCount = 2;
    assert(V3dModuleRegister(&fixture) == OS_ENOENT);
    __ExpectReleased(&fixture);
    V3dModuleFinish(&fixture);

    V3dModulePrepare(&fixture, V3dModelV42);
    g_v3dModuleHost.ResourceCount = 1;
    assert(V3dModuleRegister(&fixture) == OS_ENOENT);
    assert(fixture.Model.Accesses[V3dModelCore] == 0);
    __ExpectReleased(&fixture);
    V3dModuleFinish(&fixture);
}

/**
 * An undo step that fails ends the release and keeps the step. A later
 * release goes on from that step, and does not repeat the ones before it.
 */
static void
__UndoFailureKept(void)
{
    struct V3dModuleFixture fixture;
    struct V3dHostEvent     expected[8];
    uint32_t                count = 0;
    uint32_t                from;

    V3dModulePrepare(&fixture, V3dModelV42);
    assert(V3dModuleRegister(&fixture) == OS_EOK);
    V3dModuleHostFailNext(V3dHostIoRelease, OS_EDEVFAULT);
    assert(V3dPlatformStop(&fixture.Device) == OS_EDEVFAULT);
    assert(fixture.Device.StartStep == V3dStartCoreMapped);
    assert(fixture.Device.Backend == NULL && fixture.Device.Dma == NULL);
    assert(!V3dModuleHostLineHeld(0) && g_v3dModuleHost.Mapped[V3dModelCore]);

    from = g_v3dModuleHost.EventCount;
    assert(V3dPlatformStop(&fixture.Device) == OS_EOK);
    __Add(expected, &count, V3dHostIoRelease, V3dModelCore);
    __Add(expected, &count, V3dHostIoRelease, V3dModelHub);
    __Add(expected, &count, V3dHostSetStage, DeviceStop);
    V3dModuleHostExpect(from, expected, count);
    __ExpectReleased(&fixture);
    V3dModuleFinish(&fixture);

    // The same inside a failed start: DeviceStart fails, the undo closes the
    // DMA context, and the undo of the interrupt lines fails. The start
    // reports its own failure and keeps the lines and everything before
    // them. A later release finishes.
    V3dModulePrepare(&fixture, V3dModelV42);
    V3dModuleHostFailAt(V3dHostSetStage, 2, OS_EDEVFAULT);
    V3dModuleHostFailAt(V3dHostInterruptDestroy, 1, OS_EBUSY);
    assert(V3dModuleRegister(&fixture) == OS_EDEVFAULT);
    assert(fixture.Device.StartStep == V3dStartInterrupts && fixture.Device.Dma == NULL);
    assert(V3dModuleHostLineHeld(0) && g_v3dModuleHost.Stage == V3dHostPrepared);
    from = g_v3dModuleHost.EventCount;
    assert(V3dPlatformStop(&fixture.Device) == OS_EOK);
    count = 0;
    __Add(expected, &count, V3dHostInterruptDestroy, 0);
    __Add(expected, &count, V3dHostIoRelease, V3dModelCore);
    __Add(expected, &count, V3dHostIoRelease, V3dModelHub);
    __Add(expected, &count, V3dHostSetStage, DeviceStop);
    V3dModuleHostExpect(from, expected, count);
    __ExpectReleased(&fixture);
    V3dModuleFinish(&fixture);
}

int
main(void)
{
    __VariantChoice();
    __StartOrder(V3dModelV42);
    __StartOrder(V3dModelV71);
    __NoGpu(V3dModelV42, false);
    __NoGpu(V3dModelV71, false);
    __NoGpu(V3dModelV42, true);
    __NoGpu(V3dModelV71, true);
    __FailEveryCall(V3dModelV42);
    __FailEveryCall(V3dModelV71);
    __BackendFailure();
    __DmaCleanupContext();
    __WindowChecks();
    __UndoFailureKept();
    puts("graphics v3d module start: variant choice, start order on V3D 4.2 and 7.1, no GPU and wrong "
         "version, a failure at every call with its undo, window checks and a kept undo step passed");
    return 0;
}
