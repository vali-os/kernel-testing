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
 * GLES compose test: the EGL window on output 0 (EGL platform vali,
 * docs/mesa-egl-window-design.md). The window covers the screen in the mode that the monitor
 * prefers. While it exists, the system log is not on the screen.
 */

#include "glescompose.h"

// The native window of output 0: the output index plus one.
#define __NATIVE_WINDOW ((EGLNativeWindowType)1)

// How often eglInitialize is tried. One try waits for 2 seconds when no graphics driver is
// there yet.
#define __START_TRIES 5U

/** Records a failed EGL call with the EGL error it left. Returns false. */
static bool
__EglFailed(
    _InOut_ struct GlesComposeResult* result,
    _In_    const char*               step,
    _In_    const char*               call)
{
    GlesComposeFail(result, step, "%s failed, EGL error 0x%04x", call, (unsigned)eglGetError());
    return false;
}

static bool
__OpenDisplay(
    _InOut_ struct GlesComposeWindow* window,
    _InOut_ struct GlesComposeResult* result)
{
    uint32_t tries;

    window->Display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (window->Display == EGL_NO_DISPLAY) {
        return __EglFailed(result, "display", "eglGetDisplay");
    }
    for (tries = 1; !eglInitialize(window->Display, NULL, NULL); tries++) {
        if (tries == __START_TRIES) {
            return __EglFailed(result, "display", "eglInitialize");
        }
        GlesComposeLog(GlesComposeWarning, "%s: display: eglInitialize failed on try %u, EGL error 0x%04x",
                       GLES_COMPOSE_PREFIX, tries, (unsigned)eglGetError());
    }
    window->DisplayState = GlesComposeDisplayInitialized;
    return true;
}

static bool
__CreateContext(
    _InOut_ struct GlesComposeWindow* window,
    _InOut_ struct GlesComposeResult* result,
    _Out_   EGLConfig*                configOut)
{
    static const EGLint configAttributes[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8, EGL_NONE
    };
    static const EGLint contextAttributes[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    EGLint              count = 0;

    if (!eglBindAPI(EGL_OPENGL_ES_API)) {
        return __EglFailed(result, "context", "eglBindAPI");
    }
    if (!eglChooseConfig(window->Display, configAttributes, configOut, 1, &count)) {
        return __EglFailed(result, "context", "eglChooseConfig");
    }
    if (count == 0) {
        GlesComposeFail(result, "context", "no configuration draws into a window with OpenGL ES 3.0");
        return false;
    }
    window->Context = eglCreateContext(window->Display, *configOut, EGL_NO_CONTEXT, contextAttributes);
    if (window->Context == EGL_NO_CONTEXT) {
        return __EglFailed(result, "context", "eglCreateContext");
    }
    return true;
}

static bool
__CreateSurface(
    _InOut_ struct GlesComposeWindow* window,
    _InOut_ struct GlesComposeResult* result,
    _In_    EGLConfig                 config)
{
    EGLint width = 0;
    EGLint height = 0;

    window->Surface = eglCreateWindowSurface(window->Display, config, __NATIVE_WINDOW, NULL);
    if (window->Surface == EGL_NO_SURFACE) {
        return __EglFailed(result, "window", "eglCreateWindowSurface");
    }
    if (!eglQuerySurface(window->Display, window->Surface, EGL_WIDTH, &width) ||
        !eglQuerySurface(window->Display, window->Surface, EGL_HEIGHT, &height)) {
        return __EglFailed(result, "window", "eglQuerySurface");
    }
    if (width < GLES_COMPOSE_MIN_WIDTH || height < GLES_COMPOSE_MIN_HEIGHT) {
        GlesComposeFail(result, "window", "the window is only %dx%d, the scenes need %dx%d", width, height,
                        GLES_COMPOSE_MIN_WIDTH, GLES_COMPOSE_MIN_HEIGHT);
        return false;
    }
    window->Width = width;
    window->Height = height;
    if (!eglMakeCurrent(window->Display, window->Surface, window->Surface, window->Context)) {
        return __EglFailed(result, "window", "eglMakeCurrent");
    }
    return true;
}

bool
GlesComposeWindowOpen(
    _Out_   struct GlesComposeWindow* window,
    _InOut_ struct GlesComposeResult* result)
{
    EGLConfig config;

    *window = (struct GlesComposeWindow) {
        .DisplayState = GlesComposeDisplayClosed,
        .Display = EGL_NO_DISPLAY,
        .Context = EGL_NO_CONTEXT,
        .Surface = EGL_NO_SURFACE
    };
    return __OpenDisplay(window, result) && __CreateContext(window, result, &config) &&
           __CreateSurface(window, result, config);
}

bool
GlesComposeWindowSwap(
    _In_    const struct GlesComposeWindow* window,
    _InOut_ struct GlesComposeResult*       result,
    _In_    const char*                     step)
{
    if (!eglSwapBuffers(window->Display, window->Surface)) {
        return __EglFailed(result, step, "eglSwapBuffers");
    }
    return true;
}

void
GlesComposeWindowClose(
    _InOut_ struct GlesComposeWindow* window,
    _InOut_ struct GlesComposeResult* result)
{
    if (window->DisplayState != GlesComposeDisplayInitialized) {
        return;
    }
    if (!eglMakeCurrent(window->Display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT)) {
        __EglFailed(result, "release", "eglMakeCurrent(EGL_NO_CONTEXT)");
    }
    if (window->Surface != EGL_NO_SURFACE && !eglDestroySurface(window->Display, window->Surface)) {
        __EglFailed(result, "release", "eglDestroySurface");
    }
    if (window->Context != EGL_NO_CONTEXT && !eglDestroyContext(window->Display, window->Context)) {
        __EglFailed(result, "release", "eglDestroyContext");
    }
    if (!eglTerminate(window->Display)) {
        __EglFailed(result, "release", "eglTerminate");
    }
    window->Surface = EGL_NO_SURFACE;
    window->Context = EGL_NO_CONTEXT;
    window->DisplayState = GlesComposeDisplayClosed;
}
