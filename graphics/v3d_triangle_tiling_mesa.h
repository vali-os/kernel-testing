/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_V3D_TRIANGLE_TILING_MESA_H__
#define __GRAPHICS_V3D_TRIANGLE_TILING_MESA_H__

/**
 * Mesa's own tiling code (src/broadcom/common/v3d_tiling.c), compiled for
 * the host, behind an interface of plain C types: Mesa's headers and the
 * Vali headers do not mix. graphics-v3d-triangle-tiling stores an image with
 * it and reads every pixel back with the board program's tiling.c.
 */
#include <stdint.h>

/**
 * @brief Stores an image of width by height pixels, row after row in
 * pixels, into tiled, in the UIF layout without XOR, as Mesa stores a
 * texture it uploads (v3d_store_tiled_image).
 *
 * @param tiled The tiled image. Must hold the whole padded layout.
 * @param pixels The image, rows of width * bytesPerPixel bytes.
 * @param bytesPerPixel 1, 2, 4, 8 or 16.
 * @param paddedHeight The padded height in pixels (Mesa's padded_height).
 * @param width, height Size of the image in pixels.
 */
void
v3d_triangle_mesa_store_uif(
    uint8_t*       tiled,
    const uint8_t* pixels,
    uint32_t       bytesPerPixel,
    uint32_t       paddedHeight,
    uint32_t       width,
    uint32_t       height);

/** @brief Mesa's microtile width and height for a pixel size (v3d_utile_width, v3d_utile_height). */
uint32_t
v3d_triangle_mesa_utile_width(
    uint32_t bytesPerPixel);

uint32_t
v3d_triangle_mesa_utile_height(
    uint32_t bytesPerPixel);

#endif
