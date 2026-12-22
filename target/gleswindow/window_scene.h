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
 * GLES window test: the picture. Nothing here calls EGL or GLES, so the host
 * tests can check it on its own.
 *
 * All positions count from the top left corner of the screen, x to the right
 * and y down, in pixels. OpenGL counts y from the bottom, so the drawing code
 * converts.
 *
 * The picture of a frame:
 * - A background in one colour.
 * - A square of GLES_WINDOW_CORNER pixels in each corner: red at the top left,
 *   green at the top right, blue at the bottom left and yellow at the bottom
 *   right. A picture that is upside down, mirrored or has red and blue
 *   exchanged shows at a glance.
 * - A white triangle in the middle row that points up. It moves
 *   GLES_WINDOW_STEP pixels to the right with each frame, and starts again at
 *   the left when it reaches the right end.
 */

#ifndef __GLES_WINDOW_SCENE_H__
#define __GLES_WINDOW_SCENE_H__

#include <os/osdefs.h>
#include <stdint.h>

// Sizes in pixels. The window must be at least GLES_WINDOW_MIN_WIDTH by
// GLES_WINDOW_MIN_HEIGHT, so the squares and the triangle do not touch.
#define GLES_WINDOW_CORNER     128U
#define GLES_WINDOW_SHAPE      192U
#define GLES_WINDOW_STEP       8U
#define GLES_WINDOW_MIN_WIDTH  640U
#define GLES_WINDOW_MIN_HEIGHT 480U

// Colours as 0x00RRGGBB.
#define GLES_WINDOW_RED    0x00FF0000U
#define GLES_WINDOW_GREEN  0x0000FF00U
#define GLES_WINDOW_BLUE   0x000000FFU
#define GLES_WINDOW_YELLOW 0x00FFFF00U
#define GLES_WINDOW_WHITE  0x00FFFFFFU

#define GLES_WINDOW_CORNERS 4U
#define GLES_WINDOW_POINTS  16U

/**
 * @brief One frame.
 * Width, Height: The size of the window.
 * Background: The colour of the background.
 * Frame: The number of the frame, from 0. It gives the triangle its place.
 */
struct GlesWindowScene {
    uint32_t Width;
    uint32_t Height;
    uint32_t Background;
    uint32_t Frame;
};

/**
 * @brief A square of the picture.
 * Left, Top: Its top left pixel.
 * Color: Its colour.
 */
struct GlesWindowSquare {
    uint32_t Left;
    uint32_t Top;
    uint32_t Color;
};

/**
 * @brief A pixel that is checked, and the colour it must have.
 * Name: What the pixel belongs to, for the failure line.
 */
struct GlesWindowPoint {
    const char* Name;
    uint32_t    X;
    uint32_t    Y;
    uint32_t    Color;
};

/**
 * @brief The square in a corner. Each side is GLES_WINDOW_CORNER long.
 * @param corner 0 to GLES_WINDOW_CORNERS - 1: top left, top right, bottom
 *               left, bottom right.
 */
__EXTERN struct GlesWindowSquare
GlesWindowCorner(
    _In_ const struct GlesWindowScene* scene,
    _In_ uint32_t                      corner);

/**
 * @brief The square around the triangle. Each side is GLES_WINDOW_SHAPE long.
 * The triangle has its tip in the middle of the top side and its base on the
 * bottom side.
 */
__EXTERN struct GlesWindowSquare
GlesWindowShape(
    _In_ const struct GlesWindowScene* scene);

/**
 * @brief The pixels that are checked in a frame: the four outermost pixels of
 * the picture, the middle of each corner square, the first and the last row,
 * and pixels inside and next to the triangle that tell which way it points.
 * No pixel lies near an edge of the triangle.
 */
__EXTERN void
GlesWindowCheckPoints(
    _In_  const struct GlesWindowScene* scene,
    _Out_ struct GlesWindowPoint        points[GLES_WINDOW_POINTS]);

#endif //!__GLES_WINDOW_SCENE_H__
