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
 * V3D board test, the triangle test: the tables of the recorded job.
 *
 * The triangle job is not written by hand. Mesa's V3D driver made it on the
 * host, and testing/v3drecord/record.py turned it into one table for each
 * GPU version: triangle_job_v42.c and triangle_job_v71.c. Those two files
 * are generated. This header is written by hand and describes what they
 * hold.
 *
 * What a table holds:
 * - Every buffer of the job: its size, its role, and its bytes as Mesa left
 *   them when it sent the job. The bytes end at the last byte that is not
 *   zero. The rest of the buffer is zero.
 * - The address fields: the places in the bytes where Mesa wrote a GPU
 *   address. Each one names the buffer the address points into and the
 *   offset into it. The program writes the GPU address the driver gave that
 *   buffer, plus the offset, into each place before it sends the job.
 * - The job: where the binning list and the render list start and end, and
 *   the tile allocation and the tile state, each as a buffer and an offset.
 * - The render target: its buffer, the layout Mesa stores it in, and its
 *   size. Mesa stores render targets in a tiled layout, not row by row.
 * - What the GPU should draw: the clear colour, the triangle colour and the
 *   three corners of the triangle.
 *
 * Buffer numbers in a table are positions in its Buffers array, in the order
 * Mesa created the buffers. Offsets are in bytes from the start of a buffer.
 */

#ifndef __V3D_TRIANGLE_JOB_H__
#define __V3D_TRIANGLE_JOB_H__

#include <os/osdefs.h>

/**
 * What a buffer is for. The role picks the access mode of the job (see
 * modules/graphics/v3d/README.md, "Rules for a command list job"): the GPU
 * reads the lists and the other data, and writes the tile allocation, the
 * tile state and the render target.
 */
enum V3dTriangleRole {
    V3dTriangleRoleBinningList,
    V3dTriangleRoleRenderList,
    V3dTriangleRoleTileAllocation,
    V3dTriangleRoleTileState,
    V3dTriangleRoleRenderTarget,
    V3dTriangleRoleOtherData
};

/**
 * The memory layouts of a render target, by Mesa's names of the store
 * formats (enum V3D_MEMORY_FORMAT in src/broadcom/cle/v3d_packet.xml). The
 * program can read only V3dTriangleTilingUifNoXor (see tiling.h). The others
 * are named so a table that holds one of them is refused by name. The GLES
 * read-back test (testing/target/glesreadback) describes the pixels that
 * glReadPixels returns as a V3dTriangleTilingRaster target.
 */
enum V3dTriangleTiling {
    V3dTriangleTilingRaster,
    V3dTriangleTilingUifNoXor,
    V3dTriangleTilingUifXor
};

/**
 * @brief One buffer of the job.
 * Role: What the buffer is for.
 * Size: The size to create it with, in bytes.
 * Bytes: Its first ByteCount bytes, as Mesa left them. NULL when ByteCount
 *        is 0. Every byte from ByteCount to Size is zero.
 * ByteCount: Number of bytes in Bytes.
 */
struct V3dTriangleBuffer {
    enum V3dTriangleRole Role;
    uint32_t             Size;
    const uint8_t*       Bytes;
    uint32_t             ByteCount;
};

/**
 * @brief One address field: a 32 bit little-endian word in a buffer that
 * holds a GPU address.
 * Buffer, Offset: Where the word is.
 * Target: The buffer the address points into.
 * TargetOffset: What is added to the GPU address of Target. It includes the
 *               low bits of other fields of the packet that share the word,
 *               for example the thread flags next to a shader address.
 * Name: Mesa's name of the field, as packet.field, for the output.
 */
struct V3dTriangleAddress {
    uint32_t    Buffer;
    uint32_t    Offset;
    uint32_t    Target;
    uint32_t    TargetOffset;
    const char* Name;
};

/**
 * @brief A place in a buffer: the start or the end of a list. An end is the
 * offset just after the last command, so it may equal the buffer's size.
 */
struct V3dTrianglePosition {
    uint32_t Buffer;
    uint32_t Offset;
};

/** @brief A range of bytes in a buffer. */
struct V3dTriangleRange {
    uint32_t Buffer;
    uint32_t Offset;
    uint32_t Length;
};

/**
 * @brief The render target.
 * Buffer, Offset: Where its first byte is.
 * Tiling: The layout Mesa stores it in.
 * Width, Height: Its size in pixels.
 * BytesPerPixel: Bytes for each pixel. 4 for the 8 bit RGBA format.
 * PaddedHeight: The height in pixels that the layout is laid out for, a
 *               whole number of UIF blocks (Mesa's padded_height). 0 for
 *               the raster layout.
 */
struct V3dTriangleTarget {
    uint32_t               Buffer;
    uint32_t               Offset;
    enum V3dTriangleTiling Tiling;
    uint32_t               Width;
    uint32_t               Height;
    uint32_t               BytesPerPixel;
    uint32_t               PaddedHeight;
};

/**
 * @brief The recorded job of one GPU version.
 * Version: 42 or 71.
 * Buffers, BufferCount: The buffers, in the order Mesa created them.
 * Addresses, AddressCount: The address fields, by buffer and offset.
 * BinningStart, BinningEnd, RenderingStart, RenderingEnd: The lists, as the
 *          submit named them (bcl_start, bcl_end, rcl_start, rcl_end).
 * TileAllocation: The memory the binner fills with tile lists (qma, qms).
 * TileState: The tile state array (qts). Its length is the rest of its
 *            buffer, as Mesa's device layer for Vali gives it.
 * Target: The render target.
 * ClearColor, TriangleColor: The colours as the 32 bit little-endian word of
 *          one pixel in memory: red in bits 0 to 7, green in 8 to 15, blue
 *          in 16 to 23, alpha in 24 to 31.
 * Corners: The corners of the triangle as x, y in pixels. y counts rows from
 *          the first row of the target in memory, which is GL's bottom row.
 */
struct V3dTriangleJob {
    uint32_t                         Version;
    const struct V3dTriangleBuffer*  Buffers;
    uint32_t                         BufferCount;
    const struct V3dTriangleAddress* Addresses;
    uint32_t                         AddressCount;
    struct V3dTrianglePosition       BinningStart;
    struct V3dTrianglePosition       BinningEnd;
    struct V3dTrianglePosition       RenderingStart;
    struct V3dTrianglePosition       RenderingEnd;
    struct V3dTriangleRange          TileAllocation;
    struct V3dTriangleRange          TileState;
    struct V3dTriangleTarget         Target;
    uint32_t                         ClearColor;
    uint32_t                         TriangleColor;
    uint32_t                         Corners[3][2];
};

// The recorded jobs, in triangle_job_v42.c and triangle_job_v71.c.
extern const struct V3dTriangleJob g_v3dTriangle42;
extern const struct V3dTriangleJob g_v3dTriangle71;

#endif //!__V3D_TRIANGLE_JOB_H__
