/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * bcm-display mode switch test
 * - The module's service.c, render.c and session_handle.c with the real
 *   display-common, on the hardware and kernel stand-ins of module_host.h. Only the
 *   server side of the contract is left out: the test calls the service with the
 *   module lock held, as DisplayRequestBegin does.
 * - A switch as a client sees it, a start that fails, a present that is held for
 *   rendering, a list that is gone, and a session that ends while a switch runs.
 * - The detection with a client: what it sees when the monitor goes and another one
 *   comes, and an interrupt while a switch runs.
 */

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include "../edid/builder.h"
#include "module_host.h"
#include "monitor_host.h"

#define __MS(ms)     ((uint64_t)(ms) * UINT64_C(1000000))
#define __PRINCIPAL  UINT64_C(50)
#define __ENDPOINT   UINT64_C(60)
#define __MAX_EVENTS 32U

// The graphics device that the stand-in of deviced names.
#define __GRAPHICS_DEVICE 300U

/**
 * The events the service sent.
 * Order: P for presented, R for released and C for output_changed, in the order they
 *        came.
 */
struct __Events {
    char                    Order[__MAX_EVENTS];
    uint32_t                Count;
    struct DisplayObjectRef LastPresented;
    struct DisplayObjectRef LastReleased;
    oserr_t                 LastReady;
    enum DisplayOutputState LastState;
};

/**
 * The module with one control session.
 * Images: One image for each mode of ModuleHostKeepModes.
 */
struct __Module {
    struct BcmDisplayDevice  Device;
    struct DisplaySessionRef Session;
    GrantToken_t             Token;
    struct DisplayObjectRef  Images[MODULE_HOST_MODES];
    uint64_t                 NextCreationId;
};

static struct __Events g_events;

static const struct DisplayCaller g_caller = { .Principal = __PRINCIPAL, .Endpoint = __ENDPOINT };

/////////////////////////////////////////////////////////////////////////////
// The event senders. protocol.c of display-common has the real ones.

static void
__Note(char kind)
{
    assert(g_events.Count < __MAX_EVENTS - 1U);
    g_events.Order[g_events.Count++] = kind;
}

static void
__OnPresented(uint64_t endpoint, uint32_t output, const struct DisplayObjectRef* image, uint64_t sequence, uint64_t time)
{
    (void)sequence;
    (void)time;
    assert(endpoint == __ENDPOINT && output == 0U);
    g_events.LastPresented = *image;
    __Note('P');
}

static void
__OnReleased(uint64_t endpoint, const struct DisplayObjectRef* image)
{
    assert(endpoint == __ENDPOINT);
    g_events.LastReleased = *image;
    __Note('R');
}

static void
__OnOutputChanged(uint64_t endpoint, uint32_t output, enum DisplayOutputState state)
{
    assert(endpoint == __ENDPOINT && output == 0U && ModuleHostLockHeld());
    g_events.LastState = state;
    __Note('C');
}

static void
__OnRenderSourceReady(uint64_t endpoint, const struct DisplayObjectRef* image, oserr_t status)
{
    (void)image;
    assert(endpoint == __ENDPOINT);
    g_events.LastReady = status;
}

const struct DisplayEventOps*
DisplayProtocolEvents(void)
{
    static const struct DisplayEventOps events = {
        .Presented = __OnPresented,
        .Released = __OnReleased,
        .OutputChanged = __OnOutputChanged,
        .RenderSourceReady = __OnRenderSourceReady
    };
    return &events;
}

/////////////////////////////////////////////////////////////////////////////
// Requests and worker runs, each under the module lock.

static bool
__Same(const struct DisplayObjectRef* a, const struct DisplayObjectRef* b)
{
    return a->Slot == b->Slot && a->Generation == b->Generation && a->Type == b->Type;
}

static oserr_t
__ApplyState(struct __Module* module, const struct DisplayState* state)
{
    oserr_t status;

    usched_mtx_lock(module->Device.ModuleLock);
    status = DisplayStateApply(module->Device.Display, &g_caller, &module->Session, 0U, state);
    usched_mtx_unlock(module->Device.ModuleLock);
    return status;
}

