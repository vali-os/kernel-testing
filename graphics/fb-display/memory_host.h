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
 * Framebuffer display tests: memory
 * - Stands in for the log, the boot framebuffer, SHM and the grant tokens of SHM.
 * - The framebuffer is an allocation of its exact size, so ASan stops a write past its
 *   end. Its bytes start as MEMORY_HOST_UNTOUCHED.
 * - SHM answers as the kernel does for what the module relies on. New memory is not
 *   zero unless SHM_CLEAN asks for it. A token needs a live attachment, a group or none
 *   as its target says, and a range inside the memory. An attach needs a token that is
 *   not revoked and the group it names. The pages live until the last attachment and
 *   the last token are gone. A token is revoked once, and an attachment released once.
 */

#ifndef __FB_DISPLAY_MEMORY_HOST_H__
#define __FB_DISPLAY_MEMORY_HOST_H__

#include <os/types/grants.h>
#include <os/types/video.h>
#include "check.h"

#define MEMORY_HOST_PAGE_SIZE 4096U
#define MEMORY_HOST_UNTOUCHED 0xCCU

/**
 * Fail*: When not OS_EOK, the next call of that kind returns this error and changes
 *        nothing, and the value goes back to OS_EOK.
 * NoMapping: The framebuffer cannot be mapped.
 * QueryStatus: The answer to BootVideoQuery.
 * Video, Pixels: The framebuffer of the firmware.
 * LiveBuffers, LiveTokens: SHM memory and SHM tokens that are not gone.
 * Errors, Warnings: Log lines of that level.
 * CreateOtherToken, RevokeOtherToken: The calls for tokens that are not for SHM.
 */
struct MemoryHost {
    oserr_t                 FailCreate;
    oserr_t                 FailRelease;
    oserr_t                 FailToken;
    oserr_t                 FailRevoke;
    bool                    NoMapping;
    oserr_t                 QueryStatus;
    OSBootVideoDescriptor_t Video;
    uint8_t*                Pixels;
    uint32_t                LiveBuffers;
    uint32_t                LiveTokens;
    uint32_t                Errors;
    uint32_t                Warnings;
    oserr_t                 (*CreateOtherToken)(uuid_t handleId, const GrantTokenOptions_t* options,
                                                   GrantToken_t* tokenOut);
    oserr_t                 (*RevokeOtherToken)(uuid_t tokenId);
};

extern struct MemoryHost g_memoryHost;

/** @brief Clears everything and makes a framebuffer for the mode. */
void
MemoryHostStart(
    _In_ const OSBootVideoDescriptor_t* video);

/** @brief Checks that no memory and no token is left, and frees the framebuffer. */
void
MemoryHostStop(void);

/** @brief A mode with 32 bits for each pixel, red at bit 16 and masks of 0xFF. */
OSBootVideoDescriptor_t
MemoryHostMode(
    _In_ uint32_t width,
    _In_ uint32_t height,
    _In_ uint32_t stride);

/** @brief How many log lines since MemoryHostStart have this text in them. */
uint32_t
MemoryHostLogged(
    _In_ const char* text);

/**
 * @brief A client attaches a token and maps all of its memory.
 * @param pixelsOut Receives the memory, which the module has mapped as well.
 * @return OS_EOK, OS_EINVALPARAMS for a token that is not there, or OS_EPERMISSIONS for
 *         another group than the token names.
 */
oserr_t
MemoryHostAttach(
    _In_  const GrantToken_t* token,
    _In_  uuid_t              group,
    _Out_ uint8_t**           pixelsOut);

/** @brief The client releases the memory of MemoryHostAttach. */
void
MemoryHostDetach(
    _In_ const uint8_t* pixels);

#endif //!__FB_DISPLAY_MEMORY_HOST_H__
