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
 * Display session handles test
 * - The session handle of docs/display-session-end-design.md, stages 1 and
 *   E2/E3: the token in the reply of open, the token of a repeated open, a
 *   closed handle that ends its session as a disconnect does, an ID that
 *   names no session, an ID for a session that is closing, the revoke of
 *   close, and a failed Create, revoke or encoding.
 * - The handles and the kernel behind them are the fakes of handles.c. The
 *   test plays the module's cleanup job: it gives each reported ID to
 *   DisplayServiceSessionHandleClosed.
 * - The cases of a held present and of an attach that runs are in
 *   renders_test.c, next to the other ends of a held present.
 */

#include <assert.h>
#include <os/convert/grants.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "fixture.h"

/**
 * @brief Shows an image on output 0 and lets the hardware take the list.
 */
static void
__Show(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session,
    _In_ const struct ctt_displayobjectref*  image)
{
    struct ctt_displaystate state = DisplayTestShowState(0, image);

    assert(DisplayTestApplyState(fixture, peer, session, 0, &state) == OS_EOK);
    DisplayTestTakeNewest(fixture, 0, 0);
}

/**
 * Every open makes one handle with a token that only the caller's group can
 * import, once. A repeated open makes none and returns the same token.
 */
static void
__TestOpenGivesHandle(void)
{
    struct DisplayTestFixture    fixture;
    struct DisplayTestPeer       peer;
    struct DisplayTestPeer       reader;
    struct ctt_displaysessionref session;
    struct ctt_displaysessionref again;
    struct ctt_displaysessionref readerSession;
    struct sys_grant_token       first;
    struct DisplayTestHandle*    handle;
    GrantToken_t                 token;
    uuid_t                       resource;

    DisplayTestStart(&fixture, "handles-open");
    DisplayTestConnect(&fixture, &peer);
    DisplayTestConnect(&fixture, &reader);
    assert(DisplayTestOpen(&fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EOK);
    assert(fixture.Handles.CreateCalls == 1 && fixture.Handles.LastPrincipal == (uint64_t)getpid());

    // The reply carries the token the module made, as it made it.
    handle = &fixture.Handles.Handles[0];
    assert(__FromSysGrantToken(&peer.SessionToken, &token) == OS_EOK);
    assert(token.ExportGlobalHandleID == handle->Handle.Token.ExportGlobalHandleID);
    assert(token.Options.ResourceType == GrantTokenResourceTypeProvider);
    assert(token.Options.TargetType == GrantTokenTargetTypeSpecific);
    assert(token.Options.TargetGlobalHandleID == (uuid_t)getpid());
    assert(token.Options.Flags == GrantTokenFlagsSingleUse);
    assert(memcmp(token.Secret, handle->Handle.Token.Secret, sizeof(token.Secret)) == 0);

    // A repeat before the import returns the same token and makes nothing.
    first = peer.SessionToken;
    assert(DisplayTestOpen(&fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &again) == OS_EOK);
    assert(again.Slot == session.Slot && again.Generation == session.Generation);
    assert(memcmp(&peer.SessionToken, &first, sizeof(first)) == 0);
    assert(fixture.Handles.CreateCalls == 1);

    // Another group cannot import it. The client can, once. A repeat after
    // the import still returns the token, whose second import fails and
    // leaves the handle as it is.
    assert(DisplayTestHandleImport(&fixture.Handles, &token, (uint64_t)getpid() + 1, &resource) ==
           OS_EPERMISSIONS);
    assert(DisplayTestImportSessionToken(&fixture, &peer) == OS_EOK);
    assert(peer.SessionHandle == handle->Handle.ResourceId && handle->References == 1);
    assert(DisplayTestOpen(&fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &again) == OS_EOK);
    assert(memcmp(&peer.SessionToken, &first, sizeof(first)) == 0);
    assert(DisplayTestImportSessionToken(&fixture, &peer) == OS_ECANCELLED);
    assert(handle->References == 1 && handle->Resource == DisplayTestResourceLive);
    assert(fixture.Handles.CreateCalls == 1);

    // A refused open makes no handle. A read-only session gets its own.
    assert(DisplayTestOpen(&fixture, &reader, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &readerSession) ==
           OS_EBUSY);
    assert(DisplayTestOpen(&fixture, &reader, DISPLAY_COMMON_VERSION + 1, 0, &readerSession) == OS_ENOTSUPPORTED);
    assert(fixture.Handles.CreateCalls == 1);
    assert(DisplayTestOpen(&fixture, &reader, DISPLAY_COMMON_VERSION, 0, &readerSession) == OS_EOK);
    assert(fixture.Handles.CreateCalls == 2);
    assert(reader.SessionToken.export_id == fixture.Handles.Handles[1].Handle.Token.ExportGlobalHandleID);
    assert(reader.SessionToken.export_id != first.export_id);

    // Versions 1 and 2 get a handle as well.
    assert(DisplayTestClose(&fixture, &reader, &readerSession) == OS_EOK);
    assert(DisplayTestOpen(&fixture, &reader, DISPLAY_FIRST_VERSION, 0, &readerSession) == OS_EOK);
    assert(fixture.Handles.CreateCalls == 3 && reader.SessionToken.export_id != 0);
    assert(DisplayTestClose(&fixture, &reader, &readerSession) == OS_EOK);
    assert(DisplayTestOpen(&fixture, &reader, DISPLAY_RENDER_WAIT_VERSION, 0, &readerSession) == OS_EOK);
    assert(fixture.Handles.CreateCalls == 4 && reader.SessionToken.export_id != 0);

    // The two closes revoked tokens that were never imported, so the kernel
    // reported their resources. Those name no session.
    assert(DisplayTestDeliverReported(&fixture, OS_ENOENT) == 2);

    // The client closes its session first, then its handle. The ID names no
    // session any more, which is no error.
    assert(DisplayTestClose(&fixture, &peer, &session) == OS_EOK);
    assert(DisplayTestCloseSessionHandle(&fixture, &peer) == OS_ENOENT);
    DisplayTestDisconnect(&fixture, &peer);
    DisplayTestDisconnect(&fixture, &reader);
    DisplayTestStop(&fixture);
    assert(g_displayTestErrors == 0 && g_displayTestWarnings == 0);
}

/**
 * A closed handle ends a control session as a disconnect does: the output
 * goes off, the images are released, the token is revoked, the client gets
 * no event, and another client can take control at once.
 */
static void
__TestClosedHandleEndsSession(void)
{
    struct DisplayTestFixture    fixture;
    struct DisplayTestPeer       peer;
    struct DisplayTestPeer       next;
    struct ctt_displaysessionref session;
    struct ctt_displaysessionref nextSession;
    struct ctt_displayobjectref  image;
    struct ctt_displayobjectref  spare;
    struct ctt_displayoutputinfo output;
    struct DisplayTestHandle*    handle;
    uint32_t                     storage;
    uint32_t                     applyCalls;

    DisplayTestStart(&fixture, "handles-end");
    DisplayTestConnect(&fixture, &peer);
    DisplayTestConnect(&fixture, &next);
    assert(DisplayTestOpen(&fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EOK);
    assert(DisplayTestImportSessionToken(&fixture, &peer) == OS_EOK);
    handle = DisplayTestFindHandle(&fixture.Handles, peer.SessionHandle);
    image = DisplayTestMakeImage(&fixture, &peer, &session, 1);
    spare = DisplayTestMakeImage(&fixture, &peer, &session, 2);
    storage = fixture.Backend.StorageCount - 2;
    __Show(&fixture, &peer, &session, &image);
    DisplayTestPumpEvents(&peer);
    peer.Events = (struct DisplayTestEvents) { 0 };

    // The other client cannot take control while the session lives.
    assert(DisplayTestOpen(&fixture, &next, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &nextSession) == OS_EBUSY);

    applyCalls = fixture.Backend.ApplyCalls;
    assert(DisplayTestCloseSessionHandle(&fixture, &peer) == OS_EOK);
    assert(fixture.Backend.ApplyCalls == applyCalls + 1);
    assert(DisplayTestBackendNewest(&fixture.Backend, 0)->Storage == NULL);
    assert(fixture.Backend.Storages[storage].State == DisplayTestStorageLive);
    assert(fixture.Backend.Storages[storage + 1].State == DisplayTestStorageFreed);
    assert(handle->RevokeCalls == 1 && handle->Token == DisplayTestTokenFreed);

    // The session is gone for its client, which hears nothing of it.
    assert(DisplayTestGetOutput(&fixture, &peer, &session, 0, &output) == OS_ENOENT);
    assert(DisplayTestReleaseImage(&fixture, &peer, &session, &spare) == OS_ENOENT);
    assert(DisplayTestClose(&fixture, &peer, &session) == OS_ENOENT);
    DisplayTestPumpEvents(&peer);
    assert(peer.Events.OrderLength == 0);

    // The ID comes only once. A second report would find nothing, also
    // while the slot still drains the shown image.
    assert(DisplayServiceSessionHandleClosed(fixture.Service, handle->Handle.ResourceId) == OS_ENOENT);
    assert(handle->RevokeCalls == 1);

    // Control is free at once. The shown image is freed when the hardware
    // takes the list that turned the output off, as after a disconnect.
    assert(DisplayTestOpen(&fixture, &next, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &nextSession) == OS_EOK);
    DisplayTestTakeNewest(&fixture, 0, 0);
    assert(fixture.Backend.Storages[storage].State == DisplayTestStorageFreed);
    assert(fixture.Backend.Storages[storage].DestroyCalls == 1);
    assert(DisplayTestClose(&fixture, &next, &nextSession) == OS_EOK);
    DisplayTestDisconnect(&fixture, &peer);
    DisplayTestDisconnect(&fixture, &next);
    DisplayTestStop(&fixture);
    assert(g_displayTestErrors == 0);
}

/**
 * A closed handle ends only its own session. An ID of no session, also the
 * ID of a session that ended before, changes nothing and logs nothing.
 */
static void
__TestOtherSessionsStay(void)
{
    struct DisplayTestFixture    fixture;
    struct DisplayTestPeer       reader;
    struct DisplayTestPeer       owner;
    struct ctt_displaysessionref readerSession;
    struct ctt_displaysessionref ownerSession;
    struct ctt_displayoutputinfo output;
    struct ctt_displayobjectref  image;
    uint32_t                     applyCalls;

    DisplayTestStart(&fixture, "handles-other");
    DisplayTestConnect(&fixture, &reader);
    DisplayTestConnect(&fixture, &owner);
    assert(DisplayTestOpen(&fixture, &reader, DISPLAY_COMMON_VERSION, 0, &readerSession) == OS_EOK);
    assert(DisplayTestImportSessionToken(&fixture, &reader) == OS_EOK);
    assert(DisplayTestOpen(&fixture, &owner, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &ownerSession) == OS_EOK);
    assert(DisplayTestImportSessionToken(&fixture, &owner) == OS_EOK);
    image = DisplayTestMakeImage(&fixture, &owner, &ownerSession, 1);
    __Show(&fixture, &owner, &ownerSession, &image);

    // IDs of no session.
    applyCalls = fixture.Backend.ApplyCalls;
    assert(DisplayServiceSessionHandleClosed(fixture.Service, 1) == OS_ENOENT);
    assert(DisplayServiceSessionHandleClosed(fixture.Service, UUID_INVALID) == OS_ENOENT);
    assert(DisplayServiceSessionHandleClosed(fixture.Service, DISPLAY_TEST_RESOURCE_BASE + 99) == OS_ENOENT);
    assert(fixture.Backend.ApplyCalls == applyCalls);
    assert(DisplayTestGetOutput(&fixture, &owner, &ownerSession, 0, &output) == OS_EOK);

    // The read-only session ends. The control session and its output stay.
    assert(DisplayTestCloseSessionHandle(&fixture, &reader) == OS_EOK);
    assert(DisplayTestGetOutput(&fixture, &reader, &readerSession, 0, &output) == OS_ENOENT);
    assert(DisplayTestGetOutput(&fixture, &owner, &ownerSession, 0, &output) == OS_EOK);
    assert(fixture.Backend.ApplyCalls == applyCalls);
    assert(DisplayTestBackendNewest(&fixture.Backend, 0)->Storage != NULL);

    // The reader opens again and gets a new handle. The ID of its old one
    // must not reach the new session.
    assert(DisplayTestOpen(&fixture, &reader, DISPLAY_COMMON_VERSION, 0, &readerSession) == OS_EOK);
    assert(DisplayServiceSessionHandleClosed(fixture.Service, DISPLAY_TEST_RESOURCE_BASE) == OS_ENOENT);
    assert(DisplayTestGetOutput(&fixture, &reader, &readerSession, 0, &output) == OS_EOK);

    assert(DisplayTestClose(&fixture, &reader, &readerSession) == OS_EOK);
    assert(DisplayTestDeliverReported(&fixture, OS_ENOENT) == 1);
    assert(DisplayTestClose(&fixture, &owner, &ownerSession) == OS_EOK);
    DisplayTestTakeNewest(&fixture, 0, 0);
    assert(DisplayTestCloseSessionHandle(&fixture, &owner) == OS_ENOENT);
    DisplayTestDisconnect(&fixture, &reader);
    DisplayTestDisconnect(&fixture, &owner);
    DisplayTestStop(&fixture);
    assert(g_displayTestErrors == 0 && g_displayTestWarnings == 0);
}

/**
 * A session that is closing, because its output could not be turned off,
 * gets the ID of its handle. The ID tries the close again as collect would:
 * on failure the session stays closing with its generation and control, on
 * success it ends. Nothing opens it again.
 */
static void
__TestClosingSession(void)
{
    struct DisplayTestFixture    fixture;
    struct DisplayTestPeer       peer;
    struct DisplayTestPeer       next;
    struct ctt_displaysessionref session;
    struct ctt_displaysessionref nextSession;
    struct ctt_displayobjectref  image;
    struct ctt_displayoutputinfo output;
    struct DisplayTestHandle*    handle;
    uint32_t                     storage;
    uint32_t                     errors;

    DisplayTestStart(&fixture, "handles-closing");
    DisplayTestConnect(&fixture, &peer);
    DisplayTestConnect(&fixture, &next);
    assert(DisplayTestOpen(&fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EOK);
    assert(DisplayTestImportSessionToken(&fixture, &peer) == OS_EOK);
    handle = DisplayTestFindHandle(&fixture.Handles, peer.SessionHandle);
    image = DisplayTestMakeImage(&fixture, &peer, &session, 1);
    storage = fixture.Backend.StorageCount - 1;
    __Show(&fixture, &peer, &session, &image);

    fixture.Backend.FailApply = OS_EDEVFAULT;
    assert(DisplayTestClose(&fixture, &peer, &session) == OS_EDEVFAULT);
    assert(handle->RevokeCalls == 0);

    // The ID arrives while the output still cannot be turned off. The
    // session stays closing: only close resolves it, control stays taken,
    // and the token is not revoked yet. The failed list and the failed close
    // are logged.
    errors = g_displayTestErrors;
    fixture.Backend.FailApply = OS_EDEVFAULT;
    assert(DisplayTestCloseSessionHandle(&fixture, &peer) == OS_EDEVFAULT);
    assert(g_displayTestErrors == errors + 2);
    assert(DisplayTestGetOutput(&fixture, &peer, &session, 0, &output) == OS_EBUSY);
    assert(DisplayTestOpen(&fixture, &next, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &nextSession) == OS_EBUSY);
    assert(fixture.Backend.Storages[storage].State == DisplayTestStorageLive);
    assert(handle->RevokeCalls == 0);

    // Collect finishes it. The client's late close finds nothing.
    assert(DisplayServiceCollect(fixture.Service) == OS_EOK);
    assert(DisplayTestBackendNewest(&fixture.Backend, 0)->Storage == NULL);
    assert(handle->RevokeCalls == 1);
    assert(DisplayTestClose(&fixture, &peer, &session) == OS_ENOENT);
    DisplayTestTakeNewest(&fixture, 0, 0);
    assert(fixture.Backend.Storages[storage].State == DisplayTestStorageFreed);

    // The same, and the ID ends it: the retry of the ID succeeds.
    assert(DisplayTestOpen(&fixture, &next, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &nextSession) == OS_EOK);
    assert(DisplayTestImportSessionToken(&fixture, &next) == OS_EOK);
    image = DisplayTestMakeImage(&fixture, &next, &nextSession, 1);
    storage = fixture.Backend.StorageCount - 1;
    __Show(&fixture, &next, &nextSession, &image);
    fixture.Backend.FailApply = OS_EDEVFAULT;
    assert(DisplayTestClose(&fixture, &next, &nextSession) == OS_EDEVFAULT);
    assert(DisplayTestCloseSessionHandle(&fixture, &next) == OS_EOK);
    assert(DisplayTestBackendNewest(&fixture.Backend, 0)->Storage == NULL);
    assert(DisplayTestClose(&fixture, &next, &nextSession) == OS_ENOENT);
    assert(DisplayTestOpen(&fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EOK);
    DisplayTestTakeNewest(&fixture, 0, 0);
    assert(fixture.Backend.Storages[storage].State == DisplayTestStorageFreed);

    assert(DisplayTestClose(&fixture, &peer, &session) == OS_EOK);
    DisplayTestDisconnect(&fixture, &peer);
    DisplayTestDisconnect(&fixture, &next);
    DisplayTestStop(&fixture);
}

/**
 * close revokes the token. A token that was never imported cannot be
 * imported after that, and the kernel reports its resource, which names no
 * session. An imported handle stays with the client until it closes it.
 * A disconnect revokes as well.
 */
static void
__TestCloseRevokes(void)
{
    struct DisplayTestFixture    fixture;
    struct DisplayTestPeer       peer;
    struct ctt_displaysessionref session;
    struct DisplayTestHandle*    handle;

    DisplayTestStart(&fixture, "handles-revoke");
    DisplayTestConnect(&fixture, &peer);

    // Never imported.
    assert(DisplayTestOpen(&fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EOK);
    handle = &fixture.Handles.Handles[fixture.Handles.Count - 1];
    assert(handle->RevokeCalls == 0 && fixture.Handles.ReportedCount == 0);
    assert(DisplayTestClose(&fixture, &peer, &session) == OS_EOK);
    assert(handle->RevokeCalls == 1 && handle->Token == DisplayTestTokenRevoked);
    assert(handle->Resource == DisplayTestResourceReported);
    assert(DisplayTestImportSessionToken(&fixture, &peer) == OS_EINVALPARAMS);
    assert(DisplayTestDeliverReported(&fixture, OS_ENOENT) == 1);

    // Imported: the revoke only frees the used token.
    assert(DisplayTestOpen(&fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EOK);
    assert(DisplayTestImportSessionToken(&fixture, &peer) == OS_EOK);
    handle = DisplayTestFindHandle(&fixture.Handles, peer.SessionHandle);
    assert(DisplayTestClose(&fixture, &peer, &session) == OS_EOK);
    assert(handle->RevokeCalls == 1 && handle->Token == DisplayTestTokenFreed);
    assert(handle->Resource == DisplayTestResourceLive && handle->References == 1);
    assert(DisplayTestDeliverReported(&fixture, OS_ENOENT) == 0);
    assert(DisplayTestCloseSessionHandle(&fixture, &peer) == OS_ENOENT);

    // A disconnect revokes as well, imported or not.
    assert(DisplayTestOpen(&fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EOK);
    handle = &fixture.Handles.Handles[fixture.Handles.Count - 1];
    DisplayTestDisconnect(&fixture, &peer);
    assert(handle->RevokeCalls == 1 && handle->Token == DisplayTestTokenRevoked);
    assert(DisplayTestDeliverReported(&fixture, OS_ENOENT) == 1);
    DisplayTestStop(&fixture);
    assert(g_displayTestErrors == 0);
}

/**
 * A failing Create fails the open, leaves no session and keeps control
 * free. A failing revoke is logged, and the session ends all the same.
 */
static void
__TestFailures(void)
{
    struct DisplayTestFixture    fixture;
    struct DisplayTestPeer       peer;
    struct DisplayTestPeer       other;
    struct ctt_displaysessionref session;
    struct ctt_displaysessionref otherSession;
    struct ctt_displayoutputinfo output;
    struct DisplayTestHandle*    handle;
    uint32_t                     errors;

    DisplayTestStart(&fixture, "handles-fail");
    DisplayTestConnect(&fixture, &peer);
    DisplayTestConnect(&fixture, &other);

    errors = g_displayTestErrors;
    fixture.Handles.FailCreate = OS_EOOM;
    assert(DisplayTestOpen(&fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EOOM);
    assert(session.Slot == 0 && session.Generation == 0);
    assert(g_displayTestErrors == errors + 1 && fixture.Handles.Count == 0);

    // Nothing of the failed open is left: control is free, and the slot
    // goes to the next open with the first generation.
    assert(DisplayTestOpen(&fixture, &other, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &otherSession) == OS_EOK);
    assert(otherSession.Slot == 1 && otherSession.Generation == 1);
    assert(DisplayTestClose(&fixture, &other, &otherSession) == OS_EOK);

    // A token that cannot be encoded: the open fails, and its session is
    // closed again, so its token is revoked and its slot is free.
    errors = g_displayTestErrors;
    fixture.Handles.BadToken = 1;
    assert(DisplayTestOpen(&fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) != OS_EOK);
    assert(session.Slot == 0 && g_displayTestErrors == errors + 1);
    handle = &fixture.Handles.Handles[fixture.Handles.Count - 1];
    assert(handle->RevokeCalls == 1 && handle->Token == DisplayTestTokenRevoked);
    assert(DisplayTestDeliverReported(&fixture, OS_ENOENT) == 2);
    assert(DisplayTestOpen(&fixture, &other, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &otherSession) == OS_EOK);
    assert(DisplayTestClose(&fixture, &other, &otherSession) == OS_EOK);
    assert(DisplayTestDeliverReported(&fixture, OS_ENOENT) == 1);

    // A failed revoke is logged once and ends the session all the same. The
    // fake keeps the token, so the test ends it itself for the final check.
    assert(DisplayTestOpen(&fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EOK);
    assert(DisplayTestImportSessionToken(&fixture, &peer) == OS_EOK);
    handle = DisplayTestFindHandle(&fixture.Handles, peer.SessionHandle);
    errors = g_displayTestErrors;
    fixture.Handles.FailRevoke = OS_EUNKNOWN;
    assert(DisplayTestClose(&fixture, &peer, &session) == OS_EOK);
    assert(g_displayTestErrors == errors + 1 && handle->RevokeCalls == 1);
    assert(DisplayTestGetOutput(&fixture, &peer, &session, 0, &output) == OS_ENOENT);
    assert(DisplayTestOpen(&fixture, &other, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &otherSession) == OS_EOK);
    assert(handle->Token == DisplayTestTokenImported);
    handle->Token = DisplayTestTokenFreed;
    assert(DisplayTestCloseSessionHandle(&fixture, &peer) == OS_ENOENT);
    assert(DisplayTestClose(&fixture, &other, &otherSession) == OS_EOK);
    DisplayTestDisconnect(&fixture, &peer);
    DisplayTestDisconnect(&fixture, &other);
    DisplayTestStop(&fixture);
}

int
main(void)
{
    __TestOpenGivesHandle();
    __TestClosedHandleEndsSession();
    __TestOtherSessionsStay();
    __TestClosingSession();
    __TestCloseRevokes();
    __TestFailures();
    puts("display handles: open, a closed handle, unknown IDs, closing sessions, revokes and failures passed");
    return 0;
}
