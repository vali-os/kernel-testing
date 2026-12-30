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
 * Display test fixture
 */

#include <aio.h>
#include <assert.h>
#include <os/convert/grants.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "fixture.h"
#include "lock.h"
#include "transport.h"

// Rounds the stride of the test descriptions up to the device alignment.
#define __ALIGN_UP(value, alignment) ((((value) + (alignment) - 1) / (alignment)) * (alignment))

// How long the disconnect waits for the hangup, in milliseconds.
#define __HANGUP_WAIT_MS 1000

// The connection the server accepted last.
static gracht_conn_t g_accepted;

static void
__Connected(
    _In_ gracht_conn_t endpoint)
{
    g_accepted = endpoint;
}

static void
__RecordOrder(
    _In_ struct DisplayTestEvents* events,
    _In_ char                      kind)
{
    assert(events->OrderLength < sizeof(events->Order) - 1);
    events->Order[events->OrderLength++] = kind;
    events->Order[events->OrderLength] = '\0';
}

static void
__OnPresented(
    _In_ gracht_client_t*                   client,
    _In_ void*                              context,
    _In_ const uint32_t                     output,
    _In_ const struct ctt_displayobjectref* image,
    _In_ const uint64_t                     sequence,
    _In_ const uint64_t                     time)
{
    struct DisplayTestEvents* events = context;

    (void)client;
    __RecordOrder(events, 'P');
    assert(events->PresentedCount < DISPLAY_TEST_EVENTS);
    events->Presented[events->PresentedCount++] = (struct DisplayTestPresented) {
        .Output = output,
        .Image = *image,
        .Sequence = sequence,
        .Time = time
    };
}

static void
__OnReleased(
    _In_ gracht_client_t*                   client,
    _In_ void*                              context,
    _In_ const struct ctt_displayobjectref* image)
{
    struct DisplayTestEvents* events = context;

    (void)client;
    __RecordOrder(events, 'R');
    assert(events->ReleasedCount < DISPLAY_TEST_EVENTS);
    events->Released[events->ReleasedCount++] = *image;
}

static void
__OnOutputChanged(
    _In_ gracht_client_t*                  client,
    _In_ void*                             context,
    _In_ const uint32_t                    output,
    _In_ const enum ctt_displayoutputstate state)
{
    struct DisplayTestEvents* events = context;

    (void)client;
    __RecordOrder(events, 'C');
    assert(events->ChangedCount < DISPLAY_TEST_EVENTS);
    events->Changed[events->ChangedCount++] = (struct DisplayTestChanged) {
        .Output = output,
        .State = state
    };
}

static void
__OnRenderSourceReady(
    _In_ gracht_client_t*                   client,
    _In_ void*                              context,
    _In_ const struct ctt_displayobjectref* image,
    _In_ const oserr_t                      status)
{
    struct DisplayTestEvents* events = context;

    (void)client;
    __RecordOrder(events, 'S');
    assert(events->ReadyCount < DISPLAY_TEST_EVENTS);
    events->Ready[events->ReadyCount++] = (struct DisplayTestSourceReady) {
        .Image = *image,
        .Status = status
    };
}

static const struct ctt_display_client_events g_events = {
    .presented           = __OnPresented,
    .released            = __OnReleased,
    .output_changed      = __OnOutputChanged,
    .render_source_ready = __OnRenderSourceReady
};

void
DisplayTestStart(
    _Out_ struct DisplayTestFixture* fixture,
    _In_  const char*                suite)
{
    struct DisplayDeviceInfo info = DisplayTestDeviceInfo();

    DisplayTestStartWith(fixture, suite, &info);
}

// Which optional calls the test backend has.
enum __OptionalCalls {
    __WithRenderCalls,
    __WithoutRenderCalls,
    __WithUpdateRows,
    __WithCursorCalls
};