// Applies a mode of the list with the image of its size.
static oserr_t
__ApplyMode(struct __Module* module, uint32_t mode)
{
    struct DisplayState state = {
        .Kind = DisplayStateImage,
        .Mode = mode,
        .ListNumber = module->Device.Detection->ListNumber,
        .Image = module->Images[mode]
    };

    return __ApplyState(module, &state);
}

static oserr_t
__Present(struct __Module* module, uint32_t mode, uint64_t requestId, uint64_t renderPoint)
{
    oserr_t status;

    usched_mtx_lock(module->Device.ModuleLock);
    status = DisplayImagePresentRendered(module->Device.Display, &g_caller, &module->Session, 0U,
                                         &module->Images[mode], requestId, renderPoint);
    usched_mtx_unlock(module->Device.ModuleLock);
    return status;
}

static void
__Step(struct __Module* module, uint64_t now)
{
    usched_mtx_lock(module->Device.ModuleLock);
    BcmDisplayServiceStep(&module->Device, now);
    usched_mtx_unlock(module->Device.ModuleLock);
}

// Lets the scaler take the pending list, and the worker report it.
static void
__Take(struct __Module* module, uint64_t now)
{
    assert(module->Device.Output.PendingAction == BcmDisplayPendingScanout);
    ModuleHostSetActiveList(module->Device.Output.PendingSlotWord);
    __Step(module, now);
    assert(module->Device.Output.PendingAction == BcmDisplayPendingNone);
}

static void
__OpenSession(struct __Module* module)
{
    const struct BcmDisplayDetection* list = module->Device.Detection;

    usched_mtx_lock(module->Device.ModuleLock);
    assert(DisplaySessionOpen(module->Device.Display, &g_caller, MODULE_HOST_HVS_ID, DISPLAY_COMMON_VERSION,
                              DISPLAY_OPEN_CONTROL, &module->Session, &module->Token) == OS_EOK);
    for (uint32_t i = 0; i < MODULE_HOST_MODES && i < list->ModeCount; i++) {
        struct DisplayImageDescription description = {
            .Format = DisplayFormatXrgb8888,
            .Layout = DisplayLayoutLinear,
            .Width = list->Modes[i].Timing.HActive,
            .Height = list->Modes[i].Timing.VActive,
            .Stride = list->Modes[i].Timing.HActive * 4U
        };
        struct DisplayImageStorage storage;

        assert(DisplayImageCreate(module->Device.Display, &g_caller, &module->Session, i + 1U, &description,
                                  &module->Images[i], &storage) == OS_EOK);
    }
    usched_mtx_unlock(module->Device.ModuleLock);
}

static void
__KeepHostModes(struct BcmDisplayDevice* device)
{
    ModuleHostKeepModes(device, BcmDisplaySignalHdmi, true);
}

// Finds no monitor, as at the start of a board without one.
static void
__DetectNoMonitor(struct BcmDisplayDevice* device)
{
    ModuleHostSetHotplug(0U);
    BcmDisplayDetect(device, ModuleHostToken());
}

// Starts the module as main.c does, with the kept list that detect gives it, and opens
// a control session with an image for each of its first modes.
static void
__SetUpWith(struct __Module* module, void (*detect)(struct BcmDisplayDevice* device))
{
    struct BcmDisplayDevice* device = &module->Device;
    uuid_t                   job;

    memset(module, 0, sizeof(*module));
    memset(&g_events, 0, sizeof(g_events));
    ModuleHostReset(device);
    ModuleHostRenderReset(device);
    assert(BcmDisplayPlatformStart(device) == OS_EOK);
    detect(device);
    usched_mtx_lock(device->ModuleLock);
    assert(BcmDisplaySessionHandlesStart(device, &job) == OS_EOK);
    assert(BcmDisplayServiceStart(device, 1U) == OS_EOK);
    device->Stage = BcmDisplayDeviceServing;
    usched_mtx_unlock(device->ModuleLock);
    __OpenSession(module);
}

static void
__SetUp(struct __Module* module)
{
    __SetUpWith(module, __KeepHostModes);
}

