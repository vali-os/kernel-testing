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
 * Display host transport
 * - Gracht over Linux abstract Unix sockets, with the peer PID of the
 *   socket as the caller principal. Never linked into Vali.
 * - The same steps as testing/graphics/transport.c, for the display
 *   contract and its disconnect callback.
 */

#ifndef __DISPLAY_TEST_TRANSPORT_H__
#define __DISPLAY_TEST_TRANSPORT_H__

#include <ddk/display/protocol.h>
#include <gracht/client.h>

/**
 * @brief Opens a listening server with no worker threads. Setup failures
 * abort the test.
 * @param name Socket name. No file is made.
 * @param connected Records accepted connections.
 * @param listenerOut Receives the descriptor that accepts connections.
 */
gracht_server_t*
DisplayHostListen(
    _In_  const char* name,
    _In_  void (*connected)(gracht_conn_t),
    _Out_ int*        listenerOut);

/**
 * @brief Connects a client. Gracht passes context to its event handlers.
 * Setup failures abort the test.
 */
gracht_client_t*
DisplayHostConnect(
    _In_ const char* name,
    _In_ void*       context);

/**
 * @brief Gives one server-side connection capabilities in the requests that
 * follow. Every other connection holds none. Linux credentials carry no
 * Vali capabilities, so the tests choose them here.
 */
void
DisplayHostSetCapabilities(
    _In_ gracht_conn_t  endpoint,
    _In_ Capabilities_t capabilities);

/**
 * @brief Reads the caller from the Linux credentials of the connection. The
 * capabilities are the ones DisplayHostSetCapabilities gave the connection.
 * @return OS_EOK or OS_EPERMISSIONS.
 */
oserr_t
DisplayHostAuthenticate(
    _In_  const struct gracht_message* message,
    _Out_ struct DisplayCaller*        callerOut);

#endif //!__DISPLAY_TEST_TRANSPORT_H__
