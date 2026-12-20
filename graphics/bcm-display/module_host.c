/**
 * Copyright 2026, Philip Meulengracht
 *
 * Host stand-ins for the calls of the bcm-display module (module_host.h).
 */

#include <ddk/devices/clock.h>
#include <ddk/devices/display.h>
#include <ddk/devices/resources.h>
#include <gracht/client.h>
#include <internal/_utils.h>
#include <os/services/lookup.h>
#include <os/syslog.h>
#include <os/time.h>
#include <os/usched/job.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys_log_service_client.h>

#include "module_host.h"

// How far a node is in the stages deviced tracks.
enum __NodeStage {
    __NodeStopped = 0,
    __NodePrepared
};

// Whether the stand-in DMA context of the scaler node is open.
enum __DmaState {
    __DmaClosed = 0,
    __DmaOpen
};

// How far the pixel valve interrupt line is set up.
enum __LineState {
    __LineUnused = 0,
    __LineReserved,
    __LineEnabled
};

struct __Host {
    struct ModuleHostEvent Events[MODULE_HOST_MAX_EVENTS];
    uint32_t               EventCount;
    uint32_t               CallCounts[HostCallKinds];
    enum ModuleHostCall    FailCall;
    uint32_t               FailOccurrence;
    oserr_t                FailStatus;
    oserr_t                InhibitResult;
    uuid_t                 SysLogId;
    uint32_t               ActiveList;
    uint64_t               ClockNs;
    uint32_t               DumpCount;
    enum __NodeStage       NodeStages[BcmDisplayNodeCount];
    uint32_t               PreparedCounts[BcmDisplayNodeCount];
    enum __DmaState        Dma;
    enum __LineState       Line;
    struct DMAContext*     DmaContext;
    struct BcmDisplayHw*   Hw;
    struct DisplayBackend  Backend;
    char                   Lines[MODULE_HOST_MAX_LINES][MODULE_HOST_LINE_BYTES];
    uint32_t               LineCount;
};

struct DMAContext {
    uint32_t Flags;
};

static struct __Host     g_host;
static struct DMAContext g_dmaContext;
static int               g_displayService;

// Logs a call and returns the status the call must answer with: the failure
// armed by ModuleHostFailCall, or OS_EOK.
static oserr_t
__Record(
    enum ModuleHostCall call,
    uint64_t            value)
{
    if (g_host.EventCount < MODULE_HOST_MAX_EVENTS) {
        g_host.Events[g_host.EventCount].Call = call;
        g_host.Events[g_host.EventCount].Value = value;
        g_host.EventCount++;
    }
    g_host.CallCounts[call]++;
    if (g_host.FailCall == call && g_host.CallCounts[call] == g_host.FailOccurrence) {
        return g_host.FailStatus;
    }
    return OS_EOK;
}

static int
__NodeSlot(uuid_t nodeId)
{
    if (nodeId == MODULE_HOST_HVS_ID) {
        return BcmDisplayNodeHvs;
    }
    if (nodeId == MODULE_HOST_PV_ID) {
        return BcmDisplayNodePixelValve;
    }
    if (nodeId == MODULE_HOST_HDMI_ID) {
        return BcmDisplayNodeHdmi0;
    }
    return -1;
}

/////////////////////////////////////////////////////////////////////////////
// Test controls.

void
ModuleHostReset(struct BcmDisplayDevice* device)
{
    static const uuid_t ids[BcmDisplayNodeCount] = { MODULE_HOST_HVS_ID, MODULE_HOST_PV_ID, MODULE_HOST_HDMI_ID };

    memset(&g_host, 0, sizeof(g_host));
    g_host.FailCall = HostCallKinds;
    g_host.InhibitResult = OS_EOK;
    g_host.SysLogId = 77U;

    memset(device, 0, sizeof(*device));
    device->SoC = BcmDisplaySoCBcm2711;
    device->EventDescriptor = 5;
    for (uint32_t i = 0; i < BcmDisplayNodeCount; i++) {
        device->Nodes[i] = calloc(1, sizeof(PlatformDevice_t));
        device->Nodes[i]->Base.Id = ids[i];
    }
}

void
ModuleHostDestroy(struct BcmDisplayDevice* device)
{
    for (uint32_t i = 0; i < BcmDisplayNodeCount; i++) {
        free(device->Nodes[i]);
        device->Nodes[i] = NULL;
    }
    free(g_host.Hw);
    g_host.Hw = NULL;
}