// Stops the module. Nothing may be left of the images, whatever the test did.
static void
__TearDown(struct __Module* module)
{
    struct BcmDisplayDevice* device = &module->Device;
    oserr_t                  status;

    BcmDisplayRenderStop(device);
    BcmDisplayRenderCloseSessions(device);
    usched_mtx_lock(device->ModuleLock);
    SessionHandleServiceStop(&device->SessionHandles);
    usched_mtx_unlock(device->ModuleLock);
    SessionHandleServiceClose(&device->SessionHandles);

    usched_mtx_lock(device->ModuleLock);
    status = BcmDisplayServiceStop(device);
    for (uint32_t i = 0; i < 4U && status == OS_EBUSY; i++) {
        ModuleHostSetActiveList(device->Output.PendingSlotWord);
        BcmDisplayServiceStep(device, __MS(90000U + i));
        status = BcmDisplayServiceStop(device);
    }
    assert(status == OS_EOK);
    assert(BcmDisplayPlatformStop(device) == OS_EOK);
    usched_mtx_unlock(device->ModuleLock);
    assert(ModuleHostLiveImages() == 0U && ModuleHostOpenUses() == 0U);
    assert(ModuleHostLockFaults() == 0U);
    ModuleHostDestroy(device);
}

/////////////////////////////////////////////////////////////////////////////

// The client goes through the list. The old image is released when the scaler took
// the first list of the new mode, and not before.
static void
__TestSwitchThroughTheList(void)
{
    struct __Module module;

    __SetUp(&module);
    assert(__ApplyMode(&module, 0U) == OS_EOK);
    __Take(&module, __MS(1000));
    assert(strcmp(g_events.Order, "P") == 0);
    for (uint32_t mode = 1U; mode < MODULE_HOST_MODES; mode++) {
        assert(__ApplyMode(&module, mode) == OS_EOK);
        assert(ModuleHostEnableMode()->Timing.PixelClockHz ==
               module.Device.Detection->Modes[mode].Timing.PixelClockHz);
        assert(g_events.Count == 2U * mode - 1U);

        // The list of the new mode is not taken yet, so nothing else is accepted.
        assert(__ApplyMode(&module, 0U) == OS_EBUSY);
        __Take(&module, __MS(1000U + mode * 100U));
        assert(__Same(&g_events.LastPresented, &module.Images[mode]));
        assert(__Same(&g_events.LastReleased, &module.Images[mode - 1U]));
    }
    assert(strcmp(g_events.Order, "PPRPRPR") == 0);
    __TearDown(&module);
}

// The start in the new mode fails. The client gets the error and its image back, a
// present is refused, and any mode of the list works after it.
static void
__TestFailedSwitch(void)
{
    struct __Module module;

    for (uint32_t next = 0; next < MODULE_HOST_MODES; next++) {
        __SetUp(&module);
        assert(__ApplyMode(&module, MODULE_HOST_MODE_1080P24) == OS_EOK);
        __Take(&module, __MS(1000));

        ModuleHostFailCall(HostHwEnableOutput, 2U, OS_EDEVFAULT);
        assert(__ApplyMode(&module, MODULE_HOST_MODE_XGA) == OS_EDEVFAULT);
        assert(strcmp(g_events.Order, "PR") == 0);
        assert(__Same(&g_events.LastReleased, &module.Images[MODULE_HOST_MODE_1080P24]));
        assert(module.Device.Output.FrameWatch == BcmDisplayFramesOff);
        assert(__Present(&module, MODULE_HOST_MODE_1080P24, 1U, 0U) == OS_EINVALPARAMS);
        __Step(&module, __MS(1100));
        assert(strcmp(g_events.Order, "PR") == 0);

        assert(__ApplyMode(&module, next) == OS_EOK);
        __Take(&module, __MS(2000));
        assert(strcmp(g_events.Order, "PRP") == 0);
        assert(__Same(&g_events.LastPresented, &module.Images[next]));
        assert(__Present(&module, next, 1U, 0U) == OS_EOK);
        __Take(&module, __MS(2100));
        __TearDown(&module);
    }
}

