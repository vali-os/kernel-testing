/**
 * Copyright 2026, Philip Meulengracht
 *
 * Host tests compiling modules/graphics/bcm-display/module platform.c,
 * service.c and interrupt.c unchanged against the stand-ins of
 * module_host.c. Covers the order of the start and the stop, what a failure
 * before and after the firmware stop leaves behind, the hot plug lines and their
 * fast handler, the report of a display
 * list the scaler does not take with its two register readings, and the count
 * of frame interrupts since the output start.
 */

#include <assert.h>
#include <ddk/devices/resources.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "module_host.h"

#define __DARK_SCREEN_LINE "the display was taken from the firmware, but the bring-up failed"

static const uuid_t g_nodeIds[BcmDisplayNodeCount] = { MODULE_HOST_HVS_ID, MODULE_HOST_PV_ID, MODULE_HOST_HDMI_ID };

// True when no backend call that writes display registers was logged before
// index end.
static bool
__NoDisplayWritesBefore(int end)
{
    static const enum ModuleHostCall writes[] = {
        HostHwDisableBootPipeline, HostHwInitScaler, HostHwEnableOutput, HostHwPresent, HostHwDisableOutput
    };

    for (size_t i = 0; i < sizeof(writes) / sizeof(writes[0]); i++) {
        int index = ModuleHostFind(writes[i], 0);
        if (index >= 0 && (end < 0 || index < end)) {
            return false;
        }
    }
    return true;
}

// Checks what a stop must leave: every step undone, each node that was
// prepared sent DeviceStop exactly once and no stop refused, the DMA context
// closed and every interrupt line freed before the first DeviceStop.
static bool
__FullyStopped(const struct BcmDisplayDevice* device)
{
    int firstStop = ModuleHostFind(HostSetStageStop, 0);
    int dmaClose = ModuleHostFind(HostDmaClose, 0);
    int lineDestroy = ModuleHostFindLast(HostInterruptDestroy);

    if (device->StartStep != BcmDisplayStartNone || device->PreparedNodeCount != 0 || device->Hw != NULL) {
        return false;
    }
    for (uint32_t i = 0; i < BcmDisplayNodeCount; i++) {
        if (ModuleHostCount(HostSetStageStop, true, g_nodeIds[i]) != ModuleHostPreparedCount(g_nodeIds[i])) {
            return false;
        }
    }
    if (ModuleHostDmaOpen() || ModuleHostLineReserved()) {
        return false;
    }
    if ((dmaClose >= 0 && dmaClose > firstStop) || (lineDestroy >= 0 && lineDestroy > firstStop)) {
        return false;
    }
    return ModuleHostLogContains("DeviceStop failed") == 0;
}

static void
__TestStartAndStopOrder(void)
{
    struct BcmDisplayDevice device;
    int                     firmwareStop;
    int                     inhibit;
    int                     firstStop;

    ModuleHostReset(&device);
    assert(BcmDisplayPlatformStart(&device) == OS_EOK);
    assert(device.StartStep == BcmDisplayStartHardwareInit);
    assert(device.PreparedNodeCount == BcmDisplayNodeCount);
    assert(device.SysLogState == BcmDisplaySysLogInhibitedForBoot);

    // Every step that can fail without a display register write comes before
    // the syslog inhibit, and the inhibit comes before the firmware stop.
    firmwareStop = ModuleHostFind(HostStopFirmware, 0);
    inhibit = ModuleHostFind(HostSysLogInhibitResult, 0);
    assert(firmwareStop >= 0 && inhibit >= 0 && inhibit < firmwareStop);
    assert(ModuleHostFindLast(HostSetStagePrepare) < inhibit);
    assert(ModuleHostFindLast(HostGetResources) < inhibit);
    assert(ModuleHostFindLast(HostIoAcquire) < inhibit);
    assert(ModuleHostFind(HostHwProbe, 0) < inhibit);
    assert(ModuleHostFind(HostDmaOpen, 0) < inhibit);
    assert(ModuleHostFind(HostSelectBacking, 0) < inhibit);
    assert(ModuleHostFind(HostSetStageStart, 0) < inhibit);
    assert(ModuleHostFind(HostInterruptAllocate, 0) < inhibit);
    assert(ModuleHostFind(HostInterruptAddMemory, 0) < inhibit);

    // Nothing that changes the display runs before the firmware stop.
    assert(ModuleHostFind(HostInterruptEnable, 0) > firmwareStop);
    assert(__NoDisplayWritesBefore(firmwareStop));
    assert(ModuleHostFind(HostHwInitScaler, 0) > ModuleHostFind(HostHwDisableBootPipeline, 0));

    // The stop: the output first, the DMA context and the interrupt line
    // before any DeviceStop, each node stopped once, syslogd left inhibited.
    assert(BcmDisplayPlatformStop(&device) == OS_EOK);
    firstStop = ModuleHostFind(HostSetStageStop, 0);
    assert(ModuleHostFind(HostHwDisableOutput, 0) >= 0);
    assert(ModuleHostFind(HostHwDisableOutput, 0) < ModuleHostFind(HostInterruptDestroy, 0));
    assert(ModuleHostFind(HostDmaClose, 0) < firstStop);
    assert(ModuleHostFindLast(HostInterruptDestroy) < firstStop);
    for (uint32_t i = 0; i < BcmDisplayNodeCount; i++) {
        assert(ModuleHostCount(HostSetStageStop, true, g_nodeIds[i]) == 1U);
    }
    assert(ModuleHostCount(HostSysLogUninhibit, false, 0) == 0U);
    assert(device.SysLogState == BcmDisplaySysLogInhibitedForBoot);
    assert(__FullyStopped(&device));

    // A second start after the firmware stop leaves syslogd inhibited and
    // does not ask it again.
    assert(BcmDisplayPlatformStart(&device) == OS_EOK);
    assert(ModuleHostCount(HostSysLogInhibit, false, 0) == 1U);
    assert(BcmDisplayPlatformStop(&device) == OS_EOK);
    assert(ModuleHostCount(HostSysLogUninhibit, false, 0) == 0U);
    ModuleHostDestroy(&device);
}

struct __FailPoint {
    const char*         Name;
    enum ModuleHostCall Call;
    uint32_t            Occurrence;
};

static const struct __FailPoint g_beforeFirmwareStop[] = {
    { "DevicePrepare of the scaler", HostSetStagePrepare, 1 },
    { "DevicePrepare of the pixel valve", HostSetStagePrepare, 2 },
    { "DevicePrepare of HDMI0", HostSetStagePrepare, 3 },
    { "scaler resources", HostGetResources, 1 },
    { "pixel valve resources", HostGetResources, 2 },
    { "HDMI0 resources", HostGetResources, 3 },
    { "scaler mapping", HostIoAcquire, 1 },
    { "pixel valve mapping", HostIoAcquire, 2 },
    { "HDMI0 phy mapping", HostIoAcquire, 5 },
    { "backend creation", HostHwCreate, 1 },
    { "scaler probe", HostHwProbe, 1 },
    { "DMAOpen", HostDmaOpen, 1 },
    { "scanout memory choice", HostSelectBacking, 1 },
    { "DeviceStart", HostSetStageStart, 1 },
    { "interrupt source", HostInterruptSelect, 1 },
    { "interrupt reservation", HostInterruptAllocate, 1 },
    { "interrupt event", HostInterruptSetDescriptor, 1 },
    { "interrupt handler", HostInterruptSetHandler, 1 },
    { "interrupt registers", HostInterruptAddIo, 1 },
    { "interrupt memory", HostInterruptAddMemory, 1 },
    { "inhibit send", HostSysLogInhibit, 1 },
    { "inhibit answer", HostSysLogAwait, 1 },
    { "inhibit result", HostSysLogInhibitResult, 1 },
};

// A failure of the inhibit or of anything before it must end the bring-up
// before the firmware hears of it, with the display untouched.
static void
__CheckFailureBeforeFirmwareStop(const char* name, struct BcmDisplayDevice* device, oserr_t status)
{
    bool passed = status != OS_EOK &&
                  ModuleHostCount(HostStopFirmware, false, 0) == 0U &&
                  ModuleHostCount(HostInterruptEnable, false, 0) == 0U &&
                  __NoDisplayWritesBefore(-1) &&
                  ModuleHostLogContains(__DARK_SCREEN_LINE) == 0U &&
                  ModuleHostCount(HostSysLogUninhibit, false, 0) == 0U &&
                  device->SysLogState == BcmDisplaySysLogActive &&
                  __FullyStopped(device);
    if (!passed) {
        printf("module_test: failure of %s before the firmware stop left the wrong state\n", name);
        ModuleHostPrint();
    }
    assert(passed);
}

static void
__TestFailureBeforeFirmwareStop(void)
{
    struct BcmDisplayDevice device;
    oserr_t                 status;

    for (size_t i = 0; i < sizeof(g_beforeFirmwareStop) / sizeof(g_beforeFirmwareStop[0]); i++) {
        ModuleHostReset(&device);
        ModuleHostFailCall(g_beforeFirmwareStop[i].Call, g_beforeFirmwareStop[i].Occurrence, OS_EDEVFAULT);
        status = BcmDisplayPlatformStart(&device);
        __CheckFailureBeforeFirmwareStop(g_beforeFirmwareStop[i].Name, &device, status);
        ModuleHostDestroy(&device);
    }

    // syslogd answers the inhibit with an error.
    ModuleHostReset(&device);
    ModuleHostSetInhibitResult(OS_EUNKNOWN);
    status = BcmDisplayPlatformStart(&device);
    __CheckFailureBeforeFirmwareStop("the inhibit answer", &device, status);
    assert(ModuleHostLogContains("syslogd could not be inhibited") == 1U);
    ModuleHostDestroy(&device);

    // No syslog service is known.
    ModuleHostReset(&device);
    ModuleHostSetNoSysLog();
    status = BcmDisplayPlatformStart(&device);
    __CheckFailureBeforeFirmwareStop("the syslog lookup", &device, status);
    assert(ModuleHostCount(HostSysLogInhibit, false, 0) == 0U);
    ModuleHostDestroy(&device);
}

