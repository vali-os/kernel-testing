/**
 * Copyright 2026, Philip Meulengracht
 *
 * Host stand-ins for the calls of the bcm-display module (module_host.h).
 */

#include <assert.h>
#include <ctt_graphics_service_client.h>
#include <ddk/devices/clock.h>
#include <ddk/devices/display_firmware.h>
#include <ddk/devices/resources.h>
#include <ddk/service/request_wait.h>
#include <errno.h>
#include <gracht/client.h>
#include <gracht/link/vali.h>
#include <internal/_tls.h>
#include <internal/_utils.h>
#include <limits.h>
#include <pthread.h>
#include <ddk/devices/firmware_node.h>
#include <os/convert/grants.h>
#include <os/device.h>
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
#include "monitor_host.h"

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

// How far an interrupt line is set up.
enum __LineState {
    __LineUnused = 0,
    __LineReserved,
    __LineEnabled
};

// The most interrupts of one node.
#define __HOST_NODE_LINES 6U

// One entry of the interrupt list of a node. Holder is the object that reserved it.
struct __HostLine {
    enum __LineState         State;
    DeviceInterrupt_t*       Holder;
    uint64_t                 Value;
    InterruptResourceTable_t Resources;
};

// Event descriptors the stand-ins can count signals of, by their number.
#define __HOST_DESCRIPTORS 1000U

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

// Jobs the usched stand-in can hold, and the ID of the first.
#define __HOST_JOBS     16U
#define __HOST_JOB_BASE 88U

// Where a job of the usched stand-in is. None: The entry is not in use.
enum __JobState {
    __JobNone = 0,
    __JobQueued,
    __JobRunning,
    __JobWaiting,
    __JobEnded
};

// Whether somebody asked a job to end.
enum __JobRequest {
    __JobGoOn = 0,
    __JobCancelled
};

// Condition, Until, Signalled: The wait of a job in state Waiting. Until is 0
//                              for a wait without an end.
// Thread: The thread of a job that ModuleHostStartJob runs.
struct __Job {
    usched_task_fn     Function;
    void*              Argument;
    enum __JobState    State;
    enum __JobRequest  Request;
    struct usched_cnd* Condition;
    uint64_t           Until;
    bool               Signalled;
    pthread_t          Thread;
};

// Scanout uses that can be open at once: one for each list slot.
#define __HOST_USES 2U

struct __ScanoutUse {
    const struct DMAUse*    Use;
    struct BcmDisplayImage* Image;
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
    uint32_t               HotplugValue;
    uint32_t               LockCount;
    struct __Job           Jobs[__HOST_JOBS];
    struct __Job           TestJob;
    enum ModuleHostCall    ActionCall;
    void                   (*Action)(void* context);
    void*                  ActionContext;
    void                   (*LockAction)(void* context);
    void*                  LockActionContext;
    enum ModuleHostCall    CancelCall;
    uint32_t               CancelOccurrence;
    enum __NodeStage       NodeStages[BcmDisplayNodeCount];
    uint32_t               PreparedCounts[BcmDisplayNodeCount];
    enum __DmaState        Dma;
    struct __HostLine      NodeLines[BcmDisplayNodeCount][__HOST_NODE_LINES];
    uint32_t               Signals[__HOST_DESCRIPTORS];
    enum ModuleHostTree    Tree;
    const char*            InterruptNames;
    size_t                 InterruptNamesLength;
    struct DMAContext*     DmaContext;
    struct BcmDisplayHw*   Hw;
    struct DisplayBackend  Backend;
    char                   Lines[MODULE_HOST_MAX_LINES][MODULE_HOST_LINE_BYTES];
    uint32_t               LineCount;
    uint32_t               LinesUnderLock;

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