// The client let go of the image on the screen before the switch that fails. Its
// storage is freed in the middle of the failing apply_state.
static void
__TestFailedSwitchFreesReleasedImage(void)
{
    struct __Module module;

    __SetUp(&module);
    assert(__ApplyMode(&module, MODULE_HOST_MODE_1080P60) == OS_EOK);
    __Take(&module, __MS(1000));
    usched_mtx_lock(module.Device.ModuleLock);
    assert(DisplayImageRelease(module.Device.Display, &g_caller, &module.Session, &module.Images[0]) == OS_EOK);
    usched_mtx_unlock(module.Device.ModuleLock);
    assert(ModuleHostLiveImages() == MODULE_HOST_MODES);
    ModuleHostFailCall(HostHwEnableOutput, 2U, OS_EDEVFAULT);
    assert(__ApplyMode(&module, MODULE_HOST_MODE_XGA) == OS_EDEVFAULT);
    assert(ModuleHostLiveImages() == MODULE_HOST_MODES - 1U);
    assert(strcmp(g_events.Order, "P") == 0);
    __TearDown(&module);
}

// A present is held for the jobs that render its image. The switch is refused until
// the present was shown, so a held present never meets another mode.
static void
__TestHeldPresentRefusesSwitch(void)
{
    struct __Module           module;
    GraphicsProgressRecord_t* record;
    GrantToken_t              token;
    uint32_t                  stops;

    __SetUp(&module);
    assert(__ApplyMode(&module, MODULE_HOST_MODE_1080P60) == OS_EOK);
    __Take(&module, __MS(1000));

    usched_mtx_lock(module.Device.ModuleLock);
    assert(DisplayImageShare(module.Device.Display, &g_caller, &module.Session, &module.Images[1], &token) == OS_EOK);
    assert(DisplayRenderSourceAttach(module.Device.Display, &g_caller, &module.Session, &module.Images[1],
                                     __GRAPHICS_DEVICE) == OS_EOK);
    usched_mtx_unlock(module.Device.ModuleLock);
    g_events.LastReady = OS_EUNKNOWN;
    assert(BcmDisplayRenderSetupNext(&module.Device) && g_events.LastReady == OS_EOK);

    // Mode 1 has the size of mode 0, so its image can be presented in mode 0.
    record = ModuleHostRecord();
    atomic_store(&record->AcceptedThrough, 5U);
    atomic_store(&record->EndedThrough, 4U);
    assert(__Present(&module, 1U, 1U, 5U) == OS_EOK);
    assert(module.Device.Output.PendingAction == BcmDisplayPendingNone);

    stops = ModuleHostCount(HostHwDisableOutput, false, 0);
    for (uint32_t mode = 0; mode < MODULE_HOST_MODES; mode++) {
        assert(__ApplyMode(&module, mode) == OS_EBUSY);
    }
    __Step(&module, __MS(1100));
    assert(__ApplyMode(&module, MODULE_HOST_MODE_2160P30) == OS_EBUSY);
    assert(ModuleHostCount(HostHwDisableOutput, false, 0) == stops);
    assert(ModuleHostCount(HostHwEnableOutput, false, 0) == 1U && ModuleHostCount(HostHwPresent, false, 0) == 0U);

    // The jobs end. The present is shown in the mode it was made for, and the switch
    // works after it.
    atomic_store(&record->EndedThrough, 5U);
    atomic_fetch_add(&record->Changes, 1U);
    __Step(&module, __MS(1200));
    assert(ModuleHostCount(HostHwPresent, false, 0) == 1U);
    assert(module.Device.Output.ActiveMode.Timing.RefreshMillihertz == 60000U);
    assert(__ApplyMode(&module, MODULE_HOST_MODE_2160P30) == OS_EBUSY);
    __Take(&module, __MS(1300));
    assert(__Same(&g_events.LastPresented, &module.Images[1]));
    assert(__ApplyMode(&module, MODULE_HOST_MODE_2160P30) == OS_EOK);
    __Take(&module, __MS(1400));
    __TearDown(&module);
}