static const struct __FailPoint g_afterFirmwareStop[] = {
    { "interrupt enable", HostInterruptEnable, 1 },
    { "boot pipeline stop", HostHwDisableBootPipeline, 1 },
    { "scaler setup", HostHwInitScaler, 1 },
};

static void
__TestFailureAfterFirmwareStop(void)
{
    struct BcmDisplayDevice device;
    oserr_t                 status;
    bool                    passed;

    for (size_t i = 0; i < sizeof(g_afterFirmwareStop) / sizeof(g_afterFirmwareStop[0]); i++) {
        ModuleHostReset(&device);
        ModuleHostFailCall(g_afterFirmwareStop[i].Call, g_afterFirmwareStop[i].Occurrence, OS_EDEVFAULT);
        status = BcmDisplayPlatformStart(&device);
        passed = status != OS_EOK &&
                 ModuleHostCount(HostStopFirmware, false, 0) == 1U &&
                 ModuleHostLogContains(__DARK_SCREEN_LINE) == 1U &&
                 ModuleHostLogContains("The screen stays dark.") == 1U &&
                 ModuleHostCount(HostSysLogUninhibit, false, 0) == 0U &&
                 device.SysLogState == BcmDisplaySysLogInhibitedForBoot &&
                 __FullyStopped(&device);
        if (!passed) {
            printf("module_test: failure of %s after the firmware stop left the wrong state\n",
                   g_afterFirmwareStop[i].Name);
            ModuleHostPrint();
        }
        assert(passed);
        ModuleHostDestroy(&device);
    }

    // A failed firmware stop request only warns, as the design does not
    // decide otherwise and Linux only warns.
    ModuleHostReset(&device);
    ModuleHostFailCall(HostStopFirmware, 1, OS_ETIMEOUT);
    assert(BcmDisplayPlatformStart(&device) == OS_EOK);
    assert(ModuleHostLogContains("DeviceDisplayStopFirmware returned") == 1U);
    assert(device.SysLogState == BcmDisplaySysLogInhibitedForBoot);
    assert(BcmDisplayPlatformStop(&device) == OS_EOK);
    assert(ModuleHostCount(HostSysLogUninhibit, false, 0) == 0U);
    ModuleHostDestroy(&device);
}

static void
__TestStopRetryStopsEachNodeOnce(void)
{
    struct BcmDisplayDevice device;

    ModuleHostReset(&device);
    assert(BcmDisplayPlatformStart(&device) == OS_EOK);

    // The pixel valve refuses its DeviceStop once. A second stop goes on with
    // that node and does not stop HDMI0 again.
    ModuleHostFailCall(HostSetStageStop, 2, OS_ETIMEOUT);
    assert(BcmDisplayPlatformStop(&device) == OS_ETIMEOUT);
    assert(device.StartStep == BcmDisplayStartPrepared);
    assert(device.PreparedNodeCount == 2U);
    assert(BcmDisplayPlatformStop(&device) == OS_EOK);
    assert(device.StartStep == BcmDisplayStartNone);
    assert(ModuleHostCount(HostSetStageStop, true, MODULE_HOST_HDMI_ID) == 1U);
    assert(ModuleHostCount(HostSetStageStop, true, MODULE_HOST_PV_ID) == 2U);
    assert(ModuleHostCount(HostSetStageStop, true, MODULE_HOST_HVS_ID) == 1U);
    ModuleHostDestroy(&device);
}

/////////////////////////////////////////////////////////////////////////////
// The hot plug lines (interrupt.c).

#define __PI4_CONNECTED 4U
#define __PI4_REMOVED   5U

// Both lines are found by name, and are on when the start is done.
static void
__TestHotplugLinesByName(void)
{
    static const struct {
        enum ModuleHostTree Tree;
        enum BcmDisplaySoC  SoC;
        uint32_t            Connected;
        uint32_t            Removed;
        const char*         Line;
    } boards[] = {
        { HostTreePi4, BcmDisplaySoCBcm2711, 4U, 5U, "hpd-connected is interrupt 4 and hpd-removed interrupt 5" },
        { HostTreePi5, BcmDisplaySoCBcm2712, 3U, 4U, "hpd-connected is interrupt 3 and hpd-removed interrupt 4" }
    };

    for (size_t i = 0; i < sizeof(boards) / sizeof(boards[0]); i++) {
        struct BcmDisplayDevice device;

        ModuleHostReset(&device);
        ModuleHostSetTree(boards[i].Tree);
        device.SoC = boards[i].SoC;
        assert(BcmDisplayPlatformStart(&device) == OS_EOK);
        assert(device.Hotplug.Lines == BcmDisplayHotplugLinesTaken);
        for (uint32_t entry = 0; entry < 6U; entry++) {
            bool wanted = entry == boards[i].Connected || entry == boards[i].Removed;

            assert(ModuleHostLineOn(MODULE_HOST_HDMI_ID, entry) == wanted);
        }
        assert(ModuleHostLogContains(boards[i].Line) == 1U);
        assert(ModuleHostLogContains("state is polled") == 0U);

        // Each line has its own counter, and both signal the event of hot plug.
        assert(ModuleHostDeliver(MODULE_HOST_HDMI_ID, boards[i].Connected));
        assert(ModuleHostDeliver(MODULE_HOST_HDMI_ID, boards[i].Connected));
        assert(ModuleHostDeliver(MODULE_HOST_HDMI_ID, boards[i].Removed));
        assert(ModuleHostTakeSignals(MODULE_HOST_HOTPLUG_EVENT) == 3U);
        assert(ModuleHostTakeSignals(MODULE_HOST_FRAME_EVENT) == 0U);
        assert(BcmDisplayHotplugDeliveries(&device, BcmDisplayHotplugLineConnected) == 2U);
        assert(BcmDisplayHotplugDeliveries(&device, BcmDisplayHotplugLineRemoved) == 1U);
        assert(BcmDisplayHotplugDeliveries(&device, BcmDisplayHotplugLineConnected) == 0U);
        assert(BcmDisplayInterruptTake(&device) == 0U);
        assert(BcmDisplayPlatformStop(&device) == OS_EOK);
        assert(__FullyStopped(&device));
        ModuleHostDestroy(&device);
    }
}

// The order of the start: the lines come on after the firmware stop and before the
// display is touched, so an interrupt that the start itself raises is counted.
static void
__TestHotplugLinesInTheStart(void)
{
    struct BcmDisplayDevice device;

    ModuleHostReset(&device);
    assert(BcmDisplayPlatformStart(&device) == OS_EOK);
    assert(ModuleHostFind(HostFirmwareNode, 0) > ModuleHostFind(HostStopFirmware, 0));
    assert(ModuleHostFindLast(HostInterruptEnable) < ModuleHostFind(HostHwDisableBootPipeline, 0));

    // The stop turns the output off first, then frees the lines.
    assert(BcmDisplayPlatformStop(&device) == OS_EOK);
    assert(ModuleHostFind(HostHwDisableOutput, 0) < ModuleHostFind(HostInterruptDestroy, 0));
    assert(ModuleHostCount(HostInterruptDestroy, true, MODULE_HOST_LINE(MODULE_HOST_HDMI_ID, __PI4_CONNECTED)) == 1U);
    assert(ModuleHostCount(HostInterruptDestroy, true, MODULE_HOST_LINE(MODULE_HOST_HDMI_ID, __PI4_REMOVED)) == 1U);

    // A later start takes them again.
    assert(BcmDisplayPlatformStart(&device) == OS_EOK);
    assert(ModuleHostLineOn(MODULE_HOST_HDMI_ID, __PI4_CONNECTED));
    assert(ModuleHostLineOn(MODULE_HOST_HDMI_ID, __PI4_REMOVED));
    assert(BcmDisplayPlatformStop(&device) == OS_EOK);
    ModuleHostDestroy(&device);

    // A line that cannot be freed keeps HDMI0 prepared, and the next stop goes on. The
    // other line is freed all the same.
    ModuleHostReset(&device);
    assert(BcmDisplayPlatformStart(&device) == OS_EOK);
    ModuleHostFailCall(HostInterruptDestroy, ModuleHostCount(HostInterruptDestroy, false, 0) + 1U, OS_ETIMEOUT);
    assert(BcmDisplayPlatformStop(&device) == OS_ETIMEOUT);
    assert(device.StartStep == BcmDisplayStartHotplugLines && device.PreparedNodeCount == BcmDisplayNodeCount);
    assert(ModuleHostLineHeld(MODULE_HOST_HDMI_ID, __PI4_CONNECTED));
    assert(!ModuleHostLineHeld(MODULE_HOST_HDMI_ID, __PI4_REMOVED));
    assert(ModuleHostLogContains("freeing hot plug line hpd-connected failed") == 1U);
    assert(BcmDisplayPlatformStop(&device) == OS_EOK);
    assert(__FullyStopped(&device));
    ModuleHostDestroy(&device);
}

