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
 * V3D board test: the UIF layout without XOR. See tiling.h for the layout.
 * The shapes of a microtile come from v3d_utile_width and v3d_utile_height
 * in Mesa's src/broadcom/common/v3d_tiling.c.
 */

#include "tiling.h"

// The bytes of one microtile, and of one UIF block (2 by 2 microtiles).
#define V3D_TILING_UTILE_BYTES 64U
#define V3D_TILING_BLOCK_BYTES 256U

// Blocks side by side in one column of the layout.
#define V3D_TILING_COLUMN_BLOCKS 4U

/**
 * The shape of a microtile for one pixel size. Its width times its height
 * times the pixel size is always 64 bytes.
 */
struct __UtileShape {
    uint32_t BytesPerPixel;
    uint32_t Width;
    uint32_t Height;
};

static const struct __UtileShape g_utileShapes[] = {
    { 1,  8, 8 },
    { 2,  8, 4 },
    { 4,  4, 4 },
    { 8,  4, 2 },
    { 16, 2, 2 }
};

static const struct __UtileShape*
__UtileShape(
    _In_ uint32_t bytesPerPixel)
{
    uint32_t i;

    for (i = 0; i < sizeof(g_utileShapes) / sizeof(g_utileShapes[0]); i++) {
        if (g_utileShapes[i].BytesPerPixel == bytesPerPixel) {
            return &g_utileShapes[i];
        }
    }
    return NULL;
}

oserr_t
V3dTilingCheckUif(
    _In_ uint32_t bytesPerPixel,
    _In_ uint32_t width,
    _In_ uint32_t height,
    _In_ uint32_t paddedHeight,
    _In_ uint32_t size)
{
    const struct __UtileShape* shape = __UtileShape(bytesPerPixel);
    uint64_t                   columnWidth;
    uint64_t                   columns;
    uint64_t                   bytes;

    if (shape == NULL || width == 0 || height == 0) {
        return OS_EINVALPARAMS;
    }
    if (paddedHeight < height || paddedHeight % (2U * shape->Height) != 0) {
        return OS_EINVALPARAMS;
    }

    // Every column holds 4 blocks in each block row of the padded height,
    // also the last column when the image ends inside it.
    columnWidth = (uint64_t)V3D_TILING_COLUMN_BLOCKS * 2U * shape->Width;
    columns = (width + columnWidth - 1U) / columnWidth;
    bytes = columns * V3D_TILING_COLUMN_BLOCKS * (paddedHeight / (2U * shape->Height)) * V3D_TILING_BLOCK_BYTES;
    if (bytes > size) {
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

uint32_t
V3dTilingUifOffset(
    _In_ uint32_t bytesPerPixel,
    _In_ uint32_t paddedHeight,
    _In_ uint32_t x,
    _In_ uint32_t y)
{
    const struct __UtileShape* shape = __UtileShape(bytesPerPixel);
    uint32_t                   blockWidth = 2U * shape->Width;
    uint32_t                   blockHeight = 2U * shape->Height;
    uint32_t                   blockRows = paddedHeight / blockHeight;
    uint32_t                   blockX = x / blockWidth;
    uint32_t                   blockY = y / blockHeight;
    uint32_t                   column = blockX / V3D_TILING_COLUMN_BLOCKS;
    uint32_t                   inBlockX = x % blockWidth;
    uint32_t                   inBlockY = y % blockHeight;
    uint32_t                   block;
    uint32_t                   utile;

    // The block: the whole columns to its left, the rows of 4 blocks above
    // it in its own column, and its place in its row.
    block = column * blockRows * V3D_TILING_COLUMN_BLOCKS + blockY * V3D_TILING_COLUMN_BLOCKS +
            blockX % V3D_TILING_COLUMN_BLOCKS;

    // The microtile in the block: right ones are 1 microtile later, bottom
    // ones 2 microtiles later.
    utile = (inBlockX >= shape->Width ? 1U : 0U) + (inBlockY >= shape->Height ? 2U : 0U);

    // The pixel in the microtile, row after row.
    return block * V3D_TILING_BLOCK_BYTES + utile * V3D_TILING_UTILE_BYTES +
           ((inBlockY % shape->Height) * shape->Width + inBlockX % shape->Width) * bytesPerPixel;
}
