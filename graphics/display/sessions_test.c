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
 * Display sessions test
 * - get_device, the checks of open, the one control session, read-only
 *   sessions, stale references, output and mode queries and output_changed.
 * - The capability control check of display-common, given the capabilities
 *   through the host transport.
 */

#include <assert.h>
#include <stdio.h>
#include <unistd.h>
#include "fixture.h"
#include "lock.h"
#include "transport.h"

static void
__TestDevice(
    _In_ struct DisplayTestFixture* fixture,
    _In_ struct DisplayTestPeer*    peer)
{
    struct ctt_displaydeviceinfo info;

    assert(DisplayTestGetDevice(fixture, peer, 0, &info) == OS_EOK);
    assert(info.DeviceId == DISPLAY_TEST_DEVICE_ID && info.DeviceGeneration == DISPLAY_TEST_GENERATION);
    assert(info.CommonVersion == DISPLAY_COMMON_VERSION && info.Backend == CTT_DISPLAYBACKEND_TEST);
    assert(info.Features == DISPLAY_FEATURE_RENDER_WAIT);
    assert(info.MaxSessions == DISPLAY_TEST_SESSIONS && info.OutputCount == DISPLAY_TEST_OUTPUTS);
    assert(info.MaxImagesPerSession == DISPLAY_TEST_IMAGES);
    assert(info.MaxImageBytes == DISPLAY_TEST_MAX_IMAGE_BYTES);
    assert(info.Formats == ((1U << CTT_DISPLAYFORMAT_XRGB8888) | (1U << CTT_DISPLAYFORMAT_ARGB8888)));
    assert(info.StrideAlignment == DISPLAY_TEST_STRIDE_ALIGNMENT);

    // An error answer carries zero outputs.
    assert(DisplayTestGetDevice(fixture, peer, 1, &info) == OS_ENOENT);
    assert(info.DeviceId == 0 && info.MaxSessions == 0);
}

static void
__TestOpenChecks(
    _In_ struct DisplayTestFixture* fixture,
    _In_ struct DisplayTestPeer*    peer)
{
    struct gracht_message_context call = { 0 };
    struct ctt_displaysessionref  session;
    struct sys_grant_token        token;
    oserr_t                       status;

    assert(DisplayTestOpen(fixture, peer, DISPLAY_COMMON_VERSION + 1, 0, &session) == OS_ENOTSUPPORTED);
    assert(session.Slot == 0 && session.Generation == 0);
    assert(DisplayTestOpen(fixture, peer, DISPLAY_COMMON_VERSION, 4, &session) == OS_ENOTSUPPORTED);
    assert(DisplayTestOpen(fixture, peer, 0, 0, &session) == OS_ENOTSUPPORTED);

    // Another device ID names nothing in this service.
    assert(ctt_display_open(peer->Client, &call, DISPLAY_TEST_DEVICE_ID + 1, DISPLAY_COMMON_VERSION, 0) == 0);
    assert(gracht_server_handle_event(fixture->Server, peer->Endpoint, 0) == 0);
    assert(gracht_client_await(peer->Client, &call, GRACHT_AWAIT_ALL) == 0);
    assert(ctt_display_open_result(peer->Client, &call, &status, &session, &token) == 0);
    assert(status == OS_ENOENT && session.Slot == 0 && token.export_id == 0);
}

/**
 * Every call that changes something, check_state included, is refused for a
 * session without control, and nothing reaches the backend.
 */
