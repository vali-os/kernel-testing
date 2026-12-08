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
 * V3D board test, the triangle test: the check of the drawn target and its
 * picture in the output.
 *
 * The check looks at one pixel in each 4 by 4 block of the target, the one
 * at (4 i + 2, 4 j + 2). A pixel at least 2 pixels inside the triangle must
 * hold the triangle colour, a pixel at least 2 pixels outside must hold the
 * clear colour. Pixels nearer to an edge are left out, because which of them
 * the GPU covers depends on its rasterization rules, which the test does not
 * model. Distances are measured from the pixel's centre, which is where GL
 * decides whether the triangle covers a pixel.
 *
 * The picture has one character for the same pixel of each block: '#' for
 * the triangle colour, '.' for the clear colour and '?' for anything else.
 * Its first line is the top of the image as GL draws it, which is the last
 * row of the target in memory, so the triangle stands on its base.
 *
 * Every pixel is read through the target's layout. A recorded job's target
 * is in the UIF layout (tiling.h) and must have passed V3dTriangleCheck
 * (triangle_load.h). The GLES read-back test (testing/target/glesreadback)
 * uses the same check and picture on what glReadPixels returns, which it
 * describes as a raster target: rows one after the other, no padding.
 */

#ifndef __V3D_TRIANGLE_IMAGE_H__
#define __V3D_TRIANGLE_IMAGE_H__

#include "triangle_job.h"

// The pixels of one character of the picture and of one checked pixel, in
// each direction, and where the checked pixel lies in its block.
#define V3D_TRIANGLE_PICTURE_STEP 4U
#define V3D_TRIANGLE_SAMPLE_INSET 2U

// Pixels whose centre lies nearer than this to an edge of the triangle are
// not checked.
#define V3D_TRIANGLE_EDGE_MARGIN 2U

/** Where a pixel lies against the triangle, for the check. */
enum V3dTrianglePlace {
    V3dTriangleInside,
    V3dTriangleOutside,
    V3dTriangleNearEdge
};

/**
 * @brief The outcome of the check.
 * Inside, Outside: Pixels checked against the triangle colour and against
 *                  the clear colour.
 * Mismatches: Checked pixels that hold the other value.
 * FirstX, FirstY, FirstValue, FirstExpected: The first of them, in the order
 *          of the rows in memory. Valid when Mismatches is not 0.
 */
struct V3dTriangleOutcome {
    uint32_t Inside;
    uint32_t Outside;
    uint32_t Mismatches;
    uint32_t FirstX;
    uint32_t FirstY;
    uint32_t FirstValue;
    uint32_t FirstExpected;
};

/**
 * @brief Where pixel (x, y) lies against the triangle of the job.
 */
__EXTERN enum V3dTrianglePlace
V3dTrianglePlaceOf(
    _In_ const struct V3dTriangleJob* job,
    _In_ uint32_t                     x,
    _In_ uint32_t                     y);

/**
 * @brief Reads pixel (x, y) of the target as a 32 bit little-endian word.
 * A target with V3dTriangleTilingRaster is read row by row, any other
 * target in the UIF layout without XOR.
 *
 * @param job The table.
 * @param buffer The target's whole buffer, at least its size long.
 * @param x, y The pixel, inside the target.
 */
__EXTERN uint32_t
V3dTrianglePixel(
    _In_ const struct V3dTriangleJob* job,
    _In_ const uint8_t*               buffer,
    _In_ uint32_t                     x,
    _In_ uint32_t                     y);

/**
 * @brief Checks the target's pixels as the header of this file describes.
 *
 * @param job The table.
 * @param buffer The target's whole buffer.
 * @param outcomeOut Receives the counts and the first wrong pixel.
 */
__EXTERN void
V3dTriangleCompare(
    _In_  const struct V3dTriangleJob* job,
    _In_  const uint8_t*               buffer,
    _Out_ struct V3dTriangleOutcome*   outcomeOut);

/**
 * @brief Writes one line of the picture.
 *
 * @param job The table.
 * @param buffer The target's whole buffer.
 * @param line The line, from 0 for the top line to the target's height / 4
 *             minus one for the bottom line.
 * @param text Receives the characters, terminated.
 * @param size Size of text. At least the target's width / 4 plus one.
 */
__EXTERN void
V3dTrianglePictureLine(
    _In_  const struct V3dTriangleJob* job,
    _In_  const uint8_t*               buffer,
    _In_  uint32_t                     line,
    _Out_ char*                        text,
    _In_  size_t                       size);

#endif //!__V3D_TRIANGLE_IMAGE_H__
