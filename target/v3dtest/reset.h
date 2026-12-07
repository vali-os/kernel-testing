/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * V3D board test, the reset test: a job that hangs on purpose, so the
 * driver's hang check and its reset run, and then the clear job on the same
 * buffers and mappings, so the test sees that the GPU works after the reset.
 * Every line it logs starts with "v3d-reset:".
 *
 * The test uses the clear test's target, colour and lists (clear.h,
 * render_list.h) and one more list, the hang list. The list buffer holds the
 * clear test's whole list buffer image first and the hang list after it:
 *   0     The clear test's list buffer image, V3D_CLEAR_LIST_BYTES long,
 *         exactly as V3dClearBuildLists writes it.
 *   8192  The hang list: V3D_RESET_HANG_LIST_BYTES NOP packets.
 *   8208  Zero bytes up to the end of the buffer.
 * The GPU reads up to 1024 bytes past the end of a list before it stops
 * (Mesa's cle_readahead: 256 bytes on V3D 4.2, 1024 on 7.1). The clear
 * lists end far enough before byte 8192 that their read ahead stays inside
 * the clear image (see render_list.h), and the buffer leaves 1024 bytes and
 * more after the hang list. So neither list's read ahead reaches the other
 * list, and the clear part of the buffer holds the same bytes as in the
 * clear test, which passed on boards.
 *
 * Why the hang list hangs: it has no packet that ends the frame. The render
 * executor runs through the NOP packets to the end address of the job and
 * waits there for more commands, which never come. Its current address stops
 * moving and nothing raises the end of the job, so the driver's hang check
 * finds two equal readings in a row and resets the GPU. The job then ends
 * with OS_ETIMEOUT.
 */

#ifndef __V3D_RESET_H__
#define __V3D_RESET_H__

#include "clear.h"

// The NOP packet: opcode 1 and no fields, one byte, on V3D 4.2 and 7.1
// (Mesa's src/broadcom/cle/v3d_packet.xml).
#define V3D_RESET_NOP_OPCODE 1U

// Where the hang list lies in the list buffer, how long it is, and the size
// of the list buffer. See the top of this file.
#define V3D_RESET_HANG_LIST_OFFSET V3D_CLEAR_LIST_BYTES
#define V3D_RESET_HANG_LIST_BYTES  16U
#define V3D_RESET_LIST_BYTES       (V3D_CLEAR_LIST_BYTES + 4096U)

// The most the GPU reads past the end of a list (Mesa's cle_readahead).
#define V3D_RESET_READAHEAD_BYTES 1024U

/**
 * @brief One run of the reset test.
 * Clear: The run of the clear steps: the run, the buffers, the mappings and
 *        the clear lists.
 * HangWaitNs: How long the test waits for the hung job.
 * HangResult: The error the hung job ended with. Valid after the hang step
 *             saw the job end.
 * HangNs: How long the driver took from the submit of the hung job to its
 *         end, in nanoseconds. Valid with HangResult.
 * Image: The list buffer as the test writes it.
 */
struct V3dReset {
    struct V3dClear Clear;
    uint64_t        HangWaitNs;
    oserr_t         HangResult;
    uint64_t        HangNs;
    uint8_t         Image[V3D_RESET_LIST_BYTES];
};

/**
 * @brief Writes the hang list into an image of the list buffer: NOP packets
 * from V3D_RESET_HANG_LIST_OFFSET for V3D_RESET_HANG_LIST_BYTES. Nothing
 * else of the image changes.
 *
 * @param image The image of the list buffer.
 * @param length Length of image in bytes.
 * @return OS_EOK, or OS_EBUFFER when the image is shorter than
 *         V3D_RESET_LIST_BYTES. Nothing is written then.
 */
__EXTERN oserr_t
V3dResetBuildHangList(
    _InOut_ uint8_t* image,
    _In_    size_t   length);

/**
 * @brief Runs every step after the driver was found, and then releases what
 * the steps created, in reverse order, also after a failure. Every step logs
 * its result. reset->Clear.Run.Result holds the outcome afterwards.
 *
 * @param reset The run. Zeroed by the call.
 * @param transport How the driver is reached. Must stay valid during the call.
 * @param waitNs How long to wait for the clear job, in nanoseconds.
 * @param hangWaitNs How long to wait for the hung job, in nanoseconds. It
 *                   must cover the hang check and the reset.
 */
__EXTERN void
V3dResetRun(
    _Out_ struct V3dReset*               reset,
    _In_  const struct V3dTestTransport* transport,
    _In_  uint64_t                       waitNs,
    _In_  uint64_t                       hangWaitNs);

#endif //!__V3D_RESET_H__
