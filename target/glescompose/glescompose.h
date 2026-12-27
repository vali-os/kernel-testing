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
 * GLES compose test: what the parts of the program share.
 *
 * The program draws scenes like those of a compositor with the canvas of the Vioarr server
 * and measures them. Its parts:
 * - glescompose.c: the order of the test, and the measurement of a scene.
 * - window.c: the EGL window.
 * - surfaces.c: the pixels in shared memory and their textures.
 * - scene.c, measure.c: the scenes and the numbers, without any call to the system.
 * - wake_job.c: the second job, which shows how long the first one holds the execution unit.
 * - main_vali.c or main_host.c: the entry of the platform. It supplies the three functions
 *   that each platform does differently.
 *
 * Every line the test writes starts with GLES_COMPOSE_PREFIX and is at most
 * GLES_COMPOSE_LINE_BYTES long, the most the Vali system log keeps of one message
 * (OSKERNELLOG_MESSAGE_MAX).
 */

#ifndef __GLES_COMPOSE_H__
#define __GLES_COMPOSE_H__

#include <EGL/egl.h>
#include <os/osdefs.h>
#include <os/types/handle.h>
#include <stdbool.h>
#include <stdint.h>
#include <vioarr_canvas.h>

#include "scene.h"

#define GLES_COMPOSE_PREFIX     "glescompose"
#define GLES_COMPOSE_LINE_BYTES 255U

// The longest reason of a failure. The summary adds the prefix, " FAIL at ", the step and
// ": " in front of it, which stays below GLES_COMPOSE_LINE_BYTES.
#define GLES_COMPOSE_REASON_BYTES 180U

/** How important a line is. A Vali line goes to the system log at this level. */
enum GlesComposeLevel {
    GlesComposeNotice,
    GlesComposeWarning,
    GlesComposeError
};

/** Where the test stands. */
enum GlesComposeVerdict {
    GlesComposeRunning,
    GlesComposePassed,
    GlesComposeFailed
};

/**
 * @brief The result of the test.
 * Step: The name of the first step or scene that failed. NULL unless Verdict is
 *       GlesComposeFailed.
 * Reason: Why it failed, terminated.
 */
struct GlesComposeResult {
    enum GlesComposeVerdict Verdict;
    const char*             Step;
    char                    Reason[GLES_COMPOSE_REASON_BYTES];
};

/** How far the EGL display got. It decides what the release undoes. */
enum GlesComposeDisplayState {
    GlesComposeDisplayClosed,
    GlesComposeDisplayInitialized
};

/**
 * @brief The window on output 0. Objects that are EGL_NO_* were not created.
 * Width, Height: Its size in pixels, which is the size of the screen.
 */
struct GlesComposeWindow {
    enum GlesComposeDisplayState DisplayState;
    EGLDisplay                   Display;
    EGLContext                   Context;
    EGLSurface                   Surface;
    int                          Width;
    int                          Height;
};

/**
 * @brief A surface with its pixels and its texture.
 * Shape: Its size, its number of pictures and whether its alpha counts.
 * Memory: The shared memory with its pictures, one after the other. The ID is
 *         UUID_INVALID when there is none.
 * Texture: NULL when it was not created.
 */
struct GlesComposeSurface {
    struct GlesComposeSurfaceShape Shape;
    OSHandle_t                     Memory;
    vioarr_texture_t*              Texture;
};

/////////////////////////////////////////////////////////////////////////////
// Supplied by the entry file of the platform.

/**
 * @brief Writes one line. A line longer than GLES_COMPOSE_LINE_BYTES is cut there.
 * @param format printf format of the whole line, without a line break.
 */
__EXTERN void
GlesComposeLog(
    _In_ enum GlesComposeLevel level,
    _In_ const char*           format,
    ...);

/**
 * @brief Reads the monotonic clock.
 * @param microsecondsOut Receives the time since some fixed point.
 * @return OS_EOK, or the failure of the clock. The caller logs it.
 */
__EXTERN oserr_t
GlesComposeNow(
    _Out_ uint64_t* microsecondsOut);

/**
 * @brief Asks the display service for the refresh rate of a window.
 * @param refreshOut Receives the rate in millihertz, never 0. 60 Hz is 60000.
 * @param stepOut Receives the name of the step that failed. Only valid on a failure.
 * @return OS_EOK, or the status of the step that failed. The caller logs it.
 */
__EXTERN oserr_t
GlesComposeReadRefresh(
    _In_  int          width,
    _In_  int          height,
    _Out_ uint32_t*    refreshOut,
    _Out_ const char** stepOut);

