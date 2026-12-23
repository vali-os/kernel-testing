/**
 * Copyright 2026, Philip Meulengracht
 *
 * Host stand-ins for the calls that modules/graphics/bcm-display/module
 * platform.c, service.c, interrupt.c and render.c make into libddk, libos,
 * usched, gracht, syslogd, deviced, the graphics service, display-common,
 * storage.c and the hardware backend. They behave as the real calls do for
 * what the module relies on:
 * - DeviceSetStage(DeviceStop) is refused with OS_EBUSY while the node still
 *   has an open DMA context (scaler node) or a reserved interrupt line, as deviced's
 *   __PlatformInUse does.
 * - DeviceSetStage(DeviceStart) needs a prepared node and an open DMA context.
 * - The interrupt lines, one for each node and entry of its interrupt list. A line is
 *   reserved for one DeviceInterrupt_t, and each of those holds one line. As libddk
 *   and deviced do, the calls refuse a second source for an object that has a line, a
 *   line another object holds, an entry past the end of the list, a node that is not
 *   prepared, a change of a line that is on, and an enable without a handler.
 *   ModuleHostDeliver runs the handler of a line that is on as the kernel does. The
 *   handler gets its own resource table and a function table that knows the signal of
 *   an event, and register calls only for a line that was given a register window.
 *   Any other call stops the test.
 * - deviced's answer to DeviceFirmwareNodeRead for the HDMI0 node, with the
 *   interrupt-names of the Raspberry Pi 4 or 5 (ModuleHostSetTree), or with those of
 *   ModuleHostSetInterruptNames. The checks and lookups of libddk are the real ones.
 * - The hardware backend is a stand-in whose calls are logged like the others.
 *   Its register writing calls are DisableBootPipeline, InitScaler,
 *   EnableOutput, Present and DisableOutput. ProbeScaler and DumpState only
 *   read. Each DumpState answers with a scaler line one higher than the last,
 *   so two readings differ. ReadHotplug only reads too, and answers with the
 *   register word of ModuleHostSetHotplug.
 * - The I2C controller, its driver and the monitor behind it are in
 *   monitor_host.h.
 * - The backend keeps the state of the output as the real ones do. It stops the
 *   test when an output that is on is started again, and refuses a present while
 *   the output is not on. It counts a fault for each call without the module lock
 *   once the device serves.
 * - The scanout uses: a use that is open cannot be begun again, and an image whose
 *   use is open cannot be freed (OS_EBUSY), as the kernel keeps its mapping.
 * - With MODULE_HOST_REAL_DISPLAY the calls of display-common below are left out,
 *   and the real library is linked.
 * - OSGetTime answers with the time set by ModuleHostSetClock.
 * - usched: a mutex counts how often it is held, and a second lock of a held
 *   mutex stops the test, as it would wait for ever. ModuleHostAllowLockWait lets
 *   a second thread wait for the module lock. usched_cnd_timedwait
 *   answers at once with a timeout. usched_cnd_wait stops the test, as no
 *   test may wait without a limit. A job that ModuleHostStartJob runs really waits
 *   in both, and the test goes on meanwhile.
 * - deviced: it sends events only after sys_device_subscribe, as the real
 *   one does. get_devices_by_protocol delivers the protocol_device event of
 *   the device set with ModuleHostSetGraphicsDevice at once, through
 *   BcmDisplayRenderDeviceFound, or none.
 * - The graphics service: open, open_progress and close answer with the
 *   status set by ModuleHostSetGraphicsAnswer. open_progress gives a record
 *   token of ModuleHostSetRecordLength bytes and the generation of the
 *   record. The stand-in keeps one session, as the service keeps one for
 *   each caller: a repeated open answers with the same reference and the same
 *   token of its session handle. OSHandleImport checks every field of that
 *   token, uses it up (a second import answers OS_ECANCELLED) and gives a
 *   handle of its own. An open after a close, or after
 *   ModuleHostRestartGraphics, makes a new session with a new token.
 *   SHMBuffer of the attached record token gives the record of
 *   ModuleHostRecord. gracht_client_await_timeout fails with ETIMEDOUT when
 *   armed with ModuleHostFailCall(HostGraphicsAwait, ...). Each await counts
 *   a fault when the module lock or the setup lock is held.
 * - display-common: DisplayServiceRenderSourceDone answers with the status
 *   set by ModuleHostSetDoneAnswer, and on an error ends the source with
 *   Destroy as display-common does. It notes whether the module lock was
 *   held. DisplayServiceRenderProgress notes the time and, when armed with
 *   ModuleHostGiveOnProgress, gives a list to the backend's Present as a
 *   held present does. DisplayServiceRenderWaiting answers as set by
 *   ModuleHostSetWaiting. DisplayServiceOutputChanged needs the service that
 *   DisplayServiceCreate made, answers OS_ENOENT for an output but 0, and counts a lock
 *   fault without the module lock.
 * - The futex (OSFutex), as kernel/sync/futex.c answers: a wait whose word
 *   does not hold the expected value returns OS_EINTERRUPTED at once. A wait
 *   that is queued ends with OS_EOK when the word is woken during it, and
 *   otherwise as set by ModuleHostSetFutexEnd: a wake of the graphics
 *   service (OS_EOK), the deadline (OS_ETIMEOUT) or a failure. A wake
 *   answers OS_EOK when a wait on its word is queued, and OS_ENOENT when none
 *   is. ModuleHostDuringFutexWait runs an action while the next wait is
 *   queued, as another job would while the render wait job waits. Each wait
 *   counts a fault when it is not asynchronous or a lock of the module is
 *   held.
 * - DisplayServiceRenderWaiting answers with the present set by
 *   ModuleHostSetHeld, or with a present not yet seen (deadline zero, no
 *   source) after ModuleHostSetWaiting(true).
 * - The handle service of the session handles (session_handle.c), as
 *   kernel/handles/provider.c, kernel/handles/grants.c and the libos calls
 *   answer: OSNotificationQueueCreate, OSHandleRegisterProvider (only with a
 *   live queue, else OS_ENOENT), OSHandleCreate (only with the live
 *   registration, else OS_ENOENT, or OS_ECANCELLED once it is closed),
 *   OSGrantTokenCreate (checks the flags, the target and the data words as
 *   GrantTokenCreate does, needs the module's own reference of the resource,
 *   else OS_ENOENT, and a scope inside the access mask, else
 *   OS_EPERMISSIONS), OSHandleRelease, OSGrantTokenRevoke (OS_ENOENT once
 *   the token is gone), OSHandleReadCleanup (OS_EINVALPARAMS for a capacity
 *   of zero, IDs in the order they were queued, nothing removed on failure,
 *   and a new wakeup while IDs are left) and OSHandleDestroy. A resource
 *   whose last reference goes joins the queue of its registration, and the
 *   cleanup queue gets a wakeup when that queue was empty, as
 *   __DeleteProviderReference does. A closed registration frees its queued
 *   IDs and queues no more. OSNotificationQueuePost of the registration
 *   gives the cleanup queue a wakeup, other handles answer OS_ENOENT.
 *   OSNotificationQueueWait answers a waiting wakeup at once, and otherwise
 *   runs the action of ModuleHostDuringQueueWait first. A wait that would
 *   still wait for ever stops the test. Each wait counts a fault when it is
 *   not asynchronous or the module lock is held.
 * - Jobs, as librt/libos/uthreads/job.c answers: usched_job_queue keeps the job
 *   and gives its ID, or UUID_INVALID when armed with ModuleHostFailCall. A
 *   queued job runs with ModuleHostRunJob, or when usched_job_join waits for
 *   it. usched_job_cancel of a job that has ended fails with ENOENT, and wakes no job
 *   that waits. A join of a job that waits and was not woken stops the test, as it
 *   would take until the time limit of that wait or for ever.
 * - ModuleHostStartJob runs a job in a thread of its own until it waits. Only one of
 *   the test and its jobs runs at a time, as on the one execution unit of the module.
 * - DisplayServiceSessionHandleClosed records the ID and answers with the
 *   status of ModuleHostSetHandleClosedAnswer. It counts a fault when the
 *   module lock is not held.
 * - ModuleHostStopDuring(call) makes that call run BcmDisplayRenderStop, as
 *   an unload would while the setup job waits for it.
 *   ModuleHostDropDisplayDuring(call) makes that call clear the device's
 *   display service, as a stopped service would.
 * Every call is logged in order (struct ModuleHostEvent), and the n-th call of
 * one kind can be made to fail (ModuleHostFailCall). Every log line of the
 * module is kept (ModuleHostLogContains).
 */

