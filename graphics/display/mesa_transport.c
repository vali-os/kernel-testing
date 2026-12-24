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
 */

#include <aio.h>
#include <assert.h>
#include <errno.h>
#include <gracht/server.h>
#include <poll.h>
#include <string.h>
#include <time.h>
#include "mesa_transport.h"
#include "transport.h"

#define __NSEC_PER_MSEC UINT64_C(1000000)

// Longest single wait of a receive, in milliseconds. A receive returns after
// a message, so this only bounds how late it sees one.
#define __RECEIVE_STEP_MS 5

// Pump steps the transport takes to see a disconnect, 10 ms each.
#define __DISCONNECT_STEPS 1000

// Connections the server's Gracht runtime knows, see the subscribe rule.
#define __REGISTRATIONS 8U

struct DisplayMesaTransport g_displayMesa;

static gracht_conn_t g_registered[__REGISTRATIONS];
static uint32_t      g_registeredCount;
static uint32_t      g_disconnects;

uint64_t
DisplayMesaNow(void)
{
    struct timespec now;

    assert(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

/////////////////////////////////////////////////////////////////////////////
// The subscribe rule of the Vali link, see mesa_transport.h.

static bool
__IsRegistered(
    _In_ gracht_conn_t client)
{
    uint32_t i;

    for (i = 0; i < g_registeredCount; i++) {
        if (g_registered[i] == client) {
            return true;
        }
    }
    return false;
}

static void
__Forget(
    _In_ gracht_conn_t client)
{
    uint32_t i;

    for (i = 0; i < g_registeredCount; i++) {
        if (g_registered[i] == client) {
            g_registered[i] = g_registered[--g_registeredCount];
            return;
        }
    }
}

void __real_gracht_control_subscribe_invocation(const struct gracht_message* message, const uint16_t protocol);
void __real_gracht_control_unsubscribe_invocation(const struct gracht_message* message, const uint16_t protocol);
int  __real_gracht_server_send_event(gracht_server_t* server, gracht_conn_t client, gracht_buffer_t* message,
    unsigned int flags);

void
__wrap_gracht_control_subscribe_invocation(
    _In_ const struct gracht_message* message,
    _In_ const uint16_t               protocol)
{
    g_displayMesa.Subscribes++;
    g_displayMesa.Endpoint = message->client;
    if (!__IsRegistered(message->client)) {
        assert(g_registeredCount < __REGISTRATIONS);
        g_registered[g_registeredCount++] = message->client;
    }
    __real_gracht_control_subscribe_invocation(message, protocol);
}

void
__wrap_gracht_control_unsubscribe_invocation(
    _In_ const struct gracht_message* message,
    _In_ const uint16_t               protocol)
{
    g_displayMesa.Unsubscribes++;
    if (protocol == GRACHT_PROTOCOL_ID_ALL) {
        __Forget(message->client);
    }
    __real_gracht_control_unsubscribe_invocation(message, protocol);
}

int
__wrap_gracht_server_send_event(
    _In_ gracht_server_t* server,
    _In_ gracht_conn_t    client,
    _In_ gracht_buffer_t* message,
    _In_ unsigned int     flags)
{
    if (!__IsRegistered(client)) {
        // The real call with a connection the server does not know releases
        // the message and answers ENOENT, as for an unknown Vali client.
        g_displayMesa.RefusedEvents++;
        return __real_gracht_server_send_event(server, (gracht_conn_t)-1, message, flags);
    }
    g_displayMesa.SentEvents++;
    return __real_gracht_server_send_event(server, client, message, flags);
}

void
__wrap_DisplayProtocolDisconnected(
    _In_ gracht_conn_t client)
{
    // Not passed on, see the disconnect rule in mesa_transport.h.
    __Forget(client);
    g_disconnects++;
}

/////////////////////////////////////////////////////////////////////////////
// The transport.

void
DisplayMesaPumpServer(
    _In_ int timeoutMs)
{
    gracht_aio_event_t events[8];
    int                count;
    int                i;

    count = epoll_wait(gracht_server_get_aio_handle(g_displayMesa.Fixture->Server), events, 8, timeoutMs);
    assert(count >= 0 || errno == EINTR);
    for (i = 0; i < count; i++) {
        assert(gracht_server_handle_event(g_displayMesa.Fixture->Server, events[i].data.fd, events[i].events) == 0);
    }
}

/** Handles what waits for the client, without blocking. */
static uint32_t
__ReadClient(
    _In_ gracht_client_t* client)
{
    uint32_t handled = 0;

    // Without GRACHT_MESSAGE_BLOCK this returns -1 once nothing is left.
    while (gracht_client_wait_message(client, NULL, 0) == 0) {
        handled++;
    }
    return handled;
}

/** Waits until the client's socket has data or the time is up. */
static void
__WaitClient(
    _In_ gracht_client_t* client,
    _In_ uint64_t         deadline,
    _In_ int              stepMs)
{
    struct pollfd watch = { .fd = gracht_client_iod(client), .events = POLLIN };
    uint64_t      now = DisplayMesaNow();
    uint64_t      remainingMs;
    int           waitMs = 0;

    if (now < deadline) {
        // Round up, so the wait does not end before the deadline.
        remainingMs = (deadline - now + __NSEC_PER_MSEC - 1) / __NSEC_PER_MSEC;
        waitMs = remainingMs < (uint64_t)stepMs ? (int)remainingMs : stepMs;
    }
    assert(poll(&watch, 1, waitMs) >= 0 || errno == EINTR);
}

static gracht_client_t*
__Connect(
    _In_ void* data,
    _In_ void* context)
{
    gracht_client_t* client;

    (void)data;
    assert(g_displayMesa.Connection == DisplayMesaNotConnected);
    client = DisplayHostConnect(g_displayMesa.Fixture->Name, context);
    assert(gracht_server_handle_event(g_displayMesa.Fixture->Server, g_displayMesa.Fixture->Listener, 0) == 0);
    g_displayMesa.Connection = DisplayMesaConnected;
    return client;
}

static int
__Prepare(
    _In_    void*               data,
    _InOut_ union vali_message* message)
{
    (void)data;
    // The socket link needs no address: the client has one connection.
    (void)message;
    g_displayMesa.Prepares++;
    if (g_displayMesa.FailPrepares > 0) {
        g_displayMesa.FailPrepares--;
        errno = ECONNRESET;
        return -1;
    }
    return 0;
}

/** A late answer: the client waits until the deadline without the server. */
static int
__WaitWithoutServer(
    _In_ gracht_client_t* client,
    _In_ uint64_t         deadline)
{
    while (DisplayMesaNow() < deadline) {
        (void)__ReadClient(client);
        __WaitClient(client, deadline, __RECEIVE_STEP_MS);
    }
    errno = ETIMEDOUT;
    return -1;
}

static int
__Await(
    _In_ void*                          data,
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context,
    _In_ uint64_t                       deadline)
{
    DisplayMesaHook hook;
    int             status;

    (void)data;
    g_displayMesa.Awaits++;
    if (g_displayMesa.BeforeServe != NULL &&
        (g_displayMesa.BeforeServeAt == 0 || g_displayMesa.BeforeServeAt == g_displayMesa.Awaits)) {
        hook = g_displayMesa.BeforeServe;
        g_displayMesa.BeforeServe = NULL;
        g_displayMesa.BeforeServeAt = 0;
        hook(g_displayMesa.Fixture, g_displayMesa.BeforeServeContext);
    }
    if (g_displayMesa.LateCalls > 0) {
        g_displayMesa.LateCalls--;
        return __WaitWithoutServer(client, deadline);
    }

    for (;;) {
        DisplayMesaPumpServer(0);
        (void)__ReadClient(client);
        status = gracht_client_get_status(client, context);
        if (status != GRACHT_MESSAGE_INPROGRESS) {
            break;
        }
        if (DisplayMesaNow() >= deadline) {
            errno = ETIMEDOUT;
            return -1;
        }
        DisplayMesaPumpServer(1);
    }

    if (status == GRACHT_MESSAGE_COMPLETED && g_displayMesa.Awaits < 64 &&
        (g_displayMesa.LostAwaits & (UINT64_C(1) << g_displayMesa.Awaits)) != 0) {
        // The service carried the call out. Drop its reply as a lost one.
        assert(gracht_client_abandon(client, context) == 0);
        errno = EIO;
        return -1;
    }
    return 0;
}

static int
__Receive(
    _In_ void*            data,
    _In_ gracht_client_t* client,
    _In_ uint64_t         deadline)
{
    (void)data;
    g_displayMesa.Receives++;
    g_displayMesa.ReceiveDeadline = deadline;
    if (g_displayMesa.OnReceive != NULL) {
        g_displayMesa.OnReceive(g_displayMesa.Fixture, g_displayMesa.OnReceiveContext);
    }
    DisplayMesaPumpServer(0);
    if (__ReadClient(client) > 0) {
        return 0;
    }
    __WaitClient(client, deadline, __RECEIVE_STEP_MS);
    (void)__ReadClient(client);
    return 0;
}

static void
__Close(
    _In_ void*            data,
    _In_ gracht_client_t* client)
{
    uint32_t disconnects = g_disconnects;
    uint32_t i;

    (void)data;
    g_displayMesa.Closes++;
    if (client == NULL) {
        return;
    }
    // The messages sent before reach the server first, as they do on Vali.
    // The socket server may drop data that arrives with the hangup.
    DisplayMesaPumpServer(0);
    gracht_client_shutdown(client);
    g_displayMesa.Connection = DisplayMesaClosed;

    // Run the server until it has seen the hangup, as the module's loop does.
    for (i = 0; i < __DISCONNECT_STEPS && g_disconnects == disconnects; i++) {
        DisplayMesaPumpServer(10);
    }
    assert(g_disconnects != disconnects);
}

static const struct vali_display_transport_ops g_transportOps = {
    .connect = __Connect,
    .prepare = __Prepare,
    .await = __Await,
    .receive = __Receive,
    .close = __Close
};

struct vali_display_transport
DisplayMesaTransportStart(
    _In_ struct DisplayTestFixture* fixture)
{
    struct vali_display_transport transport = {
        .ops = &g_transportOps,
        .data = &g_displayMesa
    };

    memset(&g_displayMesa, 0, sizeof(g_displayMesa));
    g_displayMesa.Fixture = fixture;
    g_registeredCount = 0;
    return transport;
}