// The kept list is replaced by one with a single mode, while the output runs in the
// second mode of the old one. A state with the old number is refused before the module
// looks at a timing, and the output stays as it is. Presents go on in the mode that is
// on, although the list no longer has its index.
static void
__TestOldListIsRefused(void)
{
    struct __Module     module;
    struct DisplayState state;

    __SetUp(&module);
    assert(__ApplyMode(&module, MODULE_HOST_MODE_1080P24) == OS_EOK);
    __Take(&module, __MS(1000));
    state = (struct DisplayState) {
        .Kind = DisplayStateImage,
        .Mode = MODULE_HOST_MODE_2160P30,
        .ListNumber = module.Device.Detection->ListNumber,
        .Image = module.Images[MODULE_HOST_MODE_2160P30]
    };

    ModuleHostKeepModes(&module.Device, BcmDisplaySignalHdmi, true);
    module.Device.Detection->ModeCount = 1U;
    assert(__ApplyState(&module, &state) == OS_ENOENT);
    state.ListNumber = module.Device.Detection->ListNumber;
    assert(__ApplyState(&module, &state) == OS_ENOENT);
    assert(ModuleHostCount(HostHwDisableOutput, false, 0) == 0U);
    assert(__Present(&module, MODULE_HOST_MODE_1080P60, 1U, 0U) == OS_EOK);
    __Take(&module, __MS(1100));
    assert(module.Device.Output.ActiveMode.Timing.RefreshMillihertz == 24000U);
    assert(__ApplyMode(&module, 0U) == OS_EOK);
    assert(module.Device.Output.ActiveMode.Timing.RefreshMillihertz == 60000U);
    __Take(&module, __MS(1200));
    __TearDown(&module);
}

/////////////////////////////////////////////////////////////////////////////
// A session that ends during a switch

/**
 * A client that ends in the middle of a switch, and the cleanup job in a thread of
 * its own.
 * ResourceId: The session handle the client holds.
 */
struct __Ending {
    struct __Module* Module;
    uuid_t           ResourceId;
    pthread_t        Cleanup;
};

static void*
__CleanupThread(void* context)
{
    struct __Ending* ending = context;

    assert(SessionHandleServiceNext(&ending->Module->Device.SessionHandles));
    return NULL;
}

// Runs in the hardware layer, with the module lock held, where the real one sleeps.
// The end of the client wakes the cleanup job, which comes as far as the lock.
static void
__EndClient(void* context)
{
    struct __Ending* ending = context;

    assert(ModuleHostLockHeld());
    ModuleHostClientRelease(ending->ResourceId);
    assert(pthread_create(&ending->Cleanup, NULL, __CleanupThread, ending) == 0);
    ModuleHostAwaitLockWaiter();
}

// Applies XGA and lets the client end inside call. Returns the answer of the apply.
static oserr_t
__SwitchWhileClientEnds(struct __Module* module, enum ModuleHostCall call)
{
    struct __Ending               ending = { .Module = module };
    const struct ModuleHostEvent* events;
    uint32_t                      count;
    oserr_t                       status;

    events = ModuleHostEvents(&count);
    ending.ResourceId = (uuid_t)events[ModuleHostFindLast(HostHandleCreate)].Value;
    assert(ModuleHostClientImport(&module->Token, (uuid_t)__PRINCIPAL) == OS_EOK);
    ModuleHostAllowLockWait(true);
    ModuleHostDuringCall(call, __EndClient, &ending);
    status = __ApplyMode(module, MODULE_HOST_MODE_XGA);
    assert(pthread_join(ending.Cleanup, NULL) == 0);
    ModuleHostAllowLockWait(false);
    return status;
}

