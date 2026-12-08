/**
 * Copyright, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 */

/*
 * Compile-time checks of the Khronos types in the Mesa headers for Vali.
 *
 * Vali is LLP64 on 64-bit targets: long is 32 bits and pointers are 64 bits.
 * The Khronos header khrplatform.h builds khronos_ssize_t, and with it
 * GLsizeiptr and EGLsizeiANDROID, from long unless it knows the target.
 * khronos_intptr_t (GLintptr) uses intptr_t when pointers are wider than
 * long. These checks fail to compile when one of these types is narrower than
 * a pointer, so a buffer size or offset passed through it would be cut.
 *
 * mesa_khronos_types_test.py compiles this file with the Vali clang for each
 * target, in C and in C++. Nothing is linked or run.
 */

#include <stddef.h>
#include <stdint.h>

#include <KHR/khrplatform.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#ifdef __cplusplus
#define PROBE_ASSERT(condition, message) static_assert(condition, message)
#else
#define PROBE_ASSERT(condition, message) _Static_assert(condition, message)
#endif

/* The pointer-sized Khronos types. */
PROBE_ASSERT(sizeof(khronos_intptr_t) == sizeof(void *),
             "khronos_intptr_t must have the size of a pointer");
PROBE_ASSERT(sizeof(khronos_uintptr_t) == sizeof(void *),
             "khronos_uintptr_t must have the size of a pointer");
PROBE_ASSERT(sizeof(khronos_ssize_t) == sizeof(void *),
             "khronos_ssize_t must have the size of a pointer");
PROBE_ASSERT(sizeof(khronos_usize_t) == sizeof(void *),
             "khronos_usize_t must have the size of a pointer");

/* The GL and EGL types built from them. */
PROBE_ASSERT(sizeof(GLintptr) == sizeof(void *),
             "GLintptr must have the size of a pointer");
PROBE_ASSERT(sizeof(GLsizeiptr) == sizeof(void *),
             "GLsizeiptr must have the size of a pointer");
PROBE_ASSERT(sizeof(EGLsizeiANDROID) == sizeof(void *),
             "EGLsizeiANDROID must have the size of a pointer");

/* The 64-bit types do not depend on long. */
PROBE_ASSERT(sizeof(khronos_int64_t) == 8, "khronos_int64_t must be 64 bits");
PROBE_ASSERT(sizeof(khronos_uint64_t) == 8, "khronos_uint64_t must be 64 bits");

/*
 * The EGL native types. eglplatform.h stops with "Platform not recognized"
 * when it has no case for the target, so compiling this far already shows
 * that Vali has one. A native window or pixmap handle must hold a pointer.
 */
PROBE_ASSERT(sizeof(EGLNativeDisplayType) == sizeof(void *),
             "EGLNativeDisplayType must have the size of a pointer");
PROBE_ASSERT(sizeof(EGLNativeWindowType) == sizeof(void *),
             "EGLNativeWindowType must have the size of a pointer");
PROBE_ASSERT(sizeof(EGLNativePixmapType) == sizeof(void *),
             "EGLNativePixmapType must have the size of a pointer");

/*
 * A buffer offset past 4 GiB must survive the cast that GL code does when it
 * passes an offset through a pointer argument (glVertexAttribPointer).
 */
#if UINTPTR_MAX > 0xFFFFFFFFu
PROBE_ASSERT((GLintptr)((uintptr_t)1 << 40) == (GLintptr)1 << 40,
             "GLintptr must keep the bits of a 64-bit offset");
#endif

/* The names are used, so a missing typedef is an error and not a warning. */
EGLNativeDisplayType probe_display = EGL_DEFAULT_DISPLAY;
EGLNativeWindowType probe_window;
EGLNativePixmapType probe_pixmap;
GLintptr probe_offset;
GLsizeiptr probe_size;

#ifdef PROBE_BLOB_CALLBACKS
/*
 * The blob cache callbacks. EGL passes the EGL_ANDROID_blob_cache callbacks
 * of the application to the DRI frontend, which passes them on to the shader
 * cache. All three function types must be the same type, or the calls go
 * through a function pointer of the wrong type. The assignments below are
 * compiled with -Werror=incompatible-pointer-types. C only, because the Mesa
 * headers used here are C headers.
 *
 * The DRI frontend types are declared in two headers that cannot be included
 * together: dri_interface.h (PROBE_BLOB_CALLBACKS=1) and mesa_interface.h
 * (PROBE_BLOB_CALLBACKS=2). The runner compiles this file once for each.
 */
#if PROBE_BLOB_CALLBACKS == 1
#include "GL/internal/dri_interface.h"
#elif PROBE_BLOB_CALLBACKS == 2
#include "mesa_interface.h"
#else
#error "PROBE_BLOB_CALLBACKS must be 1 or 2"
#endif
#include "util/disk_cache.h"

void probe_blob_callbacks(EGLSetBlobFuncANDROID set, EGLGetBlobFuncANDROID get);

void probe_blob_callbacks(EGLSetBlobFuncANDROID set, EGLGetBlobFuncANDROID get)
{
    __DRIblobCacheSet dri_set = set;
    __DRIblobCacheGet dri_get = get;
    disk_cache_put_cb cache_put = dri_set;
    disk_cache_get_cb cache_get = dri_get;

    (void)cache_put;
    (void)cache_get;
}
#endif
