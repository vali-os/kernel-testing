/**
 * Copyright 2026, Philip Meulengracht
 *
 * Host stand-ins for the calls of the bcm-display module (module_host.h).
 */

#include <assert.h>
#include <ctt_graphics_service_client.h>
#include <ddk/devices/clock.h>
#include <ddk/devices/display.h>
#include <ddk/devices/resources.h>
#include <ddk/request-wait.h>
#include <errno.h>
#include <gracht/client.h>
#include <gracht/link/vali.h>
#include <internal/_tls.h>
#include <internal/_utils.h>
#include <limits.h>
#include <os/convert/grants.h>
#include <os/futex.h>
#include <os/grants.h>
#include <os/handle.h>
#include <os/notification_queue.h>
#include <os/services/lookup.h>
#include <os/shm.h>
#include <os/syslog.h>
#include <os/time.h>
#include <os/usched/job.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys_device_service_client.h>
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

// Whether the deviced stand-in sends its events to the module.
enum __DeviceEventsState {
    __DeviceEventsLost = 0,
    __DeviceEventsSent
};

// Whether the graphics service stand-in has a session of the module.
enum __GraphicsSession {
    __GraphicsSessionNone = 0,
    __GraphicsSessionOpen
};

// How far the pixel valve interrupt line is set up.
enum __LineState {
    __LineUnused = 0,
    __LineReserved,
    __LineEnabled
};

// Resources the handle service stand-in can hold.
#define __HOST_RESOURCES 64U

// The IDs of the handle service stand-in: the cleanup queue, the
// registration, the first resource and the first token. Each resource and
// token adds its index.
#define __HOST_QUEUE_ID        7100U
#define __HOST_REGISTRATION_ID 7200U
#define __HOST_RESOURCE_BASE   7300U
#define __HOST_TOKEN_BASE      7600U

// Whether the cleanup queue holds a wakeup.
enum __QueueWakeup {
    __QueueQuiet = 0,
    __QueuePosted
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
    struct BcmDisplayOutputMode EnableMode;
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

    // Render sources and the worker report.
    struct BcmDisplayDevice* Device;
    struct usched_mtx        ModuleLock;
    enum __DeviceEventsState DeviceEvents;
    uuid_t                   GraphicsDeviceId;
    uuid_t                   GraphicsDriverId;
    enum __GraphicsSession   GraphicsSession;
    uint64_t                 GraphicsGeneration;
    enum ModuleHostTokenState GraphicsToken;
    bool                     BadSessionToken;
    uint32_t                 GraphicsHandles;
    oserr_t                  OpenAnswer;
    oserr_t                  OpenProgressAnswer;
    oserr_t                  CloseAnswer;
    uint64_t                 OpenProgressGeneration;
    uint32_t                 RecordLength;
    GraphicsProgressRecord_t Record;
    uint32_t                 RecordAttachments;
    oserr_t                  DoneAnswer;
    struct ModuleHostReport  Report;
    uint32_t                 WaitFaults;
    enum ModuleHostCall      StopCall;
    enum ModuleHostCall      DropDisplayCall;
    bool                     RecordAddressless;
    bool                     GiveOnProgress;
    bool                     Waiting;
    struct DisplayRenderWait Held;
    bool                     HeldSet;

    // The handle service of the session handles and the kernel behind it.
    struct DisplaySessionHandleOps Handles;
    enum ModuleHostObjectState     Queue;
    enum ModuleHostObjectState     Registration;
    enum __QueueWakeup             Wakeup;
    struct ModuleHostResource      Resources[__HOST_RESOURCES];
    uint32_t                       ResourceCount;
    uuid_t                         Pending[__HOST_RESOURCES];
    uint32_t                       PendingCount;
    void                           (*QueueAction)(void* context);
    void*                          QueueActionContext;
    void                           (*ReadAction)(void* context);
    void*                          ReadActionContext;
    oserr_t                        HandleClosedAnswer;
    uint32_t                       HandleFaults;
    uint32_t                       Sleeps;

    // The futex.
    enum ModuleHostFutexEnd    FutexEnd;
    oserr_t                    FutexFailure;
    void                       (*FutexAction)(void* context);
    void*                      FutexActionContext;
    const void*                FutexQueued;
    int                        FutexQueuedFlags;
    bool                       FutexWoken;
    struct ModuleHostFutexWait LastFutexWait;
};

struct DMAContext {
    uint32_t Flags;
};

static struct __Host          g_host;
static struct DMAContext      g_dmaContext;
static int                    g_displayService;
static OSAsyncContext_t       g_asyncContext;
static struct thread_storage  g_tls = { .async_context = &g_asyncContext };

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
    if (g_host.StopCall == call) {
        g_host.StopCall = HostCallKinds;
        BcmDisplayRenderStop(g_host.Device);
    }
    if (g_host.DropDisplayCall == call) {
        g_host.DropDisplayCall = HostCallKinds;
        g_host.Device->Display = NULL;
    }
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
    g_host.StopCall = HostCallKinds;
    g_host.DropDisplayCall = HostCallKinds;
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
    g_host.Sleeps++;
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
BcmDisplayStorageShare(struct BcmDisplayImage* image, GrantToken_t* tokenOut)
{
    oserr_t status;

    status = __Record(HostStorageShare, (uint64_t)(uintptr_t)image);
    if (status != OS_EOK) {
        return status;
    }
    memset(tokenOut, 0, sizeof(*tokenOut));
    tokenOut->ControlHandleID = 404U;
    tokenOut->ExportGlobalHandleID = 404U;
    return OS_EOK;
}

oserr_t
BcmDisplayStorageUnshare(const GrantToken_t* token)
{
    return __Record(HostStorageUnshare, token->ControlHandleID);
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
    const struct DisplayDeviceInfo*       info,
    const struct DisplayBackend*          backend,
    const struct DisplayControlCheck*     control,
    const struct DisplaySessionHandleOps* handles,
    const struct DisplayEventOps*         events,
    struct DisplayService**               serviceOut)
{
    (void)info;
    (void)control;
    (void)events;
    g_host.Backend = *backend;
    g_host.Handles = *handles;
    *serviceOut = (struct DisplayService*)&g_displayService;
    return OS_EOK;
}

