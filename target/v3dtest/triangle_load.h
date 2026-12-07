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
 * V3D board test, the triangle test: checking a recorded job and loading
 * its buffers.
 *
 * Loading a buffer means: copy the recorded bytes, zero the rest of the
 * buffer, and then write into every address field of the buffer the GPU
 * address that the driver gave the field's target buffer, plus the field's
 * offset. The recorded bytes hold the addresses of the recording, which mean
 * nothing on the board.
 */

#ifndef __V3D_TRIANGLE_LOAD_H__
#define __V3D_TRIANGLE_LOAD_H__

#include "triangle_job.h"

// The most buffers a table may have. The number comes from the recorder,
// which tells at most 15 buffers apart (RECORD_MAX_BUFFERS in
// testing/v3drecord/recorder.c). The program holds a buffer and a mapping for
// each, and V3D_TEST_MAX_HELD in test_run.h has room for them.
#define V3D_TRIANGLE_MAX_BUFFERS 15U

// The largest buffer the V3D service creates: 256 MiB
// (docs/graphics-v3d-module-design.md, section 6.9).
#define V3D_TRIANGLE_MAX_BUFFER_BYTES (256U * 1024U * 1024U)

// The largest side of the target. The picture in the output has one
// character for each 4 by 4 pixels, and a line of the log holds 16 of them
// easily.
#define V3D_TRIANGLE_MAX_SIDE 64U

// Longest reason V3dTriangleCheck gives.
#define V3D_TRIANGLE_REASON_BYTES 120U

/**
 * @brief The recorded job of a GPU version.
 * @param version 42 or 71, as V3dTestVersionFromIdentity gives it.
 * @return The table, or NULL when no job was recorded for the version.
 */
__EXTERN const struct V3dTriangleJob*
V3dTriangleJobFor(
    _In_ uint32_t version);

/**
 * @brief Checks that a table can be loaded and read by this program. The
 * rules, each with a reason:
 * - the version is 42 or 71,
 * - 1 to V3D_TRIANGLE_MAX_BUFFERS buffers, each of 1 byte to
 *   V3D_TRIANGLE_MAX_BUFFER_BYTES, with at most Size recorded bytes, and
 *   bytes exactly when ByteCount is not 0,
 * - exactly one buffer of each role but other data, and the lists, the tile
 *   ranges and the target lie in the buffer of their role,
 * - a start lies inside its buffer, an end at 1 to Size bytes, and an end
 *   in the buffer of its start lies after the start,
 * - the tile ranges are not empty and lie inside their buffers,
 * - every address field lies inside its buffer, after the field before it,
 *   and points into a buffer of the job, at most just past its end,
 * - the target is stored as UIF without XOR, passes V3dTilingCheckUif, and
 *   its sides are multiples of 4 up to V3D_TRIANGLE_MAX_SIDE,
 * - the corners lie inside the target, and the two colours differ.
 *
 * @param job The table.
 * @param reason Receives what is wrong, terminated. Unchanged on success.
 * @param size Size of reason in bytes. Must not be zero.
 * @return OS_EOK, OS_ENOTSUPPORTED for a target in another layout, or
 *         OS_EINVALPARAMS for any other broken rule.
 */
__EXTERN oserr_t
V3dTriangleCheck(
    _In_  const struct V3dTriangleJob* job,
    _Out_ char*                        reason,
    _In_  size_t                       size);

/**
 * @brief Loads one buffer: the recorded bytes, zero up to the buffer's size,
 * and every address field of the buffer set.
 *
 * @param job The table. Must have passed V3dTriangleCheck.
 * @param index The buffer.
 * @param addresses The GPU address of every buffer of the job, by buffer.
 *                  Each buffer must lie below 4 GiB.
 * @param bytes Receives the buffer.
 * @param length Length of bytes. At least the buffer's size.
 * @param fieldsOut Receives the number of address fields that were set.
 * @return OS_EOK, or OS_EINVALPARAMS for an index outside the job or a
 *         length that is too short. Nothing is written then.
 */
__EXTERN oserr_t
V3dTriangleLoadBuffer(
    _In_  const struct V3dTriangleJob* job,
    _In_  uint32_t                     index,
    _In_  const uint32_t*              addresses,
    _Out_ uint8_t*                     bytes,
    _In_  size_t                       length,
    _Out_ uint32_t*                    fieldsOut);

/**
 * @brief Whether a buffer must be written before the job: it has recorded
 * bytes or address fields. Every other buffer of a job is all zero, which
 * is how the service creates buffers (graphics.gr, create_buffer).
 *
 * @param job The table. Must have passed V3dTriangleCheck.
 * @param index The buffer. Must be inside the job.
 */
__EXTERN bool
V3dTriangleBufferHasContent(
    _In_ const struct V3dTriangleJob* job,
    _In_ uint32_t                     index);

/**
 * @brief The access mode a job gives a buffer of this role: 1 (Read) for the
 * lists and the other data, which the GPU reads, and 2 (Write) for the tile
 * allocation, the tile state and the render target, which it writes.
 */
__EXTERN uint32_t
V3dTriangleAccessMode(
    _In_ enum V3dTriangleRole role);

/**
 * @brief The name of a role for the output, for example "binning list".
 */
__EXTERN const char*
V3dTriangleRoleName(
    _In_ enum V3dTriangleRole role);

#endif //!__V3D_TRIANGLE_LOAD_H__