#ifndef __BCM_DISPLAY_TEST_MODULE_HOST_H__
#define __BCM_DISPLAY_TEST_MODULE_HOST_H__

#include <stdbool.h>
#include <stdint.h>
#include "device.h"

/** The calls the stand-ins log. */
enum ModuleHostCall {
    HostSetStagePrepare,
    HostSetStageStart,
    HostSetStageStop,
    HostGetResources,
    HostIoAcquire,
    HostIoRelease,
    HostDmaOpen,
    HostDmaClose,
    HostSelectBacking,
    HostInterruptSelect,
    HostInterruptAllocate,
    HostInterruptSetDescriptor,
    HostInterruptSetHandler,
    HostInterruptAddIo,
    HostInterruptAddMemory,
    HostInterruptEnable,
    HostInterruptDisable,
    HostInterruptDestroy,
    HostEventSignal,
    HostFirmwareNode,
    HostSysLogLookup,
    HostSysLogInhibit,
    HostSysLogAwait,
    HostSysLogInhibitResult,
    HostSysLogUninhibit,
    HostStopFirmware,
    HostHwCreate,
    HostHwProbe,
    HostHwDisableBootPipeline,
    HostHwInitScaler,
    HostHwEnableOutput,
    HostHwPresent,
    HostHwDisableOutput,
    HostHwReadActiveList,
    HostHwDumpState,
    HostHwReadHotplug,
    HostHwDestroy,
    HostListTaken,
    HostOutputStopped,
    HostOutputChanged,
    HostStorageBeginUse,
    HostStorageEndUse,
    HostStorageShare,
    HostStorageUnshare,
    HostGetTime,
    HostDeviceSubscribe,
    HostDeviceLookup,
    HostGraphicsOpen,
    HostGraphicsOpenResult,
    HostGraphicsHandleImport,
    HostGraphicsHandleRelease,
    HostGraphicsOpenProgress,
    HostGraphicsOpenProgressResult,
    HostGraphicsClose,
    HostGraphicsCloseResult,
    HostGraphicsAwait,
    HostRequestAbandon,
    HostShmAttach,
    HostShmMap,
    HostShmRelease,
    HostRenderDone,
    HostRenderProgress,
    HostRenderWaiting,
    HostSetupWait,
    HostJobWait,
    HostFutexWait,
    HostFutexWake,
    HostQueueCreate,
    HostQueueDestroy,
    HostRegister,
    HostRegistrationDestroy,
    HostHandleCreate,
    HostHandleRelease,
    HostTokenCreate,
    HostTokenRevoke,
    HostQueueWait,
    HostQueuePost,
    HostReadCleanup,
    HostJobQueue,
    HostSessionHandleClosed,
    HostServiceCreate,
    HostConnectionsQuery,
    HostI2cTransfer,
    HostI2cAwait,
    HostCallKinds
};

