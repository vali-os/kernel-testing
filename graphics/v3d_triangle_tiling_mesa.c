/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The interface of v3d_triangle_tiling_mesa.h, on Mesa's tiling code. Mesa
 * takes a stride for the tiled image, which it uses only for the raster
 * layout, and the stride of the plain image.
 */
#include "v3d_triangle_tiling_mesa.h"

#include "util/box.h"
#include "broadcom/common/v3d_tiling.h"

void
v3d_triangle_mesa_store_uif(
    uint8_t*       tiled,
    const uint8_t* pixels,
    uint32_t       bytesPerPixel,
    uint32_t       paddedHeight,
    uint32_t       width,
    uint32_t       height)
{
    struct pipe_box box = { .x = 0, .width = (int32_t)width, .y = 0, .height = (int32_t)height, .z = 0, .depth = 1 };

    v3d_store_tiled_image(tiled, width * bytesPerPixel, (void*)pixels, width * bytesPerPixel,
                          V3D_TILING_UIF_NO_XOR, (int)bytesPerPixel, paddedHeight, &box);
}

uint32_t
v3d_triangle_mesa_utile_width(
    uint32_t bytesPerPixel)
{
    return v3d_utile_width((int)bytesPerPixel);
}

uint32_t
v3d_triangle_mesa_utile_height(
    uint32_t bytesPerPixel)
{
    return v3d_utile_height((int)bytesPerPixel);
}
