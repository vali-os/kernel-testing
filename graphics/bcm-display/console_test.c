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
 * bcm-display console test
 * - The module and the real display-common, as in switch_test.c, with two clients: a
 *   console client, whose picture is on the screen while no other client shows one,
 *   and a control client.
 * - What the hardware layer gets when the control client takes the screen and gives it
 *   back, in the mode of the console and in another one, by a close and by the end of
 *   its process, and when a start fails or the list of modes is replaced.
 */

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "module_host.h"

#define __MS(ms)     ((uint64_t)(ms) * UINT64_C(1000000))
#define __MAX_EVENTS 16U

/**
 * One client with a session.
 * Order: P for presented and R for released, in the order they came.
 * ResourceId: The session handle the client holds.
 * Images: One image for each mode of g_modes, by mode index.
 */
struct __Client {
    struct DisplayCaller     Caller;
    uint32_t                 Flags;
    struct DisplaySessionRef Session;
    uuid_t                   ResourceId;
    struct DisplayObjectRef  Images[MODULE_HOST_MODES];
    char                     Order[__MAX_EVENTS];
    uint32_t                 EventCount;
};

// The modes the clients use. The console session can have two images.
static const uint32_t g_modes[] = { MODULE_HOST_MODE_1080P60, MODULE_HOST_MODE_XGA };

static struct __Client g_console;
static struct __Client g_control;

/////////////////////////////////////////////////////////////////////////////
// The event senders. protocol.c of display-common has the real ones.

static bool
__Same(const struct DisplayObjectRef* a, const struct DisplayObjectRef* b)
{
    return a->Slot == b->Slot && a->Generation == b->Generation && a->Type == b->Type;
}

// Notes an event, which must reach the client that has the image.
static void
__Note(uint64_t endpoint, const struct DisplayObjectRef* image, char kind)
{
    struct __Client* client = endpoint == g_console.Caller.Endpoint ? &g_console : &g_control;

    assert(endpoint == client->Caller.Endpoint && client->EventCount < __MAX_EVENTS - 1U);
    assert(__Same(image, &client->Images[MODULE_HOST_MODE_1080P60]) ||
           __Same(image, &client->Images[MODULE_HOST_MODE_XGA]));
    client->Order[client->EventCount++] = kind;
    client->Order[client->EventCount] = '\0';
}

static void
__OnPresented(uint64_t endpoint, uint32_t output, const struct DisplayObjectRef* image, uint64_t sequence, uint64_t time)
{
    (void)sequence;
    (void)time;
    assert(output == 0U);
    __Note(endpoint, image, 'P');
}

static void
__OnReleased(uint64_t endpoint, const struct DisplayObjectRef* image)
{
    __Note(endpoint, image, 'R');
}

static void
__OnOutputChanged(uint64_t endpoint, uint32_t output, enum DisplayOutputState state)
{
    (void)endpoint;
    (void)output;
    (void)state;
}

