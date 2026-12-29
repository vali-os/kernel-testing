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
 * Display test session handles
 * - Stands in for the session handle calls of a module
 *   (struct DisplaySessionHandleOps) and for the kernel behind them. It
 *   answers as kernel/handles/provider.c and kernel/handles/grants.c do for
 *   what display-common relies on:
 *   - Create makes a resource and a single-use token for one security group.
 *     The module's first reference is closed at once, so the unused token
 *     is what holds the resource (filed's VFSNodeHandleExport does the same).
 *   - An import by the token's group uses the token up and hands its
 *     reference to the client. Another group gets OS_EPERMISSIONS, a used
 *     token OS_ECANCELLED (GrantTokenImport), a revoked one OS_EINVALPARAMS,
 *     as its record is gone then.
 *   - A revoke of an unused token lets go of the resource. A revoke of a used
 *     token only frees the token, and the client's reference stays. A second
 *     revoke finds no token and returns OS_ENOENT (AcquireHandleReference).
 *   - When the last reference of a resource is gone, its ID joins the list
 *     of reported IDs, once, as the kernel queues it for OSHandleReadCleanup.
 */

#ifndef __DISPLAY_TEST_HANDLES_H__
#define __DISPLAY_TEST_HANDLES_H__

#include <ddk/display/backend.h>

#define DISPLAY_TEST_HANDLES 32U

// The first resource ID and the first token ID of the fake handles. Each
// handle adds its index.
#define DISPLAY_TEST_RESOURCE_BASE 5000U
#define DISPLAY_TEST_TOKEN_BASE 6000U

/**
 * The token of a fake handle.
 * Unused: The token holds the resource. Only its group can import it.
 * Imported: An import used it up. The module still holds the token itself.
 * Revoked: Revoke ended it before an import.
 * Freed: Revoke freed a used token.
 */
enum DisplayTestTokenState {
    DisplayTestTokenUnused,
    DisplayTestTokenImported,
    DisplayTestTokenRevoked,
    DisplayTestTokenFreed
};

/**
 * Live: The resource has a reference.
 * Reported: The last reference is gone, and the ID was reported.
 */
enum DisplayTestResourceState {
    DisplayTestResourceLive,
    DisplayTestResourceReported
};

/**
 * One fake session handle.
 * Principal: The group the token is for.
 * References: The token's reference while it is unused, then the client's.
 * RevokeCalls: Every Revoke of it, failed ones included.
 */
struct DisplayTestHandle {
    struct DisplaySessionHandle   Handle;
    uint64_t                      Principal;
    enum DisplayTestTokenState    Token;
    enum DisplayTestResourceState Resource;
    uint32_t                      References;
    uint32_t                      RevokeCalls;
};

/**
 * The fake handles of one service.
 * FailCreate, FailRevoke: When not OS_EOK, the next call of that kind
 *                         returns this error, and the value goes back to
 *                         OS_EOK. A failed revoke changes nothing.
 * BadToken: When set, the next Create makes a token with a wrong version,
 *           which os/convert/grants.h refuses to encode.
 * Reported: The IDs reported, oldest first. ReportedCount counts them all,
 *           and Delivered counts the ones the test gave to display-common.
 */
struct DisplayTestHandles {
    struct DisplayTestHandle Handles[DISPLAY_TEST_HANDLES];
    uint32_t                 Count;
    uint32_t                 CreateCalls;
    uint64_t                 LastPrincipal;
    oserr_t                  FailCreate;
    oserr_t                  FailRevoke;
    uint32_t                 BadToken;
    uuid_t                   Reported[DISPLAY_TEST_HANDLES];
    uint32_t                 ReportedCount;
    uint32_t                 Delivered;
};

/**
 * @brief The session handle calls with handles as their context.
 */
struct DisplaySessionHandleOps
DisplayTestHandleCalls(
    _In_ struct DisplayTestHandles* handles);

/**
 * @brief The fake handle of a resource ID, or NULL.
 */
struct DisplayTestHandle*
DisplayTestFindHandle(
    _In_ struct DisplayTestHandles* handles,
    _In_ uuid_t                     resourceId);

/**
 * @brief Imports a token for the group principal, as OSHandleImport does.
 * @param resourceOut Receives the resource of the client's new reference.
 * @return OS_EOK, OS_EINVALPARAMS for a token that names no live token,
 *         OS_EPERMISSIONS for another group, or OS_ECANCELLED for a used one.
 */
oserr_t
DisplayTestHandleImport(
    _In_  struct DisplayTestHandles* handles,
    _In_  const GrantToken_t*        token,
    _In_  uint64_t                   principal,
    _Out_ uuid_t*                    resourceOut);

/**
 * @brief Closes the client's reference to a resource, as OSHandleRelease or
 * the end of the client's process does. Aborts the test when the client has
 * no reference.
 */
void
DisplayTestHandleRelease(
    _In_ struct DisplayTestHandles* handles,
    _In_ uuid_t                     resourceId);

/**
 * @brief Takes the oldest reported ID the test has not delivered yet.
 * @return false when every reported ID was delivered.
 */
bool
DisplayTestNextReported(
    _In_  struct DisplayTestHandles* handles,
    _Out_ uuid_t*                    resourceOut);

/**
 * @brief Checks the end state of every handle after the service was
 * destroyed: each token was revoked exactly once, and no resource is held
 * by its token any more. Aborts the test otherwise.
 */
void
DisplayTestCheckHandles(
    _In_ const struct DisplayTestHandles* handles);

#endif //!__DISPLAY_TEST_HANDLES_H__
