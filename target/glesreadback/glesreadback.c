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
 * GLES read-back test: the steps. It draws the triangle of the V3D board
 * test through Mesa (surfaceless EGL, a GLES 2 context, a texture in a
 * framebuffer object), reads the pixels back with glReadPixels and checks
 * them (readback_check.h). See README.md next to this file for the lines.
 *
 * The steps, in order. Each one logs one line with what it saw, or fails:
 * 1. display: eglGetPlatformDisplay for the surfaceless platform.
 * 2. initialize: eglInitialize. On Vali this opens the V3D device through
 *    Mesa's device layer, which looks for the graphics driver for up to
 *    2 seconds. The line gives the EGL version, the vendor and the time.
 * 3. bind-api, choose-config, create-context, make-current: a GLES 2
 *    context, current without a surface.
 * 4. renderer: the GL renderer and version strings.
 * 5. create-target: a 64 by 64 RGBA8 texture in a framebuffer object.
 * 6. create-vertices: the three corners in a vertex buffer.
 * 7. build-program: the shaders of testing/v3drecord/triangle_gles.c.
 * 8. draw: the clear and the triangle. finish: glFinish, which sends the
 *    job and waits for it.
 * 9. read-back: glReadPixels of the whole target.
 * 10. compare: the picture and the check.
 * 11. release: every object, the context and the display, also after a
 *     failed step.
 * The last line is the summary, "gles-readback: PASS" or
 * "gles-readback: FAIL at <step>: <reason>". It names the first step that
 * failed.
 */

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <string.h>

#include "glesreadback.h"
#include "readback_check.h"

// Longest text taken from EGL or GL into one line: a vendor, renderer or
// version string, or a line of a shader log.
#define __TEXT_BYTES 120

// How much of a shader or program log is read.
#define __INFO_LOG_BYTES 1024

/** How far the EGL display got. It decides what the release step undoes. */
enum __DisplayState {
    __DisplayNone,
    __DisplayOpened,
    __DisplayInitialized
};

/**
 * @brief Everything the test created. Names that are 0 (GL) or EGL_NO_*
 * were not created.
 * Display, DisplayState: The surfaceless display and how far it got.
 * Config, Context: The chosen configuration and the GLES 2 context.
 * Texture, Framebuffer: The target and the framebuffer object it is bound to.
 * Vertices: The vertex buffer.
 * VertexShader, FragmentShader, Program: The shaders and their program.
 * Pixels: What glReadPixels returned.
 */
struct __Readback {
    EGLDisplay          Display;
    enum __DisplayState DisplayState;
    EGLConfig           Config;
    EGLContext          Context;
    GLuint              Texture;
    GLuint              Framebuffer;
    GLuint              Vertices;
    GLuint              VertexShader;
    GLuint              FragmentShader;
    GLuint              Program;
    uint8_t             Pixels[GLES_READBACK_BYTES];
};

// The shaders of the recorder's GLES program, so the GPU runs the same
// shaders as in the triangle test of the V3D board test.
static const char* g_vertexShader =
    "attribute vec2 position;\n"
    "void main() { gl_Position = vec4(position, 0.0, 1.0); }\n";

static const char* g_fragmentShader =
    "precision mediump float;\n"
    "uniform vec4 color;\n"
    "void main() { gl_FragColor = color; }\n";

// The run is a global because its pixel buffer is 16 KiB.
static struct __Readback g_readback;

/////////////////////////////////////////////////////////////////////////////
// Error names and failed calls.

static const char*
__EglErrorName(
    _In_ EGLint error)
{
    switch (error) {
        case EGL_SUCCESS:             return "EGL_SUCCESS";
        case EGL_NOT_INITIALIZED:     return "EGL_NOT_INITIALIZED";
        case EGL_BAD_ACCESS:          return "EGL_BAD_ACCESS";
        case EGL_BAD_ALLOC:           return "EGL_BAD_ALLOC";
        case EGL_BAD_ATTRIBUTE:       return "EGL_BAD_ATTRIBUTE";
        case EGL_BAD_CONFIG:          return "EGL_BAD_CONFIG";
        case EGL_BAD_CONTEXT:         return "EGL_BAD_CONTEXT";
        case EGL_BAD_DISPLAY:         return "EGL_BAD_DISPLAY";
        case EGL_BAD_MATCH:           return "EGL_BAD_MATCH";
        case EGL_BAD_PARAMETER:       return "EGL_BAD_PARAMETER";
        case EGL_BAD_SURFACE:         return "EGL_BAD_SURFACE";
        case EGL_CONTEXT_LOST:        return "EGL_CONTEXT_LOST";
        default:                      return "unknown";
    }
}

