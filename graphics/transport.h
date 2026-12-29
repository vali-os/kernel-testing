/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_HOST_TRANSPORT_H__
#define __GRAPHICS_HOST_TRANSPORT_H__
#include <ddk/graphics/protocol.h>
#include <gracht/client.h>

/**
 * @brief Open a Linux abstract Unix socket for the host acceptance harness.
 * @param name Unique socket name; no filesystem entry is created or removed.
 * @param connected Optional callback recording accepted server endpoints.
 * @param disconnected Optional fixture hook; defaults to core disconnect cleanup.
 * @param listenerOut Receives the descriptor used to drive accept events.
 * @return Created server. Setup failures abort this test process.
 */
gracht_server_t*
GraphicsHostListen(
    _In_ const char* name,
    _In_ void (*connected)(gracht_conn_t),
    _In_ void (*disconnected)(gracht_conn_t),
    _Out_ int* listenerOut);

/**
 * @brief Connect a client for calls through the generated graphics bindings.
 * @param name Socket name selected by GraphicsHostListen.
 * @return Connected client. Setup failures abort this test process.
 */
gracht_client_t*
GraphicsHostConnect(
    _In_ const char* name);

/**
 * @brief Connect a client whose messages may hold at most maxMessageBytes,
 *        header included. A request that does not fit fails to encode with
 *        EMSGSIZE and is not sent.
 * @param name Socket name selected by GraphicsHostListen.
 * @param maxMessageBytes Largest message the client sends or receives.
 * @return Connected client. Setup failures abort this test process.
 */
gracht_client_t*
GraphicsHostConnectSized(
    _In_ const char* name,
    _In_ int         maxMessageBytes);

/**
 * @brief GraphicsHostConnectSized for a client whose event handlers get a
 *        context. Gracht passes the context to every event handler of the
 *        client.
 * @param name Socket name selected by GraphicsHostListen.
 * @param maxMessageBytes Largest message the client sends or receives.
 * @param context Passed to the event handlers. May be NULL.
 * @return Connected client. Setup failures abort this test process.
 */
gracht_client_t*
GraphicsHostConnectContext(
    _In_ const char* name,
    _In_ int         maxMessageBytes,
    _In_ void*       context);

/**
 * @brief Convert authenticated Linux connection credentials for host testing.
 * @param message Request received from an AF_UNIX stream connection.
 * @param callerOut Receives peer PID and Gracht endpoint.
 * @return OS_EOK or OS_EPERMISSIONS. This adapter is never linked into Vali.
 */
oserr_t
GraphicsHostAuthenticate(
    _In_ const struct gracht_message* message,
    _Out_ struct GraphicsCaller* callerOut);

#endif
