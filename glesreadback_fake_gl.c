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
 * A stand-in for EGL and GLES 2 for the host test of the GLES read-back
 * test (testing/glesreadback_test.py). It has exactly the functions the
 * test program calls. It is linked into the program in place of Mesa, so
 * each step can be made to fail and glReadPixels can return chosen pixels.
 *
 * Two environment variables control it:
 * - GLES_FAKE_FAIL names one call that fails, for example eglInitialize or
 *   glTexImage2D. A call that returns a handle returns none, a call that
 *   returns EGLBoolean returns EGL_FALSE, and a GL call that returns
 *   nothing leaves GL_INVALID_OPERATION. Some names are not calls:
 *   "glCompileShader-status" and "glLinkProgram-status" report a failed
 *   compile or link with a log of three lines, "eglChooseConfig-none" makes
 *   eglChooseConfig find no configuration, and "eglMakeCurrent-none" fails
 *   the eglMakeCurrent that releases the context.
 * - GLES_FAKE_PIXELS picks what glReadPixels returns: "drawn" (the default)
 *   draws what the program asked for, from the vertices it put into its
 *   vertex buffer and the colours it gave glClearColor and glUniform4f.
 *   "zero" returns zeros, "untouched" writes nothing, "swapped" draws with
 *   red and blue exchanged, "shifted" draws the triangle 8 pixels to the
 *   right, "flipped" returns the rows top row first, and "edges" draws and
 *   then writes 0x12345678 into every pixel whose centre is less than 1.5
 *   pixels from an edge of the triangle.
 *
 * Every call is written to stderr as "fake: <call>", so the test can check
 * which calls were made and in what order.
 */

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define __SIZE 64

// The handles the fake gives out. Only their being non-null matters.
static int g_display;
static int g_config;
static int g_context;

static EGLint  g_eglError = EGL_SUCCESS;
static GLenum  g_glError = GL_NO_ERROR;
static GLuint  g_nextName = 1;
static GLfloat g_vertices[6];
static GLfloat g_clearColor[4];
static GLfloat g_triangleColor[4];

static int
__Fails(
    const char* call)
{
    const char* failing = getenv("GLES_FAKE_FAIL");

    fprintf(stderr, "fake: %s\n", call);
    return failing != NULL && strcmp(failing, call) == 0;
}

static EGLBoolean
__EglResult(
    const char* call)
{
    if (__Fails(call)) {
        g_eglError = EGL_BAD_ALLOC;
        return EGL_FALSE;
    }
    return EGL_TRUE;
}

static void
__GlCall(
    const char* call)
{
    if (__Fails(call) && g_glError == GL_NO_ERROR) {
        g_glError = GL_INVALID_OPERATION;
    }
}

/////////////////////////////////////////////////////////////////////////////
// EGL.

EGLAPI EGLDisplay EGLAPIENTRY
eglGetPlatformDisplay(EGLenum platform, void* nativeDisplay, const EGLAttrib* attributes)
{
    (void)nativeDisplay;
    (void)attributes;
    if (__Fails("eglGetPlatformDisplay") || platform != EGL_PLATFORM_SURFACELESS_MESA) {
        g_eglError = EGL_BAD_PARAMETER;
        return EGL_NO_DISPLAY;
    }
    return &g_display;
}

EGLAPI EGLBoolean EGLAPIENTRY
eglInitialize(EGLDisplay display, EGLint* major, EGLint* minor)
{
    (void)display;
    if (__Fails("eglInitialize")) {
        g_eglError = EGL_NOT_INITIALIZED;
        return EGL_FALSE;
    }
    *major = 1;
    *minor = 5;
    return EGL_TRUE;
}

EGLAPI const char* EGLAPIENTRY
eglQueryString(EGLDisplay display, EGLint name)
{
    (void)display;
    fprintf(stderr, "fake: eglQueryString\n");
    return name == EGL_VENDOR ? "Fake Vendor" : "1.5 fake";
}

EGLAPI EGLint EGLAPIENTRY
eglGetError(void)
{
    EGLint error = g_eglError;

    g_eglError = EGL_SUCCESS;
    return error;
}

EGLAPI EGLBoolean EGLAPIENTRY
eglBindAPI(EGLenum api)
{
    (void)api;
    return __EglResult("eglBindAPI");
}

EGLAPI EGLBoolean EGLAPIENTRY
eglChooseConfig(EGLDisplay display, const EGLint* attributes, EGLConfig* configs, EGLint size, EGLint* count)
{
    (void)display;
    (void)attributes;
    (void)size;
    if (!__EglResult("eglChooseConfig")) {
        return EGL_FALSE;
    }
    if (getenv("GLES_FAKE_FAIL") != NULL && strcmp(getenv("GLES_FAKE_FAIL"), "eglChooseConfig-none") == 0) {
        *count = 0;
        return EGL_TRUE;
    }
    configs[0] = &g_config;
    *count = 1;
    return EGL_TRUE;
}