/**
 * One logged call.
 * Call: Which call.
 * Value: The node ID of the stage calls, of DMAOpen and of the firmware stop,
 *        the physical base of the register calls, the driver of the graphics
 *        calls, the status of a render source report, the time of
 *        DisplayServiceRenderProgress, the address of the word of a futex
 *        call, the resource ID of OSHandleCreate, OSGrantTokenCreate,
 *        OSHandleRelease, a revoke and DisplayServiceSessionHandleClosed,
 *        the handle of a queue post, the count of IDs a cleanup read gives,
 *        the index of a connections request, the number of an I2C transfer,
 *        MODULE_HOST_LINE of the interrupt calls, the descriptor of an event signal,
 *        the state (enum DisplayOutputState) that DisplayServiceOutputChanged reports,
 *        the end of a job's wait (0 without one), and 0 otherwise.
 */
struct ModuleHostEvent {
    enum ModuleHostCall Call;
    uint64_t            Value;
};

#define MODULE_HOST_MAX_EVENTS 1024U
#define MODULE_HOST_MAX_LINES  1024U
#define MODULE_HOST_LINE_BYTES 256U

// Node IDs of the scaler, pixel valve and HDMI0 nodes.
#define MODULE_HOST_HVS_ID  101U
#define MODULE_HOST_PV_ID   102U
#define MODULE_HOST_HDMI_ID 103U

