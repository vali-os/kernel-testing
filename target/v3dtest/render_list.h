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
 * V3D board test, the clear test: the render target and the hand written
 * render list.
 *
 * The test clears one render target to a known colour with a render list of
 * its own. The list has no binning list in front of it. render_list.c writes
 * every packet by hand, one function for each packet. The layouts come from
 * Mesa's packet description (src/broadcom/cle/v3d_packet.xml), which names
 * every field with its first bit and its size. The host test
 * graphics-v3d-clear-list compares the bytes with what Mesa's own packer
 * makes from the same values.
 *
 * Layout of the list buffer (V3D_CLEAR_LIST_BYTES):
 *   0     The render list. The GPU starts here.
 *   2048  The generic tile list. The render list runs it once for each tile.
 *   4096  The tile list base. Zero bytes that nothing reads (see
 *         render_list.c), up to the end of the buffer.
 * The GPU reads up to 1024 bytes past the end of a list before it stops
 * (256 bytes on V3D 4.2). The gaps between the parts leave that room inside
 * the buffer.
 */

#ifndef __V3D_CLEAR_RENDER_LIST_H__
#define __V3D_CLEAR_RENDER_LIST_H__

#include <os/osdefs.h>

// The render target: 64 by 64 pixels, 4 bytes for each pixel, stored row
// after row with no padding ("raster" memory format). One row is 256 bytes,
// so pixel (x, y) starts at byte y * 256 + x * 4. 64 by 64 pixels is exactly
// one tile on both GPU versions, see render_list.c.
#define V3D_CLEAR_WIDTH           64U
#define V3D_CLEAR_HEIGHT          64U
#define V3D_CLEAR_BYTES_PER_PIXEL 4U
#define V3D_CLEAR_ROW_BYTES       (V3D_CLEAR_WIDTH * V3D_CLEAR_BYTES_PER_PIXEL)
#define V3D_CLEAR_TARGET_BYTES    (V3D_CLEAR_ROW_BYTES * V3D_CLEAR_HEIGHT)

// The largest row the store packet can name: its stride field is 20 bits.
#define V3D_CLEAR_MAX_ROW_BYTES   ((1U << 20) - 1U)

// The clear colour as the GPU keeps it for an 8 bit RGBA target: red in bits
// 0 to 7, green in 8 to 15, blue in 16 to 23 and alpha in 24 to 31. A store
// in the RGBA8 format writes the bytes in that order, so each pixel in memory
// reads 0x20 0xC0 0x40 0x80, which is this value as a little-endian word.
// Every byte differs, so a swap of two channels shows in the result. The
// clear test and the tests built on it use this colour. A test that clears
// two targets in one run gives the second one another colour.
#define V3D_CLEAR_COLOR 0x8040C020U

// How often a render list runs the supertile. Every test but the first jobs
// of the write-while-busy test (session.h) runs it once.
#define V3D_CLEAR_SUPERTILE_ONCE 1U

// The list buffer and where each part starts in it.
#define V3D_CLEAR_LIST_BYTES            8192U
#define V3D_CLEAR_RENDER_LIST_OFFSET    0U
#define V3D_CLEAR_TILE_LIST_OFFSET      2048U
#define V3D_CLEAR_TILE_LIST_BASE_OFFSET 4096U

/**
 * The GPU versions the test can write a render list for. The values are
 * those V3dTestVersionFromIdentity (test_run.h) gives.
 */
enum V3dClearVersion {
    V3dClearVersionUnknown = 0,
    V3dClearVersion42      = 42,
    V3dClearVersion71      = 71
};

/**
 * @brief The lists of one test job, as they are written into the list buffer.
 * Bytes: The whole list buffer. Bytes outside the two lists are zero.
 * RenderLength: Length of the render list, which starts at
 *               V3D_CLEAR_RENDER_LIST_OFFSET. The job's render list ends at
 *               that offset plus this length.
 * TileListLength: Length of the generic tile list, which starts at
 *                 V3D_CLEAR_TILE_LIST_OFFSET.
 */
struct V3dClearLists {
    uint8_t  Bytes[V3D_CLEAR_LIST_BYTES];
    uint32_t RenderLength;
    uint32_t TileListLength;
};

/**
 * @brief Writes the render list and the generic tile list that clear the
 * target to a colour and store it.
 *
 * @param version GPU version to write the packets for.
 * @param listAddress GPU address of the start of the list buffer. Must be a
 *                    multiple of 64, which every mapping is.
 * @param targetAddress GPU address of the render target.
 * @param color The clear colour, red in bits 0 to 7 (see V3D_CLEAR_COLOR).
 * @param supertileRuns How often the render list runs the supertile, which
 *                      stores the tile into the target and clears it again
 *                      each time. V3D_CLEAR_SUPERTILE_ONCE for a normal
 *                      clear. More runs give the same target and only keep
 *                      the GPU busy longer. Each run adds 3 bytes of render
 *                      list (see render_list.c).
 * @param listsOut Receives the list buffer image and the list lengths.
 * @return OS_EOK, OS_EINVALPARAMS for an unknown version, a list address
 *         that is not a multiple of 64 or no run, or OS_EBUFFER when a list
 *         does not fit in its part of the buffer.
 */
__EXTERN oserr_t
V3dClearBuildLists(
    _In_  enum V3dClearVersion   version,
    _In_  uint32_t               listAddress,
    _In_  uint32_t               targetAddress,
    _In_  uint32_t               color,
    _In_  uint32_t               supertileRuns,
    _Out_ struct V3dClearLists*  listsOut);

/**
 * @brief V3dClearBuildLists for a tile that lies in a larger raster image,
 * such as a display image: the store writes the 64 by 64 pixels of the tile
 * at targetAddress, with rows rowBytes apart. The pixels outside the tile
 * stay as they are.
 *
 * @param rowBytes Bytes from one row of the image to the next. At least
 *                 V3D_CLEAR_ROW_BYTES, at most V3D_CLEAR_MAX_ROW_BYTES and a
 *                 multiple of V3D_CLEAR_BYTES_PER_PIXEL.
 * @return As V3dClearBuildLists, and OS_EINVALPARAMS for a row length that
 *         breaks the rule above.
 */
__EXTERN oserr_t
V3dClearBuildListsWithStride(
    _In_  enum V3dClearVersion   version,
    _In_  uint32_t               listAddress,
    _In_  uint32_t               targetAddress,
    _In_  uint32_t               rowBytes,
    _In_  uint32_t               color,
    _In_  uint32_t               supertileRuns,
    _Out_ struct V3dClearLists*  listsOut);

#endif //!__V3D_CLEAR_RENDER_LIST_H__