void
ModuleHostFailCall(enum ModuleHostCall call, uint32_t occurrence, oserr_t status)
{
    g_host.FailCall = call;
    g_host.FailOccurrence = occurrence;
    g_host.FailStatus = status;
}

void
ModuleHostSetInhibitResult(oserr_t status)
{
    g_host.InhibitResult = status;
}

void
ModuleHostSetNoSysLog(void)
{
    g_host.SysLogId = UUID_INVALID;
}

void
ModuleHostSetActiveList(uint32_t listWord)
{
    g_host.ActiveList = listWord;
}

void
ModuleHostSetClock(uint64_t nanoseconds)
{
    g_host.ClockNs = nanoseconds;
}

const struct ModuleHostEvent*
ModuleHostEvents(uint32_t* countOut)
{
    *countOut = g_host.EventCount;
    return g_host.Events;
}

int
ModuleHostFind(enum ModuleHostCall call, uint32_t start)
{
    for (uint32_t i = start; i < g_host.EventCount; i++) {
        if (g_host.Events[i].Call == call) {
            return (int)i;
        }
    }
    return -1;
}

int
ModuleHostFindLast(enum ModuleHostCall call)
{
    for (uint32_t i = g_host.EventCount; i > 0; i--) {
        if (g_host.Events[i - 1U].Call == call) {
            return (int)(i - 1U);
        }
    }
    return -1;
}

uint32_t
ModuleHostCount(enum ModuleHostCall call, bool matchValue, uint64_t value)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < g_host.EventCount; i++) {
        if (g_host.Events[i].Call == call && (!matchValue || g_host.Events[i].Value == value)) {
            count++;
        }
    }
    return count;
}

uint32_t
ModuleHostPreparedCount(uuid_t nodeId)
{
    int slot = __NodeSlot(nodeId);

    return slot < 0 ? 0U : g_host.PreparedCounts[slot];
}

bool
ModuleHostDmaOpen(void)
{
    return g_host.Dma == __DmaOpen;
}

bool
ModuleHostLineReserved(void)
{
    return g_host.Line != __LineUnused;
}

uint32_t
ModuleHostLogContains(const char* text)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < g_host.LineCount; i++) {
        if (strstr(g_host.Lines[i], text) != NULL) {
            count++;
        }
    }
    return count;
}

void
ModuleHostPrint(void)
{
    for (uint32_t i = 0; i < g_host.EventCount; i++) {
        printf("  call %u: kind %u value %llu\n", i, (unsigned int)g_host.Events[i].Call,
               (unsigned long long)g_host.Events[i].Value);
    }
    for (uint32_t i = 0; i < g_host.LineCount; i++) {
        printf("  log: %s\n", g_host.Lines[i]);
    }
}

const struct DisplayBackend*
ModuleHostDisplayBackend(void)
{
    return &g_host.Backend;
}

/////////////////////////////////////////////////////////////////////////////
// libos, libc runtime and gracht.

void
OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    va_list args;

    (void)level;
    if (g_host.LineCount >= MODULE_HOST_MAX_LINES) {
        return;
    }
    va_start(args, format);
    vsnprintf(g_host.Lines[g_host.LineCount], MODULE_HOST_LINE_BYTES, format, args);
    va_end(args);
    g_host.LineCount++;
}

oserr_t
OSGetTime(enum OSTimeSource source, OSTimestamp_t* time)
{
    oserr_t status;

    (void)source;
    status = __Record(HostGetTime, 0);
    if (status != OS_EOK) {
        return status;
    }
    memset(time, 0, sizeof(*time));
    time->Seconds = (int64_t)(g_host.ClockNs / UINT64_C(1000000000));
    time->Nanoseconds = (int64_t)(g_host.ClockNs % UINT64_C(1000000000));
    return OS_EOK;
}

int
usched_job_sleep_us(uint64_t microseconds)
{
    (void)microseconds;
    return 0;
}

uuid_t
OSServiceGetSysLog(void)
{
    (void)__Record(HostSysLogLookup, 0);
    return g_host.SysLogId;
}

gracht_client_t*
GetGrachtClient(void)
{
    return NULL;
}

int
sys_log_inhibit(gracht_client_t* client, struct gracht_message_context* context)
{
    (void)client;
    (void)context;
    return __Record(HostSysLogInhibit, 0) == OS_EOK ? 0 : -1;
}