// The Value of the interrupt calls for the entry of the interrupt list of a node.
#define MODULE_HOST_LINE(node, entry) ((uint64_t)(node) * 100U + (entry))

// The descriptors of a device after ModuleHostReset.
#define MODULE_HOST_FRAME_EVENT   5
#define MODULE_HOST_HOTPLUG_EVENT 6

/** The board whose HDMI0 node the firmware stand-in describes. */
enum ModuleHostTree {
    // Six interrupts, the hot plug lines at entries 4 and 5.
    HostTreePi4 = 0,
    // Five interrupts, the hot plug lines at entries 3 and 4.
    HostTreePi5
};

/** Resets every stand-in and fills device with the three nodes. */
void ModuleHostReset(struct BcmDisplayDevice* device);

/** Frees what ModuleHostReset allocated. */
void ModuleHostDestroy(struct BcmDisplayDevice* device);

// The modes of ModuleHostKeepModes, by their index in the list. Two have the same
// size, so only the timing tells them apart.
#define MODULE_HOST_MODE_1080P60 0U
#define MODULE_HOST_MODE_1080P24 1U
#define MODULE_HOST_MODE_XGA     2U
#define MODULE_HOST_MODE_2160P30 3U
#define MODULE_HOST_MODES        4U

/**
 * Keeps a detection with the four modes above, as detect.c would for a connected
 * monitor. Mode 1 is the preferred one. The first list has the number 7, and each
 * later one the next. ModuleHostDestroy frees it.
 */
void ModuleHostKeepModes(struct BcmDisplayDevice* device, enum BcmDisplaySignal signal, bool vendorPacket);

/** Makes the occurrence-th call of kind call (counted from 1) return status. */
void ModuleHostFailCall(enum ModuleHostCall call, uint32_t occurrence, oserr_t status);

/** Makes the inhibit answer of syslogd carry status. */
void ModuleHostSetInhibitResult(oserr_t status);

/** Makes the syslog service lookup find nothing. */
void ModuleHostSetNoSysLog(void);

/** Sets the list word the stand-in backend reads as active. */
void ModuleHostSetActiveList(uint32_t listWord);

/** Sets the monotonic time OSGetTime answers with, in nanoseconds. */
void ModuleHostSetClock(uint64_t nanoseconds);

/** The logged calls and their count. */
const struct ModuleHostEvent* ModuleHostEvents(uint32_t* countOut);

/** Index of the first logged call of kind call at or after start, or -1. */
int ModuleHostFind(enum ModuleHostCall call, uint32_t start);

/** Index of the last logged call of kind call, or -1. */
int ModuleHostFindLast(enum ModuleHostCall call);

/** Number of logged calls of kind call, with Value value when matchValue. */
uint32_t ModuleHostCount(enum ModuleHostCall call, bool matchValue, uint64_t value);

/** Number of DevicePrepare calls that succeeded for nodeId. */
uint32_t ModuleHostPreparedCount(uuid_t nodeId);

/** True while the stand-in DMA context of the scaler node is open. */
bool ModuleHostDmaOpen(void);

/** True while an interrupt line of any node is reserved or enabled. */
bool ModuleHostLineReserved(void);

/** Sets the board whose HDMI0 node the firmware stand-in describes. */
void ModuleHostSetTree(enum ModuleHostTree tree);

/**
 * Sets the bytes of "interrupt-names" of the HDMI0 node, or NULL for a node without
 * that property. The number of interrupts stays that of the board.
 */
void ModuleHostSetInterruptNames(const char* names, size_t length);

/** True while the line is reserved, and while it is on. */
bool ModuleHostLineHeld(uuid_t node, uint32_t entry);
bool ModuleHostLineOn(uuid_t node, uint32_t entry);

/**
 * Fires an interrupt line. The handler runs when the line is on, and must answer
 * IRQSTATUS_HANDLED. @return Whether it ran.
 */
bool ModuleHostDeliver(uuid_t node, uint32_t entry);

/** Takes the signals of an event descriptor, as a read of it does. */
uint32_t ModuleHostTakeSignals(int descriptor);

/** Number of log lines that contain text. */
uint32_t ModuleHostLogContains(const char* text);

