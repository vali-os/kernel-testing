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
 * Display renders test
 * - The wait on rendering (docs/display-render-wait-design.md, stage 3):
 *   versions and the feature bit, attach_render_source and the module's
 *   report, present_rendered with a render point that has ended, that has
 *   not, and that does not exist, the held present and its deadline, the
 *   states Closed and Stopped, a source that reports another session
 *   generation, and every end of a held present: release_image, close,
 *   disconnect, a closed session handle, a refusal of the backend and the
 *   end of the service. An attach that runs when the session handle is
 *   closed.
 * - The render source is a fake progress record of the test backend. The
 *   test plays the module's worker: it calls DisplayServiceRenderProgress
 *   with a time of its own.
 */

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "fixture.h"

// The graphics device the tests attach to, and the generation of the
// importing graphics session its fake records report.
#define __GRAPHICS_DEVICE 5U
#define __OTHER_GRAPHICS_DEVICE 6U
#define __SESSION_GENERATION 77U

// The time of the first worker check in the tests, in nanoseconds.
#define __START_TIME 1000000U

/**
 * One control session whose output 0 shows Shown, and Image, which has a
 * ready render source.
 * NextRequest: The request ID of the next present of the session.
 */
struct __Setup {
    struct DisplayTestPeer       Peer;
    struct ctt_displaysessionref Session;
    struct ctt_displayobjectref  Shown;
    struct ctt_displayobjectref  Image;
    struct DisplayTestSource*    Source;
    uint64_t                     NextRequest;
};

/** The test storage of the newest image: the backend makes them in order. */
static struct DisplayTestStorage*
__NewestStorage(
    _In_ struct DisplayTestFixture* fixture)
{
    assert(fixture->Backend.StorageCount != 0);
    return &fixture->Backend.Storages[fixture->Backend.StorageCount - 1];
}

/**
 * @brief Shares an image, attaches it to __GRAPHICS_DEVICE and reports a new
 * fake source for it, as the module would. Checks the event.
 */
static struct DisplayTestSource*
__AttachImage(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct __Setup*                     setup,
    _In_ const struct ctt_displayobjectref*  image)
{
    struct DisplayTestSource* source;
    struct sys_grant_token    token;
    uint32_t                  readyCount = setup->Peer.Events.ReadyCount;

    assert(DisplayTestShareImage(fixture, &setup->Peer, &setup->Session, image, &token) == OS_EOK);
    assert(DisplayTestAttachRenderSource(fixture, &setup->Peer, &setup->Session, image, __GRAPHICS_DEVICE) ==
           OS_EOK);
    source = DisplayTestNewSource(&fixture->Backend, __SESSION_GENERATION);
    assert(DisplayServiceRenderSourceDone(fixture->Service, &fixture->Backend.LastAttach.Image, source,
        __SESSION_GENERATION, OS_EOK) == OS_EOK);
    DisplayTestPumpEvents(&setup->Peer);
    assert(setup->Peer.Events.ReadyCount == readyCount + 1);
    assert(DisplayTestSameImage(&setup->Peer.Events.Ready[readyCount].Image, image));
    assert(setup->Peer.Events.Ready[readyCount].Status == OS_EOK);
    return source;
}

static void
__StartSetup(
    _Out_ struct DisplayTestFixture* fixture,
    _Out_ struct __Setup*            setup,
    _In_  const char*                suite)
{
    struct ctt_displaystate state;

    DisplayTestStart(fixture, suite);
    memset(setup, 0, sizeof(*setup));
    DisplayTestConnect(fixture, &setup->Peer);
    assert(DisplayTestOpen(fixture, &setup->Peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &setup->Session) ==
           OS_EOK);
    setup->Shown = DisplayTestMakeImage(fixture, &setup->Peer, &setup->Session, 1);
    state = DisplayTestShowState(0, &setup->Shown);
    assert(DisplayTestApplyState(fixture, &setup->Peer, &setup->Session, 0, &state) == OS_EOK);
    (void)DisplayTestTakeNewest(fixture, 0, 1);
    setup->Image = DisplayTestMakeImage(fixture, &setup->Peer, &setup->Session, 2);
    setup->Source = __AttachImage(fixture, setup, &setup->Image);
    DisplayTestPumpEvents(&setup->Peer);
    setup->Peer.Events = (struct DisplayTestEvents) { 0 };
    setup->NextRequest = 1;
}

/** Presents with present_rendered and the next request ID of the setup. */
static oserr_t
__PresentRendered(
    _In_ struct DisplayTestFixture*         fixture,
    _In_ struct __Setup*                    setup,
    _In_ uint32_t                           output,
    _In_ const struct ctt_displayobjectref* image,
    _In_ uint64_t                           renderPoint)
{
    oserr_t status;

    status = DisplayTestPresentRendered(fixture, &setup->Peer, &setup->Session, output, image,
        setup->NextRequest, renderPoint);
    if (status == OS_EOK) {
        setup->NextRequest++;
    }
    return status;
}

/** Tells whether the service holds a present, and returns what it reports. */
static bool
__Waiting(
    _In_  struct DisplayTestFixture* fixture,
    _Out_ struct DisplayRenderWait*  waitOut)
{
    memset(waitOut, 0, sizeof(*waitOut));
    return DisplayServiceRenderWaiting(fixture->Service, waitOut);
}

/**
 * A service without render source calls has no feature bit, and the calls of
 * version 2 answer ENOTSUPPORTED. Everything else works as before. In a
 * service with them, a session of version 1 gets ENOTSUPPORTED as well.
 */