static const char*
__GlErrorName(
    _In_ GLenum error)
{
    switch (error) {
        case GL_NO_ERROR:                      return "GL_NO_ERROR";
        case GL_INVALID_ENUM:                  return "GL_INVALID_ENUM";
        case GL_INVALID_VALUE:                 return "GL_INVALID_VALUE";
        case GL_INVALID_OPERATION:             return "GL_INVALID_OPERATION";
        case GL_INVALID_FRAMEBUFFER_OPERATION: return "GL_INVALID_FRAMEBUFFER_OPERATION";
        case GL_OUT_OF_MEMORY:                 return "GL_OUT_OF_MEMORY";
        default:                               return "unknown";
    }
}

/** Records a failed EGL call with the EGL error it left. Returns false. */
static bool
__EglFailed(
    _InOut_ struct GlesReadbackResult* result,
    _In_    const char*                step,
    _In_    const char*                call)
{
    EGLint error = eglGetError();

    GlesReadbackFail(result, step, "%s failed, EGL error 0x%04x (%s)", call, (unsigned)error, __EglErrorName(error));
    return false;
}

/**
 * @brief Checks the GL error after the calls of a step. Records a failure
 * when there is one.
 * @return true when GL reports no error.
 */
static bool
__GlCheck(
    _InOut_ struct GlesReadbackResult* result,
    _In_    const char*                step,
    _In_    const char*                calls)
{
    GLenum error = glGetError();

    if (error == GL_NO_ERROR) {
        return true;
    }
    GlesReadbackFail(result, step, "%s left GL error 0x%04x (%s)", calls, (unsigned)error, __GlErrorName(error));
    return false;
}

/**
 * @brief Records a GL call that returned no object or no string, with the
 * GL error it left. Returns false.
 */
static bool
__GlReturnedNothing(
    _InOut_ struct GlesReadbackResult* result,
    _In_    const char*                step,
    _In_    const char*                call)
{
    GLenum error = glGetError();

    GlesReadbackFail(result, step, "%s returned nothing, GL error 0x%04x (%s)", call, (unsigned)error,
                     __GlErrorName(error));
    return false;
}

/** A string from EGL or GL for a line. NULL becomes "(none)". */
static const char*
__Text(
    _In_ const void* text)
{
    return text != NULL ? (const char*)text : "(none)";
}

/** One channel of a pixel word as the float GL takes. */
static float
__Channel(
    _In_ uint32_t color,
    _In_ unsigned channel)
{
    return (float)((color >> (8U * channel)) & 0xFFU) / 255.0f;
}

/////////////////////////////////////////////////////////////////////////////
// The EGL steps.

static bool
__DisplayStep(
    _InOut_ struct __Readback*         readback,
    _InOut_ struct GlesReadbackResult* result)
{
    readback->Display = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    if (readback->Display == EGL_NO_DISPLAY) {
        return __EglFailed(result, "display", "eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA)");
    }
    readback->DisplayState = __DisplayOpened;
    GlesReadbackLog(GlesReadbackNotice, "%s: display: ok, surfaceless platform", GLES_READBACK_PREFIX);
    return true;
}

static bool
__InitializeStep(
    _InOut_ struct __Readback*         readback,
    _InOut_ struct GlesReadbackResult* result)
{
    EGLint   major = 0;
    EGLint   minor = 0;
    uint64_t started;
    uint64_t elapsed;
    EGLint   error;

    // On Vali the device layer looks for the graphics driver here, for up
    // to 2 seconds. The time tells whether that search ran out.
    started = GlesReadbackNowMs();
    if (!eglInitialize(readback->Display, &major, &minor)) {
        error = eglGetError();
        elapsed = GlesReadbackNowMs() - started;
        GlesReadbackFail(result, "initialize", "eglInitialize failed after %llu ms, EGL error 0x%04x (%s)",
                         (unsigned long long)elapsed, (unsigned)error, __EglErrorName(error));
        return false;
    }
    elapsed = GlesReadbackNowMs() - started;
    readback->DisplayState = __DisplayInitialized;
    GlesReadbackLog(GlesReadbackNotice, "%s: initialize: ok, EGL %d.%d, vendor %.*s, version %.*s, after %llu ms",
                    GLES_READBACK_PREFIX, major, minor, __TEXT_BYTES,
                    __Text(eglQueryString(readback->Display, EGL_VENDOR)), __TEXT_BYTES,
                    __Text(eglQueryString(readback->Display, EGL_VERSION)), (unsigned long long)elapsed);
    return true;
}