/** Index of the last log line that contains text, or -1. */
int ModuleHostFindLine(const char* text);

/** Number of log lines written while the module lock was held. */
uint32_t ModuleHostLinesUnderLock(void);

/** Prints the logged calls and log lines to stdout. */
void ModuleHostPrint(void);

/** The mode of the last EnableOutput call. */
const struct BcmDisplayOutputMode* ModuleHostEnableMode(void);

/**
 * Sets the word ReadHotplug of the stand-in backend answers with. With bit 0 clear the
 * cable is out, and the monitor of monitor_host.h answers no transfer.
 */
void ModuleHostSetHotplug(uint32_t value);

/** Whether bit 0 of that word is set. */
bool ModuleHostCableIn(void);

/** Moves the monotonic time of OSGetTime on. */
void ModuleHostAdvanceClock(uint64_t nanoseconds);

/** Logs a call of another stand-in and returns the status it must answer with. */
oserr_t ModuleHostNoteCall(enum ModuleHostCall call, uint64_t value);

/**
 * Names the device whose module lock ModuleHostLockHeld looks at.
 * ModuleHostRenderReset does it as well.
 */
void ModuleHostUseDevice(struct BcmDisplayDevice* device);

/** Runs action(context) once, inside the next call of kind call. */
void ModuleHostDuringCall(enum ModuleHostCall call, void (*action)(void* context), void* context);

/** Runs action(context) once, right after the module lock is taken next. */
void ModuleHostDuringLock(void (*action)(void* context), void* context);

/**
 * Lets another thread wait for the module lock while it is held, as another job
 * would. Without it, or in the thread that holds the lock, such a wait stops the
 * test.
 */
void ModuleHostAllowLockWait(bool allowed);

/** Waits until another thread waits for the module lock. */
void ModuleHostAwaitLockWaiter(void);

/**
 * Number of calls into the backend that were made without the module lock while
 * the device of ModuleHostUseDevice was serving, and of reports of a changed output
 * without it.
 */
uint32_t ModuleHostLockFaults(void);

/** Images that BcmDisplayStorageCreate made and BcmDisplayStorageDestroy did not free. */
uint32_t ModuleHostLiveImages(void);

/** Scanout uses that are begun and not ended. */
uint32_t ModuleHostOpenUses(void);

/** Makes every stop of the output fail, also the one after a failed start. */
void ModuleHostSetStopStuck(bool stuck);

/** Whether the module lock is held now. */
bool ModuleHostLockHeld(void);

/** How often the module lock of that device was taken. */
uint32_t ModuleHostLockCount(void);

/** Runs a queued job until it ends. */
void ModuleHostRunJob(uuid_t jobId);

/**
 * Runs a queued job in a thread of its own until it waits on a condition or ends.
 * It goes on with ModuleHostWakeJob, ModuleHostPassDeadline or usched_job_join.
 */
void ModuleHostStartJob(uuid_t jobId);

/**
 * Lets a waiting job go on when its condition was signalled, until it waits again or
 * ends. @return false when it was not signalled. The job still waits then.
 */
bool ModuleHostWakeJob(uuid_t jobId);

/**
 * Moves the clock to the end of a job's wait and lets it go on, until it waits again
 * or ends. The wait must have an end, and nothing may have signalled it.
 */
void ModuleHostPassDeadline(uuid_t jobId);

/** Whether the job waits on a condition. untilOut receives the end, 0 without one. */
bool ModuleHostJobWaits(uuid_t jobId, uint64_t* untilOut);

/** Whether the job is still to run. */
bool ModuleHostJobQueued(uuid_t jobId);

/** The token a job that never ends gets, for calls the test makes itself. */
void* ModuleHostToken(void);

/** Makes the occurrence-th call of kind call cancel every job and that token. */
void ModuleHostCancelDuring(enum ModuleHostCall call, uint32_t occurrence);

/** The display backend that service.c gave to DisplayServiceCreate. */
const struct DisplayBackend* ModuleHostDisplayBackend(void);

/////////////////////////////////////////////////////////////////////////////
// Render sources (render.c) and the worker report (service.c).

// The device ID that OSServiceGetDevice answers with.
#define MODULE_HOST_DEVICED_ID 2U

