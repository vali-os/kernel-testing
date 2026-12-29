/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_TEST_PROTOCOL_H__
#define __GRAPHICS_TEST_PROTOCOL_H__
#include "backend.h"
#include <ddk/graphics/protocol.h>

/**
 * @brief Register software commands beside an already attached common protocol.
 * @param server Serialized host test server; only one fixture can attach.
 * @param backend Test device used by the attached common core.
 * @param service That core, valid until Detach.
 * @return OS_EOK or registration error. This API is never linked into Vali.
 */
oserr_t
GraphicsTestProtocolAttach(
    _In_    gracht_server_t*            server,
    _In_    struct GraphicsTestBackend* backend,
    _In_    struct GraphicsService*     service);

/**
 * @brief Advance the test device through the module's progress entry point.
 * Each step moves the device one tick and calls GraphicsProtocolProgress with
 * the test clock, so the replies of waits that ended are sent too.
 * @param ticks Number of progress steps.
 * @return First progress error while still attempting every step, or
 *         OS_ENOENT when the test protocol is not attached.
 */
oserr_t
GraphicsTestProtocolAdvance(
    _In_    uint32_t ticks);

/**
 * @brief Remove the test binding before detaching common protocols or teardown.
 * @param server The server passed to Attach.
 */
void
GraphicsTestProtocolDetach(
    _In_    gracht_server_t* server);
#endif