/////////////////////////////////////////////////////////////////////////////
// glescompose.c

/**
 * @brief Records a failed step and logs it. Only the first one is kept.
 * @param format printf format of the reason.
 */
__EXTERN void
GlesComposeFail(
    _InOut_ struct GlesComposeResult* result,
    _In_    const char*               step,
    _In_    const char*               format,
    ...);

/**
 * @brief Runs the whole test and writes its lines. The last line is "glescompose: PASS" or
 * "glescompose: FAIL at <step or scene>: <reason>".
 * Must run on a job with a large stack (see main_vali.c).
 */
__EXTERN void
GlesComposeRun(
    _Out_ struct GlesComposeResult* result);

/////////////////////////////////////////////////////////////////////////////
// window.c

/**
 * @brief Opens the display, makes the window with an OpenGL ES 3.0 context and makes the
 * context current. The caller must call GlesComposeWindowClose in every case.
 * @return true on success. A failure is recorded in the result.
 */
__EXTERN bool
GlesComposeWindowOpen(
    _Out_   struct GlesComposeWindow* window,
    _InOut_ struct GlesComposeResult* result);

/**
 * @brief Shows the frame that was drawn. Returns when the display has taken the frame
 * before it.
 * @param step The step or scene that a failure is recorded for.
 * @return true on success. A failure is recorded in the result.
 */
__EXTERN bool
GlesComposeWindowSwap(
    _In_    const struct GlesComposeWindow* window,
    _InOut_ struct GlesComposeResult*       result,
    _In_    const char*                     step);

/** @brief Ends whatever GlesComposeWindowOpen made. A failure is recorded in the result. */
__EXTERN void
GlesComposeWindowClose(
    _InOut_ struct GlesComposeWindow* window,
    _InOut_ struct GlesComposeResult* result);

/////////////////////////////////////////////////////////////////////////////
// surfaces.c

/**
 * @brief Makes every surface: its shared memory, its pictures and its texture, which gets
 * picture 0. The caller must call GlesComposeSurfacesDestroy in every case.
 * @return true on success. A failure is recorded in the result.
 */
__EXTERN bool
GlesComposeSurfacesCreate(
    _In_    vioarr_canvas_t*          canvas,
    _In_    int                       screenWidth,
    _In_    int                       screenHeight,
    _Out_   struct GlesComposeSurface surfaces[GLES_COMPOSE_SURFACES],
    _InOut_ struct GlesComposeResult* result);

/**
 * @brief Copies a rectangle of a picture from shared memory into the texture, the way the
 * server does it for a client.
 * @return 0, or -1 when the canvas reported an error, which it has logged.
 */
__EXTERN int
GlesComposeSurfaceUpload(
    _InOut_ struct GlesComposeSurface*      surface,
    _In_    const struct GlesComposeUpload* upload);

/** @brief Ends what GlesComposeSurfacesCreate made. A failure is recorded in the result. */
__EXTERN void
GlesComposeSurfacesDestroy(
    _In_    vioarr_canvas_t*          canvas,
    _InOut_ struct GlesComposeSurface surfaces[GLES_COMPOSE_SURFACES],
    _InOut_ struct GlesComposeResult* result);

/////////////////////////////////////////////////////////////////////////////
// wake_job.c

/**
 * @brief Starts the second job, which sleeps for 1 ms in a loop until GlesComposeWakeStop.
 * It runs on the execution unit of the caller. A program starts it once.
 * @return OS_EOK, or OS_EOOM when the job could not be queued. The caller logs it.
 */
__EXTERN oserr_t
GlesComposeWakeStart(void);

/**
 * @brief Starts to measure the time between two wake-ups of the second job.
 * @return OS_EOK, or the failure of the clock. The caller logs it.
 */
__EXTERN oserr_t
GlesComposeWakeMeasure(void);

/**
 * @brief Ends the measurement.
 * @param longestOut Receives the longest time in microseconds. Only valid on OS_EOK.
 * @return OS_EOK, OS_ENOENT when nothing was measured because the second job has ended
 *         early (logged), or the failure of the clock. The caller logs the status.
 */
__EXTERN oserr_t
GlesComposeWakeLongest(
    _Out_ uint64_t* longestOut);

/** @brief Asks the second job to end. It ends after its current sleep. */
__EXTERN void
GlesComposeWakeStop(void);

#endif //!__GLES_COMPOSE_H__
