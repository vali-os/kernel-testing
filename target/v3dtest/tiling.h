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
 * V3D board test: where a pixel lies in a render target that Mesa stores in
 * the UIF layout without XOR ("UIF (No XOR)"), the layout of the recorded
 * triangle job.
 *
 * The layout, from the smallest part to the whole image:
 * - A microtile is 64 bytes of pixels, row after row. With 4 bytes for each
 *   pixel it is 4 by 4 pixels. Other pixel sizes give other shapes, see
 *   tiling.c.
 * - A UIF block is 2 by 2 microtiles, 256 bytes: the top left microtile
 *   first, then the top right, the bottom left and the bottom right. "Top"
 *   is the lower row numbers.
 * - The blocks form columns 4 blocks wide. In a column the blocks follow
 *   each other a row of 4 blocks at a time, from the first row of the image
 *   down to the last row of the padded height. The columns follow each other
 *   from left to right.
 * The padded height is the image height rounded up to whole blocks, and
 * sometimes more (Mesa's padded_height). The table of the job names it.
 *
 * Written from the description and the arithmetic of Mesa's
 * src/broadcom/common/v3d_tiling.c (v3d_get_uif_pixel_offset), which is MIT
 * licensed. graphics-v3d-triangle-tiling compares this with Mesa's own code.
 */

#ifndef __V3D_TILING_H__
#define __V3D_TILING_H__

#include <os/osdefs.h>

/**
 * @brief Checks that a target can be read with V3dTilingUifOffset: a pixel
 * size of 1, 2, 4, 8 or 16 bytes, a padded height of whole UIF blocks that
 * is at least the height, and a buffer that holds every block.
 *
 * @param bytesPerPixel Bytes for each pixel.
 * @param width, height Size of the image in pixels. Neither may be 0.
 * @param paddedHeight The padded height in pixels.
 * @param size Bytes from the target's first byte to the end of its buffer.
 * @return OS_EOK, or OS_EINVALPARAMS when one of the rules is broken.
 */
__EXTERN oserr_t
V3dTilingCheckUif(
    _In_ uint32_t bytesPerPixel,
    _In_ uint32_t width,
    _In_ uint32_t height,
    _In_ uint32_t paddedHeight,
    _In_ uint32_t size);

/**
 * @brief The byte offset of pixel (x, y) from the target's first byte.
 * The target must have passed V3dTilingCheckUif, and x and y must lie
 * inside it.
 *
 * @param bytesPerPixel Bytes for each pixel.
 * @param paddedHeight The padded height in pixels.
 * @param x Column of the pixel.
 * @param y Row of the pixel, from the first row in memory.
 */
__EXTERN uint32_t
V3dTilingUifOffset(
    _In_ uint32_t bytesPerPixel,
    _In_ uint32_t paddedHeight,
    _In_ uint32_t x,
    _In_ uint32_t y);

#endif //!__V3D_TILING_H__