static void
__TestReadOnly(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session)
{
    struct ctt_displayimagedescription description = DisplayTestDescription(64, 32);
    struct ctt_displayobjectref        image = { .Slot = 1, .Generation = 1, .Type = CTT_DISPLAYOBJECTTYPE_IMAGE };
    struct ctt_displaystate            state = DisplayTestShowState(0, &image);
    struct ctt_displaystate            off = DisplayTestOffState();
    struct sys_grant_token             token;
    uint64_t                           size;

    assert(DisplayTestCreateImage(fixture, peer, session, 1, &description, &image, &token, &size) == OS_EPERMISSIONS);
    assert(image.Slot == 0 && size == 0 && token.export_id == 0);
    image = (struct ctt_displayobjectref) { .Slot = 1, .Generation = 1, .Type = CTT_DISPLAYOBJECTTYPE_IMAGE };
    assert(DisplayTestReleaseImage(fixture, peer, session, &image) == OS_EPERMISSIONS);
    assert(DisplayTestCheckState(fixture, peer, session, 0, &state) == OS_EPERMISSIONS);
    assert(DisplayTestCheckState(fixture, peer, session, 0, &off) == OS_EPERMISSIONS);
    assert(DisplayTestApplyState(fixture, peer, session, 0, &state) == OS_EPERMISSIONS);
    assert(DisplayTestApplyState(fixture, peer, session, 0, &off) == OS_EPERMISSIONS);
    assert(DisplayTestPresent(fixture, peer, session, 0, &image, 1) == OS_EPERMISSIONS);
    assert(fixture->Backend.CreateCalls == 0 && fixture->Backend.ApplyCalls == 0);
    assert(fixture->Backend.PresentCalls == 0);
}

static void
__TestQueries(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session)
{
    struct ctt_displayoutputinfo output;
    struct ctt_displaymode       mode;

    assert(DisplayTestGetOutput(fixture, peer, session, 0, &output) == OS_EOK);
    assert(output.State == CTT_DISPLAYOUTPUTSTATE_CONNECTED && output.ModeCount == 2);
    assert(output.ListNumber == DISPLAY_TEST_LIST_NUMBER(0));
    assert(DisplayTestGetOutput(fixture, peer, session, 1, &output) == OS_EOK);
    assert(output.State == CTT_DISPLAYOUTPUTSTATE_UNKNOWN && output.ModeCount == 1);
    assert(output.ListNumber == DISPLAY_TEST_LIST_NUMBER(1));
    assert(DisplayTestGetOutput(fixture, peer, session, DISPLAY_TEST_OUTPUTS, &output) == OS_ENOENT);
    assert(output.ModeCount == 0 && output.ListNumber == 0);

    assert(DisplayTestGetMode(fixture, peer, session, 0, 0, &mode) == OS_EOK);
    assert(mode.Width == 64 && mode.Height == 32 && mode.Flags == DISPLAY_MODE_PREFERRED);
    assert(DisplayTestGetMode(fixture, peer, session, 0, 1, &mode) == OS_EOK);
    assert(mode.Width == 32 && mode.Height == 16 && mode.RefreshRate == 50000 && mode.Flags == 0);
    assert(DisplayTestGetMode(fixture, peer, session, 0, 2, &mode) == OS_ENOENT);
    assert(mode.Width == 0);
    assert(DisplayTestGetMode(fixture, peer, session, 1, 1, &mode) == OS_ENOENT);
    assert(DisplayTestGetMode(fixture, peer, session, DISPLAY_TEST_OUTPUTS, 0, &mode) == OS_ENOENT);

    // A failing backend is answered with its error.
    fixture->Backend.FailDescribe = OS_EDEVFAULT;
    assert(DisplayTestGetOutput(fixture, peer, session, 0, &output) == OS_EDEVFAULT);
    fixture->Backend.FailDescribe = OS_EDEVFAULT;
    assert(DisplayTestGetMode(fixture, peer, session, 0, 0, &mode) == OS_EDEVFAULT);
}

static void
__TestStaleReferences(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             owner,
    _In_ struct DisplayTestPeer*             other,
    _In_ const struct ctt_displaysessionref* session)
{
    struct ctt_displaysessionref changed = *session;
    struct ctt_displayoutputinfo output;

    // Knowing another client's reference gives no access.
    assert(DisplayTestGetOutput(fixture, other, session, 0, &output) == OS_EPERMISSIONS);
    assert(DisplayTestClose(fixture, other, session) == OS_EPERMISSIONS);

    changed.Generation++;
    assert(DisplayTestGetOutput(fixture, owner, &changed, 0, &output) == OS_ENOENT);
    changed = *session;
    changed.DeviceGeneration++;
    assert(DisplayTestGetOutput(fixture, owner, &changed, 0, &output) == OS_ENOENT);
    changed = *session;
    changed.Slot = 0;
    assert(DisplayTestGetOutput(fixture, owner, &changed, 0, &output) == OS_ENOENT);
    changed.Slot = DISPLAY_TEST_SESSIONS + 1;
    assert(DisplayTestGetOutput(fixture, owner, &changed, 0, &output) == OS_ENOENT);
}