oserr_t
DisplayServiceSessionHandleClosed(struct DisplayService* service, uuid_t resourceId)
{
    oserr_t status;

    (void)service;
    if (g_host.ModuleLock.references == 0) {
        g_host.HandleFaults++;
    }
    status = __Record(HostSessionHandleClosed, resourceId);
    if (status != OS_EOK) {
        return status;
    }
    return g_host.HandleClosedAnswer;
}

const struct DisplaySessionHandleOps*
ModuleHostDisplayHandles(void)
{
    return &g_host.Handles;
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
__HwEnableOutput(
    struct BcmDisplayHw*               hw,
    const struct BcmDisplayOutputMode* mode,
    const struct BcmDisplayPlane*      plane,
    uint32_t*                          slotOut)
{
    oserr_t status;

    // The plane must have the size of the mode.
    assert(plane->Width == mode->Timing.HActive && plane->Height == mode->Timing.VActive);
    g_host.EnableMode = *mode;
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

const struct BcmDisplayOutputMode*
ModuleHostEnableMode(void)
{
    return &g_host.EnableMode;
}

/////////////////////////////////////////////////////////////////////////////
// Render sources: test controls.

// The session reference the graphics service stand-in hands out.
#define __SESSION_DEVICE_GENERATION 5U
#define __SESSION_SLOT              1U

// The first export ID of the session tokens of the graphics service, and the
// first ID of the handles their imports give. Each session adds its
// generation.
#define __GRAPHICS_TOKEN_BASE  7800U
#define __GRAPHICS_HANDLE_BASE 7900U

// The export ID of the record token open_progress gives.
#define __RECORD_EXPORT_ID 900U

void
ModuleHostRenderReset(struct BcmDisplayDevice* device)
{
    g_host.Device = device;
    usched_mtx_init(&g_host.ModuleLock, USCHED_MUTEX_PLAIN);
    g_host.DeviceEvents = __DeviceEventsLost;
    g_host.GraphicsDeviceId = 300U;
    g_host.GraphicsDriverId = 301U;
    g_host.OpenAnswer = OS_EOK;
    g_host.OpenProgressAnswer = OS_EOK;
    g_host.CloseAnswer = OS_EOK;
    g_host.OpenProgressGeneration = 7U;
    g_host.RecordLength = 4096U;
    memset(&g_host.Record, 0, sizeof(g_host.Record));
    g_host.Record.Version = GRAPHICS_PROGRESS_RECORD_VERSION;
    g_host.Record.SessionGeneration = 7U;
    atomic_store(&g_host.Record.State, GraphicsProgressOpen);
    g_host.DoneAnswer = OS_EOK;
    g_host.FutexEnd = HostFutexServiceWake;
    device->ModuleLock = &g_host.ModuleLock;
    BcmDisplayRenderInitialize(device);
    BcmDisplayRenderWaitInitialize(device);
}

void
ModuleHostSetGraphicsDevice(uuid_t deviceId, uuid_t driverId)
{
    g_host.GraphicsDeviceId = deviceId;
    g_host.GraphicsDriverId = driverId;
}

void
ModuleHostSetGraphicsAnswer(enum ModuleHostCall call, oserr_t status)
{
    if (call == HostGraphicsOpen) {
        g_host.OpenAnswer = status;
    } else if (call == HostGraphicsOpenProgress) {
        g_host.OpenProgressAnswer = status;
    } else {
        g_host.CloseAnswer = status;
    }
}

void
ModuleHostRestartGraphics(void)
{
    g_host.GraphicsSession = __GraphicsSessionNone;
}

void
ModuleHostSetBadSessionToken(void)
{
    g_host.BadSessionToken = true;
}

uint32_t
ModuleHostGraphicsHandles(void)
{
    return g_host.GraphicsHandles;
}

void
ModuleHostSetOpenProgressGeneration(uint64_t generation)
{
    g_host.OpenProgressGeneration = generation;
}

void
ModuleHostSetRecordLength(uint32_t length)
{
    g_host.RecordLength = length;
}

GraphicsProgressRecord_t*
ModuleHostRecord(void)
{
    return &g_host.Record;
}

uint32_t
ModuleHostRecordAttachments(void)
{
    return g_host.RecordAttachments;
}

void
ModuleHostSetDoneAnswer(oserr_t status)
{
    g_host.DoneAnswer = status;
}

const struct ModuleHostReport*
ModuleHostLastReport(void)
{
    return &g_host.Report;
}

uint32_t
ModuleHostWaitFaults(void)
{
    return g_host.WaitFaults;
}

void
ModuleHostStopDuring(enum ModuleHostCall call)
{
    g_host.StopCall = call;
}

void
ModuleHostDropDisplayDuring(enum ModuleHostCall call)
{
    g_host.DropDisplayCall = call;
}

void
ModuleHostSetRecordAddressless(void)
{
    g_host.RecordAddressless = true;
}

void
ModuleHostGiveOnProgress(void)
{
    g_host.GiveOnProgress = true;
}

void
ModuleHostSetWaiting(bool waiting)
{
    g_host.Waiting = waiting;
    g_host.HeldSet = false;
}

void
ModuleHostSetHeld(void* source, uint32_t changes, uint64_t deadline)
{
    g_host.Waiting = true;
    g_host.HeldSet = true;
    g_host.Held.Source = source;
    g_host.Held.Changes = changes;
    g_host.Held.Deadline = deadline;
}

void
ModuleHostSetFutexEnd(enum ModuleHostFutexEnd end, oserr_t failure)
{
    g_host.FutexEnd = end;
    g_host.FutexFailure = failure;
}

void
ModuleHostDuringFutexWait(void (*action)(void* context), void* context)
{
    g_host.FutexAction = action;
    g_host.FutexActionContext = context;
}

const struct ModuleHostFutexWait*
ModuleHostLastFutexWait(void)
{
    return &g_host.LastFutexWait;
}

GrantToken_t
ModuleHostSharedToken(uuid_t exportId)
{
    GrantToken_t token = { 0 };

    token.Version = GRANT_TOKEN_VERSION;
    token.ControlHandleID = exportId;
    token.ExportGlobalHandleID = exportId;
    token.Options.ResourceType = GrantTokenResourceTypeSHM;
    token.Options.TargetType = GrantTokenTargetTypeAny;
    token.Options.TargetGlobalHandleID = UUID_INVALID;
    token.Options.Scope = GrantTokenScopeRead | GrantTokenScopeWrite;
    token.Options.Data.SHM.Offset = 0;
    token.Options.Data.SHM.Length = 8294400U;
    return token;
}

/////////////////////////////////////////////////////////////////////////////
// Render sources: usched.

void
usched_mtx_init(struct usched_mtx* mutex, int type)
{
    memset(mutex, 0, sizeof(*mutex));
    mutex->type = type;
}

void
usched_mtx_lock(struct usched_mtx* mutex)
{
    if (mutex->references != 0) {
        printf("module_host: a held usched mutex was locked again, which waits for ever\n");
        abort();
    }
    mutex->references++;
}

void
usched_mtx_unlock(struct usched_mtx* mutex)
{
    assert(mutex->references == 1);
    mutex->references--;
}

void
usched_cnd_init(struct usched_cnd* condition)
{
    memset(condition, 0, sizeof(*condition));
}

void
usched_cnd_wait(struct usched_cnd* condition, struct usched_mtx* mutex)
{
    (void)condition;
    (void)mutex;
    printf("module_host: usched_cnd_wait would wait for ever\n");
    abort();
}

int
usched_cnd_timedwait(struct usched_cnd* condition, struct usched_mtx* mutex, const struct timespec* until)
{
    (void)condition;
    (void)until;
    assert(mutex->references == 1);
    if (g_host.ModuleLock.references != 0) {
        g_host.WaitFaults++;
    }
    (void)__Record(HostSetupWait, 0);
    return -1;
}

void
usched_cnd_notify_one(struct usched_cnd* condition)
{
    (void)condition;
}

void
usched_cnd_notify_all(struct usched_cnd* condition)
{
    (void)condition;
}

/////////////////////////////////////////////////////////////////////////////
// Render sources: deviced and the graphics service.

static uuid_t
__Destination(struct gracht_message_context* context)
{
    return ((struct vali_link_message*)context)->address.Data.GlobalHandleID;
}

uuid_t
OSServiceGetDevice(void)
{
    return MODULE_HOST_DEVICED_ID;
}

int
sys_device_subscribe(gracht_client_t* client, struct gracht_message_context* context)
{
    (void)client;
    if (__Record(HostDeviceSubscribe, __Destination(context)) != OS_EOK) {
        return -1;
    }
    g_host.DeviceEvents = __DeviceEventsSent;
    return 0;
}

int
sys_device_get_devices_by_protocol(gracht_client_t* client, struct gracht_message_context* context,
                                   const uint16_t protocolId)
{
    (void)client;
    if (__Record(HostDeviceLookup, __Destination(context)) != OS_EOK) {
        return -1;
    }

    // deviced knows only a client that subscribed. Its events for any other
    // client are lost, and the question itself still succeeds.
    if (g_host.DeviceEvents != __DeviceEventsSent || g_host.GraphicsDeviceId == UUID_INVALID) {
        return 0;
    }

    // deviced names every device of the protocol, the wanted one last.
    BcmDisplayRenderDeviceFound(g_host.Device, g_host.GraphicsDeviceId + 50U, g_host.GraphicsDriverId + 50U,
                                protocolId);
    BcmDisplayRenderDeviceFound(g_host.Device, g_host.GraphicsDeviceId, g_host.GraphicsDriverId, protocolId);
    return 0;
}

int
gracht_client_await_timeout(gracht_client_t* client, struct gracht_message_context* context, unsigned int flags,
                            uint32_t timeoutMs)
{
    (void)client;
    (void)context;
    if (!(flags & GRACHT_AWAIT_ASYNC) || timeoutMs == 0) {
        g_host.WaitFaults++;
    }
    if (g_host.ModuleLock.references != 0 ||
        (g_host.Device != NULL && g_host.Device->Render.Lock.references != 0)) {
        g_host.WaitFaults++;
    }
    if (__Record(HostGraphicsAwait, 0) != OS_EOK) {
        errno = ETIMEDOUT;
        return -1;
    }
    return 0;
}

void
RequestAbandon(struct gracht_message_context* context, const char* request)
{
    (void)request;
    (void)__Record(HostRequestAbandon, __Destination(context));
}

int
ctt_graphics_open(gracht_client_t* client, struct gracht_message_context* context, const uuid_t DeviceId,
                  const uint32_t Version, const uint64_t RequiredFeatures)
{
    (void)client;
    assert(DeviceId == g_host.GraphicsDeviceId);
    assert(Version == 2U && RequiredFeatures == (UINT64_C(1) << 4));
    return __Record(HostGraphicsOpen, __Destination(context)) == OS_EOK ? 0 : -1;
}

// The token of the current session of the graphics service, as its module
// makes it for the security group of the display module.
static GrantToken_t
__GraphicsSessionToken(void)
{
    GrantToken_t token = { 0 };

    token.Version = GRANT_TOKEN_VERSION;
    token.ExportGlobalHandleID = __GRAPHICS_TOKEN_BASE + (uuid_t)g_host.GraphicsGeneration;
    token.ControlHandleID = token.ExportGlobalHandleID;
    token.Options.ResourceType = GrantTokenResourceTypeProvider;
    token.Options.TargetType = GrantTokenTargetTypeSpecific;
    token.Options.TargetGlobalHandleID = 0x5500U;
    token.Options.Flags = GrantTokenFlagsSingleUse;
    memset(token.Secret, 0x33, sizeof(token.Secret));
    return token;
}

int
ctt_graphics_open_result(gracht_client_t* client, struct gracht_message_context* context, oserr_t* Status_out,
                         struct ctt_graphicssessionref* Session_out, struct sys_grant_token* Token_out)
{
    GrantToken_t token;

    (void)client;
    if (__Record(HostGraphicsOpenResult, __Destination(context)) != OS_EOK) {
        return -1;
    }
    *Status_out = g_host.OpenAnswer;
    memset(Session_out, 0, sizeof(*Session_out));
    memset(Token_out, 0, sizeof(*Token_out));
    if (g_host.OpenAnswer == OS_EOK) {
        if (g_host.GraphicsSession == __GraphicsSessionNone) {
            g_host.GraphicsSession = __GraphicsSessionOpen;
            g_host.GraphicsGeneration++;
            g_host.GraphicsToken = HostTokenActive;
        }
        token = __GraphicsSessionToken();
        assert(__ToSysGrantToken(&token, Token_out) == OS_EOK);
        if (g_host.BadSessionToken) {
            g_host.BadSessionToken = false;
            Token_out->version++;
        }
        Session_out->DeviceGeneration = __SESSION_DEVICE_GENERATION;
        Session_out->Slot = __SESSION_SLOT;
        Session_out->Generation = g_host.GraphicsGeneration;
    }
    return 0;
}

oserr_t
OSHandleImport(const GrantToken_t* token, OSHandle_t* handleOut)
{
    GrantToken_t expected = __GraphicsSessionToken();
    oserr_t      status;

    status = __Record(HostGraphicsHandleImport, token->ExportGlobalHandleID);
    if (status != OS_EOK) {
        return status;
    }

    // GrantTokenImport: the record and every field, then the status. A
    // session that ended took its token with it.
    if (g_host.GraphicsSession != __GraphicsSessionOpen || token->Version != expected.Version ||
        token->ExportGlobalHandleID != expected.ExportGlobalHandleID ||
        token->ControlHandleID != expected.ControlHandleID ||
        memcmp(&token->Options, &expected.Options, sizeof(expected.Options)) != 0 ||
        memcmp(token->Secret, expected.Secret, sizeof(expected.Secret)) != 0) {
        return OS_EINVALPARAMS;
    }
    if (g_host.GraphicsToken != HostTokenActive) {
        return OS_ECANCELLED;
    }
    g_host.GraphicsToken = HostTokenUsed;
    g_host.GraphicsHandles++;
    memset(handleOut, 0, sizeof(*handleOut));
    handleOut->ID = __GRAPHICS_HANDLE_BASE + (uuid_t)g_host.GraphicsGeneration;
    handleOut->Type = OSHANDLE_NULL;
    return OS_EOK;
}

static void
__CheckSession(const struct ctt_graphicssessionref* Session)
{
    assert(Session->DeviceGeneration == __SESSION_DEVICE_GENERATION);
    assert(Session->Slot == __SESSION_SLOT);
    assert(g_host.GraphicsSession == __GraphicsSessionOpen);
    assert(Session->Generation == g_host.GraphicsGeneration);
}

int
ctt_graphics_open_progress(gracht_client_t* client, struct gracht_message_context* context,
                           const struct ctt_graphicssessionref* Session, const struct sys_grant_token* ImageToken)
{
    GrantToken_t token;

    (void)client;
    __CheckSession(Session);
    assert(__FromSysGrantToken(ImageToken, &token) == OS_EOK);
    return __Record(HostGraphicsOpenProgress, token.ExportGlobalHandleID) == OS_EOK ? 0 : -1;
}

int
ctt_graphics_open_progress_result(gracht_client_t* client, struct gracht_message_context* context,
                                  oserr_t* Status_out, struct sys_grant_token* Record_out,
                                  uint64_t* SessionGeneration_out)
{
    GrantToken_t token = { 0 };

    (void)client;
    if (__Record(HostGraphicsOpenProgressResult, __Destination(context)) != OS_EOK) {
        return -1;
    }
    *Status_out = g_host.OpenProgressAnswer;
    memset(Record_out, 0, sizeof(*Record_out));
    *SessionGeneration_out = 0;
    if (g_host.OpenProgressAnswer != OS_EOK) {
        return 0;
    }

    // The record token is bound to the caller's group and allows reading.
    token.Version = GRANT_TOKEN_VERSION;
    token.ControlHandleID = __RECORD_EXPORT_ID;
    token.ExportGlobalHandleID = __RECORD_EXPORT_ID;
    token.Options.ResourceType = GrantTokenResourceTypeSHM;
    token.Options.TargetType = GrantTokenTargetTypeSpecific;
    token.Options.TargetGlobalHandleID = 0x5500U;
    token.Options.Scope = GrantTokenScopeRead;
    token.Options.Data.SHM.Length = g_host.RecordLength;
    assert(__ToSysGrantToken(&token, Record_out) == OS_EOK);
    *SessionGeneration_out = g_host.OpenProgressGeneration;
    return 0;
}

int
ctt_graphics_close(gracht_client_t* client, struct gracht_message_context* context,
                   const struct ctt_graphicssessionref* Session)
{
    (void)client;
    __CheckSession(Session);
    return __Record(HostGraphicsClose, __Destination(context)) == OS_EOK ? 0 : -1;
}

int
ctt_graphics_close_result(gracht_client_t* client, struct gracht_message_context* context, oserr_t* Status_out)
{
    (void)client;
    if (__Record(HostGraphicsCloseResult, __Destination(context)) != OS_EOK) {
        return -1;
    }
    *Status_out = g_host.CloseAnswer;
    if (g_host.CloseAnswer == OS_EOK) {
        g_host.GraphicsSession = __GraphicsSessionNone;
    }
    return 0;
}

/////////////////////////////////////////////////////////////////////////////
// Render sources: SHM.

oserr_t
SHMAttachToken(const GrantToken_t* token, OSHandle_t* handleOut)
{
    oserr_t status;

    status = __Record(HostShmAttach, token->ExportGlobalHandleID);
    if (status != OS_EOK) {
        return status;
    }
    assert(token->ExportGlobalHandleID == __RECORD_EXPORT_ID);
    memset(handleOut, 0, sizeof(*handleOut));
    handleOut->ID = __RECORD_EXPORT_ID;
    g_host.RecordAttachments++;
    return OS_EOK;
}

oserr_t
SHMMap(OSHandle_t* handle, size_t offset, size_t length, unsigned int flags)
{
    oserr_t status;

    status = __Record(HostShmMap, length);
    if (status != OS_EOK) {
        return status;
    }
    assert(handle->ID == __RECORD_EXPORT_ID);
    assert(offset == 0 && length >= sizeof(GraphicsProgressRecord_t));

    // The record token allows reading only, so a writable mapping fails.
    if (flags != SHM_ACCESS_READ) {
        return OS_EPERMISSIONS;
    }
    handle->Payload = g_host.RecordAddressless ? NULL : &g_host.Record;
    return OS_EOK;
}

void*
SHMBuffer(OSHandle_t* handle)
{
    return handle->Payload;
}

oserr_t
SHMRelease(OSHandle_t* handle)
{
    oserr_t status;

    status = __Record(HostShmRelease, handle->ID);
    if (status != OS_EOK) {
        return status;
    }
    if (handle->ID == __RECORD_EXPORT_ID) {
        assert(g_host.RecordAttachments > 0);
        g_host.RecordAttachments--;
    }
    memset(handle, 0, sizeof(*handle));
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// Render sources: display-common.

oserr_t
DisplayServiceRenderSourceDone(
    struct DisplayService*        service,
    const struct DisplayImageKey* image,
    void*                         source,
    uint64_t                      sessionGeneration,
    oserr_t                       status)
{
    (void)service;
    (void)__Record(HostRenderDone, (uint64_t)status);
    g_host.Report.Image = *image;
    g_host.Report.Source = source;
    g_host.Report.Generation = sessionGeneration;
    g_host.Report.Status = status;
    g_host.Report.ModuleLockHeld = g_host.ModuleLock.references != 0;
    g_host.Report.SetupLockHeld = g_host.Device->Render.Lock.references != 0;

    // display-common ends the source of an image that is gone at once.
    if (g_host.DoneAnswer != OS_EOK && source != NULL) {
        g_host.Backend.RenderSources->Destroy(g_host.Backend.Device, source);
    }
    return g_host.DoneAnswer;
}

oserr_t
DisplayServiceRenderProgress(struct DisplayService* service, uint64_t now)
{
    static struct BcmDisplayImage         image = { .DeviceAddress = 0x20000000ULL };
    static struct DisplayImageDescription description = {
        .Format = DisplayFormatXrgb8888,
        .Width = 1920U,
        .Height = 1080U,
        .Stride = 1920U * 4U
    };
    struct DisplayScanout scanout = { .ModeIndex = 0, .Storage = &image, .Description = &description };

    (void)service;
    (void)__Record(HostRenderProgress, now);
    if (g_host.GiveOnProgress) {
        g_host.GiveOnProgress = false;
        return g_host.Backend.Ops->Present(g_host.Backend.Device, 0U, &scanout, 99U);
    }
    return OS_EOK;
}

bool
DisplayServiceRenderWaiting(const struct DisplayService* service, struct DisplayRenderWait* waitOut)
{
    (void)service;
    (void)__Record(HostRenderWaiting, 0);
    if (!g_host.Waiting) {
        return false;
    }
    if (g_host.HeldSet) {
        *waitOut = g_host.Held;
        return true;
    }
    waitOut->Deadline = 0;
    waitOut->Source = NULL;
    waitOut->Changes = 0;
    return true;
}

/////////////////////////////////////////////////////////////////////////////
// The futex and the TLS of a usched job.

struct thread_storage*
__tls_current(void)
{
    return &g_tls;
}

uuid_t
usched_notification_handle(void)
{
    return 66U;
}

// A wait, as FutexWaitAsync and __SyscallAwaitForkUntil answer it: the value
// check first, then the end of the queued wait. A wake of the word while the
// wait is queued ends it with OS_EOK.
static oserr_t
__FutexWait(OSFutexParameters_t* parameters, OSAsyncContext_t* async)
{
    void    (*action)(void* context) = g_host.FutexAction;
    oserr_t status;

    // A usched job must not block its execution unit, and must not hold a
    // lock of the module while it waits.
    if (async == NULL || async->ErrorCode != OS_ESCSTARTED ||
        g_host.ModuleLock.references != 0 ||
        (g_host.Device != NULL && g_host.Device->Render.Lock.references != 0)) {
        g_host.WaitFaults++;
    }
    g_host.LastFutexWait = (struct ModuleHostFutexWait) {
        .Word = parameters->Futex0,
        .Expected = parameters->Expected0,
        .Deadline = parameters->Deadline == NULL ? 0 :
            (uint64_t)parameters->Deadline->Seconds * UINT64_C(1000000000) +
            (uint64_t)parameters->Deadline->Nanoseconds,
        .Flags = parameters->Flags
    };
    status = __Record(HostFutexWait, (uint64_t)(uintptr_t)parameters->Futex0);
    if (status != OS_EOK) {
        g_host.LastFutexWait.Status = status;
        return status;
    }
    if (atomic_load(parameters->Futex0) != parameters->Expected0) {
        g_host.LastFutexWait.Status = OS_EINTERRUPTED;
        return OS_EINTERRUPTED;
    }

    g_host.FutexQueued = parameters->Futex0;
    g_host.FutexQueuedFlags = parameters->Flags;
    g_host.FutexWoken = false;
    if (action != NULL) {
        g_host.FutexAction = NULL;
        action(g_host.FutexActionContext);
    }
    g_host.FutexQueued = NULL;
    // The graphics service is another process. Its wake finds only a shared
    // futex, which the kernel keys by the physical page. A private one is
    // keyed by the module's own address space, and stays until its deadline.
    if (g_host.FutexWoken) {
        status = OS_EOK;
    } else if (g_host.FutexEnd == HostFutexServiceWake) {
        status = (parameters->Flags & FUTEX_FLAG_PRIVATE) ? OS_ETIMEOUT : OS_EOK;
    } else if (g_host.FutexEnd == HostFutexDeadline) {
        status = OS_ETIMEOUT;
    } else {
        status = g_host.FutexFailure;
    }
    g_host.LastFutexWait.Status = status;
    return status;
}

// A wake, as FutexWake answers it: OS_ENOENT without a queued waiter.
static oserr_t
__FutexWake(OSFutexParameters_t* parameters)
{
    oserr_t status;

    assert(parameters->Expected0 == INT_MAX);
    status = __Record(HostFutexWake, (uint64_t)(uintptr_t)parameters->Futex0);
    if (status != OS_EOK) {
        return status;
    }
    if (g_host.FutexQueued == NULL || g_host.FutexQueued != parameters->Futex0 ||
        (g_host.FutexQueuedFlags & FUTEX_FLAG_PRIVATE) != (parameters->Flags & FUTEX_FLAG_PRIVATE)) {
        return OS_ENOENT;
    }
    g_host.FutexWoken = true;
    return OS_EOK;
}

oserr_t
OSFutex(OSFutexParameters_t* parameters, OSAsyncContext_t* async)
{
    if (FUTEX_FLAG_ACTION(parameters->Flags) == FUTEX_FLAG_WAIT) {
        return __FutexWait(parameters, async);
    }
    assert(async == NULL);
    return __FutexWake(parameters);
}

/////////////////////////////////////////////////////////////////////////////
// The handle service of the session handles: the notification queue, the
// registration, its resources and their tokens, as kernel/handles/provider.c
// and kernel/handles/grants.c keep them.

static struct ModuleHostResource*
__ResourceOfToken(uuid_t tokenId)
{
    for (uint32_t i = 0; i < g_host.ResourceCount; i++) {
        if (g_host.Resources[i].Token != HostTokenNone &&
            g_host.Resources[i].TokenValue.ControlHandleID == tokenId) {
            return &g_host.Resources[i];
        }
    }
    return NULL;
}

struct ModuleHostResource*
ModuleHostFindResource(uuid_t resourceId)
{
    for (uint32_t i = 0; i < g_host.ResourceCount; i++) {
        if (g_host.Resources[i].Id == resourceId) {
            return &g_host.Resources[i];
        }
    }
    return NULL;
}

// The kernel queues a resource once nothing holds its first reference and
// no import holds another (__DeleteProviderReference). The first ID in an
// empty queue posts the cleanup queue. A closed registration frees it.
static void
__CheckLastReference(struct ModuleHostResource* resource)
{
    if (resource->State != HostResourceLive || resource->Module == HostReferenceHeld ||
        resource->Token == HostTokenActive || resource->Client == HostReferenceHeld) {
        return;
    }
    if (g_host.Registration != HostObjectLive) {
        resource->State = HostResourceFreed;
        return;
    }
    resource->State = HostResourceQueued;
    assert(g_host.PendingCount < __HOST_RESOURCES);
    g_host.Pending[g_host.PendingCount++] = resource->Id;
    if (g_host.PendingCount == 1) {
        g_host.Wakeup = __QueuePosted;
    }
}

enum ModuleHostObjectState
ModuleHostQueueState(void)
{
    return g_host.Queue;
}

enum ModuleHostObjectState
ModuleHostRegistrationState(void)
{
    return g_host.Registration;
}

uint32_t
ModuleHostPendingCleanups(void)
{
    return g_host.PendingCount;
}

bool
ModuleHostQueuePosted(void)
{
    return g_host.Wakeup == __QueuePosted;
}

void
ModuleHostPostQueue(void)
{
    g_host.Wakeup = __QueuePosted;
}

uuid_t
ModuleHostEndClients(uint32_t count)
{
    struct ModuleHostResource* resource;
    uuid_t                     first = __HOST_RESOURCE_BASE + g_host.ResourceCount;

    for (uint32_t i = 0; i < count; i++) {
        assert(g_host.ResourceCount < __HOST_RESOURCES);
        resource = &g_host.Resources[g_host.ResourceCount];
        memset(resource, 0, sizeof(*resource));
        resource->Id = __HOST_RESOURCE_BASE + g_host.ResourceCount;
        g_host.ResourceCount++;
        __CheckLastReference(resource);
    }
    return first;
}

oserr_t
ModuleHostClientImport(const GrantToken_t* token, uuid_t group)
{
    struct ModuleHostResource* resource = __ResourceOfToken(token->ExportGlobalHandleID);

    // GrantTokenImport: the record, then the group, then the status.
    if (resource == NULL || resource->Token == HostTokenGone) {
        return OS_EINVALPARAMS;
    }
    if (resource->TokenValue.Options.TargetGlobalHandleID != group) {
        return OS_EPERMISSIONS;
    }
    if (resource->Token != HostTokenActive) {
        return OS_ECANCELLED;
    }
    resource->Token = HostTokenUsed;
    resource->Client = HostReferenceHeld;
    return OS_EOK;
}

void
ModuleHostClientRelease(uuid_t resourceId)
{
    struct ModuleHostResource* resource = ModuleHostFindResource(resourceId);

    assert(resource != NULL && resource->Client == HostReferenceHeld);
    resource->Client = HostReferenceNone;
    __CheckLastReference(resource);
}

void
ModuleHostDuringQueueWait(void (*action)(void* context), void* context)
{
    g_host.QueueAction = action;
    g_host.QueueActionContext = context;
}

void
ModuleHostDuringCleanupRead(void (*action)(void* context), void* context)
{
    g_host.ReadAction = action;
    g_host.ReadActionContext = context;
}

void
ModuleHostSetHandleClosedAnswer(oserr_t status)
{
    g_host.HandleClosedAnswer = status;
}

uint32_t
ModuleHostHandleFaults(void)
{
    return g_host.HandleFaults;
}

uint32_t
ModuleHostSleeps(void)
{
    return g_host.Sleeps;
}

oserr_t
OSNotificationQueueCreate(unsigned int flags, OSHandle_t* handleOut)
{
    oserr_t status;

    (void)flags;
    if (handleOut == NULL) {
        return OS_EINVALPARAMS;
    }
    status = __Record(HostQueueCreate, 0);
    if (status != OS_EOK) {
        return status;
    }
    assert(g_host.Queue == HostObjectNone);
    g_host.Queue = HostObjectLive;
    memset(handleOut, 0, sizeof(*handleOut));
    handleOut->ID = __HOST_QUEUE_ID;
    handleOut->Type = OSHANDLE_HQUEUE;
    return OS_EOK;
}

oserr_t
OSHandleRegisterProvider(OSHandle_t* notificationQueue, OSHandle_t* registrationOut)
{
    oserr_t status;

    if (notificationQueue == NULL || registrationOut == NULL) {
        return OS_EINVALPARAMS;
    }
    status = __Record(HostRegister, 0);
    if (status != OS_EOK) {
        return status;
    }

    // HandleProviderRegister needs a grant for a live queue.
    if (notificationQueue->ID != __HOST_QUEUE_ID || g_host.Queue != HostObjectLive) {
        return OS_ENOENT;
    }
    assert(g_host.Registration == HostObjectNone);
    g_host.Registration = HostObjectLive;
    memset(registrationOut, 0, sizeof(*registrationOut));
    registrationOut->ID = __HOST_REGISTRATION_ID;
    registrationOut->Type = OSHANDLE_NULL;
    return OS_EOK;
}

oserr_t
OSHandleCreate(OSHandle_t* registration, uint32_t accessMask, OSHandle_t* resourceOut)
{
    struct ModuleHostResource* resource;
    oserr_t                    status;

    if (resourceOut == NULL) {
        return OS_EINVALPARAMS;
    }
    assert(registration != NULL && accessMask == 0);
    status = __Record(HostHandleCreate, __HOST_RESOURCE_BASE + g_host.ResourceCount);
    if (status != OS_EOK) {
        return status;
    }
    if (registration->ID != __HOST_REGISTRATION_ID || g_host.Registration == HostObjectNone) {
        return OS_ENOENT;
    }
    if (g_host.Registration != HostObjectLive) {
        return OS_ECANCELLED;
    }

    assert(g_host.ResourceCount < __HOST_RESOURCES);
    resource = &g_host.Resources[g_host.ResourceCount];
    memset(resource, 0, sizeof(*resource));
    resource->Id = __HOST_RESOURCE_BASE + g_host.ResourceCount;
    resource->Module = HostReferenceHeld;
    g_host.ResourceCount++;
    memset(resourceOut, 0, sizeof(*resourceOut));
    resourceOut->ID = resource->Id;
    resourceOut->Type = OSHANDLE_NULL;
    return OS_EOK;
}

oserr_t
OSGrantTokenCreate(uuid_t handleID, const GrantTokenOptions_t* options, GrantToken_t* tokenOut)
{
    struct ModuleHostResource* resource;
    oserr_t                    status;

    if (options == NULL || tokenOut == NULL) {
        return OS_EINVALPARAMS;
    }
    status = __Record(HostTokenCreate, handleID);
    if (status != OS_EOK) {
        return status;
    }

    // GrantTokenCreate and HandleProviderReferenceForExport, in their order.
    if (options->Flags & ~(uint32_t)GrantTokenFlagsSingleUse) {
        return OS_EINVALPARAMS;
    }
    if (options->TargetType == GrantTokenTargetTypeAny) {
        if (options->TargetGlobalHandleID != UUID_INVALID) {
            return OS_EINVALPARAMS;
        }
    } else if (options->TargetType != GrantTokenTargetTypeSpecific || options->TargetGlobalHandleID == UUID_INVALID) {
        return OS_EINVALPARAMS;
    }
    if (options->ResourceType != GrantTokenResourceTypeProvider) {
        return OS_ENOTSUPPORTED;
    }
    if (options->Data.Words[0] != 0 || options->Data.Words[1] != 0) {
        return OS_EINVALPARAMS;
    }
    resource = ModuleHostFindResource(handleID);
    if (resource == NULL || resource->Module != HostReferenceHeld) {
        return OS_ENOENT;
    }
    if (g_host.Registration != HostObjectLive) {
        return OS_ECANCELLED;
    }
    if ((uint32_t)options->Scope != 0) {
        return OS_EPERMISSIONS;
    }

    memset(tokenOut, 0, sizeof(*tokenOut));
    tokenOut->Version = GRANT_TOKEN_VERSION;
    tokenOut->Options = *options;
    tokenOut->ExportGlobalHandleID = __HOST_TOKEN_BASE + (uuid_t)(resource - g_host.Resources);
    tokenOut->ControlHandleID = tokenOut->ExportGlobalHandleID;
    memset(tokenOut->Secret, 0x5A, sizeof(tokenOut->Secret));
    resource->Token = HostTokenActive;
    resource->TokenValue = *tokenOut;
    return OS_EOK;
}

oserr_t
OSGrantTokenRevoke(uuid_t controlHandleID)
{
    struct ModuleHostResource* resource;
    oserr_t                    status;

    resource = __ResourceOfToken(controlHandleID);
    status = __Record(HostTokenRevoke, resource != NULL ? resource->Id : 0);
    if (status != OS_EOK) {
        return status;
    }

    // GrantTokenRevoke needs the control handle, which a revoke destroys.
    if (resource == NULL || resource->Token == HostTokenGone) {
        return OS_ENOENT;
    }
    resource->Token = HostTokenGone;
    __CheckLastReference(resource);
    return OS_EOK;
}

oserr_t
OSHandleRelease(OSHandle_t* handle)
{
    struct ModuleHostResource* resource;
    oserr_t                    status;

    if (handle == NULL || handle->ID == UUID_INVALID) {
        return OS_EOK;
    }
    if (handle->ID > __GRAPHICS_HANDLE_BASE &&
        handle->ID <= __GRAPHICS_HANDLE_BASE + g_host.GraphicsGeneration) {
        status = __Record(HostGraphicsHandleRelease, handle->ID - __GRAPHICS_HANDLE_BASE);
        if (status != OS_EOK) {
            return status;
        }

        // The graphics service ends the session of a closed handle.
        if (handle->ID == __GRAPHICS_HANDLE_BASE + g_host.GraphicsGeneration) {
            g_host.GraphicsSession = __GraphicsSessionNone;
        }
        assert(g_host.GraphicsHandles != 0);
        g_host.GraphicsHandles--;
        handle->ID = UUID_INVALID;
        return OS_EOK;
    }
    status = __Record(HostHandleRelease, handle->ID);
    if (status != OS_EOK) {
        return status;
    }
    resource = ModuleHostFindResource(handle->ID);
    if (resource == NULL || resource->Module != HostReferenceHeld) {
        return OS_ENOENT;
    }
    resource->Module = HostReferenceNone;
    handle->ID = UUID_INVALID;
    __CheckLastReference(resource);
    return OS_EOK;
}

void
OSHandleDestroy(OSHandle_t* handle)
{
    if (handle == NULL || handle->ID == UUID_INVALID) {
        return;
    }
    if (handle->ID == __HOST_REGISTRATION_ID) {
        (void)__Record(HostRegistrationDestroy, 0);
        assert(g_host.Registration == HostObjectLive);

        // __CloseProviderLocked frees every queued resource.
        g_host.Registration = HostObjectDestroyed;
        for (uint32_t i = 0; i < g_host.ResourceCount; i++) {
            if (g_host.Resources[i].State == HostResourceQueued) {
                g_host.Resources[i].State = HostResourceFreed;
            }
        }
        g_host.PendingCount = 0;
    } else {
        assert(handle->ID == __HOST_QUEUE_ID && g_host.Queue == HostObjectLive);
        (void)__Record(HostQueueDestroy, 0);
        g_host.Queue = HostObjectDestroyed;
    }
    handle->ID = UUID_INVALID;
}

oserr_t
OSHandleReadCleanup(OSHandle_t* registration, uuid_t* resourceIDs, uint32_t capacity, uint32_t* countOut)
{
    uint32_t count;
    oserr_t  status;

    if (registration == NULL) {
        return OS_EINVALPARAMS;
    }
    count = g_host.PendingCount < capacity ? g_host.PendingCount : capacity;
    status = __Record(HostReadCleanup, count);
    if (status == OS_EOK) {
        if (registration->ID != __HOST_REGISTRATION_ID || g_host.Registration == HostObjectNone) {
            status = OS_ENOENT;
        } else if (g_host.Registration != HostObjectLive) {
            status = OS_ECANCELLED;
        } else if (capacity == 0) {
            status = OS_EINVALPARAMS;
        }
    }
    if (status == OS_EOK) {
        for (uint32_t i = 0; i < count; i++) {
            resourceIDs[i] = g_host.Pending[i];
            ModuleHostFindResource(g_host.Pending[i])->State = HostResourceRead;
        }
        memmove(g_host.Pending, g_host.Pending + count, (g_host.PendingCount - count) * sizeof(uuid_t));
        g_host.PendingCount -= count;
        *countOut = count;
        if (g_host.ReadAction != NULL) {
            void (*action)(void* context) = g_host.ReadAction;

            g_host.ReadAction = NULL;
            action(g_host.ReadActionContext);
        }
    }

    // HandleProviderGetEvents posts again while IDs are left, also after a
    // failed read.
    if (g_host.Registration == HostObjectLive && g_host.PendingCount != 0) {
        g_host.Wakeup = __QueuePosted;
    }
    return status;
}

oserr_t
OSNotificationQueuePost(OSHandle_t* handle, unsigned int flags)
{
    oserr_t status;

    if (handle == NULL) {
        return OS_EINVALPARAMS;
    }
    status = __Record(HostQueuePost, handle->ID);
    if (status != OS_EOK) {
        return status;
    }

    // MarkHandle reaches the sets a handle was added to. Only the
    // registration is on the cleanup queue, with IOSETIN.
    if (handle->ID != __HOST_REGISTRATION_ID || g_host.Registration != HostObjectLive ||
        g_host.Queue != HostObjectLive || !(flags & IOSETIN)) {
        return OS_ENOENT;
    }
    g_host.Wakeup = __QueuePosted;
    return OS_EOK;
}

oserr_t
OSNotificationQueueWait(
    OSHandle_t*         setHandle,
    struct ioset_event* events,
    int                 maxEvents,
    int                 pollEvents,
    OSTimestamp_t*      deadline,
    int*                numEventsOut,
    OSAsyncContext_t*   asyncContext)
{
    void    (*action)(void* context) = g_host.QueueAction;
    oserr_t status;

    (void)pollEvents;
    if (setHandle == NULL || events == NULL || numEventsOut == NULL) {
        return OS_EINVALPARAMS;
    }

    // A usched job must not block its execution unit, and must not hold the
    // module lock while it waits.
    if (asyncContext == NULL || asyncContext->ErrorCode != OS_ESCSTARTED || g_host.ModuleLock.references != 0) {
        g_host.HandleFaults++;
    }
    assert(maxEvents >= 1 && deadline == NULL);
    *numEventsOut = 0;
    status = __Record(HostQueueWait, 0);
    if (status != OS_EOK) {
        return status;
    }
    if (setHandle->ID != __HOST_QUEUE_ID || g_host.Queue != HostObjectLive) {
        return OS_ENOENT;
    }
    if (g_host.Wakeup != __QueuePosted && action != NULL) {
        g_host.QueueAction = NULL;
        action(g_host.QueueActionContext);
    }
    if (g_host.Wakeup != __QueuePosted) {
        printf("module_host: the cleanup queue wait would wait for ever\n");
        abort();
    }
    g_host.Wakeup = __QueueQuiet;
    events[0].events = IOSETIN;
    events[0].data.handle = __HOST_REGISTRATION_ID;
    *numEventsOut = 1;
    return OS_EOK;
}

uuid_t
usched_job_queue(usched_task_fn function, void* argument)
{
    (void)function;
    (void)argument;
    if (__Record(HostJobQueue, 0) != OS_EOK) {
        return UUID_INVALID;
    }
    return 88U;
}