    // The images and the output.
    struct __ScanoutUse        Uses[__HOST_USES];
    uint32_t                   LiveImages;
    uint32_t                   LockFaults;
    bool                       StopStuck;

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

// What the stand-ins of the usched mutex need when a second thread takes the module
// lock. Guard protects every mutex of the stand-ins. A thread that finds one held
// waits on Released, which counts in Waiters, when Waiting allows it.
static struct __LockModel {
    pthread_mutex_t Guard;
    pthread_cond_t  Released;
    pthread_cond_t  Blocked;
    pthread_t       ModuleOwner;
    bool            WaitingAllowed;
    uint32_t        Waiters;
} g_locks = {
    .Guard = PTHREAD_MUTEX_INITIALIZER,
    .Released = PTHREAD_COND_INITIALIZER,
    .Blocked = PTHREAD_COND_INITIALIZER
};

// Whose turn it is: the test's, or that of one job that ModuleHostStartJob runs.
static struct __TurnModel {
    pthread_mutex_t Guard;
    pthread_cond_t  Changed;
    struct __Job*   Job;
} g_turn = {
    .Guard = PTHREAD_MUTEX_INITIALIZER,
    .Changed = PTHREAD_COND_INITIALIZER
};

// The job that runs in this thread, or NULL in the test's own.
static _Thread_local struct __Job* t_job;

static struct __Host          g_host;
static struct DMAContext      g_dmaContext;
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
    if (g_host.ActionCall == call) {
        g_host.ActionCall = HostCallKinds;
        g_host.Action(g_host.ActionContext);
    }
    if (g_host.StopCall == call) {
        g_host.StopCall = HostCallKinds;
        BcmDisplayRenderStop(g_host.Device);
    }
    if (g_host.DropDisplayCall == call) {
        g_host.DropDisplayCall = HostCallKinds;
        g_host.Device->Display = NULL;
    }
    if (g_host.CancelCall == call && g_host.CallCounts[call] == g_host.CancelOccurrence) {
        for (uint32_t i = 0; i < __HOST_JOBS; i++) {
            g_host.Jobs[i].Request = __JobCancelled;
        }
        g_host.TestJob.Request = __JobCancelled;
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

    for (uint32_t i = 0; i < __HOST_JOBS; i++) {
        assert(g_host.Jobs[i].State != __JobWaiting);
    }
    memset(&g_host, 0, sizeof(g_host));
    g_host.FailCall = HostCallKinds;
    g_host.StopCall = HostCallKinds;
    g_host.DropDisplayCall = HostCallKinds;
    g_host.CancelCall = HostCallKinds;
    g_host.ActionCall = HostCallKinds;
    MonitorHostReset();
    g_host.InhibitResult = OS_EOK;
    g_host.SysLogId = 77U;

    memset(device, 0, sizeof(*device));
    device->SoC = BcmDisplaySoCBcm2711;
    device->EventDescriptor = MODULE_HOST_FRAME_EVENT;
    device->Hotplug.Descriptor = MODULE_HOST_HOTPLUG_EVENT;
    ModuleHostSetTree(HostTreePi4);
    device->ModuleLock = &g_host.ModuleLock;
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
    free(device->Detection);
    device->Detection = NULL;
    free(g_host.Hw);
    g_host.Hw = NULL;
}

void
ModuleHostKeepModes(struct BcmDisplayDevice* device, enum BcmDisplaySignal signal, bool vendorPacket)
{
    static const struct BcmDisplayTiming timings[MODULE_HOST_MODES] = {
        [MODULE_HOST_MODE_1080P60] = {
            1920, 88, 44, 148, 1080, 4, 5, 36, 148500000, 60000, 16, 0, BcmDisplayShape16To9, true, true
        },
        [MODULE_HOST_MODE_1080P24] = {
            1920, 638, 44, 148, 1080, 4, 5, 36, 74250000, 24000, 32, 0, BcmDisplayShape16To9, true, true
        },
        [MODULE_HOST_MODE_XGA] = {
            1024, 24, 136, 160, 768, 3, 6, 29, 65000000, 60004, 0, 0, BcmDisplayShape4To3, false, false
        },
        [MODULE_HOST_MODE_2160P30] = {
            3840, 176, 88, 296, 2160, 8, 10, 72, 297000000, 30000, 0, 1, BcmDisplayShape16To9, true, true
        }
    };
    uint32_t number = device->Detection != NULL ? device->Detection->ListNumber : 6U;

    free(device->Detection);
    device->Detection = calloc(1, sizeof(*device->Detection));
    assert(device->Detection != NULL);
    device->Detection->Hotplug.State = BcmDisplayMonitorConnected;
    device->Detection->List = BcmDisplayModeListEdid;
    device->Detection->ListNumber = number + 1U;
    device->Detection->Signal = signal;
    device->Detection->VendorPacket = vendorPacket;
    device->Detection->ModeCount = MODULE_HOST_MODES;
    for (uint32_t i = 0; i < MODULE_HOST_MODES; i++) {
        device->Detection->Modes[i].Timing = timings[i];
    }
    device->Detection->Modes[MODULE_HOST_MODE_1080P24].Preferred = true;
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

void
ModuleHostUseDevice(struct BcmDisplayDevice* device)
{
    g_host.Device = device;
}

void
ModuleHostAdvanceClock(uint64_t nanoseconds)
{
    g_host.ClockNs += nanoseconds;
}

void
ModuleHostSetHotplug(uint32_t value)
{
    g_host.HotplugValue = value;
}

bool
ModuleHostCableIn(void)
{
    return (g_host.HotplugValue & 1U) != 0;
}

oserr_t
ModuleHostNoteCall(enum ModuleHostCall call, uint64_t value)
{
    return __Record(call, value);
}

void
ModuleHostDuringCall(enum ModuleHostCall call, void (*action)(void* context), void* context)
{
    g_host.ActionCall = call;
    g_host.Action = action;
    g_host.ActionContext = context;
}

void
ModuleHostDuringLock(void (*action)(void* context), void* context)
{
    g_host.LockAction = action;
    g_host.LockActionContext = context;
}

void
ModuleHostAllowLockWait(bool allowed)
{
    pthread_mutex_lock(&g_locks.Guard);
    g_locks.WaitingAllowed = allowed;
    pthread_mutex_unlock(&g_locks.Guard);
}

void
ModuleHostAwaitLockWaiter(void)
{
    pthread_mutex_lock(&g_locks.Guard);
    while (g_locks.Waiters == 0) {
        pthread_cond_wait(&g_locks.Blocked, &g_locks.Guard);
    }
    pthread_mutex_unlock(&g_locks.Guard);
}

uint32_t
ModuleHostLockFaults(void)
{
    return g_host.LockFaults;
}

uint32_t
ModuleHostLiveImages(void)
{
    return g_host.LiveImages;
}

uint32_t
ModuleHostOpenUses(void)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < __HOST_USES; i++) {
        if (g_host.Uses[i].Use != NULL) {
            count++;
        }
    }
    return count;
}