/**
 * The last render source report the module made.
 * Image: The image key it named.
 * Source: The source, NULL for a failed attach.
 * Generation: The session generation it named.
 * Status: Its status.
 * ModuleLockHeld: Whether the module lock was held during the report.
 * SetupLockHeld: Whether the setup lock was held during the report.
 */
struct ModuleHostReport {
    struct DisplayImageKey Image;
    void*                  Source;
    uint64_t               Generation;
    oserr_t                Status;
    bool                   ModuleLockHeld;
    bool                   SetupLockHeld;
};

/**
 * @brief Makes device ready for render source tests: the module lock of the
 * stand-ins, the state of the setup job, and the device the deviced
 * stand-in reports to.
 */
void ModuleHostRenderReset(struct BcmDisplayDevice* device);

/**
 * @brief Sets the device and driver that deviced names for the graphics
 * protocol. A device of UUID_INVALID makes deviced name none.
 */
void ModuleHostSetGraphicsDevice(uuid_t deviceId, uuid_t driverId);

/** Sets the status the graphics service answers call (Open, OpenProgress or Close) with. */
void ModuleHostSetGraphicsAnswer(enum ModuleHostCall call, oserr_t status);

/**
 * Ends the session of the graphics service stand-in, as a restart of the
 * service does. The next open makes a new one.
 */
void ModuleHostRestartGraphics(void);

/** Makes the next session token of the graphics service carry a wrong version. */
void ModuleHostSetBadSessionToken(void);

/** Session handles of the graphics service that the module holds. */
uint32_t ModuleHostGraphicsHandles(void);

/** Sets the session generation open_progress names. */
void ModuleHostSetOpenProgressGeneration(uint64_t generation);

/** Sets the length of the record token that open_progress gives. */
void ModuleHostSetRecordLength(uint32_t length);

/** The record the attached record token maps to. */
GraphicsProgressRecord_t* ModuleHostRecord(void);

/** Number of record attachments not released. */
uint32_t ModuleHostRecordAttachments(void);

/** Sets the answer of DisplayServiceRenderSourceDone. */
void ModuleHostSetDoneAnswer(oserr_t status);

/** The last report of DisplayServiceRenderSourceDone. */
const struct ModuleHostReport* ModuleHostLastReport(void);

/**
 * Number of graphics awaits that were not asynchronous, had no time limit,
 * or were made while the module lock or the setup lock was held.
 */
uint32_t ModuleHostWaitFaults(void);

/** Makes the next call of kind call run BcmDisplayRenderStop first. */
void ModuleHostStopDuring(enum ModuleHostCall call);

/**
 * Makes the next call of kind call clear the display service of the device,
 * as a stop of the service would while the setup job waits for that call.
 */
void ModuleHostDropDisplayDuring(enum ModuleHostCall call);

/** Makes SHMBuffer of the record give no address after a successful mapping. */
void ModuleHostSetRecordAddressless(void);

/** Makes the next DisplayServiceRenderProgress give a list to the backend. */
void ModuleHostGiveOnProgress(void);

/**
 * Makes DisplayServiceRenderWaiting answer true with a present that
 * display-common has not seen yet (deadline zero, no source), or false.
 */
void ModuleHostSetWaiting(bool waiting);

/**
 * Makes DisplayServiceRenderWaiting answer true with the held present of
 * source, the Changes value of its last reading and its deadline.
 */
void ModuleHostSetHeld(void* source, uint32_t changes, uint64_t deadline);

/** How a queued futex wait ends when the module does not wake its word. */
enum ModuleHostFutexEnd {
    // The graphics service woke the word: OS_EOK.
    HostFutexServiceWake,
    // The deadline passed: OS_ETIMEOUT.
    HostFutexDeadline,
    // The call failed with the status given to ModuleHostSetFutexEnd.
    HostFutexFailure
};

/**
 * One futex wait of the module.
 * Word: The address it waited on.
 * Expected: The value it named.
 * Deadline: Its deadline in nanoseconds, 0 without one.
 * Flags: Its flags.
 * Status: What the stand-in answered.
 */
struct ModuleHostFutexWait {
    const void* Word;
    int         Expected;
    uint64_t    Deadline;
    int         Flags;
    oserr_t     Status;
};

/** Sets how the next queued futex waits end. failure is used for HostFutexFailure. */
void ModuleHostSetFutexEnd(enum ModuleHostFutexEnd end, oserr_t failure);