// Names that do not give both lines. The start succeeds, one warning names each line
// that is missing, and no other interrupt of the node is taken.
static void
__TestHotplugNames(void)
{
    static const char noRemoved[] = "cec-tx\0cec-rx\0hpd-connected";
    static const char twice[] = "hpd-connected\0hpd-removed\0hpd-connected";
    static const char past[] = "a\0b\0c\0d\0e\0f\0hpd-connected\0hpd-removed";
    static const struct {
        const char* Names;
        size_t      Length;
        uint32_t    Warnings;
        int         Held;
    } cases[] = {
        { noRemoved, sizeof(noRemoved), 1U, 2 },
        { twice, sizeof(twice), 1U, 1 },
        { NULL, 0, 2U, -1 },
        // The names end after the interrupts of the node.
        { past, sizeof(past), 2U, -1 },
        // The last name has no end.
        { noRemoved, sizeof(noRemoved) - 1U, 2U, -1 }
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        struct BcmDisplayDevice device;

        ModuleHostReset(&device);
        ModuleHostSetInterruptNames(cases[i].Names, cases[i].Length);
        assert(BcmDisplayPlatformStart(&device) == OS_EOK);
        assert(device.StartStep == BcmDisplayStartHardwareInit);
        assert(device.Hotplug.Lines == BcmDisplayHotplugLinesMissing);
        assert(ModuleHostLogContains("the state is polled") == cases[i].Warnings);
        for (uint32_t entry = 0; entry < 6U; entry++) {
            assert(ModuleHostLineOn(MODULE_HOST_HDMI_ID, entry) == ((int)entry == cases[i].Held));
        }
        assert(BcmDisplayPlatformStop(&device) == OS_EOK);
        assert(__FullyStopped(&device));
        ModuleHostDestroy(&device);
    }
}

// A line that fails half way is given back, and nothing of it stays.
static void
__TestHotplugLineFailures(void)
{
    // The first call of each kind is that of the frame interrupt. The name is the
    // warning.
    static const struct __FailPoint points[] = {
        { "selecting hot plug line hpd-connected failed", HostInterruptSelect, 2 },
        { "reserving hot plug line hpd-connected failed", HostInterruptAllocate, 2 },
        { "setting the event of hot plug line hpd-connected failed", HostInterruptSetDescriptor, 2 },
        { "setting the handler of hot plug line hpd-connected failed", HostInterruptSetHandler, 2 },
        { "adding the counters of hot plug line hpd-connected failed", HostInterruptAddMemory, 2 },
        { "enabling hot plug line hpd-connected failed", HostInterruptEnable, 2 }
    };

    for (size_t i = 0; i < sizeof(points) / sizeof(points[0]); i++) {
        struct BcmDisplayDevice device;

        ModuleHostReset(&device);
        ModuleHostFailCall(points[i].Call, points[i].Occurrence, OS_EDEVFAULT);
        assert(BcmDisplayPlatformStart(&device) == OS_EOK);
        assert(device.Hotplug.Lines == BcmDisplayHotplugLinesMissing);
        assert(ModuleHostLogContains(points[i].Name) == 1U);
        assert(ModuleHostLogContains("the state is polled") == 1U);
        assert(!ModuleHostLineHeld(MODULE_HOST_HDMI_ID, __PI4_CONNECTED));
        assert(ModuleHostLineOn(MODULE_HOST_HDMI_ID, __PI4_REMOVED));
        assert(BcmDisplayPlatformStop(&device) == OS_EOK);
        assert(__FullyStopped(&device));
        ModuleHostDestroy(&device);
    }
}

// The handler answers handled also when the signal fails, and counts the failure. A
// signal that is already there (OS_EINCOMPLETE) is none.
static void
__TestHotplugHandler(void)
{
    struct BcmDisplayDevice device;

    ModuleHostReset(&device);
    assert(BcmDisplayPlatformStart(&device) == OS_EOK);
    ModuleHostFailCall(HostEventSignal, 1U, OS_EINCOMPLETE);
    assert(ModuleHostDeliver(MODULE_HOST_HDMI_ID, __PI4_REMOVED));
    assert(BcmDisplayHotplugDeliveries(&device, BcmDisplayHotplugLineRemoved) == 1U);
    assert(ModuleHostLogContains("could not signal") == 0U);
    ModuleHostFailCall(HostEventSignal, 2U, OS_ENOENT);
    assert(ModuleHostDeliver(MODULE_HOST_HDMI_ID, __PI4_REMOVED));
    assert(BcmDisplayHotplugDeliveries(&device, BcmDisplayHotplugLineRemoved) == 1U);
    assert(ModuleHostLogContains("the fast handler of hot plug line hpd-removed could not signal 1 times") == 1U);
    assert(BcmDisplayHotplugDeliveries(&device, BcmDisplayHotplugLineRemoved) == 0U);
    assert(ModuleHostLogContains("could not signal") == 1U);
    assert(BcmDisplayPlatformStop(&device) == OS_EOK);
    ModuleHostDestroy(&device);
}

// The stand-ins refuse what libddk and deviced refuse. The tests above rely on it.
static void
__TestInterruptStandInsRefuse(void)
{
    struct BcmDisplayDevice device;
    DeviceInterrupt_t       first = { 0 };
    DeviceInterrupt_t       second = { 0 };
    Device_t*               hdmi;
    uint32_t                count;

    ModuleHostReset(&device);
    hdmi = &device.Nodes[BcmDisplayNodeHdmi0]->Base;
    DeviceInterruptInitialize(&first, hdmi);
    DeviceInterruptInitialize(&second, hdmi);

    // A node that is not prepared, and an entry past the list.
    assert(DeviceInterruptSelectSource(&first, 4U) == OS_EOK);
    assert(DeviceInterruptAllocate(&first, 1U, 1U, &count) == OS_EBUSY);
    assert(DeviceSetStage(hdmi->Id, DevicePrepare) == OS_EOK);
    assert(DeviceInterruptSelectSource(&second, 6U) == OS_EOK);
    assert(DeviceInterruptAllocate(&second, 1U, 1U, &count) == OS_ENOTSUPPORTED);

    // One object holds one line, and one line has one object.
    assert(DeviceInterruptAllocate(&first, 1U, 1U, &count) == OS_EOK && count == 1U);
    assert(DeviceInterruptSelectSource(&first, 5U) == OS_EBUSY);
    assert(DeviceInterruptAllocate(&first, 1U, 1U, &count) == OS_EBUSY);
    assert(DeviceInterruptSelectSource(&second, 4U) == OS_EOK);
    assert(DeviceInterruptAllocate(&second, 1U, 1U, &count) == OS_EBUSY);

    // No line goes on without a handler, and one that is on is not changed.
    assert(DeviceInterruptEnable(&first) == OS_EINVALPARAMS);
    assert(!ModuleHostDeliver(hdmi->Id, 4U));
    assert(DeviceInterruptSetHandler(&first, 0U, BcmDisplayHotplugFastInterrupt) == OS_EOK);
    assert(DeviceInterruptEnable(&first) == OS_EOK);
    assert(DeviceInterruptSetDescriptor(&first, 0U, 6) == OS_EBUSY);

    // The node stays while one of its lines is held, on or off.
    assert(DeviceSetStage(hdmi->Id, DeviceStop) == OS_EBUSY);
    assert(DeviceInterruptDisable(&first) == OS_EOK);
    assert(DeviceSetStage(hdmi->Id, DeviceStop) == OS_EBUSY);
    assert(DeviceInterruptDestroy(&first) == OS_EOK);
    assert(DeviceSetStage(hdmi->Id, DeviceStop) == OS_EOK);
    ModuleHostDestroy(&device);
}

/////////////////////////////////////////////////////////////////////////////
// service.c

#define __MS(ms) ((uint64_t)(ms) * UINT64_C(1000000))

static void
__ServiceSetUp(struct BcmDisplayDevice* device)
{
    ModuleHostReset(device);
    assert(BcmDisplayBcm2711Create(&(struct BcmDisplayHwConfig) { 0 }, &device->Hw) == OS_EOK);
    assert(BcmDisplayServiceStart(device, 1U) == OS_EOK);
}

static oserr_t
__Show(struct BcmDisplayDevice* device, bool enable, uint64_t sequence)
{
    static struct BcmDisplayImage          image = { .DeviceAddress = 0x10000000ULL };
    static struct DisplayImageDescription  description = {
        .Format = DisplayFormatXrgb8888,
        .Width = 1920U,
        .Height = 1080U,
        .Stride = 1920U * 4U
    };
    const struct DisplayBackend* backend = ModuleHostDisplayBackend();
    struct DisplayScanout        scanout = { .ModeIndex = 0, .Storage = &image, .Description = &description };

    if (enable) {
        return backend->Ops->Apply(backend->Device, 0U, &scanout, sequence);
    }
    return backend->Ops->Present(backend->Device, 0U, &scanout, sequence);
}