// Creates the service with these limits and this control check, and serves
// it. The fixture is cleared first, so a check whose context lies in the
// fixture keeps a valid context.
static void
__Start(
    _Out_ struct DisplayTestFixture*        fixture,
    _In_  const char*                       suite,
    _In_  const struct DisplayDeviceInfo*   info,
    _In_  const struct DisplayControlCheck* control,
    _In_  enum __OptionalCalls              calls)
{
    struct DisplayBackend          backend;
    struct DisplaySessionHandleOps handles;

    memset(fixture, 0, sizeof(*fixture));
    DisplayTestLockReset();
    g_displayTestErrors = 0;
    g_displayTestWarnings = 0;
    DisplayHostSetCapabilities(0, 0);
    DisplayTestBackendInitialize(&fixture->Backend);
    backend = DisplayTestBackendCalls(&fixture->Backend);
    if (calls == __WithoutRenderCalls) {
        backend.RenderSources = NULL;
    } else if (calls == __WithUpdateRows) {
        backend = DisplayTestCopyingBackendCalls(&fixture->Backend);
    } else if (calls == __WithCursorCalls) {
        backend = DisplayTestCursorBackendCalls(&fixture->Backend);
    }
    handles = DisplayTestHandleCalls(&fixture->Handles);
    snprintf(fixture->Name, sizeof(fixture->Name), "vali-display-%s-%ld", suite, (long)getpid());
    assert(DisplayServiceCreate(info, &backend, control, &handles, DisplayProtocolEvents(), &fixture->Service) ==
           OS_EOK);
    fixture->Backend.Service = fixture->Service;
    fixture->Server = DisplayHostListen(fixture->Name, __Connected, &fixture->Listener);
    assert(DisplayProtocolAttach(fixture->Server, fixture->Service, DisplayHostAuthenticate, NULL) ==
           OS_EINVALPARAMS);
    assert(DisplayProtocolAttach(fixture->Server, fixture->Service, DisplayHostAuthenticate,
                                 &g_displayTestLock.Mutex) == OS_EOK);
}

void
DisplayTestStartWith(
    _Out_ struct DisplayTestFixture*      fixture,
    _In_  const char*                     suite,
    _In_  const struct DisplayDeviceInfo* info)
{
    struct DisplayControlCheck control = DisplayTestControlCheck(&fixture->Control);

    __Start(fixture, suite, info, &control, __WithRenderCalls);
}

void
DisplayTestStartWithoutRender(
    _Out_ struct DisplayTestFixture* fixture,
    _In_  const char*                suite)
{
    struct DisplayControlCheck control = DisplayTestControlCheck(&fixture->Control);
    struct DisplayDeviceInfo   info = DisplayTestDeviceInfo();

    __Start(fixture, suite, &info, &control, __WithoutRenderCalls);
}

void
DisplayTestStartCopying(
    _Out_ struct DisplayTestFixture*      fixture,
    _In_  const char*                     suite,
    _In_  const struct DisplayDeviceInfo* info)
{
    struct DisplayControlCheck control = DisplayTestControlCheck(&fixture->Control);

    __Start(fixture, suite, info, &control, __WithUpdateRows);
}

void
DisplayTestStartWithCursor(
    _Out_ struct DisplayTestFixture* fixture,
    _In_  const char*                suite)
{
    struct DisplayControlCheck control = DisplayTestControlCheck(&fixture->Control);
    struct DisplayDeviceInfo   info = DisplayTestDeviceInfo();

    __Start(fixture, suite, &info, &control, __WithCursorCalls);
}

void
DisplayTestStartWithCheck(
    _Out_ struct DisplayTestFixture*        fixture,
    _In_  const char*                       suite,
    _In_  const struct DisplayControlCheck* control)
{
    struct DisplayDeviceInfo info = DisplayTestDeviceInfo();

    __Start(fixture, suite, &info, control, __WithRenderCalls);
}

void
DisplayTestStop(
    _In_ struct DisplayTestFixture* fixture)
{
    oserr_t  status;
    uint32_t output;
    uint32_t taken;

    assert(DisplayProtocolDetach(fixture->Server) == OS_EOK);
    status = DisplayServiceDestroy(fixture->Service);
    while (status == OS_EBUSY) {
        // Scanout still reads images. Let the hardware take the newest list
        // of each output, which turns the output off. A service that stays
        // busy with nothing left to take would loop forever, so that fails.
        taken = 0;
        for (output = 0; output < DISPLAY_TEST_OUTPUTS; output++) {
            if (fixture->Backend.Hardware[output].ListCount > 1) {
                DisplayTestTakeNewest(fixture, output, 0);
                taken++;
            }
        }
        assert(taken != 0);
        status = DisplayServiceDestroy(fixture->Service);
    }
    assert(status == OS_EOK);
    assert(DisplayTestLiveStorages(&fixture->Backend) == 0);
    assert(DisplayTestLiveSources(&fixture->Backend) == 0);
    DisplayTestCheckStorages(&fixture->Backend);
    DisplayTestCheckHandles(&fixture->Handles);
    gracht_server_request_shutdown(fixture->Server);
    (void)gracht_server_handle_event(fixture->Server, fixture->Listener, 0);
}