void
ModuleHostSetStopStuck(bool stuck)
{
    g_host.StopStuck = stuck;
}

bool
ModuleHostLockHeld(void)
{
    return g_host.Device != NULL && g_host.Device->ModuleLock->references != 0;
}

uint32_t
ModuleHostLockCount(void)
{
    return g_host.LockCount;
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
    for (uint32_t i = 0; i < BcmDisplayNodeCount; i++) {
        for (uint32_t j = 0; j < __HOST_NODE_LINES; j++) {
            if (g_host.NodeLines[i][j].State != __LineUnused) {
                return true;
            }
        }
    }
    return false;
}

void
ModuleHostSetInterruptNames(const char* names, size_t length)
{
    g_host.InterruptNames = names;
    g_host.InterruptNamesLength = length;
}

void
ModuleHostSetTree(enum ModuleHostTree tree)
{
    static const char pi4[] = "cec-tx\0cec-rx\0cec-low\0wakeup\0hpd-connected\0hpd-removed";
    static const char pi5[] = "cec-tx\0cec-rx\0cec-low\0hpd-connected\0hpd-removed";

    g_host.Tree = tree;
    if (tree == HostTreePi4) {
        ModuleHostSetInterruptNames(pi4, sizeof(pi4));
    } else {
        ModuleHostSetInterruptNames(pi5, sizeof(pi5));
    }
}

static struct __HostLine*
__NodeLine(uuid_t node, uint32_t entry)
{
    int slot = __NodeSlot(node);

    assert(slot >= 0 && entry < __HOST_NODE_LINES);
    return &g_host.NodeLines[slot][entry];
}

bool
ModuleHostLineHeld(uuid_t node, uint32_t entry)
{
    return __NodeLine(node, entry)->State != __LineUnused;
}

bool
ModuleHostLineOn(uuid_t node, uint32_t entry)
{
    return __NodeLine(node, entry)->State == __LineEnabled;
}