static void
__TestUntakenListIsReported(void)
{
    struct BcmDisplayDevice device;
    const uint64_t          start = __MS(1000);
    uint32_t                endUses;

    __ServiceSetUp(&device);
    ModuleHostSetActiveList(0U);
    ModuleHostSetClock(__MS(900));
    assert(__Show(&device, true, 7U) == OS_EOK);
    assert(device.Output.PendingSlotWord == BCM_DISPLAY_DLIST_SLOT_0);
    endUses = ModuleHostCount(HostStorageEndUse, false, 0);

    // The first run notes the time, nothing is reported before 200 ms.
    BcmDisplayServiceStep(&device, start);
    BcmDisplayServiceStep(&device, start + __MS(100));
    BcmDisplayServiceStep(&device, start + __MS(199));
    assert(ModuleHostLogContains("not taken") == 0U);
    assert(ModuleHostCount(HostHwDumpState, false, 0) == 0U);

    // After 200 ms one line names the list, the word read and the registers.
    // Three more lines give the first reading of the moving registers with
    // the frame interrupt count, and the backend's text.
    BcmDisplayServiceStep(&device, start + __MS(250));
    assert(ModuleHostLogContains("bcm-display: list 64 (sequence 7) not taken after 250 ms: active 0, "
                                 "HVS ctrl 0x87800438 stat 0x20000000 head 64, "
                                 "PV ctrl 0x07174001 vctrl 0x00000003 int 0x00000080, "
                                 "HDMI sched 0x00008021 fifo 0x00000041") == 1U);
    assert(ModuleHostLogContains("bcm-display: list 64 (sequence 7) sample 1: frame interrupts 0 in 350 ms "
                                 "since the output start, HVS line 1") == 1U);
    assert(ModuleHostLogContains("bcm-display: list 64 (sequence 7) scaler and pixel valve: PV2 from channel 0") == 1U);
    assert(ModuleHostLogContains("bcm-display: list 64 (sequence 7) HDMI: hotplug connected") == 1U);
    assert(ModuleHostCount(HostHwDumpState, false, 0) == 1U);

    // The second reading waits at least 16 ms for a later run.
    BcmDisplayServiceStep(&device, start + __MS(260));
    assert(ModuleHostLogContains("sample 2") == 0U);
    assert(ModuleHostCount(HostHwDumpState, false, 0) == 1U);
    BcmDisplayServiceStep(&device, start + __MS(266));
    assert(ModuleHostLogContains("bcm-display: list 64 (sequence 7) sample 2 (16 ms later): "
                                 "frame interrupts 0 in 366 ms since the output start, HVS line 2") == 1U);

    // One report per list, and the pending list stays as it was.
    BcmDisplayServiceStep(&device, start + __MS(600));
    assert(ModuleHostLogContains("not taken") == 1U);
    assert(ModuleHostLogContains("sample 1:") == 1U);
    assert(ModuleHostLogContains("sample 2") == 1U);
    assert(ModuleHostCount(HostHwDumpState, false, 0) == 2U);
    assert(device.Output.PendingAction == BcmDisplayPendingScanout);
    assert(device.Output.PendingSlotWord == BCM_DISPLAY_DLIST_SLOT_0);
    assert(device.Output.PendingSequence == 7U);
    assert(ModuleHostCount(HostStorageEndUse, false, 0) == endUses);
    assert(ModuleHostCount(HostListTaken, false, 0) == 0U);

    // A late take is still reported to display-common.
    ModuleHostSetActiveList(BCM_DISPLAY_DLIST_SLOT_0);
    BcmDisplayServiceStep(&device, start + __MS(616));
    assert(ModuleHostCount(HostListTaken, true, 7U) == 1U);
    assert(device.Output.PendingAction == BcmDisplayPendingNone);

    // A list taken in time is not reported, even when the worker runs late.
    assert(__Show(&device, false, 8U) == OS_EOK);
    BcmDisplayServiceStep(&device, start + __MS(700));
    ModuleHostSetActiveList(BCM_DISPLAY_DLIST_SLOT_1);
    BcmDisplayServiceStep(&device, start + __MS(1500));
    assert(ModuleHostCount(HostListTaken, true, 8U) == 1U);
    assert(ModuleHostLogContains("not taken") == 1U);
    assert(ModuleHostCount(HostHwDumpState, false, 0) == 2U);

    // When the registers cannot be read the line says so, and no second
    // reading follows.
    assert(__Show(&device, false, 9U) == OS_EOK);
    ModuleHostFailCall(HostHwDumpState, 3, OS_EDEVFAULT);
    BcmDisplayServiceStep(&device, start + __MS(2000));
    BcmDisplayServiceStep(&device, start + __MS(2300));
    assert(ModuleHostLogContains("bcm-display: list 64 (sequence 9) not taken after 300 ms, "
                                 "reading the scaler state failed") == 1U);
    BcmDisplayServiceStep(&device, start + __MS(2400));
    assert(ModuleHostLogContains("sample 2") == 1U);
    assert(ModuleHostCount(HostHwDumpState, false, 0) == 3U);

    // A list taken between the two readings gets no second reading.
    ModuleHostSetActiveList(BCM_DISPLAY_DLIST_SLOT_0);
    BcmDisplayServiceStep(&device, start + __MS(2500));
    assert(ModuleHostCount(HostListTaken, true, 9U) == 1U);
    assert(__Show(&device, false, 10U) == OS_EOK);
    BcmDisplayServiceStep(&device, start + __MS(3000));
    BcmDisplayServiceStep(&device, start + __MS(3200));
    assert(ModuleHostLogContains("bcm-display: list 128 (sequence 10) sample 1") == 1U);
    ModuleHostSetActiveList(BCM_DISPLAY_DLIST_SLOT_1);
    BcmDisplayServiceStep(&device, start + __MS(3205));
    assert(ModuleHostCount(HostListTaken, true, 10U) == 1U);
    BcmDisplayServiceStep(&device, start + __MS(3300));
    assert(ModuleHostLogContains("bcm-display: list 128 (sequence 10) sample 2") == 0U);
    assert(ModuleHostCount(HostHwDumpState, false, 0) == 4U);

    ModuleHostDestroy(&device);
}

// The service starts the output with a full description of its one mode and
// keeps it for as long as the output is on.
static void
__TestActiveModeIsKept(void)
{
    static const struct BcmDisplayOutputMode none = { 0 };
    struct BcmDisplayDevice                  device;
    const struct BcmDisplayTiming*           fixed = BcmDisplayFixedMode1080p60();
    const struct BcmDisplayOutputMode*       kept = &device.Output.ActiveMode;
    const struct BcmDisplayTiming*           active = &kept->Timing;
    const struct BcmDisplayOutputMode*       mode = ModuleHostEnableMode();
    const struct DisplayBackend*             backend;
    struct DisplayMode                       described;

    __ServiceSetUp(&device);
    backend = ModuleHostDisplayBackend();
    assert(memcmp(kept, &none, sizeof(none)) == 0);

    // A failed start leaves no active mode.
    ModuleHostFailCall(HostHwEnableOutput, 1, OS_EDEVFAULT);
    assert(__Show(&device, true, 1U) == OS_EDEVFAULT);
    assert(memcmp(kept, &none, sizeof(none)) == 0);
    assert(device.Output.FrameWatch == BcmDisplayFramesOff);

    assert(__Show(&device, true, 2U) == OS_EOK);
    assert(mode->Signal == BcmDisplaySignalHdmi && !mode->VendorPacket);
    assert(mode->Timing.HActive == fixed->HActive && mode->Timing.HBackPorch == fixed->HBackPorch);
    assert(mode->Timing.PixelClockHz == 148500000ULL && mode->Timing.Vic == 16U);
    assert(active->HActive == 1920U && active->HFrontPorch == 88U && active->HSyncWidth == 44U);
    assert(active->HBackPorch == 148U && active->VActive == 1080U && active->VFrontPorch == 4U);
    assert(active->VSyncWidth == 5U && active->VBackPorch == 36U && active->PixelClockHz == 148500000ULL);
    assert(active->RefreshMillihertz == 60000U && active->Vic == 16U && active->HdmiVideoCode == 0U);
    assert(active->Shape == BcmDisplayShape16To9 && active->HSyncPositive && active->VSyncPositive);
    assert(kept->Signal == BcmDisplaySignalHdmi && !kept->VendorPacket);

    // Without a detection the mode that clients see is the fixed one.
    assert(backend->Ops->DescribeMode(backend->Device, 0U, 0U, &described) == OS_EOK);
    assert(described.Width == 1920U && described.Height == 1080U && described.RefreshRate == 60000U);

    // A failed stop leaves the output on, with its mode. A stop clears it.
    ModuleHostSetActiveList(device.Output.PendingSlotWord);
    BcmDisplayServiceStep(&device, __MS(1000));
    ModuleHostFailCall(HostHwDisableOutput, 1, OS_ETIMEOUT);
    assert(backend->Ops->Apply(backend->Device, 0U, NULL, 3U) == OS_ETIMEOUT);
    assert(active->HActive == 1920U);
    assert(backend->Ops->Apply(backend->Device, 0U, NULL, 4U) == OS_EOK);
    assert(memcmp(kept, &none, sizeof(none)) == 0);
    ModuleHostDestroy(&device);
}

// Checks what must hold while the output is off: no mode is active, and a
// frame counts as one at 60 Hz.
static void
__CheckNoActiveMode(const struct BcmDisplayDevice* device)
{
    static const struct BcmDisplayOutputMode none = { 0 };

    assert(memcmp(&device->Output.ActiveMode, &none, sizeof(none)) == 0);
    assert(device->Output.FrameWatch == BcmDisplayFramesOff);
    assert(BcmDisplayServiceFramesNs(device, BCM_DISPLAY_POLL_FRAMES) == __MS(16));
    assert(BcmDisplayServiceFramesNs(device, BCM_DISPLAY_LIST_TAKE_FRAMES) == __MS(200));
}

// Starts the output, checks that its mode is active and has the scaler take
// the list when taken is set. The service has only one mode, so the test then
// sets the rate to 24 Hz. A mode that is left behind gives other frame times.
static void
__StartAt24Hz(struct BcmDisplayDevice* device, uint64_t sequence, bool taken)
{
    ModuleHostSetActiveList(0U);
    assert(__Show(device, true, sequence) == OS_EOK);
    assert(device->Output.ActiveMode.Timing.HActive == 1920U && device->Output.ActiveMode.Timing.VActive == 1080U);
    assert(device->Output.ActiveMode.Timing.RefreshMillihertz == 60000U);
    device->Output.ActiveMode.Timing.RefreshMillihertz = 24000U;
    assert(BcmDisplayServiceFramesNs(device, BCM_DISPLAY_POLL_FRAMES) == __MS(41));
    if (taken) {
        ModuleHostSetActiveList(device->Output.PendingSlotWord);
        BcmDisplayServiceStep(device, __MS(1000));
        assert(device->Output.PendingAction == BcmDisplayPendingNone);
    }
}