int
gracht_client_await(gracht_client_t* client, struct gracht_message_context* context, unsigned int flags)
{
    (void)client;
    (void)context;
    (void)flags;
    return __Record(HostSysLogAwait, 0) == OS_EOK ? 0 : -1;
}

int
sys_log_inhibit_result(gracht_client_t* client, struct gracht_message_context* context, oserr_t* resultOut)
{
    (void)client;
    (void)context;
    if (__Record(HostSysLogInhibitResult, 0) != OS_EOK) {
        return -1;
    }
    *resultOut = g_host.InhibitResult;
    return 0;
}

int
sys_log_uninhibit(gracht_client_t* client, struct gracht_message_context* context)
{
    (void)client;
    (void)context;
    return __Record(HostSysLogUninhibit, 0) == OS_EOK ? 0 : -1;
}

/////////////////////////////////////////////////////////////////////////////
// libddk: device stages, resources, register windows and firmware requests.

oserr_t
DeviceSetStage(uuid_t device, enum DeviceStage stage)
{
    int     slot = __NodeSlot(device);
    oserr_t status;

    if (slot < 0) {
        return OS_ENOENT;
    }
    if (stage == DevicePrepare) {
        status = __Record(HostSetStagePrepare, device);
        if (status == OS_EOK) {
            g_host.NodeStages[slot] = __NodePrepared;
            g_host.PreparedCounts[slot]++;
        }
        return status;
    }
    if (stage == DeviceStart) {
        status = __Record(HostSetStageStart, device);
        if (status != OS_EOK) {
            return status;
        }
        if (g_host.NodeStages[slot] != __NodePrepared) {
            return OS_EBUSY;
        }
        return g_host.Dma == __DmaOpen ? OS_EOK : OS_ECANCELLED;
    }

    status = __Record(HostSetStageStop, device);
    if (status != OS_EOK) {
        return status;
    }
    // deviced's __StageCheckIdle.
    if (slot == BcmDisplayNodeHvs && g_host.Dma == __DmaOpen) {
        return OS_EBUSY;
    }
    if (slot == BcmDisplayNodePixelValve && g_host.Line != __LineUnused) {
        return OS_EBUSY;
    }
    g_host.NodeStages[slot] = __NodeStopped;
    return OS_EOK;
}

oserr_t
DeviceGetResources(uuid_t device, struct DeviceResources* resources)
{
    oserr_t status;
    int     slot = __NodeSlot(device);

    status = __Record(HostGetResources, device);
    if (status != OS_EOK) {
        return status;
    }
    memset(resources, 0, sizeof(*resources));
    resources->Count = slot == BcmDisplayNodeHdmi0 ? 10U : 1U;
    for (uint32_t i = 0; i < resources->Count; i++) {
        resources->Registers[i].Type = DeviceIoMemoryBased;
        resources->Registers[i].Access.Memory.PhysicalBase = device * 0x100000U + i * 0x1000U;
        resources->Registers[i].Access.Memory.Length = slot == BcmDisplayNodeHvs ? 0x20000U : 0x1000U;
    }
    return OS_EOK;
}

oserr_t
DeviceIoAcquire(DeviceIo_t* ioSpace)
{
    oserr_t status;

    status = __Record(HostIoAcquire, ioSpace->Access.Memory.PhysicalBase);
    if (status != OS_EOK) {
        return status;
    }
    ioSpace->Access.Memory.VirtualBase = ioSpace->Access.Memory.PhysicalBase;
    return OS_EOK;
}

oserr_t
DeviceIoRelease(DeviceIo_t* ioSpace)
{
    oserr_t status;

    status = __Record(HostIoRelease, ioSpace->Access.Memory.PhysicalBase);
    if (status != OS_EOK) {
        return status;
    }
    ioSpace->Access.Memory.VirtualBase = 0;
    return OS_EOK;
}

size_t
DeviceIoRead(DeviceIo_t* ioSpace, size_t offset, size_t length)
{
    (void)ioSpace;
    (void)offset;
    (void)length;
    return 0;
}

oserr_t
DeviceIoWrite(DeviceIo_t* ioSpace, size_t offset, size_t value, size_t length)
{
    (void)ioSpace;
    (void)offset;
    (void)value;
    (void)length;
    return OS_EOK;
}

