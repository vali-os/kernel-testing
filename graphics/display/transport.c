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
 */

#include <gracht/link/socket.h>
#include <assert.h>
#include <string.h>
#include <sys/un.h>
#include "lock.h"
#include "transport.h"

// Largest message on the test connections, in bytes.
#define __MAX_MESSAGE_BYTES 4096
// Messages a client can hold before it reads them. Events of several lists
// can arrive before a test reads them.
#define __RECEIVE_MESSAGES 32

// The one connection that holds capabilities, and what it holds.
static struct {
    gracht_conn_t  Endpoint;
    Capabilities_t Capabilities;
} g_capabilityHolder;

static socklen_t
__Address(
    _In_  const char*              name,
    _Out_ struct sockaddr_storage* storage)
{
    struct sockaddr_un* address = (struct sockaddr_un*)storage;
    size_t              length = strlen(name);

    assert(length > 0 && length < sizeof(address->sun_path) - 1);
    memset(storage, 0, sizeof(*storage));
    address->sun_family = AF_UNIX;
    // A leading zero selects the abstract namespace. The name goes away with
    // the server, also when a test stops early.
    memcpy(address->sun_path + 1, name, length);
    return (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + length);
}

gracht_server_t*
DisplayHostListen(
    _In_  const char* name,
    _In_  void (*connected)(gracht_conn_t),
    _Out_ int*        listenerOut)
{
    gracht_server_configuration_t configuration;
    struct sockaddr_storage       address;
    socklen_t                     addressLength;
    struct gracht_link_socket*    link;
    gracht_server_t*              server;

    addressLength = __Address(name, &address);
    gracht_server_configuration_init(&configuration);
    gracht_server_configuration_set_num_workers(&configuration, 0);
    gracht_server_configuration_set_max_msg_size(&configuration, __MAX_MESSAGE_BYTES);
    configuration.callbacks.clientConnected = connected;
    configuration.callbacks.clientDisconnected = DisplayProtocolDisconnected;
    assert(gracht_server_create(&configuration, &server) == 0);
    assert(gracht_link_socket_create(&link) == 0);
    gracht_link_socket_set_domain(link, AF_UNIX);
    gracht_link_socket_set_type(link, gracht_link_stream_based);
    gracht_link_socket_set_listen(link, 1);
    gracht_link_socket_set_bind_address(link, &address, addressLength);
    assert(gracht_server_add_link(server, (struct gracht_link*)link) == 0);
    *listenerOut = gracht_link_get_handle((struct gracht_link*)link);
    return server;
}

gracht_client_t*
DisplayHostConnect(
    _In_ const char* name,
    _In_ void*       context)
{
    struct gracht_client_configuration configuration;
    struct sockaddr_storage            address;
    socklen_t                          addressLength;
    struct gracht_link_socket*         link;
    gracht_client_t*                   client;

    addressLength = __Address(name, &address);
    assert(gracht_link_socket_create(&link) == 0);
    gracht_link_socket_set_domain(link, AF_UNIX);
    gracht_link_socket_set_type(link, gracht_link_stream_based);
    gracht_link_socket_set_connect_address(link, &address, addressLength);
    gracht_client_configuration_init(&configuration);
    gracht_client_configuration_set_link(&configuration, (struct gracht_link*)link);
    gracht_client_configuration_set_max_msg_size(&configuration, __MAX_MESSAGE_BYTES);
    gracht_client_configuration_set_recv_buffer(&configuration, NULL, __RECEIVE_MESSAGES * __MAX_MESSAGE_BYTES);
    gracht_client_configuration_set_context(&configuration, context);
    assert(gracht_client_create(&configuration, &client) == 0);
    assert(gracht_client_connect(client) == 0);
    return client;
}

void
DisplayHostSetCapabilities(
    _In_ gracht_conn_t  endpoint,
    _In_ Capabilities_t capabilities)
{
    g_capabilityHolder.Endpoint = endpoint;
    g_capabilityHolder.Capabilities = capabilities;
}

oserr_t
DisplayHostAuthenticate(
    _In_  const struct gracht_message* message,
    _Out_ struct DisplayCaller*        callerOut)
{
    const struct gracht_security_context* security;

    // The caller is read with the lock held, as the binding is.
    assert(DisplayTestLockHeld());
    security = gracht_server_get_security_context(message);
    if (security == NULL || security->source != GRACHT_SECURITY_KERNEL) {
        return OS_EPERMISSIONS;
    }
    if (security->capture != GRACHT_SECURITY_CAPTURE_CONNECTION || security->pid <= 0) {
        return OS_EPERMISSIONS;
    }

    // All clients of a test share the PID. The connection is part of every
    // lookup, so two clients still have two identities.
    callerOut->Principal = (uint64_t)security->pid;
    callerOut->Endpoint = (uint64_t)message->client;
    callerOut->Capabilities = 0;
    if (message->client == g_capabilityHolder.Endpoint) {
        callerOut->Capabilities = g_capabilityHolder.Capabilities;
    }
    return OS_EOK;
}