uint32_t
ModuleHostTakeSignals(int descriptor)
{
    uint32_t signals;

    assert(descriptor >= 0 && descriptor < (int)__HOST_DESCRIPTORS);
    signals = g_host.Signals[descriptor];
    g_host.Signals[descriptor] = 0;
    return signals;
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

int
ModuleHostFindLine(const char* text)
{
    for (uint32_t i = g_host.LineCount; i > 0; i--) {
        if (strstr(g_host.Lines[i - 1U], text) != NULL) {
            return (int)i - 1;
        }
    }
    return -1;
}

uint32_t
ModuleHostLinesUnderLock(void)
{
    return g_host.LinesUnderLock;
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
    if (ModuleHostLockHeld()) {
        g_host.LinesUnderLock++;
    }

    // A lost line would hide a fault from a test that counts lines.
    assert(g_host.LineCount < MODULE_HOST_MAX_LINES);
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
    // deviced's __PlatformInUse.
    if (slot == BcmDisplayNodeHvs && g_host.Dma == __DmaOpen) {
        return OS_EBUSY;
    }
    for (uint32_t i = 0; i < __HOST_NODE_LINES; i++) {
        if (g_host.NodeLines[slot][i].State != __LineUnused) {
            return OS_EBUSY;
        }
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

// The line an object holds, or NULL. The State of the object names it.
static struct __HostLine*
__LineOf(const DeviceInterrupt_t* interrupt)
{
    return (struct __HostLine*)interrupt->State;
}

// Entries in the interrupt list of a node.
static uint32_t
__NodeLineCount(int slot)
{
    if (slot != BcmDisplayNodeHdmi0) {
        return 1U;
    }
    return g_host.Tree == HostTreePi4 ? 6U : 5U;
}

void
DeviceInterruptInitialize(DeviceInterrupt_t* interrupt, Device_t* device)
{
    // An object that still has its line would lose it.
    assert(interrupt->State == NULL);
    memset(interrupt, 0, sizeof(*interrupt));
    interrupt->DeviceId = device->Id;
}

oserr_t
DeviceInterruptSelectSource(DeviceInterrupt_t* interrupt, uint32_t index)
{
    oserr_t status;

    status = __Record(HostInterruptSelect, MODULE_HOST_LINE(interrupt->DeviceId, index));
    if (status != OS_EOK) {
        return status;
    }
    if (interrupt->State != NULL) {
        return OS_EBUSY;
    }
    interrupt->SourceIndex = index;
    return OS_EOK;
}

oserr_t
DeviceInterruptAllocate(DeviceInterrupt_t* interrupt, uint32_t min, uint32_t optimal, uint32_t* countOut)
{
    int                slot = __NodeSlot(interrupt->DeviceId);
    uint64_t           value = MODULE_HOST_LINE(interrupt->DeviceId, interrupt->SourceIndex);
    struct __HostLine* line;
    oserr_t            status;

    *countOut = 0;
    status = __Record(HostInterruptAllocate, value);
    if (status != OS_EOK) {
        return status;
    }
    if (slot < 0 || min != 1U || optimal < min) {
        return OS_EINVALPARAMS;
    }
    if (interrupt->State != NULL || g_host.NodeStages[slot] != __NodePrepared) {
        return OS_EBUSY;
    }
    if (interrupt->SourceIndex >= __NodeLineCount(slot)) {
        return OS_ENOTSUPPORTED;
    }
    line = &g_host.NodeLines[slot][interrupt->SourceIndex];
    if (line->State != __LineUnused) {
        return OS_EBUSY;
    }
    *line = (struct __HostLine) {
        .State = __LineReserved,
        .Holder = interrupt,
        .Value = value,
        .Resources.HandleResource = UUID_INVALID
    };
    interrupt->State = (struct DeviceInterruptState*)line;
    *countOut = 1U;
    return OS_EOK;
}

// Whether the vector of a line can be changed: the object holds a line that is off.
static oserr_t
__CheckEditable(const DeviceInterrupt_t* interrupt, uint32_t index)
{
    struct __HostLine* line = __LineOf(interrupt);

    if (line == NULL || index != 0) {
        return OS_EINVALPARAMS;
    }
    assert(line->Holder == interrupt);
    return line->State == __LineReserved ? OS_EOK : OS_EBUSY;
}

static uint64_t
__LineValue(const DeviceInterrupt_t* interrupt)
{
    return MODULE_HOST_LINE(interrupt->DeviceId, interrupt->SourceIndex);
}

oserr_t
DeviceInterruptSetDescriptor(DeviceInterrupt_t* interrupt, uint32_t index, int descriptor)
{
    oserr_t status;

    status = __Record(HostInterruptSetDescriptor, __LineValue(interrupt));
    if (status == OS_EOK) {
        status = __CheckEditable(interrupt, index);
    }
    if (status != OS_EOK) {
        return status;
    }
    if (descriptor < 0) {
        return OS_EINVALPARAMS;
    }
    __LineOf(interrupt)->Resources.HandleResource = (uuid_t)descriptor;
    return OS_EOK;
}

oserr_t
DeviceInterruptSetHandler(DeviceInterrupt_t* interrupt, uint32_t index, InterruptHandler_t handler)
{
    oserr_t status;

    status = __Record(HostInterruptSetHandler, __LineValue(interrupt));
    if (status == OS_EOK) {
        status = __CheckEditable(interrupt, index);
    }
    if (status != OS_EOK) {
        return status;
    }
    if (handler == NULL) {
        return OS_EINVALPARAMS;
    }
    __LineOf(interrupt)->Resources.Handler = handler;
    return OS_EOK;
}

oserr_t
DeviceInterruptAddIoResource(DeviceInterrupt_t* interrupt, uint32_t index, DeviceIo_t* ioSpace)
{
    oserr_t status;

    status = __Record(HostInterruptAddIo, __LineValue(interrupt));
    if (status == OS_EOK) {
        status = __CheckEditable(interrupt, index);
    }
    if (status != OS_EOK) {
        return status;
    }
    if (ioSpace->Access.Memory.VirtualBase == 0) {
        return OS_EINVALPARAMS;
    }
    assert(__LineOf(interrupt)->Resources.IoResources[0] == NULL);
    __LineOf(interrupt)->Resources.IoResources[0] = ioSpace;
    return OS_EOK;
}

oserr_t
DeviceInterruptAddMemoryResource(
    DeviceInterrupt_t* interrupt,
    uint32_t           index,
    uintptr_t          address,
    size_t             length,
    unsigned int       flags)
{
    FastInterruptMemoryResource_t* memory;
    oserr_t                        status;

    status = __Record(HostInterruptAddMemory, __LineValue(interrupt));
    if (status == OS_EOK) {
        status = __CheckEditable(interrupt, index);
    }
    if (status != OS_EOK) {
        return status;
    }
    if (address == 0 || length == 0) {
        return OS_EINVALPARAMS;
    }
    memory = &__LineOf(interrupt)->Resources.MemoryResources[0];
    assert(memory->Address == 0);
    *memory = (FastInterruptMemoryResource_t) { address, length, flags };
    return OS_EOK;
}

oserr_t
DeviceInterruptEnable(DeviceInterrupt_t* interrupt)
{
    struct __HostLine* line = __LineOf(interrupt);
    oserr_t            status;

    status = __Record(HostInterruptEnable, __LineValue(interrupt));
    if (status != OS_EOK) {
        return status;
    }
    if (line == NULL || line->Resources.Handler == NULL) {
        return OS_EINVALPARAMS;
    }
    line->State = __LineEnabled;
    return OS_EOK;
}

oserr_t
DeviceInterruptDisable(DeviceInterrupt_t* interrupt)
{
    struct __HostLine* line = __LineOf(interrupt);
    oserr_t            status;

    if (line == NULL) {
        return OS_EOK;
    }

    // The call waits for deviced.
    if (g_host.Device != NULL && g_host.Device->Stage == BcmDisplayDeviceServing && ModuleHostLockHeld()) {
        g_host.WaitFaults++;
    }
    status = __Record(HostInterruptDisable, line->Value);
    if (status != OS_EOK) {
        return status;
    }
    line->State = __LineReserved;
    return OS_EOK;
}

oserr_t
DeviceInterruptDestroy(DeviceInterrupt_t* interrupt)
{
    struct __HostLine* line = __LineOf(interrupt);
    oserr_t            status;

    if (line == NULL) {
        return OS_EOK;
    }
    status = __Record(HostInterruptDestroy, line->Value);
    if (status != OS_EOK) {
        return status;
    }
    *line = (struct __HostLine) { .State = __LineUnused };
    interrupt->State = NULL;
    return OS_EOK;
}

// The functions a fast handler gets. A line without a register window has none it
// could name in a register call.
static size_t
__HandlerReadIo(DeviceIo_t* ioSpace, size_t offset, size_t length)
{
    (void)offset;
    (void)length;
    assert(ioSpace != NULL);
    return BCM_DISPLAY_PV_INT_VFP_START;
}

static oserr_t
__HandlerWriteIo(DeviceIo_t* ioSpace, size_t offset, size_t value, size_t length)
{
    (void)offset;
    (void)value;
    (void)length;
    assert(ioSpace != NULL);
    return OS_EOK;
}

static size_t
__HandlerNoRead(DeviceIo_t* ioSpace, size_t offset, size_t length)
{
    (void)ioSpace;
    (void)offset;
    (void)length;
    printf("module_host: a fast handler without registers read one\n");
    abort();
}

static oserr_t
__HandlerNoWrite(DeviceIo_t* ioSpace, size_t offset, size_t value, size_t length)
{
    (void)ioSpace;
    (void)offset;
    (void)value;
    (void)length;
    printf("module_host: a fast handler without registers wrote one\n");
    abort();
}

static oserr_t
__HandlerSignal(uuid_t handle)
{
    oserr_t status;

    status = __Record(HostEventSignal, handle);
    if (status != OS_EOK) {
        return status;
    }
    assert(handle < __HOST_DESCRIPTORS);
    g_host.Signals[handle]++;
    return OS_EOK;
}

static void
__HandlerTrace(const char* format, ...)
{
    (void)format;
    printf("module_host: a fast handler wrote a trace line\n");
    abort();
}

bool
ModuleHostDeliver(uuid_t node, uint32_t entry)
{
    struct __HostLine*       line = __NodeLine(node, entry);
    InterruptFunctionTable_t table = {
        .ReadIoSpace = line->Resources.IoResources[0] != NULL ? __HandlerReadIo : __HandlerNoRead,
        .WriteIoSpace = line->Resources.IoResources[0] != NULL ? __HandlerWriteIo : __HandlerNoWrite,
        .EventSignal = __HandlerSignal,
        .Trace = __HandlerTrace
    };
    InterruptResourceTable_t resources = line->Resources;
    irqstatus_t              result;

    if (line->State != __LineEnabled) {
        return false;
    }
    result = line->Resources.Handler(&table, &resources);
    assert(result == IRQSTATUS_HANDLED);
    return true;
}

/////////////////////////////////////////////////////////////////////////////
// deviced's description of the HDMI0 node, for the real code of libddk.

static uint32_t
__AddWord(uint8_t* data, uint32_t offset, uint32_t value)
{
    memcpy(data + offset, &value, sizeof(value));
    return offset + 4U;
}

static uint32_t
__AddProperty(uint8_t* data, uint32_t offset, const char* name, const void* value, uint32_t length)
{
    uint32_t nameLength = (uint32_t)strlen(name) + 1U;

    offset = __AddWord(data, offset, nameLength);
    offset = __AddWord(data, offset, length);
    memcpy(data + offset, name, nameLength);
    offset += (nameLength + 3U) & ~3U;
    memcpy(data + offset, value, length);
    return offset + ((length + 3U) & ~3U);
}

oserr_t
OSDeviceIOCtl(uuid_t deviceId, enum OSIOCtlRequest request, void* buffer, size_t length)
{
    static const char                 compatible[] = "brcm,hdmi0";
    struct DeviceFirmwareNodeHeader   header = { .Version = DEVICE_FIRMWARE_NODE_VERSION, .PropertyCount = 1U };
    struct DeviceFirmwareNodeRequest* chunk = buffer;
    uint32_t                          end = sizeof(header);
    oserr_t                           status;

    assert(request == OSIOCTLREQUEST_FIRMWARE_NODE && length == sizeof(*chunk));
    status = __Record(HostFirmwareNode, deviceId);
    if (status != OS_EOK) {
        return status;
    }
    assert(__NodeSlot(deviceId) == BcmDisplayNodeHdmi0 && chunk->Depth == 0 && chunk->Offset == 0);

    end = __AddProperty(chunk->Data, end, "compatible", compatible, sizeof(compatible));
    if (g_host.InterruptNames != NULL) {
        end = __AddProperty(chunk->Data, end, "interrupt-names", g_host.InterruptNames,
                            (uint32_t)g_host.InterruptNamesLength);
        header.PropertyCount++;
    }
    assert(end <= sizeof(chunk->Data));
    header.Length = end;
    memcpy(chunk->Data, &header, sizeof(header));
    chunk->Length = end;
    chunk->Count = end;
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
    struct BcmDisplayImage* image;

    (void)dma;
    (void)backing;
    image = calloc(1, sizeof(*image));
    assert(image != NULL);
    g_host.LiveImages++;
    image->DeviceAddress = 0x10000000ULL * g_host.LiveImages;
    image->Size = size;
    memset(storageOut, 0, sizeof(*storageOut));
    storageOut->Storage = image;
    storageOut->Size = size;
    storageOut->Token.Options.TargetGlobalHandleID = (uuid_t)receiver;
    return OS_EOK;
}

oserr_t
BcmDisplayStorageDestroy(struct BcmDisplayImage* image)
{
    // The kernel keeps a mapping that a scanout use still names.
    for (uint32_t i = 0; i < __HOST_USES; i++) {
        if (g_host.Uses[i].Use != NULL && g_host.Uses[i].Image == image) {
            return OS_EBUSY;
        }
    }
    free(image);
    g_host.LiveImages--;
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
    *tokenOut = ModuleHostSharedToken(404U);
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
    struct __ScanoutUse* unused = NULL;
    oserr_t              status;

    status = __Record(HostStorageBeginUse, 0);
    if (status != OS_EOK) {
        return status;
    }

    // A use names one mapping until it ends.
    for (uint32_t i = 0; i < __HOST_USES; i++) {
        if (g_host.Uses[i].Use == use) {
            printf("module_host: a scanout use that is open was begun again\n");
            abort();
        }
        if (g_host.Uses[i].Use == NULL && unused == NULL) {
            unused = &g_host.Uses[i];
        }
    }
    assert(unused != NULL);
    unused->Use = use;
    unused->Image = image;
    return OS_EOK;
}

oserr_t
BcmDisplayStorageEndUse(struct DMAUse* use)
{
    oserr_t status;

    status = __Record(HostStorageEndUse, 0);
    if (status != OS_EOK) {
        return status;
    }
    for (uint32_t i = 0; i < __HOST_USES; i++) {
        if (g_host.Uses[i].Use == use) {
            g_host.Uses[i] = (struct __ScanoutUse) { 0 };
        }
    }
    return OS_EOK;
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

static const struct DisplayControlCheck g_controlCheck = {
    .Check = __AllowControl,
    .CheckConsole = __AllowControl,
    .Context = NULL
};

const struct DisplayControlCheck*
DisplayCapabilityControlCheck(void)
{
    return &g_controlCheck;
}

// switch_test.c links the real display-common and has its own event senders. The
// other tests use the stand-ins below.
#ifndef MODULE_HOST_REAL_DISPLAY

static int g_displayService;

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
    (void)control;
    (void)events;
    g_host.Backend = *backend;
    g_host.Handles = *handles;
    *serviceOut = (struct DisplayService*)&g_displayService;
    return __Record(HostServiceCreate, info->DeviceGeneration);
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

oserr_t
DisplayServiceDestroy(struct DisplayService* service)
{
    (void)service;
    return OS_EOK;
}

oserr_t
DisplayServiceOutputStopped(struct DisplayService* service, uint32_t output)
{
    (void)service;

    // display-common frees released images in this call, so no use may be open.
    assert(ModuleHostOpenUses() == 0U);
    return __Record(HostOutputStopped, output);
}

oserr_t
DisplayServiceOutputChanged(struct DisplayService* service, uint32_t output, enum DisplayOutputState state)
{
    assert(service == (struct DisplayService*)&g_displayService);
    if (!ModuleHostLockHeld()) {
        g_host.LockFaults++;
    }
    if (output != 0U) {
        return OS_ENOENT;
    }
    return __Record(HostOutputChanged, (uint64_t)state);
}

#endif //!MODULE_HOST_REAL_DISPLAY

const struct DisplaySessionHandleOps*
ModuleHostDisplayHandles(void)
{
    return &g_host.Handles;
}

oserr_t
DisplayProtocolAttach(
    gracht_server_t*       server,
    struct DisplayService* service,
    DisplayAuthenticateFn  authenticate,
    struct usched_mtx*     lock)
{
    (void)server;
    (void)service;
    (void)authenticate;

    // The requests of the contract take the lock of the module's other jobs.
    if (lock == NULL || (g_host.Device != NULL && lock != g_host.Device->ModuleLock)) {
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

oserr_t
DisplayProtocolDetach(gracht_server_t* server)
{
    (void)server;
    return OS_EOK;
}

#ifndef MODULE_HOST_REAL_DISPLAY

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

#endif //!MODULE_HOST_REAL_DISPLAY

/////////////////////////////////////////////////////////////////////////////
// Hardware backend stand-in.

// Once the service runs, every call into the hardware layer needs the module lock.
static void
__NeedLock(void)
{
    if (g_host.Device != NULL && g_host.Device->Stage == BcmDisplayDeviceServing && !ModuleHostLockHeld()) {
        g_host.LockFaults++;
    }
}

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

    // The output must be off, or its last stop must have failed.
    __NeedLock();
    assert(hw->OutputState != BcmDisplayOutputOn);

    // The plane must have the size of the mode.
    assert(plane->Width == mode->Timing.HActive && plane->Height == mode->Timing.VActive);
    g_host.EnableMode = *mode;
    status = __Record(HostHwEnableOutput, 0);
    if (status != OS_EOK) {
        // The plane list was written, and everything is stopped again.
        hw->NextSlotIndex ^= 1U;
        hw->OutputState = g_host.StopStuck ? BcmDisplayOutputStopFailed : BcmDisplayOutputOff;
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

    __NeedLock();
    if (hw->OutputState != BcmDisplayOutputOn) {
        return OS_EBUSY;
    }
    assert(plane->Width == g_host.EnableMode.Timing.HActive && plane->Height == g_host.EnableMode.Timing.VActive);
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

    __NeedLock();
    status = __Record(HostHwDisableOutput, 0);
    if (status == OS_EOK && g_host.StopStuck) {
        status = OS_ETIMEOUT;
    }
    if (status != OS_EOK) {
        hw->OutputState = BcmDisplayOutputStopFailed;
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
    __NeedLock();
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

static oserr_t
__HwReadHotplug(struct BcmDisplayHw* hw, struct BcmDisplayHotplug* hotplugOut)
{
    oserr_t status;

    (void)hw;
    __NeedLock();
    status = __Record(HostHwReadHotplug, 0);
    if (status != OS_EOK) {
        return status;
    }
    hotplugOut->RawValue = g_host.HotplugValue;
    hotplugOut->State = (g_host.HotplugValue & 1U) != 0 ? BcmDisplayMonitorConnected : BcmDisplayMonitorAbsent;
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
    .ReadHotplug = __HwReadHotplug,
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
    bool  module = g_host.Device != NULL && g_host.Device->ModuleLock == mutex;
    void (*action)(void* context) = NULL;

    pthread_mutex_lock(&g_locks.Guard);
    while (mutex->references != 0) {
        if (!module || !g_locks.WaitingAllowed || pthread_equal(g_locks.ModuleOwner, pthread_self())) {
            printf("module_host: a held usched mutex was locked again, which waits for ever\n");
            abort();
        }
        g_locks.Waiters++;
        pthread_cond_signal(&g_locks.Blocked);
        pthread_cond_wait(&g_locks.Released, &g_locks.Guard);
        g_locks.Waiters--;
    }
    mutex->references++;
    if (module) {
        g_locks.ModuleOwner = pthread_self();
        g_host.LockCount++;
        action = g_host.LockAction;
        g_host.LockAction = NULL;
    }
    pthread_mutex_unlock(&g_locks.Guard);
    if (action != NULL) {
        action(g_host.LockActionContext);
    }
}

void
usched_mtx_unlock(struct usched_mtx* mutex)
{
    pthread_mutex_lock(&g_locks.Guard);
    assert(mutex->references == 1);
    mutex->references--;
    pthread_cond_signal(&g_locks.Released);
    pthread_mutex_unlock(&g_locks.Guard);
}

void
usched_cnd_init(struct usched_cnd* condition)
{
    memset(condition, 0, sizeof(*condition));
}

// Gives the turn to a job, or back to the test with NULL, and waits for the own one.
static void
__PassTurn(struct __Job* next)
{
    pthread_mutex_lock(&g_turn.Guard);
    g_turn.Job = next;
    pthread_cond_broadcast(&g_turn.Changed);
    while (g_turn.Job != t_job) {
        pthread_cond_wait(&g_turn.Changed, &g_turn.Guard);
    }
    pthread_mutex_unlock(&g_turn.Guard);
}

// The wait of a job that ModuleHostStartJob runs. The mutex is free meanwhile.
static int
__JobWait(struct usched_cnd* condition, struct usched_mtx* mutex, uint64_t until)
{
    // Every other job of the module may need the module lock.
    if (ModuleHostLockHeld()) {
        g_host.WaitFaults++;
    }
    (void)__Record(HostJobWait, until);
    t_job->Condition = condition;
    t_job->Until = until;
    t_job->Signalled = false;
    t_job->State = __JobWaiting;
    usched_mtx_unlock(mutex);
    __PassTurn(NULL);
    t_job->State = __JobRunning;
    usched_mtx_lock(mutex);
    if (!t_job->Signalled) {
        errno = ETIME;
        return -1;
    }
    return 0;
}

void
usched_cnd_wait(struct usched_cnd* condition, struct usched_mtx* mutex)
{
    if (t_job != NULL) {
        (void)__JobWait(condition, mutex, 0);
        return;
    }
    printf("module_host: usched_cnd_wait would wait for ever\n");
    abort();
}

int
usched_cnd_timedwait(struct usched_cnd* condition, struct usched_mtx* mutex, const struct timespec* until)
{
    assert(mutex->references == 1);
    if (t_job != NULL) {
        return __JobWait(condition, mutex,
                         (uint64_t)until->tv_sec * UINT64_C(1000000000) + (uint64_t)until->tv_nsec);
    }
    if (g_host.ModuleLock.references != 0) {
        g_host.WaitFaults++;
    }
    (void)__Record(HostSetupWait, 0);
    return -1;
}

void
usched_cnd_notify_one(struct usched_cnd* condition)
{
    for (uint32_t i = 0; i < __HOST_JOBS; i++) {
        struct __Job* job = &g_host.Jobs[i];

        if (job->State == __JobWaiting && job->Condition == condition && !job->Signalled) {
            job->Signalled = true;
            return;
        }
    }
}

void
usched_cnd_notify_all(struct usched_cnd* condition)
{
    for (uint32_t i = 0; i < __HOST_JOBS; i++) {
        if (g_host.Jobs[i].State == __JobWaiting && g_host.Jobs[i].Condition == condition) {
            g_host.Jobs[i].Signalled = true;
        }
    }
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
    if (MonitorHostIsDriver(__Destination(context))) {
        return MonitorHostAwait(flags, timeoutMs);
    }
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

#ifndef MODULE_HOST_REAL_DISPLAY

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

#endif //!MODULE_HOST_REAL_DISPLAY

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
    if (options->ResourceType == GrantTokenResourceTypeSHM) {
        return MonitorHostGrantCreate(handleID, options, tokenOut);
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

    if (MonitorHostIsGrant(controlHandleID)) {
        return MonitorHostGrantRevoke();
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
    if (MonitorHostIsBuffer(handle->ID)) {
        MonitorHostBufferRelease(handle);
        return OS_EOK;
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
    if (MonitorHostIsBuffer(handle->ID)) {
        MonitorHostBufferRelease(handle);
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
    if (__Record(HostJobQueue, 0) != OS_EOK) {
        return UUID_INVALID;
    }
    for (uint32_t i = 0; i < __HOST_JOBS; i++) {
        if (g_host.Jobs[i].State == __JobNone) {
            g_host.Jobs[i] = (struct __Job) {
                .Function = function,
                .Argument = argument,
                .State = __JobQueued,
                .Request = __JobGoOn
            };
            return __HOST_JOB_BASE + i;
        }
    }
    printf("module_host: too many jobs\n");
    abort();
}

static struct __Job*
__FindJob(uuid_t jobId)
{
    if (jobId < __HOST_JOB_BASE || jobId >= __HOST_JOB_BASE + __HOST_JOBS ||
        g_host.Jobs[jobId - __HOST_JOB_BASE].State == __JobNone) {
        return NULL;
    }
    return &g_host.Jobs[jobId - __HOST_JOB_BASE];
}

void
ModuleHostRunJob(uuid_t jobId)
{
    struct __Job* job = __FindJob(jobId);

    assert(job != NULL && job->State == __JobQueued);
    job->State = __JobRunning;
    job->Function(job->Argument, job);
    job->State = __JobEnded;
}

static void*
__JobThread(void* argument)
{
    t_job = argument;
    pthread_mutex_lock(&g_turn.Guard);
    while (g_turn.Job != t_job) {
        pthread_cond_wait(&g_turn.Changed, &g_turn.Guard);
    }
    pthread_mutex_unlock(&g_turn.Guard);

    t_job->State = __JobRunning;
    t_job->Function(t_job->Argument, t_job);
    t_job->State = __JobEnded;

    // The test goes on. This thread has no other turn.
    pthread_mutex_lock(&g_turn.Guard);
    g_turn.Job = NULL;
    pthread_cond_broadcast(&g_turn.Changed);
    pthread_mutex_unlock(&g_turn.Guard);
    return NULL;
}

// Lets the job run until it waits or ends.
static void
__GiveJobTurn(struct __Job* job)
{
    assert(t_job == NULL);
    __PassTurn(job);
    if (job->State == __JobEnded) {
        assert(pthread_join(job->Thread, NULL) == 0);
    }
}

void
ModuleHostStartJob(uuid_t jobId)
{
    struct __Job* job = __FindJob(jobId);

    assert(job != NULL && job->State == __JobQueued);
    assert(pthread_create(&job->Thread, NULL, __JobThread, job) == 0);
    __GiveJobTurn(job);
}

bool
ModuleHostWakeJob(uuid_t jobId)
{
    struct __Job* job = __FindJob(jobId);

    assert(job != NULL && job->State == __JobWaiting);
    if (!job->Signalled) {
        return false;
    }
    __GiveJobTurn(job);
    return true;
}

void
ModuleHostPassDeadline(uuid_t jobId)
{
    struct __Job* job = __FindJob(jobId);

    assert(job != NULL && job->State == __JobWaiting && !job->Signalled && job->Until != 0);
    if (g_host.ClockNs < job->Until) {
        g_host.ClockNs = job->Until;
    }
    __GiveJobTurn(job);
}

bool
ModuleHostJobWaits(uuid_t jobId, uint64_t* untilOut)
{
    struct __Job* job = __FindJob(jobId);

    if (job == NULL || job->State != __JobWaiting) {
        return false;
    }
    *untilOut = job->Until;
    return true;
}

bool
ModuleHostJobQueued(uuid_t jobId)
{
    struct __Job* job = __FindJob(jobId);

    return job != NULL && job->State == __JobQueued;
}

void*
ModuleHostToken(void)
{
    return &g_host.TestJob;
}

void
ModuleHostCancelDuring(enum ModuleHostCall call, uint32_t occurrence)
{
    g_host.CancelCall = call;
    g_host.CancelOccurrence = occurrence;
}

int
usched_job_cancel(uuid_t jobId)
{
    struct __Job* job = __FindJob(jobId);

    if (job == NULL || job->State == __JobEnded) {
        errno = ENOENT;
        return -1;
    }
    job->Request = __JobCancelled;
    return 0;
}

int
usched_job_join(uuid_t jobId, int* exitCode)
{
    struct __Job* job = __FindJob(jobId);

    if (job == NULL) {
        errno = ENOENT;
        return -1;
    }
    if (job->State == __JobQueued) {
        ModuleHostStartJob(jobId);
    }
    while (job->State == __JobWaiting) {
        if (!job->Signalled) {
            printf("module_host: a join of a job that sleeps and was not woken\n");
            abort();
        }
        __GiveJobTurn(job);
    }
    assert(job->State == __JobEnded);
    *exitCode = 0;
    return 0;
}

bool
usched_is_cancelled(const void* cancellationToken)
{
    return cancellationToken != NULL && ((const struct __Job*)cancellationToken)->Request == __JobCancelled;
}