void
DisplayTestConnect(
    _In_  struct DisplayTestFixture* fixture,
    _Out_ struct DisplayTestPeer*    peer)
{
    memset(peer, 0, sizeof(*peer));
    peer->Client = DisplayHostConnect(fixture->Name, &peer->Events);
    assert(ctt_display_client_register(peer->Client, &g_events) == 0);
    assert(gracht_server_handle_event(fixture->Server, fixture->Listener, 0) == 0);
    peer->Endpoint = g_accepted;
}

void
DisplayTestDisconnect(
    _In_ struct DisplayTestFixture* fixture,
    _In_ struct DisplayTestPeer*    peer)
{
    gracht_aio_event_t events[8];
    bool               disconnected = false;
    int                count;
    int                i;

    gracht_client_shutdown(peer->Client);
    peer->Client = NULL;

    // Reading an empty stream alone does not deliver the hangup. Wait for
    // the epoll flags, as the server loop of a module does.
    while (!disconnected) {
        count = epoll_wait(gracht_server_get_aio_handle(fixture->Server), events, 8, __HANGUP_WAIT_MS);
        assert(count > 0);
        for (i = 0; i < count; i++) {
            if (events[i].data.fd == peer->Endpoint && (events[i].events & GRACHT_AIO_EVENT_DISCONNECT)) {
                disconnected = true;
            }
            g_displayTestLock.Serving = DisplayTestServingRequest;
            assert(gracht_server_handle_event(fixture->Server, events[i].data.fd, events[i].events) == 0);
            g_displayTestLock.Serving = DisplayTestIdle;
        }
    }

    assert(!DisplayTestLockHeld());
}

void
DisplayTestPumpEvents(
    _In_ struct DisplayTestPeer* peer)
{
    while (gracht_client_wait_message(peer->Client, NULL, 0) == 0) {
    }
}

uint64_t
DisplayTestTakeNewest(
    _In_ struct DisplayTestFixture* fixture,
    _In_ uint32_t                   output,
    _In_ uint64_t                   time)
{
    const struct DisplayTestList* newest;
    uint64_t                      sequence;

    newest = DisplayTestBackendNewest(&fixture->Backend, output);
    assert(newest != NULL);
    sequence = newest->Sequence;
    DisplayTestBackendTake(&fixture->Backend, output, sequence);
    assert(DisplayServiceListTaken(fixture->Service, output, sequence, time) == OS_EOK);
    return sequence;
}

struct ctt_displayimagedescription
DisplayTestDescription(
    _In_ uint32_t width,
    _In_ uint32_t height)
{
    struct ctt_displayimagedescription description = {
        .Format = CTT_DISPLAYFORMAT_XRGB8888,
        .Layout = CTT_DISPLAYLAYOUT_LINEAR,
        .Width = width,
        .Height = height,
        .Stride = __ALIGN_UP(width * DISPLAY_BYTES_PER_PIXEL, DISPLAY_TEST_STRIDE_ALIGNMENT),
        .Offset = 0
    };
    return description;
}

struct ctt_displaystate
DisplayTestShowState(
    _In_ uint32_t                           mode,
    _In_ const struct ctt_displayobjectref* image)
{
    struct ctt_displaystate state = {
        .Kind = CTT_DISPLAYSTATEKIND_IMAGE,
        .Mode = mode,
        .ListNumber = DISPLAY_TEST_LIST_NUMBER(0),
        .Image = *image
    };
    return state;
}

struct ctt_displaystate
DisplayTestOffState(void)
{
    struct ctt_displaystate state = {
        .Kind = CTT_DISPLAYSTATEKIND_OFF
    };
    return state;
}

