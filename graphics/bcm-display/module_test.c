/**
 * Copyright 2026, Philip Meulengracht
 *
 * Host tests compiling modules/graphics/bcm-display/module platform.c,
 * service.c and interrupt.c unchanged against the stand-ins of
 * module_host.c. Covers the order of the start and the stop, what a failure
 * before and after the firmware stop leaves behind, the report of a display
 * list the scaler does not take with its two register readings, and the count
 * of frame interrupts since the output start.
 */

#include <assert.h>
#include <stdio.h>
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
// closed and the interrupt line freed before the first DeviceStop.
static bool
__FullyStopped(const struct BcmDisplayDevice* device)
{
    int firstStop = ModuleHostFind(HostSetStageStop, 0);
    int dmaClose = ModuleHostFind(HostDmaClose, 0);
    int lineDestroy = ModuleHostFind(HostInterruptDestroy, 0);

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
    assert(ModuleHostFind(HostInterruptDestroy, 0) < firstStop);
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
// keeps the timing for as long as the output is on.
static void
__TestActiveModeIsKept(void)
{
    static const struct BcmDisplayTiming none = { 0 };
    struct BcmDisplayDevice              device;
    const struct BcmDisplayTiming*       fixed = BcmDisplayFixedMode1080p60();
    const struct BcmDisplayTiming*       active = &device.Output.ActiveMode;
    const struct BcmDisplayOutputMode*   mode = ModuleHostEnableMode();
    const struct DisplayBackend*         backend;
    struct DisplayMode                   described;

    __ServiceSetUp(&device);
    backend = ModuleHostDisplayBackend();
    assert(memcmp(active, &none, sizeof(none)) == 0);

    // A failed start leaves no active mode.
    ModuleHostFailCall(HostHwEnableOutput, 1, OS_EDEVFAULT);
    assert(__Show(&device, true, 1U) == OS_EDEVFAULT);
    assert(memcmp(active, &none, sizeof(none)) == 0);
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

    // The mode that clients see is the fixed one.
    assert(backend->Ops->DescribeMode(backend->Device, 0U, 0U, &described) == OS_EOK);
    assert(described.Width == 1920U && described.Height == 1080U && described.RefreshRate == 60000U);

    // A failed stop leaves the output on, with its mode. A stop clears it.
    ModuleHostSetActiveList(BCM_DISPLAY_DLIST_SLOT_0);
    BcmDisplayServiceStep(&device, __MS(1000));
    ModuleHostFailCall(HostHwDisableOutput, 1, OS_ETIMEOUT);
    assert(backend->Ops->Apply(backend->Device, 0U, NULL, 3U) == OS_ETIMEOUT);
    assert(active->HActive == 1920U);
    assert(backend->Ops->Apply(backend->Device, 0U, NULL, 4U) == OS_EOK);
    assert(memcmp(active, &none, sizeof(none)) == 0);
    ModuleHostDestroy(&device);
}

// Checks what must hold while the output is off: no mode is active, and a
// frame counts as one at 60 Hz.
static void
__CheckNoActiveMode(const struct BcmDisplayDevice* device)
{
    static const struct BcmDisplayTiming none = { 0 };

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
    assert(device->Output.ActiveMode.HActive == 1920U && device->Output.ActiveMode.VActive == 1080U);
    assert(device->Output.ActiveMode.RefreshMillihertz == 60000U);
    device->Output.ActiveMode.RefreshMillihertz = 24000U;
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
    assert(device.Output.ActiveMode.RefreshMillihertz == 24000U);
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
        device.Output.ActiveMode.RefreshMillihertz = times[i].RefreshMillihertz;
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
    __TestUntakenListIsReported();
    __TestActiveModeIsKept();
    __TestNoModeIsLeftBehind();
    __TestLooksFollowTheMode();
    __TestFrameInterruptsAreCounted();
    __TestShareCallsReachStorage();
    printf("module_test: PASSED\n");
    return 0;
}
