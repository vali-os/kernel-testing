/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_VIEW_CLIENT_H__
#define __GRAPHICS_VIEW_CLIENT_H__
#include "shm_host.h"

/**
 * The client side of one client view of a buffer, as a Mesa driver would
 * hold it. Every call goes through the real libos SHM functions, with the host
 * model running as the client's security group. The service keeps running as
 * its own group.
 * Group: Security group of the client. It is the client's principal.
 * Attachment: The client's own attachment of the token.
 * Access: The client's own CPU access session on that attachment.
 * Bytes: The client's mapping, NULL until GraphicsTestViewMap succeeds.
 * Length: Length of the token range, which is the length that is mapped.
 */
struct GraphicsTestView {
    uuid_t                  Group;
    OSHandle_t              Attachment;
    struct SHMAccessSession Access;
    uint8_t*                Bytes;
    size_t                  Length;
};

/**
 * @brief Attach a client view token as the client.
 * @param view Receives the attachment. Zeroed first.
 * @param group Security group to attach as.
 * @param token Token from the service.
 * @return The SHMAttachToken status.
 */
oserr_t
GraphicsTestViewAttach(
    _Out_   struct GraphicsTestView* view,
    _In_    uuid_t                   group,
    _In_    const GrantToken_t*      token);

/**
 * @brief Map the whole token range of an attached view.
 * @param view Attached view.
 * @param access SHM_ACCESS_READ, optionally with SHM_ACCESS_WRITE.
 * @return The SHMMap status. Bytes is set only on success.
 */
oserr_t
GraphicsTestViewMap(
    _InOut_ struct GraphicsTestView* view,
    _In_    unsigned int             access);

/**
 * @brief Open the client's CPU access session over the whole token range.
 * @return The SHMAccessOpen status.
 */
oserr_t
GraphicsTestViewOpen(
    _InOut_ struct GraphicsTestView* view);

/**
 * @brief Attach, map and open a view in one step. Failures abort the test.
 * @param view Receives the view.
 * @param group Security group to attach as.
 * @param token Token from the service.
 * @param access Mapping access, as for GraphicsTestViewMap.
 */
void
GraphicsTestViewSetup(
    _Out_   struct GraphicsTestView* view,
    _In_    uuid_t                   group,
    _In_    const GrantToken_t*      token,
    _In_    unsigned int             access);

/**
 * @brief Begin CPU access on the client's own session, without waiting.
 * @return OS_EOK, OS_EBUSY on a conflict, or OS_EPERMISSIONS when the token
 *         does not allow the access.
 */
oserr_t
GraphicsTestViewBegin(
    _InOut_ struct GraphicsTestView* view,
    _In_    enum SHMCpuAccess        access);

/** @brief End the client's CPU access. Failures abort the test. */
void
GraphicsTestViewEnd(
    _InOut_ struct GraphicsTestView* view);

/**
 * @brief Close the session, if open, and release the attachment, as a client
 *        does when it lets go of the buffer. Failures abort the test.
 */
void
GraphicsTestViewRelease(
    _InOut_ struct GraphicsTestView* view);

/** @brief Check that the first length mapped bytes all hold value. */
void
GraphicsTestViewExpect(
    _In_    const struct GraphicsTestView* view,
    _In_    size_t                         length,
    _In_    uint8_t                        value);

#endif