/**
 * @brief Lets the server handle the one request the client sent. The request
 * takes the module lock once and releases it.
 */
static void
__Serve(
    _In_ struct DisplayTestFixture* fixture,
    _In_ struct DisplayTestPeer*    peer)
{
    // A request after the detach finds no lock to take.
    uint32_t taken = g_displayTestLock.Taken + (fixture->Service != NULL ? 1U : 0U);

    g_displayTestLock.Serving = DisplayTestServingRequest;
    assert(gracht_server_handle_event(fixture->Server, peer->Endpoint, 0) == 0);
    g_displayTestLock.Serving = DisplayTestIdle;
    assert(g_displayTestLock.Taken == taken && !DisplayTestLockHeld());
}

/**
 * @brief Lets the server handle the one request the client sent, and waits
 * for its answer.
 */
static void
__Exchange(
    _In_    struct DisplayTestFixture*     fixture,
    _In_    struct DisplayTestPeer*        peer,
    _InOut_ struct gracht_message_context* call)
{
    __Serve(fixture, peer);
    assert(gracht_client_await(peer->Client, call, GRACHT_AWAIT_ALL) == 0);
}

oserr_t
DisplayTestGetDevice(
    _In_  struct DisplayTestFixture*    fixture,
    _In_  struct DisplayTestPeer*       peer,
    _In_  uint32_t                      index,
    _Out_ struct ctt_displaydeviceinfo* infoOut)
{
    struct gracht_message_context call = { 0 };
    oserr_t                       status;

    assert(ctt_display_get_device(peer->Client, &call, index) == 0);
    __Exchange(fixture, peer, &call);
    assert(ctt_display_get_device_result(peer->Client, &call, &status, infoOut) == 0);
    return status;
}

oserr_t
DisplayTestOpen(
    _In_  struct DisplayTestFixture*    fixture,
    _In_  struct DisplayTestPeer*       peer,
    _In_  uint32_t                      version,
    _In_  uint32_t                      flags,
    _Out_ struct ctt_displaysessionref* sessionOut)
{
    struct gracht_message_context call = { 0 };
    struct sys_grant_token        token;
    oserr_t                       status;

    assert(ctt_display_open(peer->Client, &call, DISPLAY_TEST_DEVICE_ID, version, flags) == 0);
    __Exchange(fixture, peer, &call);
    assert(ctt_display_open_result(peer->Client, &call, &status, sessionOut, &token) == 0);
    if (status == OS_EOK) {
        peer->SessionToken = token;
    } else {
        assert(token.export_id == 0 && token.version == 0);
    }
    return status;
}

oserr_t
DisplayTestImportSessionToken(
    _In_ struct DisplayTestFixture* fixture,
    _In_ struct DisplayTestPeer*    peer)
{
    GrantToken_t token;
    uuid_t       resource;
    oserr_t      status;

    assert(__FromSysGrantToken(&peer->SessionToken, &token) == OS_EOK);
    status = DisplayTestHandleImport(&fixture->Handles, &token, (uint64_t)getpid(), &resource);
    if (status == OS_EOK) {
        peer->SessionHandle = resource;
    }
    return status;
}

oserr_t
DisplayTestCloseSessionHandle(
    _In_ struct DisplayTestFixture* fixture,
    _In_ struct DisplayTestPeer*    peer)
{
    uuid_t reported;

    DisplayTestHandleRelease(&fixture->Handles, peer->SessionHandle);
    assert(DisplayTestNextReported(&fixture->Handles, &reported));
    assert(reported == peer->SessionHandle);
    assert(!DisplayTestNextReported(&fixture->Handles, &reported));
    return DisplayServiceSessionHandleClosed(fixture->Service, reported);
}

uint32_t
DisplayTestDeliverReported(
    _In_ struct DisplayTestFixture* fixture,
    _In_ oserr_t                    expected)
{
    uuid_t   reported;
    uint32_t count = 0;

    while (DisplayTestNextReported(&fixture->Handles, &reported)) {
        assert(DisplayServiceSessionHandleClosed(fixture->Service, reported) == expected);
        count++;
    }
    return count;
}

