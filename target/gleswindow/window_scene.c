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
 * GLES window test: the picture. See window_scene.h.
 */

#include "window_scene.h"

struct GlesWindowSquare
GlesWindowCorner(
    _In_ const struct GlesWindowScene* scene,
    _In_ uint32_t                      corner)
{
    static const uint32_t colors[GLES_WINDOW_CORNERS] = {
        GLES_WINDOW_RED, GLES_WINDOW_GREEN, GLES_WINDOW_BLUE, GLES_WINDOW_YELLOW
    };
    struct GlesWindowSquare square;

    square.Left = (corner & 1U) != 0 ? scene->Width - GLES_WINDOW_CORNER : 0;
    square.Top = (corner & 2U) != 0 ? scene->Height - GLES_WINDOW_CORNER : 0;
    square.Color = colors[corner];
    return square;
}

struct GlesWindowSquare
GlesWindowShape(
    _In_ const struct GlesWindowScene* scene)
{
    // The number of places the triangle takes before it starts again.
    uint32_t                places = (scene->Width - GLES_WINDOW_SHAPE) / GLES_WINDOW_STEP + 1U;
    struct GlesWindowSquare square;

    square.Left = (scene->Frame % places) * GLES_WINDOW_STEP;
    square.Top = (scene->Height - GLES_WINDOW_SHAPE) / 2U;
    square.Color = GLES_WINDOW_WHITE;
    return square;
}

void
GlesWindowCheckPoints(
    _In_  const struct GlesWindowScene* scene,
    _Out_ struct GlesWindowPoint        points[GLES_WINDOW_POINTS])
{
    static const char* squares[GLES_WINDOW_CORNERS] = {
        "top left square", "top right square", "bottom left square", "bottom right square"
    };
    static const char* pixels[GLES_WINDOW_CORNERS] = {
        "top left pixel", "top right pixel", "bottom left pixel", "bottom right pixel"
    };
    struct GlesWindowSquare shape = GlesWindowShape(scene);
    uint32_t                right = scene->Width - 1U;
    uint32_t                bottom = scene->Height - 1U;
    uint32_t                eighth = GLES_WINDOW_SHAPE / 8U;
    uint32_t                count = 0;
    uint32_t                i;

    for (i = 0; i < GLES_WINDOW_CORNERS; i++) {
        struct GlesWindowSquare square = GlesWindowCorner(scene, i);

        points[count++] = (struct GlesWindowPoint) {
            squares[i], square.Left + GLES_WINDOW_CORNER / 2U, square.Top + GLES_WINDOW_CORNER / 2U, square.Color
        };
        points[count++] = (struct GlesWindowPoint) {
            pixels[i], (i & 1U) != 0 ? right : 0, (i & 2U) != 0 ? bottom : 0, square.Color
        };
    }

    // The first and the last row, and the row where the last 64 line tile of
    // a 1080 line picture begins.
    points[count++] = (struct GlesWindowPoint) { "first row", scene->Width / 2U, 0, scene->Background };
    points[count++] = (struct GlesWindowPoint) { "last row", scene->Width / 2U, bottom, scene->Background };
    points[count++] = (struct GlesWindowPoint) {
        "last tile row", scene->Width / 2U, bottom & ~63U, scene->Background
    };

    // The triangle is narrow at the top and wide at the bottom.
    points[count++] = (struct GlesWindowPoint) {
        "triangle", shape.Left + GLES_WINDOW_SHAPE / 2U, shape.Top + GLES_WINDOW_SHAPE / 2U, shape.Color
    };
    points[count++] = (struct GlesWindowPoint) {
        "triangle base, left", shape.Left + eighth, shape.Top + GLES_WINDOW_SHAPE - eighth / 2U, shape.Color
    };
    points[count++] = (struct GlesWindowPoint) {
        "triangle base, right", shape.Left + 7U * eighth, shape.Top + GLES_WINDOW_SHAPE - eighth / 2U, shape.Color
    };
    points[count++] = (struct GlesWindowPoint) {
        "left of the triangle tip", shape.Left + eighth, shape.Top + eighth, scene->Background
    };
    points[count++] = (struct GlesWindowPoint) {
        "right of the triangle tip", shape.Left + 7U * eighth, shape.Top + eighth, scene->Background
    };
}