// No way to turn the output off leaves a mode behind. A client that turns it
// off and a session that ends both reach the module as Apply without a picture.
static void
__TestNoModeIsLeftBehind(void)
{
    struct BcmDisplayDevice      device;
    const struct DisplayBackend* backend;

    __ServiceSetUp(&device);
    backend = ModuleHostDisplayBackend();
    __CheckNoActiveMode(&device);

    // A client turns the output off.
    __StartAt24Hz(&device, 1U, true);
    assert(backend->Ops->Apply(backend->Device, 0U, NULL, 2U) == OS_EOK);
    __CheckNoActiveMode(&device);
    BcmDisplayServiceStep(&device, __MS(1100));

    // A start that fails after an earlier one worked.
    ModuleHostFailCall(HostHwEnableOutput, 2, OS_EDEVFAULT);
    assert(__Show(&device, true, 3U) == OS_EDEVFAULT);
    __CheckNoActiveMode(&device);

    // A session ends while the scaler has not taken its list. The output stays
    // on with its mode, and the next try turns it off.
    __StartAt24Hz(&device, 4U, false);
    assert(backend->Ops->Apply(backend->Device, 0U, NULL, 5U) == OS_EBUSY);
    assert(device.Output.ActiveMode.Timing.RefreshMillihertz == 24000U);
    ModuleHostSetActiveList(device.Output.PendingSlotWord);
    BcmDisplayServiceStep(&device, __MS(1200));
    assert(backend->Ops->Apply(backend->Device, 0U, NULL, 5U) == OS_EOK);
    __CheckNoActiveMode(&device);
    BcmDisplayServiceStep(&device, __MS(1300));

    // The service stops with the output on, and the stop of the platform turns
    // it off in the backend only. A new service starts without a mode.
    __StartAt24Hz(&device, 6U, true);
    assert(BcmDisplayServiceStop(&device) == OS_EOK);
    assert(device.Hw->Ops->DisableOutput(device.Hw) == OS_EOK);
    assert(BcmDisplayServiceStart(&device, 1U) == OS_EOK);
    __CheckNoActiveMode(&device);
    ModuleHostDestroy(&device);
}

// One refresh rate with the times of the worker's looks at an untaken list.
struct __LookTimes {
    uint32_t RefreshMillihertz;
    uint64_t PollMs;
    uint64_t ReportMs;
};

// The looks follow the refresh rate of the active mode. The service has only
// one mode, so the test changes the rate of the active one.
static void
__TestLooksFollowTheMode(void)
{
    static const struct __LookTimes times[] = {
        { 60000U, 16U, 200U }, { 59940U, 16U, 200U }, { 24000U, 41U, 500U },
        { 30000U, 33U, 400U }, { 75000U, 13U, 160U }
    };
    struct BcmDisplayDevice device;
    const uint64_t          start = __MS(1000);

    for (size_t i = 0; i < sizeof(times) / sizeof(times[0]); i++) {
        uint64_t report = start + __MS(times[i].ReportMs);
        uint64_t second = report + __MS(times[i].PollMs);

        __ServiceSetUp(&device);
        ModuleHostSetActiveList(0U);
        assert(BcmDisplayServiceFramesNs(&device, BCM_DISPLAY_POLL_FRAMES) == __MS(16));
        assert(__Show(&device, true, 1U) == OS_EOK);
        device.Output.ActiveMode.Timing.RefreshMillihertz = times[i].RefreshMillihertz;
        assert(BcmDisplayServiceFramesNs(&device, BCM_DISPLAY_POLL_FRAMES) == __MS(times[i].PollMs));

        BcmDisplayServiceStep(&device, start);
        BcmDisplayServiceStep(&device, report - 1U);
        assert(ModuleHostCount(HostHwDumpState, false, 0) == 0U);
        BcmDisplayServiceStep(&device, report);
        assert(ModuleHostCount(HostHwDumpState, false, 0) == 1U);
        BcmDisplayServiceStep(&device, second - 1U);
        assert(ModuleHostCount(HostHwDumpState, false, 0) == 1U);
        BcmDisplayServiceStep(&device, second);
        assert(ModuleHostCount(HostHwDumpState, false, 0) == 2U);
        ModuleHostDestroy(&device);
    }
}

// Runs one worker step with frames frame interrupts taken by the fast handler.
static void
__StepWithFrames(struct BcmDisplayDevice* device, uint32_t frames, uint64_t now)
{
    atomic_store(&device->InterruptShared.FrameCount, frames);
    BcmDisplayServiceStep(device, now);
}

static void
__TestFrameInterruptsAreCounted(void)
{
    struct BcmDisplayDevice device;
    const struct DisplayBackend* backend;

    __ServiceSetUp(&device);
    backend = ModuleHostDisplayBackend();
    ModuleHostSetActiveList(0U);
    ModuleHostSetClock(__MS(1000));
    assert(__Show(&device, true, 1U) == OS_EOK);

    // No line before the first frame interrupt.
    __StepWithFrames(&device, 0U, __MS(1005));
    assert(ModuleHostLogContains("first frame interrupt") == 0U);

    // The first frame interrupts give one line with the time since the start.
    __StepWithFrames(&device, 2U, __MS(1030));
    assert(ModuleHostLogContains("bcm-display: first frame interrupt 30 ms after the output start") == 1U);
    assert(device.Output.FramesSinceStart == 2U);
    __StepWithFrames(&device, 3U, __MS(1050));
    assert(ModuleHostLogContains("first frame interrupt") == 1U);
    assert(device.Output.FramesSinceStart == 5U);

    // The report of the untaken list carries the count.
    __StepWithFrames(&device, 0U, __MS(1210));
    assert(ModuleHostLogContains("bcm-display: list 64 (sequence 1) sample 1: frame interrupts 5 in 210 ms "
                                 "since the output start") == 1U);
    __StepWithFrames(&device, 1U, __MS(1230));
    assert(ModuleHostLogContains("bcm-display: list 64 (sequence 1) sample 2 (20 ms later): "
                                 "frame interrupts 6 in 230 ms since the output start") == 1U);

    // A disable and a new start count from zero again, with a new line.
    ModuleHostSetActiveList(BCM_DISPLAY_DLIST_SLOT_0);
    __StepWithFrames(&device, 0U, __MS(1300));
    assert(backend->Ops->Apply(backend->Device, 0U, NULL, 2U) == OS_EOK);
    __StepWithFrames(&device, 4U, __MS(1400));
    assert(ModuleHostLogContains("first frame interrupt") == 1U);
    assert(device.Output.FramesSinceStart == 6U);
    ModuleHostSetClock(__MS(2000));
    assert(__Show(&device, true, 3U) == OS_EOK);
    assert(device.Output.FramesSinceStart == 0U);
    __StepWithFrames(&device, 1U, __MS(2016));
    assert(ModuleHostLogContains("bcm-display: first frame interrupt 16 ms after the output start") == 1U);
    assert(device.Output.FramesSinceStart == 1U);

    // When the clock cannot be read at the start, the next worker run is the
    // start, and the first frame line still comes.
    ModuleHostSetActiveList(BCM_DISPLAY_DLIST_SLOT_1);
    __StepWithFrames(&device, 0U, __MS(2100));
    assert(backend->Ops->Apply(backend->Device, 0U, NULL, 4U) == OS_EOK);
    __StepWithFrames(&device, 0U, __MS(2200));
    ModuleHostFailCall(HostGetTime, ModuleHostCount(HostGetTime, false, 0) + 1U, OS_EDEVFAULT);
    assert(__Show(&device, true, 5U) == OS_EOK);
    assert(ModuleHostLogContains("bcm-display: reading the clock at the output start failed") == 1U);
    __StepWithFrames(&device, 0U, __MS(3000));
    __StepWithFrames(&device, 1U, __MS(3040));
    assert(ModuleHostLogContains("bcm-display: first frame interrupt 40 ms after the output start") == 1U);

    ModuleHostDestroy(&device);
}

/////////////////////////////////////////////////////////////////////////////
// service.c: the list of modes and the switch from one mode to another

static oserr_t
__ApplyMode(struct BcmDisplayDevice* device, uint32_t index, uint32_t width, uint32_t height, uint64_t sequence)
{
    static struct BcmDisplayImage image = { .DeviceAddress = 0x10000000ULL };
    struct DisplayImageDescription description = {
        .Format = DisplayFormatXrgb8888, .Width = width, .Height = height, .Stride = width * 4U
    };
    struct DisplayScanout          scanout = { .ModeIndex = index, .Storage = &image, .Description = &description };
    const struct DisplayBackend*   backend = ModuleHostDisplayBackend();

    (void)device;
    return backend->Ops->Apply(backend->Device, 0U, &scanout, sequence);
}

// Applies a mode of the kept list with a picture of its size.
static oserr_t
__ApplyListed(struct BcmDisplayDevice* device, uint32_t index, uint64_t sequence)
{
    const struct BcmDisplayTiming* timing = &device->Detection->Modes[index].Timing;

    return __ApplyMode(device, index, timing->HActive, timing->VActive, sequence);
}

// Lets the scaler take the pending list, and the worker see it.
static void
__TakePending(struct BcmDisplayDevice* device, uint64_t now)
{
    uint64_t sequence = device->Output.PendingSequence;

    assert(device->Output.PendingAction == BcmDisplayPendingScanout);
    ModuleHostSetActiveList(device->Output.PendingSlotWord);
    BcmDisplayServiceStep(device, now);
    assert(device->Output.PendingAction == BcmDisplayPendingNone);
    assert(ModuleHostCount(HostListTaken, true, sequence) == 1U);
}