oserr_t
DisplayTestClose(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session)
{
    struct gracht_message_context call = { 0 };
    oserr_t                       status;

    assert(ctt_display_close(peer->Client, &call, session) == 0);
    __Exchange(fixture, peer, &call);
    assert(ctt_display_close_result(peer->Client, &call, &status) == 0);
    return status;
}

oserr_t
DisplayTestGetOutput(
    _In_  struct DisplayTestFixture*          fixture,
    _In_  struct DisplayTestPeer*             peer,
    _In_  const struct ctt_displaysessionref* session,
    _In_  uint32_t                            index,
    _Out_ struct ctt_displayoutputinfo*       infoOut)
{
    struct gracht_message_context call = { 0 };
    oserr_t                       status;

    assert(ctt_display_get_output(peer->Client, &call, session, index) == 0);
    __Exchange(fixture, peer, &call);
    assert(ctt_display_get_output_result(peer->Client, &call, &status, infoOut) == 0);
    return status;
}

oserr_t
DisplayTestGetMode(
    _In_  struct DisplayTestFixture*          fixture,
    _In_  struct DisplayTestPeer*             peer,
    _In_  const struct ctt_displaysessionref* session,
    _In_  uint32_t                            output,
    _In_  uint32_t                            index,
    _Out_ struct ctt_displaymode*             modeOut)
{
    struct gracht_message_context call = { 0 };
    oserr_t                       status;

    assert(ctt_display_get_mode(peer->Client, &call, session, output, index) == 0);
    __Exchange(fixture, peer, &call);
    assert(ctt_display_get_mode_result(peer->Client, &call, &status, modeOut) == 0);
    return status;
}

oserr_t
DisplayTestCreateImage(
    _In_  struct DisplayTestFixture*                fixture,
    _In_  struct DisplayTestPeer*                   peer,
    _In_  const struct ctt_displaysessionref*       session,
    _In_  uint64_t                                  creationId,
    _In_  const struct ctt_displayimagedescription* description,
    _Out_ struct ctt_displayobjectref*              imageOut,
    _Out_ struct sys_grant_token*                   tokenOut,
    _Out_ uint64_t*                                 sizeOut)
{
    struct gracht_message_context call = { 0 };
    oserr_t                       status;

    assert(ctt_display_create_image(peer->Client, &call, session, creationId, description) == 0);
    __Exchange(fixture, peer, &call);
    assert(ctt_display_create_image_result(peer->Client, &call, &status, imageOut, tokenOut, sizeOut) == 0);
    return status;
}

oserr_t
DisplayTestReleaseImage(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session,
    _In_ const struct ctt_displayobjectref*  image)
{
    struct gracht_message_context call = { 0 };
    oserr_t                       status;

    assert(ctt_display_release_image(peer->Client, &call, session, image) == 0);
    __Exchange(fixture, peer, &call);
    assert(ctt_display_release_image_result(peer->Client, &call, &status) == 0);
    return status;
}

oserr_t
DisplayTestShareImage(
    _In_  struct DisplayTestFixture*          fixture,
    _In_  struct DisplayTestPeer*             peer,
    _In_  const struct ctt_displaysessionref* session,
    _In_  const struct ctt_displayobjectref*  image,
    _Out_ struct sys_grant_token*             tokenOut)
{
    struct gracht_message_context call = { 0 };
    oserr_t                       status;

    assert(ctt_display_share_image(peer->Client, &call, session, image) == 0);
    __Exchange(fixture, peer, &call);
    assert(ctt_display_share_image_result(peer->Client, &call, &status, tokenOut) == 0);
    return status;
}

oserr_t
DisplayTestCheckState(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session,
    _In_ uint32_t                            output,
    _In_ const struct ctt_displaystate*      state)
{
    struct gracht_message_context call = { 0 };
    oserr_t                       status;

    assert(ctt_display_check_state(peer->Client, &call, session, output, state) == 0);
    __Exchange(fixture, peer, &call);
    assert(ctt_display_check_state_result(peer->Client, &call, &status) == 0);
    return status;
}

