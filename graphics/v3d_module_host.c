/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Host stand-ins for the DDK calls of the V3D module. See v3d_module_host.h.
 */
#include "v3d_module_host.h"
#include "dma_host.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Register windows of the V3D nodes in the firmware trees:
// bcm2711-rpi-4-b.dtb (hub, core0) and bcm2712-rpi-5-b.dtb (hub, core0, sms).
#define __WINDOW_HUB      0x4000U
#define __WINDOW_CORE_42  0x4000U
#define __WINDOW_CORE_71  0x6000U
#define __WINDOW_SMS      0x700U
// The event handle the stand-in gives each line's resource table.
#define __EVENT_HANDLE    77U

struct V3dModuleHost g_v3dModuleHost;

void
V3dModuleHostReset(
    _In_    struct V3dModel* model)
{
    memset(&g_v3dModuleHost, 0, sizeof(g_v3dModuleHost));
    g_v3dModuleHost.Model = model;
    g_v3dModuleHost.IdleCheck = true;
    g_v3dModuleHost.SignalStatus = OS_EINCOMPLETE;
    g_v3dModuleHost.WindowBytes[V3dModelHub] = __WINDOW_HUB;
    for (uint32_t i = 0; i < V3dModelBlockCount; i++) {
        g_v3dModuleHost.Types[i] = DeviceIoMemoryBased;
    }
    if (model->Gpu == V3dModelV71) {
        g_v3dModuleHost.ResourceCount = 3;
        g_v3dModuleHost.WindowBytes[V3dModelCore] = __WINDOW_CORE_71;
        g_v3dModuleHost.WindowBytes[V3dModelSms] = __WINDOW_SMS;
    } else {
        g_v3dModuleHost.ResourceCount = 2;
        g_v3dModuleHost.WindowBytes[V3dModelCore] = __WINDOW_CORE_42;
    }
}

void
V3dModuleHostFailAt(
    _In_    enum V3dHostCall call,
    _In_    uint32_t         occurrence,
    _In_    oserr_t          status)
{
    uint32_t i;

    for (i = 0; i < V3D_HOST_FAULTS; i++) {
        if (g_v3dModuleHost.Faults[i].At == 0) {
            g_v3dModuleHost.Faults[i] = (struct V3dHostFault) { call, occurrence, status };
            return;
        }
    }
    assert(0 && "too many failures wait at once");
}

void
V3dModuleHostFailNext(
    _In_    enum V3dHostCall call,
    _In_    oserr_t          status)
{
    V3dModuleHostFailAt(call, g_v3dModuleHost.Calls[call] + 1, status);
}

/**
 * @brief Log a call and tell whether it must fail.
 * @param statusOut Receives the status of a call that fails.
 */
static bool
__Call(
    _In_    enum V3dHostCall call,
    _In_    uint32_t         value,
    _Out_   oserr_t*         statusOut)
{
    struct V3dModuleHost* host = &g_v3dModuleHost;
    uint32_t              i;

    assert(host->EventCount < V3D_HOST_MAX_EVENTS);
    host->Events[host->EventCount++] = (struct V3dHostEvent) { call, value };
    host->Calls[call]++;
    for (i = 0; i < V3D_HOST_FAULTS; i++) {
        struct V3dHostFault* fault = &host->Faults[i];

        if (fault->At != 0 && fault->Call == call && fault->At == host->Calls[call]) {
            fault->At = 0;
            *statusOut = fault->Status;
            return true;
        }
    }
    return false;
}

static enum V3dModelBlock
__Block(
    _In_    const DeviceIo_t* io)
{
    uint32_t i;

    for (i = 0; i < V3dModelBlockCount; i++) {
        if (io->Id == g_v3dModuleHost.Model->Blocks[i].Id) {
            return (enum V3dModelBlock)i;
        }
    }
    assert(0 && "a register block the model does not have");
    return V3dModelHub;
}

static bool
__AnyLineHeld(void)
{
    uint32_t i;

    for (i = 0; i < V3D_HOST_LINES; i++) {
        if (V3dModuleHostLineHeld(i)) {
            return true;
        }
    }
    return false;
}