static bool
__ContextSteps(
    _InOut_ struct __Readback*         readback,
    _InOut_ struct GlesReadbackResult* result)
{
    static const EGLint configAttributes[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE
    };
    static const EGLint contextAttributes[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLint count = 0;

    if (!eglBindAPI(EGL_OPENGL_ES_API)) {
        return __EglFailed(result, "bind-api", "eglBindAPI(EGL_OPENGL_ES_API)");
    }
    GlesReadbackLog(GlesReadbackNotice, "%s: bind-api: ok, OpenGL ES", GLES_READBACK_PREFIX);

    if (!eglChooseConfig(readback->Display, configAttributes, &readback->Config, 1, &count)) {
        return __EglFailed(result, "choose-config", "eglChooseConfig");
    }
    if (count == 0) {
        GlesReadbackFail(result, "choose-config", "no configuration has a pbuffer surface type and GLES 2");
        return false;
    }
    GlesReadbackLog(GlesReadbackNotice, "%s: choose-config: ok", GLES_READBACK_PREFIX);

    readback->Context = eglCreateContext(readback->Display, readback->Config, EGL_NO_CONTEXT, contextAttributes);
    if (readback->Context == EGL_NO_CONTEXT) {
        return __EglFailed(result, "create-context", "eglCreateContext(GLES 2)");
    }
    GlesReadbackLog(GlesReadbackNotice, "%s: create-context: ok, GLES 2", GLES_READBACK_PREFIX);

    // Without a surface. This needs EGL_KHR_surfaceless_context, which
    // the surfaceless platform always offers.
    if (!eglMakeCurrent(readback->Display, EGL_NO_SURFACE, EGL_NO_SURFACE, readback->Context)) {
        return __EglFailed(result, "make-current", "eglMakeCurrent without a surface");
    }
    GlesReadbackLog(GlesReadbackNotice, "%s: make-current: ok", GLES_READBACK_PREFIX);
    return true;
}

/////////////////////////////////////////////////////////////////////////////
// The GLES steps.

static bool
__RendererStep(
    _InOut_ struct GlesReadbackResult* result)
{
    const GLubyte* renderer = glGetString(GL_RENDERER);
    const GLubyte* version = glGetString(GL_VERSION);

    if (renderer == NULL || version == NULL) {
        return __GlReturnedNothing(result, "renderer", "glGetString(GL_RENDERER or GL_VERSION)");
    }
    GlesReadbackLog(GlesReadbackNotice, "%s: renderer: ok, %.*s, %.*s", GLES_READBACK_PREFIX, __TEXT_BYTES,
                    (const char*)renderer, __TEXT_BYTES, (const char*)version);
    return true;
}

/**
 * The target: a 64 by 64 RGBA8 texture with no data and no parameters, so
 * Mesa lays it out as by default, and a framebuffer object that renders
 * into it.
 */
static bool
__CreateTargetStep(
    _InOut_ struct __Readback*         readback,
    _InOut_ struct GlesReadbackResult* result)
{
    GLenum status;

    glGenTextures(1, &readback->Texture);
    glBindTexture(GL_TEXTURE_2D, readback->Texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, GLES_READBACK_SIZE, GLES_READBACK_SIZE, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                 NULL);
    if (!__GlCheck(result, "create-target", "the texture")) {
        return false;
    }

    glGenFramebuffers(1, &readback->Framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, readback->Framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, readback->Texture, 0);
    status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        GlesReadbackFail(result, "create-target", "the framebuffer is not complete, status 0x%04x", (unsigned)status);
        return false;
    }
    if (!__GlCheck(result, "create-target", "the framebuffer")) {
        return false;
    }
    GlesReadbackLog(GlesReadbackNotice, "%s: create-target: ok, %ux%u RGBA8 texture %u in framebuffer %u",
                    GLES_READBACK_PREFIX, GLES_READBACK_SIZE, GLES_READBACK_SIZE, readback->Texture,
                    readback->Framebuffer);
    return true;
}

