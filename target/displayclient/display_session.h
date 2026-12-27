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
 * One session of the display contract (display.gr), for the board test programs that call
 * the display service themselves (displaytest and gleswindow).
 *
 * The calls use the program's IPC client. Their answers come through the program's
 * Gracht event loop, which every service has on another job.
 */

#ifndef __DISPLAY_CLIENT_SESSION_H__
#define __DISPLAY_CLIENT_SESSION_H__

#include <ctt_display_service_client.h>
#include <gracht/link/vali.h>
#include <os/osdefs.h>
#include <os/types/handle.h>

// Flags of open. A session without a flag may only read the outputs and their modes.
#define DISPLAY_CLIENT_READ_ONLY 0U
#define DISPLAY_CLIENT_CONTROL   1U

// Bit 0 of DisplayMode.Flags: the monitor prefers the mode (display_types.gr).
#define DISPLAY_CLIENT_MODE_PREFERRED 1U

// How long the display service may take for an answer. It handles one call at a time, and
// a mode switch before this call can hold it for some seconds (9.4 of
// docs/display-mode-setting-design.md).
#define DISPLAY_CLIENT_ANSWER_MS 10000U

/**
 * DeviceId, DriverId: The display device, and the IPC handle of its driver
 *                     (device_search.h). The caller sets them before the open.
 * Reference: The reference of the session, from the answer of open.
 * Handle: The session handle. The session ends when it is closed, also by the end of the
 *         process.
 */
struct DisplayClientSession {
    uuid_t                       DeviceId;
    uuid_t                       DriverId;
    struct ctt_displaysessionref Reference;
    OSHandle_t                   Handle;
};

/**
 * @brief Waits for the answer of a call to the display service, DISPLAY_CLIENT_ANSWER_MS at
 * most. A call without an answer is dropped, so the IPC client forgets it. The calls below
 * use it, and a program uses it for the calls it sends itself.
 * @param message The message of the call.
 * @param sent What the send of the call returned.
 * @param name The name of the call, for the log.
 * @return OS_EOK when the answer can be read, or OS_EPROTOCOL (logged).
 */
oserr_t
DisplayClientAwait(
    _In_ struct vali_link_message* message,
    _In_ int                       sent,
    _In_ const char*               name);

/**
 * @brief Opens a session and imports its session handle. A session whose handle cannot be
 * imported is closed again, as it would not end with the program.
 * @param version The contract version, from 1 up.
 * @param flags DISPLAY_CLIENT_READ_ONLY or DISPLAY_CLIENT_CONTROL.
 * @return OS_EOK, the answer of open, OS_EPROTOCOL when the call failed (logged), or the
 *         failure of the import (logged). The caller logs the status.
 */
oserr_t
DisplayClientOpen(
    _InOut_ struct DisplayClientSession* session,
    _In_    uint32_t                     version,
    _In_    uint32_t                     flags);

/**
 * @brief Reads output 0 (get_output).
 * @return OS_EOK, the answer of the service, or OS_EPROTOCOL when the call failed
 *         (logged). The caller logs the status.
 */
oserr_t
DisplayClientGetOutput(
    _In_  const struct DisplayClientSession* session,
    _Out_ struct ctt_displayoutputinfo*      infoOut);

/**
 * @brief Reads one mode of output 0 (get_mode).
 * @return As DisplayClientGetOutput.
 */
oserr_t
DisplayClientGetMode(
    _In_  const struct DisplayClientSession* session,
    _In_  uint32_t                           index,
    _Out_ struct ctt_displaymode*            modeOut);

/**
 * @brief Closes a session and then its handle.
 * @return OS_EOK, the answer of close, OS_EPROTOCOL when the call failed (logged), or the
 *         failure of closing the handle. The handle is kept when close failed. The caller
 *         logs the status.
 */
oserr_t
DisplayClientClose(
    _InOut_ struct DisplayClientSession* session);

#endif //!__DISPLAY_CLIENT_SESSION_H__