EGLAPI EGLContext EGLAPIENTRY
eglCreateContext(EGLDisplay display, EGLConfig config, EGLContext share, const EGLint* attributes)
{
    (void)display;
    (void)config;
    (void)share;
    (void)attributes;
    if (__Fails("eglCreateContext")) {
        g_eglError = EGL_BAD_CONFIG;
        return EGL_NO_CONTEXT;
    }
    return &g_context;
}

EGLAPI EGLBoolean EGLAPIENTRY
eglMakeCurrent(EGLDisplay display, EGLSurface draw, EGLSurface read, EGLContext context)
{
    (void)display;
    (void)draw;
    (void)read;
    return __EglResult(context == EGL_NO_CONTEXT ? "eglMakeCurrent-none" : "eglMakeCurrent");
}

EGLAPI EGLBoolean EGLAPIENTRY
eglDestroyContext(EGLDisplay display, EGLContext context)
{
    (void)display;
    (void)context;
    return __EglResult("eglDestroyContext");
}

EGLAPI EGLBoolean EGLAPIENTRY
eglTerminate(EGLDisplay display)
{
    (void)display;
    return __EglResult("eglTerminate");
}

/////////////////////////////////////////////////////////////////////////////
// GLES 2: objects and state.

GL_APICALL const GLubyte* GL_APIENTRY
glGetString(GLenum name)
{
    if (__Fails("glGetString")) {
        g_glError = GL_INVALID_ENUM;
        return NULL;
    }
    return (const GLubyte*)(name == GL_RENDERER ? "Fake Renderer" : "OpenGL ES 2.0 fake");
}

GL_APICALL GLenum GL_APIENTRY
glGetError(void)
{
    GLenum error = g_glError;

    g_glError = GL_NO_ERROR;
    return error;
}

static void
__GenNames(
    const char* call,
    GLsizei     count,
    GLuint*     names)
{
    GLsizei i;

    __GlCall(call);
    for (i = 0; i < count; i++) {
        names[i] = g_nextName++;
    }
}

GL_APICALL void GL_APIENTRY glGenTextures(GLsizei n, GLuint* names) { __GenNames("glGenTextures", n, names); }
GL_APICALL void GL_APIENTRY glGenFramebuffers(GLsizei n, GLuint* names) { __GenNames("glGenFramebuffers", n, names); }
GL_APICALL void GL_APIENTRY glGenBuffers(GLsizei n, GLuint* names) { __GenNames("glGenBuffers", n, names); }

GL_APICALL void GL_APIENTRY glBindTexture(GLenum target, GLuint name)
{
    (void)target;
    (void)name;
    __GlCall("glBindTexture");
}

GL_APICALL void GL_APIENTRY
glTexImage2D(GLenum target, GLint level, GLint internalFormat, GLsizei width, GLsizei height, GLint border,
             GLenum format, GLenum type, const void* pixels)
{
    (void)target;
    (void)level;
    (void)internalFormat;
    (void)border;
    (void)format;
    (void)type;
    (void)pixels;
    __GlCall("glTexImage2D");
    if (width != __SIZE || height != __SIZE) {
        g_glError = GL_INVALID_VALUE;
    }
}

GL_APICALL void GL_APIENTRY glBindFramebuffer(GLenum target, GLuint name)
{
    (void)target;
    (void)name;
    __GlCall("glBindFramebuffer");
}

GL_APICALL void GL_APIENTRY
glFramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level)
{
    (void)target;
    (void)attachment;
    (void)textarget;
    (void)texture;
    (void)level;
    __GlCall("glFramebufferTexture2D");
}

GL_APICALL GLenum GL_APIENTRY glCheckFramebufferStatus(GLenum target)
{
    (void)target;
    return __Fails("glCheckFramebufferStatus") ? GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT : GL_FRAMEBUFFER_COMPLETE;
}

GL_APICALL void GL_APIENTRY glBindBuffer(GLenum target, GLuint name)
{
    (void)target;
    (void)name;
    __GlCall("glBindBuffer");
}

GL_APICALL void GL_APIENTRY glBufferData(GLenum target, GLsizeiptr size, const void* data, GLenum usage)
{
    (void)target;
    (void)usage;
    __GlCall("glBufferData");
    if (size != sizeof(g_vertices)) {
        g_glError = GL_INVALID_VALUE;
        return;
    }
    memcpy(g_vertices, data, sizeof(g_vertices));
}

GL_APICALL void GL_APIENTRY
glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, const void* pointer)
{
    (void)index;
    (void)size;
    (void)type;
    (void)normalized;
    (void)stride;
    (void)pointer;
    __GlCall("glVertexAttribPointer");
}