// The client ends in the stop or in the start of a switch. The cleanup job waits until
// the switch is over. It then finds the output on in the new mode, and the session ends
// once the scaler took the list. The next client gets control and every mode.
static void
__TestSessionEndsDuringSwitch(void)
{
    static const enum ModuleHostCall calls[] = { HostHwDisableOutput, HostHwEnableOutput };

    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
        struct __Module module;

        __SetUp(&module);
        assert(__ApplyMode(&module, MODULE_HOST_MODE_1080P60) == OS_EOK);
        __Take(&module, __MS(1000));
        assert(__SwitchWhileClientEnds(&module, calls[i]) == OS_EOK);

        // The output runs in the new mode, with its list still pending.
        assert(module.Device.Hw->OutputState == BcmDisplayOutputOn);
        assert(module.Device.Output.ActiveMode.Timing.HActive == 1024U);
        assert(module.Device.Output.PendingAction == BcmDisplayPendingScanout);
        assert(ModuleHostLogContains("waits for the scaler to take its last list") == 1U);
        assert(__ApplyMode(&module, MODULE_HOST_MODE_1080P60) == OS_EBUSY);

        ModuleHostSetActiveList(module.Device.Output.PendingSlotWord);
        __Step(&module, __MS(2000));
        assert(module.Device.Hw->OutputState == BcmDisplayOutputOff);
        assert(module.Device.Output.ActiveMode.Timing.HActive == 0U);
        __Step(&module, __MS(2100));
        assert(ModuleHostLiveImages() == 0U && ModuleHostOpenUses() == 0U);
        assert(strcmp(g_events.Order, "P") == 0);

        __OpenSession(&module);
        assert(__ApplyMode(&module, MODULE_HOST_MODE_2160P30) == OS_EOK);
        __Take(&module, __MS(3000));
        __TearDown(&module);
    }
}

// The same with a start that fails. The cleanup job finds an output that is off, so the
// session ends at once, without another stop.
static void
__TestSessionEndsDuringFailedSwitch(void)
{
    static const enum ModuleHostCall calls[] = { HostHwDisableOutput, HostHwEnableOutput };

    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
        struct __Module module;

        __SetUp(&module);
        assert(__ApplyMode(&module, MODULE_HOST_MODE_1080P60) == OS_EOK);
        __Take(&module, __MS(1000));
        ModuleHostFailCall(HostHwEnableOutput, 2U, OS_EDEVFAULT);
        assert(__SwitchWhileClientEnds(&module, calls[i]) == OS_EDEVFAULT);
        assert(ModuleHostCount(HostHwDisableOutput, false, 0) == 1U);
        assert(module.Device.Hw->OutputState == BcmDisplayOutputOff);
        assert(ModuleHostLiveImages() == 0U && ModuleHostOpenUses() == 0U);

        __OpenSession(&module);
        assert(__ApplyMode(&module, MODULE_HOST_MODE_1080P60) == OS_EOK);
        __Take(&module, __MS(2000));
        __TearDown(&module);
    }
}

/////////////////////////////////////////////////////////////////////////////
// The detection with a client

// Gives the monitor an EDID with 1024x768 at 60 Hz as its one mode. With hdmi it has the
// vendor block of an HDMI monitor.
static void
__ConnectXgaMonitor(bool hdmi)
{
    static const uint8_t vendor[] = { 0x03, 0x0C, 0x00, 0x10, 0x00 };
    uint8_t              blocks[2U * EDID_BLOCK_BYTES] = { 0 };

    TestBaseBlock(blocks, 3);

    // The established timing 1024x768 at 60 Hz.
    blocks[36] = 0x08;
    blocks[126] = hdmi ? 1U : 0U;
    TestSeal(blocks);
    if (hdmi) {
        TestCtaBlock(&blocks[EDID_BLOCK_BYTES]);
        TestAddDataBlock(&blocks[EDID_BLOCK_BYTES], 3, vendor, sizeof(vendor));
        TestSeal(&blocks[EDID_BLOCK_BYTES]);
    }
    MonitorHostSetBlocks(blocks, hdmi ? 2U : 1U);
    ModuleHostSetHotplug(1U);
}

// Fires a hot plug line and runs the round that follows.
static void
__MonitorRound(struct __Module* module)
{
    assert(ModuleHostDeliver(MODULE_HOST_HDMI_ID, 4U));
    BcmDisplayHotplugRound(&module->Device, ModuleHostToken(), __MS(5000));
}

static struct DisplayOutputInfo
__QueryOutput(struct __Module* module)
{
    struct DisplayOutputInfo info;

    usched_mtx_lock(module->Device.ModuleLock);
    assert(DisplayOutputQuery(module->Device.Display, &g_caller, &module->Session, 0U, &info) == OS_EOK);
    usched_mtx_unlock(module->Device.ModuleLock);
    return info;
}

