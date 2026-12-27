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
 * Display console test
 * - The console session: its flag, its capability, the calls it may make, and
 *   the state it stores for an output.
 * - When the console is on the screen, next to a control session that shows a
 *   picture, turns the output off, fails to start it, closes or goes away, and
 *   the presented and released events of each change.
 * - A new list of modes, a present over the console, and the end of the console
 *   session.
 * - The rows that the console session changed in its shown image (update_rows).
 */

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "fixture.h"
#include "transport.h"

#define __LARGE_MODE 0U
#define __SMALL_MODE 1U
#define __MODES      2U

// Stands for a list that turns the output off. No storage has this index.
#define __OFF UINT32_MAX

/**
 * One client with an open session.
 * Images: One image for each mode of output 0, by mode index.
 * Storages: The index of the storage of each image in the backend.
 */
struct __Client {
    struct DisplayTestPeer       Peer;
    struct ctt_displaysessionref Session;
    struct ctt_displayobjectref  Images[__MODES];
    uint32_t                     Storages[__MODES];
};

/** The service with a console client and a control client. */
struct __Bench {
    struct DisplayTestFixture Fixture;
    struct __Client           Console;
    struct __Client           Control;
};

/** How a client ends. */
enum __EndKind {
    __EndClose,
    __EndDied,
    __EndDisconnected
};

static void
__OpenClient(
    _In_  struct DisplayTestFixture* fixture,
    _In_  uint32_t                   flags,
    _Out_ struct __Client*           client)
{
    static const uint32_t              sizes[__MODES][2] = { { 64, 32 }, { 32, 16 } };
    struct ctt_displayimagedescription description;
    struct sys_grant_token             token;
    uint64_t                           size;
    uint32_t                           i;

    DisplayTestConnect(fixture, &client->Peer);
    assert(DisplayTestOpen(fixture, &client->Peer, DISPLAY_COMMON_VERSION, flags, &client->Session) == OS_EOK);
    assert(DisplayTestImportSessionToken(fixture, &client->Peer) == OS_EOK);
    for (i = 0; i < __MODES; i++) {
        client->Storages[i] = fixture->Backend.StorageCount;
        description = DisplayTestDescription(sizes[i][0], sizes[i][1]);
        assert(DisplayTestCreateImage(fixture, &client->Peer, &client->Session, i + 1U, &description,
                                      &client->Images[i], &token, &size) == OS_EOK);
    }
}

static void
__SetUp(
    _Out_ struct __Bench* bench)
{
    DisplayTestStart(&bench->Fixture, "console");
    __OpenClient(&bench->Fixture, DISPLAY_OPEN_CONSOLE, &bench->Console);
    __OpenClient(&bench->Fixture, DISPLAY_OPEN_CONTROL, &bench->Control);
}

// The same on a display that copies its images to the screen.
static void
__SetUpCopying(
    _Out_ struct __Bench* bench)
{
    struct DisplayDeviceInfo info = DisplayTestDeviceInfo();

    DisplayTestStartCopying(&bench->Fixture, "console-rows", &info);
    __OpenClient(&bench->Fixture, DISPLAY_OPEN_CONSOLE, &bench->Console);
    __OpenClient(&bench->Fixture, DISPLAY_OPEN_CONTROL, &bench->Control);
}

// Ends the connection of a client, when it still has one. The service does not hear
// of it.
static void
__DropClient(
    _In_ struct DisplayTestPeer* peer)
{
    if (peer->Client != NULL) {
        gracht_client_shutdown(peer->Client);
        peer->Client = NULL;
    }
}

// Stops the service. Sessions that are still open end with it.
static void
__TearDown(
    _In_ struct __Bench* bench)
{
    __DropClient(&bench->Console.Peer);
    __DropClient(&bench->Control.Peer);
    DisplayTestStop(&bench->Fixture);
}

/**
 * @brief Applies a mode of output 0 with the client's image of that size, and
 * the list number the output has now.
 */
static oserr_t
__Apply(
    _In_ struct __Bench*  bench,
    _In_ struct __Client* client,
    _In_ uint32_t         mode)
{
    struct ctt_displaystate state = DisplayTestShowState(mode, &client->Images[mode]);

    state.ListNumber = bench->Fixture.Backend.Outputs[0].ListNumber;
    return DisplayTestApplyState(&bench->Fixture, &client->Peer, &client->Session, 0, &state);
}

static oserr_t
__ApplyOff(
    _In_ struct __Bench*  bench,
    _In_ struct __Client* client)
{
    struct ctt_displaystate state = DisplayTestOffState();

    return DisplayTestApplyState(&bench->Fixture, &client->Peer, &client->Session, 0, &state);
}

static oserr_t
__Present(
    _In_ struct __Bench*  bench,
    _In_ struct __Client* client,
    _In_ uint32_t         mode,
    _In_ uint64_t         requestId)
{
    return DisplayTestPresent(&bench->Fixture, &client->Peer, &client->Session, 0, &client->Images[mode], requestId);
}

// Lets the hardware take the newest list, as the worker of a module sees it: the
// report first and then collect.
static void
__Take(
    _In_ struct __Bench* bench)
{
    DisplayTestTakeNewest(&bench->Fixture, 0, 0);
    assert(DisplayServiceCollect(bench->Fixture.Service) == OS_EOK);
}

/**
 * @brief Ends a client and its connection. The session ends by a close, by the end
 * of the session handle, or by the end of the connection itself.
 */
static void
__End(
    _In_ struct __Bench*  bench,
    _In_ struct __Client* client,
    _In_ enum __EndKind   kind)
{
    switch (kind) {
        case __EndClose:
            assert(DisplayTestClose(&bench->Fixture, &client->Peer, &client->Session) == OS_EOK);
            break;
        case __EndDied:
            assert(DisplayTestCloseSessionHandle(&bench->Fixture, &client->Peer) == OS_EOK);
            break;
        case __EndDisconnected:
            break;
    }
    DisplayTestDisconnect(&bench->Fixture, &client->Peer);
}

/**
 * @brief Checks the newest list the backend has for output 0: the storage of an
 * image and its mode, or __OFF for a list that turns the output off.
 */
static void
__ExpectNewest(
    _In_ struct __Bench* bench,
    _In_ uint32_t        storage,
    _In_ uint32_t        mode)
{
    const struct DisplayTestList* newest = DisplayTestBackendNewest(&bench->Fixture.Backend, 0);

    assert(newest != NULL);
    if (storage == __OFF) {
        assert(newest->Storage == NULL);
        return;
    }
    assert(newest->Storage == &bench->Fixture.Backend.Storages[storage] && newest->ModeIndex == mode);
}

/**
 * @brief Checks the events a client got since the last look, in their order, and
 * that each names an image of the client itself.
 */
static void
__ExpectEvents(
    _In_ struct __Client* client,
    _In_ const char*      order)
{
    const struct DisplayTestEvents* events = &client->Peer.Events;
    uint32_t                        i;

    DisplayTestPumpEvents(&client->Peer);
    if (strcmp(events->Order, order) != 0) {
        printf("expected the events '%s', got '%s'\n", order, events->Order);
        fflush(stdout);
        assert(false);
    }
    for (i = 0; i < events->PresentedCount; i++) {
        assert(DisplayTestSameImage(&events->Presented[i].Image, &client->Images[__LARGE_MODE]) ||
               DisplayTestSameImage(&events->Presented[i].Image, &client->Images[__SMALL_MODE]));
    }
    for (i = 0; i < events->ReleasedCount; i++) {
        assert(DisplayTestSameImage(&events->Released[i], &client->Images[__LARGE_MODE]) ||
               DisplayTestSameImage(&events->Released[i], &client->Images[__SMALL_MODE]));
    }
    client->Peer.Events = (struct DisplayTestEvents) { 0 };
}

// Shows the console and lets the hardware take it.
static void
__ShowConsole(
    _In_ struct __Bench* bench,
    _In_ uint32_t        mode)
{
    assert(__Apply(bench, &bench->Console, mode) == OS_EOK);
    __Take(bench);
    __ExpectNewest(bench, bench->Console.Storages[mode], mode);
    __ExpectEvents(&bench->Console, "P");
}

