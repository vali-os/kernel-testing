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
 * GLES read-back test: the scene it draws, and the check of the pixels that
 * glReadPixels returned.
 *
 * The scene is the one of the V3D board test's triangle test and of the
 * recorder's GLES program (testing/v3drecord/triangle_gles.c): a 64 by 64
 * target cleared to 0x00FFFF00 and a triangle in 0xFF0000FF with its corners
 * at (16,16), (48,16) and (32,48). It is described with the triangle test's
 * own structure, so the check and the picture are the triangle test's code
 * (testing/target/v3dtest/triangle_image.h). Only the layout differs:
 * glReadPixels returns the rows one after the other, the bottom row first,
 * which is a raster target there.
 *
 * readback_check.c also holds GlesReadbackFail (glesreadback.h). Nothing in
 * it calls EGL or GLES, so the host test can check it on made up pixels.
 */

#ifndef __GLES_READBACK_CHECK_H__
#define __GLES_READBACK_CHECK_H__

#include <stdbool.h>
#include "glesreadback.h"
#include "triangle_image.h"

// The size of the target in pixels, and of what glReadPixels returns for it
// in bytes (RGBA, one byte for each channel).
#define GLES_READBACK_SIZE        64U
#define GLES_READBACK_PIXEL_BYTES 4U
#define GLES_READBACK_BYTES       (GLES_READBACK_SIZE * GLES_READBACK_SIZE * GLES_READBACK_PIXEL_BYTES)

// The byte the program fills its pixel buffer with before glReadPixels. A
// pixel that still holds 0xA5A5A5A5 afterwards was not written by it. The
// value is neither colour of the scene.
#define GLES_READBACK_FILL_BYTE 0xA5U

// The scene: the target as a raster target, the two colours and the corners.
extern const struct V3dTriangleJob g_glesReadbackScene;

/**
 * @brief Logs the picture of the pixels and checks them, as the triangle
 * test does: a pixel at least 2 pixels inside the triangle must hold the
 * triangle colour, one at least 2 pixels outside the clear colour. The
 * picture comes first, so the log shows what was drawn also when the check
 * fails. Records a failure of the compare step in result.
 *
 * @param pixels What glReadPixels returned for the whole target,
 *               GLES_READBACK_BYTES long.
 * @param result The result to update.
 * @return true when every checked pixel holds its colour.
 */
__EXTERN bool
GlesReadbackCheck(
    _In_    const uint8_t*             pixels,
    _InOut_ struct GlesReadbackResult* result);

#endif //!__GLES_READBACK_CHECK_H__
