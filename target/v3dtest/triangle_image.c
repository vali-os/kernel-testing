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
 * V3D board test, the triangle test: the check of the target and the
 * picture. See triangle_image.h.
 *
 * How a pixel is placed against the triangle, with whole numbers only:
 * every coordinate is doubled, so the centre of pixel (x, y) is the point
 * (2x + 1, 2y + 1). For an edge from corner A to corner B, the value
 *   E = (Bx - Ax) * (Py - Ay) - (By - Ay) * (Px - Ax)
 * is the distance of point P from the line through A and B, times the
 * length of the edge, and its sign tells the side. E has the same sign on
 * the inside of all three edges once the corners go counterclockwise. So P
 * lies at least d inside when E >= d * |B - A| for every edge, and at least
 * d outside when E <= -d * |B - A| for one edge. Both sides are compared
 * squared, so no square root is needed.
 */

#include "tiling.h"
#include "triangle_image.h"

static uint32_t
__Expected(
    _In_ const struct V3dTriangleJob* job,
    _In_ enum V3dTrianglePlace        place)
{
    return place == V3dTriangleInside ? job->TriangleColor : job->ClearColor;
}

/**
 * @brief Where a point lies against one edge, in doubled coordinates.
 * @return 1 when it lies at least the margin on the inside, -1 when at least
 *         the margin on the outside, 0 in between.
 */
static int
__SideOfEdge(
    _In_ int64_t ax,
    _In_ int64_t ay,
    _In_ int64_t bx,
    _In_ int64_t by,
    _In_ int64_t px,
    _In_ int64_t py)
{
    int64_t edge = (bx - ax) * (py - ay) - (by - ay) * (px - ax);
    int64_t length = (bx - ax) * (bx - ax) + (by - ay) * (by - ay);
    int64_t margin = 2 * (int64_t)V3D_TRIANGLE_EDGE_MARGIN;

    if (edge * edge < margin * margin * length) {
        return 0;
    }
    return edge > 0 ? 1 : -1;
}

enum V3dTrianglePlace
V3dTrianglePlaceOf(
    _In_ const struct V3dTriangleJob* job,
    _In_ uint32_t                     x,
    _In_ uint32_t                     y)
{
    int64_t corners[3][2];
    int64_t area;
    int64_t px = 2 * (int64_t)x + 1;
    int64_t py = 2 * (int64_t)y + 1;
    int     insideEdges = 0;
    int     i;

    for (i = 0; i < 3; i++) {
        corners[i][0] = 2 * (int64_t)job->Corners[i][0];
        corners[i][1] = 2 * (int64_t)job->Corners[i][1];
    }

    // Twice the signed area. Negative means the corners go clockwise, and
    // then the inside of each edge is on the other side.
    area = (corners[1][0] - corners[0][0]) * (corners[2][1] - corners[0][1]) -
           (corners[1][1] - corners[0][1]) * (corners[2][0] - corners[0][0]);
    for (i = 0; i < 3; i++) {
        int from = area >= 0 ? i : (i + 1) % 3;
        int to = area >= 0 ? (i + 1) % 3 : i;
        int side = __SideOfEdge(corners[from][0], corners[from][1], corners[to][0], corners[to][1], px, py);

        if (side < 0) {
            return V3dTriangleOutside;
        }
        insideEdges += side;
    }
    return insideEdges == 3 ? V3dTriangleInside : V3dTriangleNearEdge;
}

uint32_t
V3dTrianglePixel(
    _In_ const struct V3dTriangleJob* job,
    _In_ const uint8_t*               buffer,
    _In_ uint32_t                     x,
    _In_ uint32_t                     y)
{
    const struct V3dTriangleTarget* target = &job->Target;
    const uint8_t*                  pixel;

    // A raster target holds the rows one after the other, the first row in
    // memory first, with no padding. glReadPixels gives that layout.
    if (target->Tiling == V3dTriangleTilingRaster) {
        pixel = buffer + target->Offset + ((size_t)y * target->Width + x) * target->BytesPerPixel;
    } else {
        pixel = buffer + target->Offset + V3dTilingUifOffset(target->BytesPerPixel, target->PaddedHeight, x, y);
    }
    return (uint32_t)pixel[0] | ((uint32_t)pixel[1] << 8) | ((uint32_t)pixel[2] << 16) | ((uint32_t)pixel[3] << 24);
}

void
V3dTriangleCompare(
    _In_  const struct V3dTriangleJob* job,
    _In_  const uint8_t*               buffer,
    _Out_ struct V3dTriangleOutcome*   outcomeOut)
{
    uint32_t x;
    uint32_t y;

    outcomeOut->Inside = 0;
    outcomeOut->Outside = 0;
    outcomeOut->Mismatches = 0;
    outcomeOut->FirstX = 0;
    outcomeOut->FirstY = 0;
    outcomeOut->FirstValue = 0;
    outcomeOut->FirstExpected = 0;

    for (y = V3D_TRIANGLE_SAMPLE_INSET; y < job->Target.Height; y += V3D_TRIANGLE_PICTURE_STEP) {
        for (x = V3D_TRIANGLE_SAMPLE_INSET; x < job->Target.Width; x += V3D_TRIANGLE_PICTURE_STEP) {
            enum V3dTrianglePlace place = V3dTrianglePlaceOf(job, x, y);
            uint32_t              value;

            if (place == V3dTriangleNearEdge) {
                continue;
            }
            if (place == V3dTriangleInside) {
                outcomeOut->Inside++;
            } else {
                outcomeOut->Outside++;
            }
            value = V3dTrianglePixel(job, buffer, x, y);
            if (value == __Expected(job, place)) {
                continue;
            }
            if (outcomeOut->Mismatches == 0) {
                outcomeOut->FirstX = x;
                outcomeOut->FirstY = y;
                outcomeOut->FirstValue = value;
                outcomeOut->FirstExpected = __Expected(job, place);
            }
            outcomeOut->Mismatches++;
        }
    }
}

void
V3dTrianglePictureLine(
    _In_  const struct V3dTriangleJob* job,
    _In_  const uint8_t*               buffer,
    _In_  uint32_t                     line,
    _Out_ char*                        text,
    _In_  size_t                       size)
{
    uint32_t lines = job->Target.Height / V3D_TRIANGLE_PICTURE_STEP;
    uint32_t y = (lines - 1U - line) * V3D_TRIANGLE_PICTURE_STEP + V3D_TRIANGLE_SAMPLE_INSET;
    uint32_t column = 0;
    uint32_t x;

    for (x = V3D_TRIANGLE_SAMPLE_INSET; x < job->Target.Width && column + 1U < size;
         x += V3D_TRIANGLE_PICTURE_STEP) {
        uint32_t value = V3dTrianglePixel(job, buffer, x, y);

        if (value == job->TriangleColor) {
            text[column] = '#';
        } else if (value == job->ClearColor) {
            text[column] = '.';
        } else {
            text[column] = '?';
        }
        column++;
    }
    text[column] = '\0';
}