// Shows a picture of the control client and lets the hardware take it.
static void
__ShowControl(
    _In_ struct __Bench* bench,
    _In_ uint32_t        mode)
{
    assert(__Apply(bench, &bench->Control, mode) == OS_EOK);
    __Take(bench);
    __ExpectNewest(bench, bench->Control.Storages[mode], mode);
    __ExpectEvents(&bench->Control, "P");
}

/**
 * The flags of open. One console session exists next to one control session, and
 * a caller cannot have both.
 */
static void
__TestOpen(void)
{
    struct DisplayTestFixture    fixture;
    struct DisplayTestPeer       console;
    struct DisplayTestPeer       control;
    struct DisplayTestPeer       other;
    struct ctt_displaysessionref consoleSession;
    struct ctt_displaysessionref controlSession;
    struct ctt_displaysessionref session;

    DisplayTestStart(&fixture, "console-open");
    DisplayTestConnect(&fixture, &console);
    DisplayTestConnect(&fixture, &control);
    DisplayTestConnect(&fixture, &other);

    // Both flags together, and a flag that does not exist.
    assert(DisplayTestOpen(&fixture, &console, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL | DISPLAY_OPEN_CONSOLE,
                           &session) == OS_ENOTSUPPORTED);
    assert(DisplayTestOpen(&fixture, &console, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONSOLE | 4U, &session) ==
           OS_ENOTSUPPORTED);
    assert(session.Slot == 0 && fixture.Control.Calls == 0 && fixture.Control.ConsoleCalls == 0);

    // The console has a check of its own, whose answer is the answer to open.
    fixture.Control.RefusedEndpoint = (uint64_t)other.Endpoint;
    fixture.Control.RefusedStatus = OS_EPERMISSIONS;
    assert(DisplayTestOpen(&fixture, &other, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONSOLE, &session) ==
           OS_EPERMISSIONS);
    assert(session.Slot == 0 && fixture.Control.Calls == 0 && fixture.Control.ConsoleCalls == 1);

    assert(DisplayTestOpen(&fixture, &console, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONSOLE, &consoleSession) ==
           OS_EOK);
    assert(DisplayTestImportSessionToken(&fixture, &console) == OS_EOK);
    assert(fixture.Control.Calls == 0 && fixture.Control.ConsoleCalls == 2);

    // A repeat returns the same session. Another kind of session needs a close.
    assert(DisplayTestOpen(&fixture, &console, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONSOLE, &session) == OS_EOK);
    assert(session.Slot == consoleSession.Slot && session.Generation == consoleSession.Generation);
    assert(DisplayTestOpen(&fixture, &console, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) ==
           OS_EPROTOCOL);
    assert(DisplayTestOpen(&fixture, &console, DISPLAY_COMMON_VERSION, 0, &session) == OS_EPROTOCOL);

    // The console does not take control from anybody, and control does not take the
    // console. The second session of each kind is refused.
    assert(DisplayTestOpen(&fixture, &control, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &controlSession) ==
           OS_EOK);
    assert(DisplayTestOpen(&fixture, &control, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONSOLE, &session) ==
           OS_EPROTOCOL);
    assert(DisplayTestOpen(&fixture, &other, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONSOLE, &session) ==
           OS_EPERMISSIONS);
    fixture.Control.RefusedEndpoint = 0;
    assert(DisplayTestOpen(&fixture, &other, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONSOLE, &session) == OS_EBUSY);
    assert(DisplayTestOpen(&fixture, &other, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EBUSY);
    assert(DisplayTestOpen(&fixture, &other, DISPLAY_COMMON_VERSION, 0, &session) == OS_EOK);
    assert(DisplayTestImportSessionToken(&fixture, &other) == OS_EOK);
    assert(DisplayTestClose(&fixture, &other, &session) == OS_EOK);

    // The console is free again when its client is gone.
    assert(DisplayTestCloseSessionHandle(&fixture, &console) == OS_EOK);
    assert(DisplayTestOpen(&fixture, &other, DISPLAY_FIRST_VERSION, DISPLAY_OPEN_CONSOLE, &session) == OS_EOK);
    __DropClient(&console);
    __DropClient(&control);
    __DropClient(&other);
    DisplayTestStop(&fixture);
}

/** The ready checks: each kind of session needs its own capability. */
static void
__TestCapability(void)
{
    struct DisplayTestFixture    fixture;
    struct DisplayTestPeer       console;
    struct DisplayTestPeer       other;
    struct ctt_displaysessionref consoleSession;
    struct ctt_displaysessionref session;

    DisplayTestStartWithCheck(&fixture, "console-capability", DisplayCapabilityControlCheck());
    DisplayTestConnect(&fixture, &console);
    DisplayTestConnect(&fixture, &other);
    assert(DisplayTestOpen(&fixture, &console, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONSOLE, &session) ==
           OS_EPERMISSIONS);
    DisplayHostSetCapabilities(console.Endpoint, CAPABILITY_ALL & ~CAPABILITY_DISPLAY_CONSOLE);
    assert(DisplayTestOpen(&fixture, &console, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONSOLE, &session) ==
           OS_EPERMISSIONS);

    // display-console opens the console and nothing more.
    DisplayHostSetCapabilities(console.Endpoint, CAPABILITY_DISPLAY_CONSOLE);
    assert(DisplayTestOpen(&fixture, &console, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) ==
           OS_EPERMISSIONS);
    assert(DisplayTestOpen(&fixture, &console, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONSOLE, &consoleSession) ==
           OS_EOK);

    // A caller without it does not learn that the console is taken.
    DisplayHostSetCapabilities(other.Endpoint, CAPABILITY_DISPLAY_CONTROL);
    assert(DisplayTestOpen(&fixture, &other, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONSOLE, &session) ==
           OS_EPERMISSIONS);
    assert(DisplayTestOpen(&fixture, &other, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EOK);
    __DropClient(&console);
    __DropClient(&other);
    DisplayTestStop(&fixture);
}

/** A service without the check of the console is not created. */
static void
__TestCheckIsNeeded(void)
{
    struct DisplayTestBackend      backend;
    struct DisplayTestControl      control = { 0 };
    struct DisplayTestHandles      handles = { 0 };
    struct DisplayBackend          calls;
    struct DisplayControlCheck     check = DisplayTestControlCheck(&control);
    struct DisplaySessionHandleOps handleCalls = DisplayTestHandleCalls(&handles);
    struct DisplayDeviceInfo       info = DisplayTestDeviceInfo();
    struct DisplayService*         service = NULL;

    DisplayTestBackendInitialize(&backend);
    calls = DisplayTestBackendCalls(&backend);
    check.CheckConsole = NULL;
    assert(DisplayServiceCreate(&info, &calls, &check, &handleCalls, DisplayProtocolEvents(), &service) ==
           OS_EINVALPARAMS);
    assert(service == NULL);
}

/**
 * The console session reads, makes images and applies. Every other call is
 * refused as for a read-only session and reaches nothing. Its images and those of
 * the control session are apart.
 */
static void
__TestCalls(void)
{
    struct __Bench                     bench;
    struct DisplayTestFixture*         fixture = &bench.Fixture;
    struct DisplayTestPeer*            peer = &bench.Console.Peer;
    struct ctt_displaysessionref*      session = &bench.Console.Session;
    struct ctt_displayobjectref*       image = &bench.Console.Images[__LARGE_MODE];
    struct ctt_displaystate            state;
    struct ctt_displaystate            off = DisplayTestOffState();
    struct ctt_displayimagedescription description = DisplayTestDescription(64, 32);
    struct ctt_displayoutputinfo       output;
    struct ctt_displaymode             mode;
    struct ctt_displayobjectref        third;
    struct sys_grant_token             token;
    uint64_t                           size;

    __SetUp(&bench);
    assert(DisplayTestGetOutput(fixture, peer, session, 0, &output) == OS_EOK && output.ModeCount == __MODES);
    assert(DisplayTestGetMode(fixture, peer, session, 0, 0, &mode) == OS_EOK && mode.Width == 64);

    state = DisplayTestShowState(__LARGE_MODE, image);
    assert(DisplayTestCheckState(fixture, peer, session, 0, &state) == OS_EPERMISSIONS);
    assert(DisplayTestCheckState(fixture, peer, session, 0, &off) == OS_EPERMISSIONS);
    assert(DisplayTestPresent(fixture, peer, session, 0, image, 1) == OS_EPERMISSIONS);
    assert(DisplayTestShareImage(fixture, peer, session, image, &token) == OS_EPERMISSIONS);
    assert(DisplayTestAttachRenderSource(fixture, peer, session, image, 9) == OS_EPERMISSIONS);
    assert(DisplayTestPresentRendered(fixture, peer, session, 0, image, 1, 0) == OS_EPERMISSIONS);
    assert(fixture->Backend.ApplyCalls == 0 && fixture->Backend.PresentCalls == 0);
    assert(fixture->Backend.AttachCalls == 0 && fixture->Backend.Storages[0].ShareCalls == 0);

    // The console has its own picture on the screen and still cannot present.
    __ShowConsole(&bench, __LARGE_MODE);
    assert(DisplayTestPresent(fixture, peer, session, 0, image, 1) == OS_EPERMISSIONS);
    assert(DisplayTestPresentRendered(fixture, peer, session, 0, image, 1, 0) == OS_EPERMISSIONS);
    assert(fixture->Backend.PresentCalls == 0);

    // Two images and no more, while the control session gets a third one.
    assert(DisplayTestCreateImage(fixture, peer, session, 3, &description, &third, &token, &size) == OS_EBUSY);
    assert(DisplayTestReleaseImage(fixture, peer, session, &bench.Console.Images[__SMALL_MODE]) == OS_EOK);
    assert(DisplayTestCreateImage(fixture, peer, session, 3, &description, &third, &token, &size) == OS_EOK);
    assert(DisplayTestCreateImage(fixture, &bench.Control.Peer, &bench.Control.Session, 3, &description,
                                  &third, &token, &size) == OS_EOK);

    // Neither session can use an image of the other one.
    state = DisplayTestShowState(__LARGE_MODE, &bench.Control.Images[__LARGE_MODE]);
    assert(DisplayTestApplyState(fixture, peer, session, 0, &state) == OS_ENOENT);
    assert(DisplayTestReleaseImage(fixture, peer, session, &bench.Control.Images[__LARGE_MODE]) == OS_ENOENT);
    state = DisplayTestShowState(__LARGE_MODE, image);
    assert(DisplayTestApplyState(fixture, &bench.Control.Peer, &bench.Control.Session, 0, &state) == OS_ENOENT);
    assert(DisplayTestReleaseImage(fixture, &bench.Control.Peer, &bench.Control.Session, image) == OS_ENOENT);
    __TearDown(&bench);
}

/**
 * A state of the console is checked like any other. A refused one is not stored,
 * so nothing is shown when the control session ends.
 */
static void
__TestStateIsChecked(void)
{
    struct __Bench          bench;
    struct __Client*        console = &bench.Console;
    struct ctt_displaystate state;

    __SetUp(&bench);
    __ShowControl(&bench, __LARGE_MODE);
    state = DisplayTestShowState(__LARGE_MODE, &console->Images[__LARGE_MODE]);
    state.ListNumber++;
    assert(DisplayTestApplyState(&bench.Fixture, &console->Peer, &console->Session, 0, &state) == OS_ENOENT);
    state = DisplayTestShowState(__MODES, &console->Images[__LARGE_MODE]);
    assert(DisplayTestApplyState(&bench.Fixture, &console->Peer, &console->Session, 0, &state) == OS_ENOENT);
    state = DisplayTestShowState(__SMALL_MODE, &console->Images[__LARGE_MODE]);
    assert(DisplayTestApplyState(&bench.Fixture, &console->Peer, &console->Session, 0, &state) == OS_EINVALPARAMS);
    state = DisplayTestShowState(__LARGE_MODE, &console->Images[__LARGE_MODE]);
    assert(DisplayTestApplyState(&bench.Fixture, &console->Peer, &console->Session, DISPLAY_TEST_OUTPUTS, &state) ==
           OS_ENOENT);
    __End(&bench, &bench.Control, __EndClose);
    __ExpectNewest(&bench, __OFF, 0);
    __TearDown(&bench);
}

/**
 * The output shows nothing, so the state is on the screen at once. Another state
 * replaces it, and the same state again is a new list too.
 */
static void
__TestShownAtOnce(void)
{
    struct __Bench bench;

    __SetUp(&bench);
    assert(__Apply(&bench, &bench.Console, __LARGE_MODE) == OS_EOK);
    assert(bench.Fixture.Backend.ApplyCalls == 1);
    __ExpectNewest(&bench, bench.Console.Storages[__LARGE_MODE], __LARGE_MODE);
    __ExpectEvents(&bench.Console, "");
    __Take(&bench);
    __ExpectEvents(&bench.Console, "P");

    assert(__Apply(&bench, &bench.Console, __LARGE_MODE) == OS_EOK);
    __Take(&bench);
    __ExpectEvents(&bench.Console, "P");
    assert(__Apply(&bench, &bench.Console, __SMALL_MODE) == OS_EOK);
    __ExpectNewest(&bench, bench.Console.Storages[__SMALL_MODE], __SMALL_MODE);
    __Take(&bench);
    __ExpectEvents(&bench.Console, "PR");

    // Collect does not give the list again.
    assert(DisplayServiceCollect(bench.Fixture.Service) == OS_EOK);
    assert(bench.Fixture.Backend.ApplyCalls == 3);
    __ExpectEvents(&bench.Control, "");
    __TearDown(&bench);
}

/**
 * A client takes the screen from the console and gives it back when it ends, in
 * every way it can end. The console returns with one list, without a list in
 * between that turns the output off.
 */
static void
__TestReturn(
    _In_ uint32_t       consoleMode,
    _In_ uint32_t       controlMode,
    _In_ enum __EndKind kind)
{
    struct __Bench bench;
    uint32_t       applyCalls;
    uint64_t       sequence;

    __SetUp(&bench);
    __ShowConsole(&bench, consoleMode);
    assert(__Apply(&bench, &bench.Control, controlMode) == OS_EOK);

    // The hardware still shows the console until it took the list.
    __ExpectEvents(&bench.Console, "");
    __Take(&bench);
    __ExpectEvents(&bench.Console, "R");
    __ExpectEvents(&bench.Control, "P");
    assert(__Present(&bench, &bench.Control, controlMode, 1) == OS_EOK);
    __Take(&bench);
    __ExpectEvents(&bench.Control, "P");
    __ExpectEvents(&bench.Console, "");

    applyCalls = bench.Fixture.Backend.ApplyCalls;
    sequence = DisplayTestBackendNewest(&bench.Fixture.Backend, 0)->Sequence;
    __End(&bench, &bench.Control, kind);
    assert(bench.Fixture.Backend.ApplyCalls == applyCalls + 1);
    assert(DisplayTestBackendNewest(&bench.Fixture.Backend, 0)->Sequence == sequence + 1);
    __ExpectNewest(&bench, bench.Console.Storages[consoleMode], consoleMode);
    __ExpectEvents(&bench.Console, "");

    // The images of the client stay until the hardware took the console.
    assert(DisplayTestLiveStorages(&bench.Fixture.Backend) == 3);
    __Take(&bench);
    __ExpectEvents(&bench.Console, "P");
    assert(DisplayTestLiveStorages(&bench.Fixture.Backend) == 2);
    assert(DisplayServiceCollect(bench.Fixture.Service) == OS_EOK);
    assert(bench.Fixture.Backend.ApplyCalls == applyCalls + 1);

    // The next client finds everything as the first one did.
    __OpenClient(&bench.Fixture, DISPLAY_OPEN_CONTROL, &bench.Control);
    __ShowControl(&bench, controlMode);
    __ExpectEvents(&bench.Console, "R");
    __TearDown(&bench);
}

/**
 * The console applies while a client shows a picture. The state is stored and
 * nothing reaches the hardware. The newest state comes back.
 */
static void
__TestStoredWhileHidden(
    _In_ enum __EndKind kind)
{
    struct __Bench bench;

    __SetUp(&bench);
    __ShowControl(&bench, __LARGE_MODE);
    assert(__Apply(&bench, &bench.Console, __LARGE_MODE) == OS_EOK);
    assert(__Apply(&bench, &bench.Console, __SMALL_MODE) == OS_EOK);
    assert(DisplayServiceCollect(bench.Fixture.Service) == OS_EOK);
    assert(bench.Fixture.Backend.ApplyCalls == 1);
    __ExpectEvents(&bench.Console, "");
    assert(__Present(&bench, &bench.Control, __LARGE_MODE, 1) == OS_EOK);

    // Also while a list of the client waits.
    assert(__Apply(&bench, &bench.Console, __SMALL_MODE) == OS_EOK);
    __Take(&bench);
    assert(bench.Fixture.Backend.ApplyCalls == 1);
    __End(&bench, &bench.Control, kind);
    __ExpectNewest(&bench, bench.Console.Storages[__SMALL_MODE], __SMALL_MODE);
    __Take(&bench);
    __ExpectEvents(&bench.Console, "P");
    __TearDown(&bench);
}

/** A control session that applied nothing does not hide the console. */
static void
__TestOpenAloneHidesNothing(void)
{
    struct __Bench bench;

    __SetUp(&bench);
    __ShowConsole(&bench, __LARGE_MODE);
    __End(&bench, &bench.Control, __EndClose);
    assert(DisplayServiceCollect(bench.Fixture.Service) == OS_EOK);
    assert(bench.Fixture.Backend.ApplyCalls == 1);
    __ExpectEvents(&bench.Console, "");
    __TearDown(&bench);
}

/**
 * A client turns the output off. It stays off while the client is there, also
 * when the console applies, and the console returns when the client ends.
 */
static void
__TestOffFromControl(
    _In_ enum __EndKind kind)
{
    struct __Bench bench;

    __SetUp(&bench);
    __ShowConsole(&bench, __LARGE_MODE);
    assert(__ApplyOff(&bench, &bench.Control) == OS_EOK);
    __ExpectNewest(&bench, __OFF, 0);
    __Take(&bench);
    __ExpectEvents(&bench.Console, "R");
    assert(__Apply(&bench, &bench.Console, __LARGE_MODE) == OS_EOK);
    assert(DisplayServiceCollect(bench.Fixture.Service) == OS_EOK);
    __ExpectNewest(&bench, __OFF, 0);
    assert(bench.Fixture.Backend.ApplyCalls == 2);

    __End(&bench, &bench.Control, kind);
    assert(bench.Fixture.Backend.ApplyCalls == 3);
    __ExpectNewest(&bench, bench.Console.Storages[__LARGE_MODE], __LARGE_MODE);
    __Take(&bench);
    __ExpectEvents(&bench.Console, "P");
    __TearDown(&bench);
}

/** The end of a read-only session does not end what the control session decided. */
static void
__TestReaderEndsBehindOff(void)
{
    struct __Bench               bench;
    struct DisplayTestPeer       reader;
    struct ctt_displaysessionref session;

    __SetUp(&bench);
    __ShowConsole(&bench, __LARGE_MODE);
    assert(__ApplyOff(&bench, &bench.Control) == OS_EOK);
    __Take(&bench);
    DisplayTestConnect(&bench.Fixture, &reader);
    assert(DisplayTestOpen(&bench.Fixture, &reader, DISPLAY_COMMON_VERSION, 0, &session) == OS_EOK);
    assert(DisplayTestClose(&bench.Fixture, &reader, &session) == OS_EOK);
    assert(DisplayServiceCollect(bench.Fixture.Service) == OS_EOK);
    __ExpectNewest(&bench, __OFF, 0);
    assert(bench.Fixture.Backend.ApplyCalls == 2);
    __DropClient(&reader);
    __TearDown(&bench);
}

/**
 * The console is due while the list that turns the output off is not taken. The
 * backend would refuse a list, so none is given until collect finds it taken.
 */
static void
__TestWaitsForOffList(void)
{
    struct __Bench bench;

    // The client turned the output off and ended.
    __SetUp(&bench);
    bench.Fixture.Backend.PendingRule = DisplayTestPendingRefused;
    __ShowConsole(&bench, __LARGE_MODE);
    assert(__ApplyOff(&bench, &bench.Control) == OS_EOK);
    __End(&bench, &bench.Control, __EndClose);
    assert(DisplayServiceCollect(bench.Fixture.Service) == OS_EOK);
    assert(bench.Fixture.Backend.ApplyCalls == 2 && bench.Fixture.Backend.BusyRefusals == 0);
    __Take(&bench);
    __ExpectNewest(&bench, bench.Console.Storages[__LARGE_MODE], __LARGE_MODE);
    __Take(&bench);
    __ExpectEvents(&bench.Console, "RP");
    __TearDown(&bench);

    // The client ended before the console had a state.
    __SetUp(&bench);
    bench.Fixture.Backend.PendingRule = DisplayTestPendingRefused;
    __ShowControl(&bench, __LARGE_MODE);
    __End(&bench, &bench.Control, __EndClose);
    __ExpectNewest(&bench, __OFF, 0);
    assert(__Apply(&bench, &bench.Console, __SMALL_MODE) == OS_EOK);
    __ExpectNewest(&bench, __OFF, 0);
    __Take(&bench);
    __ExpectNewest(&bench, bench.Console.Storages[__SMALL_MODE], __SMALL_MODE);
    __Take(&bench);
    __ExpectEvents(&bench.Console, "P");
    assert(bench.Fixture.Backend.BusyRefusals == 0);
    __TearDown(&bench);
}

/** Two states of the console in a row: the second one waits for the first. */
static void
__TestTwoStatesInARow(void)
{
    struct __Bench bench;

    __SetUp(&bench);
    bench.Fixture.Backend.PendingRule = DisplayTestPendingRefused;
    assert(__Apply(&bench, &bench.Console, __LARGE_MODE) == OS_EOK);
    assert(__Apply(&bench, &bench.Console, __SMALL_MODE) == OS_EOK);
    assert(bench.Fixture.Backend.ApplyCalls == 1);
    __Take(&bench);
    __ExpectNewest(&bench, bench.Console.Storages[__SMALL_MODE], __SMALL_MODE);
    __Take(&bench);
    __ExpectEvents(&bench.Console, "PPR");
    __TearDown(&bench);
}

/**
 * The client ends while its last list is not taken, on a backend that refuses a
 * list meanwhile. The session stays closing, and collect finishes it with the
 * console.
 */
static void
__TestReturnWhileListWaits(void)
{
    struct __Bench bench;

    __SetUp(&bench);
    bench.Fixture.Backend.PendingRule = DisplayTestPendingRefused;
    __ShowConsole(&bench, __LARGE_MODE);
    assert(__Apply(&bench, &bench.Control, __SMALL_MODE) == OS_EOK);
    assert(DisplayTestCloseSessionHandle(&bench.Fixture, &bench.Control.Peer) == OS_EBUSY);
    __ExpectNewest(&bench, bench.Control.Storages[__SMALL_MODE], __SMALL_MODE);
    __Take(&bench);
    __ExpectNewest(&bench, bench.Console.Storages[__LARGE_MODE], __LARGE_MODE);
    __Take(&bench);
    __ExpectEvents(&bench.Console, "RP");
    assert(DisplayTestLiveStorages(&bench.Fixture.Backend) == 2);
    __TearDown(&bench);
}

/**
 * The client shows its picture while the list of modes changes. The stored state
 * belongs to the old list, so the output goes off when the client ends. The state
 * of the new list is shown.
 */
static void
__TestNewListWhileHidden(void)
{
    struct __Bench bench;
    uint32_t       applyCalls;

    __SetUp(&bench);
    __ShowConsole(&bench, __LARGE_MODE);
    __ShowControl(&bench, __LARGE_MODE);
    bench.Fixture.Backend.Outputs[0].ListNumber += 10;
    __End(&bench, &bench.Control, __EndClose);
    __ExpectNewest(&bench, __OFF, 0);
    __Take(&bench);
    __ExpectEvents(&bench.Console, "R");
    applyCalls = bench.Fixture.Backend.ApplyCalls;
    assert(DisplayServiceCollect(bench.Fixture.Service) == OS_EOK);
    assert(bench.Fixture.Backend.ApplyCalls == applyCalls);
    assert(__Apply(&bench, &bench.Console, __SMALL_MODE) == OS_EOK);
    __Take(&bench);
    __ExpectEvents(&bench.Console, "P");
    __TearDown(&bench);

    // The console applies the new list before the client ends.
    __SetUp(&bench);
    __ShowConsole(&bench, __LARGE_MODE);
    __ShowControl(&bench, __LARGE_MODE);
    bench.Fixture.Backend.Outputs[0].ListNumber += 10;
    assert(__Apply(&bench, &bench.Console, __SMALL_MODE) == OS_EOK);
    __End(&bench, &bench.Control, __EndClose);
    __ExpectNewest(&bench, bench.Console.Storages[__SMALL_MODE], __SMALL_MODE);
    __TearDown(&bench);

    // The client turned the output off. The old state is not shown after it.
    __SetUp(&bench);
    __ShowConsole(&bench, __LARGE_MODE);
    assert(__ApplyOff(&bench, &bench.Control) == OS_EOK);
    __Take(&bench);
    bench.Fixture.Backend.Outputs[0].ListNumber += 10;
    __End(&bench, &bench.Control, __EndClose);
    __ExpectNewest(&bench, __OFF, 0);
    assert(bench.Fixture.Backend.ApplyCalls == 2);
    __TearDown(&bench);
}

/**
 * The list of modes changes while the console is on the screen. The picture
 * stays until the console applies a state of the new list.
 */
static void
__TestNewListWhileShown(void)
{
    struct __Bench          bench;
    struct ctt_displaystate old;

    __SetUp(&bench);
    __ShowConsole(&bench, __LARGE_MODE);
    old = DisplayTestShowState(__LARGE_MODE, &bench.Console.Images[__LARGE_MODE]);
    bench.Fixture.Backend.Outputs[0].ListNumber += 10;
    assert(DisplayServiceOutputChanged(bench.Fixture.Service, 0, DisplayOutputConnected) == OS_EOK);
    assert(DisplayServiceCollect(bench.Fixture.Service) == OS_EOK);
    __ExpectEvents(&bench.Console, "C");
    assert(DisplayTestApplyState(&bench.Fixture, &bench.Console.Peer, &bench.Console.Session, 0, &old) == OS_ENOENT);
    assert(bench.Fixture.Backend.ApplyCalls == 1);
    __ExpectNewest(&bench, bench.Console.Storages[__LARGE_MODE], __LARGE_MODE);

    assert(__Apply(&bench, &bench.Console, __SMALL_MODE) == OS_EOK);
    __Take(&bench);
    __ExpectEvents(&bench.Console, "PR");
    __TearDown(&bench);
}

/** The console session ends while its picture is on the screen. */
static void
__TestConsoleEndsOnScreen(
    _In_ enum __EndKind kind)
{
    struct __Bench bench;

    __SetUp(&bench);
    __ShowConsole(&bench, __LARGE_MODE);
    __End(&bench, &bench.Console, kind);
    __ExpectNewest(&bench, __OFF, 0);
    assert(bench.Fixture.Backend.ApplyCalls == 2);
    assert(bench.Fixture.Backend.Storages[bench.Console.Storages[__LARGE_MODE]].State == DisplayTestStorageLive);
    __Take(&bench);
    assert(DisplayTestLiveStorages(&bench.Fixture.Backend) == 2);

    // Its state is gone. The next client leaves an output that is off.
    __ShowControl(&bench, __LARGE_MODE);
    __End(&bench, &bench.Control, __EndClose);
    __ExpectNewest(&bench, __OFF, 0);
    __TearDown(&bench);
}

/** The console session ends behind the picture of a client, which goes on. */
static void
__TestConsoleEndsHidden(
    _In_ enum __EndKind kind)
{
    struct __Bench bench;

    __SetUp(&bench);
    __ShowConsole(&bench, __LARGE_MODE);
    __ShowControl(&bench, __LARGE_MODE);
    __End(&bench, &bench.Console, kind);
    assert(bench.Fixture.Backend.ApplyCalls == 2);
    __ExpectNewest(&bench, bench.Control.Storages[__LARGE_MODE], __LARGE_MODE);
    assert(DisplayTestLiveStorages(&bench.Fixture.Backend) == 2);
    assert(__Present(&bench, &bench.Control, __LARGE_MODE, 1) == OS_EOK);
    __Take(&bench);
    __ExpectEvents(&bench.Control, "P");
    __End(&bench, &bench.Control, __EndClose);
    __ExpectNewest(&bench, __OFF, 0);
    __TearDown(&bench);
}

/**
 * The output cannot be turned off when the console session ends. The session
 * stays closing and keeps the console, until collect turns the output off.
 */
static void
__TestConsoleEndFails(void)
{
    struct __Bench               bench;
    struct DisplayTestPeer       other;
    struct ctt_displaysessionref session;

    __SetUp(&bench);
    __ShowConsole(&bench, __LARGE_MODE);
    DisplayTestConnect(&bench.Fixture, &other);
    bench.Fixture.Backend.FailApply = OS_EDEVFAULT;
    assert(DisplayTestClose(&bench.Fixture, &bench.Console.Peer, &bench.Console.Session) == OS_EDEVFAULT);
    assert(DisplayTestOpen(&bench.Fixture, &other, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONSOLE, &session) ==
           OS_EBUSY);
    assert(DisplayServiceCollect(bench.Fixture.Service) == OS_EOK);
    __ExpectNewest(&bench, __OFF, 0);
    __Take(&bench);
    assert(DisplayTestOpen(&bench.Fixture, &other, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONSOLE, &session) ==
           OS_EOK);
    __DropClient(&other);
    __TearDown(&bench);
}

/**
 * Both sessions end while the hardware has not taken the last list of the client.
 * The output then has the most lists it can have.
 */
static void
__TestBothEndAtOnce(void)
{
    struct __Bench bench;

    __SetUp(&bench);
    __ShowConsole(&bench, __LARGE_MODE);
    __ShowControl(&bench, __LARGE_MODE);
    assert(__Present(&bench, &bench.Control, __LARGE_MODE, 1) == OS_EOK);
    __End(&bench, &bench.Control, __EndDied);
    __End(&bench, &bench.Console, __EndDied);
    assert(bench.Fixture.Backend.Hardware[0].ListCount == 4);
    __ExpectNewest(&bench, __OFF, 0);
    assert(DisplayTestLiveStorages(&bench.Fixture.Backend) == 2);
    __Take(&bench);
    assert(DisplayTestLiveStorages(&bench.Fixture.Backend) == 0);
    __TearDown(&bench);
}

/**
 * The start of a client's mode fails and stops the output, which showed the
 * console. The client was told that it can apply again, so the console does not
 * come back before the client ended.
 */
static void
__TestControlStartFails(
    _In_ bool appliesAgain,
    _In_ bool consoleAppliesToo)
{
    struct __Bench bench;

    __SetUp(&bench);
    __ShowConsole(&bench, __LARGE_MODE);
    bench.Fixture.Backend.FailSwitch = OS_EDEVFAULT;
    assert(__Apply(&bench, &bench.Control, __SMALL_MODE) == OS_EDEVFAULT);
    __ExpectEvents(&bench.Console, "R");
    assert(DisplayServiceCollect(bench.Fixture.Service) == OS_EOK);
    if (consoleAppliesToo) {
        assert(__Apply(&bench, &bench.Console, __LARGE_MODE) == OS_EOK);
    }
    assert(bench.Fixture.Backend.Hardware[0].ListCount == 0 && bench.Fixture.Backend.ApplyCalls == 2);

    if (appliesAgain) {
        assert(__Apply(&bench, &bench.Control, __SMALL_MODE) == OS_EOK);
        __Take(&bench);
        __ExpectEvents(&bench.Control, "P");
    }
    __End(&bench, &bench.Control, __EndClose);
    __ExpectNewest(&bench, bench.Console.Storages[__LARGE_MODE], __LARGE_MODE);
    __Take(&bench);
    __ExpectEvents(&bench.Console, "P");
    __TearDown(&bench);
}

/**
 * A list of a client is refused and the output still shows the console. Nothing
 * changed, so the console can still change its picture.
 */
static void
__TestControlListRefused(void)
{
    struct __Bench bench;

    __SetUp(&bench);
    __ShowConsole(&bench, __LARGE_MODE);
    bench.Fixture.Backend.FailApply = OS_EDEVFAULT;
    assert(__Apply(&bench, &bench.Control, __LARGE_MODE) == OS_EDEVFAULT);
    __ExpectEvents(&bench.Console, "");
    __ExpectNewest(&bench, bench.Console.Storages[__LARGE_MODE], __LARGE_MODE);
    assert(__Apply(&bench, &bench.Console, __SMALL_MODE) == OS_EOK);
    __ExpectNewest(&bench, bench.Console.Storages[__SMALL_MODE], __SMALL_MODE);
    __Take(&bench);
    __ExpectEvents(&bench.Console, "PR");
    __TearDown(&bench);
}

/**
 * The start fails for a state the console applies itself. The console gets the
 * error, its state is not stored, and the one before is gone with its picture.
 */
static void
__TestConsoleStartFails(void)
{
    struct __Bench bench;

    __SetUp(&bench);
    __ShowConsole(&bench, __LARGE_MODE);
    bench.Fixture.Backend.FailSwitch = OS_EDEVFAULT;
    assert(__Apply(&bench, &bench.Console, __SMALL_MODE) == OS_EDEVFAULT);
    __ExpectEvents(&bench.Console, "R");
    assert(DisplayServiceCollect(bench.Fixture.Service) == OS_EOK);
    assert(bench.Fixture.Backend.ApplyCalls == 2 && bench.Fixture.Backend.Hardware[0].ListCount == 0);
    __ShowControl(&bench, __LARGE_MODE);
    __End(&bench, &bench.Control, __EndClose);
    __ExpectNewest(&bench, __OFF, 0);
    __Take(&bench);

    // The console can apply again, as any client.
    __ShowConsole(&bench, __LARGE_MODE);
    __TearDown(&bench);
}

/**
 * The backend refuses a state of the console and still shows the one before. That
 * one is then still the console state, and it returns after a client.
 */
static void
__TestConsoleListRefused(void)
{
    struct __Bench bench;

    __SetUp(&bench);
    __ShowConsole(&bench, __LARGE_MODE);
    bench.Fixture.Backend.FailApply = OS_EDEVFAULT;
    assert(__Apply(&bench, &bench.Console, __SMALL_MODE) == OS_EDEVFAULT);
    assert(DisplayServiceCollect(bench.Fixture.Service) == OS_EOK);
    assert(bench.Fixture.Backend.ApplyCalls == 2);
    __ExpectEvents(&bench.Console, "");
    __ShowControl(&bench, __SMALL_MODE);
    __End(&bench, &bench.Control, __EndClose);
    __ExpectNewest(&bench, bench.Console.Storages[__LARGE_MODE], __LARGE_MODE);
    __TearDown(&bench);
}

/**
 * The console cannot be started when a client ends. The client's session ends all
 * the same. The start is not tried again before the next client ended.
 */
static void
__TestReturnStartFails(void)
{
    struct __Bench bench;

    __SetUp(&bench);
    __ShowConsole(&bench, __LARGE_MODE);
    __ShowControl(&bench, __SMALL_MODE);
    bench.Fixture.Backend.FailSwitch = OS_EDEVFAULT;
    __End(&bench, &bench.Control, __EndClose);
    assert(bench.Fixture.Backend.Hardware[0].ListCount == 0 && bench.Fixture.Backend.ApplyCalls == 3);
    assert(DisplayTestLiveStorages(&bench.Fixture.Backend) == 2);
    assert(DisplayServiceCollect(bench.Fixture.Service) == OS_EOK);
    assert(bench.Fixture.Backend.ApplyCalls == 3);
    __ExpectEvents(&bench.Console, "R");

    __OpenClient(&bench.Fixture, DISPLAY_OPEN_CONTROL, &bench.Control);
    __ShowControl(&bench, __SMALL_MODE);
    __End(&bench, &bench.Control, __EndClose);
    __ExpectNewest(&bench, bench.Console.Storages[__LARGE_MODE], __LARGE_MODE);
    __Take(&bench);
    __ExpectEvents(&bench.Console, "P");
    __TearDown(&bench);
}

/**
 * The console list is refused when a client ends, and the output still shows the
 * client. It is then turned off, as without a console.
 */
static void
__TestReturnListRefused(void)
{
    struct __Bench bench;
    uint32_t       errors;

    __SetUp(&bench);
    __ShowConsole(&bench, __LARGE_MODE);
    __ShowControl(&bench, __LARGE_MODE);
    bench.Fixture.Backend.FailApply = OS_EDEVFAULT;
    errors = g_displayTestErrors;
    __End(&bench, &bench.Control, __EndClose);
    assert(g_displayTestErrors == errors + 1);
    __ExpectNewest(&bench, __OFF, 0);
    __Take(&bench);
    assert(bench.Fixture.Backend.ApplyCalls == 4);

    // The console can apply again without waiting for a client.
    __ExpectEvents(&bench.Console, "R");
    __ShowConsole(&bench, __LARGE_MODE);

    // The same when the output cannot be described.
    __OpenClient(&bench.Fixture, DISPLAY_OPEN_CONTROL, &bench.Control);
    __ShowControl(&bench, __LARGE_MODE);
    bench.Fixture.Backend.FailDescribe = OS_EDEVFAULT;
    __End(&bench, &bench.Control, __EndClose);
    __ExpectNewest(&bench, __OFF, 0);
    __TearDown(&bench);
}

/** present shows an image over a list of the caller's own session only. */
static void
__TestPresentOverConsole(void)
{
    struct __Bench               bench;
    struct __Client*             control = &bench.Control;
    struct ctt_displayobjectref* image = &control->Images[__LARGE_MODE];

    __SetUp(&bench);
    assert(__Apply(&bench, &bench.Console, __LARGE_MODE) == OS_EOK);
    assert(__Present(&bench, control, __LARGE_MODE, 1) == OS_EBUSY);
    __Take(&bench);
    assert(__Present(&bench, control, __LARGE_MODE, 1) == OS_EINVALPARAMS);
    assert(DisplayTestPresentRendered(&bench.Fixture, &control->Peer, &control->Session, 0, image, 1, 0) ==
           OS_EINVALPARAMS);
    assert(bench.Fixture.Backend.PresentCalls == 0);

    // The refused request used up no ID, and the same one works after apply_state.
    __ShowControl(&bench, __LARGE_MODE);
    assert(__Present(&bench, control, __LARGE_MODE, 1) == OS_EOK);
    __Take(&bench);
    assert(DisplayTestPresentRendered(&bench.Fixture, &control->Peer, &control->Session, 0, image, 2, 0) == OS_EOK);
    __Take(&bench);
    assert(bench.Fixture.Backend.PresentCalls == 2);
    __TearDown(&bench);
}

/**
 * A client ends while a present of it is held for rendering. The present is
 * dropped and the console returns.
 */
static void
__TestReturnWithHeldPresent(void)
{
    struct __Bench            bench;
    struct __Client*          control = &bench.Control;
    struct DisplayTestSource* source;
    struct sys_grant_token    token;

    __SetUp(&bench);
    __ShowConsole(&bench, __LARGE_MODE);
    __ShowControl(&bench, __LARGE_MODE);
    assert(DisplayTestShareImage(&bench.Fixture, &control->Peer, &control->Session, &control->Images[__LARGE_MODE],
                                 &token) == OS_EOK);
    assert(DisplayTestAttachRenderSource(&bench.Fixture, &control->Peer, &control->Session,
                                         &control->Images[__LARGE_MODE], 9) == OS_EOK);
    source = DisplayTestNewSource(&bench.Fixture.Backend, 1);
    DisplayTestSourceSet(source, 5, 4);
    assert(DisplayServiceRenderSourceDone(bench.Fixture.Service, &bench.Fixture.Backend.LastAttach.Image, source, 1,
                                          OS_EOK) == OS_EOK);
    assert(DisplayTestPresentRendered(&bench.Fixture, &control->Peer, &control->Session, 0,
                                      &control->Images[__LARGE_MODE], 1, 5) == OS_EOK);
    assert(bench.Fixture.Backend.HeldCalls == 1);

    // The console does not come between the client and its held present.
    assert(__Apply(&bench, &bench.Console, __LARGE_MODE) == OS_EOK);
    assert(DisplayServiceCollect(bench.Fixture.Service) == OS_EOK);
    __ExpectNewest(&bench, control->Storages[__LARGE_MODE], __LARGE_MODE);
    __End(&bench, control, __EndDied);
    assert(bench.Fixture.Backend.PresentCalls == 0);
    __ExpectNewest(&bench, bench.Console.Storages[__LARGE_MODE], __LARGE_MODE);
    __TearDown(&bench);
}

/** The console releases the image of its state. The state goes with it. */
static void
__TestReleasedImage(void)
{
    struct __Bench               bench;
    struct __Client*             console = &bench.Console;
    struct ctt_displayobjectref* image = &console->Images[__LARGE_MODE];
    struct DisplayTestStorage*   storage;

    // Behind a client: the storage is freed at once.
    __SetUp(&bench);
    storage = &bench.Fixture.Backend.Storages[console->Storages[__LARGE_MODE]];
    __ShowConsole(&bench, __LARGE_MODE);
    __ShowControl(&bench, __LARGE_MODE);
    assert(DisplayTestReleaseImage(&bench.Fixture, &console->Peer, &console->Session, image) == OS_EOK);
    assert(storage->State == DisplayTestStorageFreed);
    __End(&bench, &bench.Control, __EndClose);
    __ExpectNewest(&bench, __OFF, 0);
    __TearDown(&bench);

    // On the screen: the picture stays until the next list, as for every session.
    __SetUp(&bench);
    storage = &bench.Fixture.Backend.Storages[console->Storages[__LARGE_MODE]];
    __ShowConsole(&bench, __LARGE_MODE);
    assert(DisplayTestReleaseImage(&bench.Fixture, &console->Peer, &console->Session, image) == OS_EOK);
    assert(storage->State == DisplayTestStorageLive && bench.Fixture.Backend.ApplyCalls == 1);
    __ShowControl(&bench, __LARGE_MODE);
    assert(storage->State == DisplayTestStorageFreed);
    __End(&bench, &bench.Control, __EndClose);
    __ExpectNewest(&bench, __OFF, 0);
    __TearDown(&bench);

    // The other image of the console does not matter for the state.
    __SetUp(&bench);
    __ShowConsole(&bench, __LARGE_MODE);
    __ShowControl(&bench, __LARGE_MODE);
    assert(DisplayTestReleaseImage(&bench.Fixture, &console->Peer, &console->Session,
                                   &console->Images[__SMALL_MODE]) == OS_EOK);
    __End(&bench, &bench.Control, __EndClose);
    __ExpectNewest(&bench, console->Storages[__LARGE_MODE], __LARGE_MODE);
    __TearDown(&bench);
}

/**
 * A state for OFF from the console drops its state. It turns the output off only
 * when that shows the console.
 */
static void
__TestOffFromConsole(void)
{
    struct __Bench bench;

    // On the screen. The list of the console must be taken first.
    __SetUp(&bench);
    assert(__Apply(&bench, &bench.Console, __LARGE_MODE) == OS_EOK);
    assert(__ApplyOff(&bench, &bench.Console) == OS_EBUSY);
    assert(bench.Fixture.Backend.ApplyCalls == 1);
    __Take(&bench);
    __ExpectEvents(&bench.Console, "P");
    assert(__ApplyOff(&bench, &bench.Console) == OS_EOK);
    __ExpectNewest(&bench, __OFF, 0);
    __Take(&bench);
    __ExpectEvents(&bench.Console, "R");
    assert(bench.Fixture.Backend.ApplyCalls == 2);
    __TearDown(&bench);

    // Behind a client, whose picture stays.
    __SetUp(&bench);
    __ShowConsole(&bench, __LARGE_MODE);
    __ShowControl(&bench, __LARGE_MODE);
    assert(__ApplyOff(&bench, &bench.Console) == OS_EOK);
    __ExpectNewest(&bench, bench.Control.Storages[__LARGE_MODE], __LARGE_MODE);
    __End(&bench, &bench.Control, __EndClose);
    __ExpectNewest(&bench, __OFF, 0);
    __TearDown(&bench);

    // The backend refuses it: the picture stays, and so does the state.
    __SetUp(&bench);
    __ShowConsole(&bench, __LARGE_MODE);
    bench.Fixture.Backend.FailApply = OS_EDEVFAULT;
    assert(__ApplyOff(&bench, &bench.Console) == OS_EDEVFAULT);
    __ShowControl(&bench, __LARGE_MODE);
    __End(&bench, &bench.Control, __EndClose);
    __ExpectNewest(&bench, bench.Console.Storages[__LARGE_MODE], __LARGE_MODE);
    __TearDown(&bench);
}

/** Every output has a console state of its own. */
static void
__TestTwoOutputs(void)
{
    struct __Bench                bench;
    struct __Client*              console = &bench.Console;
    struct ctt_displaystate       state;
    const struct DisplayTestList* newest;

    __SetUp(&bench);
    __ShowConsole(&bench, __LARGE_MODE);
    state = DisplayTestShowState(0, &console->Images[__LARGE_MODE]);
    state.ListNumber = DISPLAY_TEST_LIST_NUMBER(1);
    assert(DisplayTestApplyState(&bench.Fixture, &console->Peer, &console->Session, 1, &state) == OS_EOK);
    DisplayTestTakeNewest(&bench.Fixture, 1, 0);
    __ExpectEvents(console, "P");

    // The client uses output 0. Output 1 still shows the image, so there is no
    // released, and it gets no list at the end of the client.
    __ShowControl(&bench, __LARGE_MODE);
    __ExpectEvents(console, "");
    newest = DisplayTestBackendNewest(&bench.Fixture.Backend, 1);
    assert(newest->Sequence == 1 && newest->Storage == &bench.Fixture.Backend.Storages[console->Storages[0]]);
    __End(&bench, &bench.Control, __EndClose);
    __Take(&bench);
    __ExpectEvents(console, "P");
    assert(DisplayTestBackendNewest(&bench.Fixture.Backend, 1)->Sequence == 1);
    __TearDown(&bench);
}

/** The service stops behind the picture of a client. The console is not started. */
static void
__TestServiceStops(void)
{
    struct __Bench bench;

    __SetUp(&bench);
    __ShowConsole(&bench, __SMALL_MODE);
    __End(&bench, &bench.Control, __EndClose);
    __OpenClient(&bench.Fixture, DISPLAY_OPEN_CONTROL, &bench.Control);
    __ShowControl(&bench, __LARGE_MODE);
    assert(DisplayServiceDestroy(bench.Fixture.Service) == OS_EBUSY);
    assert(bench.Fixture.Backend.ApplyCalls == 3);
    __ExpectNewest(&bench, __OFF, 0);
    __TearDown(&bench);

    // The session of the client is the first one in the table.
    DisplayTestStart(&bench.Fixture, "console");
    __OpenClient(&bench.Fixture, DISPLAY_OPEN_CONTROL, &bench.Control);
    __OpenClient(&bench.Fixture, DISPLAY_OPEN_CONSOLE, &bench.Console);
    __ShowConsole(&bench, __SMALL_MODE);
    __ShowControl(&bench, __LARGE_MODE);
    assert(DisplayServiceDestroy(bench.Fixture.Service) == OS_EBUSY);
    assert(bench.Fixture.Backend.ApplyCalls == 3);
    __ExpectNewest(&bench, __OFF, 0);
    __TearDown(&bench);
}

// Names rows of the client's image of a mode, and returns how many outputs the
// backend was told about.
static uint32_t
__NameRows(
    _In_ struct __Bench*  bench,
    _In_ struct __Client* client,
    _In_ uint32_t         mode,
    _In_ uint32_t         firstRow,
    _In_ uint32_t         rowCount)
{
    uint32_t calls = bench->Fixture.Backend.Rows.Calls;

    DisplayTestUpdateRows(&bench->Fixture, &client->Peer, &client->Session, &client->Images[mode], firstRow, rowCount);
    return bench->Fixture.Backend.Rows.Calls - calls;
}

/**
 * A display whose images are the screen has no bit for the call and drops it, also one
 * that another display would refuse. Nothing is logged.
 */
static void
__TestRowsWithoutTheBit(void)
{
    struct __Bench               bench;
    struct ctt_displaydeviceinfo info;

    __SetUp(&bench);
    assert(DisplayTestGetDevice(&bench.Fixture, &bench.Console.Peer, 0, &info) == OS_EOK);
    assert((info.Features & DISPLAY_FEATURE_UPDATE_ROWS) == 0);
    __ShowConsole(&bench, __LARGE_MODE);
    assert(__NameRows(&bench, &bench.Console, __LARGE_MODE, 0, 32) == 0);
    assert(__NameRows(&bench, &bench.Console, __LARGE_MODE, 0, 33) == 0);
    assert(__NameRows(&bench, &bench.Control, __LARGE_MODE, 0, 1) == 0);
    assert(g_displayTestWarnings == 0 && g_displayTestErrors == 0);
    __TearDown(&bench);
}

/**
 * The rows of the console image reach the backend from presented until the image left the
 * screen, and at no other time. A call that comes too late is normal and logs nothing.
 */
static void
__TestRowsWhileShown(void)
{
    struct __Bench               bench;
    struct __Client*             console = &bench.Console;
    struct DisplayTestRows*      rows = &bench.Fixture.Backend.Rows;
    struct ctt_displaydeviceinfo info;

    __SetUpCopying(&bench);
    assert(DisplayTestGetDevice(&bench.Fixture, &console->Peer, 0, &info) == OS_EOK);
    assert(info.Features == DISPLAY_FEATURE_UPDATE_ROWS);

    // The hardware has the list and has not taken it yet.
    assert(__NameRows(&bench, console, __LARGE_MODE, 0, 32) == 0);
    assert(__Apply(&bench, console, __LARGE_MODE) == OS_EOK);
    assert(__NameRows(&bench, console, __LARGE_MODE, 0, 32) == 0);
    __Take(&bench);
    assert(__NameRows(&bench, console, __LARGE_MODE, 3, 5) == 1);
    assert(rows->Output == 0 && rows->FirstRow == 3 && rows->RowCount == 5);
    assert(__NameRows(&bench, console, __LARGE_MODE, 0, 32) == 1);
    assert(rows->FirstRow == 0 && rows->RowCount == 32);
    assert(__NameRows(&bench, console, __LARGE_MODE, 31, 1) == 1);
    assert(rows->FirstRow == 31 && rows->RowCount == 1);

    // The other image of the console, which is not on the screen.
    assert(__NameRows(&bench, console, __SMALL_MODE, 0, 1) == 0);

    // A client takes the screen. The console image is on it until the hardware took the
    // list of the client.
    assert(__Apply(&bench, &bench.Control, __LARGE_MODE) == OS_EOK);
    assert(__NameRows(&bench, console, __LARGE_MODE, 0, 1) == 1);
    __Take(&bench);
    assert(__NameRows(&bench, console, __LARGE_MODE, 0, 1) == 0);
    __End(&bench, &bench.Control, __EndClose);
    assert(__NameRows(&bench, console, __LARGE_MODE, 0, 1) == 0);
    __Take(&bench);
    assert(__NameRows(&bench, console, __LARGE_MODE, 0, 1) == 1);

    // The image is on the screen until the next list, but its reference is gone.
    assert(DisplayTestReleaseImage(&bench.Fixture, &console->Peer, &console->Session,
                                   &console->Images[__LARGE_MODE]) == OS_EOK);
    assert(__NameRows(&bench, console, __LARGE_MODE, 0, 1) == 0);

    // The same for the whole session.
    assert(DisplayTestClose(&bench.Fixture, &console->Peer, &console->Session) == OS_EOK);
    assert(__NameRows(&bench, console, __LARGE_MODE, 0, 1) == 0);
    assert(g_displayTestWarnings == 0 && g_displayTestErrors == 0);
    __TearDown(&bench);
}

/**
 * Rows outside the image, and callers that may not name rows. The backend gets nothing,
 * and the log gets one line for all of them.
 */
static void
__TestRowsAreChecked(void)
{
    static const uint32_t outside[][2] = {
        { 0, 0 }, { 5, 0 }, { 0, 33 }, { 1, 32 }, { 31, 2 }, { 32, 1 }, { 33, 1 }, { 1, UINT32_MAX }, { UINT32_MAX, 1 },
        { UINT32_MAX, 2 }
    };
    struct __Bench               bench;
    struct DisplayTestPeer       reader;
    struct ctt_displaysessionref readerSession;
    uint32_t                     i;

    __SetUpCopying(&bench);
    __ShowConsole(&bench, __LARGE_MODE);
    assert(g_displayTestWarnings == 0);
    for (i = 0; i < sizeof(outside) / sizeof(outside[0]); i++) {
        assert(__NameRows(&bench, &bench.Console, __LARGE_MODE, outside[i][0], outside[i][1]) == 0);
        assert(g_displayTestWarnings == 1);
    }

    // Another caller with the references of the console, and a session that only reads.
    DisplayTestUpdateRows(&bench.Fixture, &bench.Control.Peer, &bench.Console.Session,
                          &bench.Console.Images[__LARGE_MODE], 0, 1);
    DisplayTestConnect(&bench.Fixture, &reader);
    assert(DisplayTestOpen(&bench.Fixture, &reader, DISPLAY_COMMON_VERSION, 0, &readerSession) == OS_EOK);
    DisplayTestUpdateRows(&bench.Fixture, &reader, &readerSession, &bench.Console.Images[__LARGE_MODE], 0, 1);
    assert(bench.Fixture.Backend.Rows.Calls == 0);

    // The control session with its own image on the screen. It presents what it draws.
    __ShowControl(&bench, __LARGE_MODE);
    assert(__NameRows(&bench, &bench.Control, __LARGE_MODE, 0, 1) == 0);
    assert(g_displayTestWarnings == 1 && g_displayTestErrors == 0);
    __DropClient(&reader);
    __TearDown(&bench);
}

/** The backend hears of every output that shows the image, and of no other one. */
static void
__TestRowsOnTwoOutputs(void)
{
    struct __Bench          bench;
    struct __Client*        console = &bench.Console;
    struct ctt_displaystate state;

    __SetUpCopying(&bench);
    __ShowConsole(&bench, __LARGE_MODE);
    state = DisplayTestShowState(0, &console->Images[__LARGE_MODE]);
    state.ListNumber = DISPLAY_TEST_LIST_NUMBER(1);
    assert(DisplayTestApplyState(&bench.Fixture, &console->Peer, &console->Session, 1, &state) == OS_EOK);
    assert(__NameRows(&bench, console, __LARGE_MODE, 0, 1) == 1);
    DisplayTestTakeNewest(&bench.Fixture, 1, 0);
    assert(__NameRows(&bench, console, __LARGE_MODE, 0, 1) == 2);

    __ShowControl(&bench, __LARGE_MODE);
    assert(__NameRows(&bench, console, __LARGE_MODE, 7, 2) == 1);
    assert(bench.Fixture.Backend.Rows.Output == 1 && bench.Fixture.Backend.Rows.FirstRow == 7);
    __TearDown(&bench);
}

int
main(void)
{
    enum __EndKind kind;

    __TestOpen();
    __TestCapability();
    __TestCheckIsNeeded();
    __TestCalls();
    __TestStateIsChecked();
    __TestShownAtOnce();
    for (kind = __EndClose; kind <= __EndDisconnected; kind++) {
        __TestReturn(__LARGE_MODE, __LARGE_MODE, kind);
        __TestReturn(__LARGE_MODE, __SMALL_MODE, kind);
        __TestStoredWhileHidden(kind);
        __TestOffFromControl(kind);
        __TestConsoleEndsOnScreen(kind);
        __TestConsoleEndsHidden(kind);
    }
    __TestOpenAloneHidesNothing();
    __TestReaderEndsBehindOff();
    __TestWaitsForOffList();
    __TestTwoStatesInARow();
    __TestReturnWhileListWaits();
    __TestNewListWhileHidden();
    __TestNewListWhileShown();
    __TestConsoleEndFails();
    __TestBothEndAtOnce();
    __TestControlStartFails(true, true);
    __TestControlStartFails(true, false);
    __TestControlStartFails(false, true);
    __TestControlStartFails(false, false);
    __TestControlListRefused();
    __TestConsoleStartFails();
    __TestConsoleListRefused();
    __TestReturnStartFails();
    __TestReturnListRefused();
    __TestPresentOverConsole();
    __TestReturnWithHeldPresent();
    __TestReleasedImage();
    __TestOffFromConsole();
    __TestTwoOutputs();
    __TestServiceStops();
    __TestRowsWithoutTheBit();
    __TestRowsWhileShown();
    __TestRowsAreChecked();
    __TestRowsOnTwoOutputs();
    puts("display console: the session, its stored state, the return after a client, lists of modes, "
         "failed starts, present and changed rows passed");
    return 0;
}
