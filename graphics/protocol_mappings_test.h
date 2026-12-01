/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_PROTOCOL_MAPPINGS_TEST_H__
#define __GRAPHICS_PROTOCOL_MAPPINGS_TEST_H__
#include "backend.h"
#include "transport.h"
#include <ctt_graphics_service_client.h>

/**
 * @brief Exercise the GPU mapping calls through the generated bindings.
 * Leaves one mapping bound, so the caller's later disconnect has to unbind it.
 * @param server Attached common server on the calling executor.
 * @param client First client's connection.
 * @param endpoint First client's accepted server endpoint.
 * @param session First client's active session. Buffer creation IDs 2 and 3
 *                and mapping creation IDs 1 and 2 must still be unused.
 * @param otherSession Other client's session, used for authorization failures.
 * @param backend Test state, used to count Bind calls and live mappings.
 */
void
GraphicsTestProtocolMappings(
    _In_    gracht_server_t*                     server,
    _In_    gracht_client_t*                     client,
    _In_    gracht_conn_t                        endpoint,
    _In_    const struct ctt_graphicssessionref* session,
    _In_    const struct ctt_graphicssessionref* otherSession,
    _InOut_ struct GraphicsTestBackend*          backend);
#endif