static void
__SetUpModes(struct BcmDisplayDevice* device, enum BcmDisplaySignal signal, bool vendorPacket)
{
    ModuleHostReset(device);
    ModuleHostKeepModes(device, signal, vendorPacket);
    assert(BcmDisplayBcm2711Create(&(struct BcmDisplayHwConfig) { 0 }, &device->Hw) == OS_EOK);
    assert(BcmDisplayServiceStart(device, 1U) == OS_EOK);
}

// The output and its modes are described from the kept detection, without a call
// into the hardware layer.
static void
__TestListIsDescribed(void)
{
    static const struct {
        enum BcmDisplayMonitorState Monitor;
        enum DisplayOutputState     Output;
    } states[] = {
        { BcmDisplayMonitorConnected, DisplayOutputConnected },
        { BcmDisplayMonitorAbsent, DisplayOutputDisconnected },
        { BcmDisplayMonitorUnknown, DisplayOutputUnknown }
    };
    struct BcmDisplayDevice      device;
    const struct DisplayBackend* backend;
    struct DisplayOutputInfo     info;
    struct DisplayMode           mode;
    uint32_t                     calls;

    __SetUpModes(&device, BcmDisplaySignalHdmi, true);
    backend = ModuleHostDisplayBackend();
    assert(ModuleHostLogContains("bcm-display: mode list 7 has 4 modes, driven as HDMI with the vendor packet. "
                                 "Mode 0 is 1920x1080 @ 60000 mHz") == 1U);
    (void)ModuleHostEvents(&calls);
    for (size_t i = 0; i < sizeof(states) / sizeof(states[0]); i++) {
        device.Detection->Hotplug.State = states[i].Monitor;
        assert(backend->Ops->DescribeOutput(backend->Device, 0U, &info) == OS_EOK);
        assert(info.State == states[i].Output && info.ModeCount == 4U && info.ListNumber == 7U);
    }
    assert(backend->Ops->DescribeOutput(backend->Device, 1U, &info) == OS_ENOENT);
    for (uint32_t i = 0; i < 4U; i++) {
        const struct BcmDisplayTiming* timing = &device.Detection->Modes[i].Timing;

        assert(backend->Ops->DescribeMode(backend->Device, 0U, i, &mode) == OS_EOK);
        assert(mode.Width == timing->HActive && mode.Height == timing->VActive);
        assert(mode.RefreshRate == timing->RefreshMillihertz);
        assert(mode.Flags == (i == MODULE_HOST_MODE_1080P24 ? DISPLAY_MODE_PREFERRED : 0U));
    }
    assert(backend->Ops->DescribeMode(backend->Device, 0U, 4U, &mode) == OS_ENOENT);
    assert(backend->Ops->DescribeMode(backend->Device, 1U, 0U, &mode) == OS_ENOENT);
    assert(ModuleHostEvents(&calls) != NULL && ModuleHostCount(HostHwReadHotplug, false, 0) == 0U);
    ModuleHostDestroy(&device);

    // Nothing is kept: one mode, the fixed one, driven as before the detection
    // existed. The log says so once.
    __ServiceSetUp(&device);
    backend = ModuleHostDisplayBackend();
    assert(ModuleHostLogContains("the only mode is 1920x1080 @ 60 Hz") == 1U);
    assert(backend->Ops->DescribeOutput(backend->Device, 0U, &info) == OS_EOK);
    assert(info.State == DisplayOutputUnknown && info.ModeCount == 1U && info.ListNumber == 1U);
    assert(backend->Ops->DescribeMode(backend->Device, 0U, 0U, &mode) == OS_EOK);
    assert(mode.Width == 1920U && mode.Height == 1080U && mode.RefreshRate == 60000U && mode.Flags == 0U);
    assert(backend->Ops->DescribeMode(backend->Device, 0U, 1U, &mode) == OS_ENOENT);
    assert(__ApplyMode(&device, 1U, 1920U, 1080U, 1U) == OS_ENOENT);
    assert(__ApplyMode(&device, 0U, 1920U, 1080U, 1U) == OS_EOK);
    assert(ModuleHostEnableMode()->Signal == BcmDisplaySignalHdmi && !ModuleHostEnableMode()->VendorPacket);
    assert(ModuleHostLogContains("the only mode is 1920x1080 @ 60 Hz") == 1U);
    ModuleHostDestroy(&device);
}

// A mode index outside the list reaches neither a timing nor the hardware.
static void
__TestIndexOutsideTheList(void)
{
    static const uint32_t   indexes[] = { 4U, 5U, EDID_MAX_MODES, UINT32_MAX };
    struct BcmDisplayDevice device;

    __SetUpModes(&device, BcmDisplaySignalHdmi, false);

    // Another list left a mode behind the last one of this list.
    device.Detection->Modes[4] = device.Detection->Modes[0];
    for (size_t i = 0; i < sizeof(indexes) / sizeof(indexes[0]); i++) {
        assert(__ApplyMode(&device, indexes[i], 1920U, 1080U, 1U) == OS_ENOENT);
    }
    assert(ModuleHostCount(HostStorageBeginUse, false, 0) == 0U);
    assert(ModuleHostCount(HostHwEnableOutput, false, 0) == 0U);
    ModuleHostDestroy(&device);
}

// The hardware layer gets the timing, the signal and the vendor packet of the list.
static void
__TestModeIsPassedOn(void)
{
    static const struct {
        enum BcmDisplaySignal Signal;
        bool                  VendorPacket;
        const char*           Line;
    } cases[] = {
        { BcmDisplaySignalDvi, false, "starting the output in 3840x2160 @ 30000 mHz, 297000 kHz, DVI" },
        { BcmDisplaySignalHdmi, false, "starting the output in 3840x2160 @ 30000 mHz, 297000 kHz, HDMI" },
        { BcmDisplaySignalHdmi, true,
          "starting the output in 3840x2160 @ 30000 mHz, 297000 kHz, HDMI with the vendor packet" }
    };
    const struct BcmDisplayOutputMode* mode = ModuleHostEnableMode();
    struct BcmDisplayDevice            device;

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        __SetUpModes(&device, cases[i].Signal, cases[i].VendorPacket);
        assert(__ApplyListed(&device, MODULE_HOST_MODE_2160P30, 1U) == OS_EOK);
        assert(mode->Signal == cases[i].Signal && mode->VendorPacket == cases[i].VendorPacket);
        assert(mode->Timing.HActive == 3840U && mode->Timing.HFrontPorch == 176U && mode->Timing.HSyncWidth == 88U);
        assert(mode->Timing.VActive == 2160U && mode->Timing.VBackPorch == 72U);
        assert(mode->Timing.PixelClockHz == 297000000U && mode->Timing.HdmiVideoCode == 1U && mode->Timing.Vic == 0U);
        assert(ModuleHostLogContains(cases[i].Line) == 1U);
        ModuleHostDestroy(&device);
    }
}

// From every mode to every mode. The mode that is on gets a present, and any other
// a stop and a start.
static void
__TestEverySwitch(void)
{
    struct BcmDisplayDevice device;

    for (uint32_t from = 0; from < MODULE_HOST_MODES; from++) {
        for (uint32_t to = 0; to < MODULE_HOST_MODES; to++) {
            uint32_t stops;
            uint32_t starts;
            uint32_t presents;

            __SetUpModes(&device, BcmDisplaySignalHdmi, true);
            assert(__ApplyListed(&device, from, 1U) == OS_EOK);
            assert(ModuleHostCount(HostHwDisableOutput, false, 0) == 0U);
            __TakePending(&device, __MS(1000));

            stops = ModuleHostCount(HostHwDisableOutput, false, 0);
            starts = ModuleHostCount(HostHwEnableOutput, false, 0);
            presents = ModuleHostCount(HostHwPresent, false, 0);
            assert(__ApplyListed(&device, to, 2U) == OS_EOK);
            assert(ModuleHostCount(HostHwDisableOutput, false, 0) == stops + (from != to ? 1U : 0U));
            assert(ModuleHostCount(HostHwEnableOutput, false, 0) == starts + (from != to ? 1U : 0U));
            assert(ModuleHostCount(HostHwPresent, false, 0) == presents + (from != to ? 0U : 1U));
            assert(device.Output.ActiveMode.Timing.PixelClockHz == device.Detection->Modes[to].Timing.PixelClockHz);
            assert(device.Output.ActiveMode.Timing.RefreshMillihertz == device.Detection->Modes[to].Timing.RefreshMillihertz);

            // The scaler may read the old picture until it took the new list.
            assert(ModuleHostOpenUses() == 2U);
            __TakePending(&device, __MS(2000));
            assert(ModuleHostOpenUses() == 1U);
            assert(ModuleHostCount(HostOutputStopped, false, 0) == 0U);
            ModuleHostDestroy(&device);
        }
    }
}

/** The fields of a timing, in the order of struct BcmDisplayTiming. */
enum __TimingField {
    __FieldHActive = 0,
    __FieldHFrontPorch,
    __FieldHSyncWidth,
    __FieldHBackPorch,
    __FieldVActive,
    __FieldVFrontPorch,
    __FieldVSyncWidth,
    __FieldVBackPorch,
    __FieldPixelClock,
    __FieldRefresh,
    __FieldVic,
    __FieldHdmiVideoCode,
    __FieldShape,
    __FieldHSyncPositive,
    __FieldVSyncPositive,
    __FieldCount
};