static void
__TestControl(
    _In_ struct DisplayTestFixture* fixture)
{
    struct DisplayTestPeer       reader;
    struct DisplayTestPeer       first;
    struct DisplayTestPeer       second;
    struct DisplayTestPeer       refused;
    struct ctt_displaysessionref readerSession;
    struct ctt_displaysessionref firstSession;
    struct ctt_displaysessionref again;
    struct ctt_displaysessionref secondSession;
    struct ctt_displaysessionref refusedSession;
    struct ctt_displaysessionref closed;

    DisplayTestConnect(fixture, &reader);
    DisplayTestConnect(fixture, &first);
    DisplayTestConnect(fixture, &second);
    DisplayTestConnect(fixture, &refused);
    __TestDevice(fixture, &reader);
    __TestOpenChecks(fixture, &reader);

    // A read-only session never asks the control check.
    assert(DisplayTestOpen(fixture, &reader, DISPLAY_COMMON_VERSION, 0, &readerSession) == OS_EOK);
    assert(fixture->Control.Calls == 0);

    // Repeating an open returns the same session. Another kind of session
    // needs a close first.
    assert(DisplayTestOpen(fixture, &reader, DISPLAY_COMMON_VERSION, 0, &again) == OS_EOK);
    assert(again.Slot == readerSession.Slot && again.Generation == readerSession.Generation);
    assert(DisplayTestOpen(fixture, &reader, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &again) == OS_EPROTOCOL);
    __TestReadOnly(fixture, &reader, &readerSession);
    __TestQueries(fixture, &reader, &readerSession);

    // The check refuses one client. Its answer is the answer to open, also
    // while no other session has control.
    fixture->Control.RefusedEndpoint = (uint64_t)refused.Endpoint;
    fixture->Control.RefusedStatus = OS_EPERMISSIONS;
    assert(DisplayTestOpen(fixture, &refused, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &refusedSession) ==
           OS_EPERMISSIONS);
    assert(refusedSession.Slot == 0 && fixture->Control.Calls == 1);

    // One control session at a time.
    assert(DisplayTestOpen(fixture, &first, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &firstSession) == OS_EOK);
    assert(DisplayTestOpen(fixture, &first, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &again) == OS_EOK);
    assert(again.Slot == firstSession.Slot && again.Generation == firstSession.Generation);
    assert(DisplayTestOpen(fixture, &second, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &secondSession) ==
           OS_EBUSY);
    assert(DisplayTestOpen(fixture, &refused, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &refusedSession) ==
           OS_EPERMISSIONS);
    __TestStaleReferences(fixture, &first, &second, &firstSession);

    // The table holds three sessions. The fourth client finds it full.
    assert(DisplayTestOpen(fixture, &second, DISPLAY_COMMON_VERSION, 0, &secondSession) == OS_EOK);
    assert(DisplayTestOpen(fixture, &refused, DISPLAY_COMMON_VERSION, 0, &refusedSession) == OS_EBUSY);

    // After a close the reference is gone, and control is free again.
    closed = firstSession;
    assert(DisplayTestClose(fixture, &first, &firstSession) == OS_EOK);
    assert(DisplayTestClose(fixture, &first, &closed) == OS_ENOENT);
    assert(DisplayTestClose(fixture, &second, &secondSession) == OS_EOK);
    assert(DisplayTestOpen(fixture, &second, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &secondSession) == OS_EOK);
    assert(secondSession.Slot == closed.Slot && secondSession.Generation != closed.Generation);
    assert(DisplayTestGetOutput(fixture, &first, &closed, 0, &(struct ctt_displayoutputinfo) { 0 }) == OS_ENOENT);

    // output_changed goes to every open session, read-only ones included.
    assert(DisplayServiceOutputChanged(fixture->Service, 1, DisplayOutputConnected) == OS_EOK);
    assert(DisplayServiceOutputChanged(fixture->Service, DISPLAY_TEST_OUTPUTS, DisplayOutputConnected) == OS_ENOENT);
    DisplayTestPumpEvents(&reader);
    DisplayTestPumpEvents(&second);
    DisplayTestPumpEvents(&first);
    assert(reader.Events.ChangedCount == 1 && reader.Events.Changed[0].Output == 1);
    assert(reader.Events.Changed[0].State == CTT_DISPLAYOUTPUTSTATE_CONNECTED);
    assert(second.Events.ChangedCount == 1);
    assert(first.Events.ChangedCount == 0);

    DisplayTestDisconnect(fixture, &reader);
    DisplayTestDisconnect(fixture, &first);
    DisplayTestDisconnect(fixture, &second);
    DisplayTestDisconnect(fixture, &refused);
}

