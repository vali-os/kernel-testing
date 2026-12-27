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
 * A stand-in for gallium_dri.dll in the EGL platform tests
 * - EGL calls the DRI frontend of Mesa for the screen, the contexts, the
 *   drawable of a window and the images. The frontend needs most of Mesa, so
 *   the host does not build it. This file stands in for it.
 * - It answers as the frontend, the V3D driver and the device layer do where
 *   the platform depends on it:
 *   - dri2_from_grant_token takes a live shared token once at a time, only
 *     XRGB8888, and only rows that fit the storage.
 *   - The render point of an image counts only jobs that a flush sent.
 *   - A flush with a throttle waits for the frame before, as dri_flush does.
 *     The wait is counted in ClientWaits.
 *   - Drawing asks the loader for the back buffer only after
 *     dri_invalidate_drawable. When the loader has none, the drawing goes on
 *     in the old image, as dri2_allocate_textures leaves it.
 *   - The screen can be made only while a graphics driver is there.
 *   - A graphics context holds the last image it drew into, after the window
 *     is gone too, until it is made current again or destroyed.
 *   - Without a graphics driver a job is lost, and no image can be made.
 * - The software screen is made only when the build has a software driver and no
 *   graphics driver was found before (pipe_loader_vali_probe_sw). A window must
 *   have no image loader there, as drisw.c would ask that one for the buffers.
 *   The driver draws into one buffer of its own, which it keeps over the swaps,
 *   and sends no job. driSwapBuffers gives the loader the whole buffer with
 *   putImage, with the length of its rows as the width, as
 *   dri_sw_displaytarget_display does. Without a current context, or before a
 *   buffer exists, it does nothing.
 * - Every draw checks that the display does not use the image. A violation
 *   is counted in WrongDraws.
 * - Each image has pixels, which gl_standin.c draws and reads.
 */

#ifndef __EGL_WINDOW_DRI_FRONTEND_H__
#define __EGL_WINDOW_DRI_FRONTEND_H__

#include <os/osdefs.h>
#include <os/types/grants.h>
#include <stdbool.h>
#include <stdint.h>

#include "mesa_interface.h"

/**
 * Pixels: Width times Height words 0x00RRGGBB, the top row of the screen
 *         first.
 */
struct DriFrontendTarget {
    uint32_t  Width;
    uint32_t  Height;
    uint32_t* Pixels;
};

/** Which call of the frontend fails next. The value goes back to None. */
enum DriFrontendFault {
    DriFrontendFaultNone,
    DriFrontendFaultImport,
    DriFrontendFaultRenderPoint,
    /** The next flush sends its job, but the graphics service never gets it. */
    DriFrontendFaultSubmitLost,
    /** The software driver has no buffer, so the next swap copies nothing. */
    DriFrontendFaultNoFrame
};

extern enum DriFrontendFault g_driFrontendFault;

/** @brief Tells whether a live image was made from this token. */
bool
DriFrontendHasImport(
    _In_ const GrantToken_t* token);

/** @brief Images of a display that the driver holds: imports that live. */
uint32_t
DriFrontendImports(void);

/**
 * @brief The number of the display image that the current window draws into,
 * in the display client.
 */
uint32_t
DriFrontendBackImage(void);

/** @brief The software loader of the current window, to call it as other parts of the driver do. */
const __DRIswrastLoaderExtension*
DriFrontendSoftwareLoader(
    _Out_ struct dri_drawable** drawableOut,
    _Out_ void**                privateOut);

/** @brief Checks that no screen, context, drawable or image is left. */
void
DriFrontendCheckReleased(void);

/**
 * @brief Draws into the window that is current: finds its back buffer and
 * notes a job for the next flush.
 * @return The pixels of the back buffer, or NULL when no window is current.
 */
struct DriFrontendTarget*
DriFrontendDraw(void);

/**
 * @brief Prepares a CPU read of the back buffer: sends what was drawn and
 * waits for it, as a mapping in the driver does.
 */
struct DriFrontendTarget*
DriFrontendRead(void);

#endif //!__EGL_WINDOW_DRI_FRONTEND_H__
