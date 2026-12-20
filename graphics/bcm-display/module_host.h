/**
 * Copyright 2026, Philip Meulengracht
 *
 * Host stand-ins for the calls that modules/graphics/bcm-display/module
 * platform.c, service.c and interrupt.c make into libddk, libos, gracht,
 * syslogd, display-common, storage.c and the hardware backend. They behave as
 * the real calls do for what the module relies on:
 * - DeviceSetStage(DeviceStop) is refused with OS_EBUSY while the node still
 *   has an open DMA context (scaler node) or a reserved interrupt line (pixel
 *   valve node), as deviced's __StageCheckIdle does.
 * - DeviceSetStage(DeviceStart) needs a prepared node and an open DMA context.
 * - The hardware backend is a stand-in whose calls are logged like the others.
 *   Its register writing calls are DisableBootPipeline, InitScaler,
 *   EnableOutput, Present and DisableOutput. ProbeScaler and DumpState only
 *   read. Each DumpState answers with a scaler line one higher than the last,
 *   so two readings differ.
 * - OSGetTime answers with the time set by ModuleHostSetClock.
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
    HostInterruptDestroy,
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
    HostHwDestroy,
    HostListTaken,
    HostStorageBeginUse,
    HostStorageEndUse,
    HostGetTime,
    HostCallKinds
};

/**
 * One logged call.
 * Call: Which call.
 * Value: The node ID of the stage calls, of DMAOpen and of the firmware stop,
 *        the physical base of the register calls, and 0 otherwise.
 */
struct ModuleHostEvent {
    enum ModuleHostCall Call;
    uint64_t            Value;
};

#define MODULE_HOST_MAX_EVENTS 256U
#define MODULE_HOST_MAX_LINES  64U
#define MODULE_HOST_LINE_BYTES 256U

// Node IDs of the scaler, pixel valve and HDMI0 nodes.
#define MODULE_HOST_HVS_ID  101U
#define MODULE_HOST_PV_ID   102U
#define MODULE_HOST_HDMI_ID 103U

/** Resets every stand-in and fills device with the three nodes. */
void ModuleHostReset(struct BcmDisplayDevice* device);

/** Frees what ModuleHostReset allocated. */
void ModuleHostDestroy(struct BcmDisplayDevice* device);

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

/** True while the pixel valve interrupt line is reserved or enabled. */
bool ModuleHostLineReserved(void);

/** Number of log lines that contain text. */
uint32_t ModuleHostLogContains(const char* text);

/** Prints the logged calls and log lines to stdout. */
void ModuleHostPrint(void);

/** The display backend that service.c gave to DisplayServiceCreate. */
const struct DisplayBackend* ModuleHostDisplayBackend(void);

#endif //!__BCM_DISPLAY_TEST_MODULE_HOST_H__