// Changes one field of a timing and leaves the others as they are.
static void
__ChangeField(struct BcmDisplayTiming* timing, enum __TimingField field)
{
    switch (field) {
        case __FieldHActive: timing->HActive += 8U; break;
        case __FieldHFrontPorch: timing->HFrontPorch += 8U; break;
        case __FieldHSyncWidth: timing->HSyncWidth += 8U; break;
        case __FieldHBackPorch: timing->HBackPorch += 8U; break;
        case __FieldVActive: timing->VActive += 8U; break;
        case __FieldVFrontPorch: timing->VFrontPorch += 1U; break;
        case __FieldVSyncWidth: timing->VSyncWidth += 1U; break;
        case __FieldVBackPorch: timing->VBackPorch += 1U; break;
        case __FieldPixelClock: timing->PixelClockHz -= 148000U; break;
        case __FieldRefresh: timing->RefreshMillihertz -= 60U; break;
        case __FieldVic: timing->Vic = 16U; break;
        case __FieldHdmiVideoCode: timing->HdmiVideoCode = 1U; break;
        case __FieldShape: timing->Shape = BcmDisplayShapeNone; break;
        case __FieldHSyncPositive: timing->HSyncPositive = !timing->HSyncPositive; break;
        case __FieldVSyncPositive: timing->VSyncPositive = !timing->VSyncPositive; break;
        case __FieldCount: break;
    }
}

// Keeps a list of two modes: 1920x1080 at 60 Hz without a video code, and a copy of it
// for the test to change. Starts the output in the first one.
static struct BcmDisplayTiming*
__StartFirstOfTwo(struct BcmDisplayDevice* device)
{
    struct BcmDisplayTiming* timings[2];

    __SetUpModes(device, BcmDisplaySignalHdmi, true);
    device->Detection->ModeCount = 2U;
    timings[0] = &device->Detection->Modes[0].Timing;
    timings[1] = &device->Detection->Modes[1].Timing;
    timings[0]->Vic = 0U;
    *timings[1] = *timings[0];
    assert(__ApplyListed(device, 0U, 1U) == OS_EOK);
    __TakePending(device, __MS(1000));
    return timings[1];
}

// Two modes that differ in one field only are two modes, whatever the field is. Each
// field changes a register or a packet, so the output must be stopped and started.
static void
__TestEveryTimingFieldSwitches(void)
{
    struct BcmDisplayDevice device;

    for (uint32_t field = 0; field < __FieldCount; field++) {
        __ChangeField(__StartFirstOfTwo(&device), (enum __TimingField)field);
        assert(__ApplyListed(&device, 1U, 2U) == OS_EOK);
        if (ModuleHostCount(HostHwDisableOutput, false, 0) != 1U ||
            ModuleHostCount(HostHwEnableOutput, false, 0) != 2U || ModuleHostCount(HostHwPresent, false, 0) != 0U) {
            printf("module_test: a change of timing field %u alone did not switch the mode\n", field);
            abort();
        }
        ModuleHostDestroy(&device);
    }

    // Two equal modes are the same one.
    (void)__StartFirstOfTwo(&device);
    assert(__ApplyListed(&device, 1U, 2U) == OS_EOK);
    assert(ModuleHostCount(HostHwEnableOutput, false, 0) == 1U && ModuleHostCount(HostHwPresent, false, 0) == 1U);
    ModuleHostDestroy(&device);
}

/** A list that takes the place of the first one, and whether its mode needs a start. */
struct __OtherList {
    enum BcmDisplaySignal FirstSignal;
    bool                  FirstPacket;
    enum BcmDisplaySignal Signal;
    bool                  Packet;
    bool                  Starts;
};

// The timing stays, and the monitor is of another kind. The output starts again for the
// signal alone and for the vendor packet alone. A list that is new and the same in all
// three gets a present. The first case is a board that started without a monitor: it has
// the fallback list, driven as DVI.
static void
__TestOtherMonitorSameTiming(void)
{
    static const struct __OtherList cases[] = {
        { BcmDisplaySignalDvi, false, BcmDisplaySignalHdmi, false, true },
        { BcmDisplaySignalHdmi, false, BcmDisplaySignalDvi, false, true },
        { BcmDisplaySignalHdmi, false, BcmDisplaySignalHdmi, true, true },
        { BcmDisplaySignalHdmi, true, BcmDisplaySignalHdmi, false, true },
        { BcmDisplaySignalHdmi, true, BcmDisplaySignalHdmi, true, false },
        { BcmDisplaySignalDvi, false, BcmDisplaySignalDvi, false, false }
    };
    const struct BcmDisplayOutputMode* started = ModuleHostEnableMode();
    struct BcmDisplayDevice            device;

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const struct __OtherList* test = &cases[i];

        __SetUpModes(&device, test->FirstSignal, test->FirstPacket);
        assert(__ApplyListed(&device, MODULE_HOST_MODE_XGA, 1U) == OS_EOK);
        __TakePending(&device, __MS(1000));

        // A new list alone does nothing to the output.
        ModuleHostKeepModes(&device, test->Signal, test->Packet);
        assert(ModuleHostCount(HostHwDisableOutput, false, 0) == 0U);
        assert(device.Output.ActiveMode.Signal == test->FirstSignal);
        assert(device.Output.ActiveMode.VendorPacket == test->FirstPacket);

        assert(__ApplyListed(&device, MODULE_HOST_MODE_XGA, 2U) == OS_EOK);
        assert(ModuleHostCount(HostHwDisableOutput, false, 0) == (test->Starts ? 1U : 0U));
        assert(ModuleHostCount(HostHwEnableOutput, false, 0) == (test->Starts ? 2U : 1U));
        assert(ModuleHostCount(HostHwPresent, false, 0) == (test->Starts ? 0U : 1U));
        assert(started->Signal == test->Signal && started->VendorPacket == test->Packet);
        __TakePending(&device, __MS(2000));

        // The new kind is the kept one now, so the same state again is a present.
        assert(__ApplyListed(&device, MODULE_HOST_MODE_XGA, 3U) == OS_EOK);
        assert(ModuleHostCount(HostHwEnableOutput, false, 0) == (test->Starts ? 2U : 1U));
        ModuleHostDestroy(&device);
    }
}

// A monitor that lists 60 Hz and 59.94 Hz as two detailed timings. Only the clock and
// the refresh rate differ, and the start gets the new ones.
static void
__TestSwitchOfTheClockOnly(void)
{
    const struct BcmDisplayTiming* started = &ModuleHostEnableMode()->Timing;
    struct BcmDisplayTiming*       slower;
    struct BcmDisplayDevice        device;

    slower = __StartFirstOfTwo(&device);
    slower->PixelClockHz = 148352000U;
    slower->RefreshMillihertz = 59940U;
    assert(started->PixelClockHz == 148500000U && started->RefreshMillihertz == 60000U);
    assert(__ApplyListed(&device, 1U, 2U) == OS_EOK);
    assert(ModuleHostCount(HostHwDisableOutput, false, 0) == 1U);
    assert(ModuleHostCount(HostHwEnableOutput, false, 0) == 2U && ModuleHostCount(HostHwPresent, false, 0) == 0U);
    assert(started->PixelClockHz == 148352000U && started->RefreshMillihertz == 59940U);
    assert(device.Output.ActiveMode.Timing.PixelClockHz == 148352000U);
    ModuleHostDestroy(&device);
}

// The looks at an untaken list, the poll and the frame count belong to the new
// mode after a switch.
static void
__TestTimesAfterASwitch(void)
{
    struct BcmDisplayDevice device;
    const uint64_t          start = __MS(5000);

    __SetUpModes(&device, BcmDisplaySignalHdmi, false);
    assert(__ApplyListed(&device, MODULE_HOST_MODE_1080P60, 1U) == OS_EOK);
    atomic_store(&device.InterruptShared.FrameCount, 3U);
    __TakePending(&device, __MS(1000));
    assert(device.Output.FramesSinceStart == 3U && ModuleHostLogContains("first frame interrupt") == 1U);
    assert(BcmDisplayServiceFramesNs(&device, BCM_DISPLAY_POLL_FRAMES) == __MS(16));

    // Frames of the old mode that the worker did not see are not counted.
    atomic_store(&device.InterruptShared.FrameCount, 9U);
    ModuleHostSetClock(start);
    assert(__ApplyListed(&device, MODULE_HOST_MODE_1080P24, 2U) == OS_EOK);
    assert(device.Output.FramesSinceStart == 0U);
    assert(BcmDisplayServiceFramesNs(&device, BCM_DISPLAY_POLL_FRAMES) == __MS(41));
    assert(BcmDisplayServiceFramesNs(&device, BCM_DISPLAY_LIST_TAKE_FRAMES) == __MS(500));

    BcmDisplayServiceStep(&device, start);
    assert(device.Output.FramesSinceStart == 0U && ModuleHostLogContains("first frame interrupt") == 1U);
    BcmDisplayServiceStep(&device, start + __MS(499));
    assert(ModuleHostCount(HostHwDumpState, false, 0) == 0U);
    BcmDisplayServiceStep(&device, start + __MS(500));
    assert(ModuleHostCount(HostHwDumpState, false, 0) == 1U);
    BcmDisplayServiceStep(&device, start + __MS(540));
    assert(ModuleHostCount(HostHwDumpState, false, 0) == 1U);
    BcmDisplayServiceStep(&device, start + __MS(541));
    assert(ModuleHostCount(HostHwDumpState, false, 0) == 2U);
    ModuleHostDestroy(&device);
}