/////////////////////////////////////////////////////////////////////////////
// Device stages and resources.

oserr_t
DeviceSetStage(
    _In_ uuid_t           device,
    _In_ enum DeviceStage stage)
{
    struct V3dModuleHost* host = &g_v3dModuleHost;
    oserr_t               status;
    bool                  failed;

    // The hook runs while the module waits for the answer, also for a call
    // that then fails.
    (void)device;
    failed = __Call(V3dHostSetStage, (uint32_t)stage, &status);
    if (host->StageHook != NULL) {
        host->StageHook(V3dHostSetStage, stage, host->StageHookContext);
    }
    if (failed) {
        return status;
    }

    // deviced lets a driver start a device only while the driver holds the
    // device's DMA context (DmDmaCheckControlLocked in
    // services/deviced/core/dma.c, called from DmHandleIoctl before the bus
    // sees the request). Without one it answers OS_ECANCELLED.
    // A resetting device is not prepared: it cannot start, and a prepare is
    // a stop and a prepare.
    if (stage == DeviceStart) {
        if (host->Dma == NULL) {
            return OS_ECANCELLED;
        }
        if (host->Stage == V3dHostStopped || host->Stage == V3dHostResetting) {
            return OS_EBUSY;
        }
        host->Stage = V3dHostStarted;
        return OS_EOK;
    }
    if (stage == DevicePrepare && (host->Stage == V3dHostPrepared || host->Stage == V3dHostStarted)) {
        return OS_EOK;
    }

    // deviced checks that no DMA grant and no interrupt lease still uses the
    // device before it releases or acquires its dependencies.
    if (host->IdleCheck && host->Stage != V3dHostStopped && (host->Dma != NULL || __AnyLineHeld())) {
        return OS_EBUSY;
    }
    if (stage == DeviceStop) {
        host->Stage = V3dHostStopped;
        return OS_EOK;
    }

    // The pm owner powers the GPU again. The first prepare finds it powered
    // by V3dModelInit.
    if (host->Prepares != 0) {
        assert(V3dModelPowerCycle(host->Model) == OS_EOK);
    }
    host->Prepares++;
    host->Stage = V3dHostPrepared;
    return OS_EOK;
}

oserr_t
DeviceReset(
    _In_ uuid_t device)
{
    struct V3dModuleHost* host = &g_v3dModuleHost;
    oserr_t               status;
    bool                  failed;

    (void)device;
    failed = __Call(V3dHostDeviceReset, 0, &status);
    if (host->StageHook != NULL) {
        host->StageHook(V3dHostDeviceReset, DeviceStop, host->StageHookContext);
    }

    // deviced resets only a prepared device, or one whose reset failed. It
    // does not ask whether DMA or interrupt lines are in use.
    if (host->Stage == V3dHostStopped) {
        return OS_EBUSY;
    }
    if (host->Stage != V3dHostResetting) {
        host->StageBeforeReset = host->Stage;
    }
    if (failed) {
        host->Stage = V3dHostResetting;
        return status;
    }

    // The pm owner released the reset and acquired it again: the GPU comes
    // back as after power on.
    assert(V3dModelPowerCycle(host->Model) == OS_EOK);
    host->Resets++;
    host->Stage = host->StageBeforeReset;
    return OS_EOK;
}

oserr_t
DeviceGetResources(
    _In_  uuid_t                  device,
    _Out_ struct DeviceResources* resources)
{
    struct V3dModuleHost* host = &g_v3dModuleHost;
    uint32_t              i;
    oserr_t               status;

    (void)device;
    if (__Call(V3dHostGetResources, 0, &status)) {
        return status;
    }
    memset(resources, 0, sizeof(*resources));
    resources->Count = host->ResourceCount;
    for (i = 0; i < host->ResourceCount && i < V3dModelBlockCount; i++) {
        resources->Registers[i] = host->Model->Blocks[i];
        resources->Registers[i].Access.Memory.Length = host->WindowBytes[i];
        resources->Registers[i].Type = host->Types[i];
    }
    return OS_EOK;
}

