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
 * GLES compose test: what each scene shows and uploads. See scene.h.
 */

#include "scene.h"

// The space that the desktop layout keeps free at the edges of the screen, together for
// two opposite edges. It leaves room for the shadows.
#define __DESKTOP_MARGIN 80

// The rows of the desktop layout. Two windows that follow each other are in different
// rows and overlap.
#define __DESKTOP_ROWS 3U

// The largest step from one window of the desktop to the next. On a very large screen the
// windows would not overlap without it.
#define __DESKTOP_MAX_STEP_X 300
#define __DESKTOP_MAX_STEP_Y 300

// The columns and rows of the grid. The step from one window to the next is half of a
// window. The grid is wider than a screen of 1920 pixels and is centred, so its outer
// columns are cut off a little there.
#define __GRID_COLUMNS 6U
#define __GRID_ROWS    (GLES_COMPOSE_GRID_WINDOWS / __GRID_COLUMNS)

// How far the moving surfaces go in one frame, in pixels.
#define __WINDOW_STEP_X 4U
#define __WINDOW_STEP_Y 2U
#define __CURSOR_STEP_X 7U
#define __CURSOR_STEP_Y 5U

// The picture of a window: a title bar, and lines of text that are drawn as blocks.
#define __TITLE_HEIGHT  20
#define __GLYPH_WIDTH   10
#define __GLYPH_HEIGHT  14
#define __TEXT_MARGIN   10

// The picture of the background: squares of two colours.
#define __SQUARE_SIZE 64

#define __OPAQUE          0xFF000000U
#define __TRANSLUCENT     0xB0000000U
#define __TITLE_COLOR     0x00406080U
#define __TEXT_COLOR      0x00E0E0E0U
#define __SQUARE_COLOR    0x00203050U
#define __OTHER_COLOR     0x00283A5EU
#define __CURSOR_COLOR    0x00FFFFFFU
#define __CURSOR_EDGE     0x00000000U

// The second picture has these bits turned around, so each of its pixels differs from the
// first picture.
#define __PICTURE_BITS 0x00181818U

const struct GlesComposeScene g_glesComposeScenes[GLES_COMPOSE_SCENES] = {
    { "idle",     GlesComposeLayoutEmpty,   GlesComposeUploadNone,       GlesComposeMotionNone },
    { "desktop",  GlesComposeLayoutDesktop, GlesComposeUploadNone,       GlesComposeMotionNone },
    { "terminal", GlesComposeLayoutDesktop, GlesComposeUploadWindow,     GlesComposeMotionNone },
    { "part",     GlesComposeLayoutDesktop, GlesComposeUploadLine,       GlesComposeMotionNone },
    { "full",     GlesComposeLayoutDesktop, GlesComposeUploadBackground, GlesComposeMotionNone },
    { "moving",   GlesComposeLayoutDesktop, GlesComposeUploadNone,       GlesComposeMotionWindowAndCursor },
    { "many",     GlesComposeLayoutGrid,    GlesComposeUploadNone,       GlesComposeMotionNone }
};

struct GlesComposeSurfaceShape
GlesComposeShape(
    _In_ uint32_t surface,
    _In_ int      screenWidth,
    _In_ int      screenHeight)
{
    struct GlesComposeSurfaceShape shape = {
        .Width = GLES_COMPOSE_WINDOW_WIDTH,
        .Height = GLES_COMPOSE_WINDOW_HEIGHT,
        .Pictures = 1U,
        .HasAlpha = surface == GLES_COMPOSE_TRANSLUCENT || surface == GLES_COMPOSE_CURSOR
    };

    if (surface == GLES_COMPOSE_BACKGROUND) {
        shape.Width = screenWidth;
        shape.Height = screenHeight;
    } else if (surface == GLES_COMPOSE_CURSOR) {
        shape.Width = GLES_COMPOSE_CURSOR_SIZE;
        shape.Height = GLES_COMPOSE_CURSOR_SIZE;
    }
    if (surface == GLES_COMPOSE_BACKGROUND || surface == GLES_COMPOSE_TOP) {
        shape.Pictures = 2U;
    }
    return shape;
}