GL_APICALL void GL_APIENTRY glEnableVertexAttribArray(GLuint index)
{
    (void)index;
    __GlCall("glEnableVertexAttribArray");
}

/////////////////////////////////////////////////////////////////////////////
// GLES 2: shaders and the program.

static const char* g_failedLog = "0:1(1): error: fake failure, line one\n0:2(1): error: line two\nline three\n";

GL_APICALL GLuint GL_APIENTRY glCreateShader(GLenum type)
{
    (void)type;
    if (__Fails("glCreateShader")) {
        g_glError = GL_INVALID_ENUM;
        return 0;
    }
    return g_nextName++;
}

GL_APICALL void GL_APIENTRY
glShaderSource(GLuint shader, GLsizei count, const GLchar* const* sources, const GLint* lengths)
{
    (void)shader;
    (void)count;
    (void)sources;
    (void)lengths;
    __GlCall("glShaderSource");
}

GL_APICALL void GL_APIENTRY glCompileShader(GLuint shader)
{
    (void)shader;
    fprintf(stderr, "fake: glCompileShader\n");
}

GL_APICALL void GL_APIENTRY glGetShaderiv(GLuint shader, GLenum name, GLint* value)
{
    (void)shader;
    (void)name;
    *value = __Fails("glCompileShader-status") ? GL_FALSE : GL_TRUE;
}

GL_APICALL void GL_APIENTRY glGetShaderInfoLog(GLuint shader, GLsizei size, GLsizei* length, GLchar* log)
{
    (void)shader;
    (void)length;
    snprintf(log, (size_t)size, "%s", g_failedLog);
}

GL_APICALL GLuint GL_APIENTRY glCreateProgram(void)
{
    if (__Fails("glCreateProgram")) {
        return 0;
    }
    return g_nextName++;
}

GL_APICALL void GL_APIENTRY glAttachShader(GLuint program, GLuint shader)
{
    (void)program;
    (void)shader;
    __GlCall("glAttachShader");
}

GL_APICALL void GL_APIENTRY glBindAttribLocation(GLuint program, GLuint index, const GLchar* name)
{
    (void)program;
    (void)index;
    (void)name;
    __GlCall("glBindAttribLocation");
}

GL_APICALL void GL_APIENTRY glLinkProgram(GLuint program)
{
    (void)program;
    fprintf(stderr, "fake: glLinkProgram\n");
}

GL_APICALL void GL_APIENTRY glGetProgramiv(GLuint program, GLenum name, GLint* value)
{
    (void)program;
    (void)name;
    *value = __Fails("glLinkProgram-status") ? GL_FALSE : GL_TRUE;
}

GL_APICALL void GL_APIENTRY glGetProgramInfoLog(GLuint program, GLsizei size, GLsizei* length, GLchar* log)
{
    (void)program;
    (void)length;
    snprintf(log, (size_t)size, "%s", g_failedLog);
}

GL_APICALL void GL_APIENTRY glUseProgram(GLuint program)
{
    (void)program;
    __GlCall("glUseProgram");
}

GL_APICALL GLint GL_APIENTRY glGetUniformLocation(GLuint program, const GLchar* name)
{
    (void)program;
    if (__Fails("glGetUniformLocation") || strcmp(name, "color") != 0) {
        return -1;
    }
    return 0;
}

GL_APICALL void GL_APIENTRY glUniform4f(GLint location, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3)
{
    (void)location;
    __GlCall("glUniform4f");
    g_triangleColor[0] = v0;
    g_triangleColor[1] = v1;
    g_triangleColor[2] = v2;
    g_triangleColor[3] = v3;
}

/////////////////////////////////////////////////////////////////////////////
// GLES 2: drawing and reading.

GL_APICALL void GL_APIENTRY glViewport(GLint x, GLint y, GLsizei width, GLsizei height)
{
    (void)x;
    (void)y;
    (void)width;
    (void)height;
    __GlCall("glViewport");
}

GL_APICALL void GL_APIENTRY glClearColor(GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha)
{
    __GlCall("glClearColor");
    g_clearColor[0] = red;
    g_clearColor[1] = green;
    g_clearColor[2] = blue;
    g_clearColor[3] = alpha;
}

GL_APICALL void GL_APIENTRY glClear(GLbitfield mask)
{
    (void)mask;
    __GlCall("glClear");
}

GL_APICALL void GL_APIENTRY glDrawArrays(GLenum mode, GLint first, GLsizei count)
{
    (void)mode;
    (void)first;
    (void)count;
    __GlCall("glDrawArrays");
}

GL_APICALL void GL_APIENTRY glFinish(void) { __GlCall("glFinish"); }

GL_APICALL void GL_APIENTRY glPixelStorei(GLenum name, GLint value)
{
    (void)name;
    (void)value;
    __GlCall("glPixelStorei");
}