/**
 * A check that fails in another way than refusing gives its own error, and
 * a stopping service opens nothing.
 */
static void
__TestControlCheckError(
    _In_ struct DisplayTestFixture* fixture)
{
    struct DisplayTestPeer       peer;
    struct ctt_displaysessionref session;
    uint32_t                     taken;

    DisplayTestConnect(fixture, &peer);
    fixture->Control.RefusedEndpoint = (uint64_t)peer.Endpoint;
    fixture->Control.RefusedStatus = OS_EUNKNOWN;
    assert(DisplayTestOpen(fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EUNKNOWN);
    fixture->Control.RefusedEndpoint = 0;
    assert(DisplayTestOpen(fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EOK);

    // The end of the sessions of a connection takes the module lock, as a request does.
    taken = g_displayTestLock.Taken;
    DisplayTestDisconnect(fixture, &peer);
    assert(g_displayTestLock.Taken == taken + 1U);
}

/**
 * The ready check of display-common: only a caller with the display-control
 * capability gets a control session. Other capabilities do not count, and a
 * read-only session needs none.
 */
static void
__TestCapabilityControl(
    _In_ struct DisplayTestFixture* fixture)
{
    struct DisplayTestPeer       holder;
    struct DisplayTestPeer       other;
    struct ctt_displaysessionref holderSession;
    struct ctt_displaysessionref otherSession;

    DisplayTestConnect(fixture, &holder);
    DisplayTestConnect(fixture, &other);

    // Without any capability, and with every capability but display-control.
    assert(DisplayTestOpen(fixture, &holder, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &holderSession) ==
           OS_EPERMISSIONS);
    assert(holderSession.Slot == 0 && holderSession.Generation == 0);
    DisplayHostSetCapabilities(holder.Endpoint, CAPABILITY_ALL & ~CAPABILITY_DISPLAY_CONTROL);
    assert(DisplayTestOpen(fixture, &holder, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &holderSession) ==
           OS_EPERMISSIONS);

    // With display-control alone the caller gets control. Another caller
    // without it gets OS_EPERMISSIONS, as the check comes before the test
    // for a control session that is taken.
    DisplayHostSetCapabilities(holder.Endpoint, CAPABILITY_DISPLAY_CONTROL);
    assert(DisplayTestOpen(fixture, &holder, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &holderSession) ==
           OS_EOK);
    assert(DisplayTestOpen(fixture, &other, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &otherSession) ==
           OS_EPERMISSIONS);
    assert(DisplayTestOpen(fixture, &other, DISPLAY_COMMON_VERSION, 0, &otherSession) == OS_EOK);
    assert(DisplayTestClose(fixture, &other, &otherSession) == OS_EOK);
    assert(DisplayTestClose(fixture, &holder, &holderSession) == OS_EOK);

    DisplayTestDisconnect(fixture, &holder);
    DisplayTestDisconnect(fixture, &other);
}

static void
__TestInvalidService(void)
{
    struct DisplayTestBackend      backend;
    struct DisplayTestControl      control = { 0 };
    struct DisplayTestHandles      handles = { 0 };
    struct DisplayDeviceInfo       info = DisplayTestDeviceInfo();
    struct DisplayBackend          calls;
    struct DisplayControlCheck     check = DisplayTestControlCheck(&control);
    struct DisplaySessionHandleOps handleCalls = DisplayTestHandleCalls(&handles);
    struct DisplayService*         service = NULL;
    oserr_t                        status;

    DisplayTestBackendInitialize(&backend);
    calls = DisplayTestBackendCalls(&backend);
    info.Formats |= 1U << 5;
    assert(DisplayServiceCreate(&info, &calls, &check, &handleCalls, DisplayProtocolEvents(), &service) ==
           OS_EINVALPARAMS);
    info = DisplayTestDeviceInfo();
    info.StrideAlignment = 0;
    assert(DisplayServiceCreate(&info, &calls, &check, &handleCalls, DisplayProtocolEvents(), &service) ==
           OS_EINVALPARAMS);
    info = DisplayTestDeviceInfo();
    info.OutputCount = DISPLAY_MAX_OUTPUTS + 1;
    assert(DisplayServiceCreate(&info, &calls, &check, &handleCalls, DisplayProtocolEvents(), &service) ==
           OS_EINVALPARAMS);
    info = DisplayTestDeviceInfo();
    check.Check = NULL;
    assert(DisplayServiceCreate(&info, &calls, &check, &handleCalls, DisplayProtocolEvents(), &service) ==
           OS_EINVALPARAMS);
    check = DisplayTestControlCheck(&control);

    // Every session gets a handle, so a service without the session handle
    // calls, or with one of them missing, is not created.
    assert(DisplayServiceCreate(&info, &calls, &check, NULL, DisplayProtocolEvents(), &service) == OS_EINVALPARAMS);
    handleCalls.Create = NULL;
    assert(DisplayServiceCreate(&info, &calls, &check, &handleCalls, DisplayProtocolEvents(), &service) ==
           OS_EINVALPARAMS);
    handleCalls = DisplayTestHandleCalls(&handles);
    handleCalls.Revoke = NULL;
    assert(DisplayServiceCreate(&info, &calls, &check, &handleCalls, DisplayProtocolEvents(), &service) ==
           OS_EINVALPARAMS);
    assert(service == NULL);

    // Every kind of hardware the contract names is accepted, and no other number.
    handleCalls = DisplayTestHandleCalls(&handles);
    for (uint32_t kind = 0; kind <= CTT_DISPLAYBACKEND_VIRTIO_GPU + 1U; kind++) {
        info.Backend = (enum DisplayBackendKind)kind;
        status = DisplayServiceCreate(&info, &calls, &check, &handleCalls, DisplayProtocolEvents(), &service);
        if (kind < CTT_DISPLAYBACKEND_TEST || kind > CTT_DISPLAYBACKEND_VIRTIO_GPU) {
            assert(status == OS_EINVALPARAMS && service == NULL);
            continue;
        }
        assert(status == OS_EOK && DisplayServiceDestroy(service) == OS_EOK);
        service = NULL;
    }
    info.Backend = DisplayBackendTest;

    // SetCursor and MoveCursor must be supplied together or both left NULL.
    {
        struct DisplayBackend    partialCalls;
        struct DisplayBackendOps partialOps = *calls.Ops;
        struct DisplayBackend    fullCursor = DisplayTestCursorBackendCalls(&backend);

        partialCalls = calls;
        partialCalls.Ops = &partialOps;
        partialOps.SetCursor = fullCursor.Ops->SetCursor;
        partialOps.MoveCursor = NULL;
        assert(DisplayServiceCreate(&info, &partialCalls, &check, &handleCalls, DisplayProtocolEvents(), &service) ==
               OS_EINVALPARAMS);
        assert(service == NULL);

        partialOps.SetCursor = NULL;
        partialOps.MoveCursor = fullCursor.Ops->MoveCursor;
        assert(DisplayServiceCreate(&info, &partialCalls, &check, &handleCalls, DisplayProtocolEvents(), &service) ==
               OS_EINVALPARAMS);
        assert(service == NULL);
    }

    // With both calls the same arguments make a service.
    handleCalls = DisplayTestHandleCalls(&handles);
    assert(DisplayServiceCreate(&info, &calls, &check, &handleCalls, DisplayProtocolEvents(), &service) == OS_EOK);
    assert(DisplayServiceDestroy(service) == OS_EOK);
    assert(handles.CreateCalls == 0);
}

// Stops the service, as the unload of a module does while a request waits for the
// lock. The caller of the lock holds it.
static void
__StopService(
    _In_ void* context)
{
    struct DisplayTestFixture* fixture = context;

    assert(DisplayTestLockHeld());
    assert(DisplayProtocolDetach(fixture->Server) == OS_EOK);
    assert(DisplayServiceDestroy(fixture->Service) == OS_EOK);
    fixture->Service = NULL;
}

/**
 * A request waits for the module lock while the module stops the service. When it gets
 * the lock the service is gone, and the request is refused without a look at it. So are
 * the requests that come later, and none of them is worth a line in the log.
 */
static void
__TestStopWhileRequestWaits(void)
{
    struct DisplayTestFixture      fixture;
    struct DisplayTestPeer         peer;
    struct ctt_displaysessionref   session;
    struct ctt_displayoutputinfo   output;
    struct ctt_displayobjectref    image = { 0 };
    struct DisplayControlCheck     check = DisplayTestControlCheck(&fixture.Control);
    struct DisplaySessionHandleOps handleCalls = DisplayTestHandleCalls(&fixture.Handles);
    struct DisplayBackend          calls = DisplayTestBackendCalls(&fixture.Backend);
    struct DisplayDeviceInfo       info = DisplayTestDeviceInfo();

    DisplayTestStart(&fixture, "stop-waits");
    DisplayTestConnect(&fixture, &peer);
    assert(DisplayTestOpen(&fixture, &peer, DISPLAY_COMMON_VERSION, 0, &session) == OS_EOK);
    g_displayTestLock.OnTake = __StopService;
    g_displayTestLock.OnTakeContext = &fixture;
    assert(DisplayTestGetOutput(&fixture, &peer, &session, 0, &output) == OS_ENOENT);
    assert(output.ModeCount == 0 && fixture.Service == NULL);

    DisplayTestUpdateRows(&fixture, &peer, &session, &image, 0, 1);
    assert(DisplayTestGetOutput(&fixture, &peer, &session, 0, &output) == OS_ENOENT);
    assert(g_displayTestErrors == 0 && g_displayTestWarnings == 0);

    // The same server can serve the contract again.
    assert(DisplayServiceCreate(&info, &calls, &check, &handleCalls, DisplayProtocolEvents(), &fixture.Service) ==
           OS_EOK);
    assert(DisplayProtocolAttach(fixture.Server, fixture.Service, DisplayHostAuthenticate,
                                 &g_displayTestLock.Mutex) == OS_EOK);
    assert(DisplayTestOpen(&fixture, &peer, DISPLAY_COMMON_VERSION, 0, &session) == OS_EOK);
    usched_mtx_lock(&g_displayTestLock.Mutex);
    __StopService(&fixture);
    usched_mtx_unlock(&g_displayTestLock.Mutex);
    gracht_client_shutdown(peer.Client);
    gracht_server_request_shutdown(fixture.Server);
    (void)gracht_server_handle_event(fixture.Server, fixture.Listener, 0);
}

/**
 * The connection of a client ends, and its disconnect waits for the module lock while
 * the module stops the service. When it gets the lock there is no service to end a
 * session in, so it does nothing.
 */
static void
__TestStopWhileDisconnectWaits(void)
{
    struct DisplayTestFixture    fixture;
    struct DisplayTestPeer       peer;
    struct ctt_displaysessionref session;
    uint32_t                     errors;

    DisplayTestStart(&fixture, "stop-disconnect");
    DisplayTestConnect(&fixture, &peer);
    assert(DisplayTestOpen(&fixture, &peer, DISPLAY_COMMON_VERSION, 0, &session) == OS_EOK);
    errors = g_displayTestErrors;
    g_displayTestLock.OnTake = __StopService;
    g_displayTestLock.OnTakeContext = &fixture;
    DisplayTestDisconnect(&fixture, &peer);
    assert(fixture.Service == NULL && g_displayTestLock.OnTake == NULL);
    assert(g_displayTestErrors == errors);
    gracht_server_request_shutdown(fixture.Server);
    (void)gracht_server_handle_event(fixture.Server, fixture.Listener, 0);
}

int
main(void)
{
    struct DisplayTestFixture fixture;

    __TestInvalidService();
    __TestStopWhileRequestWaits();
    __TestStopWhileDisconnectWaits();

    DisplayTestStart(&fixture, "sessions");
    __TestControl(&fixture);
    DisplayTestStop(&fixture);

    DisplayTestStart(&fixture, "check-error");
    __TestControlCheckError(&fixture);
    DisplayTestStop(&fixture);

    DisplayTestStartWithCheck(&fixture, "capability", DisplayCapabilityControlCheck());
    __TestCapabilityControl(&fixture);
    DisplayTestStop(&fixture);
    puts("display sessions: open, control, the capability check, read-only sessions and queries passed");
    return 0;
}