// A board starts without a monitor and shows a picture in the fallback list, driven as
// DVI. An HDMI monitor with the same timing arrives, goes and comes back. The output
// starts again only when the client applies the new list.
static void
__TestMonitorArrivesGoesAndReturns(void)
{
    struct __Module          module;
    struct DisplayOutputInfo info;
    struct DisplayState      old;

    __SetUpWith(&module, __DetectNoMonitor);
    info = __QueryOutput(&module);
    assert(info.State == DisplayOutputDisconnected && info.ListNumber == 2U && info.ModeCount == 3U);
    assert(__ApplyMode(&module, 0U) == OS_EOK);
    __Take(&module, __MS(1000));
    assert(ModuleHostEnableMode()->Signal == BcmDisplaySignalDvi);
    old = (struct DisplayState) { .Kind = DisplayStateImage, .ListNumber = 2U, .Image = module.Images[0] };

    // The monitor arrives. The output runs on, and so do presents.
    __ConnectXgaMonitor(true);
    __MonitorRound(&module);
    assert(strcmp(g_events.Order, "PC") == 0 && g_events.LastState == DisplayOutputConnected);
    info = __QueryOutput(&module);
    assert(info.State == DisplayOutputConnected && info.ListNumber == 3U && info.ModeCount == 1U);
    assert(__Present(&module, 0U, 1U, 0U) == OS_EOK);
    __Take(&module, __MS(1100));
    assert(ModuleHostCount(HostHwEnableOutput, false, 0) == 1U && ModuleHostCount(HostHwDisableOutput, false, 0) == 0U);

    // The old number is refused. The new list has the same timing for another kind of
    // monitor, so the output starts again.
    assert(__ApplyState(&module, &old) == OS_ENOENT);
    assert(__ApplyMode(&module, 0U) == OS_EOK);
    assert(ModuleHostCount(HostHwEnableOutput, false, 0) == 2U && ModuleHostCount(HostHwDisableOutput, false, 0) == 1U);
    assert(ModuleHostEnableMode()->Signal == BcmDisplaySignalHdmi);
    __Take(&module, __MS(1200));

    // It goes. The list can still be applied, and the picture still changes.
    ModuleHostSetHotplug(0U);
    __MonitorRound(&module);
    assert(g_events.LastState == DisplayOutputDisconnected);
    info = __QueryOutput(&module);
    assert(info.State == DisplayOutputDisconnected && info.ListNumber == 3U && info.ModeCount == 1U);
    assert(__Present(&module, 0U, 2U, 0U) == OS_EOK);
    __Take(&module, __MS(1300));
    assert(__ApplyMode(&module, 0U) == OS_EOK);
    __Take(&module, __MS(1400));

    // It returns, with nothing new for the client but the state.
    ModuleHostSetHotplug(1U);
    __MonitorRound(&module);
    assert(g_events.LastState == DisplayOutputConnected && __QueryOutput(&module).ListNumber == 3U);
    assert(strcmp(g_events.Order, "PCPPCPPC") == 0);
    assert(ModuleHostCount(HostHwEnableOutput, false, 0) == 2U && ModuleHostCount(HostHwDisableOutput, false, 0) == 1U);
    __TearDown(&module);
}

// Finds an HDMI monitor that does not answer the first read of its EDID.
static void
__DetectSilentMonitor(struct BcmDisplayDevice* device)
{
    __ConnectXgaMonitor(true);
    MonitorHostSetFault(1U, 5U, MonitorNack);
    BcmDisplayDetect(device, ModuleHostToken());
}

// The client opens the display and shows a picture before the second read of the start.
// That read gives it a new list, and the output runs on until it applies the list.
static void
__TestSecondReadOfTheStart(void)
{
    struct __Module          module;
    struct DisplayOutputInfo info;

    __SetUpWith(&module, __DetectSilentMonitor);
    info = __QueryOutput(&module);
    assert(info.State == DisplayOutputConnected && info.ListNumber == 2U && info.ModeCount == 3U);
    assert(__ApplyMode(&module, 0U) == OS_EOK);
    __Take(&module, __MS(500));
    BcmDisplayHotplugRound(&module.Device, ModuleHostToken(), module.Device.Hotplug.SecondReadAt);
    assert(strcmp(g_events.Order, "PC") == 0 && g_events.LastState == DisplayOutputConnected);
    info = __QueryOutput(&module);
    assert(info.ListNumber == 3U && info.ModeCount == 1U);
    assert(ModuleHostCount(HostHwEnableOutput, false, 0) == 1U);
    assert(__ApplyMode(&module, 0U) == OS_EOK);
    assert(ModuleHostEnableMode()->Signal == BcmDisplaySignalHdmi);
    __Take(&module, __MS(2000));
    __TearDown(&module);
}

