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
 * One session of the display contract (display_session.h).
 */

#include <errno.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>
#include <os/convert/grants.h>
#include <os/handle.h>
#include <os/syslog.h>

#include "display_session.h"

/**
 * @brief Waits for the answer of a call. A call without an answer is dropped, so the IPC
 * client forgets it.
 * @param sent What the send of the call returned.
 * @param name The name of the call, for the log.
 */
static oserr_t
__Await(
    _In_ struct vali_link_message* message,
    _In_ int                       sent,
    _In_ const char*               name)
{
    if (sent != 0) {
        ERROR("display-client: sending %s failed: %i", name, errno);
        return OS_EPROTOCOL;
    }
    if (gracht_client_await_timeout(GetGrachtClient(), &message->base, GRACHT_AWAIT_ASYNC,
                                    DISPLAY_CLIENT_ANSWER_MS) != 0) {
        ERROR("display-client: awaiting %s failed: %i", name, errno);
        if (gracht_client_abandon(GetGrachtClient(), &message->base) != 0 && errno != ENOENT) {
            WARNING("display-client: dropping the failed call %s failed: %i", name, errno);
        }
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

/** Gives the answer of a call whose result was read, or logs that it was not. */
static oserr_t
__Answer(
    _In_ int         read,
    _In_ oserr_t     answer,
    _In_ const char* name)
{
    if (read != 0) {
        ERROR("display-client: reading the answer of %s failed: %i", name, errno);
        return OS_EPROTOCOL;
    }
    return answer;
}

static oserr_t
__CloseSession(
    _In_ const struct DisplayClientSession* session)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(session->DriverId);
    oserr_t                  answer = OS_EOK;
    oserr_t                  status;
    int                      result;

    result = ctt_display_close(GetGrachtClient(), &msg.base, &session->Reference);
    status = __Await(&msg, result, "close");
    if (status != OS_EOK) {
        return status;
    }
    result = ctt_display_close_result(GetGrachtClient(), &msg.base, &answer);
    return __Answer(result, answer, "close");
}

static oserr_t
__ImportHandle(
    _InOut_ struct DisplayClientSession*  session,
    _In_    const struct sys_grant_token* wireToken)
{
    GrantToken_t token;
    oserr_t      status;

    status = __FromSysGrantToken(wireToken, &token);
    if (status != OS_EOK) {
        ERROR("display-client: converting the session token of export %u failed: %u", wireToken->export_id, status);
        return status;
    }
    status = OSHandleImport(&token, &session->Handle);
    if (status != OS_EOK) {
        ERROR("display-client: importing the session token of export %u failed: %u", wireToken->export_id, status);
    }
    return status;
}

oserr_t
DisplayClientOpen(
    _InOut_ struct DisplayClientSession* session,
    _In_    uint32_t                     version,
    _In_    uint32_t                     flags)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(session->DriverId);
    struct sys_grant_token   token = { 0 };
    oserr_t                  answer = OS_EOK;
    oserr_t                  status;
    oserr_t                  closeStatus;
    int                      result;

    result = ctt_display_open(GetGrachtClient(), &msg.base, session->DeviceId, version, flags);
    status = __Await(&msg, result, "open");
    if (status != OS_EOK) {
        return status;
    }
    result = ctt_display_open_result(GetGrachtClient(), &msg.base, &answer, &session->Reference, &token);
    status = __Answer(result, answer, "open");
    if (status != OS_EOK) {
        return status;
    }

    status = __ImportHandle(session, &token);
    if (status != OS_EOK) {
        closeStatus = __CloseSession(session);
        if (closeStatus != OS_EOK) {
            ERROR("display-client: closing the session without a handle failed: %u", closeStatus);
        }
    }
    return status;
}

oserr_t
DisplayClientGetOutput(
    _In_  const struct DisplayClientSession* session,
    _Out_ struct ctt_displayoutputinfo*      infoOut)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(session->DriverId);
    oserr_t                  answer = OS_EOK;
    oserr_t                  status;
    int                      result;

    result = ctt_display_get_output(GetGrachtClient(), &msg.base, &session->Reference, 0U);
    status = __Await(&msg, result, "get_output");
    if (status != OS_EOK) {
        return status;
    }
    result = ctt_display_get_output_result(GetGrachtClient(), &msg.base, &answer, infoOut);
    return __Answer(result, answer, "get_output");
}

oserr_t
DisplayClientGetMode(
    _In_  const struct DisplayClientSession* session,
    _In_  uint32_t                           index,
    _Out_ struct ctt_displaymode*            modeOut)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(session->DriverId);
    oserr_t                  answer = OS_EOK;
    oserr_t                  status;
    int                      result;

    result = ctt_display_get_mode(GetGrachtClient(), &msg.base, &session->Reference, 0U, index);
    status = __Await(&msg, result, "get_mode");
    if (status != OS_EOK) {
        return status;
    }
    result = ctt_display_get_mode_result(GetGrachtClient(), &msg.base, &answer, modeOut);
    return __Answer(result, answer, "get_mode");
}

oserr_t
DisplayClientClose(
    _InOut_ struct DisplayClientSession* session)
{
    oserr_t status;

    status = __CloseSession(session);
    if (status != OS_EOK) {
        return status;
    }

    // close revoked the token. The handle is the program's own to close.
    return OSHandleRelease(&session->Handle);
}