/** Which side of the edge from a to b the point p lies on, times the edge's length. */
static double
__Edge(const double a[2], const double b[2], double px, double py)
{
    return (b[0] - a[0]) * (py - a[1]) - (b[1] - a[1]) * (px - a[0]);
}

/** The distance of point p from the edge from a to b. */
static double
__Distance(const double a[2], const double b[2], double px, double py)
{
    double dx = b[0] - a[0];
    double dy = b[1] - a[1];
    double t = ((px - a[0]) * dx + (py - a[1]) * dy) / (dx * dx + dy * dy);

    t = t < 0.0 ? 0.0 : (t > 1.0 ? 1.0 : t);
    return hypot(px - (a[0] + t * dx), py - (a[1] + t * dy));
}

static void
__Store(GLubyte* pixel, const GLfloat color[4], int swap)
{
    int channel;

    for (channel = 0; channel < 4; channel++) {
        int source = swap && channel != 1 && channel != 3 ? 2 - channel : channel;

        pixel[channel] = (GLubyte)lround(color[source] * 255.0f);
    }
}

/**
 * Draws what the program asked for into pixels, the bottom row first. The
 * corners come from the vertex buffer in normalized device coordinates, a
 * pixel is covered when its centre lies inside all three edges.
 */
static void
__Draw(GLubyte* pixels, const char* mode)
{
    double corners[3][2];
    int    swap = strcmp(mode, "swapped") == 0;
    double shift = strcmp(mode, "shifted") == 0 ? 8.0 : 0.0;
    int    x;
    int    y;
    int    i;

    for (i = 0; i < 3; i++) {
        corners[i][0] = (g_vertices[i * 2] + 1.0) * (__SIZE / 2) + shift;
        corners[i][1] = (g_vertices[i * 2 + 1] + 1.0) * (__SIZE / 2);
    }
    for (y = 0; y < __SIZE; y++) {
        for (x = 0; x < __SIZE; x++) {
            double   px = x + 0.5;
            double   py = y + 0.5;
            double   e0 = __Edge(corners[0], corners[1], px, py);
            double   e1 = __Edge(corners[1], corners[2], px, py);
            double   e2 = __Edge(corners[2], corners[0], px, py);
            int      row = strcmp(mode, "flipped") == 0 ? __SIZE - 1 - y : y;
            GLubyte* pixel = pixels + (row * __SIZE + x) * 4;
            int      inside = (e0 > 0 && e1 > 0 && e2 > 0) || (e0 < 0 && e1 < 0 && e2 < 0);

            __Store(pixel, inside ? g_triangleColor : g_clearColor, swap);
            if (strcmp(mode, "edges") == 0 &&
                (__Distance(corners[0], corners[1], px, py) < 1.5 || __Distance(corners[1], corners[2], px, py) < 1.5 ||
                 __Distance(corners[2], corners[0], px, py) < 1.5)) {
                memcpy(pixel, "\x78\x56\x34\x12", 4);
            }
        }
    }
}

GL_APICALL void GL_APIENTRY
glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, void* pixels)
{
    const char* mode = getenv("GLES_FAKE_PIXELS") != NULL ? getenv("GLES_FAKE_PIXELS") : "drawn";

    __GlCall("glReadPixels");
    if (x != 0 || y != 0 || width != __SIZE || height != __SIZE || format != GL_RGBA || type != GL_UNSIGNED_BYTE) {
        g_glError = GL_INVALID_VALUE;
        return;
    }
    if (strcmp(mode, "untouched") == 0) {
        return;
    }
    if (strcmp(mode, "zero") == 0) {
        memset(pixels, 0, __SIZE * __SIZE * 4);
        return;
    }
    __Draw(pixels, mode);
}

/////////////////////////////////////////////////////////////////////////////
// GLES 2: the release.

GL_APICALL void GL_APIENTRY glDeleteProgram(GLuint program)
{
    (void)program;
    __GlCall("glDeleteProgram");
}

GL_APICALL void GL_APIENTRY glDeleteShader(GLuint shader)
{
    (void)shader;
    __GlCall("glDeleteShader");
}

GL_APICALL void GL_APIENTRY glDeleteBuffers(GLsizei n, const GLuint* names)
{
    (void)n;
    (void)names;
    __GlCall("glDeleteBuffers");
}

GL_APICALL void GL_APIENTRY glDeleteFramebuffers(GLsizei n, const GLuint* names)
{
    (void)n;
    (void)names;
    __GlCall("glDeleteFramebuffers");
}

GL_APICALL void GL_APIENTRY glDeleteTextures(GLsizei n, const GLuint* names)
{
    (void)n;
    (void)names;
    __GlCall("glDeleteTextures");
}