static void
__OnRenderSourceReady(uint64_t endpoint, const struct DisplayObjectRef* image, oserr_t status)
{
    (void)endpoint;
    (void)image;
    (void)status;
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

static oserr_t
__ApplyState(struct BcmDisplayDevice* device, struct __Client* client, const struct DisplayState* state)
{
    oserr_t status;

    usched_mtx_lock(device->ModuleLock);
    status = DisplayStateApply(device->Display, &client->Caller, &client->Session, 0U, state);
    usched_mtx_unlock(device->ModuleLock);
    return status;
}

// Applies a mode of the list with the client's image of its size.
static oserr_t
__ApplyMode(struct BcmDisplayDevice* device, struct __Client* client, uint32_t mode)
{
    struct DisplayState state = {
        .Kind = DisplayStateImage,
        .Mode = mode,
        .ListNumber = device->Detection->ListNumber,
        .Image = client->Images[mode]
    };

    return __ApplyState(device, client, &state);
}

static oserr_t
__ApplyOff(struct BcmDisplayDevice* device, struct __Client* client)
{
    struct DisplayState state = { .Kind = DisplayStateOff };

    return __ApplyState(device, client, &state);
}

static void
__Step(struct BcmDisplayDevice* device, uint64_t now)
{
    usched_mtx_lock(device->ModuleLock);
    BcmDisplayServiceStep(device, now);
    usched_mtx_unlock(device->ModuleLock);
}

// Lets the scaler take the pending list, and the worker report it.
static void
__Take(struct BcmDisplayDevice* device, uint64_t now)
{
    assert(device->Output.PendingAction == BcmDisplayPendingScanout);
    ModuleHostSetActiveList(device->Output.PendingSlotWord);
    __Step(device, now);
}

static void
__Open(struct BcmDisplayDevice* device, struct __Client* client)
{
    const struct BcmDisplayDetection* list = device->Detection;
    const struct ModuleHostEvent*     events;
    GrantToken_t                      token;
    uint32_t                          count;

    client->EventCount = 0;
    client->Order[0] = '\0';
    usched_mtx_lock(device->ModuleLock);
    assert(DisplaySessionOpen(device->Display, &client->Caller, MODULE_HOST_HVS_ID, DISPLAY_COMMON_VERSION,
                              client->Flags, &client->Session, &token) == OS_EOK);
    events = ModuleHostEvents(&count);
    client->ResourceId = (uuid_t)events[ModuleHostFindLast(HostHandleCreate)].Value;
    assert(ModuleHostClientImport(&token, (uuid_t)client->Caller.Principal) == OS_EOK);
    for (uint32_t i = 0; i < sizeof(g_modes) / sizeof(g_modes[0]); i++) {
        const struct BcmDisplayTiming* timing = &list->Modes[g_modes[i]].Timing;
        struct DisplayImageDescription description = {
            .Format = DisplayFormatXrgb8888,
            .Layout = DisplayLayoutLinear,
            .Width = timing->HActive,
            .Height = timing->VActive,
            .Stride = timing->HActive * 4U
        };
        struct DisplayImageStorage storage;

        assert(DisplayImageCreate(device->Display, &client->Caller, &client->Session, i + 1U, &description,
                                  &client->Images[g_modes[i]], &storage) == OS_EOK);
    }
    usched_mtx_unlock(device->ModuleLock);
}

static oserr_t
__Close(struct BcmDisplayDevice* device, struct __Client* client)
{
    oserr_t status;

    usched_mtx_lock(device->ModuleLock);
    status = DisplaySessionClose(device->Display, &client->Caller, &client->Session);
    usched_mtx_unlock(device->ModuleLock);
    return status;
}

// Ends the process of a client, and runs the cleanup job of the session handles.
static void
__Die(struct BcmDisplayDevice* device, struct __Client* client)
{
    ModuleHostClientRelease(client->ResourceId);
    assert(SessionHandleServiceNext(&device->SessionHandles));
}

// Starts the module as main.c does, with the four modes of ModuleHostKeepModes, and
// opens both sessions. The console is on the screen in console mode.
static void
__SetUp(struct BcmDisplayDevice* device, uint32_t consoleMode)
{
    uuid_t job;

    memset(device, 0, sizeof(*device));
    g_console = (struct __Client) {
        .Caller = { .Principal = 50U, .Endpoint = 60U }, .Flags = DISPLAY_OPEN_CONSOLE
    };
    g_control = (struct __Client) {
        .Caller = { .Principal = 51U, .Endpoint = 61U }, .Flags = DISPLAY_OPEN_CONTROL
    };
    ModuleHostReset(device);
    ModuleHostRenderReset(device);
    assert(BcmDisplayPlatformStart(device) == OS_EOK);
    ModuleHostKeepModes(device, BcmDisplaySignalHdmi, true);
    usched_mtx_lock(device->ModuleLock);
    assert(BcmDisplaySessionHandlesStart(device, &job) == OS_EOK);
    assert(BcmDisplayServiceStart(device, 1U) == OS_EOK);
    device->Stage = BcmDisplayDeviceServing;
    usched_mtx_unlock(device->ModuleLock);
    __Open(device, &g_console);
    __Open(device, &g_control);
    assert(__ApplyMode(device, &g_console, consoleMode) == OS_EOK);
    __Take(device, __MS(1000));
    assert(strcmp(g_console.Order, "P") == 0);
}

// Stops the module. Nothing may be left of the images, whatever the test did.
static void
__TearDown(struct BcmDisplayDevice* device)
{
    oserr_t status;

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

// Checks how often the output was started and stopped since the module started.
static void
__ExpectStarts(uint32_t starts, uint32_t stops)
{
    assert(ModuleHostCount(HostHwEnableOutput, false, 0) == starts);
    assert(ModuleHostCount(HostHwDisableOutput, false, 0) == stops);
}

static uint32_t
__ActiveWidth(const struct BcmDisplayDevice* device)
{
    return device->Output.ActiveMode.Timing.HActive;
}

/////////////////////////////////////////////////////////////////////////////

// The client uses the mode of the console. The console comes and goes with a new list
// for the scaler, and the output is never stopped.
static void
__TestReturnInSameMode(bool dies)
{
    struct BcmDisplayDevice device;

    __SetUp(&device, MODULE_HOST_MODE_1080P60);
    assert(__ApplyMode(&device, &g_control, MODULE_HOST_MODE_1080P60) == OS_EOK);
    __Take(&device, __MS(1100));
    assert(strcmp(g_console.Order, "PR") == 0 && strcmp(g_control.Order, "P") == 0);
    if (dies) {
        __Die(&device, &g_control);
    } else {
        assert(__Close(&device, &g_control) == OS_EOK);
    }
    __Take(&device, __MS(1200));
    assert(strcmp(g_console.Order, "PRP") == 0);
    __ExpectStarts(1U, 0U);
    assert(ModuleHostCount(HostHwPresent, false, 0) == 2U);

    // Only the images of the console are left, and the worker can sleep.
    assert(ModuleHostLiveImages() == 2U);
    assert(!BcmDisplayServiceNeedsPoll(&device));
    __TearDown(&device);
}

// The client uses another mode. The return is one stop and one start, inside the end of
// the client's session.
static void
__TestReturnInOtherMode(bool dies)
{
    struct BcmDisplayDevice device;

    __SetUp(&device, MODULE_HOST_MODE_1080P60);
    assert(__ApplyMode(&device, &g_control, MODULE_HOST_MODE_XGA) == OS_EOK);
    assert(__ActiveWidth(&device) == 1024U);
    __Take(&device, __MS(1100));
    assert(strcmp(g_console.Order, "PR") == 0);
    __ExpectStarts(2U, 1U);
    if (dies) {
        __Die(&device, &g_control);
    } else {
        assert(__Close(&device, &g_control) == OS_EOK);
    }
    __ExpectStarts(3U, 2U);
    assert(__ActiveWidth(&device) == 1920U && device.Hw->OutputState == BcmDisplayOutputOn);
    __Take(&device, __MS(1200));
    assert(strcmp(g_console.Order, "PRP") == 0);
    assert(ModuleHostLiveImages() == 2U);
    __TearDown(&device);
}

// The client dies before the scaler took its list. The module refuses a list meanwhile,
// so the worker brings the console back once the list was taken.
static void
__TestClientDiesWithPendingList(void)
{
    struct BcmDisplayDevice device;

    __SetUp(&device, MODULE_HOST_MODE_1080P60);
    assert(__ApplyMode(&device, &g_control, MODULE_HOST_MODE_XGA) == OS_EOK);
    __Die(&device, &g_control);
    assert(__ActiveWidth(&device) == 1024U);
    __Take(&device, __MS(1100));
    assert(__ActiveWidth(&device) == 1920U);
    __ExpectStarts(3U, 2U);
    __Take(&device, __MS(1200));
    assert(strcmp(g_console.Order, "PRP") == 0 && g_control.EventCount == 0U);
    assert(ModuleHostLiveImages() == 2U);
    __TearDown(&device);
}

// The client turns the output off, which stays off while the client is there. The client
// ends before the worker reported that, so the console waits for the report.
static void
__TestOffAndEnd(void)
{
    struct BcmDisplayDevice device;

    __SetUp(&device, MODULE_HOST_MODE_1080P60);
    assert(__ApplyOff(&device, &g_control) == OS_EOK);
    __Step(&device, __MS(1100));
    __Step(&device, __MS(1200));
    assert(device.Hw->OutputState == BcmDisplayOutputOff);
    assert(strcmp(g_console.Order, "PR") == 0);
    assert(__ApplyOff(&device, &g_control) == OS_EOK);
    assert(__Close(&device, &g_control) == OS_EOK);
    assert(device.Hw->OutputState == BcmDisplayOutputOff);
    assert(BcmDisplayServiceNeedsPoll(&device));
    __Step(&device, __MS(1300));
    assert(device.Hw->OutputState == BcmDisplayOutputOn && __ActiveWidth(&device) == 1920U);
    __Take(&device, __MS(1400));
    assert(strcmp(g_console.Order, "PRP") == 0);
    __TearDown(&device);
}

// The start in the client's mode fails, with the console on the screen before it. The
// output stays off for the client, which gets every mode after it.
static void
__TestClientStartFails(void)
{
    struct BcmDisplayDevice device;

    __SetUp(&device, MODULE_HOST_MODE_1080P60);
    ModuleHostFailCall(HostHwEnableOutput, 2U, OS_EDEVFAULT);
    assert(__ApplyMode(&device, &g_control, MODULE_HOST_MODE_XGA) == OS_EDEVFAULT);
    assert(strcmp(g_console.Order, "PR") == 0);
    __Step(&device, __MS(1100));
    __ExpectStarts(2U, 1U);
    assert(device.Hw->OutputState == BcmDisplayOutputOff);
    assert(__ApplyMode(&device, &g_control, MODULE_HOST_MODE_XGA) == OS_EOK);
    __Take(&device, __MS(1200));
    assert(strcmp(g_control.Order, "P") == 0);
    assert(__Close(&device, &g_control) == OS_EOK);
    __Take(&device, __MS(1300));
    assert(strcmp(g_console.Order, "PRP") == 0);
    __TearDown(&device);
}

// The console cannot be started when the client ends. The session of the client ends
// all the same, no worker run tries again, and the end of the next client does.
static void
__TestReturnFails(void)
{
    struct BcmDisplayDevice device;

    __SetUp(&device, MODULE_HOST_MODE_1080P60);
    assert(__ApplyMode(&device, &g_control, MODULE_HOST_MODE_XGA) == OS_EOK);
    __Take(&device, __MS(1100));
    ModuleHostFailCall(HostHwEnableOutput, 3U, OS_EDEVFAULT);
    assert(__Close(&device, &g_control) == OS_EOK);
    assert(device.Hw->OutputState == BcmDisplayOutputOff && ModuleHostLiveImages() == 2U);
    __Step(&device, __MS(1200));
    __Step(&device, __MS(1300));
    __ExpectStarts(3U, 2U);
    assert(strcmp(g_console.Order, "PR") == 0);

    __Open(&device, &g_control);
    assert(__ApplyMode(&device, &g_control, MODULE_HOST_MODE_XGA) == OS_EOK);
    __Take(&device, __MS(1400));
    assert(__Close(&device, &g_control) == OS_EOK);
    __Take(&device, __MS(1500));
    assert(strcmp(g_console.Order, "PRP") == 0);
    __TearDown(&device);
}

// The list of modes is replaced behind the picture of the client. The output goes off
// when the client ends, until the console applies a mode of the new list.
static void
__TestNewListBehindClient(void)
{
    struct BcmDisplayDevice device;

    __SetUp(&device, MODULE_HOST_MODE_1080P60);
    assert(__ApplyMode(&device, &g_control, MODULE_HOST_MODE_1080P60) == OS_EOK);
    __Take(&device, __MS(1100));
    ModuleHostKeepModes(&device, BcmDisplaySignalHdmi, true);
    assert(__Close(&device, &g_control) == OS_EOK);
    assert(device.Hw->OutputState == BcmDisplayOutputOff);
    assert(ModuleHostLogContains("the console state of output 0 is from mode list 7") == 1U);
    assert(__ApplyMode(&device, &g_console, MODULE_HOST_MODE_XGA) == OS_EOK);
    assert(device.Hw->OutputState == BcmDisplayOutputOff);
    __Step(&device, __MS(1200));
    __Take(&device, __MS(1300));
    assert(__ActiveWidth(&device) == 1024U && strcmp(g_console.Order, "PRP") == 0);
    __TearDown(&device);
}

// The console client dies with its picture on the screen, and the next one behind the
// picture of the control client.
static void
__TestConsoleDies(void)
{
    struct BcmDisplayDevice device;

    __SetUp(&device, MODULE_HOST_MODE_1080P60);
    __Die(&device, &g_console);
    assert(device.Hw->OutputState == BcmDisplayOutputOff);
    __Step(&device, __MS(1100));
    assert(ModuleHostLiveImages() == 2U);

    __Open(&device, &g_console);
    assert(__ApplyMode(&device, &g_control, MODULE_HOST_MODE_XGA) == OS_EOK);
    __Take(&device, __MS(1200));
    assert(__ApplyMode(&device, &g_console, MODULE_HOST_MODE_1080P60) == OS_EOK);
    __Die(&device, &g_console);
    assert(__ActiveWidth(&device) == 1024U && ModuleHostLiveImages() == 2U);
    __ExpectStarts(2U, 1U);
    assert(__Close(&device, &g_control) == OS_EOK);
    assert(device.Hw->OutputState == BcmDisplayOutputOff);
    __TearDown(&device);
}

int
main(void)
{
    __TestReturnInSameMode(false);
    __TestReturnInSameMode(true);
    __TestReturnInOtherMode(false);
    __TestReturnInOtherMode(true);
    __TestClientDiesWithPendingList();
    __TestOffAndEnd();
    __TestClientStartFails();
    __TestReturnFails();
    __TestNewListBehindClient();
    __TestConsoleDies();
    printf("console_test: PASSED\n");
    return 0;
}
