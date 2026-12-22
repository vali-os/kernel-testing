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
 * Display client OS stand-in
 * - Stands in for the libos calls the display client of Mesa makes
 *   (librt/mesa/src/vali/vali_display.c), and for the kernel behind them, on
 *   top of the fixture's fake session handles and test backend. The test
 *   process is the client, and its PID is its security group, as
 *   DisplayHostAuthenticate reports it.
 * - OSHandleImport imports a token through DisplayTestHandleImport, which
 *   answers as GrantTokenImport does. OSHandleRelease closes the client's
 *   reference through DisplayTestHandleRelease, so the kernel reports the
 *   resource when it was the last.
 * - SHMAttachToken attaches only a token that the test backend made with
 *   CreateImage for a storage that is still live, and only for the group
 *   the token names. Any other token answers OS_EINVALPARAMS, as a token
 *   whose record is gone, and another group OS_EPERMISSIONS. The attachment
 *   gets memory of its own of the token's length, as the backend's storage
 *   has none.
 * - SHMMap maps only inside the token range and never for execution, as
 *   SHMMap of a restricted token attachment does. SHMBuffer gives the
 *   memory once mapped. SHMRelease frees the attachment, and is a no-op for
 *   an empty handle.
 */

#ifndef __DISPLAY_TEST_OS_HOST_H__
#define __DISPLAY_TEST_OS_HOST_H__

#include "fixture.h"

#define DISPLAY_OS_HOST_ATTACHMENTS 32U

// The first handle ID of an attachment. Each attachment adds its index.
#define DISPLAY_OS_HOST_ATTACHMENT_BASE 9000U

enum DisplayOsHostAttachmentState {
    DisplayOsHostAttachmentFree,
    DisplayOsHostAttachmentAttached,
    DisplayOsHostAttachmentMapped
};

/**
 * One attachment of a token.
 * Storage: The storage of the test backend the token belongs to.
 * Bytes, Length: The memory of the attachment, Length bytes, the token's
 *                length.
 */
struct DisplayOsHostAttachment {
    enum DisplayOsHostAttachmentState State;
    struct DisplayTestStorage*        Storage;
    uint8_t*                          Bytes;
    size_t                            Length;
};

/**
 * Fixture: The fixture whose handles and backend the calls use.
 * Fail*: When not OS_EOK, the next call of that kind returns this error and
 *        does nothing, and the value goes back to OS_EOK.
 * Imports, Releases: Every OSHandleImport and OSHandleRelease that
 *                    succeeded.
 * LiveAttachments: Attachments that are not released.
 */
struct DisplayOsHost {
    struct DisplayTestFixture*     Fixture;
    oserr_t                        FailImport;
    oserr_t                        FailAttach;
    oserr_t                        FailMap;
    uint32_t                       Imports;
    uint32_t                       Releases;
    uint32_t                       Attaches;
    uint32_t                       LiveAttachments;
    struct DisplayOsHostAttachment Attachments[DISPLAY_OS_HOST_ATTACHMENTS];
};

extern struct DisplayOsHost g_displayOsHost;

/**
 * @brief Clears the stand-in and lets its calls use the fixture.
 */
void
DisplayOsHostStart(
    _In_ struct DisplayTestFixture* fixture);

/**
 * @brief Checks that every attachment was released. Aborts the test
 * otherwise.
 */
void
DisplayOsHostCheckReleased(void);

/**
 * @brief The attachment of a handle ID, or NULL.
 */
struct DisplayOsHostAttachment*
DisplayOsHostFindAttachment(
    _In_ uuid_t handleId);

#endif //!__DISPLAY_TEST_OS_HOST_H__