/** A window: each one has its own colour. */
static uint32_t
__WindowPixel(
    _In_ uint32_t surface,
    _In_ int      x,
    _In_ int      y)
{
    uint32_t alpha = surface == GLES_COMPOSE_TRANSLUCENT ? __TRANSLUCENT : __OPAQUE;
    uint32_t body = 0x00301010U + surface * 0x00050307U;

    if (y < __TITLE_HEIGHT) {
        return alpha | __TITLE_COLOR;
    }
    if (x >= __TEXT_MARGIN && x < GLES_COMPOSE_WINDOW_WIDTH - __TEXT_MARGIN &&
        x % __GLYPH_WIDTH < __GLYPH_WIDTH - 3 && y % GLES_COMPOSE_LINE_HEIGHT < __GLYPH_HEIGHT &&
        (x / __GLYPH_WIDTH + y / GLES_COMPOSE_LINE_HEIGHT) % 7 != 0) {
        return alpha | __TEXT_COLOR;
    }
    return alpha | body;
}

/** The cursor: a triangle with its tip at the top left. Outside of it nothing is seen. */
static uint32_t
__CursorPixel(
    _In_ int x,
    _In_ int y)
{
    int distance = GLES_COMPOSE_CURSOR_SIZE - 1 - x - y;

    if (distance < 0) {
        return 0;
    }
    return __OPAQUE | (distance < 2 || x < 2 || y < 2 ? __CURSOR_EDGE : __CURSOR_COLOR);
}

uint32_t
GlesComposePixel(
    _In_ uint32_t surface,
    _In_ uint32_t picture,
    _In_ int      x,
    _In_ int      y)
{
    uint32_t pixel;

    if (surface == GLES_COMPOSE_CURSOR) {
        return __CursorPixel(x, y);
    }
    if (surface == GLES_COMPOSE_BACKGROUND) {
        pixel = __OPAQUE | ((x / __SQUARE_SIZE + y / __SQUARE_SIZE) % 2 == 0 ? __SQUARE_COLOR : __OTHER_COLOR);
    } else {
        pixel = __WindowPixel(surface, x, y);
    }
    return picture == 0 ? pixel : pixel ^ __PICTURE_BITS;
}

/**
 * @brief A place that goes from 0 to range and back again.
 * @param distance How far the surface has moved in total.
 * @param range The last place. 0 keeps the surface at 0.
 */
static int
__Bounce(
    _In_ uint32_t distance,
    _In_ int      range)
{
    int place;

    if (range <= 0) {
        return 0;
    }
    place = (int)(distance % (2U * (uint32_t)range));
    return place <= range ? place : 2 * range - place;
}

static int
__Smaller(
    _In_ int first,
    _In_ int second)
{
    return first < second ? first : second;
}

static struct GlesComposeItem
__Window(
    _In_ uint32_t index,
    _In_ int      x,
    _In_ int      y)
{
    struct GlesComposeItem item = {
        .Surface = GLES_COMPOSE_WINDOW + index,
        .X = x,
        .Y = y,
        .Width = GLES_COMPOSE_WINDOW_WIDTH,
        .Height = GLES_COMPOSE_WINDOW_HEIGHT,
        .HasShadow = true
    };
    return item;
}

static uint32_t
__DesktopItems(
    _In_  const struct GlesComposeScene* scene,
    _In_  int                            screenWidth,
    _In_  int                            screenHeight,
    _In_  uint32_t                       frame,
    _Out_ struct GlesComposeItem*        items)
{
    int                    roomX = screenWidth - GLES_COMPOSE_WINDOW_WIDTH - __DESKTOP_MARGIN;
    int                    roomY = screenHeight - GLES_COMPOSE_WINDOW_HEIGHT - __DESKTOP_MARGIN;
    int                    stepX = __Smaller(roomX / (int)(GLES_COMPOSE_DESKTOP_WINDOWS - 1U), __DESKTOP_MAX_STEP_X);
    int                    stepY = __Smaller(roomY / (int)(__DESKTOP_ROWS - 1U), __DESKTOP_MAX_STEP_Y);
    struct GlesComposeItem cursor = {
        .Surface = GLES_COMPOSE_CURSOR,
        .X = screenWidth / 2,
        .Y = screenHeight / 2,
        .Width = GLES_COMPOSE_CURSOR_SIZE,
        .Height = GLES_COMPOSE_CURSOR_SIZE
    };
    struct GlesComposeItem* top = &items[GLES_COMPOSE_DESKTOP_WINDOWS - 1U];
    uint32_t                i;

    for (i = 0; i < GLES_COMPOSE_DESKTOP_WINDOWS; i++) {
        items[i] = __Window(i, __DESKTOP_MARGIN / 2 + (int)i * stepX,
                            __DESKTOP_MARGIN / 2 + (int)(i % __DESKTOP_ROWS) * stepY);
    }
    if (scene->Motion == GlesComposeMotionWindowAndCursor) {
        top->X = __Bounce(frame * __WINDOW_STEP_X, screenWidth - top->Width);
        top->Y = __Bounce(frame * __WINDOW_STEP_Y, screenHeight - top->Height);
        cursor.X = __Bounce(frame * __CURSOR_STEP_X, screenWidth - cursor.Width);
        cursor.Y = __Bounce(frame * __CURSOR_STEP_Y, screenHeight - cursor.Height);
    }
    items[GLES_COMPOSE_DESKTOP_WINDOWS] = cursor;
    return GLES_COMPOSE_DESKTOP_WINDOWS + 1U;
}