/**
 * The corners in normalized device coordinates (pixel / 32 - 1), in a
 * vertex buffer, at attribute 0. Each corner lies on a multiple of 16, so
 * the conversion is exact.
 */
static bool
__CreateVerticesStep(
    _InOut_ struct __Readback*         readback,
    _InOut_ struct GlesReadbackResult* result)
{
    const struct V3dTriangleJob* scene = &g_glesReadbackScene;
    GLfloat                      vertices[6];
    int                          i;

    for (i = 0; i < 3; i++) {
        vertices[i * 2] = (GLfloat)scene->Corners[i][0] / (GLES_READBACK_SIZE / 2) - 1.0f;
        vertices[i * 2 + 1] = (GLfloat)scene->Corners[i][1] / (GLES_READBACK_SIZE / 2) - 1.0f;
    }
    glGenBuffers(1, &readback->Vertices);
    glBindBuffer(GL_ARRAY_BUFFER, readback->Vertices);
    glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STATIC_DRAW);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
    glEnableVertexAttribArray(0);
    if (!__GlCheck(result, "create-vertices", "the vertex buffer")) {
        return false;
    }
    GlesReadbackLog(GlesReadbackNotice, "%s: create-vertices: ok, corners (%u,%u) (%u,%u) (%u,%u)",
                    GLES_READBACK_PREFIX, scene->Corners[0][0], scene->Corners[0][1], scene->Corners[1][0],
                    scene->Corners[1][1], scene->Corners[2][0], scene->Corners[2][1]);
    return true;
}

/**
 * @brief Logs the first lines of a shader or program log, one line each.
 * The compiler's message is the reason a build failed, so it goes into the
 * log before the failure line.
 */
static void
__LogInfo(
    _In_ const char* what,
    _In_ const char* log)
{
    const char* line = log;
    int         lines = 0;

    while (*line != '\0' && lines < 8) {
        size_t length = strcspn(line, "\n");

        if (length > 0) {
            GlesReadbackLog(GlesReadbackError, "%s: build-program: %s log: %.*s", GLES_READBACK_PREFIX, what,
                            (int)(length < __TEXT_BYTES ? length : __TEXT_BYTES), line);
            lines++;
        }
        line += length;
        if (*line == '\n') {
            line++;
        }
    }
}

static bool
__CompileShader(
    _InOut_ struct GlesReadbackResult* result,
    _In_    GLenum                     type,
    _In_    const char*                source,
    _In_    const char*                what,
    _Out_   GLuint*                    shaderOut)
{
    char  log[__INFO_LOG_BYTES];
    GLint compiled = GL_FALSE;

    *shaderOut = glCreateShader(type);
    if (*shaderOut == 0) {
        return __GlReturnedNothing(result, "build-program", "glCreateShader");
    }
    glShaderSource(*shaderOut, 1, &source, NULL);
    glCompileShader(*shaderOut);
    glGetShaderiv(*shaderOut, GL_COMPILE_STATUS, &compiled);
    if (compiled != GL_TRUE) {
        log[0] = '\0';
        glGetShaderInfoLog(*shaderOut, sizeof(log), NULL, log);
        __LogInfo(what, log);
        GlesReadbackFail(result, "build-program", "the %s shader did not compile", what);
        return false;
    }
    return __GlCheck(result, "build-program", "compiling a shader");
}

static bool
__BuildProgramStep(
    _InOut_ struct __Readback*         readback,
    _InOut_ struct GlesReadbackResult* result)
{
    char  log[__INFO_LOG_BYTES];
    GLint linked = GL_FALSE;

    if (!__CompileShader(result, GL_VERTEX_SHADER, g_vertexShader, "vertex", &readback->VertexShader)) {
        return false;
    }
    if (!__CompileShader(result, GL_FRAGMENT_SHADER, g_fragmentShader, "fragment", &readback->FragmentShader)) {
        return false;
    }

    readback->Program = glCreateProgram();
    if (readback->Program == 0) {
        return __GlReturnedNothing(result, "build-program", "glCreateProgram");
    }
    glAttachShader(readback->Program, readback->VertexShader);
    glAttachShader(readback->Program, readback->FragmentShader);
    glBindAttribLocation(readback->Program, 0, "position");
    glLinkProgram(readback->Program);
    glGetProgramiv(readback->Program, GL_LINK_STATUS, &linked);
    if (linked != GL_TRUE) {
        log[0] = '\0';
        glGetProgramInfoLog(readback->Program, sizeof(log), NULL, log);
        __LogInfo("program", log);
        GlesReadbackFail(result, "build-program", "the program did not link");
        return false;
    }
    if (!__GlCheck(result, "build-program", "linking the program")) {
        return false;
    }
    GlesReadbackLog(GlesReadbackNotice, "%s: build-program: ok, program %u", GLES_READBACK_PREFIX, readback->Program);
    return true;
}