/** A round of the detection job in a thread of its own. */
struct __Rounding {
    struct __Module* Module;
    pthread_t        Thread;
};

static void*
__RoundThread(void* context)
{
    struct __Rounding* rounding = context;

    __MonitorRound(rounding->Module);
    return NULL;
}

// Runs in the hardware layer, with the module lock held. The interrupt comes there, and
// its round gets as far as the lock.
static void
__InterruptInSwitch(void* context)
{
    struct __Rounding* rounding = context;

    assert(ModuleHostLockHeld());
    __ConnectXgaMonitor(false);
    assert(pthread_create(&rounding->Thread, NULL, __RoundThread, rounding) == 0);
    ModuleHostAwaitLockWaiter();
    assert(ModuleHostCount(HostHwReadHotplug, false, 0) == 0U);
}

// Another monitor arrives while the output stops or starts. The switch ends in the mode
// it was asked for, from the list it was chosen from. Then the round reads the register
// and replaces the list.
static void
__TestInterruptDuringSwitch(void)
{
    static const enum ModuleHostCall calls[] = { HostHwDisableOutput, HostHwEnableOutput };

    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
        struct __Module   module;
        struct __Rounding rounding = { .Module = &module };

        __SetUp(&module);
        assert(__ApplyMode(&module, MODULE_HOST_MODE_1080P60) == OS_EOK);
        __Take(&module, __MS(1000));
        ModuleHostAllowLockWait(true);
        ModuleHostDuringCall(calls[i], __InterruptInSwitch, &rounding);
        assert(__ApplyMode(&module, MODULE_HOST_MODE_2160P30) == OS_EOK);
        assert(pthread_join(rounding.Thread, NULL) == 0);
        ModuleHostAllowLockWait(false);

        assert(module.Device.Hw->OutputState == BcmDisplayOutputOn);
        assert(module.Device.Output.ActiveMode.Timing.HActive == 3840U);
        assert(ModuleHostFindLast(HostHwReadHotplug) > ModuleHostFindLast(HostHwEnableOutput));
        assert(ModuleHostCount(HostHwEnableOutput, false, 0) == 2U);
        assert(strcmp(g_events.Order, "PC") == 0 && g_events.LastState == DisplayOutputConnected);
        assert(module.Device.Detection->ListNumber == 8U && module.Device.Detection->ModeCount == 1U);
        __Take(&module, __MS(2000));
        assert(strcmp(g_events.Order, "PCPR") == 0);
        __TearDown(&module);
    }
}

// A session that is closed gets no event, and a change without a session is kept.
static void
__TestChangeWithoutSession(void)
{
    struct __Module module;

    __SetUp(&module);
    usched_mtx_lock(module.Device.ModuleLock);
    assert(DisplaySessionClose(module.Device.Display, &g_caller, &module.Session) == OS_EOK);
    usched_mtx_unlock(module.Device.ModuleLock);
    ModuleHostSetHotplug(0U);
    __MonitorRound(&module);
    assert(g_events.Count == 0U && module.Device.Detection->Hotplug.State == BcmDisplayMonitorAbsent);
    __OpenSession(&module);
    assert(__QueryOutput(&module).State == DisplayOutputDisconnected);
    __TearDown(&module);
}

int
main(void)
{
    __TestSwitchThroughTheList();
    __TestFailedSwitch();
    __TestFailedSwitchFreesReleasedImage();
    __TestHeldPresentRefusesSwitch();
    __TestOldListIsRefused();
    __TestSessionEndsDuringSwitch();
    __TestSessionEndsDuringFailedSwitch();
    __TestMonitorArrivesGoesAndReturns();
    __TestSecondReadOfTheStart();
    __TestInterruptDuringSwitch();
    __TestChangeWithoutSession();
    printf("switch_test: PASSED\n");
    return 0;
}