oserr_t
DisplayTestApplyState(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session,
    _In_ uint32_t                            output,
    _In_ const struct ctt_displaystate*      state)
{
    struct gracht_message_context call = { 0 };
    oserr_t                       status;

    assert(ctt_display_apply_state(peer->Client, &call, session, output, state) == 0);
    __Exchange(fixture, peer, &call);
    assert(ctt_display_apply_state_result(peer->Client, &call, &status) == 0);
    return status;
}

oserr_t
DisplayTestPresent(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session,
    _In_ uint32_t                            output,
    _In_ const struct ctt_displayobjectref*  image,
    _In_ uint64_t                            requestId)
{
    struct gracht_message_context call = { 0 };
    oserr_t                       status;

    assert(ctt_display_present(peer->Client, &call, session, output, image, requestId) == 0);
    __Exchange(fixture, peer, &call);
    assert(ctt_display_present_result(peer->Client, &call, &status) == 0);
    return status;
}

oserr_t
DisplayTestAttachRenderSource(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session,
    _In_ const struct ctt_displayobjectref*  image,
    _In_ uuid_t                              graphicsDeviceId)
{
    struct gracht_message_context call = { 0 };
    oserr_t                       status;

    assert(ctt_display_attach_render_source(peer->Client, &call, session, image, graphicsDeviceId) == 0);
    __Exchange(fixture, peer, &call);
    assert(ctt_display_attach_render_source_result(peer->Client, &call, &status) == 0);
    return status;
}

oserr_t
DisplayTestPresentRendered(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session,
    _In_ uint32_t                            output,
    _In_ const struct ctt_displayobjectref*  image,
    _In_ uint64_t                            requestId,
    _In_ uint64_t                            renderPoint)
{
    struct gracht_message_context call = { 0 };
    oserr_t                       status;

    assert(ctt_display_present_rendered(peer->Client, &call, session, output, image, requestId, renderPoint) == 0);
    __Exchange(fixture, peer, &call);
    assert(ctt_display_present_rendered_result(peer->Client, &call, &status) == 0);
    return status;
}

void
DisplayTestUpdateRows(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session,
    _In_ const struct ctt_displayobjectref*  image,
    _In_ uint32_t                            firstRow,
    _In_ uint32_t                            rowCount)
{
    struct gracht_message_context call = { 0 };

    assert(ctt_display_update_rows(peer->Client, &call, session, image, firstRow, rowCount) == 0);
    __Serve(fixture, peer);
}

oserr_t
DisplayTestSetCursor(
    _In_ struct DisplayTestFixture*           fixture,
    _In_ struct DisplayTestPeer*              peer,
    _In_ const struct ctt_displaysessionref*  session,
    _In_ uint32_t                             output,
    _In_ const struct ctt_displaycursorstate* cursor)
{
    struct gracht_message_context call = { 0 };
    oserr_t                       status;

    assert(ctt_display_set_cursor(peer->Client, &call, session, output, cursor) == 0);
    __Exchange(fixture, peer, &call);
    assert(ctt_display_set_cursor_result(peer->Client, &call, &status) == 0);
    return status;
}

oserr_t
DisplayTestMoveCursor(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session,
    _In_ uint32_t                            output,
    _In_ int32_t                             x,
    _In_ int32_t                             y)
{
    struct gracht_message_context call = { 0 };
    oserr_t                       status;

    assert(ctt_display_move_cursor(peer->Client, &call, session, output, x, y) == 0);
    __Exchange(fixture, peer, &call);
    assert(ctt_display_move_cursor_result(peer->Client, &call, &status) == 0);
    return status;
}

struct ctt_displayobjectref
DisplayTestMakeImage(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session,
    _In_ uint64_t                            creationId)
{
    struct ctt_displayimagedescription description = DisplayTestDescription(64, 32);
    struct ctt_displayobjectref        image;
    struct sys_grant_token             token;
    uint64_t                           size;

    assert(DisplayTestCreateImage(fixture, peer, session, creationId, &description,
                                  &image, &token, &size) == OS_EOK);
    return image;
}

bool
DisplayTestSameImage(
    _In_ const struct ctt_displayobjectref* left,
    _In_ const struct ctt_displayobjectref* right)
{
    return left->Slot == right->Slot && left->Generation == right->Generation && left->Type == right->Type;
}