/** The clear and the triangle. Nothing is sent to the GPU yet. */
static bool
__DrawStep(
    _InOut_ struct __Readback*         readback,
    _InOut_ struct GlesReadbackResult* result)
{
    const struct V3dTriangleJob* scene = &g_glesReadbackScene;
    GLint                        color;

    glUseProgram(readback->Program);
    color = glGetUniformLocation(readback->Program, "color");
    if (color < 0) {
        GlesReadbackFail(result, "draw", "the program has no uniform \"color\"");
        return false;
    }
    glUniform4f(color, __Channel(scene->TriangleColor, 0), __Channel(scene->TriangleColor, 1),
                __Channel(scene->TriangleColor, 2), __Channel(scene->TriangleColor, 3));
    glViewport(0, 0, GLES_READBACK_SIZE, GLES_READBACK_SIZE);
    glClearColor(__Channel(scene->ClearColor, 0), __Channel(scene->ClearColor, 1), __Channel(scene->ClearColor, 2),
                 __Channel(scene->ClearColor, 3));
    glClear(GL_COLOR_BUFFER_BIT);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    if (!__GlCheck(result, "draw", "the clear and the draw")) {
        return false;
    }
    GlesReadbackLog(GlesReadbackNotice, "%s: draw: ok, clear 0x%08x, triangle 0x%08x", GLES_READBACK_PREFIX,
                    scene->ClearColor, scene->TriangleColor);
    return true;
}

/** glFinish sends the job of the clear and the draw and waits for it. */
static bool
__FinishStep(
    _InOut_ struct GlesReadbackResult* result)
{
    uint64_t started = GlesReadbackNowMs();

    glFinish();
    if (!__GlCheck(result, "finish", "glFinish")) {
        return false;
    }
    GlesReadbackLog(GlesReadbackNotice, "%s: finish: ok, after %llu ms", GLES_READBACK_PREFIX,
                    (unsigned long long)(GlesReadbackNowMs() - started));
    return true;
}

/** The 32 bit little-endian word of pixel (x, y) of the read pixels. */
static uint32_t
__PixelAt(
    _In_ const struct __Readback* readback,
    _In_ uint32_t                 x,
    _In_ uint32_t                 y)
{
    return V3dTrianglePixel(&g_glesReadbackScene, readback->Pixels, x, y);
}

/**
 * The buffer is filled with GLES_READBACK_FILL_BYTE first, so pixels that
 * glReadPixels did not write can be told apart. The line counts them and
 * shows the four corners as they came back.
 */
static bool
__ReadBackStep(
    _InOut_ struct __Readback*         readback,
    _InOut_ struct GlesReadbackResult* result)
{
    uint32_t untouched = 0;
    uint32_t i;
    uint32_t last = GLES_READBACK_SIZE - 1;

    memset(readback->Pixels, GLES_READBACK_FILL_BYTE, sizeof(readback->Pixels));
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(0, 0, GLES_READBACK_SIZE, GLES_READBACK_SIZE, GL_RGBA, GL_UNSIGNED_BYTE, readback->Pixels);
    if (!__GlCheck(result, "read-back", "glReadPixels")) {
        return false;
    }
    for (i = 0; i < GLES_READBACK_SIZE * GLES_READBACK_SIZE; i++) {
        if (memcmp(&readback->Pixels[i * 4], "\xA5\xA5\xA5\xA5", 4) == 0) {
            untouched++;
        }
    }
    GlesReadbackLog(GlesReadbackNotice,
                    "%s: read-back: ok, corners (0,0) 0x%08x (%u,0) 0x%08x (0,%u) 0x%08x (%u,%u) 0x%08x, %u pixels "
                    "still hold the fill 0xa5a5a5a5",
                    GLES_READBACK_PREFIX, __PixelAt(readback, 0, 0), last, __PixelAt(readback, last, 0), last,
                    __PixelAt(readback, 0, last), last, last, __PixelAt(readback, last, last), untouched);
    return true;
}