/** Runs action(context) once, while the next futex wait is queued. */
void ModuleHostDuringFutexWait(void (*action)(void* context), void* context);

/** The last futex wait of the module. */
const struct ModuleHostFutexWait* ModuleHostLastFutexWait(void);

/** The shared token of an image whose export ID is exportId. */
GrantToken_t ModuleHostSharedToken(uuid_t exportId);

/////////////////////////////////////////////////////////////////////////////
// The handle service of the session handles (session_handle.c).

/** Whether the stand-in queue or registration exists. */
enum ModuleHostObjectState {
    HostObjectNone = 0,
    HostObjectLive,
    HostObjectDestroyed
};

/** Whether one party holds a reference of a resource. */
enum ModuleHostReference {
    HostReferenceNone = 0,
    HostReferenceHeld
};

/**
 * The token of a resource.
 * None: OSGrantTokenCreate made none.
 * Active: The unused token holds the module's first reference.
 * Used: An import used it up and took its reference. The control handle
 *       stays until a revoke.
 * Gone: A revoke destroyed its control handle.
 */
enum ModuleHostTokenState {
    HostTokenNone = 0,
    HostTokenActive,
    HostTokenUsed,
    HostTokenGone
};

/**
 * Live: The resource has a reference.
 * Queued: Its last reference went, and its ID waits for OSHandleReadCleanup.
 * Read: OSHandleReadCleanup gave its ID out.
 * Freed: Its registration was closed, so no ID is given out for it.
 */
enum ModuleHostResourceState {
    HostResourceLive = 0,
    HostResourceQueued,
    HostResourceRead,
    HostResourceFreed
};

/**
 * The kernel side of one session handle resource.
 * Module: The module's first reference (OSHandleCreate).
 * Client: The reference an import made.
 */
struct ModuleHostResource {
    uuid_t                       Id;
    enum ModuleHostResourceState State;
    enum ModuleHostReference     Module;
    enum ModuleHostReference     Client;
    enum ModuleHostTokenState    Token;
    GrantToken_t                 TokenValue;
};

/** The resource with this ID, or NULL. */
struct ModuleHostResource* ModuleHostFindResource(uuid_t resourceId);

/** Whether the cleanup queue and the registration exist. */
enum ModuleHostObjectState ModuleHostQueueState(void);
enum ModuleHostObjectState ModuleHostRegistrationState(void);

/** The number of IDs queued for cleanup and not read yet. */
uint32_t ModuleHostPendingCleanups(void);

/** Whether the cleanup queue holds a wakeup. */
bool ModuleHostQueuePosted(void);

/** Gives the cleanup queue a wakeup with no ID behind it, as a stale one. */
void ModuleHostPostQueue(void);

/**
 * Makes count resources whose last reference is gone at once, so their IDs
 * wait for cleanup, as when count clients ended.
 * @return The ID of the first. The others follow it in order.
 */
uuid_t ModuleHostEndClients(uint32_t count);

/**
 * Imports the token of a resource for its group, as the client does. The
 * token must be unused. @return The answer of the import.
 */
oserr_t ModuleHostClientImport(const GrantToken_t* token, uuid_t group);

/** Closes the client's reference of a resource, as the end of its process does. */
void ModuleHostClientRelease(uuid_t resourceId);

/** Runs action(context) once, while the next queue wait has no wakeup. */
void ModuleHostDuringQueueWait(void (*action)(void* context), void* context);

/** Runs action(context) once, after the next cleanup read that succeeds. */
void ModuleHostDuringCleanupRead(void (*action)(void* context), void* context);

/** Sets the answer of DisplayServiceSessionHandleClosed. */
void ModuleHostSetHandleClosedAnswer(oserr_t status);

/**
 * Number of DisplayServiceSessionHandleClosed calls made without the module
 * lock, and of queue waits made with it or without an asynchronous context.
 */
uint32_t ModuleHostHandleFaults(void);

/** Number of usched_job_sleep_us calls. */
uint32_t ModuleHostSleeps(void);

/** The session handle calls service.c gave to DisplayServiceCreate. */
const struct DisplaySessionHandleOps* ModuleHostDisplayHandles(void);

#endif //!__BCM_DISPLAY_TEST_MODULE_HOST_H__