static void
__TestVersions(void)
{
    struct DisplayTestFixture    fixture;
    struct DisplayTestPeer       peer;
    struct DisplayTestPeer       reader;
    struct ctt_displaydeviceinfo info;
    struct ctt_displaysessionref session;
    struct ctt_displaysessionref again;
    struct ctt_displaysessionref readOnly;
    struct ctt_displayobjectref  image;
    struct ctt_displayobjectref  next;
    struct ctt_displaystate      state;
    struct sys_grant_token       token;

    DisplayTestStartWithoutRender(&fixture, "renders-plain");
    DisplayTestConnect(&fixture, &peer);
    assert(DisplayTestGetDevice(&fixture, &peer, 0, &info) == OS_EOK);
    assert(info.CommonVersion == DISPLAY_COMMON_VERSION && info.Features == 0);
    assert(DisplayTestOpen(&fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EOK);
    image = DisplayTestMakeImage(&fixture, &peer, &session, 1);
    next = DisplayTestMakeImage(&fixture, &peer, &session, 2);
    state = DisplayTestShowState(0, &image);
    assert(DisplayTestApplyState(&fixture, &peer, &session, 0, &state) == OS_EOK);
    (void)DisplayTestTakeNewest(&fixture, 0, 1);
    assert(DisplayTestShareImage(&fixture, &peer, &session, &next, &token) == OS_EOK);
    assert(DisplayTestAttachRenderSource(&fixture, &peer, &session, &next, __GRAPHICS_DEVICE) == OS_ENOTSUPPORTED);
    assert(DisplayTestPresentRendered(&fixture, &peer, &session, 0, &next, 1, 0) == OS_ENOTSUPPORTED);
    assert(DisplayTestPresentRendered(&fixture, &peer, &session, 0, &next, 1, 5) == OS_ENOTSUPPORTED);
    assert(fixture.Backend.AttachCalls == 0 && fixture.Backend.PresentCalls == 0);
    assert(DisplayTestPresent(&fixture, &peer, &session, 0, &next, 1) == OS_EOK);
    assert(DisplayServiceRenderProgress(fixture.Service, __START_TIME) == OS_EOK);
    DisplayTestDisconnect(&fixture, &peer);
    DisplayTestStop(&fixture);

    // Version 1 still opens, and its session cannot wait on rendering. A
    // repeated open with another version is refused, as other flags are.
    DisplayTestStart(&fixture, "renders-version");
    DisplayTestConnect(&fixture, &peer);
    DisplayTestConnect(&fixture, &reader);
    assert(DisplayTestOpen(&fixture, &peer, DISPLAY_FIRST_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EOK);
    assert(DisplayTestOpen(&fixture, &peer, DISPLAY_FIRST_VERSION, DISPLAY_OPEN_CONTROL, &again) == OS_EOK);
    assert(again.Slot == session.Slot && again.Generation == session.Generation);
    assert(DisplayTestOpen(&fixture, &peer, DISPLAY_RENDER_WAIT_VERSION, DISPLAY_OPEN_CONTROL, &again) ==
           OS_EPROTOCOL);
    image = DisplayTestMakeImage(&fixture, &peer, &session, 1);
    state = DisplayTestShowState(0, &image);
    assert(DisplayTestApplyState(&fixture, &peer, &session, 0, &state) == OS_EOK);
    (void)DisplayTestTakeNewest(&fixture, 0, 1);
    assert(DisplayTestShareImage(&fixture, &peer, &session, &image, &token) == OS_EOK);
    assert(DisplayTestAttachRenderSource(&fixture, &peer, &session, &image, __GRAPHICS_DEVICE) == OS_ENOTSUPPORTED);
    assert(DisplayTestPresentRendered(&fixture, &peer, &session, 0, &image, 1, 0) == OS_ENOTSUPPORTED);
    assert(fixture.Backend.AttachCalls == 0);

    // A read-only session of version 2 may not attach.
    assert(DisplayTestOpen(&fixture, &reader, DISPLAY_COMMON_VERSION, 0, &readOnly) == OS_EOK);
    assert(DisplayTestAttachRenderSource(&fixture, &reader, &readOnly, &image, __GRAPHICS_DEVICE) ==
           OS_EPERMISSIONS);
    assert(DisplayTestPresentRendered(&fixture, &reader, &readOnly, 0, &image, 1, 0) == OS_EPERMISSIONS);
    DisplayTestDisconnect(&fixture, &peer);
    DisplayTestDisconnect(&fixture, &reader);
    DisplayTestStop(&fixture);
}

/**
 * The checks of attach_render_source, the request the module gets, repeats,
 * a failed Attach, a failed report and the reports that come too late.
 */
static void
__TestAttach(void)
{
    struct DisplayTestFixture    fixture;
    struct DisplayTestPeer       peer;
    struct ctt_displaysessionref session;
    struct ctt_displayobjectref  shown;
    struct ctt_displayobjectref  image;
    struct ctt_displayobjectref  stale;
    struct ctt_displaystate      state;
    struct DisplayImageKey       key;
    struct DisplayTestSource*    source;
    struct sys_grant_token       token;
    uint32_t                     errors;

    DisplayTestStart(&fixture, "renders-attach");
    DisplayTestConnect(&fixture, &peer);
    assert(DisplayTestOpen(&fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EOK);
    shown = DisplayTestMakeImage(&fixture, &peer, &session, 1);
    state = DisplayTestShowState(0, &shown);
    assert(DisplayTestApplyState(&fixture, &peer, &session, 0, &state) == OS_EOK);
    (void)DisplayTestTakeNewest(&fixture, 0, 1);
    DisplayTestPumpEvents(&peer);
    peer.Events = (struct DisplayTestEvents) { 0 };
    image = DisplayTestMakeImage(&fixture, &peer, &session, 2);

    // An image the graphics service cannot have imported, a device of zero
    // and an image that is not one of the session are refused.
    assert(DisplayTestAttachRenderSource(&fixture, &peer, &session, &image, __GRAPHICS_DEVICE) == OS_EINVALPARAMS);
    assert(DisplayTestShareImage(&fixture, &peer, &session, &image, &token) == OS_EOK);
    assert(DisplayTestAttachRenderSource(&fixture, &peer, &session, &image, 0) == OS_EINVALPARAMS);
    stale = image;
    stale.Generation++;
    assert(DisplayTestAttachRenderSource(&fixture, &peer, &session, &stale, __GRAPHICS_DEVICE) == OS_ENOENT);
    assert(fixture.Backend.AttachCalls == 0);

    // A failed Attach is logged and leaves nothing behind.
    errors = g_displayTestErrors;
    fixture.Backend.FailAttach = OS_EOOM;
    assert(DisplayTestAttachRenderSource(&fixture, &peer, &session, &image, __GRAPHICS_DEVICE) == OS_EOOM);
    assert(g_displayTestErrors == errors + 1 && fixture.Backend.AttachCalls == 0);
    assert(DisplayTestPresentRendered(&fixture, &peer, &session, 0, &image, 1, 5) == OS_ENOTSUPPORTED);

    // The module gets the image, the device and the shared token.
    assert(DisplayTestAttachRenderSource(&fixture, &peer, &session, &image, __GRAPHICS_DEVICE) == OS_EOK);
    assert(fixture.Backend.AttachCalls == 1);
    key = fixture.Backend.LastAttach.Image;
    assert(key.SessionSlot == session.Slot && key.ImageSlot == image.Slot && key.Generation == image.Generation);
    assert(fixture.Backend.LastAttach.GraphicsDeviceId == __GRAPHICS_DEVICE);
    assert(fixture.Backend.LastAttach.SharedToken.ExportGlobalHandleID == token.export_id);

    // While the attach runs: a repeat for the same device starts nothing,
    // another device is refused, and present_rendered answers EBUSY.
    assert(DisplayTestAttachRenderSource(&fixture, &peer, &session, &image, __GRAPHICS_DEVICE) == OS_EOK);
    assert(DisplayTestAttachRenderSource(&fixture, &peer, &session, &image, __OTHER_GRAPHICS_DEVICE) ==
           OS_EPROTOCOL);
    assert(fixture.Backend.AttachCalls == 1);
    assert(DisplayTestPresentRendered(&fixture, &peer, &session, 0, &image, 1, 5) == OS_EBUSY);

    // A failed attach: the event carries the status, the image has no
    // source, and a new attach starts again, also for another device.
    assert(DisplayServiceRenderSourceDone(fixture.Service, &key, NULL, 0, OS_ETIMEOUT) == OS_EOK);
    DisplayTestPumpEvents(&peer);
    assert(peer.Events.ReadyCount == 1 && peer.Events.Ready[0].Status == OS_ETIMEOUT);
    assert(DisplayTestSameImage(&peer.Events.Ready[0].Image, &image));
    assert(DisplayTestPresentRendered(&fixture, &peer, &session, 0, &image, 1, 5) == OS_ENOTSUPPORTED);
    assert(DisplayTestAttachRenderSource(&fixture, &peer, &session, &image, __OTHER_GRAPHICS_DEVICE) == OS_EOK);
    assert(fixture.Backend.AttachCalls == 2);

    // A report of success without a source is a fault of the module.
    errors = g_displayTestErrors;
    assert(DisplayServiceRenderSourceDone(fixture.Service, &key, NULL, __SESSION_GENERATION, OS_EOK) == OS_EOK);
    DisplayTestPumpEvents(&peer);
    assert(peer.Events.ReadyCount == 2 && peer.Events.Ready[1].Status == OS_EUNKNOWN);
    assert(g_displayTestErrors == errors + 1);

    // A good report: the event says EOK, and a repeat now starts nothing.
    assert(DisplayTestAttachRenderSource(&fixture, &peer, &session, &image, __GRAPHICS_DEVICE) == OS_EOK);
    source = DisplayTestNewSource(&fixture.Backend, __SESSION_GENERATION);
    assert(DisplayServiceRenderSourceDone(fixture.Service, &key, source, __SESSION_GENERATION, OS_EOK) == OS_EOK);
    DisplayTestPumpEvents(&peer);
    assert(peer.Events.ReadyCount == 3 && peer.Events.Ready[2].Status == OS_EOK);
    assert(strcmp(peer.Events.Order, "SSS") == 0);
    assert(DisplayTestAttachRenderSource(&fixture, &peer, &session, &image, __GRAPHICS_DEVICE) == OS_EOK);
    assert(DisplayTestAttachRenderSource(&fixture, &peer, &session, &image, __OTHER_GRAPHICS_DEVICE) ==
           OS_EPROTOCOL);
    assert(fixture.Backend.AttachCalls == 3);

    // A second report for the image, and a report for an image that is
    // gone, are refused, and the source that came with them is destroyed.
    source = DisplayTestNewSource(&fixture.Backend, __SESSION_GENERATION);
    assert(DisplayServiceRenderSourceDone(fixture.Service, &key, source, __SESSION_GENERATION, OS_EOK) ==
           OS_ENOENT);
    assert(source->State == DisplayTestSourceDestroyed);
    key.Generation++;
    source = DisplayTestNewSource(&fixture.Backend, __SESSION_GENERATION);
    assert(DisplayServiceRenderSourceDone(fixture.Service, &key, source, __SESSION_GENERATION, OS_EOK) ==
           OS_ENOENT);
    assert(source->State == DisplayTestSourceDestroyed);
    DisplayTestPumpEvents(&peer);
    assert(peer.Events.ReadyCount == 3);

    // An image released while its attach runs gets no event, and the late
    // source is destroyed. The ready source ends with the storage.
    assert(DisplayTestReleaseImage(&fixture, &peer, &session, &image) == OS_EOK);
    assert(fixture.Backend.Sources[fixture.Backend.SourceCount - 3].State == DisplayTestSourceDestroyed);
    image = DisplayTestMakeImage(&fixture, &peer, &session, 3);
    assert(DisplayTestShareImage(&fixture, &peer, &session, &image, &token) == OS_EOK);
    assert(DisplayTestAttachRenderSource(&fixture, &peer, &session, &image, __GRAPHICS_DEVICE) == OS_EOK);
    key = fixture.Backend.LastAttach.Image;
    assert(DisplayTestReleaseImage(&fixture, &peer, &session, &image) == OS_EOK);
    source = DisplayTestNewSource(&fixture.Backend, __SESSION_GENERATION);
    assert(DisplayServiceRenderSourceDone(fixture.Service, &key, source, __SESSION_GENERATION, OS_EOK) ==
           OS_ENOENT);
    assert(source->State == DisplayTestSourceDestroyed);
    DisplayTestPumpEvents(&peer);
    assert(peer.Events.ReadyCount == 3);

    // The slot now holds a new image whose attach runs. The late report of
    // the old image must not reach it.
    image = DisplayTestMakeImage(&fixture, &peer, &session, 4);
    assert(DisplayTestShareImage(&fixture, &peer, &session, &image, &token) == OS_EOK);
    assert(DisplayTestAttachRenderSource(&fixture, &peer, &session, &image, __GRAPHICS_DEVICE) == OS_EOK);
    assert(fixture.Backend.LastAttach.Image.ImageSlot == key.ImageSlot);
    assert(fixture.Backend.LastAttach.Image.Generation != key.Generation);
    source = DisplayTestNewSource(&fixture.Backend, __SESSION_GENERATION);
    assert(DisplayServiceRenderSourceDone(fixture.Service, &key, source, __SESSION_GENERATION, OS_EOK) ==
           OS_ENOENT);
    assert(source->State == DisplayTestSourceDestroyed);
    assert(DisplayTestPresentRendered(&fixture, &peer, &session, 0, &image, 1, 5) == OS_EBUSY);
    key = fixture.Backend.LastAttach.Image;
    assert(DisplayServiceRenderSourceDone(fixture.Service, &key, NULL, 0, OS_ETIMEOUT) == OS_EOK);

    // An image that is released while scanout still shows it keeps its
    // storage, but a report for it is refused all the same.
    assert(DisplayTestPresentRendered(&fixture, &peer, &session, 0, &image, 1, 0) == OS_EOK);
    (void)DisplayTestTakeNewest(&fixture, 0, 2);
    assert(DisplayTestAttachRenderSource(&fixture, &peer, &session, &image, __GRAPHICS_DEVICE) == OS_EOK);
    key = fixture.Backend.LastAttach.Image;
    assert(DisplayTestReleaseImage(&fixture, &peer, &session, &image) == OS_EOK);
    assert(__NewestStorage(&fixture)->State == DisplayTestStorageLive);
    source = DisplayTestNewSource(&fixture.Backend, __SESSION_GENERATION);
    assert(DisplayServiceRenderSourceDone(fixture.Service, &key, source, __SESSION_GENERATION, OS_EOK) ==
           OS_ENOENT);
    assert(source->State == DisplayTestSourceDestroyed);
    DisplayTestPumpEvents(&peer);
    assert(peer.Events.ReadyCount == 4 && peer.Events.Ready[3].Status == OS_ETIMEOUT);

    DisplayTestDisconnect(&fixture, &peer);
    DisplayTestStop(&fixture);
}

/**
 * A render point that has ended is shown in the request, as present does.
 * Render point zero needs no render source. Repeats compare the render
 * point too.
 */
static void
__TestShownAtOnce(void)
{
    struct DisplayTestFixture     fixture;
    struct __Setup                setup;
    struct DisplayRenderWait      wait;
    const struct DisplayTestList* newest;
    uint32_t                      presentCalls;

    __StartSetup(&fixture, &setup, "renders-now");
    DisplayTestSourceSet(setup.Source, 10, 10);
    presentCalls = fixture.Backend.PresentCalls;
    assert(__PresentRendered(&fixture, &setup, 0, &setup.Image, 10) == OS_EOK);
    assert(fixture.Backend.PresentCalls == presentCalls + 1 && !__Waiting(&fixture, &wait));
    newest = DisplayTestBackendNewest(&fixture.Backend, 0);
    assert(newest->Sequence == 2 && newest->Storage == &fixture.Backend.Storages[1]);

    // A repeat shows nothing more. A repeat with another render point is
    // another request.
    assert(DisplayTestPresentRendered(&fixture, &setup.Peer, &setup.Session, 0, &setup.Image, 1, 10) == OS_EOK);
    assert(DisplayTestPresentRendered(&fixture, &setup.Peer, &setup.Session, 0, &setup.Image, 1, 9) ==
           OS_EPROTOCOL);
    assert(DisplayTestPresent(&fixture, &setup.Peer, &setup.Session, 0, &setup.Image, 1) == OS_EPROTOCOL);
    assert(DisplayTestPresentRendered(&fixture, &setup.Peer, &setup.Session, 0, &setup.Image, 0, 10) ==
           OS_EINVALPARAMS);
    assert(fixture.Backend.PresentCalls == presentCalls + 1);

    // presented comes when the hardware took the list, then released for
    // the image before.
    assert(DisplayTestTakeNewest(&fixture, 0, 2000) == 2);
    DisplayTestPumpEvents(&setup.Peer);
    assert(strcmp(setup.Peer.Events.Order, "PR") == 0);
    assert(DisplayTestSameImage(&setup.Peer.Events.Presented[0].Image, &setup.Image));
    assert(DisplayTestSameImage(&setup.Peer.Events.Released[0], &setup.Shown));

    // Shown has no render source. Render point zero shows it all the same,
    // any other point is refused.
    assert(__PresentRendered(&fixture, &setup, 0, &setup.Shown, 3) == OS_ENOTSUPPORTED);
    assert(__PresentRendered(&fixture, &setup, 0, &setup.Shown, 0) == OS_EOK);
    assert(fixture.Backend.PresentCalls == presentCalls + 2);
    assert(DisplayTestTakeNewest(&fixture, 0, 3000) == 3);

    // A present shown in the request holds nothing, so the module is not
    // told of a hold.
    assert(fixture.Backend.HeldCalls == 0);

    // An image with a render source can still be shown by present, which
    // never waits.
    DisplayTestSourceSet(setup.Source, 12, 10);
    assert(DisplayTestPresent(&fixture, &setup.Peer, &setup.Session, 0, &setup.Image, setup.NextRequest++) ==
           OS_EOK);
    assert(fixture.Backend.PresentCalls == presentCalls + 3 && !__Waiting(&fixture, &wait));
    assert(DisplayTestTakeNewest(&fixture, 0, 4000) == 4);

    assert(DisplayTestClose(&fixture, &setup.Peer, &setup.Session) == OS_EOK);
    DisplayTestDisconnect(&fixture, &setup.Peer);
    DisplayTestStop(&fixture);
}

/**
 * A render point that has not ended: the present is held and answered, every
 * other list of the output waits, and the worker gives it once the record
 * moved. The sequence numbers keep no gap.
 */
static void
__TestHeld(void)
{
    struct DisplayTestFixture     fixture;
    struct __Setup                setup;
    struct DisplayRenderWait      wait;
    struct ctt_displaystate       state;
    const struct DisplayTestList* newest;
    uint32_t                      presentCalls;
    uint32_t                      applyCalls;

    __StartSetup(&fixture, &setup, "renders-held");
    DisplayTestSourceSet(setup.Source, 20, 18);
    presentCalls = fixture.Backend.PresentCalls;
    applyCalls = fixture.Backend.ApplyCalls;

    // A point above the newest accepted job does not exist.
    assert(__PresentRendered(&fixture, &setup, 0, &setup.Image, 21) == OS_EINVALPARAMS);
    assert(fixture.Backend.PresentCalls == presentCalls && !__Waiting(&fixture, &wait));
    assert(fixture.Backend.HeldCalls == 0);

    // The module hears of the hold once, so its worker makes the first check.
    assert(__PresentRendered(&fixture, &setup, 0, &setup.Image, 20) == OS_EOK);
    assert(fixture.Backend.PresentCalls == presentCalls);
    assert(fixture.Backend.HeldCalls == 1);
    assert(DisplayTestBackendNewest(&fixture.Backend, 0)->Sequence == 1);
    assert(__Waiting(&fixture, &wait));
    assert(wait.Deadline == 0 && wait.Source == setup.Source && wait.Changes == setup.Source->Progress.Changes);

    // Meanwhile every other list of the output waits, a check still passes,
    // and the repeat of the held present is answered.
    state = DisplayTestShowState(0, &setup.Shown);
    assert(DisplayTestApplyState(&fixture, &setup.Peer, &setup.Session, 0, &state) == OS_EBUSY);
    state = DisplayTestOffState();
    assert(DisplayTestApplyState(&fixture, &setup.Peer, &setup.Session, 0, &state) == OS_EBUSY);
    assert(DisplayTestCheckState(&fixture, &setup.Peer, &setup.Session, 0, &state) == OS_EOK);
    assert(DisplayTestPresent(&fixture, &setup.Peer, &setup.Session, 0, &setup.Shown, setup.NextRequest) ==
           OS_EBUSY);
    assert(__PresentRendered(&fixture, &setup, 0, &setup.Image, 18) == OS_EBUSY);
    assert(DisplayTestPresentRendered(&fixture, &setup.Peer, &setup.Session, 0, &setup.Image,
        setup.NextRequest - 1, 20) == OS_EOK);
    assert(fixture.Backend.PresentCalls == presentCalls && fixture.Backend.ApplyCalls == applyCalls);
    assert(fixture.Backend.HeldCalls == 1);

    // A held present has no sequence, so no report of the backend can take
    // it.
    assert(DisplayServiceListTaken(fixture.Service, 0, 0, 0) == OS_ENOENT);
    assert(DisplayServiceListTaken(fixture.Service, 0, 2, 0) == OS_ENOENT);

    // The first check starts the deadline. The record moves, but not far
    // enough. Then it reaches the point.
    assert(DisplayServiceRenderProgress(fixture.Service, __START_TIME) == OS_EOK);
    assert(fixture.Backend.PresentCalls == presentCalls);
    assert(__Waiting(&fixture, &wait) && wait.Deadline == __START_TIME + DISPLAY_RENDER_DEADLINE_NS);
    DisplayTestSourceSet(setup.Source, 20, 19);
    assert(DisplayServiceRenderProgress(fixture.Service, __START_TIME + 16000000U) == OS_EOK);
    assert(fixture.Backend.PresentCalls == presentCalls);
    assert(__Waiting(&fixture, &wait) && wait.Changes == setup.Source->Progress.Changes);
    DisplayTestSourceSet(setup.Source, 20, 20);
    assert(DisplayServiceRenderProgress(fixture.Service, __START_TIME + 32000000U) == OS_EOK);
    assert(fixture.Backend.PresentCalls == presentCalls + 1 && !__Waiting(&fixture, &wait));
    newest = DisplayTestBackendNewest(&fixture.Backend, 0);
    assert(newest->Sequence == 2 && newest->Storage == &fixture.Backend.Storages[1]);
    assert(g_displayTestWarnings == 0);

    // Nothing is presented before the hardware took it. Then presented, then
    // released for the image before.
    DisplayTestPumpEvents(&setup.Peer);
    assert(setup.Peer.Events.OrderLength == 0);
    assert(DisplayTestTakeNewest(&fixture, 0, 5000) == 2);
    DisplayTestPumpEvents(&setup.Peer);
    assert(strcmp(setup.Peer.Events.Order, "PR") == 0);
    assert(setup.Peer.Events.Presented[0].Sequence == 2);
    assert(DisplayTestSameImage(&setup.Peer.Events.Presented[0].Image, &setup.Image));

    // The next list of the output gets the next sequence.
    state = DisplayTestShowState(0, &setup.Shown);
    assert(DisplayTestApplyState(&fixture, &setup.Peer, &setup.Session, 0, &state) == OS_EOK);
    assert(DisplayTestBackendNewest(&fixture.Backend, 0)->Sequence == 3);
    assert(DisplayTestTakeNewest(&fixture, 0, 6000) == 3);

    assert(DisplayTestClose(&fixture, &setup.Peer, &setup.Session) == OS_EOK);
    DisplayTestDisconnect(&fixture, &setup.Peer);
    DisplayTestStop(&fixture);
}

/**
 * The deadline: a held present whose jobs do not end is shown 2 seconds
 * after the first check, with one warning for each image.
 */
static void
__TestDeadline(void)
{
    struct DisplayTestFixture fixture;
    struct __Setup            setup;
    struct DisplayRenderWait  wait;
    struct ctt_displayobjectref third;
    struct DisplayTestSource* thirdSource;
    uint32_t                  presentCalls;

    __StartSetup(&fixture, &setup, "renders-deadline");
    DisplayTestSourceSet(setup.Source, 30, 29);
    presentCalls = fixture.Backend.PresentCalls;
    assert(__PresentRendered(&fixture, &setup, 0, &setup.Image, 30) == OS_EOK);
    assert(DisplayServiceRenderProgress(fixture.Service, __START_TIME) == OS_EOK);
    assert(DisplayServiceRenderProgress(fixture.Service, __START_TIME + DISPLAY_RENDER_DEADLINE_NS - 1) == OS_EOK);
    assert(fixture.Backend.PresentCalls == presentCalls && g_displayTestWarnings == 0);
    assert(DisplayServiceRenderProgress(fixture.Service, __START_TIME + DISPLAY_RENDER_DEADLINE_NS) == OS_EOK);
    assert(fixture.Backend.PresentCalls == presentCalls + 1 && !__Waiting(&fixture, &wait));
    assert(g_displayTestWarnings == 1 && g_displayTestErrors == 0);
    assert(DisplayTestTakeNewest(&fixture, 0, 7000) == 2);
    DisplayTestPumpEvents(&setup.Peer);
    assert(strcmp(setup.Peer.Events.Order, "PR") == 0);

    // A second present of the same image that runs out logs nothing more.
    assert(__PresentRendered(&fixture, &setup, 0, &setup.Shown, 0) == OS_EOK);
    assert(DisplayTestTakeNewest(&fixture, 0, 8000) == 3);
    DisplayTestSourceSet(setup.Source, 31, 29);
    assert(__PresentRendered(&fixture, &setup, 0, &setup.Image, 31) == OS_EOK);
    assert(DisplayServiceRenderProgress(fixture.Service, 2 * DISPLAY_RENDER_DEADLINE_NS) == OS_EOK);
    assert(DisplayServiceRenderProgress(fixture.Service, 4 * DISPLAY_RENDER_DEADLINE_NS) == OS_EOK);
    assert(fixture.Backend.PresentCalls == presentCalls + 3 && g_displayTestWarnings == 1);
    assert(DisplayTestTakeNewest(&fixture, 0, 9000) == 4);

    // Another image gets a warning of its own.
    third = DisplayTestMakeImage(&fixture, &setup.Peer, &setup.Session, 3);
    thirdSource = __AttachImage(&fixture, &setup, &third);
    DisplayTestSourceSet(thirdSource, 40, 39);
    assert(__PresentRendered(&fixture, &setup, 0, &third, 40) == OS_EOK);
    assert(DisplayServiceRenderProgress(fixture.Service, 10 * DISPLAY_RENDER_DEADLINE_NS) == OS_EOK);
    assert(DisplayServiceRenderProgress(fixture.Service, 11 * DISPLAY_RENDER_DEADLINE_NS) == OS_EOK);
    assert(fixture.Backend.PresentCalls == presentCalls + 4 && g_displayTestWarnings == 2);
    assert(DisplayTestTakeNewest(&fixture, 0, 10000) == 5);

    assert(DisplayTestClose(&fixture, &setup.Peer, &setup.Session) == OS_EOK);
    DisplayTestDisconnect(&fixture, &setup.Peer);
    DisplayTestStop(&fixture);
}

/**
 * A graphics session whose jobs may never end: the state Stopped shows the
 * image in the request, or at the next check while it is held, without the
 * deadline. A closed session whose record stays below the point counts the
 * same.
 */
static void
__TestStoppedAndClosed(void)
{
    struct DisplayTestFixture fixture;
    struct __Setup            setup;
    struct DisplayRenderWait  wait;
    uint32_t                  presentCalls;

    __StartSetup(&fixture, &setup, "renders-stopped");
    presentCalls = fixture.Backend.PresentCalls;

    // Held, then the service stops: given at the next check.
    DisplayTestSourceSet(setup.Source, 50, 48);
    assert(__PresentRendered(&fixture, &setup, 0, &setup.Image, 50) == OS_EOK);
    assert(DisplayServiceRenderProgress(fixture.Service, __START_TIME) == OS_EOK);
    assert(fixture.Backend.PresentCalls == presentCalls);
    setup.Source->Progress.State = DisplayRenderSessionStopped;
    setup.Source->Progress.Changes++;
    assert(DisplayServiceRenderProgress(fixture.Service, __START_TIME + 1) == OS_EOK);
    assert(fixture.Backend.PresentCalls == presentCalls + 1 && !__Waiting(&fixture, &wait));
    assert(g_displayTestWarnings == 1);
    assert(DisplayTestTakeNewest(&fixture, 0, 2000) == 2);

    // Stopped at the request: shown in the request.
    assert(__PresentRendered(&fixture, &setup, 0, &setup.Shown, 0) == OS_EOK);
    assert(DisplayTestTakeNewest(&fixture, 0, 3000) == 3);
    assert(__PresentRendered(&fixture, &setup, 0, &setup.Image, 49) == OS_EOK);
    assert(!__Waiting(&fixture, &wait));
    assert(DisplayServiceRenderProgress(fixture.Service, __START_TIME + 2) == OS_EOK);
    assert(fixture.Backend.PresentCalls == presentCalls + 3);
    assert(DisplayTestTakeNewest(&fixture, 0, 4000) == 4);

    // Closed with every job ended: the normal case, no warning.
    assert(__PresentRendered(&fixture, &setup, 0, &setup.Shown, 0) == OS_EOK);
    assert(DisplayTestTakeNewest(&fixture, 0, 5000) == 5);
    setup.Source->Progress.State = DisplayRenderSessionClosed;
    DisplayTestSourceSet(setup.Source, 50, 50);
    assert(__PresentRendered(&fixture, &setup, 0, &setup.Image, 50) == OS_EOK);
    assert(fixture.Backend.PresentCalls == presentCalls + 5);
    assert(DisplayTestTakeNewest(&fixture, 0, 6000) == 6);

    // A closed record below the point will never reach it. An unknown state
    // counts the same.
    assert(__PresentRendered(&fixture, &setup, 0, &setup.Shown, 0) == OS_EOK);
    assert(DisplayTestTakeNewest(&fixture, 0, 7000) == 7);
    DisplayTestSourceSet(setup.Source, 52, 50);
    assert(__PresentRendered(&fixture, &setup, 0, &setup.Image, 52) == OS_EOK);
    assert(fixture.Backend.PresentCalls == presentCalls + 7 && !__Waiting(&fixture, &wait));
    assert(DisplayTestTakeNewest(&fixture, 0, 8000) == 8);
    assert(__PresentRendered(&fixture, &setup, 0, &setup.Shown, 0) == OS_EOK);
    assert(DisplayTestTakeNewest(&fixture, 0, 9000) == 9);
    setup.Source->Progress.State = 9;
    assert(__PresentRendered(&fixture, &setup, 0, &setup.Image, 51) == OS_EOK);
    assert(fixture.Backend.PresentCalls == presentCalls + 9 && !__Waiting(&fixture, &wait));
    assert(g_displayTestWarnings == 1 && g_displayTestErrors == 0);
    assert(DisplayTestTakeNewest(&fixture, 0, 10000) == 10);

    assert(DisplayTestClose(&fixture, &setup.Peer, &setup.Session) == OS_EOK);
    DisplayTestDisconnect(&fixture, &setup.Peer);
    DisplayTestStop(&fixture);
}

/**
 * A source that reports another generation of the importing session no
 * longer tells about the image's jobs. Every held present of the image is
 * given at once, on every output, and the source is destroyed. A new attach
 * may follow.
 */
static void
__TestGenerationChange(void)
{
    struct DisplayTestFixture fixture;
    struct __Setup            setup;
    struct DisplayRenderWait  wait;
    struct ctt_displaystate   state;
    struct DisplayTestSource* source;
    uint32_t                  presentCalls;
    uint32_t                  errors;

    __StartSetup(&fixture, &setup, "renders-generation");
    state = DisplayTestShowState(0, &setup.Shown);
    state.ListNumber = DISPLAY_TEST_LIST_NUMBER(1);
    assert(DisplayTestApplyState(&fixture, &setup.Peer, &setup.Session, 1, &state) == OS_EOK);
    (void)DisplayTestTakeNewest(&fixture, 1, 1);
    presentCalls = fixture.Backend.PresentCalls;

    // Held on both outputs.
    DisplayTestSourceSet(setup.Source, 60, 58);
    assert(__PresentRendered(&fixture, &setup, 0, &setup.Image, 60) == OS_EOK);
    assert(__PresentRendered(&fixture, &setup, 1, &setup.Image, 59) == OS_EOK);
    assert(DisplayServiceRenderProgress(fixture.Service, __START_TIME) == OS_EOK);
    assert(fixture.Backend.PresentCalls == presentCalls);

    errors = g_displayTestErrors;
    setup.Source->Progress.SessionGeneration = __SESSION_GENERATION + 1;
    assert(DisplayServiceRenderProgress(fixture.Service, __START_TIME + 1) == OS_EOK);
    assert(fixture.Backend.PresentCalls == presentCalls + 2 && !__Waiting(&fixture, &wait));
    assert(g_displayTestErrors == errors + 1 && setup.Source->State == DisplayTestSourceDestroyed);
    assert(DisplayTestTakeNewest(&fixture, 0, 2000) == 2);
    assert(DisplayTestTakeNewest(&fixture, 1, 2000) == 2);
    assert(__PresentRendered(&fixture, &setup, 0, &setup.Shown, 0) == OS_EOK);
    assert(DisplayTestTakeNewest(&fixture, 0, 3000) == 3);
    assert(__PresentRendered(&fixture, &setup, 0, &setup.Image, 60) == OS_ENOTSUPPORTED);

    // A new attach makes a new source. A wrong generation seen in the
    // request refuses the present, and the source goes.
    assert(DisplayTestAttachRenderSource(&fixture, &setup.Peer, &setup.Session, &setup.Image, __GRAPHICS_DEVICE) ==
           OS_EOK);
    source = DisplayTestNewSource(&fixture.Backend, __SESSION_GENERATION + 2);
    assert(DisplayServiceRenderSourceDone(fixture.Service, &fixture.Backend.LastAttach.Image, source,
        __SESSION_GENERATION + 2, OS_EOK) == OS_EOK);
    DisplayTestSourceSet(source, 5, 5);
    assert(__PresentRendered(&fixture, &setup, 0, &setup.Image, 5) == OS_EOK);
    assert(DisplayTestTakeNewest(&fixture, 0, 4000) == 4);
    assert(__PresentRendered(&fixture, &setup, 0, &setup.Shown, 0) == OS_EOK);
    assert(DisplayTestTakeNewest(&fixture, 0, 5000) == 5);
    source->Progress.SessionGeneration = 1;
    errors = g_displayTestErrors;
    assert(__PresentRendered(&fixture, &setup, 0, &setup.Image, 5) == OS_ENOTSUPPORTED);
    assert(g_displayTestErrors == errors + 1 && source->State == DisplayTestSourceDestroyed);

    assert(DisplayTestClose(&fixture, &setup.Peer, &setup.Session) == OS_EOK);
    DisplayTestDisconnect(&fixture, &setup.Peer);
    DisplayTestStop(&fixture);
}

/**
 * The backend refuses a held present when it is given: the present is
 * dropped, its sequence is not used, and the client gets released for the
 * image.
 */
static void
__TestRefused(void)
{
    struct DisplayTestFixture fixture;
    struct __Setup            setup;
    struct DisplayRenderWait  wait;
    struct ctt_displaystate   state;
    uint32_t                  errors;

    __StartSetup(&fixture, &setup, "renders-refused");
    DisplayTestSourceSet(setup.Source, 70, 69);
    assert(__PresentRendered(&fixture, &setup, 0, &setup.Image, 70) == OS_EOK);
    DisplayTestSourceSet(setup.Source, 70, 70);
    errors = g_displayTestErrors;
    fixture.Backend.FailPresent = OS_EDEVFAULT;
    assert(DisplayServiceRenderProgress(fixture.Service, __START_TIME) == OS_EDEVFAULT);
    assert(g_displayTestErrors == errors + 1 && !__Waiting(&fixture, &wait));
    DisplayTestPumpEvents(&setup.Peer);
    assert(strcmp(setup.Peer.Events.Order, "R") == 0);
    assert(DisplayTestSameImage(&setup.Peer.Events.Released[0], &setup.Image));

    // The output is free again, and its next list gets the next sequence.
    state = DisplayTestShowState(0, &setup.Image);
    assert(DisplayTestApplyState(&fixture, &setup.Peer, &setup.Session, 0, &state) == OS_EOK);
    assert(DisplayTestBackendNewest(&fixture.Backend, 0)->Sequence == 2);
    assert(DisplayTestTakeNewest(&fixture, 0, 2000) == 2);

    assert(DisplayTestClose(&fixture, &setup.Peer, &setup.Session) == OS_EOK);
    DisplayTestDisconnect(&fixture, &setup.Peer);
    DisplayTestStop(&fixture);
}

/**
 * release_image while a present is held: the held present keeps the storage
 * and the render source. It is shown when ready, without presented, and the
 * storage and the source go once the hardware took a later list.
 */
static void
__TestReleaseWhileHeld(void)
{
    struct DisplayTestFixture  fixture;
    struct __Setup             setup;
    struct DisplayTestStorage* storage;
    uint32_t                   presentCalls;

    __StartSetup(&fixture, &setup, "renders-release");
    storage = &fixture.Backend.Storages[1];
    DisplayTestSourceSet(setup.Source, 80, 79);
    presentCalls = fixture.Backend.PresentCalls;
    assert(__PresentRendered(&fixture, &setup, 0, &setup.Image, 80) == OS_EOK);
    assert(DisplayTestReleaseImage(&fixture, &setup.Peer, &setup.Session, &setup.Image) == OS_EOK);
    assert(storage->State == DisplayTestStorageLive && setup.Source->State == DisplayTestSourceLive);
    assert(storage->Share == DisplayTestNotShared);

    DisplayTestSourceSet(setup.Source, 80, 80);
    assert(DisplayServiceRenderProgress(fixture.Service, __START_TIME) == OS_EOK);
    assert(fixture.Backend.PresentCalls == presentCalls + 1);
    assert(DisplayTestTakeNewest(&fixture, 0, 2000) == 2);
    DisplayTestPumpEvents(&setup.Peer);
    assert(strcmp(setup.Peer.Events.Order, "R") == 0);
    assert(DisplayTestSameImage(&setup.Peer.Events.Released[0], &setup.Shown));
    assert(storage->State == DisplayTestStorageLive && setup.Source->State == DisplayTestSourceLive);

    assert(__PresentRendered(&fixture, &setup, 0, &setup.Shown, 0) == OS_EOK);
    assert(DisplayTestTakeNewest(&fixture, 0, 3000) == 3);
    assert(storage->State == DisplayTestStorageFreed && setup.Source->State == DisplayTestSourceDestroyed);
    assert(setup.Source->DestroyCalls == 1);

    // A released image that is held and then refused by the backend is
    // freed at once.
    setup.Image = DisplayTestMakeImage(&fixture, &setup.Peer, &setup.Session, 3);
    storage = __NewestStorage(&fixture);
    setup.Source = __AttachImage(&fixture, &setup, &setup.Image);
    DisplayTestSourceSet(setup.Source, 81, 80);
    assert(__PresentRendered(&fixture, &setup, 0, &setup.Image, 81) == OS_EOK);
    assert(DisplayTestReleaseImage(&fixture, &setup.Peer, &setup.Session, &setup.Image) == OS_EOK);
    fixture.Backend.FailPresent = OS_EDEVFAULT;
    DisplayTestSourceSet(setup.Source, 81, 81);
    assert(DisplayServiceRenderProgress(fixture.Service, __START_TIME) == OS_EDEVFAULT);
    assert(storage->State == DisplayTestStorageFreed && setup.Source->State == DisplayTestSourceDestroyed);
    DisplayTestPumpEvents(&setup.Peer);
    assert(setup.Peer.Events.ReleasedCount == 1);

    assert(DisplayTestClose(&fixture, &setup.Peer, &setup.Session) == OS_EOK);
    DisplayTestDisconnect(&fixture, &setup.Peer);
    DisplayTestStop(&fixture);
}

/**
 * close, disconnect, a closed session handle and the end of the service
 * while a present is held: the held present is dropped before the list that
 * turns the output off, the image use ends once, and the worker never gives
 * it.
 */
static void
__TestSessionEndsWhileHeld(void)
{
    struct DisplayTestFixture     fixture;
    struct __Setup                setup;
    struct DisplayRenderWait      wait;
    struct DisplayTestStorage*    storage;
    struct DisplayTestSource*     source;
    const struct DisplayTestList* newest;
    uint32_t                      presentCalls;
    int                           ending;

    for (ending = 0; ending < 4; ending++) {
        __StartSetup(&fixture, &setup, "renders-end");
        assert(DisplayTestImportSessionToken(&fixture, &setup.Peer) == OS_EOK);
        storage = &fixture.Backend.Storages[1];
        source = setup.Source;
        DisplayTestSourceSet(source, 90, 89);
        presentCalls = fixture.Backend.PresentCalls;
        assert(__PresentRendered(&fixture, &setup, 0, &setup.Image, 90) == OS_EOK);
        if (ending == 0) {
            assert(DisplayTestClose(&fixture, &setup.Peer, &setup.Session) == OS_EOK);
            DisplayTestDisconnect(&fixture, &setup.Peer);
        } else if (ending == 1) {
            DisplayTestDisconnect(&fixture, &setup.Peer);
        } else if (ending == 2) {
            // The client's process ended: the kernel closed its handle while
            // the connection still looks open.
            assert(DisplayTestCloseSessionHandle(&fixture, &setup.Peer) == OS_EOK);
            DisplayTestPumpEvents(&setup.Peer);
            assert(setup.Peer.Events.OrderLength == 0);
            DisplayTestDisconnect(&fixture, &setup.Peer);
        } else {
            // The service ends while the client is still connected. Its
            // socket is closed afterwards, as the server is gone by then.
            DisplayTestStop(&fixture);
            gracht_client_shutdown(setup.Peer.Client);
            assert(fixture.Backend.PresentCalls == presentCalls);
            assert(storage->State == DisplayTestStorageFreed && source->State == DisplayTestSourceDestroyed);
            continue;
        }
        assert(!__Waiting(&fixture, &wait));
        newest = DisplayTestBackendNewest(&fixture.Backend, 0);
        assert(newest->Storage == NULL && newest->Sequence == 2);
        assert(storage->State == DisplayTestStorageFreed && storage->DestroyCalls == 1);
        assert(source->State == DisplayTestSourceDestroyed);
        DisplayTestSourceSet(source, 90, 90);
        assert(DisplayServiceRenderProgress(fixture.Service, __START_TIME) == OS_EOK);
        assert(fixture.Backend.PresentCalls == presentCalls);
        DisplayTestStop(&fixture);
    }

    // The list that turns the output off is refused: the held present is
    // dropped all the same, and the session stays closing until a retry.
    __StartSetup(&fixture, &setup, "renders-end-fail");
    DisplayTestSourceSet(setup.Source, 91, 90);
    presentCalls = fixture.Backend.PresentCalls;
    assert(__PresentRendered(&fixture, &setup, 0, &setup.Image, 91) == OS_EOK);
    fixture.Backend.FailApply = OS_EDEVFAULT;
    assert(DisplayTestClose(&fixture, &setup.Peer, &setup.Session) == OS_EDEVFAULT);
    assert(!__Waiting(&fixture, &wait));
    DisplayTestSourceSet(setup.Source, 91, 91);
    assert(DisplayServiceRenderProgress(fixture.Service, __START_TIME) == OS_EOK);
    assert(fixture.Backend.PresentCalls == presentCalls);
    assert(DisplayTestClose(&fixture, &setup.Peer, &setup.Session) == OS_EOK);
    DisplayTestDisconnect(&fixture, &setup.Peer);
    DisplayTestStop(&fixture);
}

/**
 * A session whose handle is closed while the attach of an image runs: the
 * session ends, and the late report of the module is refused, its source
 * destroyed, and no event goes out.
 */
static void
__TestHandleClosedWhileAttaching(void)
{
    struct DisplayTestFixture   fixture;
    struct __Setup              setup;
    struct ctt_displayobjectref third;
    struct sys_grant_token      token;
    struct DisplayImageKey      key;
    struct DisplayTestSource*   source;

    __StartSetup(&fixture, &setup, "renders-handle-attach");
    assert(DisplayTestImportSessionToken(&fixture, &setup.Peer) == OS_EOK);
    third = DisplayTestMakeImage(&fixture, &setup.Peer, &setup.Session, 3);
    assert(DisplayTestShareImage(&fixture, &setup.Peer, &setup.Session, &third, &token) == OS_EOK);
    assert(DisplayTestAttachRenderSource(&fixture, &setup.Peer, &setup.Session, &third, __GRAPHICS_DEVICE) ==
           OS_EOK);
    key = fixture.Backend.LastAttach.Image;

    assert(DisplayTestCloseSessionHandle(&fixture, &setup.Peer) == OS_EOK);
    assert(setup.Source->State == DisplayTestSourceDestroyed);
    source = DisplayTestNewSource(&fixture.Backend, __SESSION_GENERATION);
    assert(DisplayServiceRenderSourceDone(fixture.Service, &key, source, __SESSION_GENERATION, OS_EOK) ==
           OS_ENOENT);
    assert(source->State == DisplayTestSourceDestroyed);
    DisplayTestPumpEvents(&setup.Peer);
    assert(setup.Peer.Events.OrderLength == 0);
    DisplayTestDisconnect(&fixture, &setup.Peer);
    DisplayTestStop(&fixture);
}

/**
 * Two outputs hold a present: the worker is told the earliest deadline, and
 * an output whose present was not checked yet comes first.
 */
static void
__TestWaitingTwoOutputs(void)
{
    struct DisplayTestFixture   fixture;
    struct __Setup              setup;
    struct DisplayRenderWait    wait;
    struct ctt_displaystate     state;
    struct ctt_displayobjectref third;
    struct DisplayTestSource*   thirdSource;

    __StartSetup(&fixture, &setup, "renders-two");
    state = DisplayTestShowState(0, &setup.Shown);
    state.ListNumber = DISPLAY_TEST_LIST_NUMBER(1);
    assert(DisplayTestApplyState(&fixture, &setup.Peer, &setup.Session, 1, &state) == OS_EOK);
    (void)DisplayTestTakeNewest(&fixture, 1, 1);
    third = DisplayTestMakeImage(&fixture, &setup.Peer, &setup.Session, 3);
    thirdSource = __AttachImage(&fixture, &setup, &third);
    DisplayTestSourceSet(setup.Source, 100, 99);
    DisplayTestSourceSet(thirdSource, 200, 199);

    assert(__PresentRendered(&fixture, &setup, 0, &setup.Image, 100) == OS_EOK);
    assert(DisplayServiceRenderProgress(fixture.Service, __START_TIME) == OS_EOK);
    assert(__PresentRendered(&fixture, &setup, 1, &third, 200) == OS_EOK);
    assert(__Waiting(&fixture, &wait) && wait.Deadline == 0 && wait.Source == thirdSource);
    assert(DisplayServiceRenderProgress(fixture.Service, __START_TIME + 5) == OS_EOK);
    assert(__Waiting(&fixture, &wait) && wait.Source == setup.Source);
    assert(wait.Deadline == __START_TIME + DISPLAY_RENDER_DEADLINE_NS);

    // The first one ends. The second one is then the only one.
    DisplayTestSourceSet(setup.Source, 100, 100);
    assert(DisplayServiceRenderProgress(fixture.Service, __START_TIME + 10) == OS_EOK);
    assert(__Waiting(&fixture, &wait) && wait.Source == thirdSource);
    assert(wait.Deadline == __START_TIME + 5 + DISPLAY_RENDER_DEADLINE_NS);
    DisplayTestSourceSet(thirdSource, 200, 200);
    assert(DisplayServiceRenderProgress(fixture.Service, __START_TIME + 15) == OS_EOK);
    assert(!__Waiting(&fixture, &wait));
    assert(DisplayTestTakeNewest(&fixture, 0, 2000) == 2);
    assert(DisplayTestTakeNewest(&fixture, 1, 2000) == 2);

    assert(DisplayTestClose(&fixture, &setup.Peer, &setup.Session) == OS_EOK);
    DisplayTestDisconnect(&fixture, &setup.Peer);
    DisplayTestStop(&fixture);
}

/** Render source calls must come as a whole, and a module sets no feature. */
static void
__TestIncompleteBackend(void)
{
    struct DisplayTestBackend      backend;
    struct DisplayTestControl      control = { 0 };
    struct DisplayTestHandles      handles = { 0 };
    struct DisplayBackend          calls;
    struct DisplayRenderSourceOps  sources;
    struct DisplayControlCheck     check;
    struct DisplaySessionHandleOps handleCalls = DisplayTestHandleCalls(&handles);
    struct DisplayDeviceInfo       info = DisplayTestDeviceInfo();
    struct DisplayService*         service = NULL;
    int                            missing;

    DisplayTestBackendInitialize(&backend);
    check = DisplayTestControlCheck(&control);
    for (missing = 0; missing < 4; missing++) {
        calls = DisplayTestBackendCalls(&backend);
        sources = *calls.RenderSources;
        if (missing == 0) {
            sources.Attach = NULL;
        } else if (missing == 1) {
            sources.Read = NULL;
        } else if (missing == 2) {
            sources.Destroy = NULL;
        } else {
            sources.PresentHeld = NULL;
        }
        calls.RenderSources = &sources;
        assert(DisplayServiceCreate(&info, &calls, &check, &handleCalls, DisplayProtocolEvents(), &service) ==
               OS_EINVALPARAMS);
        assert(service == NULL);
    }
    calls = DisplayTestBackendCalls(&backend);
    calls.RenderSources = NULL;
    info.Features = DISPLAY_FEATURE_RENDER_WAIT;
    assert(DisplayServiceCreate(&info, &calls, &check, &handleCalls, DisplayProtocolEvents(), &service) ==
           OS_EINVALPARAMS);
    assert(service == NULL);
}

/**
 * The output stops while a present is held for it. The held present is dropped
 * with the list the output shows, so the worker never gives it to the backend,
 * and both images are released. No request can reach this, as apply_state is
 * refused while a present is held, so the test makes the report itself.
 */
static void
__TestStoppedWhileHeld(void)
{
    struct DisplayTestFixture fixture;
    struct __Setup            setup;
    struct DisplayRenderWait  wait;
    struct ctt_displaystate   state;

    __StartSetup(&fixture, &setup, "renders-stopped");
    DisplayTestSourceSet(setup.Source, 5, 4);
    assert(__PresentRendered(&fixture, &setup, 0, &setup.Image, 5) == OS_EOK);
    assert(__Waiting(&fixture, &wait));

    // A mode switch cannot meet the held present: the state is refused before
    // it reaches the backend.
    state = DisplayTestShowState(0, &setup.Shown);
    assert(DisplayTestApplyState(&fixture, &setup.Peer, &setup.Session, 0, &state) == OS_EBUSY);
    assert(fixture.Backend.ApplyCalls == 1);

    fixture.Backend.Hardware[0].ListCount = 0;
    assert(DisplayServiceOutputStopped(fixture.Service, 0) == OS_EOK);
    assert(!__Waiting(&fixture, &wait));
    assert(DisplayServiceRenderProgress(fixture.Service, __START_TIME) == OS_EOK);
    assert(fixture.Backend.PresentCalls == 0);
    DisplayTestPumpEvents(&setup.Peer);
    assert(setup.Peer.Events.PresentedCount == 0 && setup.Peer.Events.ReleasedCount == 2);

    assert(DisplayTestApplyState(&fixture, &setup.Peer, &setup.Session, 0, &state) == OS_EOK);
    assert(DisplayTestTakeNewest(&fixture, 0, 1) == 2);
    DisplayTestDisconnect(&fixture, &setup.Peer);
    DisplayTestStop(&fixture);
}

int
main(void)
{
    __TestVersions();
    __TestAttach();
    __TestShownAtOnce();
    __TestHeld();
    __TestDeadline();
    __TestStoppedAndClosed();
    __TestGenerationChange();
    __TestRefused();
    __TestReleaseWhileHeld();
    __TestSessionEndsWhileHeld();
    __TestHandleClosedWhileAttaching();
    __TestWaitingTwoOutputs();
    __TestIncompleteBackend();
    __TestStoppedWhileHeld();
    puts("display renders: versions, attach, held presents, deadline, states and every end passed");
    return 0;
}