/////////////////////////////////////////////////////////////////////////////
// The release and the order of the steps.

/**
 * @brief Releases everything the run created, in the reverse order. Runs
 * after a failed step too. A failed release is a failure of the release
 * step, which only shows in the summary when everything before it passed.
 */
static void
__ReleaseStep(
    _InOut_ struct __Readback*         readback,
    _InOut_ struct GlesReadbackResult* result)
{
    if (readback->Context != EGL_NO_CONTEXT) {
        // The GL objects belong to the context and need it current.
        if (readback->Program != 0) {
            glDeleteProgram(readback->Program);
        }
        if (readback->FragmentShader != 0) {
            glDeleteShader(readback->FragmentShader);
        }
        if (readback->VertexShader != 0) {
            glDeleteShader(readback->VertexShader);
        }
        if (readback->Vertices != 0) {
            glDeleteBuffers(1, &readback->Vertices);
        }
        if (readback->Framebuffer != 0) {
            glDeleteFramebuffers(1, &readback->Framebuffer);
        }
        if (readback->Texture != 0) {
            glDeleteTextures(1, &readback->Texture);
        }
        __GlCheck(result, "release", "deleting the GL objects");

        if (!eglMakeCurrent(readback->Display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT)) {
            __EglFailed(result, "release", "eglMakeCurrent(EGL_NO_CONTEXT)");
        }
        if (!eglDestroyContext(readback->Display, readback->Context)) {
            __EglFailed(result, "release", "eglDestroyContext");
        }
        readback->Context = EGL_NO_CONTEXT;
    }

    // eglTerminate also closes the V3D device on Vali.
    if (readback->DisplayState == __DisplayInitialized) {
        if (!eglTerminate(readback->Display)) {
            __EglFailed(result, "release", "eglTerminate");
        }
        readback->DisplayState = __DisplayOpened;
    }
    GlesReadbackLog(GlesReadbackNotice, "%s: release: done", GLES_READBACK_PREFIX);
}

/** Runs the steps in order until one fails. A failed step recorded itself. */
static void
__RunSteps(
    _InOut_ struct __Readback*         readback,
    _InOut_ struct GlesReadbackResult* result)
{
    if (!__DisplayStep(readback, result) || !__InitializeStep(readback, result) ||
        !__ContextSteps(readback, result) || !__RendererStep(result) ||
        !__CreateTargetStep(readback, result) || !__CreateVerticesStep(readback, result) ||
        !__BuildProgramStep(readback, result) || !__DrawStep(readback, result) || !__FinishStep(result) ||
        !__ReadBackStep(readback, result)) {
        return;
    }
    GlesReadbackCheck(readback->Pixels, result);
}

void
GlesReadbackRun(
    _Out_ struct GlesReadbackResult* result)
{
    struct __Readback* readback = &g_readback;

    memset(result, 0, sizeof(*result));
    result->Verdict = GlesReadbackRunning;
    memset(readback, 0, sizeof(*readback));
    readback->Display = EGL_NO_DISPLAY;
    readback->DisplayState = __DisplayNone;
    readback->Context = EGL_NO_CONTEXT;

    GlesReadbackLog(GlesReadbackNotice, "%s: started, surfaceless EGL and GLES 2, a %ux%u RGBA8 target",
                    GLES_READBACK_PREFIX, GLES_READBACK_SIZE, GLES_READBACK_SIZE);
    __RunSteps(readback, result);
    __ReleaseStep(readback, result);

    // The summary is the last line, so a person or a script can stop at it.
    if (result->Verdict == GlesReadbackRunning) {
        result->Verdict = GlesReadbackPassed;
        GlesReadbackLog(GlesReadbackNotice, "%s: PASS", GLES_READBACK_PREFIX);
    } else {
        GlesReadbackLog(GlesReadbackError, "%s: FAIL at %s: %s", GLES_READBACK_PREFIX, result->Step, result->Reason);
    }
}
