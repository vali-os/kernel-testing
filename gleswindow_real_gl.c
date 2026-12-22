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
 * The host's own OpenGL ES for the board program gleswindow
 * (testing/target/gleswindow), for testing/gleswindow_test.py.
 * - The program draws with the EGL and GLES libraries of the host, so its
 *   shaders, its triangle and its checked pixels meet a real OpenGL. A host
 *   has no window of a Vali display. The linker sends the EGL calls that need
 *   one here (--wrap).
 * - The window is a pbuffer of 1920x1080 on the surfaceless platform.
 * - eglSwapBuffers asks the host's EGL first, and then counts a picture for
 *   each swap, 16667 us apart, as a display that is never late. eglGetSyncValuesCHROMIUM reports the picture before
 *   the last one, as the EGL platform of Vali does.
 * - GLESWINDOW_PICTURE names a file that gets the picture of frame 60 as a PPM
 *   image, for a person to look at.
 */

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define __WIDTH         1920
#define __HEIGHT        1080
#define __REFRESH_US    16667U
#define __PICTURE_FRAME 60U

// The pictures that the display took. The first one is the black picture.
static EGLuint64KHR g_pictures;

EGLBoolean __real_eglChooseConfig(EGLDisplay display, const EGLint* attributes, EGLConfig* configs, EGLint size,
    EGLint* count);
__eglMustCastToProperFunctionPointerType __real_eglGetProcAddress(const char* name);
EGLBoolean __real_eglSwapBuffers(EGLDisplay display, EGLSurface surface);

EGLDisplay
__wrap_eglGetDisplay(
    EGLNativeDisplayType native)
{
    return eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, native, NULL);
}

const char*
__wrap_eglQueryString(
    EGLDisplay display,
    EGLint     name)
{
    (void)display;
    (void)name;
    return "EGL_CHROMIUM_sync_control";
}

EGLBoolean
__wrap_eglChooseConfig(
    EGLDisplay    display,
    const EGLint* attributes,
    EGLConfig*    configs,
    EGLint        size,
    EGLint*       count)
{
    EGLint changed[32];
    int    i;

    for (i = 0; attributes[i] != EGL_NONE; i += 2) {
        changed[i] = attributes[i];
        changed[i + 1] = attributes[i] == EGL_SURFACE_TYPE ? EGL_PBUFFER_BIT : attributes[i + 1];
    }
    changed[i] = EGL_NONE;
    return __real_eglChooseConfig(display, changed, configs, size, count);
}

EGLSurface
__wrap_eglCreateWindowSurface(
    EGLDisplay          display,
    EGLConfig           config,
    EGLNativeWindowType window,
    const EGLint*       attributes)
{
    static const EGLint size[] = { EGL_WIDTH, __WIDTH, EGL_HEIGHT, __HEIGHT, EGL_NONE };

    (void)window;
    (void)attributes;
    g_pictures = 0;
    return eglCreatePbufferSurface(display, config, size);
}

static void
__WritePicture(
    const char* path)
{
    uint8_t* pixels = malloc(__WIDTH * __HEIGHT * 4);
    FILE*    file = fopen(path, "wb");
    int      x, y;

    if (pixels == NULL || file == NULL) {
        fprintf(stderr, "the picture could not be written to %s\n", path);
        exit(2);
    }
    glReadPixels(0, 0, __WIDTH, __HEIGHT, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    fprintf(file, "P6\n%d %d\n255\n", __WIDTH, __HEIGHT);
    // The first row that OpenGL returns is the bottom of the picture.
    for (y = __HEIGHT - 1; y >= 0; y--) {
        for (x = 0; x < __WIDTH; x++) {
            fwrite(&pixels[((size_t)y * __WIDTH + x) * 4], 1, 3, file);
        }
    }
    fclose(file);
    free(pixels);
}

EGLBoolean
__wrap_eglSwapBuffers(
    EGLDisplay display,
    EGLSurface surface)
{
    const char* path = getenv("GLESWINDOW_PICTURE");

    // The host's EGL does nothing for a pbuffer, and refuses a display that was
    // terminated.
    if (!__real_eglSwapBuffers(display, surface)) {
        return EGL_FALSE;
    }
    if (path != NULL && g_pictures == __PICTURE_FRAME) {
        __WritePicture(path);
    }
    glFinish();
    g_pictures++;
    return EGL_TRUE;
}

static EGLBoolean EGLAPIENTRY
__GetSyncValues(
    EGLDisplay    display,
    EGLSurface    surface,
    EGLuint64KHR* time,
    EGLuint64KHR* sequence,
    EGLuint64KHR* frames)
{
    (void)display;
    (void)surface;
    *time = g_pictures * __REFRESH_US;
    *sequence = g_pictures;
    *frames = g_pictures - 1;
    return EGL_TRUE;
}

__eglMustCastToProperFunctionPointerType
__wrap_eglGetProcAddress(
    const char* name)
{
    if (strcmp(name, "eglGetSyncValuesCHROMIUM") == 0) {
        return (__eglMustCastToProperFunctionPointerType)__GetSyncValues;
    }
    return __real_eglGetProcAddress(name);
}
