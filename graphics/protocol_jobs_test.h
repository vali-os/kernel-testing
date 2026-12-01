/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_PROTOCOL_JOBS_TEST_H__
#define __GRAPHICS_PROTOCOL_JOBS_TEST_H__
#include "backend.h"
#include "transport.h"
#include <ctt_graphics_service_client.h>

/**
 * @brief Exercise get_job_limits and the multi-buffer test copy through the
 *        generated bindings.
 * @param server Attached common and test server on the calling executor.
 * @param client First client's connection.
 * @param endpoint First client's accepted server endpoint.
 * @param session First client's active session. Buffer creation IDs 4 to 6,
 *                mapping creation ID 3 and request IDs 2 and 3 must be unused,
 *                and the session must have room for three 64-byte buffers.
 * @param context First client's active context.
 * @param otherSession Other client's session, used for authorization failures.
 * @param backend Test state, used to count Prepare calls and finished jobs.
 */
void
GraphicsTestProtocolJobs(
    _In_    gracht_server_t*                     server,
    _In_    gracht_client_t*                     client,
    _In_    gracht_conn_t                        endpoint,
    _In_    const struct ctt_graphicssessionref* session,
    _In_    const struct ctt_graphicsobjectref*  context,
    _In_    const struct ctt_graphicssessionref* otherSession,
    _InOut_ struct GraphicsTestBackend*          backend);
#endif