oserr_t
DeviceClockSetMinRate(uuid_t device, uint32_t index, uint64_t hz, uint64_t* actualHz)
{
    (void)device;
    (void)index;
    *actualHz = hz;
    return OS_EOK;
}

oserr_t
DeviceReset(uuid_t device)
{
    (void)device;
    return OS_EOK;
}

oserr_t
DeviceDisplayStopFirmware(uuid_t device)
{
    return __Record(HostStopFirmware, device);
}

/////////////////////////////////////////////////////////////////////////////
// libddk: DMA and interrupts.

oserr_t
DMAOpen(uuid_t device, uint64_t addressLimit, struct DMAContext** contextOut)
{
    oserr_t status;

    (void)addressLimit;
    status = __Record(HostDmaOpen, device);
    if (status != OS_EOK) {
        *contextOut = NULL;
        return status;
    }
    g_host.Dma = __DmaOpen;
    *contextOut = &g_dmaContext;
    return OS_EOK;
}

oserr_t
DMAClose(struct DMAContext** context)
{
    oserr_t status;

    status = __Record(HostDmaClose, 0);
    if (status != OS_EOK) {
        return status;
    }
    g_host.Dma = __DmaClosed;
    *context = NULL;
    return OS_EOK;
}

void
DeviceInterruptInitialize(DeviceInterrupt_t* interrupt, Device_t* device)
{
    memset(interrupt, 0, sizeof(*interrupt));
    interrupt->DeviceId = device->Id;
}

oserr_t
DeviceInterruptSelectSource(DeviceInterrupt_t* interrupt, uint32_t index)
{
    (void)interrupt;
    (void)index;
    return __Record(HostInterruptSelect, 0);
}

oserr_t
DeviceInterruptAllocate(DeviceInterrupt_t* interrupt, uint32_t min, uint32_t optimal, uint32_t* countOut)
{
    oserr_t status;

    (void)interrupt;
    (void)min;
    (void)optimal;
    status = __Record(HostInterruptAllocate, 0);
    if (status != OS_EOK) {
        *countOut = 0;
        return status;
    }
    g_host.Line = __LineReserved;
    *countOut = 1U;
    return OS_EOK;
}

oserr_t
DeviceInterruptSetDescriptor(DeviceInterrupt_t* interrupt, uint32_t index, int descriptor)
{
    (void)interrupt;
    (void)index;
    (void)descriptor;
    return __Record(HostInterruptSetDescriptor, 0);
}

oserr_t
DeviceInterruptSetHandler(DeviceInterrupt_t* interrupt, uint32_t index, InterruptHandler_t handler)
{
    (void)interrupt;
    (void)index;
    (void)handler;
    return __Record(HostInterruptSetHandler, 0);
}

oserr_t
DeviceInterruptAddIoResource(DeviceInterrupt_t* interrupt, uint32_t index, DeviceIo_t* ioSpace)
{
    (void)interrupt;
    (void)index;
    return __Record(HostInterruptAddIo, ioSpace->Access.Memory.PhysicalBase);
}

oserr_t
DeviceInterruptAddMemoryResource(
    DeviceInterrupt_t* interrupt,
    uint32_t           index,
    uintptr_t          address,
    size_t             length,
    unsigned int       flags)
{
    (void)interrupt;
    (void)index;
    (void)address;
    (void)length;
    (void)flags;
    return __Record(HostInterruptAddMemory, 0);
}

oserr_t
DeviceInterruptEnable(DeviceInterrupt_t* interrupt)
{
    oserr_t status;

    (void)interrupt;
    status = __Record(HostInterruptEnable, 0);
    if (status != OS_EOK) {
        return status;
    }
    g_host.Line = __LineEnabled;
    return OS_EOK;
}