static uint32_t
__GridItems(
    _In_  int                     screenWidth,
    _In_  int                     screenHeight,
    _Out_ struct GlesComposeItem* items)
{
    int      stepX = GLES_COMPOSE_WINDOW_WIDTH / 2;
    int      stepY = GLES_COMPOSE_WINDOW_HEIGHT / 2;
    int      left = (screenWidth - stepX * (int)(__GRID_COLUMNS + 1U)) / 2;
    int      top = (screenHeight - stepY * (int)(__GRID_ROWS + 1U)) / 2;
    uint32_t i;

    for (i = 0; i < GLES_COMPOSE_GRID_WINDOWS; i++) {
        items[i] = __Window(i, left + (int)(i % __GRID_COLUMNS) * stepX, top + (int)(i / __GRID_COLUMNS) * stepY);
    }
    return GLES_COMPOSE_GRID_WINDOWS;
}

uint32_t
GlesComposeItems(
    _In_  const struct GlesComposeScene* scene,
    _In_  int                            screenWidth,
    _In_  int                            screenHeight,
    _In_  uint32_t                       frame,
    _Out_ struct GlesComposeItem         items[GLES_COMPOSE_SURFACES])
{
    struct GlesComposeItem background = {
        .Surface = GLES_COMPOSE_BACKGROUND,
        .Width = screenWidth,
        .Height = screenHeight
    };

    items[0] = background;
    switch (scene->Layout) {
        case GlesComposeLayoutDesktop:
            return 1U + __DesktopItems(scene, screenWidth, screenHeight, frame, &items[1]);
        case GlesComposeLayoutGrid:
            return 1U + __GridItems(screenWidth, screenHeight, &items[1]);
        case GlesComposeLayoutEmpty:
            break;
    }
    return 1U;
}

bool
GlesComposeUploadOf(
    _In_  const struct GlesComposeScene* scene,
    _In_  int                            screenWidth,
    _In_  int                            screenHeight,
    _In_  uint32_t                       frame,
    _Out_ struct GlesComposeUpload*      uploadOut)
{
    uint32_t lines = GLES_COMPOSE_WINDOW_HEIGHT / GLES_COMPOSE_LINE_HEIGHT;

    // The scene starts with picture 0, so its first upload brings picture 1.
    switch (scene->Upload) {
        case GlesComposeUploadNone:
            return false;
        case GlesComposeUploadWindow:
            *uploadOut = (struct GlesComposeUpload) {
                .Surface = GLES_COMPOSE_TOP,
                .Picture = (frame + 1U) % 2U,
                .Width = GLES_COMPOSE_WINDOW_WIDTH,
                .Height = GLES_COMPOSE_WINDOW_HEIGHT
            };
            return true;
        case GlesComposeUploadLine:
            // The lines get the pixels of the other picture one by one, from the top.
            // After the last line the same begins again with the picture before.
            *uploadOut = (struct GlesComposeUpload) {
                .Surface = GLES_COMPOSE_TOP,
                .Picture = (frame / lines + 1U) % 2U,
                .Y = (int)(frame % lines) * GLES_COMPOSE_LINE_HEIGHT,
                .Width = GLES_COMPOSE_WINDOW_WIDTH,
                .Height = GLES_COMPOSE_LINE_HEIGHT
            };
            return true;
        case GlesComposeUploadBackground:
            *uploadOut = (struct GlesComposeUpload) {
                .Surface = GLES_COMPOSE_BACKGROUND,
                .Picture = (frame + 1U) % 2U,
                .Width = screenWidth,
                .Height = screenHeight
            };
            return true;
    }
    return false;
}
