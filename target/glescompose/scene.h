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
 * GLES compose test: what each scene shows and uploads. Nothing here calls EGL, GLES or
 * the canvas, so the host test can check it on its own.
 *
 * All positions count from the top left corner of the screen, x to the right and y down,
 * in pixels. A window can lie partly outside of the screen.
 *
 * Surfaces: the program makes every surface once and uses it in all scenes.
 * - Surface 0 is the background. It has the size of the screen.
 * - Surfaces 1 to 24 are windows of 600x400. One of them is translucent.
 * - Surface 25 is the cursor of 32x32.
 */

#ifndef __GLES_COMPOSE_SCENE_H__
#define __GLES_COMPOSE_SCENE_H__

#include <os/osdefs.h>
#include <stdbool.h>
#include <stdint.h>

// The smallest screen that has room for the desktop scene.
#define GLES_COMPOSE_MIN_WIDTH  720
#define GLES_COMPOSE_MIN_HEIGHT 480

#define GLES_COMPOSE_WINDOW_WIDTH  600
#define GLES_COMPOSE_WINDOW_HEIGHT 400
#define GLES_COMPOSE_CURSOR_SIZE   32

// The height of one line of text, which is what the scene "part" uploads.
#define GLES_COMPOSE_LINE_HEIGHT 20

#define GLES_COMPOSE_DESKTOP_WINDOWS 6U
#define GLES_COMPOSE_GRID_WINDOWS    24U

#define GLES_COMPOSE_BACKGROUND 0U
#define GLES_COMPOSE_WINDOW     1U
#define GLES_COMPOSE_CURSOR     (GLES_COMPOSE_WINDOW + GLES_COMPOSE_GRID_WINDOWS)
#define GLES_COMPOSE_SURFACES   (GLES_COMPOSE_CURSOR + 1U)

// The translucent window, and the window on top of the desktop. The one on top gets the
// uploads and moves, as nothing but the cursor covers it.
#define GLES_COMPOSE_TRANSLUCENT (GLES_COMPOSE_WINDOW + 3U)
#define GLES_COMPOSE_TOP         (GLES_COMPOSE_WINDOW + GLES_COMPOSE_DESKTOP_WINDOWS - 1U)

#define GLES_COMPOSE_SCENES 7U

/** Which surfaces a scene shows. */
enum GlesComposeLayout {
    // The background alone.
    GlesComposeLayoutEmpty,
    // The background, six windows and the cursor.
    GlesComposeLayoutDesktop,
    // The background and 24 windows. Each one covers half of its neighbours.
    GlesComposeLayoutGrid
};

/** What a scene uploads in every frame. */
enum GlesComposeUploadKind {
    GlesComposeUploadNone,
    // The whole window on top.
    GlesComposeUploadWindow,
    // One line of text of the window on top.
    GlesComposeUploadLine,
    // The whole background.
    GlesComposeUploadBackground
};

/** What moves in a scene. */
enum GlesComposeMotion {
    GlesComposeMotionNone,
    // The window on top and the cursor, in every frame.
    GlesComposeMotionWindowAndCursor
};

/**
 * @brief One scene.
 * Name: Its name in the log.
 */
struct GlesComposeScene {
    const char*                Name;
    enum GlesComposeLayout     Layout;
    enum GlesComposeUploadKind Upload;
    enum GlesComposeMotion     Motion;
};

/**
 * @brief A surface that is drawn, and its place on the screen.
 * HasShadow: A window has a shadow, which is drawn before it.
 */
struct GlesComposeItem {
    uint32_t Surface;
    int      X;
    int      Y;
    int      Width;
    int      Height;
    bool     HasShadow;
};

/**
 * @brief An upload.
 * Surface: The surface that gets the pixels.
 * Picture: Which one of its two pictures they come from.
 * X, Y, Width, Height: The rectangle inside the surface.
 */
struct GlesComposeUpload {
    uint32_t Surface;
    uint32_t Picture;
    int      X;
    int      Y;
    int      Width;
    int      Height;
};

/**
 * @brief What a surface is made of.
 * Pictures: The number of pictures it has. A surface that a scene uploads has two, so an
 *           upload can always bring other pixels than the ones that are shown.
 * HasAlpha: The alpha of its pixels counts.
 */
struct GlesComposeSurfaceShape {
    int      Width;
    int      Height;
    uint32_t Pictures;
    bool     HasAlpha;
};

/** The scenes in the order they run. */
__EXTERN const struct GlesComposeScene g_glesComposeScenes[GLES_COMPOSE_SCENES];

/**
 * @brief Describes a surface.
 * @param surface 0 to GLES_COMPOSE_SURFACES - 1.
 */
__EXTERN struct GlesComposeSurfaceShape
GlesComposeShape(
    _In_ uint32_t surface,
    _In_ int      screenWidth,
    _In_ int      screenHeight);

/**
 * @brief The colour of a pixel of a surface, as 0xAARRGGBB. The colours are not multiplied
 * by their alpha. The two pictures of a surface differ in every pixel.
 */
__EXTERN uint32_t
GlesComposePixel(
    _In_ uint32_t surface,
    _In_ uint32_t picture,
    _In_ int      x,
    _In_ int      y);

/**
 * @brief Lists what a frame of a scene draws, from the bottom to the top.
 * @param frame The number of the frame in the scene, from 0. It gives moving surfaces
 *              their place.
 * @param items Receives the surfaces.
 * @return The number of surfaces.
 */
__EXTERN uint32_t
GlesComposeItems(
    _In_  const struct GlesComposeScene* scene,
    _In_  int                            screenWidth,
    _In_  int                            screenHeight,
    _In_  uint32_t                       frame,
    _Out_ struct GlesComposeItem         items[GLES_COMPOSE_SURFACES]);

/**
 * @brief Tells what a frame of a scene uploads. Every upload brings pixels that differ from
 * the ones the surface has, when the scene started with picture 0 of the surface.
 * @param frame The number of the frame in the scene, from 0.
 * @param uploadOut Receives the upload. Unchanged when there is none.
 * @return true when the frame uploads something.
 */
__EXTERN bool
GlesComposeUploadOf(
    _In_  const struct GlesComposeScene* scene,
    _In_  int                            screenWidth,
    _In_  int                            screenHeight,
    _In_  uint32_t                       frame,
    _Out_ struct GlesComposeUpload*      uploadOut);

#endif //!__GLES_COMPOSE_SCENE_H__