// A stop in which a step fails does not end the switch. The first error is logged,
// and the start is tried.
static void
__TestSwitchOverFailedStop(void)
{
    struct BcmDisplayDevice device;

    __SetUpModes(&device, BcmDisplaySignalHdmi, false);
    assert(__ApplyListed(&device, MODULE_HOST_MODE_1080P60, 1U) == OS_EOK);
    __TakePending(&device, __MS(1000));
    ModuleHostFailCall(HostHwDisableOutput, 1, OS_ETIMEOUT);
    assert(__ApplyListed(&device, MODULE_HOST_MODE_XGA, 2U) == OS_EOK);
    assert(ModuleHostLogContains("stopping the output for another mode failed: ") == 1U);
    assert(ModuleHostFindLast(HostHwEnableOutput) > ModuleHostFindLast(HostHwDisableOutput));
    assert(device.Output.ActiveMode.Timing.HActive == 1024U);
    __TakePending(&device, __MS(2000));
    assert(ModuleHostCount(HostOutputStopped, false, 0) == 0U);
    ModuleHostDestroy(&device);
}

// A picture that cannot be used ends the switch before the old mode is stopped.
static void
__TestSwitchKeepsOldModeWithoutPicture(void)
{
    struct BcmDisplayDevice device;

    __SetUpModes(&device, BcmDisplaySignalHdmi, false);
    assert(__ApplyListed(&device, MODULE_HOST_MODE_1080P60, 1U) == OS_EOK);
    __TakePending(&device, __MS(1000));
    ModuleHostFailCall(HostStorageBeginUse, 2, OS_EOOM);
    assert(__ApplyListed(&device, MODULE_HOST_MODE_XGA, 2U) == OS_EOOM);
    assert(ModuleHostCount(HostHwDisableOutput, false, 0) == 0U);
    assert(ModuleHostCount(HostOutputStopped, false, 0) == 0U);
    assert(device.Hw->OutputState == BcmDisplayOutputOn && device.Output.ActiveMode.Timing.HActive == 1920U);
    assert(device.Output.FrameWatch != BcmDisplayFramesOff && ModuleHostOpenUses() == 1U);
    ModuleHostDestroy(&device);
}

// The start fails, also with a stop that fails before and after it. The module says
// that the output is off, display-common is told once, and every mode of the list
// can be applied next, the old one included.
static void
__TestSwitchStartFails(void)
{
    struct BcmDisplayDevice device;
    uint32_t                uses;

    for (uint32_t next = 0; next < MODULE_HOST_MODES; next++) {
        for (uint32_t stuck = 0; stuck < 2U; stuck++) {
            __SetUpModes(&device, BcmDisplaySignalHdmi, false);
            assert(__ApplyListed(&device, MODULE_HOST_MODE_1080P24, 1U) == OS_EOK);
            __TakePending(&device, __MS(1000));

            ModuleHostSetStopStuck(stuck != 0U);
            ModuleHostFailCall(HostHwEnableOutput, 2, OS_EDEVFAULT);
            assert(__ApplyListed(&device, MODULE_HOST_MODE_2160P30, 2U) == OS_EDEVFAULT);
            __CheckNoActiveMode(&device);
            assert(device.Output.PendingAction == BcmDisplayPendingNone && device.Output.ActiveSlotIdx == -1);
            assert(ModuleHostOpenUses() == 0U);
            assert(ModuleHostCount(HostOutputStopped, true, 0U) == 1U);
            assert(ModuleHostCount(HostListTaken, false, 0) == 1U);
            assert(!BcmDisplayServiceNeedsPoll(&device));
            BcmDisplayServiceStep(&device, __MS(1500));
            assert(ModuleHostCount(HostListTaken, false, 0) == 1U);

            // The output is off, so it has no mode to present in. The picture is
            // not touched.
            uses = ModuleHostCount(HostStorageBeginUse, false, 0);
            assert(__Show(&device, false, 3U) == OS_EBUSY);
            assert(ModuleHostCount(HostStorageBeginUse, false, 0) == uses);

            ModuleHostSetStopStuck(false);
            assert(__ApplyListed(&device, next, 3U) == OS_EOK);
            assert(device.Output.ActiveMode.Timing.PixelClockHz == device.Detection->Modes[next].Timing.PixelClockHz);
            assert(device.Hw->OutputState == BcmDisplayOutputOn);
            __TakePending(&device, __MS(2000));
            assert(ModuleHostOpenUses() == 1U);
            ModuleHostDestroy(&device);
        }
    }

    // A first start that fails is told as well.
    __SetUpModes(&device, BcmDisplaySignalHdmi, false);
    ModuleHostFailCall(HostHwEnableOutput, 1, OS_EDEVFAULT);
    assert(__ApplyListed(&device, MODULE_HOST_MODE_XGA, 1U) == OS_EDEVFAULT);
    __CheckNoActiveMode(&device);
    assert(ModuleHostCount(HostOutputStopped, true, 0U) == 1U && ModuleHostOpenUses() == 0U);
    ModuleHostDestroy(&device);
}

// The output could not be turned off. Its state is not known, so the next picture
// starts it again, also in the mode it had.
static void
__TestApplyAfterFailedTurnOff(void)
{
    struct BcmDisplayDevice      device;
    const struct DisplayBackend* backend;

    __SetUpModes(&device, BcmDisplaySignalHdmi, false);
    backend = ModuleHostDisplayBackend();
    assert(__ApplyListed(&device, MODULE_HOST_MODE_XGA, 1U) == OS_EOK);
    __TakePending(&device, __MS(1000));
    ModuleHostFailCall(HostHwDisableOutput, 1, OS_ETIMEOUT);
    assert(backend->Ops->Apply(backend->Device, 0U, NULL, 2U) == OS_ETIMEOUT);
    assert(ModuleHostCount(HostOutputStopped, false, 0) == 0U && ModuleHostOpenUses() == 1U);
    assert(__ApplyListed(&device, MODULE_HOST_MODE_XGA, 2U) == OS_EOK);
    assert(ModuleHostCount(HostHwEnableOutput, false, 0) == 2U && ModuleHostCount(HostHwPresent, false, 0) == 0U);
    __TakePending(&device, __MS(2000));
    ModuleHostDestroy(&device);
}

// The stop of the platform turns the output off, and no mode stays behind. A stop
// that fails keeps the mode until a later one works.
static void
__TestPlatformStopClearsTheMode(void)
{
    struct BcmDisplayDevice device;

    ModuleHostReset(&device);
    ModuleHostKeepModes(&device, BcmDisplaySignalHdmi, false);
    assert(BcmDisplayPlatformStart(&device) == OS_EOK);
    assert(BcmDisplayServiceStart(&device, 1U) == OS_EOK);
    assert(__ApplyListed(&device, MODULE_HOST_MODE_1080P24, 1U) == OS_EOK);
    assert(BcmDisplayServiceStop(&device) == OS_EOK);
    ModuleHostFailCall(HostHwDisableOutput, 1, OS_ETIMEOUT);
    assert(BcmDisplayPlatformStop(&device) == OS_ETIMEOUT);
    assert(device.Output.ActiveMode.Timing.RefreshMillihertz == 24000U);
    assert(BcmDisplayPlatformStop(&device) == OS_EOK);
    __CheckNoActiveMode(&device);
    assert(device.Output.PendingAction == BcmDisplayPendingNone && ModuleHostOpenUses() == 0U);
    ModuleHostDestroy(&device);
}

/**
 * The backend's share calls reach the storage functions with the module's
 * image record and the token display-common kept, and refuse a missing
 * record without a call.
 */
static void
__TestShareCallsReachStorage(void)
{
    struct BcmDisplayDevice      device;
    struct BcmDisplayImage       image = { 0 };
    struct DisplayImageStorage   storage = { .Storage = &image };
    struct DisplayImageStorage   empty = { 0 };
    const struct DisplayBackend* backend;
    GrantToken_t                 token;

    __ServiceSetUp(&device);
    backend = ModuleHostDisplayBackend();
    assert(backend->Ops->ShareImage(backend->Device, &empty, &token) == OS_EINVALPARAMS);
    assert(ModuleHostCount(HostStorageShare, false, 0) == 0U);
    assert(backend->Ops->ShareImage(backend->Device, &storage, &token) == OS_EOK);
    assert(ModuleHostCount(HostStorageShare, true, (uint64_t)(uintptr_t)&image) == 1U);
    assert(token.ControlHandleID == 404U);
    assert(backend->Ops->UnshareImage(backend->Device, &storage, &token) == OS_EOK);
    assert(ModuleHostCount(HostStorageUnshare, true, 404U) == 1U);
    assert(BcmDisplayServiceStop(&device) == OS_EOK);
    ModuleHostDestroy(&device);
}

int
main(void)
{
    __TestStartAndStopOrder();
    __TestFailureBeforeFirmwareStop();
    __TestFailureAfterFirmwareStop();
    __TestStopRetryStopsEachNodeOnce();
    __TestHotplugLinesByName();
    __TestHotplugLinesInTheStart();
    __TestHotplugNames();
    __TestHotplugLineFailures();
    __TestHotplugHandler();
    __TestInterruptStandInsRefuse();
    __TestUntakenListIsReported();
    __TestActiveModeIsKept();
    __TestNoModeIsLeftBehind();
    __TestLooksFollowTheMode();
    __TestFrameInterruptsAreCounted();
    __TestListIsDescribed();
    __TestIndexOutsideTheList();
    __TestModeIsPassedOn();
    __TestEverySwitch();
    __TestEveryTimingFieldSwitches();
    __TestOtherMonitorSameTiming();
    __TestSwitchOfTheClockOnly();
    __TestTimesAfterASwitch();
    __TestSwitchOverFailedStop();
    __TestSwitchKeepsOldModeWithoutPicture();
    __TestSwitchStartFails();
    __TestApplyAfterFailedTurnOff();
    __TestPlatformStopClearsTheMode();
    __TestShareCallsReachStorage();
    printf("module_test: PASSED\n");
    return 0;
}
