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
 * Display client transport for the host
 * - The transport of the display client of Mesa
 *   (librt/mesa/src/vali/vali_display_private.h) over the fixture's socket
 *   to the real display-common service. The server has no worker threads:
 *   the transport runs it while the client waits, so everything happens on
 *   the test's thread, in an order the test controls.
 * - Hooks let the test act at the points where a board would: before the
 *   server handles the request the client waits for (the scaler takes a
 *   list, so its events come before the reply), and while the client waits
 *   for events (the module reports an attach, the scaler takes a list).
 * - Faults: a prepare that fails, a reply the service sent but the client
 *   loses, and a service that does not answer before the deadline.
 * - The subscribe rule of the Vali link. On Vali a client has no
 *   connection, and the driver's Gracht server learns of a client only from
 *   a subscribe message (gracht_server_register_client in
 *   librt/libgracht/runtime/server.c). An event to a client it does not know
 *   is not sent: gracht_server_send_event answers ENOENT. The host socket
 *   link registers every client when it connects, so the program wraps
 *   gracht_server_send_event and refuses an event to a connection that sent
 *   no subscribe, in the same way. An unsubscribe of one protocol keeps the
 *   client, as on Vali. Only an unsubscribe of every protocol
 *   (GRACHT_PROTOCOL_ID_ALL) or a disconnect forgets it.
 * - The disconnect rule of Vali. The module runtime creates its server
 *   without callbacks (librt/libcrt/module.c), so a display module never
 *   learns that a client is gone. Its session ends only by close or by the
 *   end of its session handle (docs/display-session-end-design.md). The host
 *   server does report a hangup, so the program wraps the disconnect
 *   callback, DisplayProtocolDisconnected, and does not pass it on.
 */

#ifndef __DISPLAY_TEST_MESA_TRANSPORT_H__
#define __DISPLAY_TEST_MESA_TRANSPORT_H__

#include <vali_display_private.h>
#include "fixture.h"

/**
 * A hook of the test. Returns nothing. It may call the service, take lists
 * or report attaches, as the module would at that point.
 */
typedef void (*DisplayMesaHook)(struct DisplayTestFixture* fixture, void* context);

/** Where the connection of the display client stands. */
enum DisplayMesaConnection {
    DisplayMesaNotConnected,
    DisplayMesaConnected,
    DisplayMesaClosed
};

/**
 * The host transport and its controls.
 * Connection: Where the client's connection stands.
 * BeforeServe: Called once in await BeforeServeAt, or in the next await
 *              when BeforeServeAt is 0, before the server handles the
 *              request. Cleared after the call.
 * OnReceive: Called at every receive of the client.
 * ReceiveDeadline: The deadline of the last receive, set before OnReceive.
 * FailPrepares: Fail the next FailPrepares prepares with ECONNRESET.
 * LostAwaits: Bit N set: the service carries out the call of await N of
 *             the transport, counted from 1 since the start, and the client
 *             loses its reply.
 * LateCalls: The service answers the next LateCalls requests only after the
 *            client stopped waiting: the transport does not run the server
 *            while the client waits, so the wait ends at its deadline. The
 *            server handles the request at the next pump, and the client
 *            drops the late reply, as it abandoned the call.
 * Prepares, Awaits, Receives, Closes: Calls of the transport.
 * Subscribes, Unsubscribes: Subscribe messages the server got from any
 *              connection. RefusedEvents counts the events refused to a
 *              connection the server does not know (the subscribe rule), and
 *              SentEvents the events sent to a known one.
 * Endpoint: The server side of the connection that subscribed last, which
 *           is the display client's in these tests: the fixture's peers
 *           never subscribe.
 */
struct DisplayMesaTransport {
    struct DisplayTestFixture* Fixture;
    enum DisplayMesaConnection Connection;
    DisplayMesaHook            BeforeServe;
    void*                      BeforeServeContext;
    uint32_t                   BeforeServeAt;
    DisplayMesaHook            OnReceive;
    void*                      OnReceiveContext;
    uint64_t                   ReceiveDeadline;
    uint32_t                   FailPrepares;
    uint64_t                   LostAwaits;
    uint32_t                   LateCalls;
    uint32_t                   Prepares;
    uint32_t                   Awaits;
    uint32_t                   Receives;
    uint32_t                   Closes;
    uint32_t                   Subscribes;
    uint32_t                   Unsubscribes;
    uint32_t                   RefusedEvents;
    uint32_t                   SentEvents;
    gracht_conn_t              Endpoint;
};

extern struct DisplayMesaTransport g_displayMesa;

/**
 * @brief Clears the transport for a fixture that runs, and returns the
 * transport to give to vali_display_open_transport.
 */
struct vali_display_transport
DisplayMesaTransportStart(
    _In_ struct DisplayTestFixture* fixture);

/**
 * @brief Lets the server handle what arrived, for up to timeoutMs.
 */
void
DisplayMesaPumpServer(
    _In_ int timeoutMs);

/**
 * @brief The host monotonic clock in nanoseconds, the clock of the display
 * client's deadlines.
 */
uint64_t
DisplayMesaNow(void);

#endif //!__DISPLAY_TEST_MESA_TRANSPORT_H__