oserr_t
DeviceIoAcquire(
    _InOut_ DeviceIo_t* ioSpace)
{
    struct V3dModuleHost* host = &g_v3dModuleHost;
    enum V3dModelBlock    block = __Block(ioSpace);
    oserr_t               status;

    if (__Call(V3dHostIoAcquire, block, &status)) {
        return status;
    }
    assert(!host->Mapped[block]);
    host->Mapped[block] = true;
    return OS_EOK;
}

oserr_t
DeviceIoRelease(
    _InOut_ DeviceIo_t* ioSpace)
{
    struct V3dModuleHost* host = &g_v3dModuleHost;
    enum V3dModelBlock    block = __Block(ioSpace);
    oserr_t               status;

    if (__Call(V3dHostIoRelease, block, &status)) {
        return status;
    }
    assert(host->Mapped[block]);
    host->Mapped[block] = false;
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// DMA context.

oserr_t
DMAOpen(
    _In_    uuid_t              device,
    _In_    uint64_t            addressLimit,
    _InOut_ struct DMAContext** contextOut)
{
    struct V3dModuleHost*       host = &g_v3dModuleHost;
    struct GraphicsDmaHostState controls = g_graphicsDmaHost;
    oserr_t                     status;

    (void)device;
    assert(*contextOut == NULL);
    host->AddressLimit = addressLimit;
    if (__Call(V3dHostDmaOpen, 0, &status)) {
        if (host->CleanupContext) {
            *contextOut = GraphicsDmaHostOpen();
            host->Dma = *contextOut;
        }
        return status;
    }

    // Opening clears the DMA model, so the fault controls a test set before
    // the start are put back.
    *contextOut = GraphicsDmaHostOpen();
    g_graphicsDmaHost.FailAllocate = controls.FailAllocate;
    g_graphicsDmaHost.FailMap = controls.FailMap;
    g_graphicsDmaHost.FailBegins = controls.FailBegins;
    g_graphicsDmaHost.FailEnds = controls.FailEnds;
    g_graphicsDmaHost.FailUnmaps = controls.FailUnmaps;
    g_graphicsDmaHost.FailFrees = controls.FailFrees;
    host->Dma = *contextOut;
    return OS_EOK;
}

oserr_t
DMAClose(
    _InOut_ struct DMAContext** context)
{
    struct V3dModuleHost* host = &g_v3dModuleHost;
    oserr_t               status;

    if (*context == NULL) {
        return OS_EOK;
    }
    if (__Call(V3dHostDmaClose, 0, &status)) {
        return status;
    }
    if (g_graphicsDmaHost.LiveBuffers != 0 || g_graphicsDmaHost.LiveMappings != 0 ||
        g_graphicsDmaHost.ActiveUses != 0) {
        return OS_EBUSY;
    }
    GraphicsDmaHostClose(*context);
    *context = NULL;
    host->Dma = NULL;
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// Interrupts.

static uint32_t
__LineIndex(
    _In_    const DeviceInterrupt_t* object)
{
    uint32_t i;

    for (i = 0; i < V3D_HOST_LINES; i++) {
        if (g_v3dModuleHost.Lines[i].Object == object) {
            return i;
        }
    }
    assert(0 && "an interrupt object that was not initialized");
    return 0;
}

static struct V3dHostLine*
__Line(
    _In_    const DeviceInterrupt_t* object)
{
    return &g_v3dModuleHost.Lines[__LineIndex(object)];
}

void
DeviceInterruptInitialize(
    _Out_ DeviceInterrupt_t* interrupt,
    _In_  Device_t*          device)
{
    struct V3dModuleHost* host = &g_v3dModuleHost;
    uint32_t              i;
    oserr_t               status;

    // An object keeps its line. A new object takes the first unused one.
    for (i = 0; i < V3D_HOST_LINES; i++) {
        if (host->Lines[i].Object == interrupt) {
            break;
        }
    }
    if (i == V3D_HOST_LINES) {
        for (i = 0; i < V3D_HOST_LINES && host->Lines[i].Object != NULL; i++) {
        }
        assert(i < V3D_HOST_LINES);
    }
    assert(host->Lines[i].State == V3dHostLineUnused || host->Lines[i].State == V3dHostLineInitialized);
    (void)__Call(V3dHostInterruptInitialize, i, &status);
    memset(interrupt, 0, sizeof(*interrupt));
    interrupt->DeviceId = device->Id;
    memset(&host->Lines[i], 0, sizeof(host->Lines[i]));
    host->Lines[i].Object = interrupt;
    host->Lines[i].State = V3dHostLineInitialized;
}

oserr_t
DeviceInterruptSelectSource(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           index)
{
    struct V3dHostLine* line = __Line(interrupt);
    oserr_t             status;

    if (__Call(V3dHostInterruptSelect, __LineIndex(interrupt), &status)) {
        return status;
    }
    assert(line->State == V3dHostLineInitialized);
    line->Source = index;
    interrupt->SourceIndex = index;
    return OS_EOK;
}

oserr_t
DeviceInterruptAllocate(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           min,
    _In_    uint32_t           optimal,
    _Out_   uint32_t*          countOut)
{
    struct V3dHostLine* line = __Line(interrupt);
    oserr_t             status;

    *countOut = 0;
    if (__Call(V3dHostInterruptAllocate, __LineIndex(interrupt), &status)) {
        return status;
    }
    assert(line->State == V3dHostLineInitialized && min == 1 && optimal == 1);
    line->State = V3dHostLineReserved;
    interrupt->Count = 1;
    *countOut = 1;
    return OS_EOK;
}

oserr_t
DeviceInterruptSetDescriptor(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           index,
    _In_    int                descriptor)
{
    struct V3dHostLine* line = __Line(interrupt);
    oserr_t             status;

    if (__Call(V3dHostInterruptSetDescriptor, __LineIndex(interrupt), &status)) {
        return status;
    }
    assert(line->State == V3dHostLineReserved && index == 0);
    line->Descriptor = descriptor;
    return OS_EOK;
}

oserr_t
DeviceInterruptSetHandler(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           index,
    _In_    InterruptHandler_t handler)
{
    struct V3dHostLine* line = __Line(interrupt);
    oserr_t             status;

    if (__Call(V3dHostInterruptSetHandler, __LineIndex(interrupt), &status)) {
        return status;
    }
    assert(line->State == V3dHostLineReserved && index == 0 && handler != NULL);
    line->Handler = handler;
    return OS_EOK;
}

oserr_t
DeviceInterruptAddIoResource(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           index,
    _In_    DeviceIo_t*        ioSpace)
{
    struct V3dHostLine* line = __Line(interrupt);
    oserr_t             status;

    // The value of the log entry is the block, so a test sees the order.
    if (__Call(V3dHostInterruptAddIo, __Block(ioSpace), &status)) {
        return status;
    }
    assert(line->State == V3dHostLineReserved && index == 0 && line->IoCount < V3D_HOST_LINE_IO);
    assert(g_v3dModuleHost.Mapped[__Block(ioSpace)]);
    line->Io[line->IoCount++] = ioSpace;
    return OS_EOK;
}

oserr_t
DeviceInterruptAddMemoryResource(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           index,
    _In_    uintptr_t          address,
    _In_    size_t             length,
    _In_    unsigned int       flags)
{
    struct V3dHostLine* line = __Line(interrupt);
    oserr_t             status;

    if (__Call(V3dHostInterruptAddMemory, __LineIndex(interrupt), &status)) {
        return status;
    }
    assert(line->State == V3dHostLineReserved && index == 0 && flags == 0);
    assert(address != 0 && length != 0);
    if (line->MemoryCount == 0) {
        line->Memory = address;
        line->MemoryLength = length;
    }
    line->MemoryCount++;
    return OS_EOK;
}

oserr_t
DeviceInterruptEnable(
    _InOut_ DeviceInterrupt_t* interrupt)
{
    struct V3dHostLine* line = __Line(interrupt);
    oserr_t             status;

    if (__Call(V3dHostInterruptEnable, __LineIndex(interrupt), &status)) {
        return status;
    }
    assert(line->State == V3dHostLineReserved && line->Handler != NULL);
    line->State = V3dHostLineEnabled;
    return OS_EOK;
}

oserr_t
DeviceInterruptDestroy(
    _InOut_ DeviceInterrupt_t* interrupt)
{
    struct V3dHostLine* line = __Line(interrupt);
    DeviceInterrupt_t*  object = line->Object;
    oserr_t             status;

    if (__Call(V3dHostInterruptDestroy, __LineIndex(interrupt), &status)) {
        return status;
    }

    // The object keeps its line, so a later Initialize finds it again.
    memset(line, 0, sizeof(*line));
    line->Object = object;
    line->State = V3dHostLineInitialized;
    interrupt->Count = 0;
    return OS_EOK;
}

bool
V3dModuleHostLineHeld(
    _In_    uint32_t line)
{
    enum V3dHostLineState state = g_v3dModuleHost.Lines[line].State;

    return state == V3dHostLineReserved || state == V3dHostLineEnabled;
}

/////////////////////////////////////////////////////////////////////////////
// Running the handler.

static size_t
__ReadIoSpace(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset,
    _In_ size_t      length)
{
    return DeviceIoRead(io, offset, length);
}

static oserr_t
__WriteIoSpace(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset,
    _In_ size_t      value,
    _In_ size_t      length)
{
    return DeviceIoWrite(io, offset, value, length);
}

static oserr_t
__EventSignal(
    _In_ uuid_t handle)
{
    assert(handle == __EVENT_HANDLE);
    g_v3dModuleHost.Signals++;
    return g_v3dModuleHost.SignalStatus;
}

static void
__Trace(
    _In_ const char* format, ...)
{
    (void)format;
}

irqstatus_t
V3dModuleHostFire(
    _In_    uint32_t line)
{
    struct V3dHostLine*      entry = &g_v3dModuleHost.Lines[line];
    InterruptFunctionTable_t table = {
        .ReadIoSpace = __ReadIoSpace,
        .WriteIoSpace = __WriteIoSpace,
        .EventSignal = __EventSignal,
        .Trace = __Trace
    };
    InterruptResourceTable_t resources;
    uint32_t                 i;

    assert(entry->State == V3dHostLineEnabled);
    memset(&resources, 0, sizeof(resources));
    resources.Handler = entry->Handler;
    resources.HandleResource = __EVENT_HANDLE;
    for (i = 0; i < entry->IoCount; i++) {
        resources.IoResources[i] = entry->Io[i];
    }
    resources.MemoryResources[0].Address = entry->Memory;
    resources.MemoryResources[0].Length = entry->MemoryLength;
    return entry->Handler(&table, &resources);
}

/////////////////////////////////////////////////////////////////////////////
// Checks.

uint32_t
V3dModuleHostFind(
    _In_    enum V3dHostCall call,
    _In_    uint32_t         value)
{
    uint32_t i;

    for (i = 0; i < g_v3dModuleHost.EventCount; i++) {
        if (g_v3dModuleHost.Events[i].Call == call && g_v3dModuleHost.Events[i].Value == value) {
            return i;
        }
    }
    return g_v3dModuleHost.EventCount;
}

void
V3dModuleHostExpect(
    _In_    uint32_t                   from,
    _In_    const struct V3dHostEvent* expected,
    _In_    uint32_t                   count)
{
    uint32_t i;

    for (i = 0; i < count; i++) {
        const struct V3dHostEvent* actual = &g_v3dModuleHost.Events[from + i];

        if (from + i >= g_v3dModuleHost.EventCount) {
            fprintf(stderr, "call %u: expected call %u (%u), the log ends\n", from + i,
                expected[i].Call, expected[i].Value);
            abort();
        }
        if (actual->Call != expected[i].Call || actual->Value != expected[i].Value) {
            fprintf(stderr, "call %u: expected call %u (%u), got call %u (%u)\n", from + i,
                expected[i].Call, expected[i].Value, actual->Call, actual->Value);
            abort();
        }
    }
    if (from + count != g_v3dModuleHost.EventCount) {
        fprintf(stderr, "%u calls more than expected after call %u\n",
            g_v3dModuleHost.EventCount - from - count, from + count);
        abort();
    }
}