oserr_t
DeviceInterruptDestroy(DeviceInterrupt_t* interrupt)
{
    oserr_t status;

    (void)interrupt;
    status = __Record(HostInterruptDestroy, 0);
    if (status != OS_EOK) {
        return status;
    }
    g_host.Line = __LineUnused;
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// storage.c

oserr_t
BcmDisplayStorageSelectBacking(struct DMAContext* dma, enum BcmDisplayImageBacking* backingOut)
{
    oserr_t status;

    (void)dma;
    status = __Record(HostSelectBacking, 0);
    if (status != OS_EOK) {
        return status;
    }
    *backingOut = BcmDisplayBackingContiguous;
    return OS_EOK;
}

oserr_t
BcmDisplayStorageCreate(
    struct DMAContext*          dma,
    enum BcmDisplayImageBacking backing,
    uint64_t                    size,
    uint64_t                    receiver,
    struct DisplayImageStorage* storageOut)
{
    (void)dma;
    (void)backing;
    (void)size;
    (void)receiver;
    (void)storageOut;
    return OS_ENOTSUPPORTED;
}

oserr_t
BcmDisplayStorageDestroy(struct BcmDisplayImage* image)
{
    (void)image;
    return OS_EOK;
}

oserr_t
BcmDisplayStorageBeginUse(struct BcmDisplayImage* image, struct DMAUse* use)
{
    (void)image;
    (void)use;
    return __Record(HostStorageBeginUse, 0);
}

oserr_t
BcmDisplayStorageEndUse(struct DMAUse* use)
{
    (void)use;
    return __Record(HostStorageEndUse, 0);
}

/////////////////////////////////////////////////////////////////////////////
// display-common

static oserr_t
__AllowControl(void* context, const struct DisplayCaller* caller)
{
    (void)context;
    (void)caller;
    return OS_EOK;
}

static const struct DisplayControlCheck g_controlCheck = { .Check = __AllowControl, .Context = NULL };

const struct DisplayControlCheck*
DisplayCapabilityControlCheck(void)
{
    return &g_controlCheck;
}

const struct DisplayEventOps*
DisplayProtocolEvents(void)
{
    return NULL;
}

oserr_t
DisplayServiceCreate(
    const struct DisplayDeviceInfo*   info,
    const struct DisplayBackend*      backend,
    const struct DisplayControlCheck* control,
    const struct DisplayEventOps*     events,
    struct DisplayService**           serviceOut)
{
    (void)info;
    (void)control;
    (void)events;
    g_host.Backend = *backend;
    *serviceOut = (struct DisplayService*)&g_displayService;
    return OS_EOK;
}

oserr_t
DisplayServiceDestroy(struct DisplayService* service)
{
    (void)service;
    return OS_EOK;
}

oserr_t
DisplayProtocolAttach(gracht_server_t* server, struct DisplayService* service, DisplayAuthenticateFn authenticate)
{
    (void)server;
    (void)service;
    (void)authenticate;
    return OS_EOK;
}

oserr_t
DisplayProtocolDetach(gracht_server_t* server)
{
    (void)server;
    return OS_EOK;
}

oserr_t
DisplayServiceListTaken(struct DisplayService* service, uint32_t output, uint64_t sequence, uint64_t time)
{
    (void)service;
    (void)output;
    (void)time;
    return __Record(HostListTaken, sequence);
}

oserr_t
DisplayServiceCollect(struct DisplayService* service)
{
    (void)service;
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// Hardware backend stand-in.

static oserr_t
__HwProbe(struct BcmDisplayHw* hw, enum BcmDisplayScalerStepping* steppingOut)
{
    (void)hw;
    *steppingOut = BcmDisplaySteppingHvs5;
    return __Record(HostHwProbe, 0);
}

static oserr_t
__HwDisableBootPipeline(struct BcmDisplayHw* hw)
{
    (void)hw;
    return __Record(HostHwDisableBootPipeline, 0);
}

static oserr_t
__HwInitScaler(struct BcmDisplayHw* hw)
{
    (void)hw;
    return __Record(HostHwInitScaler, 0);
}

static oserr_t
__HwEnableOutput(struct BcmDisplayHw* hw, const struct BcmDisplayPlane* plane, uint32_t* slotOut)
{
    oserr_t status;

    (void)plane;
    status = __Record(HostHwEnableOutput, 0);
    if (status != OS_EOK) {
        return status;
    }
    hw->OutputState = BcmDisplayOutputOn;
    *slotOut = (hw->NextSlotIndex & 1U) == 0 ? BCM_DISPLAY_DLIST_SLOT_0 : BCM_DISPLAY_DLIST_SLOT_1;
    hw->NextSlotIndex ^= 1U;
    return OS_EOK;
}

static oserr_t
__HwPresent(struct BcmDisplayHw* hw, const struct BcmDisplayPlane* plane, uint32_t* slotOut)
{
    oserr_t status;

    (void)plane;
    status = __Record(HostHwPresent, 0);
    if (status != OS_EOK) {
        return status;
    }
    *slotOut = (hw->NextSlotIndex & 1U) == 0 ? BCM_DISPLAY_DLIST_SLOT_0 : BCM_DISPLAY_DLIST_SLOT_1;
    hw->NextSlotIndex ^= 1U;
    return OS_EOK;
}

static oserr_t
__HwDisableOutput(struct BcmDisplayHw* hw)
{
    oserr_t status;

    status = __Record(HostHwDisableOutput, 0);
    if (status != OS_EOK) {
        return status;
    }
    hw->OutputState = BcmDisplayOutputOff;
    return OS_EOK;
}

static oserr_t
__HwReadActiveList(struct BcmDisplayHw* hw, uint32_t* listStartOut)
{
    oserr_t status;

    (void)hw;
    status = __Record(HostHwReadActiveList, 0);
    if (status != OS_EOK) {
        return status;
    }
    *listStartOut = g_host.ActiveList;
    return OS_EOK;
}

static oserr_t
__HwDumpState(struct BcmDisplayHw* hw, struct BcmDisplayHwState* stateOut)
{
    oserr_t status;

    (void)hw;
    status = __Record(HostHwDumpState, 0);
    if (status != OS_EOK) {
        return status;
    }
    *stateOut = (struct BcmDisplayHwState) {
        .ScalerChannelControl = 0x87800438U,
        .ScalerChannelStatus = 0x20000000U,
        .ScalerListHead = BCM_DISPLAY_DLIST_SLOT_0,
        .ScalerActiveList = g_host.ActiveList,
        .PvControl = 0x07174001U,
        .PvVControl = 0x00000003U,
        .PvIntStatus = 0x00000080U,
        .HdmiScheduler = 0x00008021U,
        .HdmiFifo = 0x00000041U
    };
    g_host.DumpCount++;
    snprintf(stateOut->Moving, sizeof(stateOut->Moving), "HVS line %u", g_host.DumpCount);
    snprintf(stateOut->Feed, sizeof(stateOut->Feed), "PV2 from channel 0");
    snprintf(stateOut->Encoder, sizeof(stateOut->Encoder), "hotplug connected");
    return OS_EOK;
}

static void
__HwAckFrameInterrupt(struct BcmDisplayHw* hw)
{
    (void)hw;
}

static void
__HwDestroy(struct BcmDisplayHw* hw)
{
    (void)__Record(HostHwDestroy, 0);
    free(hw);
    g_host.Hw = NULL;
}

static const struct BcmDisplayHwOps g_hwOps = {
    .ProbeScaler = __HwProbe,
    .DisableBootPipeline = __HwDisableBootPipeline,
    .InitScaler = __HwInitScaler,
    .EnableOutput = __HwEnableOutput,
    .Present = __HwPresent,
    .DisableOutput = __HwDisableOutput,
    .ReadActiveList = __HwReadActiveList,
    .DumpState = __HwDumpState,
    .AckFrameInterrupt = __HwAckFrameInterrupt,
    .Destroy = __HwDestroy
};

static oserr_t
__HwCreate(const struct BcmDisplayHwConfig* config, enum BcmDisplaySoC soc, struct BcmDisplayHw** hwOut)
{
    struct BcmDisplayHw* hw;
    oserr_t              status;

    status = __Record(HostHwCreate, 0);
    if (status != OS_EOK) {
        return status;
    }
    hw = calloc(1, sizeof(*hw));
    hw->Ops = &g_hwOps;
    hw->SoC = soc;
    hw->OutputState = BcmDisplayOutputOff;
    hw->Config = *config;
    g_host.Hw = hw;
    *hwOut = hw;
    return OS_EOK;
}

oserr_t
BcmDisplayBcm2711Create(const struct BcmDisplayHwConfig* config, struct BcmDisplayHw** hwOut)
{
    return __HwCreate(config, BcmDisplaySoCBcm2711, hwOut);
}

oserr_t
BcmDisplayBcm2712Create(const struct BcmDisplayHwConfig* config, struct BcmDisplayHw** hwOut)
{
    return __HwCreate(config, BcmDisplaySoCBcm2712, hwOut);
}

// The fixed mode table of hardware/common/mode.c, which service.c reads.
const struct BcmDisplayTiming*
BcmDisplayFixedMode1080p60(void)
{
    static const struct BcmDisplayTiming mode = {
        .HActive = 1920U,
        .VActive = 1080U,
        .RefreshMillihertz = 60000U
    };
    return &mode;
}
